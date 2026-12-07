// Copyright 2026+ the openage authors. See copying.md for legal info.

module;

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <deque>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "config.h"
#include "coord/phys.h"
#include "coord/tile.h"
#include "cvar/cvar.h"
#include "event/event_loop.h"
#include "event/eventhandler.h"
#include "gamestate/action_option.h"
#include "gamestate/component/api/attack.h"
#include "gamestate/component/api/build.h"
#include "gamestate/component/api/footprint.h"
#include "gamestate/component/api/gather.h"
#include "gamestate/component/api/live.h"
#include "gamestate/component/api/move.h"
#include "gamestate/component/internal/activity.h"
#include "gamestate/component/internal/command_queue.h"
#include "gamestate/component/internal/ownership.h"
#include "gamestate/component/internal/position.h"
#include "gamestate/component/types.h"
#include "gamestate/entity_factory.h"
#include "gamestate/event/send_command.h"
#include "gamestate/game.h"
#include "gamestate/game_entity.h"
#include "gamestate/game_state.h"
#include "gamestate/manager.h"
#include "gamestate/map.h"
#include "gamestate/player.h"
#include "gamestate/simulation.h"
#include "gamestate/system/idle.h"
#include "gamestate/system/move.h"
#include "gamestate/terrain.h"
#include "gamestate/terrain_factory.h"
#include "gamestate/terrain_chunk.h"
#include "log/log.h"
#include "pathfinding/grid_astar.h"
#include "pathfinding/navigation_service.h"
#include "scenario/dynamic_occupancy.h"
#include "scenario/static_occupancy_grid.h"
#include "scenario/swept_aabb.h"
#include "testing/testing.h"
#include "time/time.h"
#include "time/time_loop.h"
#include "util/fslike/directory.h"

export module openage.gamestate.naval;

import nyan;
import openage.gamestate.island_map;

export namespace openage::gamestate::naval {

inline const nyan::fqon_t FISHING_SHIP_FQON =
	"de2_base.data.game_entity.generic.fishing_ship.fishing_ship.FishingShip";
inline const nyan::fqon_t DOCK_FQON =
	"de2_base.data.game_entity.generic.dock.dock.Dock";
inline const nyan::fqon_t FISHING_TRAP_FQON =
	"de2_base.data.game_entity.generic.fishing_trap.fishing_trap.FishingTrap";
inline const nyan::fqon_t CAREENING_TECH =
	"de2_base.data.tech.generic.careening.careening.Careening";
inline const nyan::fqon_t DRY_DOCK_TECH =
	"de2_base.data.tech.generic.dry_dock.dry_dock.DryDock";
inline const nyan::fqon_t GILLNETS_TECH =
	"de2_base.data.tech.generic.gillnets.gillnets.Gillnets";
inline const nyan::fqon_t WATER_PATH_TYPE =
	"de2_base.data.util.path_type.types.Water";
inline const nyan::fqon_t LAND_PATH_TYPE =
	"de2_base.data.util.path_type.types.Land";

using component::component_t;
using component::FootprintBounds;

namespace detail {

struct TileSpan {
	int x0 = 0;
	int y0 = 0;
	int x1 = 0;
	int y1 = 0;
};

FootprintBounds bounds_at(const GameEntity &entity, const coord::phys3 &center) {
	auto fp = entity.has_footprint() ? entity.footprint() : component::Footprint{};
	fp.set_center(center.ne.to_double(), center.se.to_double());
	return fp.bounds();
}

TileSpan covered_tiles(const FootprintBounds &b, const coord::phys3 &center) {
	int x0 = static_cast<int>(std::floor(b.min_x));
	int y0 = static_cast<int>(std::floor(b.min_y));
	int x1 = static_cast<int>(std::ceil(b.max_x));
	int y1 = static_cast<int>(std::ceil(b.max_y));
	if (x1 <= x0) {
		x0 = static_cast<int>(std::floor(center.ne.to_double()));
		x1 = x0 + 1;
	}
	if (y1 <= y0) {
		y0 = static_cast<int>(std::floor(center.se.to_double()));
		y1 = y0 + 1;
	}
	return {x0, y0, x1, y1};
}

std::optional<player_id_t> owner_of(GameEntity &entity, const time::time_t &at) {
	const auto ownership = entity.try_get_component_as<component::Ownership>(component_t::OWNERSHIP);
	return ownership ? std::make_optional(ownership->get_owners().get(at)) : std::nullopt;
}

coord::phys3 position_of(GameEntity &entity, const time::time_t &at) {
	const auto pos = entity.try_get_component_as<component::Position>(component_t::POSITION);
	return pos ? pos->get_positions().get(at) : coord::phys3{0, 0, 0};
}

double tile_distance(const coord::phys3 &a, const coord::phys3 &b) {
	return std::hypot((a.ne - b.ne).to_double(), (a.se - b.se).to_double());
}

void cancel_non_transport_orders(
	openage::event::EventLoop &loop,
	const std::shared_ptr<openage::event::EventEntity> &target,
	const std::shared_ptr<GameState> &state,
	const std::shared_ptr<GameEntity> &entity,
	const time::time_t &at) {
	++entity->repair_order;
	++entity->heal_order;
	++entity->construction_order;
	entity->trade_state.active = false;
	++entity->trade_state.order;
	if (entity->building_site != 0) {
		loop.create_event("game.construction", target, state, at, {
			{"entity_id", entity->building_site},
			{"worker", entity->get_id()},
			{"depart", true},
		});
		entity->building_site = 0;
	}
	if (auto gather = entity->try_get_component_as<component::Gather>(component_t::GATHER)) {
		gather->cancel_order();
	}
	if (auto attack = entity->try_get_component_as<component::Attack>(component_t::ATTACK)) {
		attack->stop_attack();
	}
	if (auto queue = entity->try_get_component_as<component::CommandQueue>(component_t::COMMANDQUEUE)) {
		while (not queue->get_queue().empty(at)) {
			queue->pop_command(at);
		}
	}
	if (entity->has_component(component_t::MOVE)) {
		system::Move::halt(entity, state, at);
	}
}

std::vector<coord::phys3> route_to_tile(
	const Map &map,
	GameEntity &entity,
	const coord::phys3 &from,
	const coord::tile &goal_tile) {
	const auto nav = map.get_navigation_service(entity);
	if (not nav) {
		return {};
	}
	const auto start_t = from.to_tile();
	const scenario::CellPosition start{static_cast<int>(start_t.ne), static_cast<int>(start_t.se)};
	const scenario::CellPosition goal{static_cast<int>(goal_tile.ne), static_cast<int>(goal_tile.se)};
	const pathfinding::MoverFootprint mover{
		entity.has_footprint() ? entity.footprint().radius_x() : 0.0,
		entity.has_footprint() ? entity.footprint().radius_y() : 0.0,
	};
	if (not nav->is_walkable_for_mover(start, mover) or not nav->is_walkable_for_mover(goal, mover)) {
		return {};
	}
	const auto occ = map.get_dynamic_occupancy();
	auto bounds_at_pt = [&](const coord::phys3 &pt) {
		const double x = pt.ne.to_double();
		const double y = pt.se.to_double();
		return FootprintBounds{x - mover.radius_x, y - mover.radius_y, x + mover.radius_x, y + mover.radius_y};
	};
	const auto path = nav->request_path(start, goal, mover, [&](scenario::CellPosition a, scenario::CellPosition b) {
		if (not occ) {
			return true;
		}
		const auto pa = a == start ? from : coord::tile{a.x, a.y}.to_phys3_center();
		const auto pb = coord::tile{b.x, b.y}.to_phys3_center();
		return occ->can_occupy(entity.get_id(), ::openage::scenario::swept_aabb(bounds_at_pt(pa), bounds_at_pt(pb)));
	});
	if (path.result != pathfinding::GridAStarPathfinder::Result::PATH_FOUND) {
		return {};
	}
	std::vector<coord::phys3> waypoints{from};
	for (size_t i = 1; i < path.waypoints.size(); ++i) {
		waypoints.push_back(coord::tile{path.waypoints[i].x, path.waypoints[i].y}.to_phys3_center());
	}
	const auto center = goal_tile.to_phys3_center();
	if (waypoints.size() == 1 and from != center) {
		waypoints.push_back(center);
	}
	return waypoints;
}

} // namespace detail

/** Validate shoreline Dock placement: water-passable footprint touching both land shore and open water. */
bool is_dock_placement_valid(const Map &map, const GameEntity &dock, const coord::phys3 &center) {
	const auto b = detail::bounds_at(dock, center);
	const auto &size = map.get_size();
	if (b.min_x < 0 or b.min_y < 0 or b.max_x > size[0] or b.max_y > size[1]) {
		return false;
	}
	if (const auto occ = map.get_dynamic_occupancy(); occ and not occ->can_occupy(dock.get_id(), b)) {
		return false;
	}
	const auto topo = island_map::IslandMap::for_map(map);
	const auto water_nav = map.get_navigation_service(WATER_PATH_TYPE);
	const auto span = detail::covered_tiles(b, center);
	bool has_water_tile = false;
	for (int y = span.y0; y < span.y1; ++y) {
		for (int x = span.x0; x < span.x1; ++x) {
			const auto *tile = topo->tile_at(x, y);
			if (not tile or not tile->water_passable) {
				return false;
			}
			if (water_nav and not water_nav->grid()->is_walkable({x, y})) {
				return false;
			}
			if (tile->is_water_tile
			    or island_map::has_flag(tile->terrain_flags, island_map::TerrainTypeFlag::Shallow)) {
				has_water_tile = true;
			}
		}
	}
	if (not has_water_tile) {
		return false;
	}
	bool has_adj_land = false;
	bool has_adj_water = false;
	const auto land_nav = map.get_navigation_service(LAND_PATH_TYPE);
	for (int y = span.y0 - 1; y <= span.y1; ++y) {
		for (int x = span.x0 - 1; x <= span.x1; ++x) {
			if (x >= span.x0 and x < span.x1 and y >= span.y0 and y < span.y1) {
				continue;
			}
			const auto *tile = topo->tile_at(x, y);
			if (not tile) {
				continue;
			}
			if (tile->land_passable and (not land_nav or land_nav->grid()->is_walkable({x, y}))) {
				has_adj_land = true;
			}
			if (tile->water_passable and (not water_nav or water_nav->grid()->is_walkable({x, y}))) {
				has_adj_water = true;
			}
		}
	}
	return has_adj_land and has_adj_water;
}

/** Validate water-only Fishing Trap placement. */
bool is_fishing_trap_placement_valid(const Map &map, const GameEntity &trap, const coord::phys3 &center) {
	const auto b = detail::bounds_at(trap, center);
	const auto &size = map.get_size();
	if (b.min_x < 0 or b.min_y < 0 or b.max_x > size[0] or b.max_y > size[1]) {
		return false;
	}
	if (const auto occ = map.get_dynamic_occupancy(); occ and not occ->can_occupy(trap.get_id(), b)) {
		return false;
	}
	const auto topo = island_map::IslandMap::for_map(map);
	const auto water_nav = map.get_navigation_service(WATER_PATH_TYPE);
	const auto span = detail::covered_tiles(b, center);
	for (int y = span.y0; y < span.y1; ++y) {
		for (int x = span.x0; x < span.x1; ++x) {
			const auto *tile = topo->tile_at(x, y);
			if (not tile or not tile->water_passable) {
				return false;
			}
			if (not tile->is_water_tile
			    and not island_map::has_flag(tile->terrain_flags, island_map::TerrainTypeFlag::Shallow)) {
				return false;
			}
			if (water_nav and not water_nav->grid()->is_walkable({x, y})) {
				return false;
			}
		}
	}
	return true;
}

/** Validate building footprint placement against nyan TerrainRequirement and occupancy grids. */
bool is_building_terrain_valid(const Map &map, GameEntity &building, const coord::phys3 &center,
                               entity_id_t ignore_entity = 0) {
	if (building.definition.ends_with(".Dock")) {
		return is_dock_placement_valid(map, building, center);
	}
	if (building.definition.ends_with(".FishingTrap")) {
		return is_fishing_trap_placement_valid(map, building, center);
	}
	const auto b = detail::bounds_at(building, center);
	const auto &size = map.get_size();
	if (b.min_x < 0 or b.min_y < 0 or b.max_x > size[0] or b.max_y > size[1]) {
		return false;
	}
	if (not building.definition.ends_with(".Farm")) {
		if (const auto occ = map.get_dynamic_occupancy()) {
			for (const auto blocker : occ->query(building.get_id(), b)) {
				if (blocker != ignore_entity) {
					return false;
				}
			}
		}
	}
	const auto nav = map.get_navigation_service(building);
	if (not nav) {
		return false;
	}
	const auto span = detail::covered_tiles(b, center);
	for (int y = span.y0; y < span.y1; ++y) {
		for (int x = span.x0; x < span.x1; ++x) {
			if (not nav->grid()->is_walkable({x, y})) {
				return false;
			}
		}
	}
	return true;
}

bool can_embark(
	GameState &state,
	GameEntity &passenger,
	GameEntity &transport,
	const time::time_t &at,
	std::string *reason = nullptr) {
	if (passenger.is_dead() or transport.is_dead()) {
		if (reason) {
			*reason = "Cannot board a dead unit or sunken transport.";
		}
		return false;
	}
	if (&passenger == &transport or passenger.is_embarked() or transport.is_embarked()) {
		return false;
	}
	if (not transport.is_transport_ship()) {
		if (reason) {
			*reason = "Target cannot carry units.";
		}
		return false;
	}
	if (passenger.has_component(component_t::BUILD) or not passenger.get_path_type().ends_with(".Land")) {
		if (reason) {
			*reason = "Only land units can board a Transport Ship.";
		}
		return false;
	}
	if (passenger.is_transformable and passenger.unpacked) {
		if (reason) {
			*reason = "Pack Trebuchet before boarding transport.";
		}
		return false;
	}
	const auto owner_p = detail::owner_of(passenger, at);
	const auto owner_t = detail::owner_of(transport, at);
	if (not owner_p or not owner_t or *owner_p != *owner_t) {
		if (reason) {
			*reason = "Can only board your own Transport Ship.";
		}
		return false;
	}
	const auto player = state.get_player(*owner_t);
	if (player->is_eliminated()) {
		return false;
	}
	const auto cap = transport.effective_transport_capacity(player.get());
	if (static_cast<int64_t>(transport.embarked_units.size()) >= cap) {
		if (reason) {
			*reason = "Transport Ship is full.";
		}
		return false;
	}
	return true;
}

/** Destroy all embarked passengers when their carrier sinks or resigns. */
void kill_embarked_passengers(
	openage::event::EventLoop &loop,
	const std::shared_ptr<openage::event::EventEntity> &target,
	const std::shared_ptr<GameState> &state,
	GameEntity &transport,
	player_id_t killer,
	const time::time_t &at) {
	if (transport.embarked_units.empty()) {
		return;
	}
	const auto cargo = std::move(transport.embarked_units);
	transport.embarked_units.clear();
	for (const auto pid : cargo) {
		if (not state->has_game_entity(pid)) {
			continue;
		}
		const auto passenger = state->get_game_entity(pid);
		passenger->embarked_in.reset();
		if (not passenger->is_dead()) {
			loop.create_event("game.death", target, state, at, {
				{"target_id", pid},
				{"killer", killer},
			});
		}
	}
}

/** Handles Transport Ship embarkation, coastal rendezvous, and island disembarkation. */
class TransportHandler final : public openage::event::OnceEventHandler {
public:
	using ChangeCallback = std::function<void(time::time_t)>;

	TransportHandler(std::shared_ptr<EntityFactory> factory, ChangeCallback on_change = {}) :
		OnceEventHandler{"game.transport"},
		factory{std::move(factory)},
		on_change{std::move(on_change)} {}

	void setup_event(const std::shared_ptr<openage::event::Event> &,
	                 const std::shared_ptr<openage::event::State> &) override {}

	time::time_t predict_invoke_time(const std::shared_ptr<openage::event::EventEntity> &,
	                                 const std::shared_ptr<openage::event::State> &,
	                                 const time::time_t &at) override {
		return at;
	}

	void invoke(openage::event::EventLoop &loop,
	            const std::shared_ptr<openage::event::EventEntity> &target,
	            const std::shared_ptr<openage::event::State> &state,
	            const time::time_t &at,
	            const param_map &params) override {
		auto gstate = std::static_pointer_cast<GameState>(state);
		const auto action = params.get("action", std::string{});
		const auto transport_id = params.get("transport_id", entity_id_t{0});
		if (not gstate->has_game_entity(transport_id)) {
			return;
		}
		auto transport = gstate->get_game_entity(transport_id);
		const auto transport_owner = detail::owner_of(*transport, at);
		if (not transport_owner or gstate->get_player(*transport_owner)->is_eliminated()) {
			return;
		}
		if (params.check_type<player_id_t>("issuer")
		    and params.get("issuer", player_id_t{}) != *transport_owner) {
			return;
		}

		if (action == "embark") {
			std::vector<entity_id_t> passenger_ids;
			if (params.check_type<std::vector<entity_id_t>>("passenger_ids")) {
				passenger_ids = params.get("passenger_ids", std::vector<entity_id_t>{});
			}
			else if (params.check_type<entity_id_t>("passenger_id")) {
				passenger_ids.push_back(params.get("passenger_id", entity_id_t{0}));
			}
			this->handle_embark(loop, target, gstate, transport, *transport_owner, passenger_ids, at);
			return;
		}
		if (action == "embark_arrive") {
			this->handle_embark_arrive(
				loop,
				target,
				gstate,
				transport,
				*transport_owner,
				params.get("passenger_id", entity_id_t{0}),
				params.get("order", uint64_t{0}),
				params.get("retries", 0),
				at);
			return;
		}
		if (action == "disembark") {
			this->handle_disembark(
				loop,
				target,
				gstate,
				transport,
				*transport_owner,
				params.get("target", detail::position_of(*transport, at)),
				at);
			return;
		}
		if (action == "disembark_arrive") {
			this->handle_disembark_arrive(
				gstate,
				transport,
				*transport_owner,
				params.get("land_x", int{0}),
				params.get("land_y", int{0}),
				params.get("order", uint64_t{0}),
				at);
		}
	}

private:
	void finish_embark(
		const std::shared_ptr<GameState> &gstate,
		const std::shared_ptr<GameEntity> &transport,
		const std::shared_ptr<GameEntity> &passenger,
		const time::time_t &at) {
		const auto map = gstate->get_map();
		if (passenger->has_component(component_t::MOVE)) {
			system::Move::halt(passenger, gstate, at);
		}
		if (auto occ = map ? map->get_dynamic_occupancy() : nullptr) {
			occ->remove_entity(passenger->get_id());
		}
		passenger->remove_from_renderer();
		passenger->embarked_in = transport->get_id();
		if (std::ranges::find(transport->embarked_units, passenger->get_id()) == transport->embarked_units.end()) {
			transport->embarked_units.push_back(passenger->get_id());
		}
		gstate->invalidate_visibility();
		gstate->invalidate_economies();
		if (this->on_change) {
			this->on_change(at);
		}
	}

	std::optional<island_map::LandingZone> pick_embark_zone(
		const Map &map,
		GameEntity &passenger,
		GameEntity &transport,
		const time::time_t &at) const {
		const auto topo = island_map::IslandMap::for_map(map);
		const auto p_pos = detail::position_of(passenger, at);
		const auto t_pos = detail::position_of(transport, at);
		const auto p_tile = p_pos.to_tile();
		const auto t_tile = t_pos.to_tile();
		const int32_t island_id = topo->land_island_at(static_cast<int>(p_tile.ne), static_cast<int>(p_tile.se));
		const int32_t water_id = topo->water_body_at(static_cast<int>(t_tile.ne), static_cast<int>(t_tile.se));
		auto zones = topo->find_landing_zones(water_id, island_id);
		if (zones.empty()) {
			return std::nullopt;
		}
		std::ranges::sort(zones, [&](const island_map::LandingZone &a, const island_map::LandingZone &b) {
			const double da = std::hypot(a.land_tile.ne - p_pos.ne.to_double(), a.land_tile.se - p_pos.se.to_double())
			                + std::hypot(a.water_tile.ne - t_pos.ne.to_double(), a.water_tile.se - t_pos.se.to_double());
			const double db = std::hypot(b.land_tile.ne - p_pos.ne.to_double(), b.land_tile.se - p_pos.se.to_double())
			                + std::hypot(b.water_tile.ne - t_pos.ne.to_double(), b.water_tile.se - t_pos.se.to_double());
			return da < db;
		});
		const size_t limit = std::min<size_t>(zones.size(), 16);
		for (size_t i = 0; i < limit; ++i) {
			const auto &zone = zones[i];
			const auto lpath = detail::route_to_tile(map, passenger, p_pos, zone.land_tile);
			if (lpath.empty()) {
				continue;
			}
			if (zone.water_tile == t_tile or detail::tile_distance(t_pos, zone.water_tile.to_phys3_center()) <= 1.2) {
				return zone;
			}
			const auto wpath = detail::route_to_tile(map, transport, t_pos, zone.water_tile);
			if (not wpath.empty()) {
				return zone;
			}
		}
		return std::nullopt;
	}

	void handle_embark(
		openage::event::EventLoop &loop,
		const std::shared_ptr<openage::event::EventEntity> &target,
		const std::shared_ptr<GameState> &gstate,
		const std::shared_ptr<GameEntity> &transport,
		player_id_t owner,
		const std::vector<entity_id_t> &passenger_ids,
		const time::time_t &at) {
		const auto map = gstate->get_map();
		if (not map) {
			return;
		}
		std::optional<coord::tile> rendezvous_water;
		for (const auto pid : passenger_ids) {
			if (not gstate->has_game_entity(pid)) {
				continue;
			}
			auto passenger = gstate->get_game_entity(pid);
			std::string reason;
			if (not can_embark(*gstate, *passenger, *transport, at, &reason)) {
				if (not reason.empty()) {
					gstate->set_action_feedback(owner, std::move(reason), true);
				}
				continue;
			}
			detail::cancel_non_transport_orders(loop, target, gstate, passenger, at);
			++passenger->transport_order;
			const auto order = passenger->transport_order;
			const auto p_pos = detail::position_of(*passenger, at);
			const auto t_pos = detail::position_of(*transport, at);
			if (detail::tile_distance(p_pos, t_pos) <= 2.35) {
				this->finish_embark(gstate, transport, passenger, at);
				continue;
			}
			const auto zone = this->pick_embark_zone(*map, *passenger, *transport, at);
			if (not zone) {
				gstate->set_action_feedback(owner, "No reachable shoreline to board Transport Ship.", true);
				continue;
			}
			auto lroute = detail::route_to_tile(*map, *passenger, p_pos, zone->land_tile);
			time::time_t land_dur = time::time_t::zero();
			if (not lroute.empty()) {
				land_dur = system::Move::move_along_path(passenger, gstate, std::move(lroute), at);
			}
			time::time_t water_dur = time::time_t::zero();
			if (not rendezvous_water and detail::tile_distance(t_pos, zone->water_tile.to_phys3_center()) > 1.25) {
				auto wroute = detail::route_to_tile(*map, *transport, t_pos, zone->water_tile);
				if (not wroute.empty()) {
					rendezvous_water = zone->water_tile;
					++transport->transport_order;
					water_dur = system::Move::move_along_path(transport, gstate, std::move(wroute), at);
				}
			}
			const auto wait_for = std::max(land_dur, water_dur);
			loop.create_event("game.transport", target, gstate, at + wait_for, {
				{"action", std::string{"embark_arrive"}},
				{"transport_id", transport->get_id()},
				{"passenger_id", pid},
				{"order", order},
				{"retries", 0},
			});
		}
	}

	void handle_embark_arrive(
		openage::event::EventLoop &loop,
		const std::shared_ptr<openage::event::EventEntity> &target,
		const std::shared_ptr<GameState> &gstate,
		const std::shared_ptr<GameEntity> &transport,
		player_id_t owner,
		entity_id_t pid,
		uint64_t expected_order,
		int retries,
		const time::time_t &at) {
		if (not gstate->has_game_entity(pid)) {
			return;
		}
		auto passenger = gstate->get_game_entity(pid);
		if (passenger->transport_order != expected_order) {
			return;
		}
		std::string reason;
		if (not can_embark(*gstate, *passenger, *transport, at, &reason)) {
			if (not reason.empty()) {
				gstate->set_action_feedback(owner, std::move(reason), true);
			}
			return;
		}
		const auto p_pos = detail::position_of(*passenger, at);
		const auto t_pos = detail::position_of(*transport, at);
		if (detail::tile_distance(p_pos, t_pos) <= 2.65) {
			this->finish_embark(gstate, transport, passenger, at);
			return;
		}
		if (retries >= 4) {
			gstate->set_action_feedback(owner, "Unit could not reach Transport Ship.", true);
			return;
		}
		const auto map = gstate->get_map();
		time::time_t wait = time::time_t::from_double(0.5);
		if (map) {
			if (const auto zone = this->pick_embark_zone(*map, *passenger, *transport, at)) {
				auto lroute = detail::route_to_tile(*map, *passenger, p_pos, zone->land_tile);
				if (not lroute.empty()) {
					wait = std::max(wait, system::Move::move_along_path(passenger, gstate, std::move(lroute), at));
				}
			}
		}
		loop.create_event("game.transport", target, gstate, at + wait, {
			{"action", std::string{"embark_arrive"}},
			{"transport_id", transport->get_id()},
			{"passenger_id", pid},
			{"order", expected_order},
			{"retries", retries + 1},
		});
	}

	void handle_disembark(
		openage::event::EventLoop &loop,
		const std::shared_ptr<openage::event::EventEntity> &target,
		const std::shared_ptr<GameState> &gstate,
		const std::shared_ptr<GameEntity> &transport,
		player_id_t owner,
		const coord::phys3 &requested_target,
		const time::time_t &at) {
		if (transport->embarked_units.empty()) {
			gstate->set_action_feedback(owner, "Transport Ship has no embarked units.", true);
			return;
		}
		const auto map = gstate->get_map();
		if (not map) {
			return;
		}
		const auto topo = island_map::IslandMap::for_map(*map);
		const auto t_pos = detail::position_of(*transport, at);
		const auto t_tile = t_pos.to_tile();
		const auto dst_tile = requested_target.to_tile();
		const int32_t water_id = topo->water_body_at(static_cast<int>(t_tile.ne), static_cast<int>(t_tile.se));
		const int32_t target_island = topo->land_island_at(static_cast<int>(dst_tile.ne), static_cast<int>(dst_tile.se));

		std::vector<island_map::LandingZone> candidates;
		if (target_island >= 0 and water_id >= 0) {
			candidates = topo->find_landing_zones(water_id, target_island);
		}
		if (candidates.empty() and water_id >= 0) {
			for (const auto &island : topo->land_islands()) {
				auto part = topo->find_landing_zones(water_id, island.id);
				candidates.insert(candidates.end(), part.begin(), part.end());
			}
		}
		if (candidates.empty()) {
			gstate->set_action_feedback(owner, "No valid shoreline available for unloading.", true);
			return;
		}

		const double rx = requested_target.ne.to_double();
		const double ry = requested_target.se.to_double();
		std::ranges::sort(candidates, [&](const island_map::LandingZone &a, const island_map::LandingZone &b) {
			const double da = std::hypot(a.land_tile.ne + 0.5 - rx, a.land_tile.se + 0.5 - ry);
			const double db = std::hypot(b.land_tile.ne + 0.5 - rx, b.land_tile.se + 0.5 - ry);
			return da < db;
		});

		std::optional<island_map::LandingZone> chosen;
		std::vector<coord::phys3> chosen_route;
		const size_t limit = std::min<size_t>(candidates.size(), 16);
		for (size_t i = 0; i < limit; ++i) {
			const auto &cand = candidates[i];
			if (cand.water_tile == t_tile or detail::tile_distance(t_pos, cand.land_tile.to_phys3_center()) <= 2.25) {
				chosen = cand;
				break;
			}
			auto wroute = detail::route_to_tile(*map, *transport, t_pos, cand.water_tile);
			if (not wroute.empty()) {
				chosen = cand;
				chosen_route = std::move(wroute);
				break;
			}
		}
		if (not chosen) {
			gstate->set_action_feedback(owner, "Transport Ship cannot reach that shoreline.", true);
			return;
		}

		detail::cancel_non_transport_orders(loop, target, gstate, transport, at);
		++transport->transport_order;
		const auto order = transport->transport_order;
		time::time_t dur = time::time_t::zero();
		if (not chosen_route.empty()) {
			dur = system::Move::move_along_path(transport, gstate, std::move(chosen_route), at);
		}
		if (dur == time::time_t::zero()) {
			this->handle_disembark_arrive(
				gstate,
				transport,
				owner,
				static_cast<int>(chosen->land_tile.ne),
				static_cast<int>(chosen->land_tile.se),
				order,
				at);
			return;
		}
		loop.create_event("game.transport", target, gstate, at + dur, {
			{"action", std::string{"disembark_arrive"}},
			{"transport_id", transport->get_id()},
			{"land_x", static_cast<int>(chosen->land_tile.ne)},
			{"land_y", static_cast<int>(chosen->land_tile.se)},
			{"order", order},
		});
	}

	void handle_disembark_arrive(
		const std::shared_ptr<GameState> &gstate,
		const std::shared_ptr<GameEntity> &transport,
		player_id_t owner,
		int land_x,
		int land_y,
		uint64_t expected_order,
		const time::time_t &at) {
		if (transport->transport_order != expected_order or transport->embarked_units.empty()) {
			return;
		}
		const auto map = gstate->get_map();
		if (not map) {
			return;
		}
		const auto topo = island_map::IslandMap::for_map(*map);
		const auto land_nav = map->get_navigation_service(LAND_PATH_TYPE);
		const auto occ = map->get_dynamic_occupancy();

		// Collect candidate landing tiles sorted by distance from the primary beach tile.
		std::vector<coord::tile> slots;
		constexpr int radius = 5;
		for (int dy = -radius; dy <= radius; ++dy) {
			for (int dx = -radius; dx <= radius; ++dx) {
				const int nx = land_x + dx;
				const int ny = land_y + dy;
				const auto *tile = topo->tile_at(nx, ny);
				if (not tile or not tile->land_passable) {
					continue;
				}
				if (land_nav and not land_nav->grid()->is_walkable({nx, ny})) {
					continue;
				}
				slots.push_back(coord::tile{nx, ny});
			}
		}
		std::ranges::sort(slots, [&](const coord::tile &a, const coord::tile &b) {
			const auto da = (a.ne - land_x) * (a.ne - land_x) + (a.se - land_y) * (a.se - land_y);
			const auto db = (b.ne - land_x) * (b.ne - land_x) + (b.se - land_y) * (b.se - land_y);
			if (da != db) {
				return da < db;
			}
			return std::pair{a.ne, a.se} < std::pair{b.ne, b.se};
		});

		std::vector<entity_id_t> remaining;
		for (const auto pid : transport->embarked_units) {
			if (not gstate->has_game_entity(pid)) {
				continue;
			}
			auto passenger = gstate->get_game_entity(pid);
			if (passenger->is_dead()) {
				passenger->embarked_in.reset();
				continue;
			}
			const pathfinding::MoverFootprint mover{
				passenger->has_footprint() ? passenger->footprint().radius_x() : 0.3,
				passenger->has_footprint() ? passenger->footprint().radius_y() : 0.3,
			};
			bool placed = false;
			for (const auto &slot : slots) {
				const scenario::CellPosition cell{static_cast<int>(slot.ne), static_cast<int>(slot.se)};
				if (land_nav and not land_nav->is_walkable_for_mover(cell, mover)) {
					continue;
				}
				const auto pos = slot.to_phys3_center();
				const FootprintBounds b{
					pos.ne.to_double() - mover.radius_x,
					pos.se.to_double() - mover.radius_y,
					pos.ne.to_double() + mover.radius_x,
					pos.se.to_double() + mover.radius_y,
				};
				if (occ and not occ->can_occupy(pid, b)) {
					continue;
				}
				passenger->embarked_in.reset();
				if (auto pcomp = passenger->try_get_component_as<component::Position>(component_t::POSITION)) {
					pcomp->set_position(at, pos);
				}
				if (passenger->has_component(component_t::MOVE)) {
					system::Move::halt(passenger, gstate, at);
				}
				register_entity_in_dynamic_occupancy(*map, *passenger, pos.ne.to_double(), pos.se.to_double());
				if (this->factory and not passenger->has_render_entity()) {
					this->factory->attach_entity_renderer(passenger);
				}
				if (passenger->has_component(component_t::IDLE)) {
					system::Idle::idle(passenger, at);
				}
				if (auto act = passenger->try_get_component_as<component::Activity>(component_t::ACTIVITY)) {
					act->init(at);
					passenger->get_manager()->run_activity_system(at);
				}
				placed = true;
				break;
			}
			if (not placed) {
				remaining.push_back(pid);
			}
		}
		transport->embarked_units = std::move(remaining);
		gstate->invalidate_visibility();
		gstate->invalidate_economies();
		if (this->on_change) {
			this->on_change(at);
		}
		if (transport->embarked_units.empty()) {
			gstate->set_action_feedback(owner, "Units unloaded.", false);
		}
		else {
			gstate->set_action_feedback(owner, "Not enough clear shore space for all units.", true);
		}
	}

	std::shared_ptr<EntityFactory> factory;
	ChangeCallback on_change;
};

namespace tests {

/** End-to-end naval test: traversal, Dock/FishingTrap, FishingShip, naval combat, and Transport landing. */
void water_dock_fishing_and_transport() {
	auto directory = std::make_shared<util::fslike::Directory>(config::buildsystem_sourcefile_dir);
	const auto root = directory->root();
	auto sim = std::make_shared<GameSimulation>(
		root,
		std::make_shared<cvar::CVarManager>(root),
		std::make_shared<time::TimeLoop>());
	sim->set_modpacks({"de2_base"});
	sim->initialize();

	const auto loop = sim->get_event_loop();
	const auto factory = sim->get_entity_factory();
	const auto game = sim->get_game();
	const auto state = game->get_state();
	const auto commander = sim->get_commander();

	// Player 0 is created by GameSimulation::initialize(); add player 1 and Gaia (2).
	auto p0 = state->get_player(0);
	auto p1 = factory->add_player(loop, state, "", 1);
	auto p2 = factory->add_player(loop, state, "", 2);
	p2->is_gaia = true;
	state->add_player(p1);
	state->add_player(p2);
	state->set_player_name(0, "Player 1");
	state->set_player_name(1, "Player 2");
	state->set_player_name(2, "Gaia");
	state->set_stance(0, 1, DiplomaticStance::Enemy, true);
	state->set_stance(0, 2, DiplomaticStance::Neutral, true);
	state->set_stance(1, 2, DiplomaticStance::Neutral, true);
	p0->add_resource("de2_base.data.util.resource.types.Wood", 2000);
	p0->add_resource("de2_base.data.util.resource.types.Food", 2000);
	p0->add_resource("de2_base.data.util.resource.types.Gold", 2000);
	p0->add_resource("de2_base.data.util.resource.types.Stone", 500);
	p1->add_resource("de2_base.data.util.resource.types.Wood", 2000);
	p1->add_resource("de2_base.data.util.resource.types.Gold", 2000);

	// Construct a 24x16 island map:
	//   West island: x in [1..7], y in [2..13]
	//   Ocean channel: x in [8..15]
	//   East island: x in [16..22], y in [2..13]
	//   Shallows bridge at y=14, x in [7..9] extending from West island into water
	constexpr size_t W = 24;
	constexpr size_t H = 16;
	std::vector<nyan::fqon_t> tiles(W * H, "de2_base.data.terrain.water.water.Water");
	for (size_t y = 2; y <= 13; ++y) {
		for (size_t x = 1; x <= 7; ++x) {
			tiles[y * W + x] = "de2_base.data.terrain.grass.grass.Grass";
		}
		for (size_t x = 16; x <= 22; ++x) {
			tiles[y * W + x] = "de2_base.data.terrain.grass.grass.Grass";
		}
	}
	tiles[14 * W + 6] = "de2_base.data.terrain.shallows.shallows.Shallows";
	tiles[14 * W + 7] = "de2_base.data.terrain.shallows.shallows.Shallows";
	tiles[13 * W + 6] = "de2_base.data.terrain.shallows.shallows.Shallows";

	TerrainFactory tf;
	std::vector<std::shared_ptr<TerrainChunk>> chunks;
	for (size_t cx = 0; cx < W; cx += 16) {
		const size_t cw = std::min<size_t>(16, W - cx);
		std::vector<nyan::fqon_t> sub(cw * H);
		std::vector<uint8_t> elev(cw * H, 0);
		for (size_t y = 0; y < H; ++y) {
			for (size_t x = 0; x < cw; ++x) {
				sub[y * cw + x] = tiles[y * W + cx + x];
			}
		}
		chunks.push_back(tf.add_chunk_with_tiles(
			state, util::Vector2s{cw, H}, coord::tile_delta{static_cast<coord::tile_t>(cx), 0}, sub, elev));
	}
	auto terrain = tf.add_terrain(util::Vector2s{W, H}, std::move(chunks));
	auto map = std::make_shared<Map>(state, terrain);
	auto static_occ = std::make_shared<scenario::StaticOccupancyGrid>(0, 0, static_cast<int>(W), static_cast<int>(H));
	map->set_terrain_navigation(static_occ, std::vector<FootprintBounds>{});
	state->set_map(map);

	const auto topo = island_map::IslandMap::for_map(*map);
	TESTEQUALS(topo->is_island_map(16), true);

	auto at = time::time_t::zero();
	auto spawn = [&](player_id_t owner, const nyan::fqon_t &fqon, double x, double y) {
		auto entity = factory->add_game_entity(loop, state, owner, fqon, false);
		entity->try_get_component_as<component::Position>(component_t::POSITION)->set_position(at, coord::phys3{x, y, 0.0});
		entity->try_get_component_as<component::Ownership>(component_t::OWNERSHIP)->set_owner(at, owner);
		state->add_game_entity(entity);
		register_entity_in_dynamic_occupancy(*map, *entity, x, y);
		return entity;
	};

	auto villager = spawn(0, "de2_base.data.game_entity.generic.villager.villager.Villager", 4.5, 8.5);
	auto militia = spawn(0, "de2_base.data.game_entity.generic.militia.militia.Militia", 5.5, 7.5);
	auto transport = spawn(0, "de2_base.data.game_entity.generic.transport_ship.transport_ship.TransportShip", 11.5, 5.5);
	auto tc = spawn(0, "de2_base.data.game_entity.generic.town_center.town_center.TownCenter", 3.5, 3.5);
	if (auto tc_build = tc->try_get_component_as<component::Build>(component_t::BUILD)) {
		tc_build->set_progress(100);
	}
	// Research Feudal Age so Dock ships (Galley/TradeCog/etc.) are available.
	p0->record_research("de2_base.data.tech.generic.feudal_age.feudal_age.FeudalAge");

	// 1. Traversal checks: land unit cannot cross ocean to East island; ship cannot sail inland; both enter shallows.
	const auto land_fail = system::Move::move_default(militia, state, coord::tile{18, 5}.to_phys3_center(), at, false);
	TESTEQUALS(land_fail == time::time_t::zero(), true);
	const auto water_fail = system::Move::move_default(transport, state, coord::tile{3, 8}.to_phys3_center(), at, false);
	TESTEQUALS(water_fail == time::time_t::zero(), true);
	const auto land_shallow = system::Move::move_default(militia, state, coord::tile{7, 14}.to_phys3_center(), at, false);
	TESTEQUALS(land_shallow > time::time_t::zero(), true);
	system::Move::halt(militia, state, at);

	// 2. Dock placement rules: inland rejected, deep open sea rejected, shoreline accepted.
	auto dock_probe = factory->add_game_entity(loop, state, 0, DOCK_FQON, false);
	TESTEQUALS(is_dock_placement_valid(*map, *dock_probe, coord::phys3{3.5, 8.5, 0.0}), false);
	TESTEQUALS(is_dock_placement_valid(*map, *dock_probe, coord::phys3{12.5, 8.5, 0.0}), false);
	TESTEQUALS(is_dock_placement_valid(*map, *dock_probe, coord::phys3{9.5, 9.5, 0.0}), true);

	// Villager has Dock option in action_options; build a completed Dock on coast at (9.5, 9.5).
	const bool villager_has_dock = std::ranges::any_of(villager->action_options, [](const ActionOption &opt) {
		return opt.subject == DOCK_FQON;
	});
	TESTEQUALS(villager_has_dock, true);
	auto dock = spawn(0, DOCK_FQON, 9.5, 9.5);
	if (auto db = dock->try_get_component_as<component::Build>(component_t::BUILD)) {
		db->set_progress(100);
	}
	// Train a FishingShip from the Dock!
	const auto fish_opt = std::ranges::find(dock->action_options, FISHING_SHIP_FQON, &ActionOption::subject);
	TESTEQUALS(fish_opt != dock->action_options.end(), true);
	loop->create_event("game.economy_action", commander, state, at, {
		{"actor", dock->get_id()},
		{"option", fish_opt->id},
		{"issuer", player_id_t{0}},
	});
	at += time::time_t::from_double(45.0);
	loop->reach_time(at, state);

	std::shared_ptr<GameEntity> fishing_ship;
	for (const auto &[id, e] : state->get_game_entities()) {
		if (e->is_fishing_ship and not e->is_dead()) {
			fishing_ship = e;
			break;
		}
	}
	TESTEQUALS(static_cast<bool>(fishing_ship), true);
	const auto fs_tile = fishing_ship->try_get_component_as<component::Position>(component_t::POSITION)
	                         ->get_positions().get(at).to_tile();
	TESTEQUALS(topo->tile_at(static_cast<int>(fs_tile.ne), static_cast<int>(fs_tile.se))->water_passable, true);

	// 3. Shorefish gathered by Villager; OceanFish + FishingTrap gathered by FishingShip (plus Gillnets +25%).
	auto shore_fish = spawn(2, "de2_base.data.game_entity.generic.shore_fish.shore_fish.Shorefish", 8.5, 3.5);
	auto ocean_fish = spawn(2, "de2_base.data.game_entity.generic.ocean_fish.ocean_fish.OceanFish", 12.5, 4.5);
	const int64_t food_before = p0->get_resource("de2_base.data.util.resource.types.Food");
	loop->create_event("game.gather", commander, state, at, {
		{"worker_id", villager->get_id()},
		{"resource_id", shore_fish->get_id()},
	});
	at += time::time_t::from_double(45.0);
	loop->reach_time(at, state);
	TESTEQUALS(p0->get_resource("de2_base.data.util.resource.types.Food") > food_before, true);

	const int64_t food_before_ship = p0->get_resource("de2_base.data.util.resource.types.Food");
	loop->create_event("game.gather", commander, state, at, {
		{"worker_id", fishing_ship->get_id()},
		{"resource_id", ocean_fish->get_id()},
	});
	at += time::time_t::from_double(65.0);
	loop->reach_time(at, state);
	TESTEQUALS(p0->get_resource("de2_base.data.util.resource.types.Food") > food_before_ship, true);

	// FishingTrap buildable on water, rejected on land.
	auto trap_probe = factory->add_game_entity(loop, state, 0, FISHING_TRAP_FQON, false);
	TESTEQUALS(is_fishing_trap_placement_valid(*map, *trap_probe, coord::phys3{3.5, 8.5, 0.0}), false);
	TESTEQUALS(is_fishing_trap_placement_valid(*map, *trap_probe, coord::phys3{13.5, 7.5, 0.0}), true);

	// 4. Naval combat: Galley projectile uses armor-class damage; DemolitionRaft splash + self-destruct.
	auto galley = spawn(0, "de2_base.data.game_entity.generic.galley.galley.Galley", 11.5, 9.5);
	auto galley_atk = galley->try_get_component_as<component::Attack>(component_t::ATTACK);
	TESTEQUALS(static_cast<bool>(galley_atk), true);
	TESTEQUALS(galley_atk->get_damage() < 200, true);

	auto enemy_galley1 = spawn(1, "de2_base.data.game_entity.generic.galley.galley.Galley", 12.5, 11.5);
	auto enemy_galley2 = spawn(1, "de2_base.data.game_entity.generic.galley.galley.Galley", 13.5, 11.5);
	const auto e2_max_hp = enemy_galley2->try_get_component_as<component::Live>(component_t::LIVE)
	                           ->get_attribute_max("de2_base.data.util.attribute.types.Health").value();
	auto demo = spawn(0, "de2_base.data.game_entity.generic.demolition_raft.demolition_raft.DemolitionRaft", 12.5, 10.5);
	loop->create_event("game.send_command", commander, state, at, {
		{"type", component::command::command_t::ATTACK},
		{"entity_ids", std::vector<entity_id_t>{demo->get_id()}},
		{"target_id", enemy_galley1->get_id()},
		{"issuer", player_id_t{0}},
	});
	at += time::time_t::from_double(5.0);
	loop->reach_time(at, state);
	TESTEQUALS(demo->is_dead(), true);
	const auto e2_hp = enemy_galley2->try_get_component_as<component::Live>(component_t::LIVE)
	                       ->get_attribute_value(at, "de2_base.data.util.attribute.types.Health").value();
	TESTEQUALS(e2_hp < e2_max_hp, true);

	// 5. Transport Ship capacity progression (5 -> 10 -> 20), embark, sea crossing, disembark, sink cargo death.
	TESTEQUALS(transport->effective_transport_capacity(p0.get()), static_cast<int64_t>(5));
	p0->record_research(CAREENING_TECH);
	TESTEQUALS(transport->effective_transport_capacity(p0.get()), static_cast<int64_t>(10));
	p0->record_research(DRY_DOCK_TECH);
	TESTEQUALS(transport->effective_transport_capacity(p0.get()), static_cast<int64_t>(20));

	auto soldier1 = spawn(0, "de2_base.data.game_entity.generic.militia.militia.Militia", 6.5, 5.5);
	auto soldier2 = spawn(0, "de2_base.data.game_entity.generic.militia.militia.Militia", 6.5, 6.5);
	loop->create_event("game.transport", commander, state, at, {
		{"action", std::string{"embark"}},
		{"transport_id", transport->get_id()},
		{"passenger_ids", std::vector<entity_id_t>{soldier1->get_id(), soldier2->get_id()}},
		{"issuer", player_id_t{0}},
	});
	at += time::time_t::from_double(20.0);
	loop->reach_time(at, state);
	TESTEQUALS(soldier1->is_embarked(), true);
	TESTEQUALS(soldier2->is_embarked(), true);
	TESTEQUALS(transport->embarked_units.size(), static_cast<size_t>(2));

	// Disembark onto East island at (16.5, 5.5).
	loop->create_event("game.transport", commander, state, at, {
		{"action", std::string{"disembark"}},
		{"transport_id", transport->get_id()},
		{"target", coord::phys3{16.5, 5.5, 0.0}},
		{"issuer", player_id_t{0}},
	});
	at += time::time_t::from_double(25.0);
	loop->reach_time(at, state);
	TESTEQUALS(soldier1->is_embarked(), false);
	TESTEQUALS(soldier2->is_embarked(), false);
	TESTEQUALS(transport->embarked_units.empty(), true);
	const auto s1_tile = soldier1->try_get_component_as<component::Position>(component_t::POSITION)
	                         ->get_positions().get(at).to_tile();
	TESTEQUALS(s1_tile.ne >= 16, true);

	// Re-embark soldier1 and sink the transport: embarked soldier must die with the ship.
	loop->create_event("game.transport", commander, state, at, {
		{"action", std::string{"embark"}},
		{"transport_id", transport->get_id()},
		{"passenger_id", soldier1->get_id()},
		{"issuer", player_id_t{0}},
	});
	at += time::time_t::from_double(15.0);
	loop->reach_time(at, state);
	TESTEQUALS(soldier1->is_embarked(), true);
	loop->create_event("game.death", commander, state, at, {
		{"target_id", transport->get_id()},
		{"killer", player_id_t{1}},
	});
	at += time::time_t::from_double(2.0);
	loop->reach_time(at, state);
	TESTEQUALS(transport->is_dead(), true);
	TESTEQUALS(soldier1->is_dead(), true);
}

} // namespace tests

} // namespace openage::gamestate::naval
