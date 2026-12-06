// Copyright 2026 the openage authors. See copying.md for legal info.

#include "construction.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <vector>

#include "event/event_loop.h"
#include "gamestate/component/api/build.h"
#include "gamestate/component/api/gather.h"
#include "gamestate/component/api/live.h"
#include "gamestate/component/internal/ownership.h"
#include "gamestate/component/internal/position.h"
#include "gamestate/game_entity.h"
#include "gamestate/game_state.h"
#include "gamestate/player.h"
#include "gamestate/system/idle.h"
#include "gamestate/system/move.h"
#include "pathfinding/work_approach.h"
#include "testing/testing.h"

namespace openage::gamestate::event {

namespace {

const nyan::fqon_t health = "de2_base.data.util.attribute.types.Health";
const nyan::fqon_t TECH_TREADMILL_CRANE = "de2_base.data.tech.generic.treadmill_crane.treadmill_crane.TreadmillCrane";
const nyan::fqon_t RES_WOOD = "de2_base.data.util.resource.types.Wood";
const nyan::fqon_t RES_FOOD = "de2_base.data.util.resource.types.Food";
const nyan::fqon_t RES_GOLD = "de2_base.data.util.resource.types.Gold";
const nyan::fqon_t RES_STONE = "de2_base.data.util.resource.types.Stone";

time::time_t construction_delay(double seconds) {
	const auto raw = std::max<int64_t>(1, static_cast<int64_t>(std::ceil(seconds * time::time_t{1}.get_raw_value())));
	return time::time_t::from_raw_value(raw);
}

double crane_multiplier(const GameState &game, GameEntity &site, const time::time_t &at) {
	const auto ownership = site.try_get_component_as<component::Ownership>(component::component_t::OWNERSHIP);
	if (not ownership) {
		return 1.0;
	}
	const auto owner = ownership->get_owners().get(at);
	if (not game.get_players().contains(owner)) {
		return 1.0;
	}
	return game.get_player(owner)->has_researched(TECH_TREADMILL_CRANE) ? 1.20 : 1.0;
}

void apply_progress(GameEntity &entity, component::Build &build, double next_exact, const time::time_t &time) {
	const auto clamped = std::clamp(next_exact, build.exact_progress, 100.0);
	const auto new_progress = static_cast<int64_t>(std::floor(clamped + 1e-9));
	if (new_progress > build.get_progress()) {
		auto live = entity.try_get_component_as<component::Live>(component::component_t::LIVE);
		if (live) {
			const auto hp = live->get_attribute_value(time, health);
			const auto max_hp = live->get_attribute_max(health);
			if (hp and max_hp) {
				const auto previous = std::max<int64_t>(1, *max_hp * build.get_progress() / 100);
				const auto new_value = std::max<int64_t>(1, *max_hp * new_progress / 100);
				live->set_attribute(time, health, std::min(*max_hp, *hp + new_value - previous));
			}
		}
		build.set_progress(new_progress);
		if (entity.has_component(component::component_t::IDLE)) {
			system::Idle::idle(std::shared_ptr<GameEntity>(&entity, [](GameEntity *) {}), time);
		}
	}
	build.exact_progress = clamped;
}

void advance_builders(GameState &game, GameEntity &site, component::Build &build, const time::time_t &time) {
	std::erase_if(build.active_builders, [&](entity_id_t worker_id) {
		if (not game.has_game_entity(worker_id)) {
			return true;
		}
		const auto worker = game.get_game_entity(worker_id);
		const auto assigned = build.assignments.find(worker_id);
		return worker->is_dead() or assigned == build.assignments.end()
		    or worker->construction_order != assigned->second;
	});
	if (time > build.last_update and not build.active_builders.empty()
	    and build.build_seconds > 0.0 and build.exact_progress < 100.0) {
		const bool was_under_construction = build.is_under_construction();
		const double dt = (time - build.last_update).to_double();
		const double aegis_mult = game.fast_actions() ? 100.0 : 1.0;
		const double tech_mult = crane_multiplier(game, site, time);
		const double multiplier = ((static_cast<double>(build.active_builders.size()) + 2.0) / 3.0) * aegis_mult * tech_mult;
		const double delta = 100.0 * dt * multiplier / build.build_seconds;
		apply_progress(site, build, build.exact_progress + delta, time);
		if (auto pos_comp = site.try_get_component_as<component::Position>(component::component_t::POSITION)) {
			auto site_pos = pos_comp->get_positions().get(time);
			if (was_under_construction and not build.is_under_construction()) {
				game.emit_audio_cue("building.construct", site_pos, true, 0);
			}
			else {
				game.emit_audio_cue("econ.build", site_pos, true, 0);
			}
		}
		if (was_under_construction and not build.is_under_construction()) {
			game.invalidate_economies();
		}
	}
	build.last_update = time;
}

void schedule_next(openage::event::EventLoop &loop,
                   const std::shared_ptr<openage::event::EventEntity> &target,
                   const std::shared_ptr<openage::event::State> &state,
                   const GameState &game,
                   GameEntity &site,
                   entity_id_t site_id,
                   component::Build &build,
                   const time::time_t &time) {
	if (build.active_builders.empty() or build.build_seconds <= 0.0 or build.get_progress() >= 100) {
		return;
	}
	int64_t next_target = 100;
	for (int64_t milestone : {25, 50, 75, 100}) {
		if (static_cast<double>(milestone) > build.exact_progress + 1e-6) {
			next_target = milestone;
			break;
		}
	}
	const double aegis_mult = game.fast_actions() ? 100.0 : 1.0;
	const double tech_mult = crane_multiplier(game, site, time);
	const double multiplier = ((static_cast<double>(build.active_builders.size()) + 2.0) / 3.0) * aegis_mult * tech_mult;
	const double rate = 100.0 * multiplier / build.build_seconds;
	const double delay = std::max(0.0, (static_cast<double>(next_target) - build.exact_progress) / rate);
	// Rounding down can repeatedly schedule the same unfinished milestone
	// at the current timestamp, preventing simulation time from advancing.
	const auto gen = ++build.schedule_gen;
	loop.create_event("game.construction", target, state, time + construction_delay(delay), {
		{"entity_id", site_id}, {"gen", gen},
	});
}

entity_id_t find_auto_gather_target(const GameState &game,
                                    GameEntity &site,
                                    const component::Gather &gather,
                                    const time::time_t &time) {
	const auto site_pos = site.try_get_component_as<component::Position>(component::component_t::POSITION)->get_positions().get(time);
	std::vector<nyan::fqon_t> wanted;
	if (site.definition.ends_with(".LumberCamp")) {
		wanted = {RES_WOOD};
	}
	else if (site.definition.ends_with(".MiningCamp")) {
		wanted = {RES_GOLD, RES_STONE};
	}
	else if (site.definition.ends_with(".Mill")) {
		wanted = {RES_FOOD};
	}
	else {
		return 0;
	}
	entity_id_t best_id = 0;
	double best_dist = std::numeric_limits<double>::infinity();
	for (const auto &[id, candidate] : game.get_game_entities()) {
		if (not candidate->resource_spot or candidate->resource_spot->remaining <= 0) {
			continue;
		}
		if (candidate->is_dead() and not candidate->is_harvestable_carcass()) {
			continue;
		}
		if (candidate->resource_spot->requires_hunting and not candidate->is_dead()) {
			continue;
		}
		if (std::ranges::find(wanted, candidate->resource_spot->resource) == wanted.end()) {
			continue;
		}
		if (not gather.find_spec(candidate->resource_spot->definition)) {
			continue;
		}
		const auto pos = candidate->try_get_component_as<component::Position>(component::component_t::POSITION)->get_positions().get(time);
		const double d = std::hypot((pos.ne - site_pos.ne).to_double(), (pos.se - site_pos.se).to_double());
		if (d <= 8.0 and (d < best_dist or (d == best_dist and id < best_id))) {
			best_dist = d;
			best_id = id;
		}
	}
	return best_id;
}

} // namespace

ConstructionHandler::ConstructionHandler() :
	OnceEventHandler{"game.construction"} {}

void ConstructionHandler::invoke(openage::event::EventLoop &loop,
                                  const std::shared_ptr<openage::event::EventEntity> &target,
                                  const std::shared_ptr<openage::event::State> &state,
                                  const time::time_t &time,
                                  const param_map &params) {
	auto game = std::static_pointer_cast<GameState>(state);
	auto id = params.get("entity_id", entity_id_t{});
	if (not game->has_game_entity(id)) {
		return;
	}
	auto entity = game->get_game_entity(id);
	auto build = entity->try_get_component_as<component::Build>(component::component_t::BUILD);
	if (entity->is_dead() or not build) {
		return;
	}
	if (params.get("depart", false)) {
		const auto worker_id = params.get("worker", entity_id_t{});
		advance_builders(*game, *entity, *build, time);
		build->active_builders.erase(worker_id);
		build->assignments.erase(worker_id);
		schedule_next(loop, target, state, *game, *entity, id, *build, time);
		return;
	}
	if (params.check_type<entity_id_t>("worker")) {
		const auto worker_id = params.get("worker", entity_id_t{});
		if (not game->has_game_entity(worker_id)) {
			return;
		}
		const auto worker = game->get_game_entity(worker_id);
		const auto assigned = build->assignments.find(worker_id);
		if (worker->is_dead() or not worker->construct_ability
		    or worker->construction_order != params.get("order", uint64_t{})
		    or assigned == build->assignments.end() or assigned->second != worker->construction_order) {
			return;
		}
		if (params.get("arrive", false)) {
			advance_builders(*game, *entity, *build, time);
			if (build->get_progress() >= 100) {
				if (worker->has_component(component::component_t::IDLE)) {
					system::Idle::idle(worker, time);
				}
				worker->building_site = 0;
				return;
			}
			const auto worker_pos = worker->try_get_component_as<component::Position>(component::component_t::POSITION)->get_positions().get(time);
			const auto site_pos = entity->try_get_component_as<component::Position>(component::component_t::POSITION)->get_positions().get(time);
			if (not pathfinding::is_within_work_reach(*worker, worker_pos, *entity, site_pos, true)) {
				const auto retry = params.get("retry", uint32_t{0});
				if (retry < 8 and game->get_map()) {
					auto route = pathfinding::plan_work_route(*game->get_map(), *worker, worker_pos, *entity, site_pos, true);
					time::time_t delay = time::time_t::from_double(0.35);
					if (not route.empty()) {
						const auto move_dur = system::Move::move_along_path(worker, game, std::move(route), time);
						if (move_dur > time::time_t::zero()) {
							delay = move_dur;
						}
					}
					loop.create_event("game.construction", target, state, time + delay, {
						{"entity_id", id}, {"worker", worker_id},
						{"order", worker->construction_order}, {"arrive", true}, {"retry", retry + 1},
					});
					return;
				}
			}
			const auto dir = site_pos - worker_pos;
			if (dir.length() > 0) {
				worker->try_get_component_as<component::Position>(component::component_t::POSITION)->set_angle(time, dir.to_angle());
			}
			build->active_builders.insert(worker_id);
			worker->play_animation(*worker->construct_ability, time);
			schedule_next(loop, target, state, *game, *entity, id, *build, time);
			return;
		}
	}
	if (params.check_type<uint64_t>("gen")) {
		if (params.get("gen", uint64_t{}) != build->schedule_gen) {
			return;
		}
		advance_builders(*game, *entity, *build, time);
		if (build->get_progress() >= 100) {
			bool farm_assigned = false;
			for (const auto worker_id : build->active_builders) {
				if (game->has_game_entity(worker_id)) {
					const auto worker = game->get_game_entity(worker_id);
					worker->building_site = 0;
					const auto gather = worker->try_get_component_as<component::Gather>(component::component_t::GATHER);
					entity_id_t auto_target = 0;
					if (gather and entity->definition.ends_with(".Farm") and not farm_assigned) {
						auto_target = id;
						farm_assigned = true;
					}
					else if (gather) {
						auto_target = find_auto_gather_target(*game, *entity, *gather, time);
					}
					if (auto_target != 0) {
						loop.create_event("game.gather", target, state, time, {
							{"worker_id", worker_id}, {"resource_id", auto_target},
						});
					}
					else if (worker->has_component(component::component_t::IDLE)) {
						system::Idle::idle(worker, time);
					}
				}
			}
			build->active_builders.clear();
			build->assignments.clear();
			if (auto live = entity->try_get_component_as<component::Live>(component::component_t::LIVE)) {
				auto hp = live->get_attribute_value(time, health);
				auto max_hp = live->get_attribute_max(health);
				if (hp and max_hp) {
					entity->render_damage(time, *max_hp, *hp, *max_hp);
				}
			}
		}
		else {
			schedule_next(loop, target, state, *game, *entity, id, *build, time);
		}
		return;
	}
	auto progress = params.get("progress", int64_t{});
	if (progress < 0 or progress > 100 or progress <= build->get_progress()) {
		return;
	}
	const bool was_under_construction = build->is_under_construction();
	apply_progress(*entity, *build, static_cast<double>(progress), time);
	if (was_under_construction and not build->is_under_construction()) {
		game->invalidate_economies();
	}
	if (progress == 100) {
		if (auto live = entity->try_get_component_as<component::Live>(component::component_t::LIVE)) {
			auto hp = live->get_attribute_value(time, health);
			auto max_hp = live->get_attribute_max(health);
			if (hp and max_hp) {
				entity->render_damage(time, *max_hp, *hp, *max_hp);
			}
		}
	}
}

void ConstructionHandler::setup_event(const std::shared_ptr<openage::event::Event> &,
                                       const std::shared_ptr<openage::event::State> &) {}

time::time_t ConstructionHandler::predict_invoke_time(
	const std::shared_ptr<openage::event::EventEntity> &,
	const std::shared_ptr<openage::event::State> &,
	const time::time_t &at) {
	return at;
}

namespace tests {

/** A remaining milestone smaller than one time quantum must still advance time. */
void construction_schedule() {
	TESTEQUALS(construction_delay(0).get_raw_value(), 1);
	TESTEQUALS(construction_delay(1e-12).get_raw_value(), 1);
	TESTEQUALS(construction_delay(1).get_raw_value(), time::time_t{1}.get_raw_value());
	TESTEQUALS(construction_delay(0.1).get_raw_value(), 6554);
}

} // namespace tests

} // namespace openage::gamestate::event
