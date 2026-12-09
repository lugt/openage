// Copyright 2026+ the openage authors. See copying.md for legal info.

module;

#include <algorithm>
#include <cmath>
#include <memory>
#include <sstream>
#include <tuple>
#include <vector>

#include "config.h"
#include "coord/tile.h"
#include "cvar/cvar.h"
#include "event/event.h"
#include "event/event_loop.h"
#include "gamestate/api/scenario.h"
#include "gamestate/api/util.h"
#include "gamestate/component/api/build.h"
#include "gamestate/component/api/gather.h"
#include "gamestate/component/api/live.h"
#include "gamestate/component/api/move.h"
#include "gamestate/component/internal/activity.h"
#include "gamestate/component/internal/commands/types.h"
#include "gamestate/component/internal/ownership.h"
#include "gamestate/component/internal/position.h"
#include "gamestate/entity_factory.h"
#include "gamestate/event/apply_discrete_effect.h"
#include "gamestate/event/death.h"
#include "gamestate/event/economy_action.h"
#include "gamestate/event/send_command.h"
#include "gamestate/game.h"
#include "gamestate/game_entity.h"
#include "gamestate/game_state.h"
#include "gamestate/manager.h"
#include "gamestate/map.h"
#include "gamestate/player.h"
#include "gamestate/save_load.h"
#include "gamestate/simulation.h"
#include "gamestate/system/move.h"
#include "gamestate/terrain_factory.h"
#include "gamestate/terrain_chunk.h"
#include "pathfinding/navigation_service.h"
#include "pathfinding/work_approach.h"
#include "renderer/stages/world/render_entity.h"
#include "scenario/dynamic_occupancy.h"
#include "scenario/static_occupancy_grid.h"
#include "testing/testing.h"
#include "time/time_loop.h"
#include "util/fslike/directory.h"

export module openage.gamestate.movement_tests;

import nyan;

export namespace openage::gamestate::tests {

void nyan_input_bounds() {
	const auto db = nyan::Database::create();
	db->load("input.nyan", [](const std::string &name) {
		return std::make_shared<nyan::File>(
			name, "!version 0.2.0\n\nRoot():\n    pass\n\nChild(Root):\n    pass\n");
	});
	auto view = db->new_view();
	auto root = view->get_object("input.Root");
	auto child = view->get_object("input.Child");
	TESTEQUALS(api::APIScenario::is_scenario(root), false);
	TESTTHROWS(api::require_primary_parent(root));
	TESTEQUALS(api::has_primary_parent(child, "input.Root"), true);
	TESTEQUALS(api::require_primary_parent(child), "input.Root");

	TerrainChunk chunk{util::Vector2s{2, 2}, coord::tile_delta{0, 0}, std::vector<TerrainTile>(4)};
	TESTEQUALS(&chunk.get_tile(coord::tile{1, 1}), &chunk.get_tile(3));
	TESTTHROWS(chunk.get_tile(coord::tile{2, 0}));
	TESTTHROWS(chunk.get_tile(coord::tile{-1, 1}));
	TESTTHROWS((TerrainChunk{util::Vector2s{2, 2}, coord::tile_delta{0, 0}, std::vector<TerrainTile>(3)}));
}

/** Dynamic obstacles must permit detours, resumed orders and explicit cancellation. */
void movement_replanning() {
	class OpenGrid final : public scenario::NavigationGrid {
	public:
		bool is_walkable(scenario::CellPosition cell) const override {
			return cell.x >= 0 and cell.y >= 0 and cell.x < 12 and cell.y < 8;
		}
		double cost(scenario::CellPosition) const override {
			return 1;
		}
	};
	auto directory = std::make_shared<util::fslike::Directory>(config::buildsystem_sourcefile_dir);
	const auto root = directory->root();
	auto simulation = std::make_shared<GameSimulation>(root, std::make_shared<cvar::CVarManager>(root), std::make_shared<time::TimeLoop>(), "ww_mvp.campaign.william_wallace.mission_01.PlayerSetup", "ww_mvp.campaign.william_wallace.mission_01.Mission");
	simulation->set_modpacks({"de2_base", "ww_mvp"});
	simulation->initialize();
	const auto state = simulation->get_game()->get_state();
	std::vector<entity_id_t> ids;
	for (const auto &[id, entity] : state->get_game_entities()) {
		const auto ownership = entity->try_get_component_as<component::Ownership>(component::component_t::OWNERSHIP);
		// Exercise player orders independently of autonomous Gaia movement.
		if (entity->has_component(component::component_t::MOVE) and ownership and ownership->get_owners().get(0) == 0) {
			ids.push_back(id);
		}
	}
	std::ranges::sort(ids);
	TESTEQUALS(ids.empty(), false);
	if (ids.size() == 1) {
		const auto second = simulation->get_entity_factory()->add_game_entity(
			simulation->get_event_loop(), state, 0, state->get_game_entity(ids.front())->definition);
		state->add_game_entity(second);
		ids.push_back(second->get_id());
	}
	const auto entity = state->get_game_entity(ids.front());
	const auto position = entity->try_get_component_as<component::Position>(component::component_t::POSITION);
	const auto map = state->get_map();
	map->set_navigation_service(std::make_shared<OpenGrid>(), {});
	const auto occupancy = map->get_dynamic_occupancy();
	for (const auto &record : occupancy->records()) {
		occupancy->remove_entity(record.entity);
	}
	const auto start = coord::tile{2, 4}.to_phys3_center();
	const auto goal = coord::tile{9, 4}.to_phys3_center();
	const entity_id_t blocker = ids.back() + 100000;
	position->set_position(0, start);
	occupancy->register_entity(blocker, {5.1, 4.1, 5.9, 4.9});
	const auto duration = system::Move::move_default(entity, state, goal, 0, true);
	TESTEQUALS(position->get_positions().get(duration).to_tile() == goal.to_tile(), true);
	for (double t = 0; t <= duration.to_double(); t += 0.125) {
		const auto point = position->get_positions().get(time::time_t::from_double(t));
		auto footprint = entity->footprint();
		footprint.set_center(point.ne.to_double(), point.se.to_double());
		TESTEQUALS(footprint.bounds().overlaps({5.1, 4.1, 5.9, 4.9}), false);
	}

	// Occupied destinations wait for a later simulation event, without UI input.
	auto at = duration + time::time_t::from_int(1);
	position->set_position(at, start);
	occupancy->register_entity(blocker, {9.1, 4.1, 9.9, 4.9});
	const auto blocked = system::Move::move_default(entity, state, goal, at, true);
	TESTEQUALS(position->get_positions().get(at + blocked).to_tile() == goal.to_tile(), false);
	const auto loop = simulation->get_event_loop();
	loop->reach_time(at + blocked, state);
	occupancy->remove_entity(blocker);
	at += blocked + time::time_t::from_int(30);
	loop->reach_time(at, state);
	TESTEQUALS(position->get_positions().get(at).to_tile() == goal.to_tile(), true);

	// Stop invalidates the pending replan even when the blocker subsequently leaves.
	at += time::time_t::from_int(1);
	position->set_position(at, start);
	occupancy->register_entity(blocker, {9.1, 4.1, 9.9, 4.9});
	system::Move::move_default(entity, state, goal, at, true);
	system::Move::halt(entity, state, at);
	occupancy->remove_entity(blocker);
	loop->reach_time(at + time::time_t::from_int(60), state);
	TESTEQUALS(position->get_positions().get(at + time::time_t::from_int(60)) == start, true);

	// A replacement destination must also supersede a blocked order.
	at += time::time_t::from_int(61);
	position->set_position(at, start);
	occupancy->register_entity(blocker, {9.1, 4.1, 9.9, 4.9});
	system::Move::move_default(entity, state, goal, at, true);
	const auto replacement = coord::tile{2, 1}.to_phys3_center();
	system::Move::move_default(entity, state, replacement, at, true);
	occupancy->remove_entity(blocker);
	loop->reach_time(at + time::time_t::from_int(60), state);
	TESTEQUALS(position->get_positions().get(at + time::time_t::from_int(60)).to_tile() == replacement.to_tile(), true);

	// Two live movers issuing orders at the same time both retain progress.
	TESTEQUALS(ids.size() >= 2, true);
	const auto other = state->get_game_entity(ids[1]);
	const auto other_position = other->try_get_component_as<component::Position>(component::component_t::POSITION);
	at += time::time_t::from_int(61);
	position->set_position(at, start);
	other_position->set_position(at, coord::tile{5, 4}.to_phys3_center());
	system::Move::halt(other, state, at);
	system::Move::move_default(entity, state, goal, at, true);
	system::Move::move_default(other, state, start, at, true);
	loop->reach_time(at + time::time_t::from_int(60), state);
	TESTEQUALS(position->get_positions().get(at + time::time_t::from_int(60)).to_tile() == goal.to_tile(), true);
	TESTEQUALS(other_position->get_positions().get(at + time::time_t::from_int(60)).to_tile() == start.to_tile(), true);

	// Overlapping movers must be able to separate instead of deadlocking at t_safe=0.
	at += time::time_t::from_int(61);
	position->set_position(at, coord::phys3{coord::phys_t::from_double(5.6), coord::phys_t::from_double(4.5), 0});
	other_position->set_position(at, coord::phys3{coord::phys_t::from_double(5.4), coord::phys_t::from_double(4.5), 0});
	system::Move::halt(entity, state, at);
	system::Move::halt(other, state, at);
	system::Move::move_default(entity, state, goal, at, true);
	system::Move::move_default(other, state, start, at, true);
	loop->reach_time(at + time::time_t::from_int(30), state);
	TESTEQUALS(position->get_positions().get(at + time::time_t::from_int(30)).to_tile() == goal.to_tile(), true);
	TESTEQUALS(other_position->get_positions().get(at + time::time_t::from_int(30)).to_tile() == start.to_tile(), true);
}

/** Duplicate death dispatch must not award a second military score. */
void campaign_scoring() {
	auto directory = std::make_shared<util::fslike::Directory>(config::buildsystem_sourcefile_dir);
	const auto root = directory->root();
	auto simulation = std::make_shared<GameSimulation>(root, std::make_shared<cvar::CVarManager>(root), std::make_shared<time::TimeLoop>(), "ww_mvp.campaign.william_wallace.mission_01.PlayerSetup", "ww_mvp.campaign.william_wallace.mission_01.Mission");
	simulation->set_modpacks({"de2_base", "ww_mvp"});
	simulation->initialize();
	const auto state = simulation->get_game()->get_state();
	const auto at = time::time_t::zero();
	std::shared_ptr<GameEntity> victim;
	player_id_t owner = 0;
	int64_t value = 0;
	for (const auto &[id, entity] : state->get_game_entities()) {
		const auto ownership = entity->try_get_component_as<component::Ownership>(component::component_t::OWNERSHIP);
		if (not ownership or entity->is_dead()) {
			continue;
		}
		owner = ownership->get_owners().get(at);
		if (not state->get_player(owner)->is_gaia) {
			value = state->entity_score_value(*entity, owner);
			if (value > 0) {
				victim = entity;
				break;
			}
		}
	}
	TESTEQUALS(static_cast<bool>(victim), true);
	std::shared_ptr<Player> killer;
	for (const auto &[id, player] : state->get_players()) {
		if (id != owner and not player->is_gaia) {
			killer = player;
			break;
		}
	}
	TESTEQUALS(static_cast<bool>(killer), true);
	state->set_stance(killer->get_id(), owner, DiplomaticStance::Enemy);
	const auto before = killer->score_ledger.destroyed_value;
	event::DeathEventHandler death;
	const openage::event::EventHandler::param_map params{
		{"target_id", victim->get_id()}, {"killer", killer->get_id()},
	};
	for (int attempt = 0; attempt < 2; ++attempt) {
		death.invoke(*simulation->get_event_loop(), simulation->get_commander(), state, at, params);
	}
	TESTEQUALS(killer->score_ledger.destroyed_value, before + value);
	killer->score_ledger.research_value = 50;
	state->update_visibility(at);
	const auto saved_view = state->visibility(killer->get_id());
	const auto saved = GameSaveManager::serialize(*simulation);
	std::istringstream records{dump_save(saved)};
	std::string line;
	std::string metadata;
	std::string legacy;
	while (std::getline(records, line)) {
		if (not line.starts_with("#") and not line.starts_with("ENTITY|")
		    and not line.starts_with("POSITION_KEY|") and not line.starts_with("ANGLE_KEY|")) {
			metadata += line + "\n";
			if (not line.starts_with("SCORE|") and not line.starts_with("EXPLORED|")) {
				legacy += line + "\n";
			}
		}
	}
	killer->score_ledger = {};
	std::string error;
	TESTEQUALS(GameSaveManager::deserialize(*simulation, metadata, &error), true);
	TESTEQUALS(killer->score_ledger.destroyed_value, before + value);
	TESTEQUALS(killer->score_ledger.research_value, 50);
	if (saved_view) {
		const auto restored = state->visibility(killer->get_id());
		TESTEQUALS(static_cast<bool>(restored), true);
		TESTEQUALS(std::ranges::count_if(restored->tiles, [](auto tile) { return tile != TileVisibility::Unexplored; }),
		           std::ranges::count_if(saved_view->tiles, [](auto tile) { return tile != TileVisibility::Unexplored; }));
	}
	TESTEQUALS(GameSaveManager::deserialize(*simulation, legacy, &error), true);
	TESTEQUALS(killer->score_ledger.destroyed_value, 0);
	TESTEQUALS(killer->score_ledger.research_value, 0);
	TESTEQUALS(GameSaveManager::deserialize(*simulation, metadata + "SCORE|999999|1|1\n", &error), false);
	state->update_player_economies(at);
	const auto rows = state->player_scores();
	TESTEQUALS(std::ranges::none_of(rows, [&](const auto &row) { return state->get_player(row.player)->is_gaia; }), true);
	TESTEQUALS(std::ranges::is_sorted(rows, [](const auto &a, const auto &b) {
		return a.total != b.total ? a.total > b.total : a.player < b.player;
	}), true);
}

/** Discrete effects targeting missing or non-Live entities must no-op instead of throwing. */
void apply_discrete_effect_skips_non_live() {
	const auto loop = std::make_shared<openage::event::EventLoop>();
	const auto db = nyan::Database::create();
	const auto state = std::make_shared<GameState>(db, loop);
	const auto entity = std::make_shared<GameEntity>(42);
	state->add_game_entity(entity);

	event::ApplyDiscreteEffectHandler handler;
	const openage::event::EventHandler::param_map non_live_params{
		{"target_id", entity_id_t{42}},
		{"amount", static_cast<int64_t>(10)},
		{"attribute_fqon", nyan::fqon_t{"de2_base.data.util.attribute.types.Health"}},
	};
	TESTNOEXCEPT(handler.invoke(*loop, nullptr, state, time::time_t::zero(), non_live_params));

	const openage::event::EventHandler::param_map stale_params{
		{"target_id", entity_id_t{999}},
		{"amount", static_cast<int64_t>(10)},
		{"attribute_fqon", nyan::fqon_t{"de2_base.data.util.attribute.types.Health"}},
	};
	TESTNOEXCEPT(handler.invoke(*loop, nullptr, state, time::time_t::zero(), stale_params));
	TESTTHROWS(handler.invoke(*loop, nullptr, nullptr, time::time_t::zero(), non_live_params));
}

/** Octile A* + LOS smoothing should walk sloped straight lines and avoid wide V-detours. */
void pathfinding_octile_and_smoothing() {
	class OpenGrid final : public scenario::NavigationGrid {
	public:
		bool is_walkable(scenario::CellPosition cell) const override {
			return cell.x >= 0 and cell.y >= 0 and cell.x < 16 and cell.y < 16;
		}
		double cost(scenario::CellPosition) const override {
			return 1.0;
		}
	};
	auto grid = std::make_shared<OpenGrid>();
	const std::vector<component::FootprintBounds> obstacles{{6.0, 6.0, 10.0, 10.0}};
	pathfinding::NavigationService nav{grid, obstacles};
	const pathfinding::MoverFootprint mover{0.2, 0.2};

	// Open sloped path: (1.5, 1.5) -> (12.5, 4.5) should smooth to a single straight segment.
	pathfinding::NavigationService open_nav{grid, {}};
	const auto open_path = open_nav.request_path({1, 1}, {12, 4}, mover);
	TESTEQUALS(open_path.result == pathfinding::GridAStarPathfinder::Result::PATH_FOUND, true);
	std::vector<coord::phys3> raw;
	for (const auto &c : open_path.waypoints) {
		raw.push_back(coord::tile{c.x, c.y}.to_phys3_center());
	}
	const auto smoothed = open_nav.smooth_path(raw, mover);
	TESTEQUALS(smoothed.size(), size_t{2});

	// TC obstacle routing: (2, 8) -> (14, 8) avoids [5.8, 10.2)^2 without dipping to y=2.
	const auto detour = nav.request_path({2, 8}, {14, 8}, mover);
	TESTEQUALS(detour.result == pathfinding::GridAStarPathfinder::Result::PATH_FOUND, true);
	for (const auto &c : detour.waypoints) {
		const double cx = c.x + 0.5;
		const double cy = c.y + 0.5;
		const bool in_inflated = (cx >= 5.8 and cx < 10.2 and cy >= 5.8 and cy < 10.2);
		TESTEQUALS(in_inflated, false);
		TESTEQUALS(c.y >= 4 and c.y <= 12, true);
	}
}

std::pair<std::shared_ptr<Map>, std::shared_ptr<scenario::StaticOccupancyGrid>>
install_open_grass_map(const std::shared_ptr<GameState> &state, int width, int height) {
	TerrainFactory terrain_factory;
	const nyan::fqon_t grass = "de2_base.data.terrain.grass.grass.Grass";
	std::vector<std::shared_ptr<TerrainChunk>> chunks;
	for (int cy = 0; cy < height; cy += 8) {
		for (int cx = 0; cx < width; cx += 8) {
			const size_t cw = static_cast<size_t>(std::min(8, width - cx));
			const size_t ch = static_cast<size_t>(std::min(8, height - cy));
			chunks.push_back(terrain_factory.add_chunk_with_tiles(
				state, {cw, ch}, {cx, cy}, {grass}));
		}
	}
	auto terrain = terrain_factory.add_terrain(
		{static_cast<size_t>(width), static_cast<size_t>(height)},
		std::move(chunks));
	auto map = std::make_shared<Map>(state, terrain);
	auto occ = std::make_shared<scenario::StaticOccupancyGrid>(0, 0, width, height);
	state->set_map(map);
	return {map, occ};
}

/** Standing trees must be felled to stumps before wood is harvested, and lumber techs accelerate both. */
void tree_felling_and_wood_techs() {
	auto directory = std::make_shared<util::fslike::Directory>(config::buildsystem_sourcefile_dir);
	const auto root = directory->root();
	auto simulation = std::make_shared<GameSimulation>(
		root, std::make_shared<cvar::CVarManager>(root), std::make_shared<time::TimeLoop>());
	simulation->set_modpacks({"de2_base", "ww_mvp"});
	simulation->initialize();
	const auto state = simulation->get_game()->get_state();
	const auto loop = simulation->get_event_loop();
	const auto commander = simulation->get_commander();
	const auto factory = simulation->get_entity_factory();
	auto [map, occ] = install_open_grass_map(state, 24, 16);

	const nyan::fqon_t wood = "de2_base.data.util.resource.types.Wood";
	const nyan::fqon_t tc_fqon = "de2_base.data.game_entity.generic.town_center.town_center.TownCenter";
	const nyan::fqon_t vil_fqon = "de2_base.data.game_entity.generic.villager.villager.Villager";
	const nyan::fqon_t tree_fqon = "de2_base.data.game_entity.generic.oak_tree.oak_tree.OakTree";

	auto spawn_at = [&](player_id_t owner, const nyan::fqon_t &fqon, const coord::phys3 &pos) {
		auto ent = factory->add_game_entity(loop, state, owner, fqon);
		ent->try_get_component_as<component::Position>(component::component_t::POSITION)->set_position(0, pos);
		ent->try_get_component_as<component::Ownership>(component::component_t::OWNERSHIP)->set_owner(0, owner);
		state->add_game_entity(ent);
		return ent;
	};

	auto tc = spawn_at(0, tc_fqon, coord::tile{3, 5}.to_phys3_center());
	auto tree1 = spawn_at(0, tree_fqon, coord::tile{8, 5}.to_phys3_center());
	auto tree_render = std::make_shared<renderer::world::RenderEntity>();
	tree1->set_render_entity(tree_render);
	auto worker = spawn_at(0, vil_fqon, coord::tile{7, 5}.to_phys3_center());

	std::map<entity_id_t, component::FootprintBounds> static_obs;
	for (const auto &ent : {tc, tree1}) {
		const auto pos = ent->try_get_component_as<component::Position>(component::component_t::POSITION)->get_positions().get(0);
		auto fp = ent->footprint();
		fp.set_is_static(true);
		fp.set_center(pos.ne.to_double(), pos.se.to_double());
		ent->set_footprint(fp);
		occ->occupy(ent->get_id(), fp.bounds(), true);
		static_obs.emplace(ent->get_id(), fp.bounds());
	}
	map->set_terrain_navigation(occ, static_obs);

	const auto wood_before = state->get_player(0)->get_resource(wood);
	TESTEQUALS(tree1->resource_spot.has_value(), true);
	TESTEQUALS(tree1->resource_spot->requires_felling, true);
	TESTEQUALS(tree1->resource_spot->felled, false);

	loop->create_event("game.send_command", commander, state, time::time_t::zero(), {
		{"type", component::command::command_t::GATHER},
		{"target_id", tree1->get_id()},
		{"entity_ids", std::vector<entity_id_t>{worker->get_id()}},
	});
	loop->reach_time(time::time_t::from_double(1.5), state);
	TESTEQUALS(tree1->resource_spot->felled, false);
	TESTEQUALS(state->get_player(0)->get_resource(wood), wood_before);

	loop->reach_time(time::time_t::from_double(2.6), state);
	TESTEQUALS(tree1->resource_spot->felled, true);
	TESTEQUALS(tree1->is_dead(), false);
	TESTEQUALS(tree1->visible_in_fog, true);
	TESTEQUALS(tree_render->is_visible_in_fog(), true);
	TESTEQUALS(worker->visible_in_fog, false);
	TESTEQUALS(tree_render->get_animation_path().get(time::time_t::from_double(2.6)).ends_with("death_oak_tree.sprite"), true);

	loop->reach_time(time::time_t::from_double(40.0), state);
	TESTEQUALS(state->get_player(0)->get_resource(wood) >= wood_before + 10, true);

	// Double-Bit Axe should fell a fresh 20 HP OakTree faster than 2.0s.
	const time::time_t t_tech = time::time_t::from_double(41.0);
	TESTEQUALS(event::force_scenario_research(*state, 0, "de2_base.data.tech.generic.double_bit_axe.double_bit_axe.DoubleBitAxe", t_tech), true);
	auto tree2 = spawn_at(0, tree_fqon, coord::tile{10, 5}.to_phys3_center());
	tree2->resource_spot->remaining = 5;
	auto worker_pos = worker->try_get_component_as<component::Position>(component::component_t::POSITION);
	worker_pos->set_position(t_tech, coord::tile{9, 5}.to_phys3_center());
	loop->create_event("game.send_command", commander, state, t_tech, {
		{"type", component::command::command_t::GATHER},
		{"target_id", tree2->get_id()},
		{"entity_ids", std::vector<entity_id_t>{worker->get_id()}},
	});
	loop->reach_time(t_tech + time::time_t::from_double(1.85), state);
	TESTEQUALS(tree2->resource_spot->felled, true);

	// Depleting tree2 removes it and releases its static obstacle.
	occ->occupy(tree2->get_id(), {10.0, 5.0, 11.0, 6.0}, true);
	static_obs.emplace(tree2->get_id(), component::FootprintBounds{10.0, 5.0, 11.0, 6.0});
	map->set_terrain_navigation(occ, static_obs);
	loop->reach_time(t_tech + time::time_t::from_double(25.0), state);
	TESTEQUALS(state->has_game_entity(tree2->get_id()), false);
	TESTEQUALS(occ->is_blocked({10, 5}), false);
}

/** Workers approach the front face tightly, farm on the plot, and spread around buildings. */
void work_approach_front_distance_and_slots() {
	auto directory = std::make_shared<util::fslike::Directory>(config::buildsystem_sourcefile_dir);
	const auto root = directory->root();
	auto simulation = std::make_shared<GameSimulation>(
		root, std::make_shared<cvar::CVarManager>(root), std::make_shared<time::TimeLoop>(),
		"ww_mvp.campaign.william_wallace.mission_01.PlayerSetup",
		"ww_mvp.campaign.william_wallace.mission_01.Mission");
	simulation->set_modpacks({"de2_base", "ww_mvp"});
	simulation->initialize();
	const auto state = simulation->get_game()->get_state();
	const auto loop = simulation->get_event_loop();
	const auto factory = simulation->get_entity_factory();
	auto [map, occ] = install_open_grass_map(state, 24, 16);

	auto spawn_at = [&](const nyan::fqon_t &fqon, const coord::phys3 &pos) {
		auto ent = factory->add_game_entity(loop, state, 0, fqon);
		ent->try_get_component_as<component::Position>(component::component_t::POSITION)->set_position(0, pos);
		ent->try_get_component_as<component::Ownership>(component::component_t::OWNERSHIP)->set_owner(0, 0);
		state->add_game_entity(ent);
		return ent;
	};

	auto bush = spawn_at("de2_base.data.game_entity.generic.berry_bush.berry_bush.BerryBush", coord::tile{8, 8}.to_phys3_center());
	auto farm = spawn_at("de2_base.data.game_entity.generic.farm.farm.Farm", coord::tile{4, 8}.to_phys3_center());
	auto house = spawn_at("de2_base.data.game_entity.generic.house.house.House", coord::tile{15, 8}.to_phys3());
	auto v1 = spawn_at("de2_base.data.game_entity.generic.villager.villager.Villager", coord::tile{10, 8}.to_phys3_center());

	std::map<entity_id_t, component::FootprintBounds> static_obs;
	for (const auto &ent : {bush, house}) {
		const auto pos = ent->try_get_component_as<component::Position>(component::component_t::POSITION)->get_positions().get(0);
		auto fp = ent->footprint();
		fp.set_is_static(true);
		fp.set_center(pos.ne.to_double(), pos.se.to_double());
		ent->set_footprint(fp);
		occ->occupy(ent->get_id(), fp.bounds(), true);
		static_obs.emplace(ent->get_id(), fp.bounds());
	}
	map->set_terrain_navigation(occ, static_obs);

	// 1. Front-facing approach to BerryBush from the east (+x): must stay on east side (x > 8.5) and tight.
	const auto bush_pos = coord::tile{8, 8}.to_phys3_center();
	const auto bush_route = pathfinding::plan_work_route(*map, *v1, coord::tile{10, 8}.to_phys3_center(), *bush, bush_pos);
	TESTEQUALS(bush_route.empty(), false);
	TESTEQUALS(bush_route.back().ne.to_double() > 8.5, true);
	TESTEQUALS(pathfinding::is_within_work_reach(*v1, bush_route.back(), *bush, bush_pos), true);

	// 2. Farming stands ON the Farm plot.
	const auto farm_pos = coord::tile{4, 8}.to_phys3_center();
	const auto farm_route = pathfinding::plan_work_route(*map, *v1, coord::tile{2, 8}.to_phys3_center(), *farm, farm_pos);
	TESTEQUALS(farm_route.empty(), false);
	TESTEQUALS(pathfinding::is_within_work_reach(*v1, farm_route.back(), *farm, farm_pos, false), true);

	// 3. Four villagers building a House get 4 distinct non-overlapping tight slots.
	std::vector<coord::phys3> reserved;
	const auto house_pos = coord::tile{15, 8}.to_phys3();
	for (int i = 0; i < 4; ++i) {
		auto builder = spawn_at("de2_base.data.game_entity.generic.villager.villager.Villager", coord::tile{17, 7 + i}.to_phys3_center());
		const auto from = builder->try_get_component_as<component::Position>(component::component_t::POSITION)->get_positions().get(0);
		const auto route = pathfinding::plan_work_route(*map, *builder, from, *house, house_pos, true, reserved);
		TESTEQUALS(route.empty(), false);
		TESTEQUALS(pathfinding::is_within_work_reach(*builder, route.back(), *house, house_pos, true), true);
		for (const auto &prev : reserved) {
			const double d = std::hypot((route.back().ne - prev.ne).to_double(), (route.back().se - prev.se).to_double());
			TESTEQUALS(d >= 0.35, true);
		}
		reserved.push_back(route.back());
	}
}

/** Work transfers finite resources to cargo before depositing at a completed drop site. */
void dynamic_dropoff_selection() {
	auto directory = std::make_shared<util::fslike::Directory>(config::buildsystem_sourcefile_dir);
	const auto root = directory->root();
	auto simulation = std::make_shared<GameSimulation>(
		root, std::make_shared<cvar::CVarManager>(root), std::make_shared<time::TimeLoop>(),
		"ww_mvp.campaign.william_wallace.mission_01.PlayerSetup",
		"ww_mvp.campaign.william_wallace.mission_01.Mission");
	simulation->set_modpacks({"de2_base", "ww_mvp"});
	simulation->initialize();
	const auto state = simulation->get_game()->get_state();
	const auto loop = simulation->get_event_loop();
	const auto commander = simulation->get_commander();
	const auto factory = simulation->get_entity_factory();
	auto [map, occ] = install_open_grass_map(state, 24, 16);

	auto spawn_at = [&](const nyan::fqon_t &fqon, const coord::phys3 &pos) {
		auto ent = factory->add_game_entity(loop, state, 0, fqon);
		ent->try_get_component_as<component::Position>(component::component_t::POSITION)->set_position(0, pos);
		ent->try_get_component_as<component::Ownership>(component::component_t::OWNERSHIP)->set_owner(0, 0);
		state->add_game_entity(ent);
		return ent;
	};

	auto tc = spawn_at("de2_base.data.game_entity.generic.town_center.town_center.TownCenter", coord::tile{3, 5}.to_phys3_center());
	auto camp = spawn_at("de2_base.data.game_entity.generic.lumber_camp.lumber_camp.LumberCamp", coord::tile{12, 5}.to_phys3());
	auto camp_build = camp->try_get_component_as<component::Build>(component::component_t::BUILD);
	camp_build->set_progress(50);
	auto tree = spawn_at("de2_base.data.game_entity.generic.oak_tree.oak_tree.OakTree", coord::tile{15, 5}.to_phys3_center());
	tree->resource_spot->felled = true; // Focus directly on drop-off selection.
	auto worker = spawn_at("de2_base.data.game_entity.generic.villager.villager.Villager", coord::tile{14, 5}.to_phys3_center());
	const auto gather = worker->try_get_component_as<component::Gather>(component::component_t::GATHER);
	auto mine = spawn_at("de2_base.data.game_entity.generic.gold_mine.gold_mine.GoldMine", coord::tile{5, 12}.to_phys3_center());
	const auto gold = mine->resource_spot->resource;
	mine->resource_spot->remaining = 3;
	auto miner_a = spawn_at(worker->definition, coord::tile{4, 12}.to_phys3_center());
	auto miner_b = spawn_at(worker->definition, coord::tile{5, 11}.to_phys3_center());
	const auto miner_a_gather = miner_a->try_get_component_as<component::Gather>(component::component_t::GATHER);
	const auto miner_b_gather = miner_b->try_get_component_as<component::Gather>(component::component_t::GATHER);

	std::map<entity_id_t, component::FootprintBounds> static_obs;
	for (const auto &ent : {tc, camp, tree, mine}) {
		const auto pos = ent->try_get_component_as<component::Position>(component::component_t::POSITION)->get_positions().get(0);
		auto fp = ent->footprint();
		fp.set_is_static(true);
		fp.set_center(pos.ne.to_double(), pos.se.to_double());
		ent->set_footprint(fp);
		occ->occupy(ent->get_id(), fp.bounds(), true);
		static_obs.emplace(ent->get_id(), fp.bounds());
	}
	map->set_terrain_navigation(occ, static_obs);

	const nyan::fqon_t wood = "de2_base.data.util.resource.types.Wood";
	const auto wood_before = state->get_player(0)->get_resource(wood);
	const auto tree_before = tree->resource_spot->remaining.load();
	const auto gold_before = state->get_player(0)->get_resource(gold);
	loop->create_event("game.send_command", commander, state, time::time_t::zero(), {
		{"type", component::command::command_t::GATHER},
		{"target_id", tree->get_id()},
		{"entity_ids", std::vector<entity_id_t>{worker->get_id()}},
	});
	loop->create_event("game.send_command", commander, state, time::time_t::zero(), {
		{"type", component::command::command_t::GATHER},
		{"target_id", mine->get_id()},
		{"entity_ids", std::vector<entity_id_t>{miner_a->get_id(), miner_b->get_id()}},
	});

	loop->reach_time(time::time_t::from_double(4.0), state);
	const auto first_load = gather->get_cargo();
	TESTEQUALS(first_load.amount, 1);
	TESTEQUALS(first_load.resource, wood);
	TESTEQUALS(tree->resource_spot->remaining.load() + first_load.amount, tree_before);
	TESTEQUALS(state->get_player(0)->get_resource(wood), wood_before);
	TESTEQUALS(miner_a_gather->get_cargo().amount, 1);
	TESTEQUALS(miner_b_gather->get_cargo().amount, 1);
	TESTEQUALS(mine->resource_spot->remaining.load(), 1);
	TESTEQUALS(state->get_player(0)->get_resource(gold), gold_before);

	// First harvest finishes ~25.6s; unfinished LumberCamp must be skipped in favor of TC.
	// Round-trip to TC at x=3.5 takes ~45s total, so by t=65s the villager has delivered 10 wood.
	loop->reach_time(time::time_t::from_double(65.0), state);
	TESTEQUALS(state->get_player(0)->get_resource(wood), wood_before + 10);
	TESTEQUALS(state->has_game_entity(mine->get_id()), false);
	TESTEQUALS(mine->resource_spot->remaining.load(), 0);
	TESTEQUALS(miner_a_gather->get_cargo().amount, 0);
	TESTEQUALS(miner_b_gather->get_cargo().amount, 0);
	TESTEQUALS(state->get_player(0)->get_resource(gold), gold_before + 3);

	// Complete the LumberCamp at t=65s; the next harvest cycle should deliver much faster to the camp.
	loop->create_event("game.construction", commander, state, time::time_t::from_double(65.0), {
		{"entity_id", camp->get_id()}, {"progress", int64_t{100}},
	});
	loop->reach_time(time::time_t::from_double(108.0), state);
	TESTEQUALS(state->get_player(0)->get_resource(wood) >= wood_before + 20, true);

	auto bush = spawn_at("de2_base.data.game_entity.generic.berry_bush.berry_bush.BerryBush", coord::tile{5, 12}.to_phys3_center());
	const auto food = bush->resource_spot->resource;
	const auto food_before = state->get_player(0)->get_resource(food);
	const auto bush_before = bush->resource_spot->remaining.load();
	miner_a->try_get_component_as<component::Position>(component::component_t::POSITION)
		->set_position(time::time_t{109}, coord::tile{4, 12}.to_phys3_center());
	loop->create_event("game.send_command", commander, state, time::time_t{109}, {
		{"type", component::command::command_t::GATHER},
		{"target_id", bush->get_id()},
		{"entity_ids", std::vector<entity_id_t>{miner_a->get_id()}},
	});
	loop->create_event("game.send_command", commander, state, time::time_t{114}, {
		{"type", component::command::command_t::IDLE},
		{"entity_ids", std::vector<entity_id_t>{miner_a->get_id()}},
	});
	loop->reach_time(time::time_t{120}, state);
	TESTEQUALS(miner_a_gather->get_cargo().amount, 1);
	TESTEQUALS(bush->resource_spot->remaining.load(), bush_before - 1);
	TESTEQUALS(state->get_player(0)->get_resource(food), food_before);

	loop->create_event("game.send_command", commander, state, time::time_t{121}, {
		{"type", component::command::command_t::GATHER},
		{"manual_depot", tc->get_id()},
		{"entity_ids", std::vector<entity_id_t>{miner_a->get_id()}},
	});
	loop->reach_time(time::time_t{150}, state);
	TESTEQUALS(miner_a_gather->get_cargo().amount, 0);
	TESTEQUALS(bush->resource_spot->remaining.load(), bush_before - 1);
	TESTEQUALS(state->get_player(0)->get_resource(food), food_before + 1);

	auto sheep = spawn_at("de2_base.data.game_entity.generic.sheep.sheep.Sheep", coord::tile{5, 7}.to_phys3_center());
	sheep->resource_spot->remaining = 2;
	auto shepherd = spawn_at(worker->definition, coord::tile{5, 7}.to_phys3_center() + coord::phys3_delta{-0.5, 0, 0});
	loop->create_event("game.send_command", commander, state, time::time_t{151}, {
		{"type", component::command::command_t::GATHER},
		{"target_id", sheep->get_id()},
		{"entity_ids", std::vector<entity_id_t>{shepherd->get_id()}},
	});
	auto slain_at = time::time_t{151};
	while (not sheep->is_dead() and slain_at < time::time_t{170}) {
		slain_at += time::time_t{1};
		loop->reach_time(slain_at, state);
	}
	TESTEQUALS(sheep->is_harvestable_carcass(), true);
	TESTEQUALS(sheep->resource_spot->remaining.load(), 2);
	state->update_visibility_for_player(0, slain_at);
	std::vector<entity_id_t> clicked;
	loop->create_event("game.drag_select", commander, state, slain_at, {
		{"point_select", true},
		{"sprite_pick", std::optional{static_cast<uint32_t>(sheep->get_id())}},
		{"select_cb", std::function<void(std::vector<entity_id_t>)>{[&](auto ids) { clicked = std::move(ids); }}},
	});
	loop->reach_time(slain_at, state);
	TESTEQUALS(clicked.size(), 1);
	TESTEQUALS(clicked.front(), sheep->get_id());

	const auto start = coord::tile{18, 12}.to_phys3_center();
	const auto destination = coord::tile{22, 12}.to_phys3_center();
	const auto traveller = spawn_at(worker->definition, start);
	const auto walk_time = system::Move::move_along_path(traveller, state, {start, destination}, slain_at);
	TESTEQUALS(walk_time > time::TIME_ZERO, true);
	loop->reach_time(slain_at + walk_time / 2, state);
	const auto checkpoint_at = loop->checkpoint_time();
	const auto food_at_checkpoint = state->get_player(0)->get_resource(food);
	const auto sheep_at_checkpoint = sheep->resource_spot->remaining.load();
	const auto traveller_position = traveller->try_get_component_as<component::Position>(component::component_t::POSITION);
	const auto midpoint = traveller_position->get_positions().get(checkpoint_at);
	state->update_visibility(checkpoint_at);
	const auto snapshot = GameSaveManager::serialize(*simulation);
	TESTEQUALS(dump_save(snapshot).contains("GATHER_STEP|"), true);
	TESTEQUALS(dump_save(snapshot).contains("MOVE_WAYPOINT|"), true);

	constexpr int sample_milliseconds = 10000;
	std::vector<time::time_t> offsets;
	for (int ms = 0; ms <= sample_milliseconds; ++ms) {
		offsets.emplace_back(time::time_t::from_int(ms) / 1000);
	}
	const auto quantum = time::time_t::from_raw_value(1);
	const auto walk_remaining = slain_at + walk_time - checkpoint_at;
	const auto pending = loop->get_queue().get_event_queue().get_sorted_events();
	const auto gather_step = std::ranges::find_if(pending, [&](const auto &event) {
		return not event->get_entity().expired() and event->get_eventhandler()->id() == "game.gather"
		    and event->get_params().get("worker_id", entity_id_t{}) == shepherd->get_id();
	});
	TESTEQUALS(gather_step != pending.end(), true);
	const auto gather_remaining = (*gather_step)->get_time() - checkpoint_at;
	const auto sample_end = offsets.back();
	for (const auto offset : {walk_remaining, gather_remaining}) {
		TESTEQUALS(offset > quantum and offset < sample_end - quantum, true);
		offsets.insert(offsets.end(), {offset - quantum, offset, offset + quantum});
	}
	std::ranges::sort(offsets);
	offsets.erase(std::unique(offsets.begin(), offsets.end()), offsets.end());

	auto sample = [&](time::time_t at, GameEntity &mover, GameEntity &gatherer, entity_id_t prey) {
		const auto mover_pos = mover.try_get_component_as<component::Position>(component::component_t::POSITION);
		const auto worker_pos = gatherer.try_get_component_as<component::Position>(component::component_t::POSITION);
		const auto cargo = gatherer.try_get_component_as<component::Gather>(component::component_t::GATHER)->get_cargo();
		const auto remaining = state->has_game_entity(prey) ? state->get_game_entity(prey)->resource_spot->remaining.load() : -1;
		return std::tuple{mover_pos->get_positions().get(at), mover_pos->get_angles().get(at),
		                  worker_pos->get_positions().get(at), worker_pos->get_angles().get(at),
		                  cargo.amount, cargo.resource, cargo.container, remaining, state->get_player(0)->get_resource(food)};
	};
	std::vector<decltype(sample(checkpoint_at, *traveller, *shepherd, sheep->get_id()))> uninterrupted;
	for (const auto offset : offsets) {
		const auto at = checkpoint_at + offset;
		loop->reach_time(at, state);
		uninterrupted.push_back(sample(at, *traveller, *shepherd, sheep->get_id()));
	}
	loop->reach_time(time::time_t{210}, state);
	TESTEQUALS(state->has_game_entity(sheep->get_id()), false);
	TESTEQUALS(state->get_player(0)->get_resource(food), food_before + 3);

	std::string error;
	if (not GameSaveManager::deserialize(*simulation, snapshot, &error)) {
		TESTFAILMSG(error);
	}
	TESTEQUALS(state->get_player(0)->get_resource(food), food_at_checkpoint);
	std::shared_ptr<GameEntity> restored_sheep;
	std::shared_ptr<GameEntity> restored_traveller;
	for (const auto &[id, entity] : state->get_game_entities()) {
		if (entity->definition == sheep->definition and entity->is_harvestable_carcass()) {
			restored_sheep = entity;
		}
		const auto pos = entity->try_get_component_as<component::Position>(component::component_t::POSITION);
		if (pos and pos->get_positions().get(time::time_t{210}) == midpoint) {
			restored_traveller = entity;
		}
	}
	TESTEQUALS(restored_sheep != nullptr, true);
	TESTEQUALS(restored_sheep->is_harvestable_carcass(), true);
	TESTEQUALS(restored_sheep->resource_spot->remaining.load(), sheep_at_checkpoint);
	TESTEQUALS(restored_traveller != nullptr, true);
	const auto restored_shepherd = std::ranges::find_if(state->get_game_entities(), [&](const auto &entry) {
		const auto gather = entry.second->template try_get_component_as<component::Gather>(component::component_t::GATHER);
		return gather and gather->target_spot_id == restored_sheep->get_id();
	});
	TESTEQUALS(restored_shepherd != state->get_game_entities().end(), true);
	const auto restored_worker = restored_shepherd->second;
	const auto render = std::make_shared<renderer::world::RenderEntity>();
	restored_traveller->set_render_entity(render);
	restored_traveller->refresh_action_animation(*state, time::time_t{210});
	const auto arrival = time::time_t{210} + (slain_at + walk_time - checkpoint_at);
	const auto &pose = restored_traveller->try_get_component_as<component::Position>(component::component_t::POSITION)->get_positions();
	TESTEQUALS(pose.get(arrival) == destination, true);
	const auto &animation = render->get_animation_path();
	TESTEQUALS(animation.get(time::time_t{210}).empty(), false);
	TESTEQUALS(animation.get(time::time_t{210}) != animation.get(arrival), true);
	for (size_t i = 0; i < offsets.size(); ++i) {
		const auto at = time::time_t{210} + offsets[i];
		loop->reach_time(at, state);
		if (sample(at, *restored_traveller, *restored_worker, restored_sheep->get_id()) != uninterrupted[i]) {
			TESTFAILMSG("Save continuation diverged at offset " << offsets[i].get_raw_value()
			            << " (sample " << i << ")");
		}
	}
	loop->reach_time(time::time_t{210} + (time::time_t{210} - checkpoint_at), state);
	TESTEQUALS(state->has_game_entity(restored_sheep->get_id()), false);
	TESTEQUALS(state->get_player(0)->get_resource(food), food_before + 3);
}

/** Adjacent resources with no walkable gap skip blocked interior slots and support simultaneous multi-villager gathering. */
void adjacent_resource_gather_slots() {
	auto directory = std::make_shared<util::fslike::Directory>(config::buildsystem_sourcefile_dir);
	const auto root = directory->root();
	auto simulation = std::make_shared<GameSimulation>(
		root, std::make_shared<cvar::CVarManager>(root), std::make_shared<time::TimeLoop>());
	simulation->set_modpacks({"de2_base", "ww_mvp"});
	simulation->initialize();
	const auto state = simulation->get_game()->get_state();
	const auto loop = simulation->get_event_loop();
	const auto commander = simulation->get_commander();
	const auto factory = simulation->get_entity_factory();
	auto [map, occ] = install_open_grass_map(state, 24, 16);

	auto spawn_at = [&](const nyan::fqon_t &fqon, const coord::phys3 &pos) {
		auto ent = factory->add_game_entity(loop, state, 0, fqon);
		ent->try_get_component_as<component::Position>(component::component_t::POSITION)->set_position(0, pos);
		ent->try_get_component_as<component::Ownership>(component::component_t::OWNERSHIP)->set_owner(0, 0);
		state->add_game_entity(ent);
		return ent;
	};

	auto tc = spawn_at("de2_base.data.game_entity.generic.town_center.town_center.TownCenter", coord::tile{3, 8}.to_phys3());
	tc->try_get_component_as<component::Build>(component::component_t::BUILD)->set_progress(100);
	const coord::phys3 sheep_a_pos{coord::phys_t{10.0}, coord::phys_t{8.0}, 0};
	const coord::phys3 sheep_b_pos{coord::phys_t{10.65}, coord::phys_t{8.0}, 0};
	auto sheep_a = spawn_at("de2_base.data.game_entity.generic.sheep.sheep.Sheep", sheep_a_pos);
	auto sheep_b = spawn_at("de2_base.data.game_entity.generic.sheep.sheep.Sheep", sheep_b_pos);

	const coord::phys3 bush_a_pos = coord::tile{6, 12}.to_phys3_center();
	const coord::phys3 bush_b_pos = coord::tile{7, 12}.to_phys3_center();
	auto bush_a = spawn_at("de2_base.data.game_entity.generic.berry_bush.berry_bush.BerryBush", bush_a_pos);
	auto bush_b = spawn_at("de2_base.data.game_entity.generic.berry_bush.berry_bush.BerryBush", bush_b_pos);
	bush_a->resource_spot->remaining = 3;
	bush_b->resource_spot->remaining = 20;

	std::map<entity_id_t, component::FootprintBounds> static_obs;
	for (const auto &ent : {tc, sheep_a, sheep_b, bush_a, bush_b}) {
		const auto pos = ent->try_get_component_as<component::Position>(component::component_t::POSITION)->get_positions().get(0);
		auto fp = ent->footprint();
		fp.set_is_static(true);
		fp.set_center(pos.ne.to_double(), pos.se.to_double());
		ent->set_footprint(fp);
		occ->occupy(ent->get_id(), fp.bounds(), true);
		static_obs.emplace(ent->get_id(), fp.bounds());
	}
	map->set_terrain_navigation(occ, static_obs);

	// 1. Five villagers targeting sheep_a when sheep_b touches its east edge (0.05 gap):
	//    all 5 must skip blocked interior slots and land in non-overlapping tight slots.
	std::vector<coord::phys3> reserved_single;
	for (int i = 0; i < 5; ++i) {
		auto v = spawn_at("de2_base.data.game_entity.generic.villager.villager.Villager",
		                  coord::phys3{coord::phys_t{8.0}, coord::phys_t{6.5 + i * 0.75}, 0});
		const auto from = v->try_get_component_as<component::Position>(component::component_t::POSITION)->get_positions().get(0);
		const auto route = pathfinding::plan_work_route(*map, *v, from, *sheep_a, sheep_a_pos, false, reserved_single);
		TESTEQUALS(route.empty(), false);
		TESTEQUALS(pathfinding::is_within_work_reach(*v, route.back(), *sheep_a, sheep_a_pos), true);
		for (const auto &prev : reserved_single) {
			const double d = std::hypot((route.back().ne - prev.ne).to_double(), (route.back().se - prev.se).to_double());
			TESTEQUALS(d >= 0.35, true);
		}
		reserved_single.push_back(route.back());
	}

	// 2. Three villagers targeting sheep_a + three targeting adjacent sheep_b simultaneously:
	//    shared reservations prevent cross-target slot collisions.
	std::vector<coord::phys3> reserved_dual;
	for (int i = 0; i < 6; ++i) {
		const bool target_b = (i % 2 == 1);
		const auto &target_ent = target_b ? sheep_b : sheep_a;
		const auto &target_pos = target_b ? sheep_b_pos : sheep_a_pos;
		auto v = spawn_at("de2_base.data.game_entity.generic.villager.villager.Villager",
		                  coord::phys3{coord::phys_t{10.0 + (target_b ? 1.5 : -1.5)}, coord::phys_t{6.0 + (i / 2) * 1.5}, 0});
		const auto from = v->try_get_component_as<component::Position>(component::component_t::POSITION)->get_positions().get(0);
		const auto route = pathfinding::plan_work_route(*map, *v, from, *target_ent, target_pos, false, reserved_dual);
		TESTEQUALS(route.empty(), false);
		TESTEQUALS(pathfinding::is_within_work_reach(*v, route.back(), *target_ent, target_pos), true);
		for (const auto &prev : reserved_dual) {
			const double d = std::hypot((route.back().ne - prev.ne).to_double(), (route.back().se - prev.se).to_double());
			TESTEQUALS(d >= 0.35, true);
		}
		reserved_dual.push_back(route.back());
	}

	// 3. Simultaneous live gathering of two touching BerryBushes: bush_a depletes, villagers
	//    switch to adjacent bush_b / deposit food without getting stuck in the blocked gap.
	const nyan::fqon_t food = "de2_base.data.util.resource.types.Food";
	const auto food_before = state->get_player(0)->get_resource(food);
	std::vector<entity_id_t> group_a;
	std::vector<entity_id_t> group_b;
	for (int i = 0; i < 4; ++i) {
		auto v = spawn_at("de2_base.data.game_entity.generic.villager.villager.Villager",
		                  coord::phys3{coord::phys_t{5.5 + i * 0.8}, coord::phys_t{10.8}, 0});
		if (i < 2) {
			group_a.push_back(v->get_id());
		}
		else {
			group_b.push_back(v->get_id());
		}
	}
	loop->create_event("game.send_command", commander, state, time::time_t::zero(), {
		{"type", component::command::command_t::GATHER},
		{"target_id", bush_a->get_id()},
		{"entity_ids", group_a},
	});
	loop->create_event("game.send_command", commander, state, time::time_t::zero(), {
		{"type", component::command::command_t::GATHER},
		{"target_id", bush_b->get_id()},
		{"entity_ids", group_b},
	});
	loop->reach_time(time::time_t{150}, state);
	TESTEQUALS(state->has_game_entity(bush_a->get_id()), false);
	TESTEQUALS(bush_b->resource_spot->remaining.load() < 20, true);
	TESTEQUALS(state->get_player(0)->get_resource(food) >= food_before + 6, true);
}

void dense_building_placement_and_corridor_astar() {
	auto directory = std::make_shared<util::fslike::Directory>(config::buildsystem_sourcefile_dir);
	const auto root = directory->root();
	auto simulation = std::make_shared<GameSimulation>(
		root, std::make_shared<cvar::CVarManager>(root), std::make_shared<time::TimeLoop>());
	simulation->set_modpacks({"de2_base", "ww_mvp"});
	simulation->initialize();
	const auto state = simulation->get_game()->get_state();
	const auto loop = simulation->get_event_loop();
	const auto commander = simulation->get_commander();
	const auto factory = simulation->get_entity_factory();

	auto [map, occ] = install_open_grass_map(state, 32, 32);
	std::map<entity_id_t, component::FootprintBounds> static_obs;
	auto spawn_at = [&](const nyan::fqon_t &fqon, const coord::phys3 &pos, bool is_static = false) {
		auto entity = factory->add_game_entity(loop, state, 0, fqon);
		entity->try_get_component_as<component::Position>(component::component_t::POSITION)->set_position(0, pos);
		entity->try_get_component_as<component::Ownership>(component::component_t::OWNERSHIP)->set_owner(0, 0);
		state->add_game_entity(entity);
		if (is_static and entity->has_footprint()) {
			auto fp = entity->footprint();
			fp.set_center(pos.ne.to_double(), pos.se.to_double());
			occ->occupy(entity->get_id(), fp.bounds(), true);
			static_obs.emplace(entity->get_id(), fp.bounds());
		}
		else {
			register_entity_in_dynamic_occupancy(*map, *entity, pos.ne.to_double(), pos.se.to_double());
		}
		if (auto activity = entity->try_get_component_as<component::Activity>(component::component_t::ACTIVITY)) {
			activity->init(0);
			entity->get_manager()->run_activity_system(0);
		}
		return entity;
	};

	// Place a 4x4 Town Center at (22.0, 22.0) -> covers [20, 24) x [20, 24).
	auto tc = spawn_at("de2_base.data.game_entity.generic.town_center.town_center.TownCenter",
	                   coord::phys3{22.0, 22.0, 0.0}, true);
	map->set_terrain_navigation(occ, static_obs);

	// Give player ample resources for building dense houses and farms.
	const nyan::fqon_t wood = "de2_base.data.util.resource.types.Wood";
	const nyan::fqon_t food = "de2_base.data.util.resource.types.Food";
	state->get_player(0)->add_resource(wood, 2000);
	state->get_player(0)->add_resource(food, 500);

	auto builder = spawn_at("de2_base.data.game_entity.generic.villager.villager.Villager",
	                        coord::phys3{7.5, 10.5, 0.0});
	auto find_build_opt = [&](const std::string &suffix) -> nyan::fqon_t {
		for (const auto &opt : builder->action_options) {
			if (opt.kind == ActionKind::Build and opt.subject.ends_with(suffix)) {
				return opt.id;
			}
		}
		TESTFAIL;
		return {};
	};
	const auto house_opt = find_build_opt(".House");
	const auto farm_opt = find_build_opt(".Farm");

	auto count_entities = [&](const std::string &suffix) {
		size_t count = 0;
		for (const auto &[id, ent] : state->get_game_entities()) {
			if (ent and not ent->is_dead() and ent->definition.ends_with(suffix)) {
				++count;
			}
		}
		return count;
	};

	time::time_t now = time::time_t::zero();
	auto issue_build = [&](entity_id_t worker_id, const nyan::fqon_t &opt_id, const coord::phys3 &pos) {
		loop->create_event("game.economy_action", commander, state, now, {
			{"actor", worker_id},
			{"option", opt_id},
			{"position", pos},
			{"issuer", player_id_t{0}},
		});
		now += time::time_t::from_double(0.1);
		loop->reach_time(now, state);
	};

	// 1. Build a dense 3x2 block of 2x2 Houses packed edge-to-edge with 0-tile gaps:
	//    centers (10,10), (12,10), (14,10), (10,12), (12,12), (14,12) -> [9,15) x [9,13).
	for (double hy : {10.0, 12.0}) {
		for (double hx : {10.0, 12.0, 14.0}) {
			issue_build(builder->get_id(), house_opt, coord::phys3{hx, hy, 0.0});
		}
	}
	TESTEQUALS(count_entities(".House"), size_t{6});

	// Overlapping an existing House by 1 tile must be rejected.
	issue_build(builder->get_id(), house_opt, coord::phys3{11.0, 10.0, 0.0});
	TESTEQUALS(count_entities(".House"), size_t{6});

	// 2. Build a second House column at (17,10) and (17,12) -> [16,18) x [9,13),
	//    leaving a strict 1-tile corridor at x=15 ([15,16)) between [9,15) and [16,18).
	auto builder2 = spawn_at("de2_base.data.game_entity.generic.villager.villager.Villager",
	                         coord::phys3{19.5, 10.5, 0.0});
	issue_build(builder2->get_id(), house_opt, coord::phys3{17.0, 10.0, 0.0});
	issue_build(builder2->get_id(), house_opt, coord::phys3{17.0, 12.0, 0.0});
	TESTEQUALS(count_entities(".House"), size_t{8});

	// Verify A* pathfinding:
	//   - Cannot cut through the 0-tile house wall at (11,10)
	//   - CAN pathfind through the 1-tile corridor at x=15 for Villager (0.2), Knight (0.35), and Large unit (0.5).
	auto nav = map->get_navigation_service(*builder);
	TESTEQUALS(nav != nullptr, true);
	TESTEQUALS(nav->is_walkable_for_mover({11, 10}, {0.2, 0.2}), false);
	for (double r : {0.2, 0.35, 0.5}) {
		const auto path = nav->request_path({15, 8}, {15, 14}, {r, r});
		TESTEQUALS(path.result == pathfinding::GridAStarPathfinder::Result::PATH_FOUND, true);
		bool passed_corridor = false;
		for (const auto &wp : path.waypoints) {
			if (wp.x == 15 and wp.y >= 9 and wp.y <= 12) {
				passed_corridor = true;
			}
		}
		TESTEQUALS(passed_corridor, true);
	}

	// Verify a live Villager physically walks through the 1-tile corridor from (15.5, 8.5) to (15.5, 14.5).
	auto runner = spawn_at("de2_base.data.game_entity.generic.villager.villager.Villager",
	                       coord::phys3{15.5, 8.5, 0.0});
	loop->create_event("game.send_command", commander, state, now, {
		{"type", component::command::command_t::MOVE},
		{"entity_ids", std::vector<entity_id_t>{runner->get_id()}},
		{"target", coord::phys3{15.5, 14.5, 0.0}},
	});
	now += time::time_t::from_int(25);
	loop->reach_time(now, state);
	const auto runner_pos = runner->try_get_component_as<component::Position>(
		component::component_t::POSITION)->get_positions().get(now);
	const bool arrived = runner_pos.to_tile() == coord::tile{15, 14};
	TESTEQUALS(arrived, true);

	// 3. Build 4 densely packed 3x3 Farms flush against the 4x4 Town Center ([20,24) x [20,24))
	//    and touching each other edge-to-edge with 0-tile gaps.
	auto farmer = spawn_at("de2_base.data.game_entity.generic.villager.villager.Villager",
	                       coord::phys3{16.5, 21.5, 0.0});
	for (const auto &fpos : {
		     coord::phys3{18.5, 21.5, 0.0},
		     coord::phys3{18.5, 24.5, 0.0},
		     coord::phys3{21.5, 25.5, 0.0},
		     coord::phys3{24.5, 25.5, 0.0},
	     }) {
		issue_build(farmer->get_id(), farm_opt, fpos);
	}
	TESTEQUALS(count_entities(".Farm"), size_t{4});

	// 4. Farm single-gatherer eviction: assigning a 2nd villager to a completed Farm
	//    immediately stops the 1st villager while preserving carried food.
	auto completed_farm = spawn_at("de2_base.data.game_entity.generic.farm.farm.Farm",
	                               coord::phys3{25.5, 21.5, 0.0});
	if (auto b = completed_farm->try_get_component_as<component::Build>(component::component_t::BUILD)) {
		b->set_progress(100);
	}
	auto v1 = spawn_at("de2_base.data.game_entity.generic.villager.villager.Villager",
	                   coord::phys3{25.5, 21.5, 0.0});
	auto v2 = spawn_at("de2_base.data.game_entity.generic.villager.villager.Villager",
	                   coord::phys3{27.5, 21.5, 0.0});
	auto g1 = v1->try_get_component_as<component::Gather>(component::component_t::GATHER);
	auto g2 = v2->try_get_component_as<component::Gather>(component::component_t::GATHER);
	TESTEQUALS(g1 != nullptr and g2 != nullptr, true);
	const auto farm_spec = g1->find_spec(completed_farm->resource_spot->definition);
	TESTEQUALS(farm_spec.has_value(), true);
	g1->set_cargo(component::GatherCargo{4, food, farm_spec->container});
	loop->create_event("game.send_command", commander, state, now, {
		{"type", component::command::command_t::GATHER},
		{"target_id", completed_farm->get_id()},
		{"entity_ids", std::vector<entity_id_t>{v1->get_id()}},
	});
	now += time::time_t::from_double(0.5);
	loop->reach_time(now, state);
	TESTEQUALS(g1->target_spot_id, completed_farm->get_id());

	const int64_t v1_food_before = g1->get_cargo().amount;
	loop->create_event("game.send_command", commander, state, now, {
		{"type", component::command::command_t::GATHER},
		{"target_id", completed_farm->get_id()},
		{"entity_ids", std::vector<entity_id_t>{v2->get_id()}},
	});
	now += time::time_t::from_double(0.5);
	loop->reach_time(now, state);
	TESTEQUALS(g1->target_spot_id, entity_id_t{0});
	TESTEQUALS(g1->get_cargo().amount, v1_food_before);
	TESTEQUALS(g2->target_spot_id, completed_farm->get_id());
}

void building_placement_and_corridor_edge_cases() {
	auto directory = std::make_shared<util::fslike::Directory>(config::buildsystem_sourcefile_dir);
	const auto root = directory->root();
	auto simulation = std::make_shared<GameSimulation>(
		root, std::make_shared<cvar::CVarManager>(root), std::make_shared<time::TimeLoop>());
	simulation->set_modpacks({"de2_base", "ww_mvp"});
	simulation->initialize();
	const auto state = simulation->get_game()->get_state();
	const auto loop = simulation->get_event_loop();
	const auto commander = simulation->get_commander();
	const auto factory = simulation->get_entity_factory();

	auto [map, occ] = install_open_grass_map(state, 36, 36);
	std::map<entity_id_t, component::FootprintBounds> static_obs;
	auto spawn_at = [&](const nyan::fqon_t &fqon, const coord::phys3 &pos,
	                    player_id_t owner = 0, bool is_static = false) {
		auto entity = factory->add_game_entity(loop, state, owner, fqon);
		entity->try_get_component_as<component::Position>(component::component_t::POSITION)->set_position(0, pos);
		entity->try_get_component_as<component::Ownership>(component::component_t::OWNERSHIP)->set_owner(0, owner);
		state->add_game_entity(entity);
		if (is_static and entity->has_footprint()) {
			auto fp = entity->footprint();
			fp.set_is_static(true);
			fp.set_center(pos.ne.to_double(), pos.se.to_double());
			entity->set_footprint(fp);
			occ->occupy(entity->get_id(), fp.bounds(), true);
			static_obs.emplace(entity->get_id(), fp.bounds());
		}
		else {
			register_entity_in_dynamic_occupancy(*map, *entity, pos.ne.to_double(), pos.se.to_double());
		}
		if (auto activity = entity->try_get_component_as<component::Activity>(component::component_t::ACTIVITY)) {
			activity->init(0);
			entity->get_manager()->run_activity_system(0);
		}
		return entity;
	};

	// 4x4 Town Center at (12, 12) -> [10, 14) x [10, 14).
	spawn_at("de2_base.data.game_entity.generic.town_center.town_center.TownCenter",
	         coord::phys3{12.0, 12.0, 0.0}, 0, true);
	map->set_terrain_navigation(occ, static_obs);

	const nyan::fqon_t wood = "de2_base.data.util.resource.types.Wood";
	const nyan::fqon_t food = "de2_base.data.util.resource.types.Food";
	const nyan::fqon_t stone = "de2_base.data.util.resource.types.Stone";
	state->get_player(0)->add_resource(wood, 5000);
	state->get_player(0)->add_resource(food, 1000);
	state->get_player(0)->add_resource(stone, 1000);

	auto builder = spawn_at("de2_base.data.game_entity.generic.villager.villager.Villager",
	                        coord::phys3{8.5, 12.5, 0.0});
	auto find_build_opt = [&](const std::string &suffix) -> nyan::fqon_t {
		for (const auto &opt : builder->action_options) {
			if (opt.kind == ActionKind::Build and opt.subject.ends_with(suffix)) {
				return opt.id;
			}
		}
		TESTFAIL;
		return {};
	};
	const auto house_opt = find_build_opt(".House");
	const auto barracks_opt = find_build_opt(".Barracks");
	const auto palisade_opt = find_build_opt(".PalisadeWall");
	const auto outpost_opt = find_build_opt(".Outpost");
	const auto farm_opt = find_build_opt(".Farm");

	auto count_entities = [&](const std::string &suffix) {
		size_t count = 0;
		for (const auto &[id, ent] : state->get_game_entities()) {
			if (ent and not ent->is_dead() and ent->definition.ends_with(suffix)) {
				++count;
			}
		}
		return count;
	};

	time::time_t now = time::time_t::zero();
	auto issue_build = [&](entity_id_t worker_id, const nyan::fqon_t &opt_id, const coord::phys3 &pos) {
		loop->create_event("game.economy_action", commander, state, now, {
			{"actor", worker_id},
			{"option", opt_id},
			{"position", pos},
			{"issuer", player_id_t{0}},
		});
		now += time::time_t::from_double(0.1);
		loop->reach_time(now, state);
	};

	// --- Edge Case 1: Mixed odd/even footprints (4x4 TC + 3x3 Barracks + 2x2 House + 1x1 Palisade + 1x1 Outpost) ---
	// TC is [10,14)x[10,14). Pack flush against its +x side:
	//   Barracks (3x3) at (15.5, 11.5) -> [14,17)x[10,13)
	//   House (2x2) at (15.0, 14.0)    -> [14,16)x[13,15)
	//   Palisade (1x1) at (16.5, 13.5) -> [16,17)x[13,14)
	//   Outpost (1x1) at (16.5, 14.5)  -> [16,17)x[14,15)
	issue_build(builder->get_id(), barracks_opt, coord::phys3{15.5, 11.5, 0.0});
	issue_build(builder->get_id(), house_opt, coord::phys3{15.0, 14.0, 0.0});
	issue_build(builder->get_id(), palisade_opt, coord::phys3{16.5, 13.5, 0.0});
	issue_build(builder->get_id(), outpost_opt, coord::phys3{16.5, 14.5, 0.0});
	TESTEQUALS(count_entities(".Barracks"), size_t{1});
	TESTEQUALS(count_entities(".House"), size_t{1});
	TESTEQUALS(count_entities(".PalisadeWall"), size_t{1});
	TESTEQUALS(count_entities(".Outpost"), size_t{1});

	// Overlapping the 3x3 Barracks or 1x1 Palisade by 1 tile must be rejected.
	issue_build(builder->get_id(), barracks_opt, coord::phys3{14.5, 11.5, 0.0});
	issue_build(builder->get_id(), house_opt, coord::phys3{16.0, 14.0, 0.0});
	TESTEQUALS(count_entities(".Barracks"), size_t{1});
	TESTEQUALS(count_entities(".House"), size_t{1});

	// --- Edge Case 2: Map-edge boundary placement (exact border allowed, overhang rejected) ---
	auto edge_builder = spawn_at("de2_base.data.game_entity.generic.villager.villager.Villager",
	                             coord::phys3{3.5, 1.5, 0.0});
	// House at (1.0, 1.0) -> [0, 2) x [0, 2) fits exact border; (0.0, 1.0) -> [-1, 1) overhangs.
	issue_build(edge_builder->get_id(), house_opt, coord::phys3{1.0, 1.0, 0.0});
	TESTEQUALS(count_entities(".House"), size_t{2});
	issue_build(edge_builder->get_id(), house_opt, coord::phys3{0.0, 1.0, 0.0});
	TESTEQUALS(count_entities(".House"), size_t{2});
	// Farm at (1.5, 3.5) -> [0, 3) x [2, 5) fits exact border; (0.5, 3.5) -> [-1, 2) overhangs.
	issue_build(edge_builder->get_id(), farm_opt, coord::phys3{1.5, 3.5, 0.0});
	TESTEQUALS(count_entities(".Farm"), size_t{1});
	issue_build(edge_builder->get_id(), farm_opt, coord::phys3{0.5, 3.5, 0.0});
	TESTEQUALS(count_entities(".Farm"), size_t{1});

	// --- Edge Case 3: Diagonal corner-pinch sealing (checkerboard walls cannot be cut diagonally) ---
	// Enclose (4, 18) with 4 diagonal-touching 1x1 Palisades at (3,18), (5,18), (4,17), (4,19):
	// Every orthogonal neighbor of (4, 18) is blocked, only diagonal corners are open.
	auto wall_builder = spawn_at("de2_base.data.game_entity.generic.villager.villager.Villager",
	                             coord::phys3{6.5, 18.5, 0.0});
	for (const auto &[wx, wy] : {std::pair{3.5, 18.5}, std::pair{5.5, 18.5},
	                             std::pair{4.5, 17.5}, std::pair{4.5, 19.5}}) {
		issue_build(wall_builder->get_id(), palisade_opt, coord::phys3{wx, wy, 0.0});
	}
	auto nav = map->get_navigation_service(*builder);
	TESTEQUALS(nav != nullptr, true);
	const auto diag_escape = nav->request_path({4, 18}, {6, 18}, {0.2, 0.2});
	TESTEQUALS(diag_escape.result == pathfinding::GridAStarPathfinder::Result::NO_PATH, true);

	// --- Edge Case 4: 1-tile L/S-shaped zig-zag corridor + plug seal & dynamic reopen ---
	// Build an S-corridor inside x in [20..26], y in [20..26]:
	//   Path must enter at (21, 19) -> go down (21, 20..22) -> turn right (22..24, 22) -> go down (24, 23..25) -> exit (24, 26).
	//   Wall tiles around this 1-tile zig-zag corridor with PalisadeWalls.
	auto maze_builder = spawn_at("de2_base.data.game_entity.generic.villager.villager.Villager",
	                             coord::phys3{19.5, 19.5, 0.0});
	std::set<std::pair<int, int>> corridor_open{
		{21, 20}, {21, 21}, {21, 22},
		{22, 22}, {23, 22}, {24, 22},
		{24, 23}, {24, 24}, {24, 25},
	};
	for (int my = 20; my <= 25; ++my) {
		for (int mx = 20; mx <= 25; ++mx) {
			if (not corridor_open.contains({mx, my})) {
				issue_build(maze_builder->get_id(), palisade_opt,
				            coord::phys3{mx + 0.5, my + 0.5, 0.0});
			}
		}
	}
	nav = map->get_navigation_service(*builder);
	for (double r : {0.2, 0.35, 0.5}) {
		const auto zig = nav->request_path({21, 19}, {24, 26}, {r, r});
		TESTEQUALS(zig.result == pathfinding::GridAStarPathfinder::Result::PATH_FOUND, true);
		bool hit_bend = false;
		for (const auto &wp : zig.waypoints) {
			if (wp.x == 22 and wp.y == 22) {
				hit_bend = true;
			}
		}
		TESTEQUALS(hit_bend, true);
	}

	// Seal the middle of the S-corridor at (22, 22) with a PalisadeWall -> NO_PATH!
	const size_t walls_before_plug = count_entities(".PalisadeWall");
	issue_build(maze_builder->get_id(), palisade_opt, coord::phys3{22.5, 22.5, 0.0});
	TESTEQUALS(count_entities(".PalisadeWall"), walls_before_plug + 1);
	entity_id_t plug_id = 0;
	for (const auto &[id, ent] : state->get_game_entities()) {
		if (ent and not ent->is_dead() and ent->definition.ends_with(".PalisadeWall")) {
			const auto p = ent->try_get_component_as<component::Position>(
				component::component_t::POSITION)->get_positions().get(now);
			if (p.to_tile() == coord::tile{22, 22}) {
				plug_id = id;
				break;
			}
		}
	}
	TESTEQUALS(plug_id != 0, true);
	nav = map->get_navigation_service(*builder);
	// Block outside around the maze? No, check direct passage from (21,21) to (24,23) inside the walled box:
	// Wait: from (21,21) to (24,23) the maze has open ends at (21,19) and (24,26), so verify (22,22) is blocked
	// and A* cannot step through (22,22).
	TESTEQUALS(nav->is_walkable_for_mover({22, 22}, {0.2, 0.2}), false);

	// Destroy the plug -> remove_static_obstacle reopens (22, 22) and a live Villager walks through the S-corridor!
	map->remove_static_obstacle(plug_id);
	nav = map->get_navigation_service(*builder);
	TESTEQUALS(nav->is_walkable_for_mover({22, 22}, {0.2, 0.2}), true);
	auto maze_runner = spawn_at("de2_base.data.game_entity.generic.villager.villager.Villager",
	                            coord::phys3{21.5, 19.5, 0.0});
	loop->create_event("game.send_command", commander, state, now, {
		{"type", component::command::command_t::MOVE},
		{"entity_ids", std::vector<entity_id_t>{maze_runner->get_id()}},
		{"target", coord::phys3{24.5, 26.5, 0.0}},
	});
	now += time::time_t::from_int(30);
	loop->reach_time(now, state);
	const auto maze_pos = maze_runner->try_get_component_as<component::Position>(
		component::component_t::POSITION)->get_positions().get(now);
	const bool maze_arrived = maze_pos.to_tile() == coord::tile{24, 26};
	TESTEQUALS(maze_arrived, true);

	// --- Edge Case 5: Builder self-clearance vs third-party unit blocking House vs Farm ---
	auto self_builder = spawn_at("de2_base.data.game_entity.generic.villager.villager.Villager",
	                             coord::phys3{29.5, 29.5, 0.0});
	const size_t houses_before_self = count_entities(".House");
	// Builder standing inside [28,30)x[28,30) can place a House at (29.0, 29.0) -> self does not block!
	issue_build(self_builder->get_id(), house_opt, coord::phys3{29.0, 29.0, 0.0});
	TESTEQUALS(count_entities(".House"), houses_before_self + 1);

	// Third-party unit standing at (29.5, 32.5) blocks House at (29.0, 32.0), but does NOT block Farm at (29.5, 32.5)!
	spawn_at("de2_base.data.game_entity.generic.villager.villager.Villager",
	         coord::phys3{29.5, 32.5, 0.0});
	const size_t houses_before_blocked = count_entities(".House");
	issue_build(self_builder->get_id(), house_opt, coord::phys3{29.0, 32.0, 0.0});
	TESTEQUALS(count_entities(".House"), houses_before_blocked);

	const size_t farms_before_unit = count_entities(".Farm");
	issue_build(self_builder->get_id(), farm_opt, coord::phys3{29.5, 32.5, 0.0});
	TESTEQUALS(count_entities(".Farm"), farms_before_unit + 1);

	// --- Edge Case 6: Walking straight across a row of Farms without detouring ---
	auto farm_walker = spawn_at("de2_base.data.game_entity.generic.villager.villager.Villager",
	                            coord::phys3{27.5, 32.5, 0.0});
	loop->create_event("game.send_command", commander, state, now, {
		{"type", component::command::command_t::MOVE},
		{"entity_ids", std::vector<entity_id_t>{farm_walker->get_id()}},
		{"target", coord::phys3{32.5, 32.5, 0.0}},
	});
	now += time::time_t::from_int(15);
	loop->reach_time(now, state);
	const auto walker_pos = farm_walker->try_get_component_as<component::Position>(
		component::component_t::POSITION)->get_positions().get(now);
	const bool crossed_farm = walker_pos.to_tile() == coord::tile{32, 32};
	TESTEQUALS(crossed_farm, true);
}

} // namespace openage::gamestate::tests
