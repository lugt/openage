// Copyright 2026 the openage authors. See copying.md for legal info.

#include "gather.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <optional>
#include <vector>

#include "coord/tile.h"
#include "event/event_loop.h"
#include "gamestate/component/api/attack.h"
#include "gamestate/component/api/build.h"
#include "gamestate/component/api/gather.h"
#include "gamestate/component/api/live.h"
#include "gamestate/component/internal/ownership.h"
#include "gamestate/component/internal/position.h"
#include "gamestate/game_entity.h"
#include "gamestate/game_state.h"
#include "gamestate/map.h"
#include "gamestate/player.h"
#include "gamestate/system/idle.h"
#include "gamestate/system/move.h"
#include "log/log.h"
#include "pathfinding/work_approach.h"

import openage.gamestate.naval;

namespace openage::gamestate::event {
namespace {

const nyan::fqon_t ATTR_HEALTH_FQON = "de2_base.data.util.attribute.types.Health";
const nyan::fqon_t RES_WOOD_FQON = "de2_base.data.util.resource.types.Wood";
const nyan::fqon_t RES_FOOD_FQON = "de2_base.data.util.resource.types.Food";
const nyan::fqon_t RES_GOLD_FQON = "de2_base.data.util.resource.types.Gold";
const nyan::fqon_t RES_STONE_FQON = "de2_base.data.util.resource.types.Stone";

const nyan::fqon_t TECH_DOUBLE_BIT_AXE = "de2_base.data.tech.generic.double_bit_axe.double_bit_axe.DoubleBitAxe";
const nyan::fqon_t TECH_BOW_SAW = "de2_base.data.tech.generic.bow_saw.bow_saw.BowSaw";
const nyan::fqon_t TECH_TWO_MAN_SAW = "de2_base.data.tech.generic.two_man_saw.two_man_saw.TwoManSaw";
const nyan::fqon_t TECH_GOLD_MINING = "de2_base.data.tech.generic.gold_mining.gold_mining.GoldMining";
const nyan::fqon_t TECH_GOLD_SHAFT_MINING = "de2_base.data.tech.generic.gold_shaft_mining.gold_shaft_mining.GoldShaftMining";
const nyan::fqon_t TECH_STONE_MINING = "de2_base.data.tech.generic.stone_mining.stone_mining.StoneMining";
const nyan::fqon_t TECH_STONE_SHAFT_MINING = "de2_base.data.tech.generic.stone_shaft_mining.stone_shaft_mining.StoneShaftMining";
const nyan::fqon_t TECH_WHEELBARROW = "de2_base.data.tech.generic.wheel_barrow.wheel_barrow.WheelBarrow";
const nyan::fqon_t TECH_HAND_CART = "de2_base.data.tech.generic.hand_cart.hand_cart.HandCart";

constexpr uint32_t MAX_WORK_RETRIES = 12;

coord::phys3 position(GameEntity &entity, const time::time_t &at) {
	return entity.try_get_component_as<component::Position>(component::component_t::POSITION)
	    ->get_positions().get(at);
}

component::FootprintBounds bounds_of(const GameEntity &entity, const coord::phys3 &pos) {
	const double x = pos.ne.to_double();
	const double y = pos.se.to_double();
	const double rx = entity.has_footprint() ? entity.footprint().radius_x() : 0.0;
	const double ry = entity.has_footprint() ? entity.footprint().radius_y() : 0.0;
	return component::FootprintBounds{x - rx, y - ry, x + rx, y + ry};
}

void face_target(GameEntity &worker, const coord::phys3 &from, const coord::phys3 &to, const time::time_t &at) {
	const auto dir = to - from;
	if (dir.length() > 0) {
		worker.try_get_component_as<component::Position>(component::component_t::POSITION)
		    ->set_angle(at, dir.to_angle());
	}
}

double wood_work_multiplier(const Player &player) {
	double mult = 1.0;
	if (player.has_researched(TECH_DOUBLE_BIT_AXE)) {
		mult *= 1.20;
	}
	if (player.has_researched(TECH_BOW_SAW)) {
		mult *= 1.20;
	}
	if (player.has_researched(TECH_TWO_MAN_SAW)) {
		mult *= 1.10;
	}
	return mult;
}

double gather_rate_multiplier(const Player &player, const GameEntity &worker, const nyan::fqon_t &resource) {
	if (worker.is_fishing_ship) {
		return player.has_researched(naval::GILLNETS_TECH) ? 1.25 : 1.0;
	}
	if (resource == RES_WOOD_FQON) {
		return wood_work_multiplier(player);
	}
	if (resource == RES_GOLD_FQON) {
		double mult = 1.0;
		if (player.has_researched(TECH_GOLD_MINING)) {
			mult *= 1.15;
		}
		if (player.has_researched(TECH_GOLD_SHAFT_MINING)) {
			mult *= 1.15;
		}
		return mult;
	}
	if (resource == RES_STONE_FQON) {
		double mult = 1.0;
		if (player.has_researched(TECH_STONE_MINING)) {
			mult *= 1.15;
		}
		if (player.has_researched(TECH_STONE_SHAFT_MINING)) {
			mult *= 1.15;
		}
		return mult;
	}
	return 1.0;
}

int64_t effective_carry_capacity(const Player &player, const GameEntity &worker, const component::GatherSpec &spec) {
	int64_t cap = spec.capacity;
	if (not worker.is_fishing_ship) {
		if (player.has_researched(TECH_WHEELBARROW)) {
			cap += 3;
		}
		if (player.has_researched(TECH_HAND_CART)) {
			cap += 7;
		}
	}
	return cap;
}

int64_t active_gatherers_on(const GameState &game, entity_id_t spot_id, entity_id_t exclude_worker) {
	int64_t count = 0;
	for (const auto &[id, entity] : game.get_game_entities()) {
		if (id == exclude_worker or entity->is_dead()) {
			continue;
		}
		const auto gather = entity->try_get_component_as<component::Gather>(component::component_t::GATHER);
		if (gather and gather->target_spot_id == spot_id) {
			++count;
		}
	}
	return count;
}

double route_length(const std::vector<coord::phys3> &pts) {
	double len = 0.0;
	for (size_t i = 1; i < pts.size(); ++i) {
		len += std::hypot((pts[i].ne - pts[i - 1].ne).to_double(),
		                  (pts[i].se - pts[i - 1].se).to_double());
	}
	return len;
}

std::optional<coord::phys3> nearest_food_depot_pos(const GameState &game,
                                                   player_id_t owner,
                                                   const nyan::fqon_t &container,
                                                   const coord::phys3 &ref,
                                                   const time::time_t &at) {
	std::optional<coord::phys3> best_pos;
	double best_dist = std::numeric_limits<double>::infinity();
	for (const auto &[id, site] : game.get_game_entities()) {
		if (site->is_dead()
		    or std::ranges::find(site->drop_containers, container) == site->drop_containers.end()) {
			continue;
		}
		const auto ownership = site->try_get_component_as<component::Ownership>(component::component_t::OWNERSHIP);
		const auto build = site->try_get_component_as<component::Build>(component::component_t::BUILD);
		if (not ownership or ownership->get_owners().get(at) != owner
		    or (build and build->is_under_construction())) {
			continue;
		}
		const auto pos = position(*site, at);
		const double d = std::hypot((pos.ne - ref.ne).to_double(), (pos.se - ref.se).to_double());
		if (d < best_dist) {
			best_dist = d;
			best_pos = pos;
		}
	}
	return best_pos;
}

entity_id_t find_nearby_same_resource(GameState &game,
                                      GameEntity &worker,
                                      const component::Gather &gather,
                                      player_id_t owner,
                                      const nyan::fqon_t &resource_fqon,
                                      const coord::phys3 &ref_pos,
                                      entity_id_t exclude_id,
                                      const time::time_t &at,
                                      double max_radius = 12.0) {
	struct Candidate {
		entity_id_t id;
		double score;
	};
	std::vector<Candidate> candidates;
	const auto map = game.get_map();
	if (not map) {
		return 0;
	}
	for (const auto &[id, entity] : game.get_game_entities()) {
		if (id == exclude_id or not entity->resource_spot or entity->resource_spot->remaining <= 0) {
			continue;
		}
		if (entity->resource_spot->resource != resource_fqon) {
			continue;
		}
		if (entity->is_dead() and not entity->is_harvestable_carcass()) {
			continue;
		}
		if (entity->resource_spot->requires_hunting and not entity->is_dead()) {
			continue;
		}
		if (not gather.find_spec(entity->resource_spot->definition)) {
			continue;
		}
		if (entity->definition.ends_with(".Farm")) {
			const auto own = entity->try_get_component_as<component::Ownership>(component::component_t::OWNERSHIP);
			const auto bld = entity->try_get_component_as<component::Build>(component::component_t::BUILD);
			if (not own or own->get_owners().get(at) != owner or (bld and bld->is_under_construction())) {
				continue;
			}
		}
		if (entity->resource_spot->gatherer_limit > 0
		    and active_gatherers_on(game, id, worker.get_id()) >= entity->resource_spot->gatherer_limit) {
			continue;
		}
		const auto pos = position(*entity, at);
		const double dist = std::hypot((pos.ne - ref_pos.ne).to_double(), (pos.se - ref_pos.se).to_double());
		if (dist > max_radius) {
			continue;
		}
		// Slightly prefer already-felled trees when equidistant.
		const double bonus = entity->resource_spot->felled ? -0.5 : 0.0;
		candidates.push_back(Candidate{id, dist + bonus});
	}
	std::ranges::sort(candidates, [](const Candidate &a, const Candidate &b) {
		return std::pair{a.score, a.id} < std::pair{b.score, b.id};
	});
	const auto worker_pos = position(worker, at);
	for (const auto &cand : candidates) {
		const auto target = game.get_game_entity(cand.id);
		const auto target_pos = position(*target, at);
		if (pathfinding::is_within_work_reach(worker, worker_pos, *target, target_pos)
		    or not pathfinding::plan_work_route(*map, worker, worker_pos, *target, target_pos).empty()) {
			return cand.id;
		}
	}
	return 0;
}

bool should_remove_depleted(const GameEntity &spot) {
	if (spot.is_dead()) {
		return true;
	}
	if (spot.resource_spot and spot.resource_spot->requires_felling) {
		return true;
	}
	return spot.definition.find("Tree") != std::string::npos
	    or spot.definition.find("tree") != std::string::npos
	    or spot.definition.find("fish") != std::string::npos
	    or spot.definition.ends_with(".FishingTrap")
	    or spot.definition.ends_with(".BerryBush")
	    or spot.definition.ends_with(".GoldMine")
	    or spot.definition.ends_with(".StoneMine");
}

std::vector<coord::phys3> reserved_gather_slots(const GameState &game,
                                                const coord::phys3 &spot_pos,
                                                entity_id_t self_id,
                                                const time::time_t &at) {
	std::vector<coord::phys3> reserved;
	for (const auto &[id, other] : game.get_game_entities()) {
		if (id == self_id or other->is_dead() or other->is_embarked()) {
			continue;
		}
		const auto other_gather = other->try_get_component_as<component::Gather>(component::component_t::GATHER);
		if (not other_gather or other_gather->target_spot_id == 0) {
			continue;
		}
		const auto pos = other->try_get_component_as<component::Position>(component::component_t::POSITION);
		if (not pos) {
			continue;
		}
		const auto cur = pos->get_positions().get(at);
		const auto future = pos->get_positions().get(at + time::time_t{600});
		auto near_spot = [&](const coord::phys3 &p) {
			return std::hypot((p.ne - spot_pos.ne).to_double(), (p.se - spot_pos.se).to_double()) <= 4.0;
		};
		if (near_spot(cur)) {
			reserved.push_back(cur);
		}
		if (future != cur and near_spot(future)) {
			reserved.push_back(future);
		}
	}
	return reserved;
}

} // namespace

GatherHandler::GatherHandler(Delivery delivery) :
	OnceEventHandler{"game.gather"},
	delivery{std::move(delivery)} {}

void GatherHandler::invoke(openage::event::EventLoop &loop,
                            const std::shared_ptr<openage::event::EventEntity> &target,
                            const std::shared_ptr<openage::event::State> &state,
                            const time::time_t &time,
                            const param_map &params) {
	auto game = std::static_pointer_cast<GameState>(state);
	const auto worker_id = params.get("worker_id", entity_id_t{});
	auto spot_id = params.get("resource_id", entity_id_t{});
	if (not game->has_game_entity(worker_id)) {
		return;
	}
	auto worker = game->get_game_entity(worker_id);
	auto gather = worker->try_get_component_as<component::Gather>(component::component_t::GATHER);
	auto worker_owner = worker->try_get_component_as<component::Ownership>(component::component_t::OWNERSHIP);
	if (not gather or worker->is_dead() or worker->is_embarked() or not worker_owner
	    or not worker->has_component(component::component_t::MOVE)) {
		return;
	}
	const auto owner = worker_owner->get_owners().get(time);
	const auto player = game->get_player(owner);
	if (player->is_eliminated()) {
		return;
	}
	auto cargo = gather->get_cargo();
	auto can_deliver = [&](const GameEntity &site) {
		return not site.is_dead()
		    and std::ranges::find(site.drop_containers, cargo.container) != site.drop_containers.end();
	};
	auto owned_depot = [&](const std::shared_ptr<GameEntity> &site) {
		if (not can_deliver(*site)) {
			return false;
		}
		const auto ownership = site->try_get_component_as<component::Ownership>(component::component_t::OWNERSHIP);
		const auto build = site->try_get_component_as<component::Build>(component::component_t::BUILD);
		return ownership and ownership->get_owners().get(time) == owner
		    and (not build or not build->is_under_construction());
	};

	auto phase = params.get("phase", Phase::Start);
	const auto manual_depot_id = params.get("manual_depot", entity_id_t{0});
	if (phase == Phase::Start and manual_depot_id != 0 and spot_id == 0) {
		spot_id = gather->target_spot_id;
	}
	auto spot = (spot_id != 0 and game->has_game_entity(spot_id)) ? game->get_game_entity(spot_id) : nullptr;
	auto spec = (spot and spot->resource_spot)
	                ? gather->find_spec(spot->resource_spot->definition)
	                : std::nullopt;

	if (phase == Phase::Start) {
		const bool manual_delivery = manual_depot_id != 0;
		if ((manual_delivery and cargo.amount == 0)
		    or (not manual_delivery and (not spec or spot->resource_spot->remaining <= 0))) {
			return;
		}
		if (auto attack = worker->try_get_component_as<component::Attack>(component::component_t::ATTACK)) {
			attack->stop_attack();
		}
		++gather->order;
		++worker->construction_order;
		if (worker->building_site != 0) {
			loop.create_event("game.construction", target, state, time, {
				{"entity_id", worker->building_site}, {"worker", worker_id}, {"depart", true},
			});
			worker->building_site = 0;
		}
		system::Move::halt(worker, game, time);
		gather->target_spot_id = spot_id;
		gather->last_spot_pos.reset();
		if (spec) {
			gather->target_resource = spot->resource_spot->resource;
			gather->last_spot_pos = position(*spot, time);
		}
		if (not manual_delivery and spot and spot->resource_spot
		    and spot->resource_spot->gatherer_limit == 1) {
			for (const auto &[other_id, other] : game->get_game_entities()) {
				if (other_id == worker_id or not other or other->is_dead()) {
					continue;
				}
				auto other_gather = other->try_get_component_as<component::Gather>(
					component::component_t::GATHER);
				if (other_gather and other_gather->target_spot_id == spot_id) {
					other_gather->cancel_order();
					system::Move::halt(other, game, time);
					if (other->has_component(component::component_t::IDLE)) {
						system::Idle::idle(other, time);
					}
				}
			}
		}
		gather->retry_count = 0;
		const bool matching_cargo = spec and cargo.resource == spot->resource_spot->resource and cargo.container == spec->container
		                         and cargo.amount < effective_carry_capacity(*player, *worker, *spec);
		phase = not manual_delivery and (cargo.amount == 0 or matching_cargo) ? Phase::Seek : Phase::Return;
	}
	else if (params.get("order", uint64_t{}) != gather->order) {
		return;
	}

	auto schedule = [&](Phase next, const time::time_t &duration) {
		loop.create_event("game.gather", target, state, time + duration, {
			{"worker_id", worker_id}, {"resource_id", spot_id},
			{"phase", next}, {"order", gather->order},
		});
	};
	auto travel = [&](GameEntity &site, Phase next) {
		auto arrive = [&](const time::time_t &duration) {
			loop.create_event("game.gather", target, state, time + duration, {
				{"worker_id", worker_id}, {"resource_id", spot_id}, {"depot", site.get_id()},
				{"phase", next}, {"order", gather->order},
			});
		};
		const auto from = position(*worker, time);
		const auto center = position(site, time);
		if (pathfinding::is_within_work_reach(*worker, from, site, center)) {
			arrive(time::time_t::zero());
			return true;
		}
		std::optional<coord::phys3> bias;
		if (pathfinding::is_farm_entity(site) and spec) {
			bias = nearest_food_depot_pos(*game, owner, spec->container, center, time);
		}
		const auto reserved = (next == Phase::Harvest)
		                          ? reserved_gather_slots(*game, center, worker_id, time)
		                          : std::vector<coord::phys3>{};
		if (auto route = pathfinding::plan_work_route(*game->get_map(), *worker, from, site, center, false, reserved, bias);
		    not route.empty()) {
			auto duration = system::Move::move_along_path(worker, game, std::move(route), time);
			if (duration > time::time_t::zero()) {
				arrive(duration);
				return true;
			}
		}
		return false;
	};

	switch (phase) {
	case Phase::Seek: {
		bool valid = spec and spot->resource_spot->remaining > 0
		         and (not spot->is_dead() or spot->is_harvestable_carcass());
		if (valid and spot->resource_spot->gatherer_limit > 0
		    and active_gatherers_on(*game, spot_id, worker_id) >= spot->resource_spot->gatherer_limit) {
			valid = false;
		}
		if (valid and travel(*spot, Phase::Harvest)) {
			break;
		}
		if (cargo.amount > 0) {
			schedule(Phase::Return, time::time_t::zero());
			break;
		}
		// Auto-retarget a nearby resource of the same type if depleted, full, or unreachable.
		coord::phys3 ref_pos = spot ? position(*spot, time)
		                            : gather->last_spot_pos.value_or(position(*worker, time));
		if (not gather->target_resource.empty()) {
			const auto next_id = find_nearby_same_resource(*game, *worker, *gather, owner, gather->target_resource, ref_pos, spot_id, time);
			if (next_id != 0) {
				spot_id = next_id;
				spot = game->get_game_entity(spot_id);
				spec = gather->find_spec(spot->resource_spot->definition);
				gather->target_spot_id = spot_id;
				gather->last_spot_pos = position(*spot, time);
				if (travel(*spot, Phase::Harvest)) {
					break;
				}
			}
		}
		gather->cancel_order();
		if (worker->has_component(component::component_t::IDLE)) {
			system::Idle::idle(worker, time);
		}
		break;
	}
	case Phase::Harvest:
	case Phase::Collect: {
		if (not spec or spot->resource_spot->remaining <= 0
		    or (spot->is_dead() and not spot->is_harvestable_carcass())) {
			schedule(cargo.amount > 0 ? Phase::Return : Phase::Seek, time::time_t::zero());
			break;
		}
		const auto from = position(*worker, time);
		const auto to = position(*spot, time);
		gather->last_spot_pos = to;
		if (not pathfinding::is_within_work_reach(*worker, from, *spot, to)) {
			if (cargo.amount > 0) {
				schedule(Phase::Return, time::time_t::zero());
			}
			else if (gather->retry_count < MAX_WORK_RETRIES) {
				++gather->retry_count;
				schedule(Phase::Seek, time::time_t::from_double(0.35));
			}
			else {
				gather->cancel_order();
				if (worker->has_component(component::component_t::IDLE)) {
					system::Idle::idle(worker, time);
				}
			}
			break;
		}
		gather->retry_count = 0;
		face_target(*worker, from, to, time);

		if (spot->resource_spot->requires_hunting and not spot->is_dead()) {
			auto attack = worker->try_get_component_as<component::Attack>(component::component_t::ATTACK);
			const auto live = spot->try_get_component_as<component::Live>(component::component_t::LIVE);
			if (not attack or not live) {
				return;
			}
			worker->play_animation(attack->get_ability(), time);
			const auto damage = live->get_resistance() ? attack->get_damage_against(*live->get_resistance()) : attack->get_damage();
			loop.create_event("game.apply_discrete_effect", target, state, time, {
				{"target_id", spot_id}, {"amount", damage},
				{"attribute_fqon", attack->get_health_attribute_fqon()},
			});
			schedule(Phase::Seek, time::time_t::from_double(std::max(0.1, attack->get_cooldown())));
			break;
		}

		// Standing trees must be felled first (changing to felled stump/fallen log sprite)
		// before wood can be harvested. Felling speed scales with lumber technologies.
		if (spot->resource_spot->requires_felling and not spot->resource_spot->felled) {
			const double mult = wood_work_multiplier(*player);
			const double swing_time = 1.0 / mult;
			if (params.get("fell_strike", false)) {
				auto live = spot->try_get_component_as<component::Live>(component::component_t::LIVE);
				if (live) {
					const auto hp = live->get_attribute_value(time, ATTR_HEALTH_FQON).value_or(0);
					const int64_t next_hp = std::max<int64_t>(0, hp - 10);
					live->set_attribute(time, ATTR_HEALTH_FQON, next_hp);
					if (next_hp <= 0) {
						spot->resource_spot->felled = true;
						spot->render_felled(time, (to - from).to_angle());
					}
					else {
						if (spec->ability) {
							worker->play_animation(*spec->ability, time);
						}
						loop.create_event("game.gather", target, state, time + time::time_t::from_double(swing_time), {
							{"worker_id", worker_id}, {"resource_id", spot_id},
							{"phase", Phase::Harvest}, {"order", gather->order}, {"fell_strike", true},
						});
						break;
					}
				}
				else {
					spot->resource_spot->felled = true;
					spot->render_felled(time, (to - from).to_angle());
				}
			}
			else {
				if (spec->ability) {
					worker->play_animation(*spec->ability, time);
				}
				loop.create_event("game.gather", target, state, time + time::time_t::from_double(swing_time), {
					{"worker_id", worker_id}, {"resource_id", spot_id},
					{"phase", Phase::Harvest}, {"order", gather->order}, {"fell_strike", true},
				});
				break;
			}
		}

		const double rate = spec->rate * gather_rate_multiplier(*player, *worker, spot->resource_spot->resource);
		const int64_t capacity = effective_carry_capacity(*player, *worker, *spec);
		if (rate <= 0 or capacity <= 0) {
			gather->cancel_order();
			if (worker->has_component(component::component_t::IDLE)) {
				system::Idle::idle(worker, time);
			}
			break;
		}
		auto &resource = *spot->resource_spot;
		if (phase == Phase::Collect) {
			if (cargo.amount == 0) {
				cargo = {0, resource.resource, spec->container};
			}
			++cargo.amount;
			gather->set_cargo(cargo);
			// The event loop serializes workers competing for the last unit.
			if (--resource.remaining == 0 and should_remove_depleted(*spot)) {
				loop.create_event("game.removal", target, state, time, {{"target_id", spot_id}});
			}
		}
		else {
			if (spec->ability) {
				worker->play_animation(*spec->ability, time);
			}
			{
				const auto &res_fqon = resource.resource;
				std::string econ_cue = "econ.forage";
				if (res_fqon.ends_with(".Wood")) {
					econ_cue = "econ.chop";
				}
				else if (res_fqon.ends_with(".Gold") or res_fqon.ends_with(".Stone")) {
					econ_cue = "econ.mine";
				}
				else if (spot->definition.find("Farm") != std::string::npos) {
					econ_cue = "econ.farm";
				}
				game->emit_audio_cue(std::move(econ_cue), from, true, owner);
			}
		}
		if (resource.remaining == 0) {
			if (cargo.amount < capacity and not gather->target_resource.empty()) {
				const auto next_id = find_nearby_same_resource(
					*game, *worker, *gather, owner, gather->target_resource, to, spot_id, time);
				if (next_id != 0) {
					gather->target_spot_id = next_id;
					loop.create_event("game.gather", target, state, time, {
						{"worker_id", worker_id}, {"resource_id", next_id},
						{"phase", Phase::Seek}, {"order", gather->order},
					});
					break;
				}
			}
			if (cargo.amount > 0) {
				schedule(Phase::Return, time::time_t::zero());
			}
			else {
				gather->cancel_order();
				if (worker->has_component(component::component_t::IDLE)) {
					system::Idle::idle(worker, time);
				}
			}
		}
		else if (cargo.amount >= capacity) {
			schedule(Phase::Return, time::time_t::zero());
		}
		else {
			schedule(Phase::Collect, std::max(time::time_t::from_raw_value(1), time::time_t::from_double(1.0 / rate)));
		}
		break;
	}
	case Phase::Return:
		if (cargo.amount > 0) {
			const auto from = position(*worker, time);
			if (manual_depot_id != 0 and game->has_game_entity(manual_depot_id)) {
				const auto manual_depot = game->get_game_entity(manual_depot_id);
				if (owned_depot(manual_depot) and travel(*manual_depot, Phase::Deposit)) {
					break;
				}
			}

			// Evaluate all currently completed, owned drop-off depots (Lumber Camp,
			// Mining Camp, Mill, Town Center, Dock, etc.) after each harvest cycle.
			const auto worker_bounds = bounds_of(*worker, from);
			struct DepotCandidate {
				std::shared_ptr<GameEntity> entity;
				double edge_dist;
			};
			std::vector<DepotCandidate> depots;
			for (const auto &[id, site] : game->get_game_entities()) {
				if (owned_depot(site)) {
					const auto site_bounds = bounds_of(*site, position(*site, time));
					depots.push_back(DepotCandidate{site, pathfinding::footprint_edge_distance(worker_bounds, site_bounds)});
				}
			}
			std::ranges::sort(depots, [](const DepotCandidate &a, const DepotCandidate &b) {
				if (std::abs(a.edge_dist - b.edge_dist) > 1e-6) {
					return a.edge_dist < b.edge_dist;
				}
				return a.entity->get_id() < b.entity->get_id();
			});

			// Pick the shortest walkable route among the closest candidates.
			std::shared_ptr<GameEntity> best_depot;
			std::vector<coord::phys3> best_route;
			double best_len = std::numeric_limits<double>::infinity();
			bool immediate = false;
			const size_t top_k = std::min<size_t>(depots.size(), 3);
			for (size_t i = 0; i < top_k; ++i) {
				const auto &depot = depots[i].entity;
				const auto center = position(*depot, time);
				if (pathfinding::is_within_work_reach(*worker, from, *depot, center)) {
					best_depot = depot;
					immediate = true;
					break;
				}
				auto route = pathfinding::plan_work_route(*game->get_map(), *worker, from, *depot, center);
				if (not route.empty()) {
					const double len = route_length(route);
					if (len < best_len) {
						best_len = len;
						best_depot = depot;
						best_route = std::move(route);
					}
				}
			}
			bool dispatched = false;
			if (immediate and best_depot) {
				loop.create_event("game.gather", target, state, time, {
					{"worker_id", worker_id}, {"resource_id", spot_id}, {"depot", best_depot->get_id()},
					{"phase", Phase::Deposit}, {"order", gather->order},
				});
				dispatched = true;
			}
			else if (best_depot and not best_route.empty()) {
				const auto duration = system::Move::move_along_path(worker, game, std::move(best_route), time);
				if (duration > time::time_t::zero()) {
					loop.create_event("game.gather", target, state, time + duration, {
						{"worker_id", worker_id}, {"resource_id", spot_id}, {"depot", best_depot->get_id()},
						{"phase", Phase::Deposit}, {"order", gather->order},
					});
					dispatched = true;
				}
			}
			else {
				for (size_t i = top_k; i < depots.size(); ++i) {
					if (travel(*depots[i].entity, Phase::Deposit)) {
						dispatched = true;
						break;
					}
				}
			}
			if (not dispatched) {
				if (not depots.empty() and gather->retry_count < MAX_WORK_RETRIES) {
					++gather->retry_count;
					schedule(Phase::Return, time::time_t::from_double(0.35));
				}
				else {
					gather->cancel_order();
					if (worker->has_component(component::component_t::IDLE)) {
						system::Idle::idle(worker, time);
					}
				}
			}
		}
		break;
	case Phase::Deposit: {
		const auto depot_id = params.get("depot", entity_id_t{});
		const auto depot = game->has_game_entity(depot_id) ? game->get_game_entity(depot_id) : nullptr;
		if (not depot or not owned_depot(depot)) {
			schedule(Phase::Return, time::time_t::zero());
			break;
		}
		const auto from = position(*worker, time);
		const auto depot_pos = position(*depot, time);
		if (not pathfinding::is_within_work_reach(*worker, from, *depot, depot_pos)) {
			if (gather->retry_count < MAX_WORK_RETRIES) {
				++gather->retry_count;
				schedule(Phase::Return, time::time_t::from_double(0.35));
			}
			break;
		}
		if (cargo.amount > 0) {
			face_target(*worker, from, depot_pos, time);
			player->add_resource(cargo.resource, cargo.amount);
			gather->set_cargo({});
			gather->retry_count = 0;
			this->delivery(*game, owner, time);
			if (spot_id != 0) {
				schedule(Phase::Seek, time::time_t::zero());
			}
			else {
				gather->cancel_order();
				if (worker->has_component(component::component_t::IDLE)) {
					system::Idle::idle(worker, time);
				}
			}
		}
		break;
	}
	case Phase::Start:
		break;
	}
}

void GatherHandler::setup_event(const std::shared_ptr<openage::event::Event> &,
                                const std::shared_ptr<openage::event::State> &) {}

time::time_t GatherHandler::predict_invoke_time(
	const std::shared_ptr<openage::event::EventEntity> &,
	const std::shared_ptr<openage::event::State> &,
	const time::time_t &at) {
	return at;
}

} // namespace openage::gamestate::event
