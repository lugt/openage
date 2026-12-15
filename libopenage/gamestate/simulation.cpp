// Copyright 2013-2024 the openage authors. See copying.md for legal info.

#include "simulation.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <mutex>
#include <thread>

#include "assets/mod_manager.h"
#include "assets/modpack.h"
#include "event/event_loop.h"
#include "gamestate/entity_factory.h"
#include "gamestate/event/drag_select.h"
#include "gamestate/event/attack.h"
#include "gamestate/event/apply_discrete_effect.h"
#include "gamestate/event/death.h"
#include "gamestate/event/construction.h"
#include "gamestate/event/economy_action.h"
#include "gamestate/event/gather.h"
#include "gamestate/player.h"
#include "gamestate/save_load.h"
#include "gamestate/event/movement.h"
#include "gamestate/event/removal.h"
#include "gamestate/event/process_command.h"
#include "gamestate/event/send_command.h"
#include "gamestate/event/spawn_entity.h"
#include "gamestate/event/wait.h"
#include "gamestate/terrain_factory.h"
#include "pathfinding/group_move_handler.h"
#include "time/clock.h"
#include "time/time_loop.h"

// TODO
#include "gamestate/game.h"
#include "gamestate/game_state.h"
#include "gamestate/map.h"
#include "scenario/mission_pack.h"
#include "scenario/trigger/trigger_runtime.h"
#include "scenario/trigger/original_scenario.h"

import openage.gamestate.ai;
import openage.gamestate.ai.telemetry;
import openage.gamestate.commerce;
import openage.gamestate.naval;
import openage.gamestate.relic;
import openage.gamestate.replay;
import openage.gamestate.wildlife;

namespace openage::gamestate {
namespace {

class DiplomacyHandler final : public openage::event::OnceEventHandler {
public:
	DiplomacyHandler() : OnceEventHandler{"game.diplomacy"} {}

	void setup_event(const std::shared_ptr<openage::event::Event> &,
	                 const std::shared_ptr<openage::event::State> &) override {}

	void invoke(openage::event::EventLoop &, const std::shared_ptr<openage::event::EventEntity> &,
	            const std::shared_ptr<openage::event::State> &state, const time::time_t &at,
	            const param_map &params) override {
		auto game = std::static_pointer_cast<GameState>(state);
		const auto source = params.get("source", player_id_t{});
		const auto target = params.get("target", player_id_t{});
		const auto stance = params.get("stance", DiplomaticStance::Self);
		if (not game->get_players().contains(source)
		    or not game->get_players().contains(target)
		    or game->get_player(source)->is_eliminated()
		    or game->get_player(target)->is_eliminated()
		    or game->get_player(source)->is_gaia
		    or game->get_player(target)->is_gaia) {
			return;
		}
		if (game->set_stance(source, target, stance)) {
			game->update_visibility(at);
		}
	}

	time::time_t predict_invoke_time(const std::shared_ptr<openage::event::EventEntity> &,
	                                const std::shared_ptr<openage::event::State> &,
	                                const time::time_t &at) override {
		return at;
	}
};

} // namespace

GameSimulation::GameSimulation(const util::Path &root_dir,
                               const std::shared_ptr<cvar::CVarManager> &cvar_manager,
                               const std::shared_ptr<openage::time::TimeLoop> time_loop,
                               const std::string &scenario_player_setup_fqon,
                               const std::string &scenario_fqon) :
	running{false},
	root_dir{root_dir},
	cvar_manager{cvar_manager},
	time_loop{time_loop},
	event_loop{std::make_shared<openage::event::EventLoop>()},
	entity_factory{std::make_shared<gamestate::EntityFactory>()},
	terrain_factory{std::make_shared<gamestate::TerrainFactory>()},
	mod_manager{std::make_shared<assets::ModManager>(this->root_dir / "assets" / "converted")},
	spawner{std::make_shared<gamestate::event::Spawner>(this->event_loop)},
	commander{std::make_shared<gamestate::event::Commander>(this->event_loop)},
	scenario_player_setup_fqon{scenario_player_setup_fqon},
	scenario_fqon{scenario_fqon} {
	auto mods = mod_manager->enumerate_modpacks(root_dir / "assets" / "converted");
	for (const auto &mod : mods) {
		this->mod_manager->register_modpack(mod);
	}

	log::log(MSG(info) << "Created game simulation");
}


// GameSimulation::run() is defined later in this file (Phase G1: the
// loop driver sits below the deprecated start()/stop() pair so the
// initialization lifecycle is visible at a glance from the top of the
// file).

// Synthesize one victory trigger with a removal condition for every target.
gamestate::MissionTriggerDefinition make_defeat_enemy_trigger_ir(
	const std::vector<std::string> &required_removals) {

	gamestate::MissionTriggerDefinition def;
	def.trigger_id = "mission_01.defeat_" + required_removals.front();
	def.initially_enabled = true;
	def.looping = false;
	def.delay = 0.0;

	for (const auto &target : required_removals) {
		gamestate::MissionTriggerCondition condition;
		condition.kind = "EntityDestroyed";
		condition.target_scenario_object_id = target;
		def.conditions.push_back(std::move(condition));
	}

	// Effects (stable effect_index order):
	//   0: SetObjective(ACTIVE)  -- mark the objective active
	//   1: CompleteObjective     -- mark the objective completed
	//   2: DeclareVictory        -- MissionState -> VICTORY
	const std::string objective_id = "mission_01.defeat_enemy";
	gamestate::MissionTriggerEffect eff_active;
	eff_active.kind = "SetObjective";
	eff_active.target_scenario_object_id = objective_id;
	eff_active.target_area_id = "ACTIVE";
	def.effects.push_back(eff_active);

	gamestate::MissionTriggerEffect eff_complete;
	eff_complete.kind = "CompleteObjective";
	eff_complete.target_scenario_object_id = objective_id;
	def.effects.push_back(eff_complete);

	gamestate::MissionTriggerEffect eff_victory;
	eff_victory.kind = "DeclareVictory";
	eff_victory.target_scenario_object_id = "enemy_removed";
	def.effects.push_back(eff_victory);

	return def;
}



const char *to_string(SimulationLifecycle s) {
	switch (s) {
	case SimulationLifecycle::Uninitialized: return "Uninitialized";
	case SimulationLifecycle::Initialized:   return "Initialized";
	case SimulationLifecycle::Running:      return "Running";
	case SimulationLifecycle::Stopped:      return "Stopped";
	case SimulationLifecycle::Failed:       return "Failed";
	}
	return "<unknown SimulationLifecycle>";
}

bool GameSimulation::initialize() {
	std::unique_lock lock{this->mutex};

	if (this->lifecycle != SimulationLifecycle::Uninitialized) {
		auto label = to_string(this->lifecycle);
		log::log(MSG(err) << "GameSimulation::initialize refused: lifecycle="
		                  << label << " (expected Uninitialized)");
		throw Error{ERR
		           << "GameSimulation::initialize called twice (current='"
		           << label
		           << "'). Phase G1 forbids silent re-entry: a successful "
		           << "initialize sets the runtime to Initialized; any further "
		           << "initialize call is a hard lifecycle error."};
	}

	log::log(MSG(info) << "GameSimulation::initialize: phase begin "
	                       "(modpacks activated, runtime frozen before any "
	                       "worker is spawned)");

	this->lifecycle = SimulationLifecycle::Initialized; // optimistic
	try {
		this->init_event_handlers();

		// Build the initial player list. When scenario mode provides a
		// PlayerSetup FQON, use it as the slot's civ; otherwise fall back
		// to the debug/observer slot (empty FQON -> no civ patches, no
		// starting resources).
		nyan::fqon_t player_setup_fqon = this->scenario_player_setup_fqon.empty()
			? nyan::fqon_t{""}
			: nyan::fqon_t{this->scenario_player_setup_fqon};
		std::vector<gamestate::PlayerDescriptor> players{
			gamestate::PlayerDescriptor{player_setup_fqon},
		};

		nyan::fqon_t scenario_fqon = this->scenario_fqon.empty()
			? nyan::fqon_t{""}
			: nyan::fqon_t{this->scenario_fqon};

		// P2.7 production path: derive the Mission Pack directory from
		// the scenario FQON. The Mission Pack is written by
		// openage.scenario.writer.write_mission_pack alongside the
		// nyan mission. The mapping is mechanical:
		//   "ww_mvp.campaign.william_wallace.mission_01.Mission"
		//     -> <assets/converted>/ww_mvp/campaign/william_wallace/
		// i.e. everything before ".mission_NN.Mission" is the directory
		// suffix. The derivation is best-effort: if no mission.json
		// exists at the derived path, Game::load_scenario falls back
		// to the legacy nyan-only path (and warns).
		std::string mission_pack_dir;
		if (!this->scenario_fqon.empty()) {
			// Drop the trailing ".<suffix>.Mission" portion.
			auto mission_pos = this->scenario_fqon.find(".mission_");
			if (mission_pos != std::string::npos) {
				std::string sub = this->scenario_fqon.substr(0, mission_pos);
				// FQON uses '.' as a path separator; replace with '/'
				// so the modpack directory layout is honoured.
				for (auto &c : sub) {
					if (c == '.') c = '/';
				}
				// <root_dir>/assets/converted/<sub>/
				mission_pack_dir =
					(this->root_dir / "assets" / "converted" / sub).resolve_native_path();
			}
		}

		this->game = std::make_shared<gamestate::Game>(
			event_loop,
			this->mod_manager,
			this->entity_factory,
			this->terrain_factory,
			players,
			scenario_fqon,
			mission_pack_dir);

		if (not this->scenario_player_setup_fqon.empty() or
		    not this->scenario_fqon.empty()) {
			// P4.3: construct the data-driven TriggerRuntime. The
			// runtime replaces the hand-rolled
			// WilliamWallaceMission01ObjectiveController for Mission 1:
			// the defeat_enemy trigger (EntityDestroyed +
			// SetObjective + CompleteObjective + DeclareVictory) is
			// synthesized from the Mission Pack's
			// VictoryDefinition.required_removals (the committed data
			// signal) and executed by the runtime. The runtime owns
			// the MissionState; is_objective_finished() reads its
			// victory state.
			this->trigger_runtime = std::make_shared<
				::openage::scenario::trigger::TriggerRuntime>(
				this->event_loop, this->game->get_state());
			this->trigger_runtime->register_handlers();
			this->wire_trigger_data(mission_pack_dir);
			this->register_trigger_handler();
			if (auto original = this->trigger_runtime->original_scenario()) {
				wildlife::start(this->event_loop, this->commander, this->game->get_state(), original->config());
			}
			else {
				wildlife::start(this->event_loop, this->commander, this->game->get_state());
			}
		}

		// P4.4F Task 3: register the simulation-level removal
		// observer that clears DynamicOccupancy on entity death,
		// INDEPENDENT of SelectionModel. This runs unconditionally
		// (even in headless / non-scenario mode) so dead entities
		// never leave stale blockers in the occupancy table. The
		// observer closure looks up the map lazily at fire time;
		// if there is no map (defensive), it no-ops.
		this->register_dynamic_occupancy_removal_observer();
		this->game->get_state()->update_player_economies(time::time_t::zero());

		// A renderer supplied before game creation must attach during initialization,
		// while the calling thread still owns the graphics context.
		if (this->render_factory) {
			this->game->attach_renderer(this->render_factory);
		}
	}
	catch (...) {
		this->lifecycle = SimulationLifecycle::Failed;
		log::log(MSG(err) << "GameSimulation::initialize: phase threw; "
		                  << "lifecycle=Failed; runtime must NOT be used");
		throw;
	}

	log::log(MSG(info) << "GameSimulation::initialize: phase complete "
	                       "(game + trigger runtime ready; lifecycle=Initialized)");
	return true;
}

void GameSimulation::start() {
	std::unique_lock lock{this->mutex};

	// Phase G1: `start()` no longer performs initialization. Its single
	// responsibility is to transition Initialized -> Running. Callers
	// that previously relied on `start()` to do work must call
	// `initialize()` first (typically the Engine owns the order).
	if (this->lifecycle != SimulationLifecycle::Initialized) {
		auto label = to_string(this->lifecycle);
		log::log(MSG(err) << "GameSimulation::start refused: lifecycle="
		                  << label << " (expected Initialized)");
		throw Error{ERR
		           << "GameSimulation::start requires lifecycle='Initialized'; "
		           << "current='"
		           << label
		           << "'. Call initialize() first. Phase G1 explicitly "
		           << "disallows the old initialize-in-start() semantics so a "
		           << "double-start or a start-before-initialize regression "
		           << "surfaces as a hard error rather than a silent no-op."};
	}

	this->lifecycle = SimulationLifecycle::Running;
	this->running = true;
}

struct GameSimulation::ReplayRuntime {
	std::string output;
	std::string takeover_ai_config;
	std::vector<std::shared_ptr<openage::event::EventHandler>> replacements;
	replay::Recording recording;
	std::atomic<bool> playing{false};
	std::optional<std::pair<time::time_t, player_id_t>> takeover_request;
	std::optional<time::time_t> takeover_at;
	std::atomic<player_id_t> player{0};
	bool headless{false};
	std::mutex orders_mutex;
	std::vector<replay::Command> orders;
};

void GameSimulation::configure_replay(const std::string &input, const std::string &output,
                                      double takeover_at, player_id_t player, bool headless,
                                      const std::string &takeover_ai_config) {
	if (input.empty() and output.empty()) {
		return;
	}
	ENSURE(this->lifecycle == SimulationLifecycle::Uninitialized and not this->replay,
	       "Configure replay before initializing the game");
	ENSURE(input.empty() or output.empty(), "Choose recording or playback");
	this->replay = std::make_shared<ReplayRuntime>();
	auto &runtime = *this->replay;
	runtime.output = output;
	runtime.takeover_ai_config = takeover_ai_config;
	runtime.player = player;
	runtime.headless = headless;
	if (not input.empty()) {
		runtime.recording = replay::read(input);
		if (this->scenario_fqon.empty() and this->scenario_player_setup_fqon.empty()) {
			this->scenario_fqon = runtime.recording.scenario;
			this->scenario_player_setup_fqon = runtime.recording.setup;
		}
		ENSURE(runtime.recording.scenario == this->scenario_fqon
		           and runtime.recording.setup == this->scenario_player_setup_fqon,
		       "Replay requires its original scenario and player setup: " << runtime.recording.scenario
		           << " / " << runtime.recording.setup);
		runtime.playing = true;
		const auto end = runtime.recording.batches.back().at;
		if (takeover_at >= 0) {
			ENSURE(std::isfinite(takeover_at) and takeover_at <= end.to_double(),
			       "Takeover time exceeds the replay duration (" << end << " s)");
			runtime.takeover_at = time::time_t::from_double(takeover_at);
		}
		if (not headless) {
			this->time_loop->get_clock()->set_replay_end(runtime.takeover_at.value_or(end));
		}
	}
	else {
		runtime.recording.scenario = this->scenario_fqon;
		runtime.recording.setup = this->scenario_player_setup_fqon;
	}
}

void GameSimulation::initialize_replay(const std::string &ai_config) {
	if (this->replay) {
		std::vector<std::pair<std::string, std::string>> modpacks;
		for (const auto &id : this->mod_manager->get_load_order()) {
			modpacks.emplace_back(id, this->mod_manager->get_modpack(id)->get_info().version);
		}
		if (this->is_playing_replay()) {
			ENSURE(this->replay->recording.modpacks == modpacks, "Replay requires its original modpack versions and load order");
		}
		else {
			this->replay->recording.modpacks = std::move(modpacks);
		}
	}
	if (this->is_playing_replay()) {
		ENSURE(ai_config.empty(), "Replay uses the AI profiles stored in the recording");
		const auto &initial = this->replay->recording.initial_snapshot;
		if (not initial.empty()) {
			std::string error;
			ENSURE(GameSaveManager::deserialize(*this, initial, &error), "Could not restore replay initial save: " << error);
		}
		const auto &players = this->game->get_state()->get_players();
		const auto seat = players.find(this->replay->player.load());
		ENSURE(seat != players.end() and not seat->second->is_gaia,
		       "Replay player must be an existing non-Gaia seat");
		this->enable_match_statistics();
		if (not this->replay->recording.ai.empty()) {
			this->configure_ai(this->replay->recording.ai);
		}
		if (not this->replay->takeover_ai_config.empty()) {
			this->replay->replacements = ai::configure(
				this->replay->takeover_ai_config, this->event_loop, this->commander,
				this->game->get_state(), this->economy_handler, this->trigger_runtime, true);
		}
	}
	else {
		if (not ai_config.empty()) {
			this->configure_ai(ai_config);
		}
		if (this->records_replay()) {
			this->replay->recording.ai = ai_config;
		}
	}
}

void GameSimulation::initialize_from_save(const std::string &path, player_id_t player,
	                                         const std::string &ai_config) {
	ENSURE(ai_config.empty() or not this->records_replay(), "Recording from a save uses the controllers stored in the checkpoint");
	std::string error;
	auto *initial = this->records_replay() ? &this->replay->recording.initial_snapshot : nullptr;
	ENSURE(GameSaveManager::load_for_play(*this, path, player, &error, initial), error);
	if (not ai_config.empty() and not this->has_ai()) {
		const auto state = this->game->get_state();
		this->computer_players = ai::configure(ai_config, this->event_loop, this->commander,
		                                      state, this->economy_handler, this->trigger_runtime, true, player);
		ai::activate_replacements({}, this->computer_players, player, this->event_loop,
		                          this->commander, state, this->event_loop->checkpoint_time());
	}
}

void GameSimulation::export_replay(const std::string &path) const {
	if (not this->records_replay()) {
		ENSURE(path.empty(), "This game is not recording");
		return;
	}
	if (path.empty()) {
		// The engine joins the simulation worker before exporting on exit.
		replay::write(this->replay->output, this->replay->recording);
		log::log(INFO << "Saved replay to " << this->replay->output);
		return;
	}

	const auto destination = std::filesystem::weakly_canonical(path);
	ENSURE(destination != std::filesystem::weakly_canonical(this->replay->output),
	       "Choose a different name from the automatic replay export");
	ENSURE(not std::filesystem::exists(destination), "A replay with this name already exists");
	auto recording = [this] {
		const auto lock = this->event_loop->lock_for_checkpoint();
		return this->replay->recording;
	}();
	if (recording.batches.empty()) {
		recording.batches.push_back({time::TIME_ZERO, {}});
	}
	replay::write(path, recording);
	log::log(INFO << "Saved replay to " << path);
}

bool GameSimulation::has_ai() const {
	return ai::has_active_players(this->computer_players)
	    or (this->replay and not this->replay->playing and ai::has_active_players(this->replay->replacements));
}

std::string GameSimulation::save_ai_checkpoint() const {
	auto controllers = this->computer_players;
	if (this->replay and not this->replay->playing) {
		controllers.insert(controllers.end(), this->replay->replacements.begin(), this->replay->replacements.end());
	}
	return ai::save_checkpoint(controllers, *this->event_loop);
}

void GameSimulation::load_ai_checkpoint(const std::string &bytes, time::time_t shift,
                                        const std::map<entity_id_t, entity_id_t> &ids) {
	auto controllers = ai::load_checkpoint(bytes, shift, ids, this->event_loop, this->commander,
	                                      this->game->get_state(), this->economy_handler, this->trigger_runtime);
	ai::release_all(this->computer_players);
	this->computer_players = std::move(controllers);
	if (this->replay and not this->replay->playing) {
		ai::release_all(this->replay->replacements);
		this->replay->replacements.clear();
	}
}

bool GameSimulation::is_playing_replay() const {
	return this->replay and this->replay->playing;
}

bool GameSimulation::records_replay() const {
	return this->replay and not this->replay->output.empty();
}

player_id_t GameSimulation::replay_player() const {
	return this->replay ? this->replay->player.load() : this->local_player;
}

bool GameSimulation::set_local_player(player_id_t player) {
	ENSURE(this->lifecycle == SimulationLifecycle::Initialized and not this->is_playing_replay(),
	       "Choose the local player before running a normal game");
	const auto &players = this->game->get_state()->get_players();
	const auto seat = players.find(player);
	if (seat == players.end() or seat->second->is_gaia) {
		return false;
	}
	if (this->records_replay()) {
		this->replay->player = player;
	}
	else {
		this->local_player = player;
	}
	return true;
}

std::optional<time::time_t> GameSimulation::replay_duration() const {
	if (this->replay and this->replay->output.empty()) {
		return this->replay->recording.batches.back().at;
	}
	return std::nullopt;
}

void GameSimulation::enable_match_statistics() {
	ENSURE(this->lifecycle == SimulationLifecycle::Initialized, "Enable match statistics before running the simulation");
	this->collect_match_statistics = true;
	this->game->get_state()->enable_match_statistics(true);
}

MatchPerformance GameSimulation::match_performance() const {
	const auto lock = this->event_loop->lock_for_checkpoint();
	return this->match_timing;
}

bool GameSimulation::request_replay_takeover(player_id_t player) {
	const auto lock = this->event_loop->lock_for_checkpoint();
	if (not this->is_playing_replay() or this->replay->takeover_request) {
		return false;
	}
	const auto &players = this->game->get_state()->get_players();
	const auto seat = players.find(player);
	if (seat == players.end() or seat->second->is_gaia or seat->second->is_eliminated()) {
		return false;
	}
	this->replay->takeover_request = {this->event_loop->checkpoint_time(), player};
	return true;
}

std::shared_ptr<openage::event::Event> GameSimulation::dispatch_player_event(
	const std::string &handler, time::time_t at,
	const openage::event::EventHandler::param_map::map_t &params) {
	const std::shared_ptr<openage::event::EventEntity> target =
		handler == "game.spawn_entity"
			? std::static_pointer_cast<openage::event::EventEntity>(this->spawner)
			: std::static_pointer_cast<openage::event::EventEntity>(this->commander);
	return this->event_loop->create_event(handler, target, this->game->get_state(), at, params);
}

std::shared_ptr<openage::event::Event> GameSimulation::submit_player_event(
	const std::string &handler, time::time_t at, openage::event::EventHandler::param_map::map_t params) {
	if (this->is_playing_replay()) {
		return {};
	}
	if (this->records_replay()) {
		// Selection callbacks may run while the event loop is dispatching.
		// Only drain the queue at the start of a batch.
		std::lock_guard lock{this->replay->orders_mutex};
		this->replay->orders.push_back({handler, std::move(params)});
		return {};
	}
	return this->dispatch_player_event(handler, at, params);
}

void GameSimulation::configure_ai(const std::string &json) {
	if (this->lifecycle != SimulationLifecycle::Initialized or this->has_ai()) {
		throw Error{ERR << "Configure computer players once, after initialization and before running"};
	}
	this->computer_players = ai::configure(json, this->event_loop, this->commander,
	                                       this->game->get_state(), this->economy_handler,
	                                       this->trigger_runtime);
}

std::string GameSimulation::ai_snapshot(time::time_t at) const {
	const auto lock = this->event_loop->lock_for_checkpoint();
	return ai::snapshot(this->computer_players, *this->game->get_state(), at);
}

std::string GameSimulation::ai_trace() const {
	const auto lock = this->event_loop->lock_for_checkpoint();
	return ai::trace(this->computer_players);
}

std::string GameSimulation::ai_perf_report() const {
	const auto lock = this->event_loop->lock_for_checkpoint();
	if (this->replay and not this->is_playing_replay() and not this->replay->replacements.empty()) {
		auto players = this->computer_players;
		players.insert(players.end(), this->replay->replacements.begin(), this->replay->replacements.end());
		return ai::perf_report(players);
	}
	return ai::perf_report(this->computer_players);
}

void GameSimulation::run() {
	if (this->lifecycle != SimulationLifecycle::Initialized) {
		auto label = to_string(this->lifecycle);
		log::log(MSG(err) << "GameSimulation::run refused: lifecycle="
		                  << label << " (expected Initialized before first "
		                  << "run, then a one-shot Running transition)");
		throw Error{ERR
		           << "GameSimulation::run requires lifecycle='Initialized'; "
		           << "current='"
		           << label
		           << "'. Phase G1 split initialize() and run() so a run() "
		           << "issued before initialize() surfaces as a hard error "
		           << "instead of trying to bootstrap internally."};
	}

	// One-shot Running transition. This is where the loop driver lives.
	this->start();

	auto clock = this->time_loop->get_clock();
	auto next_snapshot_update = time::time_t::zero();
	auto last_sim_time = time::TIME_MIN;
	size_t next_batch = 0;
	auto step = [&](time::time_t at, const std::vector<replay::Command> &orders) {
		const auto started = this->collect_match_statistics ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
		const auto cpu_started = this->collect_match_statistics ? ai::thread_cpu_us() : -1;
		for (const auto &order : orders) {
			this->dispatch_player_event(order.handler, at, order.params);
		}
		this->event_loop->reach_time(at, this->game->get_state());
		if (at >= next_snapshot_update) {
			this->game->get_state()->update_visibility(at);
			this->game->get_state()->update_player_economies(at);
			next_snapshot_update = at + time::time_t::from_double(0.1);
		}
		last_sim_time = at;
		if (this->collect_match_statistics) {
			const auto cpu = ai::elapsed_cpu_us(cpu_started);
			const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
				std::chrono::steady_clock::now() - started).count();
			auto &perf = this->match_timing;
			++perf.batches;
			perf.elapsed_us += elapsed;
			perf.peak_us = std::max<int64_t>(perf.peak_us, elapsed);
			if (cpu >= 0) {
				++perf.cpu_samples;
				perf.cpu_us += cpu;
				perf.cpu_peak_us = std::max(perf.cpu_peak_us, cpu);
			}
		}
	};
	while (this->lifecycle == SimulationLifecycle::Running and this->running) {
		const auto now = clock->get_time();
		if (this->is_playing_replay()) {
			auto &runtime = *this->replay;
			const auto &batches = runtime.recording.batches;
			const auto checkpoint_lock = this->event_loop->lock_for_checkpoint();
			const auto &request = runtime.takeover_request;
			const auto cutoff = request ? std::optional{request->first} : runtime.takeover_at;
			const auto available = runtime.headless ? batches.back().at : now;
			const auto through = cutoff ? std::min(available, *cutoff) : available;
			if (next_batch < batches.size() and batches[next_batch].at <= through) {
				const auto &batch = batches[next_batch++];
				step(batch.at, batch.commands);
				continue;
			}
			if (cutoff and available >= *cutoff) {
				if (*cutoff > last_sim_time) {
					step(*cutoff, {});
				}
				const auto player = request ? request->second : runtime.player.load();
				ai::release_player(this->computer_players, player);
				ai::activate_replacements(this->computer_players, runtime.replacements, player,
				                          this->event_loop, this->commander, this->game->get_state(), *cutoff);
				runtime.player = player;
				clock->set_replay_end(std::nullopt);
				runtime.playing = false;
				log::log(INFO << "Took over replay player " << player << " at " << *cutoff << " s");
				if (runtime.headless) {
					break;
				}
				continue;
			}
			if (runtime.headless and next_batch == batches.size()) {
				log::log(INFO << "Replay completed at " << last_sim_time << " s");
				break;
			}
		}
		else if (now > last_sim_time) {
			const auto checkpoint_lock = this->event_loop->lock_for_checkpoint();
			std::vector<replay::Command> orders;
			if (this->records_replay()) {
				std::lock_guard lock{this->replay->orders_mutex};
				orders.swap(this->replay->orders);
			}
			step(now, orders);
			if (this->records_replay()) {
				this->replay->recording.batches.push_back({now, std::move(orders)});
			}
			continue;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}

	this->lifecycle = SimulationLifecycle::Stopped;
	log::log(MSG(info) << "GameSimulation::run: loop exited "
	                       "(lifecycle=Stopped)");
}


void GameSimulation::stop() {
	std::unique_lock lock{this->mutex};

	this->running = false;

	// Best-effort lifecycle transition. The loop predicate is `running`,
	// so we set it false to break the loop; if the loop is no longer in
	// Running (e.g. we already finished or never initialized) we stay in
	// whatever state we were in rather than falsely stamping Stopped.
	if (this->lifecycle == SimulationLifecycle::Running) {
		this->lifecycle = SimulationLifecycle::Stopped;
	}

	log::log(MSG(info) << "GameSimulation::stop: running=false "
	                       "(lifecycle=" << to_string(this->lifecycle) << ")");
}


const util::Path &GameSimulation::get_root_dir() {
	std::shared_lock lock{this->mutex};

	return this->root_dir;
}

const std::shared_ptr<cvar::CVarManager> GameSimulation::get_cvar_manager() {
	std::shared_lock lock{this->mutex};

	return this->cvar_manager;
}

const std::shared_ptr<gamestate::Game> GameSimulation::get_game() {
	std::shared_lock lock{this->mutex};

	return this->game;
}

const std::shared_ptr<openage::event::EventLoop> GameSimulation::get_event_loop() {
	std::shared_lock lock{this->mutex};

	return this->event_loop;
}

const std::shared_ptr<gamestate::event::Spawner> GameSimulation::get_spawner() {
	std::shared_lock lock{this->mutex};

	return this->spawner;
}

const std::shared_ptr<gamestate::event::Commander> GameSimulation::get_commander() {
	std::shared_lock lock{this->mutex};

	return this->commander;
}

const std::shared_ptr<gamestate::EntityFactory> GameSimulation::get_entity_factory() {
	std::shared_lock lock{this->mutex};

	return this->entity_factory;
}

void GameSimulation::attach_renderer(const std::shared_ptr<renderer::RenderFactory> &render_factory) {
	std::unique_lock lock{this->mutex};

	this->render_factory = render_factory;
	if (this->game) {
		this->game->attach_renderer(render_factory);
	}
	this->entity_factory->attach_renderer(render_factory);
	this->terrain_factory->attach_renderer(render_factory);
}

void GameSimulation::set_modpacks(const std::vector<std::string> &modpacks) {
	std::unique_lock lock{this->mutex};

	std::vector<std::string> mods{"engine"};
	mods.insert(mods.end(), modpacks.begin(), modpacks.end());

	this->mod_manager->activate_modpacks(mods);

	// TODO: Prevent setting modpacks if a game is already running
}

void GameSimulation::init_event_handlers() {
	auto drag_select_handler = std::make_shared<gamestate::event::DragSelectHandler>();
	auto spawn_handler = std::make_shared<gamestate::event::SpawnEntityHandler>(this->event_loop,
	                                                                            this->entity_factory);
	auto command_handler = std::make_shared<gamestate::event::SendCommandHandler>();
	auto manager_handler = std::make_shared<gamestate::event::ProcessCommandHandler>();
	auto attack_handler = std::make_shared<gamestate::event::AttackHandler>();
	auto apply_discrete_effect_handler = std::make_shared<gamestate::event::ApplyDiscreteEffectHandler>();
	auto death_handler = std::make_shared<gamestate::event::DeathEventHandler>(this->entity_factory);
	this->removal_handler = std::make_shared<gamestate::event::RemovalEventHandler>();
	auto wait_handler = std::make_shared<gamestate::event::WaitHandler>();
	auto notify_move = [this](entity_id_t entity, time::time_t at) {
		if (this->trigger_runtime) {
			this->trigger_runtime->notify_entity_changed(entity, at);
		}
	};
	auto waypoint_handler = std::make_shared<gamestate::event::WaypointReachedHandler>(notify_move);
	auto movement_arrived_handler = std::make_shared<gamestate::event::MovementArrivedHandler>(notify_move);
	auto group_move_handler = std::make_shared<
		openage::gamestate::event::GroupMoveHandler>(
			std::shared_ptr<openage::gamestate::GameSimulation>{});
	this->event_loop->add_event_handler(drag_select_handler);
	this->event_loop->add_event_handler(spawn_handler);
	this->event_loop->add_event_handler(command_handler);
	this->event_loop->add_event_handler(std::make_shared<DiplomacyHandler>());
	this->event_loop->add_event_handler(manager_handler);
	this->event_loop->add_event_handler(attack_handler);
	this->event_loop->add_event_handler(std::make_shared<gamestate::event::ProjectileImpactHandler>());
	this->event_loop->add_event_handler(std::make_shared<gamestate::event::HealHandler>());
	this->event_loop->add_event_handler(apply_discrete_effect_handler);
	this->event_loop->add_event_handler(death_handler);
	this->event_loop->add_event_handler(std::make_shared<gamestate::event::ConstructionHandler>());
	this->economy_handler = std::make_shared<gamestate::event::EconomyActionHandler>(this->entity_factory);
	this->event_loop->add_event_handler(this->economy_handler);
	auto notify_trigger = [this](time::time_t at) {
		if (this->trigger_runtime and this->trigger_runtime->original_scenario()) {
			this->trigger_runtime->original_scenario()->changed(at);
		}
	};
	this->economy_handler->set_on_change(notify_trigger);
	this->event_loop->add_event_handler(std::make_shared<gamestate::event::GatherHandler>(
		[this](GameState &state, player_id_t owner, time::time_t at) {
            if (this->trigger_runtime and this->trigger_runtime->original_scenario()) {
                this->trigger_runtime->original_scenario()->changed(at);
                return;
            }
			if (owner != 0 or not this->trigger_runtime
			    or not state.get_entity_id_by_instance("GatheringTownCenter")) {
				return;
			}
			auto &mission = this->trigger_runtime->mission_state();
			const auto player = state.get_player(owner);
			if (player->has_enough("de2_base.data.util.resource.types.Food", 50)
			    and player->has_enough("de2_base.data.util.resource.types.Wood", 50)
			    and player->has_enough("de2_base.data.util.resource.types.Gold", 50)) {
				mission.set_objective_state("mission_02.stockpile", ::openage::scenario::trigger::ObjectiveState::COMPLETED);
				mission.declare_victory("stockpile_ready");
			}
			mission.notify_progress();
		}));
	this->event_loop->add_event_handler(this->removal_handler);
	this->event_loop->add_event_handler(wait_handler);
	this->event_loop->add_event_handler(waypoint_handler);
	this->event_loop->add_event_handler(movement_arrived_handler);
	this->event_loop->add_event_handler(group_move_handler);
	this->event_loop->add_event_handler(std::make_shared<naval::TransportHandler>(this->entity_factory, notify_trigger));
	this->event_loop->add_event_handler(std::make_shared<relic::RelicHandler>(this->entity_factory, notify_trigger));
	this->event_loop->add_event_handler(std::make_shared<relic::RelicIncomeHandler>(notify_trigger));
	this->event_loop->add_event_handler(std::make_shared<commerce::MarketExchangeHandler>(notify_trigger));
	this->event_loop->add_event_handler(std::make_shared<commerce::TradeHandler>(notify_trigger));
	this->event_loop->add_event_handler(std::make_shared<commerce::TributeHandler>(notify_trigger));
	this->event_loop->add_event_handler(std::make_shared<commerce::ResignHandler>(
		this->economy_handler,
		[this](player_id_t pid, const std::string &reason, time::time_t at) {
			if (this->trigger_runtime) {
				if (pid == 0) {
					this->trigger_runtime->mission_state().declare_defeat(reason);
				}
				if (auto original = this->trigger_runtime->original_scenario()) {
					original->changed(at);
				}
			}
		}));
}

void GameSimulation::wire_trigger_data(const std::string &mission_pack_dir) {
	// P4.3: feed the Mission Pack's trigger data into the runtime.
	// The pack was already read once inside Game::load_scenario (and
	// discarded); re-reading here is a one-time init cost that keeps
	// the change localized to GameSimulation (no Game/GameState header
	// changes to retain the pack). A read failure is logged and
	// downgraded to a triggerless runtime -- the simulation still
	// runs, it just never declares victory.
	if (not this->trigger_runtime or mission_pack_dir.empty()) {
		return;
	}
	gamestate::MissionPack pack;
	try {
		pack = gamestate::read_mission_pack(mission_pack_dir);
	}
	catch (const std::exception &e) {
		log::log(MSG(err) << "GameSimulation::wire_trigger_data: "
		                   << "could not re-read mission pack from '"
		                   << mission_pack_dir << "' (" << e.what()
		                   << "); trigger runtime will have no triggers");
		return;
	}

	// Data-driven triggers (empty for the Mission 1 reconstruction
	// until Path C unblocks the original scenario data).
	for (const auto &area : pack.areas) {
		this->trigger_runtime->add_area(area);
	}
    if (pack.original_scenario.is_object() and pack.original_scenario.has("mission")) {
        this->trigger_runtime->load_original(pack.original_scenario, this->entity_factory);
    }
	for (const auto &td : pack.triggers) {
		this->trigger_runtime->add_trigger(td);
	}

    if (auto original = this->trigger_runtime->original_scenario()) {
        if (this->economy_handler) {
            original->set_research_queued_fn([econ = this->economy_handler](player_id_t pid, const nyan::fqon_t &tech) {
                return econ->is_research_queued(pid, tech);
            });
        }
        original->initialize();
    }

	if (pack.source == "standard-game") {
		this->trigger_runtime->mission_state().set_instruction(
			"Destroy all opposing starting Town Centers and defend your own.");
	}
	if (pack.victory.kind == "resource-stockpile") {
		this->trigger_runtime->add_objective("mission_02.stockpile");
		this->trigger_runtime->mission_state().set_objective_state(
			"mission_02.stockpile", ::openage::scenario::trigger::ObjectiveState::ACTIVE);
	}

	if (not pack.victory.required_removals.empty()) {
		this->trigger_runtime->add_trigger(
			make_defeat_enemy_trigger_ir(pack.victory.required_removals));
	}

	log::log(MSG(info) << "GameSimulation::wire_trigger_data: "
	                   << "triggers=" << pack.triggers.size()
	                   << " (data) + " << (pack.victory.required_removals.empty() ? 0 : 1)
	                   << " (synthesized from required_removals)"
	                   << "; runtime trigger_count="
	                   << this->trigger_runtime->trigger_count());
}


void GameSimulation::register_trigger_handler() {
	// Use the event timestamp so movement checkpoints and removals are
	// evaluated in the same simulation timeline.
	if (not this->trigger_runtime) {
		return;
	}
	if (not this->removal_handler) {
		return;
	}
	this->removal_handler->add_observer(
		[this](openage::gamestate::entity_id_t target_id, time::time_t at) {
			this->trigger_runtime->notify_entity_removed(target_id, at);
		});
}


void GameSimulation::register_dynamic_occupancy_removal_observer() {
	// P4.4F Task 3: subscribe the Map's shared DynamicOccupancy to
	// game.removal so dead entities are cleared from the occupancy
	// table at the simulation level, INDEPENDENT of SelectionModel.
	// The SelectionModel also calls remove_entity (presenter-gated),
	// but headless / demo paths never construct a SelectionModel, so
	// without this observer dead entities would leave stale blockers
	// and the Move runtime would never let a new unit enter that
	// cell. Double-remove is safe (DynamicOccupancy::remove_entity
	// is idempotent -- no-op if the entity is not registered).
	//
	// The closure captures `this` and looks up the map lazily at
	// fire time (the map may be null in degenerate test paths; the
	// observer no-ops in that case). This mirrors the SelectionModel
	// observer's null-checked lookup chain.
	if (not this->removal_handler) {
		return;
	}
	this->removal_handler->add_observer(
		[this](openage::gamestate::entity_id_t removed_id) {
			if (not this->game) {
				return;
			}
			auto st = this->game->get_state();
			if (not st) {
				return;
			}
			auto m = st->get_map();
			if (not m) {
				return;
			}
			auto occ = m->get_dynamic_occupancy();
			if (occ) {
				occ->remove_entity(removed_id);
			}
			m->remove_static_obstacle(removed_id);
		});
}


bool GameSimulation::is_objective_finished() const {
	// P4.3: the runtime's MissionState is the single source of truth.
	return this->trigger_runtime
	       and this->trigger_runtime->mission_state().is_victory();
}

} // namespace openage::gamestate
