// Copyright 2026+ the openage authors. See copying.md for legal info.

#include "pathfinding/work_approach.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

#include "coord/tile.h"
#include "error/error.h"
#include "gamestate/game_entity.h"
#include "gamestate/map.h"
#include "pathfinding/grid_astar.h"
#include "pathfinding/navigation_service.h"
#include "scenario/dynamic_occupancy.h"
#include "scenario/static_occupancy_grid.h"
#include "scenario/swept_aabb.h"

namespace openage::pathfinding {

namespace {

using gamestate::component::FootprintBounds;
using gamestate::scenario::CellPosition;

FootprintBounds entity_bounds_at(const gamestate::GameEntity &entity, const coord::phys3 &pos) {
	const double x = pos.ne.to_double();
	const double y = pos.se.to_double();
	const double rx = entity.has_footprint() ? entity.footprint().radius_x() : 0.0;
	const double ry = entity.has_footprint() ? entity.footprint().radius_y() : 0.0;
	return FootprintBounds{x - rx, y - ry, x + rx, y + ry};
}

FootprintBounds mover_bounds_at(double x, double y, MoverFootprint mover) {
	return FootprintBounds{x - mover.radius_x, y - mover.radius_y,
	                       x + mover.radius_x, y + mover.radius_y};
}

bool segment_hits_bounds(double x0, double y0, double x1, double y1, const FootprintBounds &b) {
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
	return clip(x0, x1 - x0, b.min_x, b.max_x) && clip(y0, y1 - y0, b.min_y, b.max_y);
}

struct WorkSlot {
	coord::phys3 pos;
	double penalty{0.0};
};

std::vector<WorkSlot> generate_work_slots(const gamestate::GameEntity &worker,
                                          const gamestate::GameEntity &target,
                                          const coord::phys3 &target_pos,
                                          MoverFootprint mover,
                                          bool for_construction,
                                          std::optional<coord::phys3> bias_toward) {
	std::vector<WorkSlot> slots;
	const auto tb = entity_bounds_at(target, target_pos);
	const double tx = target_pos.ne.to_double();
	const double ty = target_pos.se.to_double();
	const double z = target_pos.up.to_double();

	auto push_xy = [&](double x, double y, double penalty) {
		slots.push_back(WorkSlot{
			coord::phys3{coord::phys_t::from_double(x), coord::phys_t::from_double(y), coord::phys_t::from_double(z)},
			penalty,
		});
	};

	if (is_farm_entity(target)) {
		if (not for_construction) {
			// Villagers farm inside the plot, biased slightly toward the nearest depot if known.
			double bx = tx;
			double by = ty;
			if (bias_toward) {
				const double dx = bias_toward->ne.to_double() - tx;
				const double dy = bias_toward->se.to_double() - ty;
				const double len = std::hypot(dx, dy);
				if (len > 1e-6) {
					bx = std::clamp(tx + 0.45 * dx / len, tb.min_x + 0.45, tb.max_x - 0.45);
					by = std::clamp(ty + 0.45 * dy / len, tb.min_y + 0.45, tb.max_y - 0.45);
				}
			}
			push_xy(bx, by, 0.0);
			push_xy(tx, ty, 0.05);
			for (const double ox : {-0.55, 0.55}) {
				for (const double oy : {-0.55, 0.55}) {
					push_xy(tx + ox, ty + oy, 0.08);
				}
			}
			return slots;
		}
		// Constructing a Farm: allow tight perimeter slots and interior edge points.
		const double ox = mover.radius_x + 0.08;
		const double oy = mover.radius_y + 0.08;
		const double pitch = std::max(0.45, 2.0 * std::max(mover.radius_x, mover.radius_y) + 0.12);
		const int nx = std::max(2, static_cast<int>(std::round((tb.max_x - tb.min_x) / pitch)));
		const int ny = std::max(2, static_cast<int>(std::round((tb.max_y - tb.min_y) / pitch)));
		for (int i = 0; i < nx; ++i) {
			const double x = tb.min_x + (tb.max_x - tb.min_x) * (static_cast<double>(i) + 0.5) / nx;
			push_xy(x, tb.min_y - oy, 0.0);
			push_xy(x, tb.max_y + oy, 0.0);
		}
		for (int i = 0; i < ny; ++i) {
			const double y = tb.min_y + (tb.max_y - tb.min_y) * (static_cast<double>(i) + 0.5) / ny;
			push_xy(tb.min_x - ox, y, 0.0);
			push_xy(tb.max_x + ox, y, 0.0);
		}
		push_xy(tx - 0.85, ty - 0.85, 0.1);
		push_xy(tx + 0.85, ty - 0.85, 0.1);
		push_xy(tx - 0.85, ty + 0.85, 0.1);
		push_xy(tx + 0.85, ty + 0.85, 0.1);
		return slots;
	}

	if (is_water_gather_pair(worker, target)) {
		const auto base = target_pos.to_tile();
		const int dx_max = static_cast<int>(std::ceil((tb.max_x - tb.min_x) * 0.5 + 1.45));
		const int dy_max = static_cast<int>(std::ceil((tb.max_y - tb.min_y) * 0.5 + 1.45));
		for (int dx = -dx_max; dx <= dx_max; ++dx) {
			for (int dy = -dy_max; dy <= dy_max; ++dy) {
				const auto tile_center = coord::tile{base.ne + dx, base.se + dy}.to_phys3_center();
				const auto wb = mover_bounds_at(tile_center.ne.to_double(), tile_center.se.to_double(), mover);
				if (not tb.overlaps(wb) and footprint_edge_distance(wb, tb) <= 1.25) {
					slots.push_back(WorkSlot{tile_center, 0.0});
				}
			}
		}
		return slots;
	}

	// Solid land targets (trees, berry bushes, mines, buildings, drop-off depots, carcasses):
	// distribute flush perimeter slots along all four faces + corners, with a secondary ring fallback.
	const double width = std::max(0.2, tb.max_x - tb.min_x);
	const double height = std::max(0.2, tb.max_y - tb.min_y);
	if (width <= 0.85 and height <= 0.85) {
		const double rx = width * 0.5;
		const double ry = height * 0.5;
		const double ox = rx + mover.radius_x + 0.02;
		const double oy = ry + mover.radius_y + 0.02;
		push_xy(tx, ty - oy, 0.0);
		push_xy(tx, ty + oy, 0.0);
		push_xy(tx - ox, ty, 0.0);
		push_xy(tx + ox, ty, 0.0);
		push_xy(tx - ox, ty - oy, 0.04);
		push_xy(tx + ox, ty - oy, 0.04);
		push_xy(tx - ox, ty + oy, 0.04);
		push_xy(tx + ox, ty + oy, 0.04);
		const double r2x = rx + mover.radius_x + 0.24;
		const double r2y = ry + mover.radius_y + 0.24;
		for (int k = 0; k < 8; ++k) {
			const double angle = (static_cast<double>(k) + 0.5) * (3.14159265358979323846 / 4.0);
			push_xy(tx + r2x * std::cos(angle), ty + r2y * std::sin(angle), 0.22);
		}
		return slots;
	}
	const double pitch = std::max(0.45, 2.0 * std::max(mover.radius_x, mover.radius_y) + 0.12);
	const int nx = std::max(2, static_cast<int>(std::round(width / pitch)));
	const int ny = std::max(2, static_cast<int>(std::round(height / pitch)));

	for (const auto &[extra, ring_penalty] : {std::pair{0.08, 0.0}, std::pair{0.26, 0.25}}) {
		const double ox = mover.radius_x + extra;
		const double oy = mover.radius_y + extra;
		for (int i = 0; i < nx; ++i) {
			const double x = tb.min_x + width * (static_cast<double>(i) + 0.5) / nx;
			push_xy(x, tb.min_y - oy, ring_penalty);
			push_xy(x, tb.max_y + oy, ring_penalty);
		}
		for (int i = 0; i < ny; ++i) {
			const double y = tb.min_y + height * (static_cast<double>(i) + 0.5) / ny;
			push_xy(tb.min_x - ox, y, ring_penalty);
			push_xy(tb.max_x + ox, y, ring_penalty);
		}
		const double corner_pen = ring_penalty + 0.08;
		push_xy(tb.min_x - ox, tb.min_y - oy, corner_pen);
		push_xy(tb.max_x + ox, tb.min_y - oy, corner_pen);
		push_xy(tb.min_x - ox, tb.max_y + oy, corner_pen);
		push_xy(tb.max_x + ox, tb.max_y + oy, corner_pen);
	}
	return slots;
}

std::optional<CellPosition> find_entry_cell(const NavigationService &nav,
                                            const coord::phys3 &point,
                                            MoverFootprint mover) {
	const auto tile = point.to_tile();
	const CellPosition cell{static_cast<int>(tile.ne), static_cast<int>(tile.se)};
	if (nav.is_walkable_for_mover(cell, mover)) {
		return cell;
	}
	const double px = point.ne.to_double();
	const double py = point.se.to_double();
	double best_dist = std::numeric_limits<double>::infinity();
	std::optional<CellPosition> best;
	for (int dy = -1; dy <= 1; ++dy) {
		for (int dx = -1; dx <= 1; ++dx) {
			if (dx == 0 and dy == 0) {
				continue;
			}
			const CellPosition adj{cell.x + dx, cell.y + dy};
			if (not nav.is_walkable_for_mover(adj, mover)) {
				continue;
			}
			const double ax = adj.x + 0.5;
			const double ay = adj.y + 0.5;
			if (not nav.has_line_of_sight(px, py, ax, ay, mover)) {
				continue;
			}
			const double d = std::hypot(ax - px, ay - py);
			if (d < best_dist) {
				best_dist = d;
				best = adj;
			}
		}
	}
	return best;
}

double polyline_length(const std::vector<coord::phys3> &pts) {
	double len = 0.0;
	for (size_t i = 1; i < pts.size(); ++i) {
		len += std::hypot((pts[i].ne - pts[i - 1].ne).to_double(),
		                  (pts[i].se - pts[i - 1].se).to_double());
	}
	return len;
}

} // namespace

double footprint_edge_distance(const gamestate::component::FootprintBounds &a,
                               const gamestate::component::FootprintBounds &b) {
	const double dx = std::max({b.min_x - a.max_x, a.min_x - b.max_x, 0.0});
	const double dy = std::max({b.min_y - a.max_y, a.min_y - b.max_y, 0.0});
	return std::hypot(dx, dy);
}

bool is_farm_entity(const gamestate::GameEntity &entity) {
	return entity.definition.ends_with(".Farm");
}

bool is_water_gather_pair(const gamestate::GameEntity &worker,
                          const gamestate::GameEntity &target) {
	return worker.is_fishing_ship
	    or target.definition.find("fish") != std::string::npos
	    or target.definition.ends_with(".FishingTrap")
	    or target.definition.ends_with(".Dock");
}

bool is_within_work_reach(const gamestate::GameEntity &worker,
                          const coord::phys3 &worker_pos,
                          const gamestate::GameEntity &target,
                          const coord::phys3 &target_pos,
                          bool for_construction) {
	const auto tb = entity_bounds_at(target, target_pos);
	if (is_farm_entity(target) and not for_construction) {
		const double wx = worker_pos.ne.to_double();
		const double wy = worker_pos.se.to_double();
		return wx >= tb.min_x - 0.15 and wx <= tb.max_x + 0.15
		   and wy >= tb.min_y - 0.15 and wy <= tb.max_y + 0.15;
	}
	const auto wb = entity_bounds_at(worker, worker_pos);
	const double max_gap = is_water_gather_pair(worker, target) ? 1.25 : 0.35;
	return footprint_edge_distance(wb, tb) <= max_gap;
}

std::vector<coord::phys3> plan_work_route(
	const gamestate::Map &map,
	gamestate::GameEntity &worker,
	const coord::phys3 &from,
	const gamestate::GameEntity &target,
	const coord::phys3 &target_pos,
	bool for_construction,
	const std::vector<coord::phys3> &reserved_slots,
	std::optional<coord::phys3> bias_toward) {
	auto nav = map.get_navigation_service(worker);
	if (not nav) {
		return {};
	}
	const MoverFootprint mover{
		worker.has_footprint() ? worker.footprint().radius_x() : 0.0,
		worker.has_footprint() ? worker.footprint().radius_y() : 0.0,
	};
	const auto occupancy = map.get_dynamic_occupancy();
	const auto map_size = map.get_size();
	const double map_w = static_cast<double>(map_size[0]);
	const double map_h = static_cast<double>(map_size[1]);
	const auto target_bounds = entity_bounds_at(target, target_pos);
	const bool avoid_target_body = not is_farm_entity(target);
	const FootprintBounds inflated_target{
		target_bounds.min_x - mover.radius_x,
		target_bounds.min_y - mover.radius_y,
		target_bounds.max_x + mover.radius_x,
		target_bounds.max_y + mover.radius_y,
	};

	const auto start_cell = find_entry_cell(*nav, from, mover);
	if (not start_cell) {
		return {};
	}

	const double fx = from.ne.to_double();
	const double fy = from.se.to_double();
	const auto start_bounds = mover_bounds_at(fx, fy, mover);
	const auto start_blockers = occupancy
		? occupancy->query(worker.get_id(), start_bounds)
		: std::vector<gamestate::entity_id_t>{};

	auto segment_ok = [&](const coord::phys3 &a, const coord::phys3 &b, bool check_dynamic = true) {
		const double ax = a.ne.to_double();
		const double ay = a.se.to_double();
		const double bx = b.ne.to_double();
		const double by = b.se.to_double();
		const auto ba = mover_bounds_at(ax, ay, mover);
		const auto bb = mover_bounds_at(bx, by, mover);
		if (avoid_target_body) {
			if (target_bounds.overlaps(bb)) {
				return false;
			}
			if (not target_bounds.overlaps(ba) and segment_hits_bounds(ax, ay, bx, by, inflated_target)) {
				return false;
			}
		}
		if (check_dynamic and occupancy) {
			if (a == from and not start_blockers.empty()) {
				// Allow stepping out of an initial overlap into any clear destination.
				if (not occupancy->can_occupy(worker.get_id(), bb)) {
					return false;
				}
				const auto swept_blockers = occupancy->query(worker.get_id(), ::openage::scenario::swept_aabb(ba, bb));
				for (const auto bid : swept_blockers) {
					if (std::ranges::find(start_blockers, bid) == start_blockers.end()) {
						return false;
					}
				}
				return true;
			}
			if (not occupancy->can_occupy(worker.get_id(), ::openage::scenario::swept_aabb(ba, bb))) {
				return false;
			}
		}
		return true;
	};
	const double tx = target_pos.ne.to_double();
	const double ty = target_pos.se.to_double();
	const double front_vx = fx - tx;
	const double front_vy = fy - ty;

	struct Candidate {
		coord::phys3 pos;
		double euclid;
		double penalty;
		double front_dot;
		CellPosition entry_cell;
	};
	std::vector<Candidate> candidates;
	for (const auto &slot : generate_work_slots(worker, target, target_pos, mover, for_construction, bias_toward)) {
		const double sx = slot.pos.ne.to_double();
		const double sy = slot.pos.se.to_double();
		const auto sb = mover_bounds_at(sx, sy, mover);
		if (sb.min_x < 0.0 or sb.min_y < 0.0 or sb.max_x > map_w or sb.max_y > map_h) {
			continue;
		}
		if (avoid_target_body and target_bounds.overlaps(sb)) {
			continue;
		}
		if (not nav->is_position_clear(sx, sy, mover)) {
			continue;
		}
		if (occupancy and not occupancy->can_occupy(worker.get_id(), sb)) {
			continue;
		}
		bool reserved = false;
		const FootprintBounds sb_pad{
			sb.min_x - 0.04, sb.min_y - 0.04,
			sb.max_x + 0.04, sb.max_y + 0.04,
		};
		for (const auto &res : reserved_slots) {
			if (sb_pad.overlaps(mover_bounds_at(res.ne.to_double(), res.se.to_double(), mover))) {
				reserved = true;
				break;
			}
		}
		if (reserved) {
			continue;
		}
		const auto entry = find_entry_cell(*nav, slot.pos, mover);
		if (not entry) {
			continue;
		}
		const double euclid = std::hypot(sx - fx, sy - fy);
		const double dot = (sx - tx) * front_vx + (sy - ty) * front_vy;
		candidates.push_back(Candidate{slot.pos, euclid, slot.penalty, dot, *entry});
	}

	std::ranges::sort(candidates, [](const Candidate &a, const Candidate &b) {
		const double sa = a.euclid + a.penalty;
		const double sb = b.euclid + b.penalty;
		if (std::abs(sa - sb) > 1e-6) {
			return sa < sb;
		}
		if (std::abs(a.front_dot - b.front_dot) > 1e-6) {
			return a.front_dot > b.front_dot;
		}
		const double ax = a.pos.ne.to_double();
		const double ay = a.pos.se.to_double();
		const double bx = b.pos.ne.to_double();
		const double by = b.pos.se.to_double();
		return std::tie(ax, ay) < std::tie(bx, by);
	});

	std::vector<coord::phys3> best_route;
	double best_score = std::numeric_limits<double>::infinity();

	auto build_route = [&](const std::vector<CellPosition> &waypoints,
	                       const coord::phys3 &slot_pos,
	                       bool check_dynamic) {
		std::vector<coord::phys3> raw;
		raw.reserve(waypoints.size() + 2);
		raw.push_back(from);
		const size_t first_interior = (from.to_tile().ne == start_cell->x and from.to_tile().se == start_cell->y) ? 1 : 0;
		for (size_t i = first_interior; i + 1 < waypoints.size(); ++i) {
			const auto &c = waypoints[i];
			raw.push_back(coord::tile{static_cast<coord::tile_t>(c.x), static_cast<coord::tile_t>(c.y)}.to_phys3_center());
		}
		if (raw.back() != slot_pos) {
			raw.push_back(slot_pos);
		}
		return nav->smooth_path(raw, mover, [&](const coord::phys3 &a, const coord::phys3 &b) {
			return segment_ok(a, b, check_dynamic);
		});
	};

	// Cache A* results per unique entry cell so multiple flush slots sharing
	// the same tile never trigger redundant full-map searches.
	std::unordered_map<CellPosition, NavigationService::Path, gamestate::scenario::CellHash> dynamic_cache;
	constexpr size_t MAX_DYNAMIC_PROBES = 12;
	size_t dynamic_probes = 0;
	const int64_t max_work_probes = OPENAGE_ASSERT_NAMED_ENABLED(
		error::AssertFlag::Pathfinding, "pathfinding.work_probe_budget")
		? error::AssertConfig::get_param_int("pathfinding.max_work_probes", 16)
		: 0;

	for (const auto &cand : candidates) {
		if (cand.euclid + cand.penalty >= best_score - 1e-6) {
			break;
		}
		const double sx = cand.pos.ne.to_double();
		const double sy = cand.pos.se.to_double();
		if (nav->has_line_of_sight(fx, fy, sx, sy, mover) and segment_ok(from, cand.pos, true)) {
			best_score = cand.euclid + cand.penalty;
			best_route = {from};
			if (from != cand.pos) {
				best_route.push_back(cand.pos);
			}
			continue;
		}
		// Skip dynamic A* when the entry cell center is occupied by another unit;
		// searching the whole map cannot enter an occupied target cell.
		if (occupancy and cand.entry_cell != *start_cell) {
			const auto entry_bounds = mover_bounds_at(cand.entry_cell.x + 0.5, cand.entry_cell.y + 0.5, mover);
			if (not occupancy->can_occupy(worker.get_id(), entry_bounds)) {
				continue;
			}
		}
		auto cached = dynamic_cache.find(cand.entry_cell);
		if (cached == dynamic_cache.end()) {
			if (dynamic_probes >= MAX_DYNAMIC_PROBES) {
				continue;
			}
			OPENAGE_ASSERT_PATH_NAMED(
				"pathfinding.work_duplicate_entry",
				not dynamic_cache.contains(cand.entry_cell),
				("Duplicate dynamic A* probe for entry_cell=(%d,%d) worker=%u",
				 cand.entry_cell.x, cand.entry_cell.y, worker.get_id()));
			OPENAGE_ASSERT_PATH_NAMED(
				"pathfinding.work_occupied_entry",
				not occupancy or cand.entry_cell == *start_cell
					or occupancy->can_occupy(worker.get_id(),
					                         mover_bounds_at(cand.entry_cell.x + 0.5, cand.entry_cell.y + 0.5, mover)),
				("Dynamic A* launched for occupied entry_cell=(%d,%d) worker=%u",
				 cand.entry_cell.x, cand.entry_cell.y, worker.get_id()));
			++dynamic_probes;
			OPENAGE_ASSERT_PATH_NAMED(
				"pathfinding.work_probe_budget",
				static_cast<int64_t>(dynamic_probes) <= max_work_probes,
				("Work approach dynamic A* probe budget exceeded: probes=%zu limit=%lld worker=%u",
				 dynamic_probes, static_cast<long long>(max_work_probes), worker.get_id()));
			auto path = nav->request_path(*start_cell, cand.entry_cell, mover,
			                              [&](CellPosition a, CellPosition b) {
				const auto pa = a == *start_cell ? from : coord::tile{a.x, a.y}.to_phys3_center();
				const auto pb = coord::tile{b.x, b.y}.to_phys3_center();
				return segment_ok(pa, pb, true);
			});
			if (path.result == GridAStarPathfinder::Result::START_BLOCKED) {
				return {};
			}
			cached = dynamic_cache.emplace(cand.entry_cell, std::move(path)).first;
		}
		const auto &path = cached->second;
		if (path.result != GridAStarPathfinder::Result::PATH_FOUND or path.waypoints.empty()) {
			continue;
		}
		auto smoothed = build_route(path.waypoints, cand.pos, true);
		const double score = polyline_length(smoothed) + cand.penalty;
		if (score < best_score) {
			best_score = score;
			best_route = std::move(smoothed);
		}
	}

	// If temporary dynamic congestion blocked every dynamic-constrained route,
	// fall back to static pathing for the closest reachable entry cell so the
	// worker can advance until Move::move_along_path clamps safely.
	if (best_route.empty() and occupancy) {
		std::unordered_set<CellPosition, gamestate::scenario::CellHash> tried_static;
		constexpr size_t MAX_STATIC_PROBES = 4;
		for (const auto &cand : candidates) {
			if (tried_static.size() >= MAX_STATIC_PROBES) {
				break;
			}
			if (not tried_static.insert(cand.entry_cell).second) {
				continue;
			}
			const auto path = nav->request_path(*start_cell, cand.entry_cell, mover,
			                                    [&](CellPosition a, CellPosition b) {
				const auto pa = a == *start_cell ? from : coord::tile{a.x, a.y}.to_phys3_center();
				const auto pb = coord::tile{b.x, b.y}.to_phys3_center();
				return segment_ok(pa, pb, false);
			});
			if (path.result == GridAStarPathfinder::Result::START_BLOCKED) {
				return {};
			}
			if (path.result == GridAStarPathfinder::Result::PATH_FOUND and not path.waypoints.empty()) {
				return build_route(path.waypoints, cand.pos, false);
			}
		}
	}
	return best_route;
}

} // namespace openage::pathfinding
