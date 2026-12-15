// Copyright 2026+ the openage authors. See copying.md for legal info.

module;

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "config.h"
#include "coord/phys.h"
#include "coord/tile.h"
#include "cvar/cvar.h"
#include "event/event_loop.h"
#include "event/eventhandler.h"
#include "gamestate/component/api/attack.h"
#include "gamestate/component/api/build.h"
#include "gamestate/component/api/footprint.h"
#include "gamestate/component/api/gather.h"
#include "gamestate/component/api/live.h"
#include "gamestate/component/api/move.h"
#include "gamestate/component/internal/activity.h"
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
#include "log/log.h"
#include "pathfinding/navigation_service.h"
#include "pathfinding/work_approach.h"
#include "scenario/dynamic_occupancy.h"
#include "scenario/static_occupancy_grid.h"
#include "testing/testing.h"
#include "time/time.h"
#include "time/time_loop.h"
#include "util/fslike/directory.h"

export module openage.gamestate.relic;

import nyan;

export namespace openage::gamestate::relic {

inline const nyan::fqon_t RELIC_FQON =
	"de2_base.data.game_entity.generic.relic.relic.Relic";
inline const nyan::fqon_t GOLD_FQON =
	"de2_base.data.util.resource.types.Gold";
inline constexpr int64_t MONASTERY_RELIC_CAPACITY = 10;
inline constexpr double RELIC_GOLD_INTERVAL_SECONDS = 2.0;

using component::component_t;
using component::FootprintBounds;
using ChangeCallback = std::function<void(time::time_t)>;

namespace detail {

std::optional<player_id_t> owner_of(GameEntity &entity, const time::time_t &at) {
	const auto owner = entity.try_get_component_as<component::Ownership>(component_t::OWNERSHIP);
	return owner ? std::make_optional(owner->get_owners().get(at)) : std::nullopt;
}

coord::phys3 position_of(GameEntity &entity, const time::time_t &at) {
	return entity.try_get_component_as<component::Position>(component_t::POSITION)->get_positions().get(at);
}

bool is_completed_monastery(GameEntity &entity) {
	if (entity.is_dead() or not entity.is_monastery()) {
		return false;
	}
	const auto build = entity.try_get_component_as<component::Build>(component_t::BUILD);
	return not build or not build->is_under_construction();
}

player_id_t gaia_player_id(const GameState &state) {
	for (const auto &[pid, player] : state.get_players()) {
		if (player and player->is_gaia) {
			return pid;
		}
	}
	if (state.get_players().contains(2)) {
		return 2;
	}
	return 0;
}

void cancel_competing_orders(
	openage::event::EventLoop &loop,
	const std::shared_ptr<openage::event::EventEntity> &target,
	const std::shared_ptr<GameState> &gstate,
	const std::shared_ptr<GameEntity> &monk,
	const time::time_t &at) {
	++monk->heal_order;
	++monk->construction_order;
	++monk->repair_order;
	++monk->transport_order;
	if (monk->building_site != 0) {
		loop.create_event("game.construction", target, gstate, at, {
			{"entity_id", monk->building_site},
			{"worker", monk->get_id()},
			{"depart", true},
		});
		monk->building_site = 0;
	}
	if (auto gather = monk->try_get_component_as<component::Gather>(component_t::GATHER)) {
		gather->cancel_order();
	}
	if (auto attack = monk->try_get_component_as<component::Attack>(component_t::ATTACK)) {
		attack->stop_attack();
	}
}

bool within_relic_reach(const GameEntity &monk, const coord::phys3 &monk_pos,
                        const GameEntity &target, const coord::phys3 &target_pos) {
	if (pathfinding::is_within_work_reach(monk, monk_pos, target, target_pos, true)) {
		return true;
	}
	const double dist = std::hypot((monk_pos.ne - target_pos.ne).to_double(),
	                               (monk_pos.se - target_pos.se).to_double());
	return dist <= 1.85;
}

std::vector<coord::phys3> route_to_entity(const Map &map,
                                          GameEntity &monk,
                                          const coord::phys3 &from,
                                          const GameEntity &target,
                                          const coord::phys3 &target_pos) {
	auto route = pathfinding::plan_work_route(map, monk, from, target, target_pos, true);
	if (not route.empty()) {
		return route;
	}
	return pathfinding::plan_work_route(map, monk, from, target, target_pos, false);
}

std::shared_ptr<GameEntity> find_nearest_monastery(const GameState &state,
                                                   player_id_t owner,
                                                   const coord::phys3 &from,
                                                   const time::time_t &at) {
	std::shared_ptr<GameEntity> best;
	double best_dist = std::numeric_limits<double>::max();
	for (const auto &[id, entity] : state.get_game_entities()) {
		(void)id;
		if (not is_completed_monastery(*entity)) {
			continue;
		}
		if (owner_of(*entity, at) != owner) {
			continue;
		}
		if (entity->garrisoned_relics >= MONASTERY_RELIC_CAPACITY) {
			continue;
		}
		const auto pos = position_of(*entity, at);
		const double dist = std::hypot((pos.ne - from.ne).to_double(),
		                               (pos.se - from.se).to_double());
		if (dist < best_dist or (dist == best_dist and best and entity->get_id() < best->get_id())) {
			best_dist = dist;
			best = entity;
		}
	}
	return best;
}

} // namespace detail

int64_t player_garrisoned_relics(const GameState &state, player_id_t owner, const time::time_t &at) {
	int64_t total = 0;
	for (const auto &[id, entity] : state.get_game_entities()) {
		(void)id;
		if (detail::is_completed_monastery(*entity) and detail::owner_of(*entity, at) == owner) {
			total += entity->garrisoned_relics;
		}
	}
	return total;
}

void schedule_monastery_income(openage::event::EventLoop &loop,
                               const std::shared_ptr<openage::event::EventEntity> &target,
                               const std::shared_ptr<GameState> &gstate,
                               const std::shared_ptr<GameEntity> &monastery,
                               const time::time_t &at) {
	if (not monastery or monastery->is_dead() or monastery->garrisoned_relics <= 0) {
		return;
	}
	++monastery->relic_income_token;
	loop.create_event("game.relic_income", target, gstate,
	                  at + time::time_t::from_double(RELIC_GOLD_INTERVAL_SECONDS), {
		{"monastery_id", monastery->get_id()},
		{"token", monastery->relic_income_token},
	});
}

std::shared_ptr<GameEntity> spawn_dropped_relic(openage::event::EventLoop &loop,
                                                const std::shared_ptr<GameState> &gstate,
                                                const std::shared_ptr<EntityFactory> &factory,
                                                const coord::phys3 &near_pos,
                                                const time::time_t &at) {
	if (not gstate or not factory) {
		return nullptr;
	}
	const auto map = gstate->get_map();
	if (not map) {
		return nullptr;
	}
	const player_id_t gaia = detail::gaia_player_id(*gstate);
	auto relic = factory->add_game_entity(gstate->get_event_loop(), gstate, gaia, RELIC_FQON, false);
	relic->genie_id = 285;

	const auto origin = near_pos.to_tile();
	const auto &map_size = map->get_size();
	const auto nav = map->get_navigation_service(
		"de2_base.data.util.path_type.types.Land");
	const auto occ = map->get_dynamic_occupancy();

	coord::phys3 drop_pos = near_pos;
	bool found = false;
	for (int radius = 0; radius <= 5 and not found; ++radius) {
		for (int dy = -radius; dy <= radius and not found; ++dy) {
			for (int dx = -radius; dx <= radius and not found; ++dx) {
				if (std::max(std::abs(dx), std::abs(dy)) != radius) {
					continue;
				}
				const int tx = static_cast<int>(origin.ne) + dx;
				const int ty = static_cast<int>(origin.se) + dy;
				if (tx < 0 or ty < 0
				    or tx >= static_cast<int>(map_size[0])
				    or ty >= static_cast<int>(map_size[1])) {
					continue;
				}
				if (nav and not nav->grid()->is_walkable({tx, ty})) {
					continue;
				}
				const auto candidate = coord::tile{tx, ty}.to_phys3_center();
				auto fp = relic->has_footprint() ? relic->footprint() : component::Footprint{};
				fp.set_center(candidate.ne.to_double(), candidate.se.to_double());
				if (occ and not occ->can_occupy(relic->get_id(), fp.bounds())) {
					continue;
				}
				drop_pos = candidate;
				found = true;
			}
		}
	}

	if (auto pos_comp = relic->try_get_component_as<component::Position>(component_t::POSITION)) {
		pos_comp->set_position(at, drop_pos);
	}
	if (auto own_comp = relic->try_get_component_as<component::Ownership>(component_t::OWNERSHIP)) {
		own_comp->set_owner(at, gaia);
	}
	if (relic->has_footprint()) {
		auto fp = relic->footprint();
		fp.set_is_static(true);
		fp.set_center(drop_pos.ne.to_double(), drop_pos.se.to_double());
		relic->set_footprint(fp);
		if (fp.blocks_pathfinding()) {
			map->add_static_obstacle(relic->get_id(), fp.bounds());
		}
	}
	gstate->add_game_entity(relic);
	register_entity_in_dynamic_occupancy(*map, *relic, drop_pos.ne.to_double(), drop_pos.se.to_double());
	if (auto act = relic->try_get_component_as<component::Activity>(component_t::ACTIVITY)) {
		act->init(at);
	}
	factory->attach_entity_renderer(relic);
	relic->get_manager()->run_activity_system(at);
	gstate->invalidate_visibility();
	return relic;
}

void drop_relics_on_death(openage::event::EventLoop &loop,
                          const std::shared_ptr<GameState> &gstate,
                          const std::shared_ptr<EntityFactory> &factory,
                          GameEntity &entity,
                          const time::time_t &at) {
	if (not entity.carrying_relic and entity.garrisoned_relics <= 0) {
		return;
	}
	const auto pos = detail::position_of(entity, at);
	if (entity.carrying_relic) {
		entity.carrying_relic = false;
		++entity.relic_order;
		spawn_dropped_relic(loop, gstate, factory, pos, at);
	}
	if (entity.garrisoned_relics > 0) {
		const int64_t count = entity.garrisoned_relics;
		entity.garrisoned_relics = 0;
		++entity.relic_income_token;
		for (int64_t i = 0; i < count; ++i) {
			spawn_dropped_relic(loop, gstate, factory, pos, at);
		}
	}
}

class RelicHandler final : public openage::event::OnceEventHandler {
public:
	RelicHandler(std::shared_ptr<EntityFactory> factory, ChangeCallback on_change = {}) :
		OnceEventHandler{"game.relic"},
		factory{std::move(factory)},
		on_change{std::move(on_change)} {}

	void setup_event(const std::shared_ptr<openage::event::Event> &,
	                 const std::shared_ptr<openage::event::State> &) override {}

	void invoke(openage::event::EventLoop &loop,
	            const std::shared_ptr<openage::event::EventEntity> &target,
	            const std::shared_ptr<openage::event::State> &state,
	            const time::time_t &at,
	            const param_map &params) override {
		auto gstate = std::dynamic_pointer_cast<GameState>(state);
		if (not gstate) {
			return;
		}
		const auto action = params.get("action", std::string{});
		const auto monk_id = params.get("monk_id", entity_id_t{0});
		const auto target_id = params.get("target_id", entity_id_t{0});
		const bool has_issuer = params.check_type<player_id_t>("issuer");
		const auto issuer = params.get("issuer", player_id_t{});

		if (action == "ungarrison") {
			this->handle_ungarrison(loop, gstate, target_id, has_issuer, issuer, at);
			return;
		}
		if (not gstate->has_game_entity(monk_id)) {
			return;
		}
		auto monk = gstate->get_game_entity(monk_id);
		if (monk->is_dead() or monk->is_embarked() or not monk->is_monk()) {
			return;
		}
		const auto monk_owner = detail::owner_of(*monk, at);
		if (not monk_owner or (has_issuer and *monk_owner != issuer)) {
			return;
		}

		if (action == "pickup") {
			this->handle_pickup(loop, target, gstate, monk, *monk_owner, target_id, at);
		}
		else if (action == "pickup_arrive") {
			this->handle_pickup_arrive(
				loop, target, gstate, monk, *monk_owner, target_id,
				params.get("order", uint64_t{0}), params.get("retries", int{0}), at);
		}
		else if (action == "deposit") {
			this->handle_deposit(loop, target, gstate, monk, *monk_owner, target_id, at);
		}
		else if (action == "deposit_arrive") {
			this->handle_deposit_arrive(
				loop, target, gstate, monk, *monk_owner, target_id,
				params.get("order", uint64_t{0}), params.get("retries", int{0}), at);
		}
		else if (action == "drop") {
			this->handle_drop(loop, gstate, monk, *monk_owner, at);
		}
	}

	time::time_t predict_invoke_time(const std::shared_ptr<openage::event::EventEntity> &,
	                                 const std::shared_ptr<openage::event::State> &,
	                                 const time::time_t &at) override {
		return at;
	}

private:
	void complete_pickup(openage::event::EventLoop &loop,
	                     const std::shared_ptr<openage::event::EventEntity> &target,
	                     const std::shared_ptr<GameState> &gstate,
	                     const std::shared_ptr<GameEntity> &monk,
	                     player_id_t owner,
	                     const std::shared_ptr<GameEntity> &relic,
	                     const time::time_t &at) {
		if (monk->has_component(component_t::MOVE)) {
			system::Move::halt(monk, gstate, at);
		}
		const auto relic_id = relic->get_id();
		if (not relic->mark_dead()) {
			return;
		}
		if (const auto map = gstate->get_map()) {
			map->remove_static_obstacle(relic_id);
			if (const auto occ = map->get_dynamic_occupancy()) {
				occ->remove_entity(relic_id);
			}
		}
		loop.create_event("game.removal", target, gstate, at, {{"target_id", relic_id}});

		monk->carrying_relic = true;
		const auto monk_pos = detail::position_of(*monk, at);
		if (monk->has_component(component_t::IDLE)) {
			system::Idle::idle(monk, at);
		}
		gstate->invalidate_visibility();
		gstate->set_action_feedback(owner, "Monk picked up Relic.", false);
		if (this->on_change) {
			this->on_change(at);
		}

		if (const auto monastery = detail::find_nearest_monastery(*gstate, owner, monk_pos, at)) {
			this->handle_deposit(loop, target, gstate, monk, owner, monastery->get_id(), at);
		}
	}

	void handle_pickup(openage::event::EventLoop &loop,
	                   const std::shared_ptr<openage::event::EventEntity> &target,
	                   const std::shared_ptr<GameState> &gstate,
	                   const std::shared_ptr<GameEntity> &monk,
	                   player_id_t owner,
	                   entity_id_t relic_id,
	                   const time::time_t &at) {
		if (monk->carrying_relic) {
			gstate->set_action_feedback(owner, "Monk is already carrying a Relic.", true);
			return;
		}
		if (not gstate->has_game_entity(relic_id)) {
			return;
		}
		auto relic = gstate->get_game_entity(relic_id);
		if (relic->is_dead() or not relic->is_relic()) {
			return;
		}

		detail::cancel_competing_orders(loop, target, gstate, monk, at);
		++monk->relic_order;
		const auto order = monk->relic_order;

		const auto monk_pos = detail::position_of(*monk, at);
		const auto relic_pos = detail::position_of(*relic, at);
		if (detail::within_relic_reach(*monk, monk_pos, *relic, relic_pos)) {
			this->complete_pickup(loop, target, gstate, monk, owner, relic, at);
			return;
		}

		const auto map = gstate->get_map();
		time::time_t wait = time::time_t::zero();
		if (map and monk->has_component(component_t::MOVE)) {
			auto route = detail::route_to_entity(*map, *monk, monk_pos, *relic, relic_pos);
			if (not route.empty()) {
				wait = system::Move::move_along_path(monk, gstate, std::move(route), at);
			}
			else {
				wait = system::Move::move_default(monk, gstate, relic_pos, at);
			}
		}
		if (wait <= time::time_t::zero()) {
			gstate->set_action_feedback(owner, "Monk cannot reach that Relic.", true);
			return;
		}
		loop.create_event("game.relic", target, gstate, at + wait, {
			{"action", std::string{"pickup_arrive"}},
			{"monk_id", monk->get_id()},
			{"target_id", relic_id},
			{"order", order},
			{"retries", 0},
		});
	}

	void handle_pickup_arrive(openage::event::EventLoop &loop,
	                          const std::shared_ptr<openage::event::EventEntity> &target,
	                          const std::shared_ptr<GameState> &gstate,
	                          const std::shared_ptr<GameEntity> &monk,
	                          player_id_t owner,
	                          entity_id_t relic_id,
	                          uint64_t expected_order,
	                          int retries,
	                          const time::time_t &at) {
		if (monk->relic_order != expected_order or monk->carrying_relic) {
			return;
		}
		if (not gstate->has_game_entity(relic_id)) {
			return;
		}
		auto relic = gstate->get_game_entity(relic_id);
		if (relic->is_dead() or not relic->is_relic()) {
			return;
		}
		const auto monk_pos = detail::position_of(*monk, at);
		const auto relic_pos = detail::position_of(*relic, at);
		if (detail::within_relic_reach(*monk, monk_pos, *relic, relic_pos)) {
			this->complete_pickup(loop, target, gstate, monk, owner, relic, at);
			return;
		}
		if (retries >= 6) {
			return;
		}
		const auto map = gstate->get_map();
		time::time_t wait = time::time_t::from_double(0.5);
		if (map and monk->has_component(component_t::MOVE)) {
			auto route = detail::route_to_entity(*map, *monk, monk_pos, *relic, relic_pos);
			if (not route.empty()) {
				wait = std::max(wait, system::Move::move_along_path(monk, gstate, std::move(route), at));
			}
		}
		loop.create_event("game.relic", target, gstate, at + wait, {
			{"action", std::string{"pickup_arrive"}},
			{"monk_id", monk->get_id()},
			{"target_id", relic_id},
			{"order", expected_order},
			{"retries", retries + 1},
		});
	}

	void complete_deposit(openage::event::EventLoop &loop,
	                      const std::shared_ptr<openage::event::EventEntity> &target,
	                      const std::shared_ptr<GameState> &gstate,
	                      const std::shared_ptr<GameEntity> &monk,
	                      player_id_t owner,
	                      const std::shared_ptr<GameEntity> &monastery,
	                      const time::time_t &at) {
		if (monastery->garrisoned_relics >= MONASTERY_RELIC_CAPACITY) {
			gstate->set_action_feedback(owner, "Monastery Relic capacity is full.", true);
			return;
		}
		if (monk->has_component(component_t::MOVE)) {
			system::Move::halt(monk, gstate, at);
		}
		monk->carrying_relic = false;
		++monastery->garrisoned_relics;
		if (monastery->garrisoned_relics == 1 or monastery->relic_income_token == 0) {
			schedule_monastery_income(loop, target, gstate, monastery, at);
		}
		if (monk->has_component(component_t::IDLE)) {
			system::Idle::idle(monk, at);
		}
		gstate->invalidate_economies();
		gstate->set_action_feedback(owner, "Relic garrisoned in Monastery.", false);
		if (this->on_change) {
			this->on_change(at);
		}
	}

	void handle_deposit(openage::event::EventLoop &loop,
	                    const std::shared_ptr<openage::event::EventEntity> &target,
	                    const std::shared_ptr<GameState> &gstate,
	                    const std::shared_ptr<GameEntity> &monk,
	                    player_id_t owner,
	                    entity_id_t monastery_id,
	                    const time::time_t &at) {
		if (not monk->carrying_relic) {
			return;
		}
		if (not gstate->has_game_entity(monastery_id)) {
			return;
		}
		auto monastery = gstate->get_game_entity(monastery_id);
		if (not detail::is_completed_monastery(*monastery) or detail::owner_of(*monastery, at) != owner) {
			return;
		}
		if (monastery->garrisoned_relics >= MONASTERY_RELIC_CAPACITY) {
			gstate->set_action_feedback(owner, "Monastery Relic capacity is full.", true);
			return;
		}

		detail::cancel_competing_orders(loop, target, gstate, monk, at);
		++monk->relic_order;
		const auto order = monk->relic_order;

		const auto monk_pos = detail::position_of(*monk, at);
		const auto mon_pos = detail::position_of(*monastery, at);
		if (detail::within_relic_reach(*monk, monk_pos, *monastery, mon_pos)) {
			this->complete_deposit(loop, target, gstate, monk, owner, monastery, at);
			return;
		}

		const auto map = gstate->get_map();
		time::time_t wait = time::time_t::zero();
		if (map and monk->has_component(component_t::MOVE)) {
			auto route = detail::route_to_entity(*map, *monk, monk_pos, *monastery, mon_pos);
			if (not route.empty()) {
				wait = system::Move::move_along_path(monk, gstate, std::move(route), at);
			}
			else {
				wait = system::Move::move_default(monk, gstate, mon_pos, at);
			}
		}
		if (wait <= time::time_t::zero()) {
			gstate->set_action_feedback(owner, "Monk cannot reach that Monastery.", true);
			return;
		}
		loop.create_event("game.relic", target, gstate, at + wait, {
			{"action", std::string{"deposit_arrive"}},
			{"monk_id", monk->get_id()},
			{"target_id", monastery_id},
			{"order", order},
			{"retries", 0},
		});
	}

	void handle_deposit_arrive(openage::event::EventLoop &loop,
	                           const std::shared_ptr<openage::event::EventEntity> &target,
	                           const std::shared_ptr<GameState> &gstate,
	                           const std::shared_ptr<GameEntity> &monk,
	                           player_id_t owner,
	                           entity_id_t monastery_id,
	                           uint64_t expected_order,
	                           int retries,
	                           const time::time_t &at) {
		if (monk->relic_order != expected_order or not monk->carrying_relic) {
			return;
		}
		if (not gstate->has_game_entity(monastery_id)) {
			return;
		}
		auto monastery = gstate->get_game_entity(monastery_id);
		if (not detail::is_completed_monastery(*monastery) or detail::owner_of(*monastery, at) != owner) {
			return;
		}
		const auto monk_pos = detail::position_of(*monk, at);
		const auto mon_pos = detail::position_of(*monastery, at);
		if (detail::within_relic_reach(*monk, monk_pos, *monastery, mon_pos)) {
			this->complete_deposit(loop, target, gstate, monk, owner, monastery, at);
			return;
		}
		if (retries >= 6) {
			return;
		}
		const auto map = gstate->get_map();
		time::time_t wait = time::time_t::from_double(0.5);
		if (map and monk->has_component(component_t::MOVE)) {
			auto route = detail::route_to_entity(*map, *monk, monk_pos, *monastery, mon_pos);
			if (not route.empty()) {
				wait = std::max(wait, system::Move::move_along_path(monk, gstate, std::move(route), at));
			}
		}
		loop.create_event("game.relic", target, gstate, at + wait, {
			{"action", std::string{"deposit_arrive"}},
			{"monk_id", monk->get_id()},
			{"target_id", monastery_id},
			{"order", expected_order},
			{"retries", retries + 1},
		});
	}

	void handle_drop(openage::event::EventLoop &loop,
	                 const std::shared_ptr<GameState> &gstate,
	                 const std::shared_ptr<GameEntity> &monk,
	                 player_id_t owner,
	                 const time::time_t &at) {
		if (not monk->carrying_relic) {
			return;
		}
		monk->carrying_relic = false;
		++monk->relic_order;
		if (monk->has_component(component_t::MOVE)) {
			system::Move::halt(monk, gstate, at);
		}
		const auto pos = detail::position_of(*monk, at);
		spawn_dropped_relic(loop, gstate, this->factory, pos, at);
		if (monk->has_component(component_t::IDLE)) {
			system::Idle::idle(monk, at);
		}
		gstate->set_action_feedback(owner, "Monk dropped Relic.", false);
		if (this->on_change) {
			this->on_change(at);
		}
	}

	void handle_ungarrison(openage::event::EventLoop &loop,
	                       const std::shared_ptr<GameState> &gstate,
	                       entity_id_t monastery_id,
	                       bool has_issuer,
	                       player_id_t issuer,
	                       const time::time_t &at) {
		if (not gstate->has_game_entity(monastery_id)) {
			return;
		}
		auto monastery = gstate->get_game_entity(monastery_id);
		if (not detail::is_completed_monastery(*monastery) or monastery->garrisoned_relics <= 0) {
			return;
		}
		const auto owner = detail::owner_of(*monastery, at);
		if (not owner or (has_issuer and *owner != issuer)) {
			return;
		}
		--monastery->garrisoned_relics;
		if (monastery->garrisoned_relics <= 0) {
			++monastery->relic_income_token;
		}
		spawn_dropped_relic(loop, gstate, this->factory, detail::position_of(*monastery, at), at);
		gstate->invalidate_economies();
		gstate->set_action_feedback(*owner, "Relic ungarrisoned from Monastery.", false);
		if (this->on_change) {
			this->on_change(at);
		}
	}

	std::shared_ptr<EntityFactory> factory;
	ChangeCallback on_change;
};

class RelicIncomeHandler final : public openage::event::OnceEventHandler {
public:
	explicit RelicIncomeHandler(ChangeCallback on_change = {}) :
		OnceEventHandler{"game.relic_income"},
		on_change{std::move(on_change)} {}

	void setup_event(const std::shared_ptr<openage::event::Event> &,
	                 const std::shared_ptr<openage::event::State> &) override {}

	void invoke(openage::event::EventLoop &loop,
	            const std::shared_ptr<openage::event::EventEntity> &target,
	            const std::shared_ptr<openage::event::State> &state,
	            const time::time_t &at,
	            const param_map &params) override {
		auto gstate = std::dynamic_pointer_cast<GameState>(state);
		if (not gstate) {
			return;
		}
		const auto monastery_id = params.get("monastery_id", entity_id_t{0});
		const auto expected_token = params.get("token", uint64_t{0});
		if (not gstate->has_game_entity(monastery_id)) {
			return;
		}
		auto monastery = gstate->get_game_entity(monastery_id);
		if (not detail::is_completed_monastery(*monastery)
		    or monastery->relic_income_token != expected_token
		    or monastery->garrisoned_relics <= 0) {
			return;
		}
		const auto owner = detail::owner_of(*monastery, at);
		if (owner and gstate->get_players().contains(*owner)) {
			auto player = gstate->get_player(*owner);
			if (player and not player->is_gaia and not player->is_eliminated()) {
				player->add_resource(GOLD_FQON, monastery->garrisoned_relics);
				gstate->invalidate_economies();
				if (this->on_change) {
					this->on_change(at);
				}
			}
		}
		loop.create_event("game.relic_income", target, gstate,
		                  at + time::time_t::from_double(RELIC_GOLD_INTERVAL_SECONDS), {
			{"monastery_id", monastery_id},
			{"token", expected_token},
		});
	}

	time::time_t predict_invoke_time(const std::shared_ptr<openage::event::EventEntity> &,
	                                 const std::shared_ptr<openage::event::State> &,
	                                 const time::time_t &at) override {
		return at;
	}

private:
	ChangeCallback on_change;
};

namespace tests {

/** End-to-end Relic test: Monk pickup, drop, Monastery deposit, passive Gold generation, and death drop. */
void relic_pickup_deposit_gold_and_drop() {
	auto directory = std::make_shared<util::fslike::Directory>(config::buildsystem_sourcefile_dir);
	const auto root = directory->root();
	auto sim = std::make_shared<GameSimulation>(
		root,
		std::make_shared<cvar::CVarManager>(root),
		std::make_shared<time::TimeLoop>());
	sim->set_modpacks({"de2_base"});
	sim->initialize();

	const auto loop = sim->get_event_loop();
	const auto state = sim->get_game()->get_state();
	const auto factory = sim->get_entity_factory();
	const auto commander = sim->get_commander();
	auto map = state->get_map();

	auto gaia = factory->add_player(loop, state, {}, 2);
	gaia->is_gaia = true;
	state->add_player(gaia);
	auto enemy = factory->add_player(loop, state, {}, 1);
	state->add_player(enemy);

	auto occ = std::make_shared<scenario::StaticOccupancyGrid>(0, 0, 20, 20);
	std::map<entity_id_t, component::FootprintBounds> obstacles;
	map->set_terrain_navigation(occ, obstacles);

	auto spawn = [&](player_id_t owner, const nyan::fqon_t &fqon, double x, double y, int64_t genie_id) {
		auto entity = factory->add_game_entity(loop, state, owner, fqon, false);
		entity->genie_id = genie_id;
		const coord::phys3 pos{coord::phys_t::from_double(x), coord::phys_t::from_double(y), 0};
		entity->try_get_component_as<component::Position>(component_t::POSITION)->set_position(time::TIME_ZERO, pos);
		entity->try_get_component_as<component::Ownership>(component_t::OWNERSHIP)->set_owner(time::TIME_ZERO, owner);
		if (entity->has_footprint()) {
			auto fp = entity->footprint();
			fp.set_center(x, y);
			fp.set_is_static(not entity->has_component(component_t::MOVE));
			entity->set_footprint(fp);
		}
		state->add_game_entity(entity);
		register_entity_in_dynamic_occupancy(*map, *entity, x, y);
		if (auto act = entity->try_get_component_as<component::Activity>(component_t::ACTIVITY)) {
			act->init(time::TIME_ZERO);
			entity->get_manager()->run_activity_system(time::TIME_ZERO);
		}
		return entity;
	};

	auto monastery = spawn(0, "de2_base.data.game_entity.generic.monastery.monastery.Monastery", 4.5, 4.5, 104);
	if (monastery->has_footprint()) {
		map->add_static_obstacle(monastery->get_id(), monastery->footprint().bounds());
	}
	auto monk = spawn(0, "de2_base.data.game_entity.generic.monk.monk.Monk", 8.5, 8.5, 125);
	auto relic = spawn(2, RELIC_FQON, 12.5, 8.5, 285);
	if (relic->has_footprint()) {
		map->add_static_obstacle(relic->get_id(), relic->footprint().bounds());
	}

	const auto p0 = state->get_player(0);
	const int64_t initial_gold = p0->get_resource(GOLD_FQON);

	// 1. Monk picks up Relic and auto-deposits into Monastery.
	loop->create_event("game.relic", commander, state, time::time_t::from_double(1.0), {
		{"action", std::string{"pickup"}},
		{"monk_id", monk->get_id()},
		{"target_id", relic->get_id()},
		{"issuer", player_id_t{0}},
	});
	loop->reach_time(time::time_t::from_double(6.5), state);
	TESTEQUALS(state->has_game_entity(relic->get_id()), false);
	TESTEQUALS(monk->carrying_relic, true);

	// Wait for Monk to march back to Monastery and deposit.
	loop->reach_time(time::time_t::from_double(20.0), state);
	TESTEQUALS(monk->carrying_relic, false);
	TESTEQUALS(monastery->garrisoned_relics, int64_t{1});
	TESTEQUALS(player_garrisoned_relics(*state, 0, time::time_t::from_double(20.0)), int64_t{1});

	// 2. Advance 20s and verify passive Gold generation (+10 Gold).
	const int64_t gold_before = p0->get_resource(GOLD_FQON);
	loop->reach_time(time::time_t::from_double(40.0), state);
	const int64_t gold_after = p0->get_resource(GOLD_FQON);
	TESTEQUALS(gold_after - gold_before, int64_t{10});
	TESTEQUALS(gold_after > initial_gold, true);

	// 3. Ungarrison Relic -> Monk picks up -> manual Drop -> Relic respawns on map.
	loop->create_event("game.relic", commander, state, time::time_t::from_double(61.0), {
		{"action", std::string{"ungarrison"}},
		{"target_id", monastery->get_id()},
		{"issuer", player_id_t{0}},
	});
	loop->reach_time(time::time_t::from_double(62.0), state);
	TESTEQUALS(monastery->garrisoned_relics, int64_t{0});

	entity_id_t dropped_id = 0;
	for (const auto &[id, ent] : state->get_game_entities()) {
		if (not ent->is_dead() and ent->is_relic()) {
			dropped_id = id;
			break;
		}
	}
	TESTEQUALS(dropped_id != 0, true);

	// Verify Gold income stopped after ungarrison.
	const int64_t gold_stopped = p0->get_resource(GOLD_FQON);
	loop->reach_time(time::time_t::from_double(72.0), state);
	TESTEQUALS(p0->get_resource(GOLD_FQON), gold_stopped);

	// Destroy the Monastery so picking up the ungarrisoned Relic does not auto-deposit it.
	loop->create_event("game.death", commander, state, time::time_t::from_double(72.5), {
		{"target_id", monastery->get_id()},
	});
	loop->create_event("game.relic", commander, state, time::time_t::from_double(73.0), {
		{"action", std::string{"pickup"}},
		{"monk_id", monk->get_id()},
		{"target_id", dropped_id},
		{"issuer", player_id_t{0}},
	});
	loop->reach_time(time::time_t::from_double(90.0), state);
	TESTEQUALS(monk->carrying_relic, true);

	loop->create_event("game.relic", commander, state, time::time_t::from_double(91.0), {
		{"action", std::string{"drop"}},
		{"monk_id", monk->get_id()},
		{"issuer", player_id_t{0}},
	});
	loop->reach_time(time::time_t::from_double(92.0), state);
	TESTEQUALS(monk->carrying_relic, false);
	int relic_count = 0;
	for (const auto &[id, ent] : state->get_game_entities()) {
		(void)id;
		if (not ent->is_dead() and ent->is_relic()) {
			++relic_count;
		}
	}
	TESTEQUALS(relic_count, 1);
}

} // namespace tests

} // namespace openage::gamestate::relic
