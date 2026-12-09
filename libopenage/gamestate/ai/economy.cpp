// Copyright 2026+ the openage authors. See copying.md for legal info.

module;

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "coord/phys.h"
#include "coord/tile.h"
#include "gamestate/component/api/attack.h"
#include "gamestate/component/api/build.h"
#include "gamestate/component/api/footprint.h"
#include "gamestate/component/api/gather.h"
#include "gamestate/component/types.h"
#include "gamestate/event/economy_action.h"
#include "gamestate/game_entity.h"
#include "gamestate/game_state.h"
#include "gamestate/map.h"
#include "gamestate/player.h"
#include "gamestate/types.h"
#include "gamestate/visibility.h"
#include "pathfinding/grid_astar.h"
#include "scenario/dynamic_occupancy.h"
#include "time/time.h"

export module openage.gamestate.ai.economy;

import nyan;
import openage.gamestate.ai.types;
import openage.gamestate.ai.blackboard;
import openage.gamestate.ai.checkpoint;

export namespace openage::gamestate::ai {

/** Per-epoch cache avoiding repeated expensive nyan prerequisite checks across entities. */
class ActionAvailabilityCache {
public:
	void clear() {
		this->available.clear();
	}

	void sync_epoch(uint64_t current_epoch) {
		if (current_epoch != this->epoch) {
			this->available.clear();
			this->epoch = current_epoch;
		}
	}

	bool check(const ActionOption &option,
	           const GameState &game,
	           const Player &player,
	           time::time_t at) {
		const auto it = this->available.find(option.id);
		if (it != this->available.end()) {
			return it->second;
		}
		const bool ok = event::action_available(option, game, player, at);
		this->available.emplace(option.id, ok);
		return ok;
	}

private:
	uint64_t epoch = 0;
	std::map<nyan::fqon_t, bool> available;
};

Stockpile distribute_largest_remainder(int64_t total_workers, const std::array<int64_t, 4> &weights) {
	if (total_workers <= 0) {
		return Stockpile{};
	}
	std::array<int64_t, 4> eff = weights;
	int64_t weight_sum = eff[0] + eff[1] + eff[2] + eff[3];
	if (weight_sum <= 0) {
		eff = {50, 50, 0, 0};
		weight_sum = 100;
	}
	std::array<int64_t, 4> counts{};
	std::array<int64_t, 4> remainders{};
	int64_t allocated = 0;
	for (size_t i = 0; i < 4; ++i) {
		const int64_t num = total_workers * eff[i];
		counts[i] = num / weight_sum;
		remainders[i] = num % weight_sum;
		allocated += counts[i];
	}
	int64_t left = total_workers - allocated;
	while (left > 0) {
		size_t best_idx = 0;
		for (size_t i = 1; i < 4; ++i) {
			if (remainders[i] > remainders[best_idx]) {
				best_idx = i;
			}
		}
		++counts[best_idx];
		remainders[best_idx] = -1;
		--left;
	}
	return Stockpile{
		.food = counts[0],
		.wood = counts[1],
		.gold = counts[2],
		.stone = counts[3],
	};
}

/** Compute deterministic integer villager targets across Food/Wood/Gold/Stone via Largest Remainder. */
Stockpile compute_gatherer_targets(int64_t total_workers,
                                   AgePhase age,
                                   ArmyFocus focus,
                                   const Stockpile &stockpile,
                                   bool under_attack,
                                   bool has_gold,
                                   bool has_stone,
                                   bool need_house_wood = false,
                                   int64_t castle_count = 0,
                                   std::optional<HdOpening> opening = std::nullopt) {
	if (total_workers <= 0) {
		return Stockpile{};
	}
	if (age <= AgePhase::DarkToFeudal and total_workers <= 15) {
		if (need_house_wood and stockpile.wood < 30) {
			const int64_t wood_workers = total_workers <= 2 ? 1 : std::min<int64_t>(2, total_workers / 2);
			return Stockpile{.food = total_workers - wood_workers, .wood = wood_workers};
		}
		if (total_workers <= 6) {
			return Stockpile{.food = total_workers};
		}
		if (total_workers <= 10) {
			return Stockpile{.food = 6, .wood = total_workers - 6};
		}
		if (total_workers <= 14) {
			return Stockpile{.food = total_workers - 4, .wood = 4};
		}
		return Stockpile{.food = 10, .wood = 5};
	}

	std::array<int64_t, 4> weights{45, 35, 15, 5};
	if (age <= AgePhase::DarkToFeudal) {
		weights = {55, 35, 10, 0};
	}
	else if (age <= AgePhase::FeudalToCastle) {
		if (focus == ArmyFocus::ArcherLine) {
			weights = {34, 40, 26, 0};
		}
		else if (focus == ArmyFocus::CounterSkirmisher) {
			weights = {45, 45, 10, 0};
		}
		else if (focus == ArmyFocus::CounterSpear) {
			weights = {48, 38, 10, 4};
		}
		else if (focus == ArmyFocus::CavalryLine) {
			weights = {46, 32, 22, 0};
		}
		else {
			weights = {45, 35, 15, 5};
		}
	}
	else if (age <= AgePhase::CastleToImperial) {
		const int64_t stone_w = (castle_count < 2 and not under_attack) ? 8 : 4;
		if (focus == ArmyFocus::SiegePush) {
			weights = {30, 34, 36 - stone_w, stone_w};
		}
		else if (focus == ArmyFocus::ArcherLine) {
			weights = {32, 36, 32 - stone_w, stone_w};
		}
		else {
			weights = {40, 28, 32 - stone_w, stone_w};
		}
	}
	else {
		const int64_t stone_w = (castle_count < 2 and not under_attack) ? 6 : 3;
		if (focus == ArmyFocus::SiegePush) {
			weights = {28, 32, 40 - stone_w, stone_w};
		}
		else if (focus == ArmyFocus::ArcherLine) {
			weights = {30, 35, 35 - stone_w, stone_w};
		}
		else {
			weights = {35, 25, 40 - stone_w, stone_w};
		}
	}

	if (opening and age <= AgePhase::FeudalToCastle) {
		switch (*opening) {
		case HdOpening::Classic:
			weights = {55, 30, 10, 5};
			break;
		case HdOpening::FeudalPressure:
			weights = age <= AgePhase::DarkToFeudal ? std::array<int64_t, 4>{55, 35, 10, 0}
			                                       : std::array<int64_t, 4>{30, 45, 25, 0};
			break;
		case HdOpening::FastCastle:
			weights = {65, 20, 15, 0};
			break;
		case HdOpening::Expand:
			weights = {55, 25, 15, 5};
			break;
		}
	}

	if (stockpile.food < 100) {
		weights[0] += 10;
	}
	if (stockpile.wood < 100) {
		weights[1] += 10;
	}
	if (has_gold and stockpile.gold < 100) {
		weights[2] += 10;
	}
	if (under_attack and weights[3] > 0) {
		const int64_t half = weights[3] / 2;
		weights[0] += half;
		weights[2] += weights[3] - half;
		weights[3] = 0;
	}
	if (not has_gold) {
		weights[2] = 0;
	}
	if (not has_stone) {
		weights[3] = 0;
	}

	return distribute_largest_remainder(total_workers, weights);
}

class GathererAllocator {
public:
	struct Assignment {
		entity_id_t spot_id = 0;
		nyan::fqon_t resource;
		coord::phys3 spot_pos{0, 0, 0};

		template <typename Archive>
		void checkpoint(Archive &ar) { ar(this->spot_id, this->resource, this->spot_pos); }
	};

	template <typename Archive>
	void checkpoint(Archive &ar) { ar(this->assignments); }

	void remap_checkpoint(const std::map<entity_id_t, entity_id_t> &ids) {
		std::erase_if(this->assignments, [&ids](const auto &entry) { return not ids.contains(entry.second.spot_id); });
		for (auto &[worker, assignment] : this->assignments) {
			assignment.spot_id = ids.at(assignment.spot_id);
		}
		remap_checkpoint_keys(this->assignments, ids);
	}

	void prune(const GameState &game, const WorldObservation &obs, time::time_t /* at */) {
		const int64_t danger_raw = coord::phys_t{7}.get_raw_value();
		std::erase_if(this->assignments, [&](const auto &entry) {
			const auto worker_id = entry.first;
			if (not game.has_game_entity(worker_id) or game.get_game_entity(worker_id)->is_dead()) {
				return true;
			}
			const auto spot_id = entry.second.spot_id;
			if (not game.has_game_entity(spot_id)) {
				return true;
			}
			const auto &spot = game.get_game_entity(spot_id);
			if ((spot->is_dead() and not spot->is_harvestable_carcass())
			    or not spot->resource_spot or spot->resource_spot->remaining <= 0) {
				return true;
			}
			return obs.enemy_grid.any_within_manhattan(entry.second.spot_pos, danger_raw, true);
		});
	}

	void on_gather_committed(entity_id_t worker_id,
	                         entity_id_t spot_id,
	                         const nyan::fqon_t &resource,
	                         const coord::phys3 &spot_pos) {
		this->assignments.insert_or_assign(worker_id, Assignment{spot_id, resource, spot_pos});
	}

	void on_worker_freed(entity_id_t worker_id) {
		this->assignments.erase(worker_id);
	}

	int64_t assigned_for(std::string_view resource) const {
		int64_t count = 0;
		for (const auto &[worker_id, assignment] : this->assignments) {
			(void)worker_id;
			if (assignment.resource == resource) {
				++count;
			}
		}
		return count;
	}

	int64_t count_idle_farms(const Blackboard &bb) const {
		int64_t idle = 0;
		for (const auto farm_id : bb.completed_farm_ids) {
			bool busy = false;
			for (const auto &[worker_id, assignment] : this->assignments) {
				(void)worker_id;
				if (assignment.spot_id == farm_id) {
					busy = true;
					break;
				}
			}
			if (not busy) {
				++idle;
			}
		}
		return idle;
	}

	bool has_safe_non_farm_food(const WorldObservation &obs) const {
		for (const auto &[spot, pos] : obs.safe_resources) {
			(void)pos;
			if (spot->resource_spot->resource == FOOD_FQON and not spot->definition.ends_with(".Farm")) {
				return true;
			}
		}
		return false;
	}

	std::optional<Order> choose_gather(const WorldObservation &obs,
	                                   const Blackboard &bb,
	                                   const Stockpile &stockpile,
	                                   const std::map<entity_id_t, time::time_t> &cooldown,
	                                   time::time_t at,
	                                   bool need_house_wood = false,
	                                   const std::optional<Stockpile> &mission_deficit = std::nullopt,
	                                   bool strict_mission_deficit = false) {
		if (obs.safe_resources.empty()) {
			return std::nullopt;
		}
		bool has_food = false;
		bool has_wood = false;
		bool has_gold = false;
		bool has_stone = false;
		for (const auto &[spot, pos] : obs.safe_resources) {
			(void)pos;
			const auto &res = spot->resource_spot->resource;
			has_food = has_food or (res == FOOD_FQON);
			has_wood = has_wood or (res == WOOD_FQON);
			has_gold = has_gold or (res == GOLD_FQON);
			has_stone = has_stone or (res == STONE_FQON);
		}
		std::optional<Stockpile> active_deficit;
		if (mission_deficit) {
			const std::array<int64_t, 4> rem_weights{
				has_food ? std::max<int64_t>(0, mission_deficit->food) : 0,
				has_wood ? std::max<int64_t>(0, mission_deficit->wood) : 0,
				has_gold ? std::max<int64_t>(0, mission_deficit->gold) : 0,
				has_stone ? std::max<int64_t>(0, mission_deficit->stone) : 0,
			};
			if (rem_weights[0] + rem_weights[1] + rem_weights[2] + rem_weights[3] > 0) {
				active_deficit = distribute_largest_remainder(bb.threat.own_workers, rem_weights);
			}
			else if (strict_mission_deficit and mission_deficit->sum() > 0) {
				active_deficit = Stockpile{};
			}
		}
		const auto targets = active_deficit
		                         ? *active_deficit
		                         : compute_gatherer_targets(
		                               bb.threat.own_workers,
		                               bb.age,
		                               bb.focus,
		                               stockpile,
		                               bb.under_attack.active,
		                               has_gold,
		                               has_stone,
		                               need_house_wood and has_wood,
		                               bb.castle_count,
		                               bb.hd_opening);

		std::map<nyan::fqon_t, int64_t> current_counts;
		for (const auto &[worker_id, assignment] : this->assignments) {
			(void)worker_id;
			++current_counts[assignment.resource];
		}

		auto target_of = [&](const nyan::fqon_t &res) -> int64_t {
			if (res == FOOD_FQON) {
				return targets.food;
			}
			if (res == WOOD_FQON) {
				return targets.wood;
			}
			if (res == GOLD_FQON) {
				return targets.gold;
			}
			if (res == STONE_FQON) {
				return targets.stone;
			}
			return 0;
		};

		if (active_deficit) {
			for (auto it = this->assignments.begin(); it != this->assignments.end();) {
				const auto worker_id = it->first;
				const auto &res = it->second.resource;
				if ((not cooldown.contains(worker_id) or cooldown.at(worker_id) <= at)
				    and target_of(res) == 0) {
					if (current_counts[res] > 0) {
						--current_counts[res];
					}
					it = this->assignments.erase(it);
				}
				else {
					++it;
				}
			}
		}
		else {
			// Rebalance one worker when a high-target or survival resource has zero active gatherers.
			const std::array<std::pair<std::string_view, bool>, 3> rebalance_checks{{
				{WOOD_FQON, has_wood and (need_house_wood or stockpile.wood < 150)},
				{FOOD_FQON, has_food and stockpile.food < 150},
				{GOLD_FQON, has_gold and stockpile.gold < 150},
			}};
			for (const auto &[res_name, needed] : rebalance_checks) {
				const nyan::fqon_t res_fqon{res_name};
				const int64_t min_target = (res_name == WOOD_FQON and need_house_wood) ? 1 : 2;
				const auto assigned = current_counts[res_fqon];
				const bool can_rebalance = assigned == 0 or (bb.hd_opening and target_of(res_fqon) - assigned >= 3);
				if (not needed or not can_rebalance or target_of(res_fqon) < min_target) {
					continue;
				}
				entity_id_t donor = 0;
				int64_t worst_surplus = 0;
				for (const auto &[worker_id, assignment] : this->assignments) {
					if (cooldown.contains(worker_id) and cooldown.at(worker_id) > at) {
						continue;
					}
					const int64_t surplus = current_counts[assignment.resource] - target_of(assignment.resource);
					if (surplus > worst_surplus) {
						worst_surplus = surplus;
						donor = worker_id;
					}
				}
				if (donor != 0) {
					--current_counts[this->assignments.at(donor).resource];
					this->assignments.erase(donor);
					break;
				}
			}
		}

		for (const auto &entity : obs.owned) {
			const auto id = entity->get_id();
			if (cooldown.contains(id) and cooldown.at(id) > at) {
				continue;
			}
			if (entity->building_site != 0 or this->assignments.contains(id)) {
				continue;
			}
			const auto gather = entity->try_get_component_as<component::Gather>(component::component_t::GATHER);
			if (not gather) {
				continue;
			}
			const auto attack = entity->try_get_component_as<component::Attack>(component::component_t::ATTACK);
			if (attack and attack->is_active()) {
				continue;
			}
			const auto actor_pos = position_of(*entity, at);
			const GameEntity *best_spot = nullptr;
			int64_t best_deficit = std::numeric_limits<int64_t>::min();
			int64_t best_dist = std::numeric_limits<int64_t>::max();
			for (const auto &[spot, spot_pos] : obs.safe_resources) {
				if (not gather->find_ability(spot->resource_spot->definition)) {
					continue;
				}
				const auto &res_type = spot->resource_spot->resource;
				if (active_deficit and target_of(res_type) <= 0) {
					continue;
				}
				const int64_t deficit = target_of(res_type) - current_counts[res_type];
				const int64_t dist = manhattan_distance(actor_pos, spot_pos);
				const bool better_deficit = (deficit > 0 and best_deficit <= 0)
				                         or (deficit > best_deficit and (best_deficit <= 0 or deficit - best_deficit >= 2));
				const bool comparable_closer = best_spot != nullptr and ((deficit > 0) == (best_deficit > 0))
				                            and std::abs(deficit - best_deficit) <= 1 and dist < best_dist;
				const bool strictly_closer_tie = (deficit == best_deficit and dist < best_dist);
				if (best_spot == nullptr or better_deficit or comparable_closer or strictly_closer_tie) {
					best_spot = spot.get();
					best_deficit = deficit;
					best_dist = dist;
				}
			}
			if (best_spot != nullptr) {
				return Order{
					.kind = "GATHER",
					.actor = id,
					.actors = {id},
					.target = best_spot->get_id(),
				};
			}
		}
		return std::nullopt;
	}

	bool is_assigned(entity_id_t id) const {
		return this->assignments.contains(id);
	}

private:
	std::map<entity_id_t, Assignment> assignments;
};

/** Slow-path spatial clustering of safe natural resource spots for dropsite placement. */
class ResourceClusterIndex {
public:
	struct Cluster {
		nyan::fqon_t resource;
		int64_t count = 0;
		coord::phys3 centroid{0, 0, 0};
		coord::phys3 representative{0, 0, 0};
	};

	void refresh(const WorldObservation &obs,
	             const coord::phys3 &home,
	             uint64_t structure_epoch,
	             time::time_t at,
	             bool force = false) {
		if (not force and this->has_data and structure_epoch == this->last_epoch
		    and at >= this->refreshed_at and at - this->refreshed_at < time::time_t{5}) {
			return;
		}
		this->last_epoch = structure_epoch;
		this->refreshed_at = at;
		this->has_data = true;
		this->clusters.clear();

		constexpr int64_t cell_tiles = 6;
		const int64_t cell_raw = coord::phys_t::from_int(cell_tiles).get_raw_value();
		struct Accum {
			nyan::fqon_t res;
			int64_t count = 0;
			int64_t sum_ne = 0;
			int64_t sum_se = 0;
			coord::phys3 rep{0, 0, 0};
			int64_t best_home_dist = std::numeric_limits<int64_t>::max();
		};
		std::map<std::pair<nyan::fqon_t, std::pair<int64_t, int64_t>>, Accum> buckets;
		for (const auto &[spot, pos] : obs.safe_resources) {
			if (spot->definition.ends_with(".Farm")) {
				continue;
			}
			const auto &res = spot->resource_spot->resource;
			const int64_t gx = pos.ne.get_raw_value() / cell_raw;
			const int64_t gy = pos.se.get_raw_value() / cell_raw;
			auto &acc = buckets[{res, {gx, gy}}];
			if (acc.res.empty()) {
				acc.res = res;
			}
			++acc.count;
			acc.sum_ne += pos.ne.get_raw_value();
			acc.sum_se += pos.se.get_raw_value();
			const int64_t hd = manhattan_distance(home, pos);
			if (hd < acc.best_home_dist) {
				acc.best_home_dist = hd;
				acc.rep = pos;
			}
		}
		this->clusters.reserve(buckets.size());
		for (const auto &[key, acc] : buckets) {
			(void)key;
			this->clusters.push_back(Cluster{
				.resource = acc.res,
				.count = acc.count,
				.centroid = coord::phys3{
					coord::phys_t::from_raw_value(acc.sum_ne / acc.count),
					coord::phys_t::from_raw_value(acc.sum_se / acc.count),
					0,
				},
				.representative = acc.rep,
			});
		}
	}

	std::optional<coord::phys3> best_dropsite_anchor(std::string_view resource,
	                                                 const std::vector<coord::phys3> &existing_dropsites,
	                                                 const coord::phys3 &home,
	                                                 int min_sep_tiles,
	                                                 int64_t min_cluster_count = 2) const {
		const int64_t sep_raw = coord::phys_t::from_int(min_sep_tiles).get_raw_value();
		const int64_t tile_raw = coord::phys_t::from_int(1).get_raw_value();
		for (const int64_t min_cnt : {min_cluster_count, int64_t{1}}) {
			const Cluster *best = nullptr;
			int64_t best_score = std::numeric_limits<int64_t>::max();
			for (const auto &c : this->clusters) {
				if (c.resource != resource or c.count < min_cnt) {
					continue;
				}
				const bool too_close = std::ranges::any_of(existing_dropsites, [&](const coord::phys3 &dpos) {
					return manhattan_distance(c.representative, dpos) < sep_raw;
				});
				if (too_close) {
					continue;
				}
				const int64_t dist_tiles = manhattan_distance(home, c.representative) / tile_raw;
				const int64_t score = dist_tiles - std::min<int64_t>(c.count, 10) * 2;
				if (score < best_score) {
					best_score = score;
					best = &c;
				}
			}
			if (best != nullptr) {
				return best->representative;
			}
		}
		return std::nullopt;
	}

	std::optional<int64_t> min_dropsite_distance_tiles(std::string_view resource,
	                                                   const std::vector<coord::phys3> &existing_dropsites,
	                                                   const coord::phys3 &home) const {
		const Cluster *target = nullptr;
		int64_t best_home_dist = std::numeric_limits<int64_t>::max();
		for (const auto &c : this->clusters) {
			if (c.resource != resource) {
				continue;
			}
			const int64_t d = manhattan_distance(home, c.representative);
			if (d < best_home_dist) {
				best_home_dist = d;
				target = &c;
			}
		}
		if (target == nullptr) {
			return std::nullopt;
		}
		const int64_t tile_raw = coord::phys_t::from_int(1).get_raw_value();
		if (existing_dropsites.empty()) {
			return best_home_dist / tile_raw;
		}
		int64_t best_drop = std::numeric_limits<int64_t>::max();
		for (const auto &dpos : existing_dropsites) {
			best_drop = std::min(best_drop, manhattan_distance(target->representative, dpos));
		}
		return best_drop / tile_raw;
	}

	size_t cluster_count() const {
		return this->clusters.size();
	}

private:
	bool has_data = false;
	uint64_t last_epoch = 0;
	time::time_t refreshed_at = time::time_t::zero();
	std::vector<Cluster> clusters;
};

class BuildScheduler {
public:
	static constexpr int MIN_TOWN_RADIUS = 6;
	static constexpr int MAX_TOWN_RADIUS = 24;
	static constexpr int RADIUS_STEP = 3;
	static constexpr int MAX_SITE_PROBES = 24;
	static constexpr int FAILED_SITE_TTL_SEC = 20;

	struct BuildingSpec {
		double radius_x = 1.5;
		double radius_y = 1.5;
		double spacing = 0.75;
		int builders = 1;
	};

	struct PlacedRect {
		double min_x = 0.0;
		double min_y = 0.0;
		double max_x = 0.0;
		double max_y = 0.0;
		bool is_farm = false;
		coord::phys3 center{0, 0, 0};
	};

	struct PendingSite {
		int64_t x = 0;
		int64_t y = 0;
		double rx = 1.5;
		double ry = 1.5;
		time::time_t expires_at = time::time_t::zero();

		template <typename Archive>
		void checkpoint(Archive &ar) { ar(this->x, this->y, this->rx, this->ry, this->expires_at); }
	};

	template <typename Archive>
	void checkpoint(Archive &ar) {
		ar(this->town_radius, this->scan_ring, this->scan_slot, this->failed_sites, this->pending_sites);
	}

	static BuildingSpec spec_for(std::string_view suffix, int64_t workers, bool pop_capped = false) {
		if (suffix == ".House") {
			return BuildingSpec{1.0, 1.0, 0.75, (pop_capped and workers >= 6) ? 2 : 1};
		}
		if (suffix == ".LumberCamp" or suffix == ".MiningCamp" or suffix == ".Mill") {
			return BuildingSpec{1.0, 1.0, 0.0, 1};
		}
		if (suffix == ".Farm") {
			return BuildingSpec{1.5, 1.5, 0.0, 1};
		}
		if (suffix == ".Barracks" or suffix == ".ArcheryRange" or suffix == ".Stable"
		    or suffix == ".Monastery") {
			return BuildingSpec{1.5, 1.5, 0.75, workers >= 12 ? 2 : 1};
		}
		if (suffix == ".Blacksmith") {
			return BuildingSpec{1.5, 1.5, 0.75, workers >= 16 ? 2 : 1};
		}
		if (suffix == ".SiegeWorkshop" or suffix == ".Market" or suffix == ".University") {
			return BuildingSpec{2.0, 2.0, 0.75, workers >= 14 ? 2 : 1};
		}
		if (suffix == ".TownCenter") {
			return BuildingSpec{2.0, 2.0, 0.5, 4};
		}
		if (suffix == ".Castle") {
			return BuildingSpec{2.0, 2.0, 0.75, 4};
		}
		if (suffix == ".Tower") {
			return BuildingSpec{0.5, 0.5, 0.5, 2};
		}
		return BuildingSpec{1.5, 1.5, 0.75, 1};
	}

	void prune(const WorldObservation &obs, time::time_t at) {
		std::erase_if(this->failed_sites, [&](const auto &entry) {
			return entry.second <= at;
		});
		std::erase_if(this->pending_sites, [&](const auto &entry) {
			return entry.expires_at <= at;
		});
		this->placed_rects.clear();
		for (const auto &entity : obs.owned) {
			if (entity->has_component(component::component_t::BUILD)) {
				const auto center = position_of(*entity, at);
				double rx = 1.0;
				double ry = 1.0;
				if (entity->has_footprint()) {
					const auto fp = entity->footprint();
					rx = fp.radius_x();
					ry = fp.radius_y();
				}
				const double cx = center.ne.to_double();
				const double cy = center.se.to_double();
				this->placed_rects.push_back(PlacedRect{
					.min_x = cx - rx,
					.min_y = cy - ry,
					.max_x = cx + rx,
					.max_y = cy + ry,
					.is_farm = entity->definition.ends_with(".Farm"),
					.center = center,
				});
			}
		}
	}

	void on_build_rejected(const coord::phys3 &dest, time::time_t at) {
		const auto tile = dest.to_tile();
		const std::pair<int64_t, int64_t> key{tile.ne, tile.se};
		std::erase_if(this->pending_sites, [&](const auto &entry) {
			return entry.x == key.first and entry.y == key.second;
		});
		this->failed_sites[key] = at + time::time_t{FAILED_SITE_TTL_SEC};
		this->town_radius = std::min(MAX_TOWN_RADIUS, this->town_radius + RADIUS_STEP);
	}

	void on_build_accepted(const coord::phys3 &dest) {
		const auto tile = dest.to_tile();
		std::erase_if(this->pending_sites, [&](const auto &entry) {
			return entry.x == tile.ne and entry.y == tile.se;
		});
		this->town_radius = std::max(MIN_TOWN_RADIUS, this->town_radius - 1);
		const int max_ring = std::max(1, this->town_radius / 3);
		if (this->scan_ring > max_ring) {
			this->scan_ring = max_ring;
			this->scan_slot = 0;
		}
	}

	void mark_pending_site(const std::pair<int64_t, int64_t> &tile,
	                       time::time_t at,
	                       double rx = 1.5,
	                       double ry = 1.5) {
		this->pending_sites.push_back(PendingSite{
			.x = tile.first,
			.y = tile.second,
			.rx = rx,
			.ry = ry,
			.expires_at = at + time::time_t{5},
		});
	}

	int current_town_radius() const {
		return this->town_radius;
	}

	bool is_tile_failed(const std::pair<int64_t, int64_t> &tile, time::time_t at) const {
		const auto found = this->failed_sites.find(tile);
		return found != this->failed_sites.end() and found->second > at;
	}

	bool is_footprint_clear(const GameState &game,
	                        const VisibilitySnapshot &view,
	                        int64_t x,
	                        int64_t y,
	                        double rx,
	                        double ry,
	                        double spacing,
	                        time::time_t at) const {
		const auto map = game.get_map();
		if (not map) {
			return false;
		}
		const auto navigation = map->get_navigation_service();
		if (not navigation or not navigation->grid()) {
			return false;
		}
		const auto &grid = *navigation->grid();
		const auto occupancy = map->get_dynamic_occupancy();

		const double min_x = static_cast<double>(x) - rx;
		const double min_y = static_cast<double>(y) - ry;
		const double max_x = static_cast<double>(x) + rx;
		const double max_y = static_cast<double>(y) + ry;
		const double margin = spacing > 0.0 ? 1.0 : 0.0;
		if (min_x < margin or min_y < margin
		    or max_x > static_cast<double>(view.width) - margin
		    or max_y > static_cast<double>(view.height) - margin) {
			return false;
		}
		if (x < 0 or y < 0 or x >= static_cast<int64_t>(view.width) or y >= static_cast<int64_t>(view.height)
		    or view.at(x, y) == TileVisibility::Unexplored) {
			return false;
		}
		if (this->is_tile_failed({x, y}, at)) {
			return false;
		}
		auto overlaps_aabb = [&](double bmin_x, double bmin_y, double bmax_x, double bmax_y) {
			return std::min(max_x, bmax_x + spacing) > std::max(min_x, bmin_x - spacing)
			   and std::min(max_y, bmax_y + spacing) > std::max(min_y, bmin_y - spacing);
		};
		for (const auto &rect : this->placed_rects) {
			if (overlaps_aabb(rect.min_x, rect.min_y, rect.max_x, rect.max_y)) {
				return false;
			}
		}
		for (const auto &pending : this->pending_sites) {
			if (pending.expires_at > at) {
				const double pmin_x = static_cast<double>(pending.x) - pending.rx;
				const double pmin_y = static_cast<double>(pending.y) - pending.ry;
				const double pmax_x = static_cast<double>(pending.x) + pending.rx;
				const double pmax_y = static_cast<double>(pending.y) + pending.ry;
				if (overlaps_aabb(pmin_x, pmin_y, pmax_x, pmax_y)) {
					return false;
				}
			}
		}

		const int x0 = static_cast<int>(std::floor(min_x));
		const int x1 = std::max(static_cast<int>(std::ceil(max_x)), x0 + 1);
		const int y0 = static_cast<int>(std::floor(min_y));
		const int y1 = std::max(static_cast<int>(std::ceil(max_y)), y0 + 1);
		for (int cy = y0; cy < y1; ++cy) {
			for (int cx = x0; cx < x1; ++cx) {
				if (view.at(cx, cy) == TileVisibility::Unexplored or not grid.is_walkable({cx, cy})) {
					return false;
				}
			}
		}
		if (occupancy) {
			const component::FootprintBounds bounds{min_x, min_y, max_x, max_y};
			if (not occupancy->can_occupy(std::numeric_limits<entity_id_t>::max(), bounds)) {
				return false;
			}
		}
		return true;
	}

	std::optional<std::pair<int64_t, int64_t>> find_site(
		const GameState &game,
		const VisibilitySnapshot &view,
		const coord::tile &anchor,
		int clearance,
		time::time_t at,
		int &probes_used) {
		probes_used = 0;
		const auto map = game.get_map();
		if (not map) {
			return std::nullopt;
		}
		const auto navigation = map->get_navigation_service();
		if (not navigation or not navigation->grid()) {
			return std::nullopt;
		}
		const auto &grid = *navigation->grid();
		const auto occupancy = map->get_dynamic_occupancy();

		constexpr int stride = 3;
		const int max_ring = std::max(1, this->town_radius / stride);
		if (this->scan_ring < 1 or this->scan_ring > max_ring) {
			this->scan_ring = 1;
			this->scan_slot = 0;
		}
		auto advance_or_expand = [&]() -> bool {
			if (this->scan_slot < 8 * this->scan_ring) {
				return false;
			}
			this->scan_slot = 0;
			++this->scan_ring;
			if (this->scan_ring <= max_ring) {
				return false;
			}
			this->town_radius = std::min(MAX_TOWN_RADIUS, this->town_radius + RADIUS_STEP);
			const int new_max_ring = std::max(1, this->town_radius / stride);
			if (this->scan_ring > new_max_ring) {
				this->scan_ring = 1;
			}
			this->scan_slot = 0;
			return true;
		};
		while (probes_used < MAX_SITE_PROBES) {
			if (advance_or_expand()) {
				return std::nullopt;
			}
			const auto [dx, dy] = ring_offset(this->scan_ring, this->scan_slot);
			++this->scan_slot;
			++probes_used;
			const int64_t x = anchor.ne + dx * stride;
			const int64_t y = anchor.se + dy * stride;
			if (x - clearance < 1 or y - clearance < 1
			    or x + clearance + 1 >= static_cast<int64_t>(view.width)
			    or y + clearance + 1 >= static_cast<int64_t>(view.height)) {
				continue;
			}
			const std::pair<int64_t, int64_t> key{x, y};
			if (this->is_tile_failed(key, at)) {
				continue;
			}
			auto overlaps_reserved = [&](double cx, double cy) {
				return std::max(std::abs(cx - static_cast<double>(x)),
				                std::abs(cy - static_cast<double>(y))) <= static_cast<double>(clearance + 1);
			};
			const bool placed_conflict = std::ranges::any_of(this->placed_rects, [&](const auto &rect) {
				return overlaps_reserved(rect.center.ne.to_double(), rect.center.se.to_double());
			});
			if (placed_conflict) {
				continue;
			}
			const bool pending_conflict = std::ranges::any_of(this->pending_sites, [&](const auto &entry) {
				return entry.expires_at > at and overlaps_reserved(static_cast<double>(entry.x), static_cast<double>(entry.y));
			});
			if (pending_conflict) {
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
			if (not clear) {
				continue;
			}
			if (occupancy) {
				const component::FootprintBounds bounds{
					static_cast<double>(x - clearance),
					static_cast<double>(y - clearance),
					static_cast<double>(x + clearance + 1),
					static_cast<double>(y + clearance + 1),
				};
				if (not occupancy->can_occupy(std::numeric_limits<entity_id_t>::max(), bounds)) {
					continue;
				}
			}
			return key;
		}
		advance_or_expand();
		return std::nullopt;
	}

	std::optional<std::pair<int64_t, int64_t>> find_dropsite(
		const GameState &game,
		const VisibilitySnapshot &view,
		const coord::tile &cluster_tile,
		const coord::tile &home_tile,
		double rx,
		double ry,
		time::time_t at,
		int &probes_used,
		int min_dist = 2) const {
		probes_used = 0;
		std::optional<std::pair<int64_t, int64_t>> best;
		int64_t best_score = std::numeric_limits<int64_t>::max();
		for (int dist = min_dist; dist <= 4 and probes_used < MAX_SITE_PROBES; ++dist) {
			const int total_slots = 8 * dist;
			for (int slot = 0; slot < total_slots and probes_used < MAX_SITE_PROBES; ++slot) {
				const auto [dx, dy] = ring_offset(dist, slot);
				++probes_used;
				const int64_t x = cluster_tile.ne + dx;
				const int64_t y = cluster_tile.se + dy;
				if (not this->is_footprint_clear(game, view, x, y, rx, ry, 0.0, at)) {
					continue;
				}
				const int64_t d_cluster = std::abs(x - cluster_tile.ne) + std::abs(y - cluster_tile.se);
				const int64_t d_home = std::abs(x - home_tile.ne) + std::abs(y - home_tile.se);
				const int64_t score = d_cluster * 3 + d_home;
				if (score < best_score) {
					best_score = score;
					best = std::pair<int64_t, int64_t>{x, y};
				}
			}
			if (best.has_value()) {
				return best;
			}
		}
		return best;
	}

	std::optional<std::pair<int64_t, int64_t>> find_farm_site(
		const GameState &game,
		const VisibilitySnapshot &view,
		const Blackboard &bb,
		time::time_t at,
		int &probes_used) const {
		probes_used = 0;
		struct FarmBase {
			coord::tile center;
			int dist;
			int nearby_farms;
		};
		std::vector<FarmBase> bases;
		const int64_t farm_near_raw = coord::phys_t::from_int(7).get_raw_value();
		auto add_base = [&](const coord::phys3 &pos, int d) {
			int count = 0;
			for (const auto &rect : this->placed_rects) {
				if (rect.is_farm and manhattan_distance(rect.center, pos) <= farm_near_raw) {
					++count;
				}
			}
			bases.push_back(FarmBase{pos.to_tile(), d, count});
		};
		for (const auto &tc : bb.tc_positions) {
			add_base(tc, 4);
		}
		for (const auto &mill : bb.mill_positions) {
			add_base(mill, 3);
		}
		if (bases.empty() and bb.has_home) {
			add_base(bb.home_anchor, 4);
		}
		std::ranges::sort(bases, [](const auto &a, const auto &b) {
			return a.nearby_farms < b.nearby_farms;
		});

		for (const auto &base : bases) {
			if (probes_used >= MAX_SITE_PROBES) {
				break;
			}
			for (int d : {base.dist, base.dist + 1}) {
				const int total_slots = 8 * d;
				for (int slot = 0; slot < total_slots and probes_used < MAX_SITE_PROBES; ++slot) {
					const auto [dx, dy] = ring_offset(d, slot);
					++probes_used;
					const int64_t x = base.center.ne + dx;
					const int64_t y = base.center.se + dy;
					if (this->is_footprint_clear(game, view, x, y, 1.5, 1.5, 0.0, at)) {
						return std::pair<int64_t, int64_t>{x, y};
					}
				}
			}
		}
		return std::nullopt;
	}

	std::optional<std::pair<int64_t, int64_t>> find_directional_town_site(
		const GameState &game,
		const VisibilitySnapshot &view,
		const coord::tile &anchor,
		const std::optional<coord::phys3> &enemy_hint,
		bool prefer_toward_enemy,
		double rx,
		double ry,
		double spacing,
		time::time_t at,
		int &probes_used) {
		probes_used = 0;
		constexpr int stride = 3;
		const int max_ring = std::max(1, this->town_radius / stride);
		if (this->scan_ring < 1 or this->scan_ring > max_ring) {
			this->scan_ring = 1;
			this->scan_slot = 0;
		}
		std::optional<std::pair<int64_t, int64_t>> fallback;
		int ring = this->scan_ring;
		int slot = this->scan_slot;
		const int64_t dir_x = enemy_hint ? (enemy_hint->to_tile().ne - anchor.ne) : 0;
		const int64_t dir_y = enemy_hint ? (enemy_hint->to_tile().se - anchor.se) : 0;
		const bool has_dir = enemy_hint.has_value() and (dir_x != 0 or dir_y != 0);

		while (probes_used < MAX_SITE_PROBES) {
			if (slot >= 8 * ring) {
				slot = 0;
				++ring;
				if (ring > max_ring) {
					this->town_radius = std::min(MAX_TOWN_RADIUS, this->town_radius + RADIUS_STEP);
					const int new_max = std::max(1, this->town_radius / stride);
					ring = (ring > new_max) ? 1 : ring;
					break;
				}
			}
			const auto [dx, dy] = ring_offset(ring, slot);
			++slot;
			++probes_used;
			const int64_t x = anchor.ne + dx * stride;
			const int64_t y = anchor.se + dy * stride;
			if (not this->is_footprint_clear(game, view, x, y, rx, ry, spacing, at)) {
				continue;
			}
			const std::pair<int64_t, int64_t> key{x, y};
			if (not has_dir) {
				this->scan_ring = ring;
				this->scan_slot = slot;
				return key;
			}
			const int64_t dot = (x - anchor.ne) * dir_x + (y - anchor.se) * dir_y;
			const bool matches_side = prefer_toward_enemy ? (dot >= 0) : (dot <= 0);
			if (matches_side) {
				this->scan_ring = ring;
				this->scan_slot = slot;
				return key;
			}
			if (not fallback) {
				fallback = key;
			}
		}
		this->scan_ring = ring;
		this->scan_slot = slot;
		return fallback;
	}

	std::optional<std::pair<int64_t, int64_t>> find_forward_site(
		const GameState &game,
		const VisibilitySnapshot &view,
		const WorldObservation &obs,
		const Blackboard &bb,
		double rx,
		double ry,
		double spacing,
		time::time_t at,
		int &probes_used) {
		coord::phys3 anchor = bb.home_anchor;
		if (bb.remembered_enemy_base) {
			const int64_t f_ne = bb.home_anchor.ne.get_raw_value()
			                   + (bb.remembered_enemy_base->ne.get_raw_value() - bb.home_anchor.ne.get_raw_value()) * 2 / 5;
			const int64_t f_se = bb.home_anchor.se.get_raw_value()
			                   + (bb.remembered_enemy_base->se.get_raw_value() - bb.home_anchor.se.get_raw_value()) * 2 / 5;
			const coord::phys3 mid{coord::phys_t::from_raw_value(f_ne), coord::phys_t::from_raw_value(f_se), 0};
			if (not obs.enemy_grid.any_within_manhattan(mid, coord::phys_t::from_int(10).get_raw_value(), true)) {
				anchor = mid;
			}
		}
		return this->find_directional_town_site(
			game, view, anchor.to_tile(), bb.remembered_enemy_base, true, rx, ry, spacing, at, probes_used);
	}

	std::optional<Order> choose_resume_unfinished(const WorldObservation &obs,
	                                              const Blackboard &bb,
	                                              const std::map<entity_id_t, time::time_t> &cooldown,
	                                              time::time_t at) const {
		if (bb.unfinished_sites.empty()) {
			return std::nullopt;
		}
		const int64_t safe_raw = coord::phys_t::from_int(7).get_raw_value();
		for (const auto site_id : bb.unfinished_sites) {
			auto *site_entity = [&]() -> GameEntity * {
				for (const auto &entity : obs.owned) {
					if (entity->get_id() == site_id) {
						return entity.get();
					}
				}
				return nullptr;
			}();
			if (not site_entity) {
				continue;
			}
			const auto site_pos = position_of(*site_entity, at);
			if (obs.enemy_grid.any_within_manhattan(site_pos, safe_raw, true)) {
				continue;
			}
			const auto dot = site_entity->definition.rfind('.');
			const std::string_view suffix = dot != std::string::npos
			                                    ? std::string_view{site_entity->definition}.substr(dot)
			                                    : std::string_view{};
			const int desired = std::min(2, spec_for(suffix, bb.threat.own_workers).builders);
			const auto builders = this->select_builders(obs, bb, site_pos, desired, cooldown, at, nullptr);
			if (not builders.empty()) {
				return Order{
					.kind = "BUILD",
					.actor = builders.front(),
					.actors = builders,
					.target = site_id,
					.option = {},
				};
			}
		}
		return std::nullopt;
	}

	std::optional<Order> choose_urgent_house(const GameState &game,
	                                         const VisibilitySnapshot &view,
	                                         const WorldObservation &obs,
	                                         const Blackboard &bb,
	                                         const Player &player,
	                                         const event::EconomyActionHandler &production,
	                                         const Profile &settings,
	                                         const Stockpile &stockpile,
	                                         EscrowLedger &escrow,
	                                         ActionAvailabilityCache &avail,
	                                         const std::map<entity_id_t, time::time_t> &cooldown,
	                                         time::time_t at) {
		if (not settings.construction) {
			return std::nullopt;
		}
		const auto economy = game.player_economy(settings.player);
		int64_t max_pending = 1;
		if (economy.population >= 100) {
			max_pending = 3;
		}
		else if (bb.age >= AgePhase::Feudal
		         and (bb.tc_count >= 2 or bb.barracks_count + bb.range_count + bb.stable_count >= 2)) {
			max_pending = 2;
		}
		if (economy.population_capacity >= game.get_population_limit() or bb.pending_houses >= max_pending) {
			escrow.release("house");
			return std::nullopt;
		}
		const int64_t queued_pop = production.queued_population(settings.player);
		const int64_t prod_buildings = bb.barracks_count + bb.range_count + bb.stable_count;
		int64_t headroom = economy.population_capacity <= 5 ? 2 : 4;
		if (bb.age >= AgePhase::Imperial) {
			headroom = 14;
		}
		else if (bb.age >= AgePhase::Castle and prod_buildings >= 2) {
			headroom = 10;
		}
		else if (bb.age >= AgePhase::Feudal) {
			headroom = 6;
		}
		const int64_t effective_cap = economy.population_capacity + bb.pending_houses * 5;
		if (economy.population + queued_pop + headroom < effective_cap) {
			escrow.release("house");
			return std::nullopt;
		}
		if (const auto *opt = this->find_build_option(obs, game, player, avail, ".House", at)) {
			const auto cost = stockpile_from_cost(opt->cost);
			if (escrow.can_afford(stockpile, cost, EscrowPriority::House)) {
				const bool pop_capped = economy.population + 1 >= economy.population_capacity;
				const auto spec = spec_for(".House", bb.threat.own_workers, pop_capped);
				int probes = 0;
				const auto site = this->find_directional_town_site(
					game, view, bb.home_anchor.to_tile(), bb.remembered_enemy_base, false,
					spec.radius_x, spec.radius_y, spec.spacing, at, probes);
				if (auto order = this->dispatch_build_at(obs, bb, *opt, site, spec, cooldown, at)) {
					escrow.release("house");
					return order;
				}
			}
			else {
				escrow.reserve("house", EscrowPriority::House, cost, at, time::time_t{30});
			}
		}
		return std::nullopt;
	}

	std::optional<Order> choose_specific_building(const GameState &game,
	                                              const VisibilitySnapshot &view,
	                                              const WorldObservation &obs,
	                                              const Blackboard &bb,
	                                              const Player &player,
	                                              const Stockpile &stockpile,
	                                              EscrowLedger &escrow,
	                                              ActionAvailabilityCache &avail,
	                                              const std::map<entity_id_t, time::time_t> &cooldown,
	                                              time::time_t at,
	                                              std::string_view suffix,
	                                              bool prefer_toward_enemy = false,
	                                              EscrowPriority priority = EscrowPriority::EconomyBuilding,
	                                              const std::string &escrow_tag = "mission_bld",
	                                              std::optional<coord::phys3> custom_anchor = std::nullopt) {
		const auto *opt = this->find_build_option(obs, game, player, avail, suffix, at);
		if (not opt) {
			return std::nullopt;
		}
		const auto cost = stockpile_from_cost(opt->cost);
		if (not escrow.can_afford(stockpile, cost, priority)) {
			if (not escrow_tag.empty()) {
				escrow.reserve(escrow_tag, priority, cost, at, time::time_t{30});
			}
			return std::nullopt;
		}
		const auto spec = spec_for(suffix, bb.threat.own_workers);
		int probes = 0;
		const auto anchor = custom_anchor.value_or(bb.home_anchor);
		std::optional<std::pair<int64_t, int64_t>> site;
		if (suffix == ".Farm") {
			site = this->find_farm_site(game, view, bb, at, probes);
		}
		if (not site) {
			const auto enemy_dir = prefer_toward_enemy and bb.under_attack.active
			                           ? std::optional{bb.under_attack.threat_pos}
			                           : bb.remembered_enemy_base;
			site = this->find_directional_town_site(
				game, view, anchor.to_tile(), enemy_dir, prefer_toward_enemy,
				spec.radius_x, spec.radius_y, spec.spacing, at, probes);
		}
		auto order = this->dispatch_build_at(obs, bb, *opt, site, spec, cooldown, at);
		if (order and not escrow_tag.empty()) {
			escrow.release(escrow_tag);
		}
		return order;
	}

	std::optional<Order> choose_planned_building(const GameState &game,
	                                             const VisibilitySnapshot &view,
	                                             const WorldObservation &obs,
	                                             const Blackboard &bb,
	                                             const ResourceClusterIndex &clusters,
	                                             const Player &player,
	                                             const Profile &settings,
	                                             const Stockpile &stockpile,
	                                             EscrowLedger &escrow,
	                                             ActionAvailabilityCache &avail,
	                                             const std::map<entity_id_t, time::time_t> &cooldown,
	                                             time::time_t at,
	                                             int64_t idle_farms = 0) {
		if (not settings.construction) {
			return std::nullopt;
		}
		auto try_town_plan = [&](std::string_view suffix,
		                         EscrowPriority priority,
		                         const std::string &escrow_tag,
		                         const coord::phys3 &anchor,
		                         bool prefer_toward_enemy) -> std::optional<Order> {
			return this->choose_specific_building(
				game, view, obs, bb, player, stockpile, escrow, avail, cooldown, at,
				suffix, prefer_toward_enemy, priority, escrow_tag, anchor);
		};

		auto try_forward_plan = [&](std::string_view suffix,
		                            EscrowPriority priority,
		                            const std::string &escrow_tag) -> std::optional<Order> {
			const auto *opt = this->find_build_option(obs, game, player, avail, suffix, at);
			if (not opt) {
				return std::nullopt;
			}
			const auto cost = stockpile_from_cost(opt->cost);
			if (not escrow.can_afford(stockpile, cost, priority)) {
				if (not escrow_tag.empty()) {
					escrow.reserve(escrow_tag, priority, cost, at, time::time_t{30});
				}
				return std::nullopt;
			}
			const auto spec = spec_for(suffix, bb.threat.own_workers);
			int probes = 0;
			const auto site = this->find_forward_site(
				game, view, obs, bb, spec.radius_x, spec.radius_y, spec.spacing, at, probes);
			auto order = this->dispatch_build_at(obs, bb, *opt, site, spec, cooldown, at);
			if (order and not escrow_tag.empty()) {
				escrow.release(escrow_tag);
			}
			return order;
		};

		auto try_dropsite_plan = [&](std::string_view suffix,
		                             const std::string &escrow_tag,
		                             const coord::phys3 &cluster_pos) -> std::optional<Order> {
			const auto *opt = this->find_build_option(obs, game, player, avail, suffix, at);
			if (not opt) {
				return std::nullopt;
			}
			const auto cost = stockpile_from_cost(opt->cost);
			if (not escrow.can_afford(stockpile, cost, EscrowPriority::EconomyBuilding)) {
				escrow.reserve(escrow_tag, EscrowPriority::EconomyBuilding, cost, at, time::time_t{30});
				return std::nullopt;
			}
			const auto spec = spec_for(suffix, bb.threat.own_workers);
			const int min_dist = (suffix == ".LumberCamp") ? 1 : 2;
			int probes = 0;
			auto site = this->find_dropsite(
				game, view, cluster_pos.to_tile(), bb.home_anchor.to_tile(),
				spec.radius_x, spec.radius_y, at, probes, min_dist);
			if (not site) {
				site = this->find_directional_town_site(
					game, view, cluster_pos.to_tile(), bb.home_anchor, true,
					spec.radius_x, spec.radius_y, spec.spacing, at, probes);
			}
			auto order = this->dispatch_build_at(obs, bb, *opt, site, spec, cooldown, at);
			if (order) {
				escrow.release(escrow_tag);
			}
			return order;
		};

		if (settings.economy_buildings) {
			const auto wood_dist = clusters.min_dropsite_distance_tiles(WOOD_FQON, bb.wood_dropsites, bb.home_anchor);
			const bool need_lumber = bb.lumber_camp_count < 4 and wood_dist.has_value()
			                      and ((bb.lumber_camp_count == 0 and bb.threat.own_workers >= 5)
			                           or (*wood_dist > 6 and bb.threat.own_workers >= 8 + bb.lumber_camp_count * 6));
			if (need_lumber) {
				const int wood_sep = bb.lumber_camp_count == 0 ? 4 : 7;
				if (const auto anchor = clusters.best_dropsite_anchor(WOOD_FQON, bb.wood_dropsites, bb.home_anchor, wood_sep, 3)) {
					if (auto order = try_dropsite_plan(".LumberCamp", "lumber_camp", *anchor)) {
						return order;
					}
				}
			}

			const bool need_mill = (bb.mill_count == 0 and bb.threat.own_workers >= 6)
			                    or (bb.mill_count < 2 and bb.farm_count >= 7 and bb.age >= AgePhase::Feudal);
			if (need_mill) {
				const int food_sep = bb.mill_count == 0 ? 4 : 6;
				if (const auto anchor = clusters.best_dropsite_anchor(FOOD_FQON, bb.food_dropsites, bb.home_anchor, food_sep, 2)) {
					if (auto order = try_dropsite_plan(".Mill", "mill", *anchor)) {
						return order;
					}
				}
				else if (bb.mill_count == 0) {
					if (auto order = try_town_plan(".Mill", EscrowPriority::EconomyBuilding, "mill", bb.home_anchor, false)) {
						return order;
					}
				}
			}

			const int mine_sep = bb.mining_camp_count == 0 ? 4 : 6;
			const auto gold_dist = clusters.min_dropsite_distance_tiles(GOLD_FQON, bb.gold_stone_dropsites, bb.home_anchor);
			const bool need_gold_camp = bb.mining_camp_count < 3 and bb.threat.own_workers >= 10
			                         and gold_dist.has_value() and *gold_dist > 5;
			if (need_gold_camp) {
				if (const auto anchor = clusters.best_dropsite_anchor(GOLD_FQON, bb.gold_stone_dropsites, bb.home_anchor, mine_sep, 2)) {
					if (auto order = try_dropsite_plan(".MiningCamp", "mining_camp", *anchor)) {
						return order;
					}
				}
			}
			const auto stone_dist = clusters.min_dropsite_distance_tiles(STONE_FQON, bb.gold_stone_dropsites, bb.home_anchor);
			if (bb.age >= AgePhase::Feudal and bb.mining_camp_count < 3 and stone_dist.has_value() and *stone_dist > 5) {
				if (const auto anchor = clusters.best_dropsite_anchor(STONE_FQON, bb.gold_stone_dropsites, bb.home_anchor, mine_sep, 2)) {
					if (auto order = try_dropsite_plan(".MiningCamp", "mining_camp", *anchor)) {
						return order;
					}
				}
			}
		}

		if (settings.military_buildings and settings.army > 0
		    and bb.threat.own_workers >= std::min<int64_t>(settings.workers, bb.age >= AgePhase::Feudal ? 6 : 8)
		    and bb.barracks_count == 0) {
			if (auto order = try_town_plan(".Barracks", EscrowPriority::MilitaryBuilding, "mil_bld", bb.home_anchor, true)) {
				return order;
			}
		}

		auto try_feudal_age_buildings = [&]() -> std::optional<Order> {
			const int64_t feudal_bld_workers = bb.age >= AgePhase::Castle ? 8 : 12;
			if (not settings.economy_buildings or bb.age < AgePhase::Feudal or bb.threat.own_workers < feudal_bld_workers) {
				return std::nullopt;
			}
			if (bb.blacksmith_count == 0) {
				return try_town_plan(".Blacksmith", EscrowPriority::EconomyBuilding, "age_bld", bb.home_anchor, false);
			}
			if (bb.market_count == 0) {
				return try_town_plan(".Market", EscrowPriority::EconomyBuilding, "age_bld", bb.home_anchor, false);
			}
			return std::nullopt;
		};
		if (not bb.is_feudal_raid()) {
			if (auto order = try_feudal_age_buildings()) {
				return order;
			}
		}

		if (settings.military_buildings and settings.army > 0 and bb.age >= AgePhase::Feudal) {
			const bool want_range = bb.focus == ArmyFocus::ArcherLine or bb.focus == ArmyFocus::CounterSkirmisher
			                     or (bb.age >= AgePhase::Castle and settings.army >= 14);
			const bool want_stable = bb.focus == ArmyFocus::CavalryLine
			                      or (bb.age >= AgePhase::Castle and settings.army >= 14);
			const int64_t target_range = bb.age >= AgePhase::Castle ? ((bb.focus == ArmyFocus::ArcherLine or bb.focus == ArmyFocus::CounterSkirmisher) ? 3 : 1) : 1;
			const int64_t target_stable = bb.age >= AgePhase::Castle ? (bb.focus == ArmyFocus::CavalryLine ? 3 : 1) : 1;
			const int64_t target_barracks = bb.age >= AgePhase::Castle and (bb.focus == ArmyFocus::MilitiaInfantry or bb.focus == ArmyFocus::CounterSpear) ? 2 : 1;

			auto try_military_build = [&](std::string_view suffix, int64_t existing) -> std::optional<Order> {
				if (existing >= 2 and bb.age >= AgePhase::Castle and bb.threat.military_level >= 1
				    and not bb.under_attack.active and bb.remembered_enemy_base) {
					return try_forward_plan(suffix, EscrowPriority::MilitaryBuilding, "mil_bld");
				}
				return try_town_plan(suffix, EscrowPriority::MilitaryBuilding, "mil_bld", bb.home_anchor, true);
			};

			if (want_range and bb.range_count < target_range) {
				if (auto order = try_military_build(".ArcheryRange", bb.range_count)) {
					return order;
				}
			}
			if (want_stable and bb.stable_count < target_stable) {
				if (auto order = try_military_build(".Stable", bb.stable_count)) {
					return order;
				}
			}
			if (bb.barracks_count < target_barracks) {
				if (auto order = try_military_build(".Barracks", bb.barracks_count)) {
					return order;
				}
			}
		}
		if (bb.is_feudal_raid()) {
			if (auto order = try_feudal_age_buildings()) {
				return order;
			}
		}

		if (settings.military_buildings and bb.age >= AgePhase::Castle and bb.siege_workshop_count == 0
		    and (bb.focus == ArmyFocus::SiegePush or bb.threat.enemy_fortifications > 0 or bb.threat.own_workers >= 18)) {
			if (auto order = try_town_plan(".SiegeWorkshop", EscrowPriority::MilitaryBuilding, "mil_bld", bb.home_anchor, true)) {
				return order;
			}
		}
		const bool wants_castle = settings.strategy != StrategyKind::Hd35
		                       or settings.difficulty >= Difficulty::Moderate or bb.under_attack.active;
		if (wants_castle and bb.age >= AgePhase::Castle and stockpile.stone >= 650 and bb.castle_count < 2) {
			if (auto order = try_town_plan(".Castle", EscrowPriority::MilitaryBuilding, "", bb.home_anchor, true)) {
				return order;
			}
		}
		if (settings.construction and bb.under_attack.active and bb.age >= AgePhase::Feudal
		    and bb.castle_count == 0 and bb.tower_count < 2 and stockpile.stone >= 125) {
			if (auto order = try_town_plan(".Tower", EscrowPriority::MilitaryBuilding, "", bb.home_anchor, true)) {
				return order;
			}
		}
		if (settings.economy_buildings and bb.age >= AgePhase::Castle and bb.threat.own_workers >= 18) {
			if (bb.university_count == 0) {
				if (auto order = try_town_plan(".University", EscrowPriority::EconomyBuilding, "age_bld", bb.home_anchor, false)) {
					return order;
				}
			}
			if (bb.monastery_count == 0) {
				if (auto order = try_town_plan(".Monastery", EscrowPriority::EconomyBuilding, "age_bld", bb.home_anchor, false)) {
					return order;
				}
			}
		}

		if (settings.economy_buildings and not bb.farm_under_construction and idle_farms == 0
		    and bb.threat.own_workers >= 6) {
			const bool safe_wild_food = clusters.min_dropsite_distance_tiles(FOOD_FQON, bb.food_dropsites, bb.home_anchor).has_value();
			bool allow_farm = true;
			if (bb.age == AgePhase::Dark) {
				allow_farm = (bb.lumber_camp_count > 0 or bb.mill_count > 0)
				          and (bb.threat.own_workers >= 12 or stockpile.wood >= 130 or not safe_wild_food);
			}
			else if (bb.age == AgePhase::DarkToFeudal or bb.age == AgePhase::FeudalToCastle) {
				allow_farm = stockpile.wood >= 260 or not safe_wild_food;
			}
			else if (bb.age >= AgePhase::Castle and safe_wild_food) {
				allow_farm = (bb.barracks_count + bb.range_count + bb.stable_count > 0) or stockpile.wood >= 240;
			}
			const int64_t desired_farms = safe_wild_food
			                              ? std::min<int64_t>(bb.threat.own_workers / 3 + 1, 10)
			                              : std::min<int64_t>(bb.threat.own_workers / 2 + 2, 16);
			if (allow_farm and bb.farm_count < desired_farms and stockpile.food < 550) {
				if (const auto *opt = this->find_build_option(obs, game, player, avail, ".Farm", at)) {
					const auto cost = stockpile_from_cost(opt->cost);
					if (escrow.can_afford(stockpile, cost, EscrowPriority::EconomyBuilding)) {
						const auto spec = spec_for(".Farm", bb.threat.own_workers);
						int probes = 0;
						auto site = this->find_farm_site(game, view, bb, at, probes);
						if (not site) {
							site = this->find_directional_town_site(
								game, view, bb.home_anchor.to_tile(), bb.remembered_enemy_base, false,
								spec.radius_x, spec.radius_y, spec.spacing, at, probes);
						}
						if (auto order = this->dispatch_build_at(obs, bb, *opt, site, spec, cooldown, at)) {
							return order;
						}
					}
				}
			}
		}

		const int tc_target = bb.hd_opening == HdOpening::Expand ? 3 : (bb.hd_opening ? 2 : 3);
		if (settings.economy_buildings and bb.age >= AgePhase::Castle and not bb.under_attack.active
		    and bb.tc_count < tc_target and bb.threat.own_workers < settings.workers) {
			auto anchor = clusters.best_dropsite_anchor(WOOD_FQON, bb.tc_positions, bb.home_anchor, 12, 2);
			if (not anchor) {
				anchor = bb.home_anchor;
			}
			if (auto order = try_town_plan(".TownCenter", EscrowPriority::EconomyBuilding, "extra_tc", *anchor, false)) {
				return order;
			}
		}
		return std::nullopt;
	}

private:
	const ActionOption *find_build_option(const WorldObservation &obs,
	                                      const GameState &game,
	                                      const Player &player,
	                                      ActionAvailabilityCache &avail,
	                                      std::string_view suffix,
	                                      time::time_t at) const {
		for (const auto &entity : obs.owned) {
			if (not entity->construct_ability) {
				continue;
			}
			for (const auto &option : entity->action_options) {
				if (option.kind == ActionKind::Build and option.subject.ends_with(suffix)
				    and avail.check(option, game, player, at)) {
					return &option;
				}
			}
		}
		return nullptr;
	}

	std::vector<entity_id_t> select_builders(const WorldObservation &obs,
	                                         const Blackboard &bb,
	                                         const coord::phys3 &target_pos,
	                                         int desired_builders,
	                                         const std::map<entity_id_t, time::time_t> &cooldown,
	                                         time::time_t at,
	                                         const ActionOption *required_option) const {
		struct Candidate {
			entity_id_t id;
			int64_t dist;
			bool has_required_option;
		};
		std::vector<Candidate> candidates;
		for (const auto &entity : obs.owned) {
			if (not entity->construct_ability or entity->building_site != 0) {
				continue;
			}
			if (cooldown.contains(entity->get_id()) and cooldown.at(entity->get_id()) > at) {
				continue;
			}
			bool matches = required_option == nullptr;
			if (required_option != nullptr) {
				matches = std::ranges::any_of(entity->action_options, [&](const auto &cand) {
					return cand.id == required_option->id;
				});
			}
			candidates.push_back(Candidate{
				.id = entity->get_id(),
				.dist = manhattan_distance(position_of(*entity, at), target_pos),
				.has_required_option = matches,
			});
		}
		std::ranges::sort(candidates, [](const auto &a, const auto &b) {
			return a.dist < b.dist;
		});
		const int max_allowed = bb.threat.own_workers <= 3
		                            ? 1
		                            : std::max<int>(1, std::min<int>(desired_builders, static_cast<int>(bb.threat.own_workers) - 2));
		std::vector<entity_id_t> result;
		result.reserve(static_cast<size_t>(max_allowed));
		entity_id_t primary = 0;
		for (const auto &c : candidates) {
			if (c.has_required_option) {
				primary = c.id;
				break;
			}
		}
		if (primary == 0) {
			return result;
		}
		result.push_back(primary);
		for (const auto &c : candidates) {
			if (result.size() >= static_cast<size_t>(max_allowed)) {
				break;
			}
			if (c.id != primary) {
				result.push_back(c.id);
			}
		}
		return result;
	}

	std::optional<Order> dispatch_build_at(const WorldObservation &obs,
	                                       const Blackboard &bb,
	                                       const ActionOption &option,
	                                       const std::optional<std::pair<int64_t, int64_t>> &site,
	                                       const BuildingSpec &spec,
	                                       const std::map<entity_id_t, time::time_t> &cooldown,
	                                       time::time_t at) {
		if (not site) {
			return std::nullopt;
		}
		const coord::phys3 dest{
			coord::phys_t{static_cast<double>(site->first)},
			coord::phys_t{static_cast<double>(site->second)},
			0,
		};
		const auto builders = this->select_builders(obs, bb, dest, spec.builders, cooldown, at, &option);
		if (builders.empty()) {
			return std::nullopt;
		}
		this->mark_pending_site(*site, at, spec.radius_x, spec.radius_y);
		return Order{
			.kind = "BUILD",
			.actor = builders.front(),
			.actors = builders,
			.target = 0,
			.option = option.id,
			.destination = dest,
		};
	}

	static std::pair<int, int> ring_offset(int ring, int slot) {
		const int side = 2 * ring;
		const int edge = slot / side;
		const int step = slot % side;
		switch (edge) {
		case 0:
			return {-ring + step, -ring};
		case 1:
			return {ring, -ring + step};
		case 2:
			return {ring - step, ring};
		default:
			return {-ring, ring - step};
		}
	}

	int town_radius = MIN_TOWN_RADIUS;
	int scan_ring = 1;
	int scan_slot = 0;
	std::map<std::pair<int64_t, int64_t>, time::time_t> failed_sites;
	std::vector<PendingSite> pending_sites;
	std::vector<PlacedRect> placed_rects;
};

} // namespace openage::gamestate::ai
