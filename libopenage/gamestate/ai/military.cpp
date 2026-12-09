// Copyright 2026+ the openage authors. See copying.md for legal info.

module;

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "coord/phys.h"
#include "coord/tile.h"
#include "gamestate/component/api/attack.h"
#include "gamestate/component/api/live.h"
#include "gamestate/component/types.h"
#include "gamestate/game_entity.h"
#include "gamestate/game_state.h"
#include "gamestate/map.h"
#include "gamestate/types.h"
#include "gamestate/visibility.h"
#include "log/log.h"
#include "pathfinding/navigation_service.h"
#include "time/time.h"

export module openage.gamestate.ai.military;

import nyan;
import openage.gamestate.ai.types;
import openage.gamestate.ai.blackboard;
import openage.gamestate.ai.checkpoint;

export namespace openage::gamestate::ai {

enum class SquadState {
	Idle,
	Defend,
	Assemble,
	Advance,
	Engage,
	Retreat,
	Regroup,
};

std::string_view squad_state_name(SquadState state) {
	switch (state) {
	case SquadState::Idle:
		return "idle";
	case SquadState::Defend:
		return "defend";
	case SquadState::Assemble:
		return "assemble";
	case SquadState::Advance:
		return "advance";
	case SquadState::Engage:
		return "engage";
	case SquadState::Retreat:
		return "retreat";
	case SquadState::Regroup:
		return "regroup";
	}
	return "idle";
}

struct ForceEvaluation {
	SquadState next_state = SquadState::Idle;
	bool should_retreat = false;
	std::string_view reason = "idle";
};

ForceEvaluation evaluate_squad_state(SquadState current,
                                     const Blackboard &bb,
                                     const Profile &settings,
                                     int64_t combat_count,
                                     int64_t wave_peak_size,
                                     bool enemy_visible,
                                     bool has_remembered_base,
                                     time::time_t at,
                                     time::time_t state_entered_at) {
	if (settings.defense and bb.under_attack.active and combat_count > 0) {
		return ForceEvaluation{SquadState::Defend, false, "town_under_attack"};
	}
	const bool feudal_raid = bb.is_feudal_raid();
	if (settings.retreat and (current == SquadState::Advance or current == SquadState::Engage)) {
		if (not feudal_raid and bb.threat.enemy_fortifications > 0 and bb.threat.own_siege == 0 and combat_count < 14) {
			return ForceEvaluation{SquadState::Retreat, true, "fortification_no_siege"};
		}
		if ((bb.threat.military_level <= -2 and (not feudal_raid or bb.threat.enemy_military >= combat_count))
		    or (wave_peak_size >= 4 and combat_count * 2 <= wave_peak_size)) {
			return ForceEvaluation{SquadState::Retreat, true, "attrition_or_inferior"};
		}
	}
	if (current == SquadState::Retreat) {
		if (at - state_entered_at < time::time_t{10}) {
			return ForceEvaluation{SquadState::Retreat, true, "retreating"};
		}
		return ForceEvaluation{SquadState::Regroup, false, "retreat_to_regroup"};
	}
	if (current == SquadState::Regroup) {
		if (at - state_entered_at < time::time_t{8}) {
			return ForceEvaluation{SquadState::Regroup, false, "regrouping"};
		}
		return ForceEvaluation{SquadState::Idle, false, "regroup_complete"};
	}

	int64_t base_threshold = 4;
	if (bb.age >= AgePhase::Imperial) {
		base_threshold = 14;
	}
	else if (bb.age >= AgePhase::Castle) {
		base_threshold = 10;
	}
	else if (bb.age >= AgePhase::Feudal) {
		base_threshold = 6;
	}
	bool can_initiate = settings.attacks;
	if (bb.hd_opening == HdOpening::Classic) {
		can_initiate = can_initiate and settings.difficulty >= Difficulty::Moderate
		            and bb.age >= (settings.difficulty == Difficulty::Moderate ? AgePhase::Castle : AgePhase::Feudal)
		            and bb.threat.military_level >= 0;
		base_threshold += 4;
	}
	else if (bb.hd_opening) {
		can_initiate = can_initiate and (feudal_raid or bb.age >= AgePhase::Castle);
		if (feudal_raid) {
			base_threshold = settings.difficulty >= Difficulty::Hard ? 4 : 6;
		}
	}
	const int64_t attack_threshold = std::max<int64_t>(
		1, std::min<int64_t>(base_threshold, std::max<int64_t>(3, settings.army * 2 / 3)));

	if (can_initiate and combat_count >= attack_threshold) {
		if (enemy_visible) {
			return ForceEvaluation{SquadState::Engage, false, "engage_visible_enemy"};
		}
		if (current == SquadState::Idle and has_remembered_base) {
			return ForceEvaluation{SquadState::Assemble, false, "assemble_for_attack"};
		}
		if (current == SquadState::Assemble and has_remembered_base) {
			if (at - state_entered_at >= time::time_t{8}) {
				return ForceEvaluation{SquadState::Advance, false, "advance_to_remembered_base"};
			}
			return ForceEvaluation{SquadState::Assemble, false, "assembling"};
		}
		if (current == SquadState::Advance and has_remembered_base) {
			return ForceEvaluation{SquadState::Advance, false, "advancing"};
		}
	}
	return ForceEvaluation{SquadState::Idle, false, "idle"};
}

/** Pick an explored frontier tile near home across rotating compass sectors to locate unseen resources. */
std::optional<Order> choose_home_frontier_scout(
	const GameState &game,
	const VisibilitySnapshot &view,
	const std::vector<std::shared_ptr<GameEntity>> &idle_workers,
	const coord::tile &home,
	uint64_t &sector_index,
	time::time_t at) {
	(void)at;
	if (idle_workers.empty()) {
		return std::nullopt;
	}
	const auto map = game.get_map();
	const auto navigation = map ? map->get_navigation_service() : nullptr;
	if (not navigation or not navigation->grid()) {
		return std::nullopt;
	}
	const auto &grid = *navigation->grid();
	const int64_t width = static_cast<int64_t>(view.width);
	const int64_t height = static_cast<int64_t>(view.height);
	if (width < 3 or height < 3) {
		return std::nullopt;
	}
	static constexpr std::array<std::pair<int64_t, int64_t>, 8> DIRS{{
		{1, 0}, {0, 1}, {-1, 0}, {0, -1},
		{1, 1}, {-1, 1}, {1, -1}, {-1, -1},
	}};
	const auto &[dir_x, dir_y] = DIRS[sector_index % DIRS.size()];
	const auto &worker = idle_workers[sector_index % idle_workers.size()];

	std::optional<std::pair<int64_t, int64_t>> best;
	int64_t best_score = std::numeric_limits<int64_t>::min();
	const int64_t x_min = std::max<int64_t>(1, home.ne - 16);
	const int64_t x_max = std::min<int64_t>(width - 2, home.ne + 16);
	const int64_t y_min = std::max<int64_t>(1, home.se - 16);
	const int64_t y_max = std::min<int64_t>(height - 2, home.se + 16);
	for (int64_t y = y_min; y <= y_max; ++y) {
		for (int64_t x = x_min; x <= x_max; ++x) {
			if (view.at(x, y) == TileVisibility::Unexplored
			    or not grid.is_walkable({static_cast<int>(x), static_cast<int>(y)})) {
				continue;
			}
			if (not (view.at(x + 1, y) == TileVisibility::Unexplored
			         or view.at(x - 1, y) == TileVisibility::Unexplored
			         or view.at(x, y + 1) == TileVisibility::Unexplored
			         or view.at(x, y - 1) == TileVisibility::Unexplored)) {
				continue;
			}
			const int64_t rx = x - home.ne;
			const int64_t ry = y - home.se;
			const int64_t dot = rx * dir_x + ry * dir_y;
			const int64_t dist = std::abs(rx) + std::abs(ry);
			const int64_t score = dot * 6 - dist * 3;
			if (not best or score > best_score) {
				best_score = score;
				best = std::pair<int64_t, int64_t>{x, y};
			}
		}
	}
	if (not best) {
		return std::nullopt;
	}
	++sector_index;
	return Order{
		.kind = "MOVE",
		.actor = worker->get_id(),
		.actors = {worker->get_id()},
		.target = 0,
		.option = {},
		.destination = coord::phys3{
			coord::phys_t{static_cast<double>(best->first)},
			coord::phys_t{static_cast<double>(best->second)},
			0,
		},
	};
}

class ForceController {
public:
	template <typename Archive>
	void checkpoint(Archive &ar) {
		ar(this->state, this->state_entered_at, this->wave_peak_size, this->active_scout_id,
		   this->scout_goal, this->scout_goal_until, this->scout_dir_x, this->scout_dir_y, this->dodge_cooldown);
	}

	void remap_checkpoint(const std::map<entity_id_t, entity_id_t> &ids) {
		const auto scout = ids.find(this->active_scout_id);
		this->active_scout_id = scout == ids.end() ? 0 : scout->second;
		remap_checkpoint_keys(this->dodge_cooldown, ids);
	}
	static constexpr size_t MAX_SQUAD_BATCH = 12;

	void update_state(const Blackboard &bb,
	                  const Profile &settings,
	                  const WorldObservation &obs,
	                  time::time_t at) {
		int64_t combat_count = 0;
		for (const auto &entity : obs.owned) {
			if (is_combat_unit(*entity)) {
				++combat_count;
			}
		}
		const auto eval = evaluate_squad_state(
			this->state,
			bb,
			settings,
			combat_count,
			this->wave_peak_size,
			not obs.enemies.empty(),
			bb.remembered_enemy_base.has_value(),
			at,
			this->state_entered_at);
		if (eval.next_state != this->state) {
			log::log(INFO << "AI " << strategy_name(settings.strategy) << " player=" << settings.player
			              << " squad=" << squad_state_name(this->state)
			              << "->" << squad_state_name(eval.next_state)
			              << " reason=" << eval.reason);
			this->state = eval.next_state;
			this->state_entered_at = at;
		}
		if (this->state == SquadState::Idle or this->state == SquadState::Regroup) {
			this->wave_peak_size = 0;
		}
		else if (this->state == SquadState::Assemble
		         or this->state == SquadState::Advance
		         or this->state == SquadState::Engage) {
			this->wave_peak_size = std::max(this->wave_peak_size, combat_count);
		}
	}

	SquadState current_state() const {
		return this->state;
	}

	std::optional<Order> choose_urgent_defense_or_retreat(
		const WorldObservation &obs,
		const Blackboard &bb,
		const Profile &settings,
		const std::map<entity_id_t, time::time_t> &cooldown,
		time::time_t at) const {
		if (settings.retreat and not obs.enemies.empty() and bb.has_home) {
			const int64_t home_margin = coord::phys_t{3}.get_raw_value();
			const int64_t danger_raw = coord::phys_t{5}.get_raw_value();
			for (const auto &entity : obs.owned) {
				const auto id = entity->get_id();
				if (cooldown.contains(id) and cooldown.at(id) > at) {
					continue;
				}
				const auto live = entity->try_get_component_as<component::Live>(component::component_t::LIVE);
				if (not live) {
					continue;
				}
				const auto hp = live->get_attribute_value(at, "de2_base.data.util.attribute.types.Health");
				const auto maximum = live->get_attribute_max("de2_base.data.util.attribute.types.Health");
				if (not hp or not maximum) {
					continue;
				}
				const auto pos = position_of(*entity, at);
				if (is_combat_unit(*entity)) {
					if (*hp * 3 < *maximum and manhattan_distance(pos, bb.home_anchor) > home_margin) {
						if (entity->is_transformable and entity->unpacked) {
							if (auto pack = transform_order(*entity)) {
								return pack;
							}
							continue;
						}
						return Order{
							.kind = "MOVE",
							.actor = id,
							.actors = {id},
							.target = 0,
							.option = {},
							.destination = bb.home_anchor,
						};
					}
				}
				else if (entity->has_component(component::component_t::GATHER)
				         and *hp * 2 < *maximum
				         and manhattan_distance(pos, bb.home_anchor) > coord::phys_t{4}.get_raw_value()
				         and obs.enemy_grid.any_within_manhattan(pos, danger_raw, true)) {
					return Order{
						.kind = "MOVE",
						.actor = id,
						.actors = {id},
						.target = 0,
						.option = {},
						.destination = bb.home_anchor,
					};
				}
			}
		}

		if (this->state == SquadState::Defend and not obs.enemies.empty()) {
			std::vector<entity_id_t> defenders;
			defenders.reserve(MAX_SQUAD_BATCH);
			for (const auto &entity : obs.owned) {
				const auto id = entity->get_id();
				if (not is_combat_unit(*entity) or (cooldown.contains(id) and cooldown.at(id) > at)) {
					continue;
				}
				const auto attack = entity->try_get_component_as<component::Attack>(component::component_t::ATTACK);
				if (not attack or attack->is_active()) {
					continue;
				}
				if (entity->is_transformable and not entity->unpacked) {
					if (auto unpack = transform_order(*entity)) {
						return unpack;
					}
					continue;
				}
				defenders.push_back(id);
				if (defenders.size() >= MAX_SQUAD_BATCH) {
					break;
				}
			}
			if (not defenders.empty()) {
				const auto anchor = bb.under_attack.active ? bb.under_attack.threat_pos : bb.home_anchor;
				if (const auto target_id = pick_priority_enemy(obs, anchor, bb.threat.own_siege > 0, at)) {
					return Order{
						.kind = "ATTACK",
						.actor = defenders.front(),
						.actors = std::move(defenders),
						.target = target_id,
					};
				}
			}
		}

		if (this->state == SquadState::Retreat and bb.has_home) {
			const int64_t rally_margin = coord::phys_t{5}.get_raw_value();
			std::vector<entity_id_t> retreating;
			retreating.reserve(MAX_SQUAD_BATCH);
			for (const auto &entity : obs.owned) {
				const auto id = entity->get_id();
				if (not is_combat_unit(*entity) or (cooldown.contains(id) and cooldown.at(id) > at)) {
					continue;
				}
				if (entity->is_transformable and entity->unpacked) {
					if (auto pack = transform_order(*entity)) {
						return pack;
					}
					continue;
				}
				if (manhattan_distance(position_of(*entity, at), bb.home_anchor) > rally_margin) {
					retreating.push_back(id);
					if (retreating.size() >= MAX_SQUAD_BATCH) {
						break;
					}
				}
			}
			if (not retreating.empty()) {
				return Order{
					.kind = "MOVE",
					.actor = retreating.front(),
					.actors = std::move(retreating),
					.target = 0,
					.option = {},
					.destination = bb.home_anchor,
				};
			}
		}
		return std::nullopt;
	}

	std::optional<Order> choose_offense_or_scout(
		const GameState &game,
		const VisibilitySnapshot &view,
		const WorldObservation &obs,
		Blackboard &bb,
		const Profile &settings,
		const std::map<entity_id_t, time::time_t> &cooldown,
		uint64_t &random,
		time::time_t at) {
		if (this->state == SquadState::Engage and not obs.enemies.empty()) {
			std::vector<entity_id_t> attackers;
			int64_t sum_ne = 0;
			int64_t sum_se = 0;
			bool has_siege_in_batch = false;
			attackers.reserve(MAX_SQUAD_BATCH);
			for (const auto &entity : obs.owned) {
				const auto id = entity->get_id();
				if (not is_combat_unit(*entity) or (cooldown.contains(id) and cooldown.at(id) > at)) {
					continue;
				}
				const auto attack = entity->try_get_component_as<component::Attack>(component::component_t::ATTACK);
				if (not attack or attack->is_active()) {
					continue;
				}
				if (entity->is_transformable and not entity->unpacked) {
					if (auto unpack = transform_order(*entity)) {
						return unpack;
					}
					continue;
				}
				const auto pos = position_of(*entity, at);
				sum_ne += pos.ne.get_raw_value();
				sum_se += pos.se.get_raw_value();
				if (classify_definition(entity->definition) == UnitRole::Siege) {
					has_siege_in_batch = true;
				}
				attackers.push_back(id);
				if (attackers.size() >= MAX_SQUAD_BATCH) {
					break;
				}
			}
			if (not attackers.empty()) {
				const auto n = static_cast<int64_t>(attackers.size());
				const coord::phys3 centroid{
					coord::phys_t::from_raw_value(sum_ne / n),
					coord::phys_t::from_raw_value(sum_se / n),
					0,
				};
			if (const auto target_id = pick_priority_enemy(obs, centroid, has_siege_in_batch, at, bb.is_feudal_raid())) {
					return Order{
						.kind = "ATTACK",
						.actor = attackers.front(),
						.actors = std::move(attackers),
						.target = target_id,
					};
				}
			}
		}

		if (this->state == SquadState::Assemble and bb.has_home) {
			const int64_t spread_limit = coord::phys_t{10}.get_raw_value();
			std::vector<entity_id_t> stragglers;
			stragglers.reserve(MAX_SQUAD_BATCH);
			for (const auto &entity : obs.owned) {
				const auto id = entity->get_id();
				if (not is_combat_unit(*entity) or id == this->active_scout_id
				    or (cooldown.contains(id) and cooldown.at(id) > at)) {
					continue;
				}
				const auto attack = entity->try_get_component_as<component::Attack>(component::component_t::ATTACK);
				if (attack and attack->is_active()) {
					continue;
				}
				if (entity->is_transformable and entity->unpacked) {
					if (auto pack = transform_order(*entity)) {
						return pack;
					}
					continue;
				}
				if (manhattan_distance(position_of(*entity, at), bb.home_anchor) > spread_limit) {
					stragglers.push_back(id);
					if (stragglers.size() >= MAX_SQUAD_BATCH) {
						break;
					}
				}
			}
			if (not stragglers.empty()) {
				return Order{
					.kind = "MOVE",
					.actor = stragglers.front(),
					.actors = std::move(stragglers),
					.target = 0,
					.option = {},
					.destination = bb.home_anchor,
				};
			}
		}

		if (this->state == SquadState::Advance and bb.remembered_enemy_base) {
			const auto dest = *bb.remembered_enemy_base;
			const int64_t arrive_raw = coord::phys_t{5}.get_raw_value();
			bool arrived_empty = false;
			std::vector<entity_id_t> marchers;
			marchers.reserve(MAX_SQUAD_BATCH);
			for (const auto &entity : obs.owned) {
				const auto id = entity->get_id();
				if (not is_combat_unit(*entity) or id == this->active_scout_id) {
					continue;
				}
				const auto dist = manhattan_distance(position_of(*entity, at), dest);
				if (dist <= arrive_raw and obs.enemies.empty()) {
					arrived_empty = true;
					break;
				}
				if (cooldown.contains(id) and cooldown.at(id) > at) {
					continue;
				}
				const auto attack = entity->try_get_component_as<component::Attack>(component::component_t::ATTACK);
				if (attack and attack->is_active()) {
					continue;
				}
				if (entity->is_transformable and entity->unpacked) {
					if (auto pack = transform_order(*entity)) {
						return pack;
					}
					continue;
				}
				if (dist > arrive_raw and marchers.size() < MAX_SQUAD_BATCH) {
					marchers.push_back(id);
				}
			}
			if (arrived_empty) {
				bb.remembered_enemy_base.reset();
			}
			else if (not marchers.empty()) {
				return Order{
					.kind = "MOVE",
					.actor = marchers.front(),
					.actors = std::move(marchers),
					.target = 0,
					.option = {},
					.destination = dest,
				};
			}
		}

		if (this->state == SquadState::Idle and bb.has_home and bb.threat.own_military >= 2) {
			const int64_t rally_limit = coord::phys_t{9}.get_raw_value();
			std::vector<entity_id_t> strays;
			strays.reserve(MAX_SQUAD_BATCH);
			for (const auto &entity : obs.owned) {
				const auto id = entity->get_id();
				if (not is_combat_unit(*entity) or id == this->active_scout_id
				    or (cooldown.contains(id) and cooldown.at(id) > at)
				    or (entity->is_transformable and entity->unpacked)) {
					continue;
				}
				const auto attack = entity->try_get_component_as<component::Attack>(component::component_t::ATTACK);
				if (attack and attack->is_active()) {
					continue;
				}
				if (manhattan_distance(position_of(*entity, at), bb.home_anchor) > rally_limit) {
					strays.push_back(id);
					if (strays.size() >= MAX_SQUAD_BATCH) {
						break;
					}
				}
			}
			if (not strays.empty()) {
				return Order{
					.kind = "MOVE",
					.actor = strays.front(),
					.actors = std::move(strays),
					.target = 0,
					.option = {},
					.destination = bb.home_anchor,
				};
			}
		}

		if (settings.scouting and not (bb.remembered_enemy_base.has_value() and bb.threat.own_military <= 1)) {
			return this->choose_scout(game, view, obs, bb, cooldown, random, at);
		}
		return std::nullopt;
	}

private:
	static bool is_combat_unit(const GameEntity &entity) {
		return entity.has_component(component::component_t::ATTACK)
		   and not entity.has_component(component::component_t::GATHER)
		   and not entity.has_component(component::component_t::BUILD);
	}

	static std::optional<Order> transform_order(const GameEntity &entity) {
		for (const auto &option : entity.action_options) {
			if (option.kind == ActionKind::Transform) {
				return Order{
					.kind = "PRODUCE",
					.actor = entity.get_id(),
					.actors = {entity.get_id()},
					.target = 0,
					.option = option.id,
				};
			}
		}
		return std::nullopt;
	}

	static entity_id_t pick_priority_enemy(const WorldObservation &obs,
	                                       const coord::phys3 &from,
	                                       bool include_fortifications,
	                                       time::time_t at,
	                                       bool raiding = false) {
		entity_id_t best_id = 0;
		int best_tier = std::numeric_limits<int>::max();
		int64_t best_score = std::numeric_limits<int64_t>::max();
		const int64_t tile_raw = coord::phys_t::from_int(1).get_raw_value();
		std::vector<coord::phys3> fortifications;
		if (raiding) {
			for (size_t i = 0; i < obs.enemies.size(); ++i) {
				if (classify_definition(obs.enemies[i]->definition) == UnitRole::Fortification) {
					fortifications.push_back(obs.enemy_positions[i]);
				}
			}
		}
		for (size_t i = 0; i < obs.enemies.size(); ++i) {
			const auto &enemy = obs.enemies[i];
			const auto &epos = obs.enemy_positions[i];
			const auto role = classify_definition(enemy->definition);
			const bool is_building = enemy->has_component(component::component_t::BUILD);
			if (raiding and (is_building or std::ranges::any_of(fortifications, [&](const auto &fort) {
				    return manhattan_distance(fort, epos) < 8 * tile_raw;
			    }))) {
				continue;
			}
			int tier = 3;
			if (raiding and role == UnitRole::Villager) {
				tier = 0;
			}
			else if (role == UnitRole::Siege or role == UnitRole::Monk) {
				tier = 0;
			}
			else if (is_combat_role(role) or (not is_building and role != UnitRole::Villager)) {
				tier = 1;
			}
			else if (role == UnitRole::Villager) {
				tier = 2;
			}
			else if (role == UnitRole::Fortification) {
				tier = include_fortifications ? 3 : 5;
			}
			else {
				tier = 3;
			}
			int64_t wounded_bonus_tiles = 0;
			if (not is_building) {
				if (const auto live = enemy->try_get_component_as<component::Live>(component::component_t::LIVE)) {
					const auto hp = live->get_attribute_value(at, "de2_base.data.util.attribute.types.Health");
					const auto mx = live->get_attribute_max("de2_base.data.util.attribute.types.Health");
					if (hp and mx and *mx > 0) {
						wounded_bonus_tiles = ((*mx - *hp) * 4) / *mx;
					}
				}
			}
			const int64_t dist_tiles = manhattan_distance(from, epos) / tile_raw;
			const int64_t score = dist_tiles - wounded_bonus_tiles;
			if (tier < best_tier or (tier == best_tier and score < best_score)) {
				best_tier = tier;
				best_score = score;
				best_id = enemy->get_id();
			}
		}
		return best_id;
	}

	std::optional<Order> choose_scout(const GameState &game,
	                                  const VisibilitySnapshot &view,
	                                  const WorldObservation &obs,
	                                  const Blackboard &bb,
	                                  const std::map<entity_id_t, time::time_t> &cooldown,
	                                  uint64_t &random,
	                                  time::time_t at) {
		auto valid_scout = [&](const GameEntity &entity) {
			return not entity.has_component(component::component_t::GATHER)
			   and not entity.has_component(component::component_t::BUILD)
		   and entity.trader_routes.empty()
			   and not entity.resource_spot
			   and entity.has_component(component::component_t::MOVE)
			   and entity.has_component(component::component_t::COMMANDQUEUE)
			   and not entity.is_transformable;
		};
		std::shared_ptr<GameEntity> scout;
		if (this->active_scout_id != 0) {
			for (const auto &entity : obs.owned) {
				if (entity->get_id() == this->active_scout_id and valid_scout(*entity)) {
					scout = entity;
					break;
				}
			}
			if (not scout) {
				this->active_scout_id = 0;
			}
		}
		if (not scout) {
			for (const auto &entity : obs.owned) {
				if (not valid_scout(*entity)) {
					continue;
				}
				const auto role = classify_definition(entity->definition);
				if (role == UnitRole::Cavalry) {
					scout = entity;
					break;
				}
				if (not scout) {
					scout = entity;
				}
			}
			if (scout) {
				this->active_scout_id = scout->get_id();
			}
		}
		if (not scout) {
			return std::nullopt;
		}
		const auto id = scout->get_id();
		if (cooldown.contains(id) and cooldown.at(id) > at) {
			return std::nullopt;
		}
		const auto attack = scout->try_get_component_as<component::Attack>(component::component_t::ATTACK);
		if (attack and attack->is_active()) {
			return std::nullopt;
		}
		const auto map = game.get_map();
		const auto navigation = map ? map->get_navigation_service() : nullptr;
		if (not navigation or not navigation->grid()) {
			return std::nullopt;
		}
		const auto &grid = *navigation->grid();
		const auto origin = position_of(*scout, at).to_tile();
		auto has_unexplored_neighbor = [&](int64_t gx, int64_t gy) {
			return view.at(gx, gy) == TileVisibility::Unexplored
			    or view.at(gx + 1, gy) == TileVisibility::Unexplored
			    or view.at(gx - 1, gy) == TileVisibility::Unexplored
			    or view.at(gx, gy + 1) == TileVisibility::Unexplored
			    or view.at(gx, gy - 1) == TileVisibility::Unexplored;
		};
		if (this->scout_goal and at < this->scout_goal_until) {
			const int64_t goal_dist = std::max(
				std::abs(origin.ne - this->scout_goal->ne),
				std::abs(origin.se - this->scout_goal->se));
			if (goal_dist > 2 and has_unexplored_neighbor(this->scout_goal->ne, this->scout_goal->se)) {
				return std::nullopt;
			}
		}
		this->scout_goal.reset();

		random = random * 6364136223846793005ULL + 1442695040888963407ULL;
		const auto start = random % 841;
		std::optional<std::pair<int64_t, int64_t>> best;
		int64_t best_score = std::numeric_limits<int64_t>::min();
		int collected = 0;
		for (int64_t candidate = 0; candidate < 128 and collected < 16; ++candidate) {
			const int64_t tile = (start + candidate * 17) % 841;
			const int64_t x = origin.ne + tile % 29 - 14;
			const int64_t y = origin.se + tile / 29 - 14;
			if (x < 1 or y < 1 or x + 1 >= static_cast<int64_t>(view.width)
			    or y + 1 >= static_cast<int64_t>(view.height)
			    or view.at(x, y) == TileVisibility::Unexplored
			    or not grid.is_walkable({static_cast<int>(x), static_cast<int>(y)})) {
				continue;
			}
			if (not (view.at(x + 1, y) == TileVisibility::Unexplored
			         or view.at(x - 1, y) == TileVisibility::Unexplored
			         or view.at(x, y + 1) == TileVisibility::Unexplored
			         or view.at(x, y - 1) == TileVisibility::Unexplored)) {
				continue;
			}
			++collected;
			const int64_t dx = x - origin.ne;
			const int64_t dy = y - origin.se;
			const int64_t dist_cheb = std::max(std::abs(dx), std::abs(dy));
			const int64_t dot_dir = dx * this->scout_dir_x + dy * this->scout_dir_y;
			int64_t score = dist_cheb >= 5
			                    ? 40 + std::min<int64_t>(dist_cheb, 14) * 2
			                    : dist_cheb * 4;
			if (dot_dir > 0) {
				score += 35;
			}
			else if (dot_dir < 0) {
				score -= 15;
			}
			if (bb.has_home) {
				const auto home = bb.home_anchor.to_tile();
				const int64_t home_origin_d = std::abs(origin.ne - home.ne) + std::abs(origin.se - home.se);
				const int64_t home_target_d = std::abs(x - home.ne) + std::abs(y - home.se);
				if (home_target_d > home_origin_d) {
					score += 20;
				}
			}
			if (not best or score > best_score) {
				best_score = score;
				best = std::pair<int64_t, int64_t>{x, y};
			}
		}
		if (best) {
			const int64_t dx = best->first - origin.ne;
			const int64_t dy = best->second - origin.se;
			if (dx != 0 or dy != 0) {
				this->scout_dir_x = dx;
				this->scout_dir_y = dy;
			}
			this->scout_goal = coord::tile{best->first, best->second};
			this->scout_goal_until = at + time::time_t{12};
			return Order{
				.kind = "MOVE",
				.actor = id,
				.actors = {id},
				.target = 0,
				.option = {},
				.destination = coord::phys3{
					coord::phys_t{static_cast<double>(best->first)},
					coord::phys_t{static_cast<double>(best->second)},
					0,
				},
			};
		}
		return std::nullopt;
	}

public:
	std::optional<Order> choose_projectile_dodge(const GameState &game,
	                                             const WorldObservation &obs,
	                                             const Profile &settings,
	                                             const std::map<entity_id_t, time::time_t> &cooldown,
	                                             time::time_t at) {
		if (not settings.dodge_projectiles) {
			return std::nullopt;
		}
		const auto projectiles = game.get_active_projectiles(at);
		if (projectiles.empty()) {
			return std::nullopt;
		}
		const auto map = game.get_map();
		if (not map) {
			return std::nullopt;
		}
		const auto min_lead = time::time_t::from_double(0.15);
		for (const auto &proj : projectiles) {
			if (proj.impact_time <= at + min_lead) {
				continue;
			}
			for (const auto &entity : obs.owned) {
				if (not entity or entity->is_dead() or entity->is_embarked()
				    or entity->has_component(component::component_t::BUILD)
				    or not entity->has_component(component::component_t::MOVE)
				    or not entity->has_component(component::component_t::COMMANDQUEUE)) {
					continue;
				}
				const auto id = entity->get_id();
				if ((cooldown.contains(id) and cooldown.at(id) > at)
				    or (this->dodge_cooldown.contains(id) and this->dodge_cooldown.at(id) > at)) {
					continue;
				}
				const auto pos = position_of(*entity, at);
				const double dist = std::hypot(
					(pos.ne - proj.aim_point.ne).to_double(),
					(pos.se - proj.aim_point.se).to_double());
				if (id != proj.target_id and dist > proj.hit_radius + 0.35) {
					continue;
				}
				const auto nav = map->get_navigation_service(*entity);
				if (not nav or not nav->grid()) {
					continue;
				}
				const auto &grid = *nav->grid();
				double dx = (proj.aim_point.ne - proj.start.ne).to_double();
				double dy = (proj.aim_point.se - proj.start.se).to_double();
				const double len = std::hypot(dx, dy);
				if (len < 1e-4) {
					dx = 1.0;
					dy = 0.0;
				}
				else {
					dx /= len;
					dy /= len;
				}
				const std::array<std::pair<double, double>, 2> perp{{{ -dy, dx }, { dy, -dx }}};
				for (const double step : {2.0, 1.5}) {
					for (const auto &[px, py] : perp) {
						const double tx = pos.ne.to_double() + px * step;
						const double ty = pos.se.to_double() + py * step;
						const int gx = static_cast<int>(std::floor(tx));
						const int gy = static_cast<int>(std::floor(ty));
						if (gx < 1 or gy < 1 or not grid.is_walkable({gx, gy})) {
							continue;
						}
						this->dodge_cooldown[id] = at + time::time_t::from_double(1.5);
						return Order{
							.kind = "MOVE",
							.actor = id,
							.actors = {id},
							.target = 0,
							.option = {},
							.destination = coord::phys3{coord::phys_t{tx}, coord::phys_t{ty}, pos.up},
						};
					}
				}
			}
		}
		return std::nullopt;
	}

private:
	SquadState state = SquadState::Idle;
	time::time_t state_entered_at = time::time_t::zero();
	int64_t wave_peak_size = 0;
	entity_id_t active_scout_id = 0;
	std::optional<coord::tile> scout_goal;
	time::time_t scout_goal_until = time::time_t::zero();
	int64_t scout_dir_x = 1;
	int64_t scout_dir_y = 0;
	std::map<entity_id_t, time::time_t> dodge_cooldown;
};

} // namespace openage::gamestate::ai
