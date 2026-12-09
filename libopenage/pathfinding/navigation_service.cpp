// Copyright 2026 the openage authors. See copying.md for legal info.

#include "pathfinding/navigation_service.h"

#include "error/error.h"
#include "log/log.h"
#include "log/message.h"

#include "gamestate/component/api/footprint.h"
#include "pathfinding/grid_astar.h"
#include "scenario/static_occupancy_grid.h"


namespace openage::pathfinding {


NavigationService::NavigationService(
	std::shared_ptr<openage::gamestate::scenario::NavigationGrid> grid,
	std::vector<openage::gamestate::component::FootprintBounds>
		static_obstacles) :
	grid_{std::move(grid)},
	static_obstacles_{std::move(static_obstacles)} {}


std::shared_ptr<const GridAStarPathfinder>
NavigationService::get_or_create_finder(MoverFootprint mover) const {
	std::lock_guard lock{this->cache_mutex_};
	const auto key = std::pair{mover.radius_x, mover.radius_y};
	auto it = this->finder_cache_.find(key);
	if (it == this->finder_cache_.end()) {
		auto finder = std::make_shared<GridAStarPathfinder>(
			this->grid_.get(),
			this->static_obstacles_,
			mover);
		this->finder_cache_.emplace(key, finder);
		return finder;
	}
	return it->second;
}


bool NavigationService::is_walkable_for_mover(
	openage::gamestate::scenario::CellPosition cell,
	MoverFootprint mover) const {
	return this->get_or_create_finder(mover)->is_walkable(cell);
}


bool NavigationService::is_position_clear(double x, double y, MoverFootprint mover) const {
	return this->get_or_create_finder(mover)->is_position_clear(x, y);
}


bool NavigationService::has_line_of_sight(
	double x0, double y0, double x1, double y1, MoverFootprint mover) const {
	return this->get_or_create_finder(mover)->has_line_of_sight(x0, y0, x1, y1);
}


std::vector<coord::phys3> NavigationService::smooth_path(
	const std::vector<coord::phys3> &raw,
	MoverFootprint mover,
	const std::function<bool(const coord::phys3 &, const coord::phys3 &)> &segment_allowed) const {
	if (raw.size() <= 2) {
		return raw;
	}
	const auto finder = this->get_or_create_finder(mover);
	std::vector<coord::phys3> out;
	out.reserve(raw.size());
	out.push_back(raw.front());
	size_t anchor = 0;
	while (anchor + 1 < raw.size()) {
		size_t next = anchor + 1;
		for (size_t j = raw.size() - 1; j > anchor + 1; --j) {
			const double x0 = raw[anchor].ne.to_double();
			const double y0 = raw[anchor].se.to_double();
			const double x1 = raw[j].ne.to_double();
			const double y1 = raw[j].se.to_double();
			if (finder->has_line_of_sight(x0, y0, x1, y1)
			    and (not segment_allowed or segment_allowed(raw[anchor], raw[j]))) {
				next = j;
				break;
			}
		}
		OPENAGE_ASSERT_PATH_NAMED(
			"pathfinding.smooth_progress",
			next > anchor,
			("smooth_path stalled at anchor=%zu next=%zu raw_size=%zu", anchor, next, raw.size()));
		out.push_back(raw[next]);
		anchor = next;
	}
	return out;
}


NavigationService::Path NavigationService::request_path(
	openage::gamestate::scenario::CellPosition start,
	openage::gamestate::scenario::CellPosition target,
	MoverFootprint mover,
	const GridAStarPathfinder::StepAllowed &step_allowed) const {
	const auto finder = this->get_or_create_finder(mover);
	Path out;
	out.result = finder->find_path(start, target, out.waypoints, step_allowed);
	if (out.result != GridAStarPathfinder::Result::PATH_FOUND) {
		// Per spec §VI: any failure clears the waypoints so the
		// Move runtime cannot accidentally traverse a partial
		// path. The runtime treats the empty waypoint vector
		// as "no path" and surfaces a MovementArrivedEvent with
		// status=FAILED.
		out.waypoints.clear();
		openage::log::log(MSG(info) << "NavigationService::request_path: "
		                            << "FAIL start=(" << start.x << "," << start.y
		                            << ") target=(" << target.x << "," << target.y
		                            << ") mover=(" << mover.radius_x << ","
		                            << mover.radius_y << ") obstacles="
		                            << this->static_obstacles_.size()
		                            << " result=" << static_cast<int>(out.result));
	}
	return out;
}


} // namespace openage::pathfinding
