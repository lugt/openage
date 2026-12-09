// Copyright 2026+ the openage authors. See copying.md for legal info.

module;

#include <algorithm>
#include <array>
#include <cstdlib>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <ranges>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "coord/tile.h"
#include "error/error.h"
#include "gamestate/api/util.h"
#include "gamestate/component/api/attack.h"
#include "gamestate/component/api/build.h"
#include "gamestate/component/api/gather.h"
#include "gamestate/component/api/live.h"
#include "gamestate/component/types.h"
#include "gamestate/event/economy_action.h"
#include "gamestate/game_entity.h"
#include "gamestate/game_state.h"
#include "gamestate/map.h"
#include "gamestate/player.h"
#include "gamestate/types.h"
#include "gamestate/visibility.h"
#include "pathfinding/grid_astar.h"
#include "testing/testing.h"
#include "time/time.h"

export module openage.gamestate.ai.policy;

import nyan;
import openage.gamestate.ai.checkpoint;
import openage.gamestate.ai.types;
import openage.gamestate.ai.telemetry;
import openage.gamestate.ai.blackboard;
import openage.gamestate.ai.mission;
import openage.gamestate.ai.economy;
import openage.gamestate.ai.commerce;
import openage.gamestate.ai.military;

namespace openage::gamestate::ai {
namespace {

using component::component_t;

std::optional<std::pair<int64_t, int64_t>> find_build_tile(
	const GameState &game,
	const VisibilitySnapshot &view,
	const coord::tile &home,
	const std::set<std::pair<int64_t, int64_t>> &used,
	int clearance = 1) {
	const auto navigation = game.get_map()->get_navigation_service();
	if (not navigation or not navigation->grid()) {
		return std::nullopt;
	}
	const auto &grid = *navigation->grid();
	for (int ring = 1; ring <= 6; ++ring) {
		for (int dx = -ring; dx <= ring; ++dx) {
			for (int dy = -ring; dy <= ring; ++dy) {
				if (std::max(std::abs(dx), std::abs(dy)) != ring) {
					continue;
				}
				const int64_t x = home.ne + dx * 3;
				const int64_t y = home.se + dy * 3;
				if (x - clearance < 1 or y - clearance < 1
				    or x + clearance + 1 >= static_cast<int64_t>(view.width)
				    or y + clearance + 1 >= static_cast<int64_t>(view.height)) {
					continue;
				}
				const bool reserved = std::ranges::any_of(used, [&](const auto &pos) {
					return std::max(std::abs(pos.first - x), std::abs(pos.second - y)) <= clearance + 1;
				});
				if (reserved) {
					continue;
				}
				bool clear = true;
				for (int ox = -clearance; ox <= clearance and clear; ++ox) {
					for (int oy = -clearance; oy <= clearance; ++oy) {
						if (view.at(x + ox, y + oy) == TileVisibility::Unexplored
						    or not grid.is_walkable({static_cast<int>(x + ox), static_cast<int>(y + oy)})) {
							clear = false;
							break;
						}
					}
				}
				if (clear) {
					return std::pair<int64_t, int64_t>{x, y};
				}
			}
		}
	}
	return std::nullopt;
}

bool has_unseen_resource_deficit(const Stockpile &deficit, const WorldObservation &obs) {
	auto has_safe_type = [&](std::string_view fqon) {
		return std::ranges::any_of(obs.safe_resources, [&](const auto &candidate) {
			return candidate.first->resource_spot->resource == fqon;
		});
	};
	return (deficit.food > 0 and not has_safe_type(FOOD_FQON))
	    or (deficit.wood > 0 and not has_safe_type(WOOD_FQON))
	    or (deficit.gold > 0 and not has_safe_type(GOLD_FQON))
	    or (deficit.stone > 0 and not has_safe_type(STONE_FQON));
}

template <typename IsAssigned>
std::vector<std::shared_ptr<GameEntity>> collect_unassigned_gatherers(
	const std::vector<std::shared_ptr<GameEntity>> &owned,
	const std::map<entity_id_t, time::time_t> &cooldown,
	time::time_t at,
	IsAssigned &&is_assigned) {
	std::vector<std::shared_ptr<GameEntity>> idle_workers;
	for (const auto &entity : owned) {
		const auto id = entity->get_id();
		if (entity->has_component(component_t::GATHER) and not entity->resource_spot
		    and entity->building_site == 0 and not is_assigned(id)
		    and (not cooldown.contains(id) or cooldown.at(id) <= at)
		    and entity->has_component(component_t::MOVE)
		    and entity->has_component(component_t::COMMANDQUEUE)) {
			idle_workers.push_back(entity);
		}
	}
	return idle_workers;
}

} // namespace
} // namespace openage::gamestate::ai

export namespace openage::gamestate::ai {

struct PolicyContext {
	const Profile &settings;
	GameState &game;
	const VisibilitySnapshot &view;
	const WorldObservation &obs;
	event::EconomyActionHandler &production;
	Telemetry &telemetry;
	uint64_t &random;
	const std::set<player_id_t> &computer_players;
	time::time_t at;
	MissionDirector *mission = nullptr;
};

class StrategyPolicy {
public:
	virtual ~StrategyPolicy() = default;
	virtual std::string_view name() const = 0;
	virtual std::optional<Order> choose(PolicyContext &ctx) = 0;
	virtual void on_dispatch(const Order &order, const DispatchOutcome &outcome, time::time_t at) = 0;
	virtual void on_order_committed(const Order &order, const GameState &game, time::time_t at) = 0;
	virtual void save_checkpoint(CheckpointArchive<false> &ar) = 0;
	virtual void load_checkpoint(CheckpointArchive<true> &ar, const std::map<entity_id_t, entity_id_t> &ids) = 0;
	virtual time::time_t visibility_max_age() const { return time::time_t::zero(); }
	virtual bool uses_adaptive_scheduling() const { return false; }
	virtual int64_t next_idle_delay_ms(int consecutive_idle) const {
		(void)consecutive_idle;
		return 250;
	}
};

class BaselinePolicy final : public StrategyPolicy {
public:
	void save_checkpoint(CheckpointArchive<false> &ar) override { this->checkpoint(ar); }

	void load_checkpoint(CheckpointArchive<true> &ar, const std::map<entity_id_t, entity_id_t> &ids) override {
		this->checkpoint(ar);
		remap_checkpoint_keys(this->cooldown, ids);
		std::erase_if(this->gathering, [&ids](const auto &entry) { return not ids.contains(entry.second.first); });
		for (auto &[worker, target] : this->gathering) {
			target.first = ids.at(target.first);
		}
		remap_checkpoint_keys(this->gathering, ids);
	}
	std::string_view name() const override {
		return "baseline";
	}

	void on_dispatch(const Order & /* order */, const DispatchOutcome & /* outcome */, time::time_t /* at */) override {}

	void on_order_committed(const Order &order, const GameState &game, time::time_t at) override {
		for (const auto actor_id : order.all_actors()) {
			this->gathering.erase(actor_id);
			if (order.kind == "GATHER" and game.has_game_entity(order.target)) {
				this->gathering.insert_or_assign(
					actor_id, std::pair{order.target, position_of(*game.get_game_entity(order.target), at)});
			}
			this->cooldown[actor_id] = at + time::time_t{10};
		}
	}

	std::optional<Order> choose(PolicyContext &ctx) override {
		auto &game = ctx.game;
		const auto &view = ctx.view;
		const auto &obs = ctx.obs;
		const auto &settings = ctx.settings;
		const auto at = ctx.at;
		const auto &owned = obs.owned;
		const auto &enemies = obs.enemies;
		const auto &safe_resources = obs.safe_resources;

		std::erase_if(this->cooldown, [&](const auto &entry) {
			return not game.has_game_entity(entry.first) or game.get_game_entity(entry.first)->is_dead();
		});
		std::erase_if(this->gathering, [&](const auto &entry) {
			return not game.has_game_entity(entry.first) or game.get_game_entity(entry.first)->is_dead();
		});
		this->avail_cache.sync_epoch(game.get_structure_epoch());
		if (at < this->last_cache_clear_at or (at - this->last_cache_clear_at) >= time::time_t{5}) {
			this->avail_cache.clear();
			this->last_cache_clear_at = at;
		}

		const auto player = game.get_player(settings.player);
		ENSURE(player != nullptr, "AI player missing from GameState.");
		const auto economy = game.player_economy(settings.player);
		const auto workers = std::ranges::count_if(owned, [](const auto &entity) {
			return entity->has_component(component_t::GATHER);
		});
		const auto army = std::ranges::count_if(owned, [](const auto &entity) {
			return entity->has_component(component_t::ATTACK) and not entity->has_component(component_t::GATHER);
		});

		const nyan::fqon_t food_fqon{"de2_base.data.util.resource.types.Food"};
		const nyan::fqon_t wood_fqon{"de2_base.data.util.resource.types.Wood"};
		const nyan::fqon_t gold_fqon{"de2_base.data.util.resource.types.Gold"};
		const nyan::fqon_t stone_fqon{"de2_base.data.util.resource.types.Stone"};

		const MissionDirective *mission_dir =
			(ctx.mission and ctx.mission->directive().has_active_task) ? &ctx.mission->directive() : nullptr;
		const bool mission_tactical = mission_dir != nullptr
		                          and (mission_dir->kind == MissionTaskKind::MoveToArea
		                               or mission_dir->kind == MissionTaskKind::DestroyTarget
		                               or mission_dir->kind == MissionTaskKind::DefendArea);
		const bool mission_pure_military = mission_tactical
		                               and (mission_dir->allow_economy == false or workers == 0);
		const bool mission_collect = mission_dir != nullptr
		                         and mission_dir->kind == MissionTaskKind::CollectResources;
		const bool mission_build = mission_dir != nullptr
		                       and mission_dir->kind == MissionTaskKind::BuildStructures;
		const bool mission_train = mission_dir != nullptr
		                       and mission_dir->kind == MissionTaskKind::TrainUnits;
		int64_t existing_matching = 0;
		if (mission_build or mission_train) {
			for (const auto &entity : owned) {
				if (entity->definition.ends_with(mission_dir->subject_suffix)) {
					++existing_matching;
				}
			}
		}
		const int64_t mission_remaining =
			(mission_build or mission_train)
			? std::max<int64_t>(0, mission_dir->target_count - existing_matching)
			: 0;

		if (mission_pure_military) {
			Telemetry::ScopedPhase timer{ctx.telemetry, PerfPhase::Military};
			if (mission_dir->tactical_ready) {
				if (auto order = ctx.mission->propose_tactical_order(game, view, obs, this->cooldown, at)) {
					return order;
				}
			}
			if (not mission_dir->allow_scouting.value_or(false)) {
				return std::nullopt;
			}
		}

		std::map<nyan::fqon_t, int64_t> demand;
		std::map<nyan::fqon_t, int64_t> assigned;
		bool has_safe_food = false;
		bool has_safe_non_farm_food = false;
		{
			Telemetry::ScopedPhase timer{ctx.telemetry, PerfPhase::EconomyGather};
			for (const auto &entity : owned) {
				for (const auto &option : entity->action_options) {
					if ((option.kind == ActionKind::Train or option.kind == ActionKind::Build)
					    and this->avail_cache.check(option, game, *player, at)) {
						for (const auto &[resource, amount] : option.cost) {
							demand[resource] = std::max(demand[resource], amount * 2);
						}
					}
				}
			}
			if (mission_collect and mission_dir->resource_targets) {
				demand.clear();
				if (mission_dir->resource_targets->food > 0) {
					demand[food_fqon] = mission_dir->resource_targets->food;
				}
				if (mission_dir->resource_targets->wood > 0) {
					demand[wood_fqon] = mission_dir->resource_targets->wood;
				}
				if (mission_dir->resource_targets->gold > 0) {
					demand[gold_fqon] = mission_dir->resource_targets->gold;
				}
				if (mission_dir->resource_targets->stone > 0) {
					demand[stone_fqon] = mission_dir->resource_targets->stone;
				}
			}
			if ((mission_build or mission_train) and mission_remaining > 0) {
				const auto want_kind = mission_build ? ActionKind::Build : ActionKind::Train;
				const int64_t mult = mission_train ? mission_remaining : 1;
				bool matched = false;
				for (const auto &entity : owned) {
					for (const auto &option : entity->action_options) {
						if (option.kind == want_kind and option.subject.ends_with(mission_dir->subject_suffix)
						    and this->avail_cache.check(option, game, *player, at)) {
							demand.clear();
							for (const auto &[resource, amount] : option.cost) {
								demand[resource] = std::max(demand[resource], amount * mult);
							}
							matched = true;
							break;
						}
					}
					if (matched) {
						break;
					}
				}
			}
			if (not mission_collect and settings.economy_buildings) {
				if (workers < settings.workers) {
					demand[food_fqon] = std::max<int64_t>(demand[food_fqon], 600);
				}
				if (workers >= 10) {
					demand[gold_fqon] = std::max<int64_t>(demand[gold_fqon], 300);
				}
			}
			for (const auto &[worker, assignment] : this->gathering) {
				(void)worker;
				const auto spot = assignment.first;
				if (view.contains(spot) and game.has_game_entity(spot) and game.get_game_entity(spot)->resource_spot) {
					++assigned[game.get_game_entity(spot)->resource_spot->resource];
				}
			}
			for (const auto &candidate : safe_resources) {
				if (candidate.first->resource_spot->resource == food_fqon) {
					has_safe_food = true;
					if (not candidate.first->definition.ends_with(".Farm")) {
						has_safe_non_farm_food = true;
						break;
					}
				}
			}
			if (mission_collect) {
				for (auto it = this->gathering.begin(); it != this->gathering.end();) {
					if (this->cooldown.contains(it->first) and this->cooldown.at(it->first) > at) {
						++it;
						continue;
					}
					const auto spot = it->second.first;
					nyan::fqon_t res_type;
					if (game.has_game_entity(spot) and game.get_game_entity(spot)->resource_spot) {
						res_type = game.get_game_entity(spot)->resource_spot->resource;
					}
					const int64_t def = std::max<int64_t>(0, demand[res_type] - player->get_resource(res_type));
					if (def <= 0) {
						if (not res_type.empty() and assigned[res_type] > 0) {
							--assigned[res_type];
						}
						it = this->gathering.erase(it);
					}
					else {
						++it;
					}
				}
			}
			else if (settings.economy_buildings and workers < settings.workers
			         and player->get_resource(food_fqon) < 100 and assigned[food_fqon] == 0 and has_safe_food) {
				int reassigned = 0;
				for (auto it = this->gathering.begin(); it != this->gathering.end() and reassigned < 2;) {
					const auto spot = it->second.first;
					nyan::fqon_t res_type;
					if (game.has_game_entity(spot) and game.get_game_entity(spot)->resource_spot) {
						res_type = game.get_game_entity(spot)->resource_spot->resource;
					}
					if (res_type != food_fqon) {
						if (not res_type.empty() and assigned[res_type] > 0) {
							--assigned[res_type];
						}
						it = this->gathering.erase(it);
						++reassigned;
					}
					else {
						++it;
					}
				}
			}
		}

		int64_t tc_count = 0;
		bool farm_under_construction = false;
		bool tc_build_available = false;
		bool age_building_needed = false;
		std::optional<coord::tile> tc_tile;
		{
			Telemetry::ScopedPhase timer{ctx.telemetry, PerfPhase::Build};
			if (settings.economy_buildings) {
				bool has_blacksmith = false;
				bool has_market = false;
				bool age_building_available = false;
				for (const auto &unit : owned) {
					if (unit->definition.ends_with(".TownCenter")) {
						++tc_count;
						if (not tc_tile) {
							tc_tile = position_of(*unit, at).to_tile();
						}
					}
					else if (unit->definition.ends_with(".Blacksmith")) {
						has_blacksmith = true;
					}
					else if (unit->definition.ends_with(".Market")) {
						has_market = true;
					}
					else if (unit->definition.ends_with(".Farm")) {
						const auto build = unit->try_get_component_as<component::Build>(component_t::BUILD);
						if (build and build->is_under_construction()) {
							farm_under_construction = true;
						}
					}
					if (unit->construct_ability) {
						for (const auto &option : unit->action_options) {
							if (option.kind != ActionKind::Build) {
								continue;
							}
							if (not tc_build_available and option.subject.ends_with(".TownCenter")
							    and this->avail_cache.check(option, game, *player, at)) {
								tc_build_available = true;
							}
							if (not age_building_available
							    and (option.subject.ends_with(".Blacksmith") or option.subject.ends_with(".Market"))
							    and this->avail_cache.check(option, game, *player, at)) {
								age_building_available = true;
							}
						}
					}
				}
				age_building_needed = workers >= 8 and age_building_available and (not has_blacksmith or not has_market);
			}
		}
		const bool saving_for_tc = settings.economy_buildings
		                        and workers < settings.workers
		                        and tc_count < 3
		                        and player->get_resource(stone_fqon) >= 100
		                        and tc_build_available;
		auto nearest = [&](const auto &entity, const auto &candidates) {
			return std::ranges::min_element(candidates, [&](const auto &a, const auto &b) {
				return manhattan_distance(position_of(*entity, at), position_of(*a, at))
				     < manhattan_distance(position_of(*entity, at), position_of(*b, at));
			});
		};
		if (mission_tactical and mission_dir->tactical_ready) {
			if (auto order = ctx.mission->propose_tactical_order(game, view, obs, this->cooldown, at)) {
				return order;
			}
		}
		const bool mission_eco_override = mission_collect or mission_build or mission_train;
		const bool allow_optional_spending = not mission_dir
		                                  or (mission_dir->allow_economy.value_or(not mission_eco_override));
		for (const auto &entity : owned) {
			const auto id = entity->get_id();
			if (this->cooldown.contains(id) and this->cooldown.at(id) > at) {
				continue;
			}
			if (entity->building_site != 0) {
				continue;
			}
			const auto attack = entity->try_get_component_as<component::Attack>(component_t::ATTACK);
			const auto live = entity->try_get_component_as<component::Live>(component_t::LIVE);
			{
				Telemetry::ScopedPhase timer{ctx.telemetry, PerfPhase::Military};
				if (settings.retreat and attack and live and not enemies.empty()
				    and (not mission_pure_military or tc_count > 0)) {
					const auto hp = live->get_attribute_value(at, "de2_base.data.util.attribute.types.Health");
					const auto maximum = live->get_attribute_max("de2_base.data.util.attribute.types.Health");
					if (hp and maximum and *hp * 3 < *maximum) {
						const auto home = std::ranges::find_if(owned, [](const auto &unit) {
							return unit->has_component(component_t::BUILD);
						});
						if (home != owned.end()
						    and manhattan_distance(position_of(*entity, at), position_of(**home, at)) > coord::phys_t{3}.get_raw_value()) {
							return Order{"MOVE", id, {}, 0, {}, position_of(**home, at)};
						}
					}
				}
				if (attack and not attack->is_active() and not entity->has_component(component_t::GATHER) and not enemies.empty()) {
					const auto enemy = *nearest(entity, enemies);
					const auto range = manhattan_distance(position_of(*entity, at), position_of(*enemy, at));
					if (settings.attacks or (settings.defense and range < coord::phys_t{8}.get_raw_value())) {
						return Order{"ATTACK", id, {}, enemy->get_id()};
					}
				}
			}
			if (attack and attack->is_active()) {
				continue;
			}
			if ((settings.construction or mission_build) and allow_optional_spending == false and not mission_build and not mission_train) {
				// Skip optional construction during strict CollectResources unless explicitly allowed.
			}
			else if ((settings.construction or mission_build or mission_train) and entity->construct_ability) {
				Telemetry::ScopedPhase timer{ctx.telemetry, PerfPhase::Build};
				auto try_build = [&](auto &&predicate, int clearance) -> std::optional<Order> {
					if (this->build_retry_at.contains(clearance) and this->build_retry_at.at(clearance) > at) {
						return std::nullopt;
					}
					const auto opt = std::ranges::find_if(entity->action_options, [&](const auto &option) {
						return option.kind == ActionKind::Build and predicate(option.subject);
					});
					if (opt != entity->action_options.end()
					    and this->avail_cache.check(*opt, game, *player, at)
					    and std::ranges::all_of(opt->cost, [&](const auto &cost) { return player->has_enough(cost.first, cost.second); })) {
						auto tile = find_build_tile(game, view, position_of(*entity, at).to_tile(), this->building_tiles, clearance);
						if (not tile and tc_tile) {
							tile = find_build_tile(game, view, *tc_tile, this->building_tiles, clearance);
						}
						if (tile) {
							this->building_tiles.emplace(tile->first, tile->second);
							return Order{"BUILD", id, {}, 0, opt->id,
							             coord::phys3{coord::phys_t{static_cast<double>(tile->first)},
							                          coord::phys_t{static_cast<double>(tile->second)}, 0}};
						}
						this->build_retry_at[clearance] = at + time::time_t{8};
					}
					return std::nullopt;
				};
				if (mission_build and existing_matching < mission_dir->target_count) {
					const int clr = mission_dir->subject_suffix == ".TownCenter" ? 2 : 1;
					if (const auto order = try_build([&](const nyan::fqon_t &s) {
							return s.ends_with(mission_dir->subject_suffix);
						}, clr)) {
						return order;
					}
				}
				if (economy.population_capacity < game.get_population_limit()
				    and std::ranges::none_of(owned, [](const auto &unit) {
					    const auto build = unit->template try_get_component_as<component::Build>(component_t::BUILD);
					    return build and build->is_under_construction() and unit->population_provided > 0;
				    })
				    and economy.population + ctx.production.queued_population(settings.player) + 2 >= economy.population_capacity) {
					if (const auto order = try_build([](const nyan::fqon_t &s) { return s.ends_with(".House"); }, 1)) {
						return order;
					}
				}
				if (settings.economy_buildings and allow_optional_spending) {
					if (workers < settings.workers and tc_count < 3) {
						if (const auto order = try_build([](const nyan::fqon_t &s) { return s.ends_with(".TownCenter"); }, 2)) {
							return order;
						}
					}
					if (workers >= 5) {
						for (const char *suffix : {".MiningCamp", ".Mill", ".LumberCamp"}) {
							const bool already_owned = std::ranges::any_of(owned, [&](const auto &unit) {
								return unit->definition.ends_with(suffix);
							});
							if (not already_owned) {
								if (const auto order = try_build([&](const nyan::fqon_t &s) { return s.ends_with(suffix); }, 1)) {
									return order;
								}
							}
						}
					}
					if (workers >= 8) {
						for (const char *suffix : {".Blacksmith", ".Market"}) {
							const bool already_owned = std::ranges::any_of(owned, [&](const auto &unit) {
								return unit->definition.ends_with(suffix);
							});
							if (not already_owned) {
								if (const auto order = try_build([&](const nyan::fqon_t &s) { return s.ends_with(suffix); }, 1)) {
									return order;
								}
							}
						}
					}
					const int64_t farm_wood_min = (saving_for_tc and player->get_resource(food_fqon) >= 100) ? 335
					                            : (age_building_needed and player->get_resource(food_fqon) >= 50) ? 235
					                            : 85;
					if (not farm_under_construction
					    and player->get_resource(food_fqon) < 300
					    and (not has_safe_non_farm_food or assigned[food_fqon] < std::min<int64_t>(workers / 3 + 2, 10))
					    and assigned[food_fqon] < std::min<int64_t>(workers / 2 + 1, 14)
					    and player->get_resource(wood_fqon) >= farm_wood_min) {
						if (const auto order = try_build([](const nyan::fqon_t &s) { return s.ends_with(".Farm"); }, 1)) {
							return order;
						}
					}
				}
				if (settings.military_buildings and allow_optional_spending and settings.army > 0
				    and workers >= std::min<int64_t>(settings.workers, 6)) {
					auto is_military_building = [](const nyan::fqon_t &subject) {
						return subject.ends_with(".Barracks")
						    or subject.ends_with(".ArcheryRange")
						    or subject.ends_with(".Stable");
					};
					const bool has_military_building = std::ranges::any_of(owned, [&](const auto &unit) {
						return is_military_building(unit->definition);
					});
					if (not has_military_building) {
						if (const auto order = try_build(is_military_building, 1)) {
							return order;
						}
					}
				}
			}
			const auto gather = entity->try_get_component_as<component::Gather>(component_t::GATHER);
			{
				Telemetry::ScopedPhase timer{ctx.telemetry, PerfPhase::EconomyGather};
				if (not ctx.production.busy(id) and (mission_train or allow_optional_spending)) {
					for (const auto &option : entity->action_options) {
						if (mission_train
						    and not (option.kind == ActionKind::Train and option.subject.ends_with(mission_dir->subject_suffix))
						    and not allow_optional_spending) {
							continue;
						}
						const bool worker = option.subject.ends_with(".Villager");
						const bool train = option.kind == ActionKind::Train
						                   and ((mission_train and existing_matching < mission_dir->target_count
						                         and option.subject.ends_with(mission_dir->subject_suffix))
						                        or (settings.economy and allow_optional_spending
						                            and ((worker and workers < settings.workers) or (not worker and army < settings.army))));
						if ((not train and not(settings.research and allow_optional_spending and option.kind == ActionKind::Research))
						    or not this->avail_cache.check(option, game, *player, at)
						    or not std::ranges::all_of(option.cost, [&](const auto &cost) { return player->has_enough(cost.first, cost.second); })) {
							continue;
						}
						if (train) {
							auto pop_it = this->pop_cost_cache.find(option.subject);
							if (pop_it == this->pop_cost_cache.end()) {
								pop_it = this->pop_cost_cache.emplace(
									option.subject, api::population_cost(player->get_db_view(), option.subject)).first;
							}
							if (economy.population + ctx.production.queued_population(settings.player) + pop_it->second > economy.population_capacity) {
								continue;
							}
						}
						return Order{"PRODUCE", id, {}, 0, option.id};
					}
				}
				if (this->gathering.contains(id)) {
					const auto [spot, remembered] = this->gathering.at(id);
					(void)remembered;
					if (not game.has_game_entity(spot) or not game.get_game_entity(spot)->resource_spot
					    or game.get_game_entity(spot)->resource_spot->remaining <= 0) {
						this->gathering.erase(id);
					}
				}
				if ((settings.economy or mission_collect or mission_build or mission_train)
				    and gather and not this->gathering.contains(id)) {
					std::vector<std::pair<std::shared_ptr<GameEntity>, coord::phys3>> allowed;
					allowed.reserve(safe_resources.size());
					bool has_positive_deficit = false;
					for (const auto &candidate : safe_resources) {
						if (gather->find_ability(candidate.first->resource_spot->definition)) {
							const auto &rtype = candidate.first->resource_spot->resource;
							if (demand[rtype] > player->get_resource(rtype)) {
								has_positive_deficit = true;
							}
							allowed.push_back(candidate);
						}
					}
					if (mission_collect) {
						std::erase_if(allowed, [&](const auto &candidate) {
							const auto &rtype = candidate.first->resource_spot->resource;
							return demand[rtype] <= player->get_resource(rtype);
						});
					}
					(void)has_positive_deficit;
					if (not allowed.empty()) {
						const auto actor_pos = position_of(*entity, at);
						const auto best = std::ranges::max_element(allowed, [&](const auto &a, const auto &b) {
							auto priority = [&](const auto &candidate) {
								const auto type = candidate.first->resource_spot->resource;
								const auto deficit = std::max<int64_t>(0, demand[type] - player->get_resource(type));
								const auto travel = manhattan_distance(actor_pos, candidate.second) / coord::phys_t{1}.get_raw_value();
								return (100 + deficit) * 100 / ((1 + assigned[type]) * (1 + travel));
							};
							return priority(a) < priority(b);
						});
						return Order{"GATHER", id, {}, best->first->get_id()};
					}
				}
			}
			if (settings.scouting and (not mission_dir or mission_dir->allow_scouting.value_or(not mission_collect and not mission_tactical))
			    and not gather and not entity->resource_spot
			    and entity->has_component(component_t::MOVE)
			    and entity->has_component(component_t::COMMANDQUEUE)) {
				Telemetry::ScopedPhase timer{ctx.telemetry, PerfPhase::Military};
				const auto origin = position_of(*entity, at).to_tile();
				const auto navigation = game.get_map()->get_navigation_service();
				ctx.random = ctx.random * 6364136223846793005ULL + 1442695040888963407ULL;
				const auto start = ctx.random % 441;
				for (int64_t candidate = 0; candidate < 128; ++candidate) {
					const int64_t tile = (start + candidate) % 441;
					const int64_t x = origin.ne + tile % 21 - 10;
					const int64_t y = origin.se + tile / 21 - 10;
					if (x < 1 or y < 1 or x + 1 >= static_cast<int64_t>(view.width) or y + 1 >= static_cast<int64_t>(view.height)
					    or view.at(x, y) == TileVisibility::Unexplored or not navigation
					    or not navigation->grid()->is_walkable({static_cast<int>(x), static_cast<int>(y)})) {
						continue;
					}
					if (view.at(x + 1, y) == TileVisibility::Unexplored or view.at(x - 1, y) == TileVisibility::Unexplored
					    or view.at(x, y + 1) == TileVisibility::Unexplored or view.at(x, y - 1) == TileVisibility::Unexplored) {
						return Order{"MOVE", id, {}, 0, {}, coord::phys3{coord::phys_t{static_cast<double>(x)}, coord::phys_t{static_cast<double>(y)}, 0}};
					}
				}
			}
		}
		if (mission_collect and mission_dir->resource_deficit
		    and has_unseen_resource_deficit(*mission_dir->resource_deficit, obs)
		    and mission_dir->allow_scouting.value_or(true)
		    and at >= this->mission_scout_until) {
			const auto idle_workers = collect_unassigned_gatherers(owned, this->cooldown, at, [&](entity_id_t id) {
				return this->gathering.contains(id);
			});
			if (not idle_workers.empty()) {
				const auto home = tc_tile.value_or(position_of(*idle_workers.front(), at).to_tile());
				if (auto order = choose_home_frontier_scout(
					    game, view, idle_workers, home, this->mission_scout_sector, at)) {
					this->mission_scout_until = at + time::time_t{3};
					return order;
				}
			}
		}
		return std::nullopt;
	}

private:
	template <typename Archive>
	void checkpoint(Archive &ar) {
		ar(this->mission_scout_until, this->mission_scout_sector, this->cooldown,
		   this->gathering, this->building_tiles, this->build_retry_at);
	}
	ActionAvailabilityCache avail_cache;
	time::time_t last_cache_clear_at = time::time_t::zero();
	time::time_t mission_scout_until = time::time_t::zero();
	uint64_t mission_scout_sector = 0;
	std::map<nyan::fqon_t, int64_t> pop_cost_cache;
	std::map<entity_id_t, time::time_t> cooldown;
	std::map<entity_id_t, std::pair<entity_id_t, coord::phys3>> gathering;
	std::set<std::pair<int64_t, int64_t>> building_tiles;
	std::map<int, time::time_t> build_retry_at;
};

/** The classic easiest profile waits for a publicly observable human age-up. */
bool classic_age_unlocked(const GameState &game,
                          const std::set<player_id_t> &computer_players,
                          player_id_t self,
                          AgePhase current_age) {
	bool has_human = false;
	for (const auto &[id, player] : game.get_players()) {
		if (id == self or player->is_gaia or computer_players.contains(id) or not player->is_source_human().value_or(true)) {
			continue;
		}
		has_human = true;
		if (player->has_researched(nyan::fqon_t{IMPERIAL_AGE_FQON})
		    or (current_age < AgePhase::Castle and player->has_researched(nyan::fqon_t{CASTLE_AGE_FQON}))
		    or (current_age == AgePhase::Dark and player->has_researched(nyan::fqon_t{FEUDAL_AGE_FQON}))) {
			return true;
		}
	}
	return not has_human;
}

class HdReferencePolicy final : public StrategyPolicy {
public:
	void save_checkpoint(CheckpointArchive<false> &ar) override { this->checkpoint(ar); }

	void load_checkpoint(CheckpointArchive<true> &ar, const std::map<entity_id_t, entity_id_t> &ids) override {
		this->checkpoint(ar);
		remap_checkpoint_keys(this->cooldown, ids);
		this->commerce.remap_checkpoint(ids);
		this->gatherer.remap_checkpoint(ids);
		this->force.remap_checkpoint(ids);
	}
	explicit HdReferencePolicy(const Profile &settings) :
		operating_settings{settings} {}

	std::string_view name() const override {
		return strategy_name(this->operating_settings.strategy);
	}

	time::time_t visibility_max_age() const override {
		const auto st = this->force.current_state();
		if (this->mission_tactical_active
		    or this->bb.under_attack.active
		    or st == SquadState::Engage
		    or st == SquadState::Defend
		    or st == SquadState::Retreat) {
			return time::time_t::from_double(0.5);
		}
		return time::time_t::from_double(1.0);
	}

	bool uses_adaptive_scheduling() const override {
		return true;
	}

	int64_t next_idle_delay_ms(int consecutive_idle) const override {
		const auto st = this->force.current_state();
		if (this->mission_tactical_active
		    or this->bb.under_attack.active
		    or st == SquadState::Engage
		    or st == SquadState::Defend
		    or st == SquadState::Retreat) {
			return 500;
		}
		if (consecutive_idle <= 1) {
			return 250;
		}
		if (consecutive_idle == 2) {
			return 500;
		}
		if (consecutive_idle == 3) {
			return 1000;
		}
		return 1500;
	}

	void on_dispatch(const Order &order, const DispatchOutcome &outcome, time::time_t at) override {
		if (order.kind == "BUILD") {
			if (outcome.accepted) {
				this->builder.on_build_accepted(order.destination);
				this->escrow.release("mission_bld");
				this->escrow.release("mission_goal");
			}
			else if (order.target == 0) {
				this->builder.on_build_rejected(order.destination, at);
			}
		}
		else if (order.kind == "PRODUCE" and outcome.accepted) {
			this->escrow.release("mission_goal");
			if (order.option.find("FeudalAge") != std::string::npos
			    or order.option.find("CastleAge") != std::string::npos
			    or order.option.find("ImperialAge") != std::string::npos) {
				this->escrow.release("age_up");
			}
			else if (order.option.find("Villager") != std::string::npos) {
				this->escrow.release("villager");
			}
			else if (order.option.find("Researchable") != std::string::npos) {
				this->escrow.release("key_tech");
			}
		}
		else if (order.kind == "GATHER" and not outcome.accepted) {
			for (const auto id : order.all_actors()) {
				this->gatherer.on_worker_freed(id);
			}
		}
	}

	void on_order_committed(const Order &order, const GameState &game, time::time_t at) override {
		this->commerce.on_submission(order, at);
		const time::time_t delay = (order.kind == "ATTACK" or order.kind == "MOVE")
		                             ? time::time_t{4}
		                             : time::time_t{8};
		for (const auto actor_id : order.all_actors()) {
			this->cooldown[actor_id] = at + delay;
			if (order.kind == "GATHER" and game.has_game_entity(order.target)) {
				const auto &spot = game.get_game_entity(order.target);
				if (spot->resource_spot) {
					this->gatherer.on_gather_committed(
						actor_id,
						order.target,
						spot->resource_spot->resource,
						position_of(*spot, at));
				}
			}
			else if (order.kind == "BUILD" or order.kind == "MOVE" or order.kind == "ATTACK") {
				this->gatherer.on_worker_freed(actor_id);
			}
		}
	}

	std::optional<Order> choose(PolicyContext &ctx) override {
		auto &game = ctx.game;
		const auto &obs = ctx.obs;
		auto &settings = this->operating_settings;
		if (is_historical_hd(settings.strategy)) {
			const auto population_limit = game.get_population_limit();
			const auto worker_share = population_limit / 5 * 3 + population_limit % 5 * 3 / 5;
			settings.workers = std::min(ctx.settings.workers, std::max<int64_t>(1, worker_share));
			settings.army = std::min(ctx.settings.army, population_limit - settings.workers);
		}
		const auto at = ctx.at;
		const uint64_t epoch = game.get_structure_epoch();

		this->avail_cache.sync_epoch(epoch);
		std::erase_if(this->cooldown, [&](const auto &entry) {
			return not game.has_game_entity(entry.first) or game.get_game_entity(entry.first)->is_dead();
		});

		const auto player = game.get_player(settings.player);
		ENSURE(player != nullptr, "AI player missing from GameState.");
		const auto stockpile = stockpile_of(*player);
		const auto economy = game.player_economy(settings.player);
		const auto queued_pop = ctx.production.queued_population(settings.player);

		{
			Telemetry::ScopedPhase timer{ctx.telemetry, PerfPhase::ThreatMission};
			this->bb.update_structural(obs, at, epoch, false);
			this->bb.update_fast(obs, *player, ctx.production, settings, at);
			this->force.update_state(this->bb, settings, obs, at);
		}
		if (settings.dodge_projectiles) {
			Telemetry::ScopedPhase timer{ctx.telemetry, PerfPhase::Military};
			if (auto dodge = this->force.choose_projectile_dodge(game, obs, settings, this->cooldown, at)) {
				return dodge;
			}
		}

		const MissionDirective *dir =
			(ctx.mission and ctx.mission->directive().has_active_task) ? &ctx.mission->directive() : nullptr;
		const bool mission_tactical = dir != nullptr
		                          and (dir->kind == MissionTaskKind::MoveToArea
		                               or dir->kind == MissionTaskKind::DestroyTarget
		                               or dir->kind == MissionTaskKind::DefendArea);
		this->mission_tactical_active = mission_tactical;
		const bool mission_pure_military = mission_tactical
		                               and (dir->allow_economy == false
		                                    or (this->bb.threat.own_workers == 0 and this->bb.tc_count == 0));
		const bool mission_collect = dir != nullptr and dir->kind == MissionTaskKind::CollectResources;
		const bool mission_build = dir != nullptr and dir->kind == MissionTaskKind::BuildStructures;
		const bool mission_train = dir != nullptr and dir->kind == MissionTaskKind::TrainUnits;
		const bool allow_economy = not dir
		                        or dir->allow_economy.value_or(not mission_collect and not mission_pure_military);
		int64_t existing_matching = 0;
		if (mission_build or mission_train) {
			for (const auto &entity : obs.owned) {
				if (entity->definition.ends_with(dir->subject_suffix)) {
					++existing_matching;
				}
			}
		}
		const int64_t mission_remaining =
			(mission_build or mission_train)
			? std::max<int64_t>(0, dir->target_count - existing_matching)
			: 0;

		if ((not mission_build and not mission_train) or mission_remaining == 0) {
			this->escrow.release("mission_goal");
			this->escrow.release("mission_bld");
		}

		if (mission_pure_military) {
			if (this->bb.under_attack.active and this->bb.tc_count > 0) {
				Telemetry::ScopedPhase timer{ctx.telemetry, PerfPhase::Military};
				if (auto order = this->force.choose_urgent_defense_or_retreat(obs, this->bb, settings, this->cooldown, at)) {
					return order;
				}
			}
			if (dir->tactical_ready) {
				Telemetry::ScopedPhase timer{ctx.telemetry, PerfPhase::Military};
				if (auto order = ctx.mission->propose_tactical_order(game, ctx.view, obs, this->cooldown, at)) {
					return order;
				}
			}
			if (dir->allow_scouting.value_or(false)) {
				Telemetry::ScopedPhase timer{ctx.telemetry, PerfPhase::Military};
				return this->force.choose_offense_or_scout(
					game, ctx.view, obs, this->bb, settings, this->cooldown, ctx.random, at);
			}
			return std::nullopt;
		}

		if (mission_collect) {
			Telemetry::ScopedPhase timer{ctx.telemetry, PerfPhase::EconomyGather};
			this->gatherer.prune(game, obs, at);
			if (auto order = this->gatherer.choose_gather(
				    obs, this->bb, stockpile, this->cooldown, at, false, dir->resource_deficit, not allow_economy)) {
				return order;
			}
			if (dir->resource_deficit and has_unseen_resource_deficit(*dir->resource_deficit, obs)
			    and dir->allow_scouting.value_or(true)
			    and at >= this->mission_scout_until) {
				const auto idle_workers = collect_unassigned_gatherers(
					obs.owned, this->cooldown, at, [&](entity_id_t id) { return this->gatherer.is_assigned(id); });
				if (not idle_workers.empty()) {
					const auto home = this->bb.has_home
					                      ? this->bb.home_anchor.to_tile()
					                      : position_of(*idle_workers.front(), at).to_tile();
					if (auto order = choose_home_frontier_scout(
						    game, ctx.view, idle_workers, home, this->mission_scout_sector, at)) {
						this->mission_scout_until = at + time::time_t{3};
						return order;
					}
				}
			}
			if (not allow_economy) {
				if (dir->allow_scouting.value_or(false)) {
					return this->force.choose_offense_or_scout(
						game, ctx.view, obs, this->bb, settings, this->cooldown, ctx.random, at);
				}
				return std::nullopt;
			}
		}

		std::optional<Stockpile> mission_task_deficit;
		if ((mission_build or mission_train) and mission_remaining > 0) {
			const auto kind = mission_build ? ActionKind::Build : ActionKind::Train;
			for (const auto &entity : obs.owned) {
				if (mission_build and not entity->construct_ability) {
					continue;
				}
				for (const auto &option : entity->action_options) {
					if (option.kind == kind and option.subject.ends_with(dir->subject_suffix)
					    and this->avail_cache.check(option, game, *player, at)) {
						const auto unit_cost = stockpile_from_cost(option.cost);
						if (not this->escrow.can_afford(stockpile, unit_cost, EscrowPriority::AgeUp)) {
							if (dir->subject_suffix != ".House") {
								this->escrow.reserve("mission_goal", EscrowPriority::AgeUp, unit_cost, at, time::time_t{30});
							}
						}
						const int64_t mult = mission_train ? mission_remaining : 1;
						Stockpile def{
							.food = std::max<int64_t>(0, unit_cost.food * mult - stockpile.food),
							.wood = std::max<int64_t>(0, unit_cost.wood * mult - stockpile.wood),
							.gold = std::max<int64_t>(0, unit_cost.gold * mult - stockpile.gold),
							.stone = std::max<int64_t>(0, unit_cost.stone * mult - stockpile.stone),
						};
						if (def.sum() > 0) {
							mission_task_deficit = def;
						}
						break;
					}
				}
				if (mission_task_deficit) {
					break;
				}
			}
		}

		const bool run_slow = not this->has_slow_eval
		                   or epoch != this->last_slow_epoch
		                   or at < this->last_slow_at
		                   or (at - this->last_slow_at) >= time::time_t::from_double(1.5)
		                   or std::abs(stockpile.sum() - this->last_slow_stockpile.sum()) >= 50;

		const auto target_age_fqon = allow_economy ? this->desired_age_tech(settings, game, ctx.computer_players) : std::string_view{};
		bool saving_for_age = false;
		if (run_slow) {
			Telemetry::ScopedPhase timer{ctx.telemetry, PerfPhase::StrategyEscrow};
			this->escrow.expire_stale(at);
			if (not allow_economy or mission_build or mission_train or this->bb.under_attack.active) {
				this->escrow.release("age_up");
				this->escrow.release("extra_tc");
			}
			else if (settings.research and not target_age_fqon.empty()) {
				bool reserved_age = false;
				if (const auto age_opt = this->find_available_option(obs, game, *player, ActionKind::Research, target_age_fqon, at)) {
					const auto age_cost = stockpile_from_cost(age_opt->second.cost);
					if (not this->escrow.can_afford(stockpile, age_cost, EscrowPriority::AgeUp)) {
						this->escrow.reserve("age_up", EscrowPriority::AgeUp, age_cost, at, time::time_t{45});
						reserved_age = true;
						saving_for_age = stockpile.food + 150 >= age_cost.food;
					}
				}
				if (not reserved_age) {
					this->escrow.release("age_up");
				}
			}
			else {
				this->escrow.release("age_up");
			}
			ENSURE(this->escrow.verify_invariants(), "AI EscrowLedger invariant violated.");
		}
		else {
			const auto age_res = this->escrow.total_reserved().food;
			saving_for_age = allow_economy and age_res > 0 and this->bb.threat.own_workers >= 14 and stockpile.food + 150 >= age_res;
		}

		if (ctx.mission == nullptr and settings.protected_units.empty()) {
			if (auto order = this->commerce.choose_defeat_order(
				    game, this->bb, settings, *player, stockpile, this->escrow, at)) {
				return order;
			}
		}

		// L1 fast path: defense/retreat, urgent house, resume abandoned foundations, mission task, age click, villager, idle gather.
		{
			Telemetry::ScopedPhase timer{ctx.telemetry, PerfPhase::Military};
			if (auto order = this->force.choose_urgent_defense_or_retreat(obs, this->bb, settings, this->cooldown, at)) {
				return order;
			}
		}

		{
			Telemetry::ScopedPhase timer{ctx.telemetry, PerfPhase::Build};
			this->builder.prune(obs, at);
			if (auto order = this->builder.choose_urgent_house(
				    game, ctx.view, obs, this->bb, *player, ctx.production,
				    settings, stockpile, this->escrow, this->avail_cache, this->cooldown, at)) {
				return order;
			}
			if (settings.construction or mission_build) {
				if (auto order = this->builder.choose_resume_unfinished(obs, this->bb, this->cooldown, at)) {
					return order;
				}
			}
			if (mission_build and existing_matching < dir->target_count) {
				const bool toward_enemy = dir->subject_suffix == ".Barracks"
				                       or dir->subject_suffix == ".ArcheryRange"
				                       or dir->subject_suffix == ".Stable"
				                       or dir->subject_suffix == ".Castle"
				                       or dir->subject_suffix == ".Tower";
				if (auto order = this->builder.choose_specific_building(
					    game, ctx.view, obs, this->bb, *player, stockpile, this->escrow,
					    this->avail_cache, this->cooldown, at, dir->subject_suffix,
					    toward_enemy, EscrowPriority::House, "mission_bld")) {
					return order;
				}
			}
		}

		{
			Telemetry::ScopedPhase timer{ctx.telemetry, PerfPhase::EconomyGather};
			if (mission_train and existing_matching < dir->target_count) {
				if (auto order = this->try_produce_matching(
					    obs, game, *player, ctx.production, economy, queued_pop,
					    ActionKind::Train, dir->subject_suffix, EscrowPriority::House, stockpile, at)) {
					return order;
				}
			}
			if (allow_economy and settings.research and not target_age_fqon.empty()) {
				if (auto order = this->try_produce_matching(
					    obs, game, *player, ctx.production, economy, queued_pop,
					    ActionKind::Research, target_age_fqon, EscrowPriority::AgeUp, stockpile, at)) {
					return order;
				}
			}
			const auto loom_workers = this->bb.hd_opening == HdOpening::FastCastle ? 20 : 10;
			if (allow_economy and settings.research and not mission_build and not mission_train
			    and (this->bb.under_attack.active or this->bb.threat.own_workers >= loom_workers)) {
				if (auto order = this->try_produce_matching(
					    obs, game, *player, ctx.production, economy, queued_pop,
					    ActionKind::Research, ".Loom", EscrowPriority::KeyTech, stockpile, at)) {
					return order;
				}
			}
			if (allow_economy and settings.economy and this->bb.threat.own_workers < settings.workers and not saving_for_age) {
				if (auto order = this->try_produce_matching(
					    obs, game, *player, ctx.production, economy, queued_pop,
					    ActionKind::Train, ".Villager", EscrowPriority::Villager, stockpile, at)) {
					return order;
				}
			}

			if (not dir) {
				if (auto order = this->commerce.choose_player_order(
					    game, this->bb, settings, *player, stockpile, this->escrow, at)) {
					return order;
				}
			}
			this->gatherer.prune(game, obs, at);
			if (settings.economy or mission_collect or mission_build or mission_train) {
				const bool need_house_wood = (economy.population + queued_pop + 1 >= economy.population_capacity)
				                          and economy.population_capacity < game.get_population_limit()
				                          and stockpile.wood < 30;
				if (auto order = this->gatherer.choose_gather(
					    obs, this->bb, stockpile, this->cooldown, at, need_house_wood, mission_task_deficit)) {
					return order;
				}
			}
		}

		// L2 slow path: resource clusters, siege above buildings, planned buildings, tech funnel, military queue.
		if (run_slow) {
			this->has_slow_eval = true;
			this->last_slow_at = at;
			this->last_slow_epoch = epoch;
			this->last_slow_stockpile = stockpile;
			if (at < this->last_cache_clear_at or (at - this->last_cache_clear_at) >= time::time_t{5}) {
				this->avail_cache.clear();
				this->last_cache_clear_at = at;
			}
			if (not allow_economy) {
				if (dir and dir->allow_scouting.value_or(false)) {
					return this->force.choose_offense_or_scout(
						game, ctx.view, obs, this->bb, settings, this->cooldown, ctx.random, at);
				}
				return std::nullopt;
			}
			this->clusters.refresh(obs, this->bb.home_anchor, epoch, at);

			if (not dir) {
				auto trade = this->commerce.choose_routes(game, ctx.view, obs, this->bb, settings, stockpile, at);
				if (trade.route) {
					return trade.route;
				}
				if (not trade.train.empty()) {
					if (auto order = this->try_produce_matching(
						    obs, game, *player, ctx.production, economy, queued_pop,
						    ActionKind::Train, trade.train, EscrowPriority::Army, stockpile, at)) {
						return order;
					}
				}
			}

			int64_t army_target = settings.army;
			if (this->bb.hd_opening and this->bb.age < AgePhase::Castle and not this->bb.under_attack.active) {
				if (this->bb.is_feudal_raid()) {
					army_target = std::min<int64_t>(army_target, 12);
				}
				else if (*this->bb.hd_opening != HdOpening::Classic) {
					army_target = std::min<int64_t>(army_target, 3);
				}
			}
			auto train_army = [&]() -> std::optional<Order> {
				if (not settings.economy or (not settings.attacks and not settings.defense)
				    or this->bb.threat.own_military >= army_target) {
					return std::nullopt;
				}
				for (const auto suffix : this->unit_priorities(this->bb.focus)) {
					if (auto order = this->try_produce_matching(
						    obs, game, *player, ctx.production, economy, queued_pop,
						    ActionKind::Train, suffix, EscrowPriority::Army, stockpile, at)) {
						return order;
					}
				}
				if (auto order = this->try_produce_any_military(
					    obs, game, *player, ctx.production, economy, queued_pop, stockpile, at)) {
					return order;
				}
				return std::nullopt;
			};

			if (settings.economy and settings.attacks and this->bb.age >= AgePhase::Castle
			    and this->bb.threat.enemy_fortifications > 0 and this->bb.threat.own_siege < 2) {
				Telemetry::ScopedPhase timer{ctx.telemetry, PerfPhase::EconomyGather};
				for (const auto suffix : std::array<std::string_view, 3>{".Trebuchet", ".Ram", ".Mangonel"}) {
					if (auto order = this->try_produce_matching(
						    obs, game, *player, ctx.production, economy, queued_pop,
						    ActionKind::Train, suffix, EscrowPriority::Army, stockpile, at)) {
						return order;
					}
				}
			}

			if (settings.attacks and this->bb.is_feudal_raid()) {
				Telemetry::ScopedPhase timer{ctx.telemetry, PerfPhase::EconomyGather};
				if (auto order = train_army()) {
					return order;
				}
			}

			{
				Telemetry::ScopedPhase timer{ctx.telemetry, PerfPhase::Build};
				if (auto order = this->builder.choose_planned_building(
					    game, ctx.view, obs, this->bb, this->clusters, *player, settings, stockpile,
					    this->escrow, this->avail_cache, this->cooldown, at,
					    this->gatherer.count_idle_farms(this->bb))) {
					return order;
				}
			}

			{
				Telemetry::ScopedPhase timer{ctx.telemetry, PerfPhase::EconomyGather};
				if (settings.research) {
					if (auto order = this->try_priority_research(obs, game, *player, ctx.production, economy, queued_pop, stockpile, at)) {
						return order;
					}
				}
				if (not (settings.attacks and this->bb.is_feudal_raid())) {
					if (auto order = train_army()) {
						return order;
					}
				}
			}
		}

		if (this->bb.has_home) {
			for (const auto &sheep : obs.owned) {
				if (not sheep or sheep->is_dead() or not sheep->definition.ends_with(".Sheep")
				    or not sheep->has_component(component_t::MOVE)) {
					continue;
				}
				const auto sid = sheep->get_id();
				if (this->cooldown.contains(sid) and this->cooldown.at(sid) > at) {
					continue;
				}
				const auto pos_comp = sheep->try_get_component_as<component::Position>(component_t::POSITION);
				if (not pos_comp) {
					continue;
				}
				const auto pos = pos_comp->get_positions().get(at);
				if (pos_comp->get_positions().get(at + time::time_t{1}) != pos) {
					continue;
				}
				if (manhattan_distance(pos, this->bb.home_anchor) > coord::phys_t{4}.get_raw_value()) {
					this->cooldown[sid] = at + time::time_t{4};
					return Order{"MOVE", sid, {}, 0, {}, this->bb.home_anchor};
				}
			}
		}

		{
			Telemetry::ScopedPhase timer{ctx.telemetry, PerfPhase::Military};
			if (mission_tactical and dir->tactical_ready) {
				if (auto order = ctx.mission->propose_tactical_order(game, ctx.view, obs, this->cooldown, at)) {
					return order;
				}
			}
			if (dir and not dir->allow_scouting.value_or(not mission_collect and not mission_tactical)) {
				return std::nullopt;
			}
			return this->force.choose_offense_or_scout(
				game, ctx.view, obs, this->bb, settings, this->cooldown, ctx.random, at);
		}
	}

private:
	int64_t pop_cost(const Player &player, const nyan::fqon_t &subject) {
		const auto it = this->pop_cost_cache.find(subject);
		if (it != this->pop_cost_cache.end()) {
			return it->second;
		}
		const auto cost = api::population_cost(player.get_db_view(), subject);
		this->pop_cost_cache.emplace(subject, cost);
		return cost;
	}

	std::optional<Order> try_priority_research(const WorldObservation &obs,
	                                           const GameState &game,
	                                           const Player &player,
	                                           const event::EconomyActionHandler &production,
	                                           const PlayerEconomy &economy,
	                                           int64_t queued_pop,
	                                           const Stockpile &stockpile,
	                                           time::time_t at) {
		struct TechRule {
			std::string_view suffix;
			bool gate;
		};
		const bool arch = this->bb.focus == ArmyFocus::ArcherLine or this->bb.focus == ArmyFocus::CounterSkirmisher;
		const bool cav = this->bb.focus == ArmyFocus::CavalryLine;
		const bool inf = this->bb.focus == ArmyFocus::MilitiaInfantry or this->bb.focus == ArmyFocus::CounterSpear;
		const std::array<TechRule, 30> rules{{
			{".DoubleBitAxe", this->bb.lumber_camp_count > 0},
			{".BowSaw", this->bb.lumber_camp_count > 0 and this->bb.age >= AgePhase::Castle},
			{".TwoManSaw", this->bb.lumber_camp_count > 0 and this->bb.age >= AgePhase::Imperial},
			{".HorseCollar", this->bb.mill_count > 0},
			{".HeavyPlow", this->bb.mill_count > 0 and this->bb.age >= AgePhase::Castle},
			{".WheelBarrow", this->bb.tc_count > 0 and this->bb.threat.own_workers >= 16},
			{".HandCart", this->bb.tc_count > 0 and this->bb.age >= AgePhase::Castle and this->bb.threat.own_workers >= 24},
			{".GoldMining", this->bb.mining_camp_count > 0},
			{".GoldShaftMining", this->bb.mining_camp_count > 0 and this->bb.age >= AgePhase::Castle},
			{".StoneMining", this->bb.mining_camp_count > 0 and this->bb.age >= AgePhase::Feudal},
			{".Fletching", this->bb.blacksmith_count > 0 and (arch or this->bb.tower_count > 0)},
			{".BodkinArrow", this->bb.blacksmith_count > 0 and this->bb.age >= AgePhase::Castle and (arch or this->bb.castle_count > 0)},
			{".Bracer", this->bb.blacksmith_count > 0 and this->bb.age >= AgePhase::Imperial and arch},
			{".PaddedArcherArmor", this->bb.blacksmith_count > 0 and arch},
			{".LeatherArcherArmor", this->bb.blacksmith_count > 0 and this->bb.age >= AgePhase::Castle and arch},
			{".Forging", this->bb.blacksmith_count > 0 and (cav or inf)},
			{".IronCasting", this->bb.blacksmith_count > 0 and this->bb.age >= AgePhase::Castle and (cav or inf)},
			{".ScaleBardingArmor", this->bb.blacksmith_count > 0 and cav},
			{".ChainBardingArmor", this->bb.blacksmith_count > 0 and this->bb.age >= AgePhase::Castle and cav},
			{".ScaleMailArmor", this->bb.blacksmith_count > 0 and inf},
			{".ChainMailArmor", this->bb.blacksmith_count > 0 and this->bb.age >= AgePhase::Castle and inf},
			{".Bloodlines", this->bb.stable_count > 0 and cav},
			{".Husbandry", this->bb.stable_count > 0 and this->bb.age >= AgePhase::Castle and cav},
			{".Chevalier", this->bb.stable_count > 0 and this->bb.age >= AgePhase::Imperial and cav},
			{".Crossbowman", this->bb.range_count > 0 and this->bb.age >= AgePhase::Castle and arch},
			{".Arbalest", this->bb.range_count > 0 and this->bb.age >= AgePhase::Imperial and arch},
			{".Pikeman", this->bb.barracks_count > 0 and this->bb.age >= AgePhase::Castle and this->bb.focus == ArmyFocus::CounterSpear},
			{".Ballistics", this->bb.university_count > 0 and arch},
			{".Chemistry", this->bb.university_count > 0 and this->bb.age >= AgePhase::Imperial},
			{".Conscription", this->bb.castle_count > 0 and this->bb.age >= AgePhase::Imperial},
		}};
		for (const auto &rule : rules) {
			if (not rule.gate) {
				continue;
			}
			if (auto order = this->try_produce_matching(
				    obs, game, player, production, economy, queued_pop,
				    ActionKind::Research, rule.suffix, EscrowPriority::KeyTech, stockpile, at)) {
				return order;
			}
		}
		return std::nullopt;
	}

	std::string_view desired_age_tech(const Profile &settings,
	                                const GameState &game,
	                                const std::set<player_id_t> &computer_players) const {
		const auto age = this->bb.age;
		std::string_view technology;
		int64_t required_workers = 0;
		switch (age) {
		case AgePhase::Dark:
			technology = FEUDAL_AGE_FQON;
			required_workers = 16;
			break;
		case AgePhase::Feudal:
			technology = CASTLE_AGE_FQON;
			required_workers = 24;
			break;
		case AgePhase::Castle:
			technology = IMPERIAL_AGE_FQON;
			required_workers = 32;
			break;
		default:
			return {};
		}
		if (this->bb.hd_opening) {
			required_workers = hd_age_workers(*this->bb.hd_opening, age, settings.difficulty);
			if (age >= AgePhase::Feudal and this->bb.under_attack.active and this->bb.threat.military_level < 0) {
				return {};
			}
			if (settings.strategy == StrategyKind::Hd35 and settings.difficulty == Difficulty::Easiest
			    and not classic_age_unlocked(game, computer_players, settings.player, age)) {
				return {};
			}
		}
		if (this->bb.threat.own_workers < std::min(settings.workers, required_workers)) {
			return {};
		}
		return technology.substr(technology.rfind('.'));
	}

	static std::vector<std::string_view> unit_priorities(ArmyFocus focus) {
		switch (focus) {
		case ArmyFocus::SiegePush:
			return {".Trebuchet", ".Ram", ".CappedRam", ".Mangonel", ".Knight", ".Crossbowman", ".Archer", ".Pikeman", ".Spearman"};
		case ArmyFocus::CounterSpear:
			return {".Helbardier", ".Pikeman", ".Spearman", ".Skirmisher", ".Knight", ".Militia"};
		case ArmyFocus::CounterSkirmisher:
			return {".ImperialSkirmisher", ".EliteSkirmisher", ".Skirmisher", ".Knight", ".LightCavalry", ".ScoutCavalry"};
		case ArmyFocus::ArcherLine:
			return {".Arbalest", ".Crossbowman", ".Archer", ".Pikeman", ".Spearman", ".Knight", ".Militia"};
		case ArmyFocus::CavalryLine:
			return {".Paladin", ".Chevalier", ".Knight", ".LightCavalry", ".ScoutCavalry", ".Skirmisher", ".Militia"};
		case ArmyFocus::MilitiaInfantry:
			return {".Champion", ".TwoHandedSwordsman", ".Longswordsman", ".Swordsman", ".Militia", ".Spearman", ".Archer"};
		}
		return {".Militia"};
	}

	static bool producer_ready(GameEntity &entity,
	                           const event::EconomyActionHandler &production,
	                           const std::map<entity_id_t, time::time_t> &cooldown,
	                           time::time_t at) {
		const auto id = entity.get_id();
		if (cooldown.contains(id) and cooldown.at(id) > at) {
			return false;
		}
		if (production.busy(id)) {
			return false;
		}
		const auto build = entity.try_get_component_as<component::Build>(component_t::BUILD);
		return not build or not build->is_under_construction();
	}

	std::optional<std::pair<entity_id_t, ActionOption>> find_available_option(
		const WorldObservation &obs,
		const GameState &game,
		const Player &player,
		ActionKind kind,
		std::string_view suffix,
		time::time_t at) {
		for (const auto &entity : obs.owned) {
			if (entity->action_options.empty()) {
				continue;
			}
			for (const auto &option : entity->action_options) {
				if (option.kind == kind and option.subject.ends_with(suffix)
				    and this->avail_cache.check(option, game, player, at)) {
					return std::pair{entity->get_id(), option};
				}
			}
		}
		return std::nullopt;
	}

	template <typename Predicate>
	std::optional<Order> try_produce_with_filter(const WorldObservation &obs,
	                                             const GameState &game,
	                                             const Player &player,
	                                             const event::EconomyActionHandler &production,
	                                             const PlayerEconomy &economy,
	                                             int64_t queued_pop,
	                                             ActionKind kind,
	                                             std::string_view cursor_key,
	                                             EscrowPriority priority,
	                                             const Stockpile &stockpile,
	                                             time::time_t at,
	                                             Predicate &&matches) {
		const size_t n = obs.owned.size();
		if (n == 0) {
			return std::nullopt;
		}
		size_t &cursor = this->train_rr_cursor[std::string{cursor_key}];
		const size_t start = cursor % n;
		for (size_t offset = 0; offset < n; ++offset) {
			const auto &entity = obs.owned[(start + offset) % n];
			if (entity->action_options.empty() or not producer_ready(*entity, production, this->cooldown, at)) {
				continue;
			}
			for (const auto &option : entity->action_options) {
				if (option.kind != kind or not matches(*entity, option)) {
					continue;
				}
				if (not this->avail_cache.check(option, game, player, at)) {
					continue;
				}
				if (kind == ActionKind::Train) {
					const auto unit_pop = this->pop_cost(player, option.subject);
					if (economy.population + queued_pop + unit_pop > economy.population_capacity) {
						continue;
					}
				}
				if (not this->escrow.can_afford(stockpile, stockpile_from_cost(option.cost), priority)) {
					continue;
				}
				cursor = (start + offset + 1) % n;
				return Order{
					.kind = "PRODUCE",
					.actor = entity->get_id(),
					.actors = {entity->get_id()},
					.target = 0,
					.option = option.id,
				};
			}
		}
		return std::nullopt;
	}

	std::optional<Order> try_produce_matching(const WorldObservation &obs,
	                                          const GameState &game,
	                                          const Player &player,
	                                          const event::EconomyActionHandler &production,
	                                          const PlayerEconomy &economy,
	                                          int64_t queued_pop,
	                                          ActionKind kind,
	                                          std::string_view suffix,
	                                          EscrowPriority priority,
	                                          const Stockpile &stockpile,
	                                          time::time_t at) {
		return this->try_produce_with_filter(
			obs, game, player, production, economy, queued_pop, kind, suffix, priority, stockpile, at,
			[&](const GameEntity &, const ActionOption &option) {
				return option.subject.ends_with(suffix);
			});
	}

	std::optional<Order> try_produce_any_military(const WorldObservation &obs,
	                                              const GameState &game,
	                                              const Player &player,
	                                              const event::EconomyActionHandler &production,
	                                              const PlayerEconomy &economy,
	                                              int64_t queued_pop,
	                                              const Stockpile &stockpile,
	                                              time::time_t at) {
		return this->try_produce_with_filter(
			obs, game, player, production, economy, queued_pop, ActionKind::Train,
			"__any_mil__", EscrowPriority::Army, stockpile, at,
			[&](const GameEntity &entity, const ActionOption &option) {
				if (is_combat_role(this->bb.classify_cached(option.subject))) {
					return true;
				}
				return entity.definition.ends_with(".Castle") and not option.subject.ends_with(".Petard");
			});
	}

	template <typename Archive>
	void checkpoint(Archive &ar) {
		ar(this->bb, this->escrow, this->commerce, this->gatherer, this->builder, this->force,
		   this->cooldown, this->train_rr_cursor, this->mission_tactical_active,
		   this->last_slow_at, this->last_slow_stockpile, this->mission_scout_until, this->mission_scout_sector);
	}

	Profile operating_settings;
	Blackboard bb;
	EscrowLedger escrow;
	CommercePlanner commerce;
	GathererAllocator gatherer;
	ResourceClusterIndex clusters;
	BuildScheduler builder;
	ForceController force;
	ActionAvailabilityCache avail_cache;
	std::map<nyan::fqon_t, int64_t> pop_cost_cache;
	std::map<entity_id_t, time::time_t> cooldown;
	std::map<std::string, size_t> train_rr_cursor;
	bool mission_tactical_active = false;
	bool has_slow_eval = false;
	time::time_t last_slow_at = time::time_t::zero();
	time::time_t last_cache_clear_at = time::time_t::zero();
	uint64_t last_slow_epoch = 0;
	Stockpile last_slow_stockpile;
	time::time_t mission_scout_until = time::time_t::zero();
	uint64_t mission_scout_sector = 0;
};

std::unique_ptr<StrategyPolicy> make_policy(const Profile &settings) {
	switch (settings.strategy) {
	case StrategyKind::Baseline:
		return std::make_unique<BaselinePolicy>();
	case StrategyKind::HdReference:
	case StrategyKind::Hd35:
	case StrategyKind::Hd36:
		return std::make_unique<HdReferencePolicy>(settings);
	}
	throw Error{MSG(err) << "Unsupported AI strategy"};
}

} // namespace openage::gamestate::ai
