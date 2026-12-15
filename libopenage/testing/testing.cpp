// Copyright 2014-2017 the openage authors. See copying.md for legal info.

#include "testing.h"

#include <QTemporaryDir>

#include "testlist.h"

import openage.presenter.tests;
import openage.renderer.gui.guisys.livereload_tests;
import openage.gamestate.movement_tests;
import openage.testing.snapshot;
import openage.gamestate.score;
import openage.gamestate.ai;
import openage.gamestate.commerce;
import openage.gamestate.island_map;
import openage.gamestate.naval;
import openage.gamestate.relic;
import openage.gamestate.replay;
import openage.gamestate.wildlife;

namespace openage {
namespace testing {


bool fail(const log::message &msg) {
	throw TestError{msg};
}

void gui_source_changes() {
	qtgui::tests::source_changes();
}

void hud_clicks() {
	presenter::tests::hud_clicks();
}

void hud_native_clicks() {
	presenter::tests::hud_clicks(true);
}

void gui_native_input() {
	qtgui::tests::native_input();
}

void campaign_scoring() {
	gamestate::tests::campaign_scoring();
}

void ai_action_limits() {
	gamestate::ai::tests::action_limits();
}

void ai_historical_hd_policies() {
	gamestate::ai::tests::historical_hd_policies();
}

void ai_telemetry_and_spatial() {
	gamestate::ai::tests::telemetry_and_spatial();
}

void ai_observation_cache() {
	gamestate::ai::tests::observation_cache();
}

void ai_escrow_invariants() {
	gamestate::ai::tests::escrow_invariants();
}

void ai_gatherer_ratio() {
	gamestate::ai::tests::gatherer_ratio();
}

void ai_threat_and_force() {
	gamestate::ai::tests::threat_and_force();
}

void ai_build_scheduler() {
	gamestate::ai::tests::build_scheduler();
}

void ai_mission_director() {
	gamestate::ai::tests::mission_director();
}

void ranged_projectile_hit_dodge_and_ai() {
	gamestate::ai::tests::ranged_projectile_hit_dodge_and_ai();
}

void replay_codec() {
	gamestate::replay::tests::codec();
}

void replay_takeover() {
	gamestate::replay::tests::takeover();
}

void wildlife_neighbors() {
	gamestate::wildlife::tests::neighbors();
}

void wildlife_behavior() {
	gamestate::wildlife::tests::behavior();
}

void wildlife_spatial() {
	gamestate::wildlife::tests::spatial_benchmark();
}

void scoring() {
	gamestate::score::tests::scoring();
}

void movement_replanning() {
	gamestate::tests::movement_replanning();
}

void pathfinding_octile_and_smoothing() {
	gamestate::tests::pathfinding_octile_and_smoothing();
}

void tree_felling_and_wood_techs() {
	gamestate::tests::tree_felling_and_wood_techs();
}

void work_approach_front_distance_and_slots() {
	gamestate::tests::work_approach_front_distance_and_slots();
}

void adjacent_resource_gather_slots() {
	gamestate::tests::adjacent_resource_gather_slots();
}

void dense_building_placement_and_corridor_astar() {
	gamestate::tests::dense_building_placement_and_corridor_astar();
}

void building_placement_and_corridor_edge_cases() {
	gamestate::tests::building_placement_and_corridor_edge_cases();
}

void dynamic_dropoff_selection() {
	gamestate::tests::dynamic_dropoff_selection();
}

void island_topology_and_detection() {
	gamestate::island_map::tests::topology_and_detection();
}

void water_dock_fishing_and_transport() {
	gamestate::naval::tests::water_dock_fishing_and_transport();
}

void relic_pickup_deposit_gold_and_drop() {
	gamestate::relic::tests::relic_pickup_deposit_gold_and_drop();
}

void market_trade_tribute_and_resign() {
	const QTemporaryDir save_dir;
	TESTEQUALS(save_dir.isValid(), true);
	gamestate::commerce::tests::market_trade_tribute_and_resign(save_dir.filePath("production.oasave").toStdString());
}

void ai_autonomous_commerce() {
	gamestate::ai::tests::autonomous_commerce();
}

void apply_discrete_effect_skips_non_live() {
	gamestate::tests::apply_discrete_effect_skips_non_live();
}

void nyan_input_bounds() {
	gamestate::tests::nyan_input_bounds();
}


void automation_input() {
	presenter::tests::automation_input();
}


void input_edge_cases() {
	presenter::tests::input_edge_cases();
}


void mouse_selection_regression() {
	presenter::tests::mouse_selection_regression();
}


void presenter_without_scenario() {
	presenter::tests::without_scenario();
}


void audio_engine() {
	presenter::tests::audio_engine();
}


std::vector<std::string> run_snapshot_scenario(const std::string &scenario) {
	return snapshot::run_scenario(scenario);
}

}} // namespace openage::testing
