// Copyright 2026 the openage authors. See copying.md for legal info.
//
// P4.4C: GridAStarPathfinder implementation -- see grid_astar.h for
// the full contract. This file contains:
//
//   * Constructor: pre-inflate each static FootprintBounds by the
//     mover's half-extents and store in `inflated_` so the per-cell
//     walkability test is O(#obstacles) at construction time and
//     O(#obstacles) per walkability query.
//   * walkable_for_mover(cell): grid is_walkable AND no inflated
//     obstacle b contains the cell center (cell_x + 0.5,
//     cell_y + 0.5). The inflation guarantees that a mover whose
//     center stays in a walkable cell can never have its inflated
//     rect intersect a static FootprintBounds.
//   * diagonal_clear(from, to): for a diagonal step, both
//     orthogonal adjacent cells (E and N for NE) must be walkable.
//     Prevents the mover from squeezing through a diagonal gap
//     between two blocked cells when its inflated rect would
//     intersect the obstacles.
//   * chebyshev(a, b): 8-connected admissible heuristic.
//   * find_path: classic A* over (CellPosition, g, h) with a
//     std::map of g_scores, a std::map of came_from, and a
//     std::set priority queue ordered by (f, h, x, y) for stable
//     tie-break. Path reconstruction walks came_from back from
//     target to start, then reverses.
//
// Determinism note: std::set / std::map are red-black trees with
// ordered iteration on (x, y). The open set's priority tuple
// (f, h, x, y) ensures two equal-f paths pick the one with the
// lower h first, then the lower x, then the lower y. No raw
// pointers, no std::unordered_* iteration.

#include "pathfinding/grid_astar.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <functional>
#include <queue>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include "error/error.h"
#include "gamestate/component/api/footprint.h"
#include "log/log.h"
#include "log/message.h"
#include "scenario/static_occupancy_grid.h"


namespace openage::pathfinding {

namespace {

int chunk_coord(int tile) {
	return tile >= 0 ? tile / 8 : (tile - 7) / 8;
}

uint64_t chunk_key(int cx, int cy) {
	return (static_cast<uint64_t>(static_cast<uint32_t>(cx)) << 32)
	       | static_cast<uint32_t>(cy);
}

} // namespace


GridAStarPathfinder::GridAStarPathfinder(
	const openage::gamestate::scenario::NavigationGrid *grid,
	const std::vector<openage::gamestate::component::FootprintBounds>
		&static_obstacles,
	MoverFootprint mover) :
	grid_{grid},
	mover_{mover},
	has_static_obstacles_{not static_obstacles.empty()} {
	// Pre-inflate every static obstacle by the mover's half-extents and
	// index into 8x8 tile chunks covering all integer cell centers (x + 0.5, y + 0.5).
	for (const auto &b : static_obstacles) {
		openage::gamestate::component::FootprintBounds inf{
			b.min_x - mover.radius_x,
			b.min_y - mover.radius_y,
			b.max_x + mover.radius_x,
			b.max_y + mover.radius_y,
		};
		if (inf.min_x >= inf.max_x or inf.min_y >= inf.max_y) {
			continue;
		}
		const int gx_min = static_cast<int>(std::floor(inf.min_x - 0.5));
		const int gx_max = static_cast<int>(std::floor(inf.max_x - 0.5));
		const int gy_min = static_cast<int>(std::floor(inf.min_y - 0.5));
		const int gy_max = static_cast<int>(std::floor(inf.max_y - 0.5));
		const int cx_min = chunk_coord(gx_min);
		const int cx_max = chunk_coord(gx_max);
		const int cy_min = chunk_coord(gy_min);
		const int cy_max = chunk_coord(gy_max);
		for (int cy = cy_min; cy <= cy_max; ++cy) {
			for (int cx = cx_min; cx <= cx_max; ++cx) {
				this->chunks_[chunk_key(cx, cy)].push_back(inf);
			}
		}
	}
}


bool GridAStarPathfinder::walkable_for_mover(
	openage::gamestate::scenario::CellPosition c) const {
	if (this->grid_ == nullptr) {
		return false;
	}
	if (not this->grid_->is_walkable(c)) {
		return false;
	}
	const auto it = this->chunks_.find(chunk_key(chunk_coord(c.x), chunk_coord(c.y)));
	if (it == this->chunks_.end()) {
		return true;
	}
	const double cx = static_cast<double>(c.x) + 0.5;
	const double cy = static_cast<double>(c.y) + 0.5;
	for (const auto &bounds : it->second) {
		if (cx > bounds.min_x + 1e-6 && cx < bounds.max_x - 1e-6
		    && cy > bounds.min_y + 1e-6 && cy < bounds.max_y - 1e-6) {
			return false;
		}
	}
	return true;
}


int GridAStarPathfinder::octile(
	openage::gamestate::scenario::CellPosition a,
	openage::gamestate::scenario::CellPosition b) const {
	const int dx = std::abs(a.x - b.x);
	const int dy = std::abs(a.y - b.y);
	// 8-connected admissible heuristic with straight=1000 and diagonal=1414.
	const int mn = std::min(dx, dy);
	const int mx = std::max(dx, dy);
	return 1000 * mx + 414 * mn;
}


bool GridAStarPathfinder::is_position_clear(double x, double y) const {
	if (this->grid_ == nullptr) {
		return false;
	}
	const auto cell_ok = [&](openage::gamestate::scenario::CellPosition cell) {
		return this->has_static_obstacles_ ? this->grid_->is_terrain_walkable(cell)
		                                   : this->grid_->is_walkable(cell);
	};
	const int cx_cell = static_cast<int>(std::floor(x));
	const int cy_cell = static_cast<int>(std::floor(y));
	if (not cell_ok({cx_cell, cy_cell})) {
		return false;
	}
	if (this->mover_.radius_x > 1e-6 or this->mover_.radius_y > 1e-6) {
		const double rx = std::max(0.0, this->mover_.radius_x - 1e-6);
		const double ry = std::max(0.0, this->mover_.radius_y - 1e-6);
		const int x0 = static_cast<int>(std::floor(x - rx));
		const int x1 = static_cast<int>(std::floor(x + rx));
		const int y0 = static_cast<int>(std::floor(y - ry));
		const int y1 = static_cast<int>(std::floor(y + ry));
		for (int cy = y0; cy <= y1; ++cy) {
			for (int cx = x0; cx <= x1; ++cx) {
				if (not cell_ok({cx, cy})) {
					return false;
				}
			}
		}
	}
	if (not this->has_static_obstacles_) {
		return true;
	}
	const auto it = this->chunks_.find(chunk_key(chunk_coord(cx_cell), chunk_coord(cy_cell)));
	if (it == this->chunks_.end()) {
		return true;
	}
	for (const auto &bounds : it->second) {
		if (x > bounds.min_x + 1e-6 && x < bounds.max_x - 1e-6
		    && y > bounds.min_y + 1e-6 && y < bounds.max_y - 1e-6) {
			return false;
		}
	}
	return true;
}


bool GridAStarPathfinder::has_line_of_sight(double x0, double y0, double x1, double y1) const {
	if (this->grid_ == nullptr) {
		return false;
	}
	const double dx = x1 - x0;
	const double dy = y1 - y0;
	const double len = std::hypot(dx, dy);
	if (len <= 1e-9) {
		return this->is_position_clear(x1, y1);
	}

	// Exact segment-vs-AABB slab test against inflated static obstacles in overlapping chunks.
	if (this->has_static_obstacles_) {
		const int gx_min = static_cast<int>(std::floor(std::min(x0, x1)));
		const int gx_max = static_cast<int>(std::floor(std::max(x0, x1)));
		const int gy_min = static_cast<int>(std::floor(std::min(y0, y1)));
		const int gy_max = static_cast<int>(std::floor(std::max(y0, y1)));
		const int cx_min = chunk_coord(gx_min);
		const int cx_max = chunk_coord(gx_max);
		const int cy_min = chunk_coord(gy_min);
		const int cy_max = chunk_coord(gy_max);
		auto segment_hits_aabb = [&](const openage::gamestate::component::FootprintBounds &b) {
			double tmin = 0.0;
			double tmax = 1.0;
			auto clip = [&](double p0, double dp, double bmin, double bmax) {
				if (std::abs(dp) < 1e-12) {
					return p0 >= bmin && p0 < bmax;
				}
				double t1 = (bmin - p0) / dp;
				double t2 = (bmax - p0) / dp;
				if (t1 > t2) {
					std::swap(t1, t2);
				}
				tmin = std::max(tmin, t1);
				tmax = std::min(tmax, t2);
				return tmin < tmax;
			};
			return clip(x0, dx, b.min_x, b.max_x) && clip(y0, dy, b.min_y, b.max_y);
		};
		for (int cy = cy_min; cy <= cy_max; ++cy) {
			for (int cx = cx_min; cx <= cx_max; ++cx) {
				const auto it = this->chunks_.find(chunk_key(cx, cy));
				if (it == this->chunks_.end()) {
					continue;
				}
				for (const auto &bounds : it->second) {
					if (segment_hits_aabb(bounds)) {
						return false;
					}
				}
			}
		}
	}

	const auto cell_ok = [&](openage::gamestate::scenario::CellPosition cell) {
		return this->has_static_obstacles_ ? this->grid_->is_terrain_walkable(cell)
		                                   : this->grid_->is_walkable(cell);
	};
	const int steps = std::max(1, static_cast<int>(std::ceil(len / 0.2)));
	int prev_cx = static_cast<int>(std::floor(x0));
	int prev_cy = static_cast<int>(std::floor(y0));
	for (int s = 0; s <= steps; ++s) {
		const double t = static_cast<double>(s) / static_cast<double>(steps);
		const double px = x0 + dx * t;
		const double py = y0 + dy * t;
		if (not this->is_position_clear(px, py)) {
			return false;
		}
		const int cur_cx = static_cast<int>(std::floor(px));
		const int cur_cy = static_cast<int>(std::floor(py));
		if (cur_cx != prev_cx and cur_cy != prev_cy) {
			if (not cell_ok({prev_cx, cur_cy}) or not cell_ok({cur_cx, prev_cy})) {
				return false;
			}
		}
		prev_cx = cur_cx;
		prev_cy = cur_cy;
	}
	return true;
}


namespace {


using openage::gamestate::scenario::CellHash;
using openage::gamestate::scenario::CellPosition;
// Priority tuple ordered lexicographically (f, h, cross_bias, x, y, g) so
// min-heap extraction breaks ties toward the straight line and deterministically.
using OpenEntry = std::tuple<int, int, int, int, int, int>;


// 8-direction neighbour offsets: N, NE, E, SE, S, SW, W, NW.
constexpr int NEIGHBOUR_DX[8] = {0, 1, 1, 1, 0, -1, -1, -1};
constexpr int NEIGHBOUR_DY[8] = {1, 1, 0, -1, -1, -1, 0, 1};
// Octile step costs (straight=1000, diagonal=1414) matching the Octile heuristic.
constexpr int STEP_COST[8] = {1000, 1414, 1000, 1414, 1000, 1414, 1000, 1414};


}  // namespace


GridAStarPathfinder::Result GridAStarPathfinder::find_path(
	openage::gamestate::scenario::CellPosition start,
	openage::gamestate::scenario::CellPosition target,
	std::vector<openage::gamestate::scenario::CellPosition> &waypoints_out,
	const StepAllowed &step_allowed) const {
	waypoints_out.clear();

	if (start == target) {
		// Trivial path: zero-length movement.
		waypoints_out.push_back(start);
		return Result::PATH_FOUND;
	}

	if (not this->walkable_for_mover(start)) {
		return Result::START_BLOCKED;
	}
	if (not this->walkable_for_mover(target)) {
		return Result::TARGET_BLOCKED;
	}

	// Lookup-only hash tables paired with a deterministic (f, h, cross_bias, x, y) min-heap.
	std::unordered_map<CellPosition, int, CellHash> g_score;
	std::unordered_map<CellPosition, CellPosition, CellHash> came_from;
	std::unordered_map<CellPosition, bool, CellHash> walkable_cache;
	std::priority_queue<OpenEntry, std::vector<OpenEntry>, std::greater<OpenEntry>> open_set;

	auto is_static_walkable = [&](CellPosition c) {
		if (const auto cached = walkable_cache.find(c); cached != walkable_cache.end()) {
			return cached->second;
		}
		const bool ok = this->walkable_for_mover(c);
		walkable_cache.emplace(c, ok);
		return ok;
	};
	walkable_cache.emplace(start, true);
	walkable_cache.emplace(target, true);

	const int line_dx = target.x - start.x;
	const int line_dy = target.y - start.y;
	auto cross_bias = [&](CellPosition c) {
		return std::abs((c.x - start.x) * line_dy - (c.y - start.y) * line_dx);
	};

	const int start_h = this->octile(start, target);
	g_score[start] = 0;
	open_set.emplace(start_h, start_h, 0, start.x, start.y, 0);

	const bool check_budget = OPENAGE_ASSERT_NAMED_ENABLED(
		error::AssertFlag::Pathfinding, "pathfinding.astar_budget");
	const int64_t max_expansions = check_budget
		? error::AssertConfig::get_param_int("pathfinding.max_expansions", 65536)
		: 0;
	int64_t expansions = 0;

	while (not open_set.empty()) {
		const auto [cur_f, cur_h, cur_bias, cur_x, cur_y, popped_g] = open_set.top();
		(void)cur_f;
		(void)cur_h;
		(void)cur_bias;
		open_set.pop();
		const CellPosition current{cur_x, cur_y};
		const auto current_g_it = g_score.find(current);
		if (current_g_it == g_score.end() or popped_g != current_g_it->second) {
			continue;
		}
		if (check_budget) {
			++expansions;
			OPENAGE_ASSERT_PATH_NAMED(
				"pathfinding.astar_budget",
				expansions <= max_expansions,
				("A* expansion budget exceeded: start=(%d,%d) target=(%d,%d) expansions=%lld limit=%lld open=%zu",
				 start.x, start.y, target.x, target.y,
				 static_cast<long long>(expansions),
				 static_cast<long long>(max_expansions),
				 open_set.size()));
		}
		const int current_g = popped_g;

		if (current == target) {
			// Reconstruct path by walking came_from from target
			// back to start.
			std::vector<CellPosition> rev;
			CellPosition cur = target;
			while (true) {
				rev.push_back(cur);
				if (cur == start) {
					break;
				}
				auto cit = came_from.find(cur);
				if (cit == came_from.end()) {
					// Internal inconsistency: should not
					// happen if start was reachable.
					waypoints_out.clear();
					return Result::NO_PATH;
				}
				cur = cit->second;
			}
			std::reverse(rev.begin(), rev.end());
			waypoints_out = std::move(rev);
			return Result::PATH_FOUND;
		}

		for (int i = 0; i < 8; ++i) {
			const int dx = NEIGHBOUR_DX[i];
			const int dy = NEIGHBOUR_DY[i];
			const CellPosition neighbour{current.x + dx, current.y + dy};
			if (not is_static_walkable(neighbour)) {
				continue;
			}
			if (dx != 0 and dy != 0) {
				// Prevent diagonal corner-cutting when either orthogonal neighbor is blocked.
				if (not is_static_walkable({current.x + dx, current.y})
				    or not is_static_walkable({current.x, current.y + dy})) {
					continue;
				}
			}
			if (step_allowed and not step_allowed(current, neighbour)) {
				continue;
			}
			const int tentative_g = current_g + STEP_COST[i];
			auto g_it = g_score.find(neighbour);
			if (g_it != g_score.end() && tentative_g >= g_it->second) {
				// Not a better path.
				continue;
			}
			g_score[neighbour] = tentative_g;
			came_from[neighbour] = current;
			const int h_nei = this->octile(neighbour, target);
			const int f_nei = tentative_g + h_nei;
			open_set.emplace(f_nei, h_nei, cross_bias(neighbour), neighbour.x, neighbour.y, tentative_g);
		}
	}

	return Result::NO_PATH;
}


} // namespace openage::pathfinding
