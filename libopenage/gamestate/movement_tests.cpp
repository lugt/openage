// Copyright 2026+ the openage authors. See copying.md for legal info.

module;

#include <algorithm>
#include <cmath>
#include <memory>
#include <sstream>
#include <vector>

#include "config.h"
#include "coord/tile.h"
#include "cvar/cvar.h"
#include "event/event_loop.h"
#include "gamestate/api/scenario.h"
#include "gamestate/api/util.h"
#include "gamestate/component/api/build.h"
#include "gamestate/component/api/gather.h"
#include "gamestate/component/api/live.h"
#include "gamestate/component/api/move.h"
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
	loop->reach_time(time::time_t{210}, state);
	TESTEQUALS(state->has_game_entity(sheep->get_id()), false);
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

} // namespace openage::gamestate::tests
