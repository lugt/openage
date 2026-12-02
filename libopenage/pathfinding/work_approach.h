// Copyright 2026+ the openage authors. See copying.md for legal info.

#pragma once

#include <optional>
#include <vector>

#include "coord/phys.h"
#include "gamestate/component/api/footprint.h"

namespace openage::gamestate {
class GameEntity;
class Map;
} // namespace openage::gamestate

namespace openage::pathfinding {

/** Compute edge-to-edge Euclidean distance between two axis-aligned footprints. */
double footprint_edge_distance(const gamestate::component::FootprintBounds &a,
                               const gamestate::component::FootprintBounds &b);

/** True if \p entity is a Farm (walkable crop terrain). */
bool is_farm_entity(const gamestate::GameEntity &entity);

/** True if \p worker / \p target is a water or shoreline fishing interaction. */
bool is_water_gather_pair(const gamestate::GameEntity &worker,
                          const gamestate::GameEntity &target);

/** True if \p worker at \p worker_pos is within tight AoE2 work reach of \p target. */
bool is_within_work_reach(const gamestate::GameEntity &worker,
                          const coord::phys3 &worker_pos,
                          const gamestate::GameEntity &target,
                          const coord::phys3 &target_pos,
                          bool for_construction = false);

/**
 * Plan an obstacle-free, LOS-smoothed route from \p from to a tight perimeter
 * (or farm interior) work slot around \p target at \p target_pos.
 *
 * Candidates are scored by true Euclidean travel distance with front-facing
 * tie-breaking so workers never walk around to the back of a tree, bush, or
 * building when the front is open. Passing \p reserved_slots lets multiple
 * workers assigned together fan out into distinct non-overlapping flush slots.
 */
std::vector<coord::phys3> plan_work_route(
	const gamestate::Map &map,
	gamestate::GameEntity &worker,
	const coord::phys3 &from,
	const gamestate::GameEntity &target,
	const coord::phys3 &target_pos,
	bool for_construction = false,
	const std::vector<coord::phys3> &reserved_slots = {},
	std::optional<coord::phys3> bias_toward = std::nullopt);

} // namespace openage::pathfinding
