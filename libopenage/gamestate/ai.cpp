// Copyright 2026+ the openage authors. See copying.md for legal info.

module;

#include <algorithm>
#include <atomic>
#include <chrono>
#include <deque>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "assets/mod_manager.h"
#include "coord/tile.h"
#include "error/error.h"
#include "event/event_loop.h"
#include "gamestate/component/api/attack.h"
#include "gamestate/component/api/build.h"
#include "gamestate/component/api/live.h"
#include "gamestate/component/api/move.h"
#include "gamestate/component/internal/command_queue.h"
#include "gamestate/component/internal/commands/types.h"
#include "gamestate/component/internal/ownership.h"
#include "gamestate/component/internal/position.h"
#include "gamestate/component/types.h"
#include "gamestate/event/apply_discrete_effect.h"
#include "gamestate/event/attack.h"
#include "gamestate/event/economy_action.h"
#include "gamestate/event/send_command.h"
#include "gamestate/game_entity.h"
#include "gamestate/game_state.h"
#include "gamestate/map.h"
#include "gamestate/player.h"
#include "gamestate/terrain.h"
#include "gamestate/terrain_factory.h"
#include "log/log.h"
#include "scenario/static_occupancy_grid.h"
#include "scenario/trigger/mission_state.h"
#include "scenario/trigger/trigger_definition.h"
#include "scenario/trigger/trigger_runtime.h"
#include "testing/testing.h"
#include "util/json_minimal.h"
#include "util/path.h"

export module openage.gamestate.ai;

import nyan;
export import openage.gamestate.ai.types;
import openage.gamestate.ai.telemetry;
import openage.gamestate.ai.checkpoint;
import openage.gamestate.ai.blackboard;
import openage.gamestate.ai.commerce;
import openage.gamestate.ai.mission;
import openage.gamestate.ai.economy;
import openage.gamestate.ai.military;
import openage.gamestate.ai.policy;
import openage.gamestate.commerce;

namespace openage::gamestate::ai {
namespace {

using component::component_t;
using component::command::command_t;

class Controller final : public openage::event::OnceEventHandler {
public:
	Controller(Profile settings,
	           std::shared_ptr<event::EconomyActionHandler> production,
	           const std::set<player_id_t> &computer_players,
	           std::shared_ptr<openage::scenario::trigger::TriggerRuntime> triggers = nullptr,
	           std::optional<MissionPlan> mission_plan = std::nullopt,
	           bool replacement = false) :
		OnceEventHandler{"game.ai." + std::to_string(settings.player) + (replacement ? ".takeover" : "")},
		settings{std::move(settings)},
		production{std::move(production)},
		budget{this->settings.actions_per_minute, this->settings.actions_per_second},
		random{this->settings.seed},
		policy{make_policy(this->settings)},
		computer_players{computer_players},
		telemetry{this->settings.player, std::string{strategy_name(this->settings.strategy)}},
		triggers{std::move(triggers)},
		mission{mission_plan
		            ? std::optional<MissionDirector>{std::in_place, this->settings.player, std::move(*mission_plan)}
		            : std::nullopt} {
		ENSURE(this->production != nullptr, "AI Controller requires a non-null EconomyActionHandler.");
		ENSURE(this->policy != nullptr, "AI Controller requires a non-null StrategyPolicy.");
	}

	void setup_event(const std::shared_ptr<openage::event::Event> &, const std::shared_ptr<openage::event::State> &) override {}
	time::time_t predict_invoke_time(const std::shared_ptr<openage::event::EventEntity> &,
	                                 const std::shared_ptr<openage::event::State> &,
	                                 const time::time_t &at) override {
		return at;
	}

	void invoke(openage::event::EventLoop &loop, const std::shared_ptr<openage::event::EventEntity> &target, const std::shared_ptr<openage::event::State> &state, const time::time_t &at, const param_map &params) override {
		if (this->released) {
			return;
		}
		if (params.check_type<std::string>("recorded")) {
			this->replay(params.get("recorded", std::string{}), loop, target, state);
			return;
		}
		const auto started = std::chrono::steady_clock::now();
		const auto cpu_started = thread_cpu_us();
		const auto game = std::static_pointer_cast<GameState>(state);
		ENSURE(game != nullptr, "AI invoke requires non-null GameState.");
		ENSURE(game->get_map() != nullptr, "AI invoke requires non-null Map.");
		if (game->get_player(this->settings.player)->is_eliminated()) {
			this->pending.reset();
			return;
		}
		if (not params.get("replay", false) and this->mission
		    and this->mission->is_mission_ended(this->triggers.get())) {
			this->pending.reset();
			return;
		}
		const std::set<entity_id_t> *leased = nullptr;
		if (this->mission) {
			leased = &this->mission->refresh_leases(this->triggers.get());
		}

		const auto ms = (at.get_raw_value() * 1000) / time::time_t{1}.get_raw_value();
		if (not this->pending and not params.get("replay", false)
		    and this->policy->uses_adaptive_scheduling()) {
			const int64_t ready_ms = this->budget.next_available_ms(ms);
			if (ms + this->settings.reaction_ms < ready_ms) {
				const int64_t wake_ms = std::max<int64_t>(ms + 250, ready_ms - this->settings.reaction_ms);
				loop.create_event(this->id(), target, state,
				                  time::time_t::from_double(wake_ms / 1000.0));
				const auto finished = std::chrono::steady_clock::now();
				const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(finished - started).count();
				this->telemetry.record_invoke(elapsed, elapsed_cpu_us(cpu_started));
				return;
			}
		}

		std::shared_ptr<const VisibilitySnapshot> view;
		bool vis_recomputed = false;
		bool econ_recomputed = false;
		{
			Telemetry::ScopedPhase timer{this->telemetry, PerfPhase::SyncWorld};
			if (game->is_fog_enabled()) {
				if (this->pending) {
					const auto &kind = this->pending->kind;
				if (kind == "ATTACK" or kind == "GATHER" or kind == "TRADE"
				    or game->visibility(this->settings.player) == nullptr) {
						vis_recomputed = game->ensure_visibility_for_player(
							this->settings.player, at, time::time_t::zero());
					}
				}
				else {
					vis_recomputed = game->ensure_visibility_for_player(
						this->settings.player, at, this->policy->visibility_max_age());
				}
				view = game->visibility(this->settings.player);
			}
			else {
				vis_recomputed = true;
				auto visible = std::make_shared<VisibilitySnapshot>();
				const auto size = game->get_map()->get_size();
				visible->width = size[0];
				visible->height = size[1];
				visible->tiles.assign(size[0] * size[1], TileVisibility::Visible);
				visible->explored_tiles = visible->tiles.size();
				for (const auto &[id, entity] : game->get_game_entities()) {
					if (entity->has_component(component_t::OWNERSHIP) and entity->has_component(component_t::POSITION)
					    and not entity->is_embarked() and (not entity->is_dead() or entity->is_harvestable_carcass())) {
						const auto pos = position_of(*entity, at);
						visible->entities.push_back({id, owner_of(*entity, at), pos.ne.to_double(), pos.se.to_double()});
					}
				}
				std::ranges::sort(visible->entities, {}, &VisibleEntity::id);
				view = std::move(visible);
			}
			econ_recomputed = game->ensure_player_population_updated(at);
		}
		this->telemetry.record_visibility_sync(vis_recomputed);
		this->telemetry.record_economy_sync(econ_recomputed);
		if (not view) {
			throw Error{MSG(err) << "AI requires a visibility snapshot; enable fog observation"};
		}

		bool resign_submitted = false;
		if (this->pending) {
			Telemetry::ScopedPhase timer{this->telemetry, PerfPhase::Submit};
			const auto order = *this->pending;
			this->pending.reset();
			const auto actors = order.all_actors();
			std::optional<DispatchReason> reject_reason;
			if (actors.empty() and not order.is_player_order()) {
				reject_reason = DispatchReason::RejectStaleEntity;
			}
			else {
				for (const auto actor_id : actors) {
					if (this->settings.protected_units.contains(actor_id)
					    or (leased != nullptr and leased->contains(actor_id))) {
						reject_reason = DispatchReason::RejectProtected;
						break;
					}
					if (not game->has_game_entity(actor_id) or game->get_game_entity(actor_id)->is_dead()) {
						reject_reason = DispatchReason::RejectStaleEntity;
						break;
					}
					if (owner_of(*game->get_game_entity(actor_id), at) != this->settings.player) {
						reject_reason = DispatchReason::RejectNotOwned;
						break;
					}
				}
			}
			const bool requires_visible_target = order.kind == "ATTACK" or order.kind == "GATHER" or order.kind == "TRADE";
			if (not reject_reason and requires_visible_target) {
				if (not game->has_game_entity(order.target) or not view->contains(order.target)) {
					reject_reason = DispatchReason::RejectFogHidden;
				}
			}
			if (not reject_reason and order.kind == "TRIBUTE"
			    and not commerce::is_active_ally(*game, this->settings.player, order.recipient)) {
				reject_reason = DispatchReason::RejectActionDisallowed;
			}
			if (not reject_reason and order.kind == "TRADE"
			    and not commerce::is_active_ally(*game, this->settings.player, owner_of(*game->get_game_entity(order.target), at))) {
				reject_reason = DispatchReason::RejectActionDisallowed;
			}
			if (not reject_reason and not this->budget.consume(ms)) {
				reject_reason = DispatchReason::RejectBudget;
			}

			if (not reject_reason) {
				for (const auto actor_id : actors) {
					ENSURE(not this->settings.protected_units.contains(actor_id)
					           and (leased == nullptr or not leased->contains(actor_id)),
					       "AI attempted to command protected entity.");
					ENSURE(owner_of(*game->get_game_entity(actor_id), at) == this->settings.player,
					       "AI attempted to command entity not owned by player.");
				}
				ENSURE(not requires_visible_target or view->contains(order.target),
				       "AI attempted to target entity outside fog visibility.");
				ENSURE(this->budget.verify_invariants(ms),
				       "AI ActionBudget invariant violated.");

				DispatchOutcome outcome{true, DispatchReason::Accepted, {}};
				if (order.kind == "PRODUCE" or order.kind == "BUILD") {
					const auto before_fb = game->action_feedback_event(this->settings.player);
					if (order.kind == "BUILD" and order.target != 0 and order.option.empty()) {
						for (const auto builder_id : actors) {
							this->production->invoke(loop, target, state, at, {
								{"actor", builder_id},
								{"site", order.target},
								{"issuer", this->settings.player},
							});
						}
					}
					else if (order.kind == "BUILD") {
						this->production->invoke(loop, target, state, at, {
							{"actor", actors.front()},
							{"option", order.option},
							{"position", order.destination},
							{"builders", actors},
							{"issuer", this->settings.player},
						});
					}
					else {
						this->production->invoke(loop, target, state, at, {
							{"actor", actors.front()},
							{"option", order.option},
							{"position", order.destination},
							{"issuer", this->settings.player},
						});
					}
					const auto after_fb = game->action_feedback_event(this->settings.player);
					if (after_fb.seq > before_fb.seq and after_fb.is_error) {
						outcome = DispatchOutcome{false, classify_feedback_error(after_fb.message), after_fb.message};
					}
				}
				else if (order.kind == "TRADE") {
					loop.create_event("game.trade", target, state, at, {
						{"trader_id", actors.front()},
						{"target_post_id", order.target},
						{"issuer", this->settings.player},
						{"allied_only", true},
					});
				}
				else if (order.kind == "TRIBUTE") {
					loop.create_event("game.tribute", target, state, at, {
						{"sender", this->settings.player},
						{"receiver", order.recipient},
						{"resource", order.option},
						{"amount", order.amount},
						{"allied_only", true},
					});
				}
				else if (order.kind == "RESIGN") {
					loop.create_event("game.resign", target, state, at, {
						{"player", this->settings.player},
						{"reason", std::string{"ai_resigned"}},
					});
					resign_submitted = true;
				}
				else if (order.kind == "MARKET_BUY" or order.kind == "MARKET_SELL") {
					loop.create_event("game.market_exchange", target, state, at, {
						{"player", this->settings.player},
						{"commodity", order.option},
						{"buy", order.kind == "MARKET_BUY"},
					});
				}
				else {
					const auto kind = order.kind == "ATTACK" ? command_t::ATTACK
					                : order.kind == "GATHER" ? command_t::GATHER
					                                         : command_t::MOVE;
					event::SendCommandHandler commands;
					commands.invoke(loop, target, state, at, {
						{"type", kind},
						{"entity_ids", actors},
						{"target_id", order.target},
						{"target", order.destination},
						{"issuer", this->settings.player},
					});
				}
				this->telemetry.record_dispatch(order.kind, outcome.reason);
				this->policy->on_dispatch(order, outcome, at);
				if (not outcome.accepted) {
					log::log(DBG << "AI dispatch feedback reject player=" << this->settings.player
					             << " kind=" << order.kind << " actor=" << actors.front()
					             << " reason=" << dispatch_reason_name(outcome.reason)
					             << " detail=" << outcome.detail);
				}

				this->policy->on_order_committed(order, *game, at);
				std::ostringstream line;
				line << "AI ms=" << ms << " player=" << this->settings.player << " seq=" << ++this->sequence
				     << " time=" << at.get_raw_value() << " " << order.kind
				     << " actor=" << (actors.empty() ? order.actor : actors.front())
				     << " target=" << order.target << " option=" << order.option
				     << " ne=" << order.destination.ne.get_raw_value()
				     << " se=" << order.destination.se.get_raw_value();
				if (order.kind == "TRIBUTE") {
					line << " recipient=" << order.recipient << " amount=" << order.amount;
				}
				if (actors.size() > 1) {
					line << " actors=";
					for (size_t i = 0; i < actors.size(); ++i) {
						if (i > 0) {
							line << ",";
						}
						line << actors[i];
					}
				}
				line << "\n";
				this->lines.push_back(line.str());
				if (this->lines.size() > static_cast<size_t>(this->settings.max_orders)) {
					this->lines.pop_front();
				}
				log::log(DBG << "AI player=" << this->settings.player << " order=" << order.kind
				             << " actor=" << (actors.empty() ? order.actor : actors.front()));
			}
			else {
				const DispatchOutcome outcome{
					false, *reject_reason, std::string{dispatch_reason_name(*reject_reason)},
				};
				this->telemetry.record_dispatch(order.kind, *reject_reason);
				this->policy->on_dispatch(order, outcome, at);
				log::log(DBG << "AI dispatch skipped player=" << this->settings.player
				             << " kind=" << order.kind
				             << " actor=" << (actors.empty() ? order.actor : actors.front())
				             << " reason=" << outcome.detail);
			}
		}
		else {
			{
				Telemetry::ScopedPhase timer{this->telemetry, PerfPhase::Observe};
				build_observation(*game, *view, this->settings, at, this->observation, leased);
				this->telemetry.record_observation(this->observation.owned_scanned, this->observation.visible_scanned);
			}
			if (this->mission) {
				Telemetry::ScopedPhase timer{this->telemetry, PerfPhase::ThreatMission};
				this->mission->evaluate(*game, this->triggers.get(), this->observation, at);
			}
			PolicyContext ctx{
				this->settings,
				*game,
				*view,
				this->observation,
				*this->production,
				this->telemetry,
				this->random,
				this->computer_players,
				at,
				this->mission ? &*this->mission : nullptr,
			};
			this->pending = this->policy->choose(ctx);
			if (this->pending) {
				this->telemetry.record_proposal(this->pending->kind);
			}
		}
		if (not params.get("replay", false) and not resign_submitted) {
			int64_t delay = this->settings.reaction_ms;
			const uint64_t epoch = game->get_structure_epoch();
			if (this->pending) {
				this->consecutive_idle = 0;
				this->last_seen_epoch = epoch;
				delay = this->settings.reaction_ms;
			}
			else {
				if (epoch != this->last_seen_epoch) {
					this->consecutive_idle = 0;
					this->last_seen_epoch = epoch;
				}
				else {
					++this->consecutive_idle;
				}
				delay = this->policy->next_idle_delay_ms(this->consecutive_idle);
			}
			loop.create_event(this->id(), target, state,
			                  at + time::time_t::from_double(delay / 1000.0));
		}
		const auto finished = std::chrono::steady_clock::now();
		const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(finished - started).count();
		this->telemetry.record_invoke(elapsed, elapsed_cpu_us(cpu_started));
		if (finished - this->report_at >= std::chrono::seconds{10}) {
			log::log(INFO << this->telemetry.format_periodic_perf(this->sequence));
			this->report_at = finished;
		}
	}

	void replay(const std::string &line, openage::event::EventLoop &loop, const std::shared_ptr<openage::event::EventEntity> &target, const std::shared_ptr<openage::event::State> &state) {
		std::istringstream input{line};
		std::string word;
		std::map<std::string, std::string> fields;
		Order order;
		while (input >> word) {
			const auto split = word.find('=');
			if (split != std::string::npos) {
				fields.emplace(word.substr(0, split), word.substr(split + 1));
			}
			else if (word != "AI") {
				order.kind = word;
			}
		}
		if (std::stoull(fields.at("player")) != this->settings.player
		    or std::stoll(fields.at("seq")) != this->sequence + 1
		    or (order.kind != "ATTACK" and order.kind != "MOVE" and order.kind != "GATHER"
		        and order.kind != "PRODUCE" and order.kind != "BUILD" and order.kind != "TRADE"
		        and not order.is_player_order())) {
			throw Error{MSG(err) << "Invalid recorded AI operation"};
		}
		if (fields.contains("actors")) {
			const auto &raw_actors = fields.at("actors");
			size_t pos = 0;
			while (pos <= raw_actors.size()) {
				const auto comma = raw_actors.find(',', pos);
				const auto token = comma == std::string::npos
				                       ? raw_actors.substr(pos)
				                       : raw_actors.substr(pos, comma - pos);
				if (token.empty()) {
					throw Error{MSG(err) << "Invalid actors list in recorded AI operation"};
				}
				order.actors.push_back(std::stoull(token));
				if (comma == std::string::npos) {
					break;
				}
				pos = comma + 1;
			}
			if (order.actors.empty()) {
				throw Error{MSG(err) << "Empty actors list in recorded AI operation"};
			}
			order.actor = order.actors.front();
		}
		else {
			order.actor = std::stoull(fields.at("actor"));
		}
		order.target = std::stoull(fields.at("target"));
		order.option = fields.at("option");
		if (order.kind == "TRIBUTE") {
			order.recipient = std::stoull(fields.at("recipient"));
			order.amount = std::stoll(fields.at("amount"));
			ENSURE(order.amount > 0, "Recorded AI tribute amount must be positive.");
		}
		order.destination = coord::phys3{
			coord::phys_t::from_raw_value(std::stoll(fields.at("ne"))),
			coord::phys_t::from_raw_value(std::stoll(fields.at("se"))),
			0,
		};
		const auto at = time::time_t::from_raw_value(std::stoll(fields.at("time")));
		this->pending = order;
		const auto before = this->sequence;
		this->invoke(loop, target, state, at, {{"replay", true}});
		if (this->sequence != before + 1) {
			throw Error{MSG(err) << "Recorded AI operation failed validation during replay"};
		}
	}

	void release() {
		this->released = true;
		this->pending.reset();
	}

	bool active() const {
		return not this->released;
	}

	void set_computer_players(const std::set<player_id_t> &players) {
		this->computer_players = players;
	}

	player_id_t player_id() const {
		return this->settings.player;
	}

	std::string save_checkpoint(const openage::event::EventLoop &loop) {
		std::vector<std::pair<time::time_t, std::string>> wakeups;
		for (const auto &scheduled : loop.get_queue().get_event_queue().get_sorted_events()) {
			if (scheduled->get_eventhandler().get() == this and not scheduled->get_entity().expired()) {
				wakeups.emplace_back(scheduled->get_time(), scheduled->get_params().get("recorded", std::string{}));
			}
		}
		auto plan = this->mission ? std::optional{this->mission->checkpoint_plan()} : std::nullopt;
		CheckpointArchive<false> out;
		out(this->settings, plan, this->random, this->budget, this->sequence,
		    this->consecutive_idle, this->pending, this->lines, wakeups);
		if (this->mission) {
			this->mission->checkpoint(out);
		}
		this->policy->save_checkpoint(out);
		return out.finish();
	}

	static std::pair<std::shared_ptr<Controller>, std::vector<std::pair<time::time_t, std::string>>> load_checkpoint(
		std::string_view bytes, time::time_t shift, const GameState &game,
		const std::map<entity_id_t, entity_id_t> &ids,
		const std::shared_ptr<event::EconomyActionHandler> &production,
		const std::shared_ptr<openage::scenario::trigger::TriggerRuntime> &triggers) {
		CheckpointArchive<true> in{bytes, shift};
		Profile settings;
		std::optional<MissionPlan> plan;
		in(settings, plan);
		ENSURE(game.get_players().contains(settings.player) and not game.get_player(settings.player)->is_gaia
		           and settings.actions_per_minute >= 1 and settings.actions_per_minute <= 600
		           and settings.actions_per_second >= 1 and settings.actions_per_second <= 9
		           and settings.reaction_ms >= 100 and settings.reaction_ms <= 60000
		           and settings.max_orders >= 1 and settings.max_orders <= 100000,
		       "Invalid saved AI profile");
		std::set<entity_id_t> protected_units;
		for (const auto unit : settings.protected_units) {
			if (const auto found = ids.find(unit); found != ids.end()) {
				protected_units.insert(found->second);
			}
		}
		settings.protected_units = std::move(protected_units);
		auto controller = std::make_shared<Controller>(std::move(settings), production, std::set<player_id_t>{},
		                                               triggers, std::move(plan));
		std::vector<std::pair<time::time_t, std::string>> wakeups;
		in(controller->random, controller->budget, controller->sequence, controller->consecutive_idle,
		   controller->pending, controller->lines, wakeups);
		if (controller->mission) {
			controller->mission->checkpoint(in);
			controller->mission->remap_checkpoint(ids);
		}
		controller->policy->load_checkpoint(in, ids);
		if (controller->pending) {
			const auto remap = [&ids](entity_id_t id) {
				const auto found = ids.find(id);
				return found == ids.end() ? std::numeric_limits<entity_id_t>::max() : found->second;
			};
			auto &pending = *controller->pending;
			pending.actor = remap(pending.actor);
			pending.target = remap(pending.target);
			for (auto &actor : pending.actors) {
				actor = remap(actor);
			}
		}
		in.finish();
		return {std::move(controller), std::move(wakeups)};
	}

	std::string trace() const {
		std::ostringstream out;
		if (this->settings.strategy == StrategyKind::Baseline) {
			out << "AI_PROFILE version=1 player=" << this->settings.player << " seed=" << this->settings.seed
			    << " apm=" << this->settings.actions_per_minute << " aps=" << this->settings.actions_per_second
			    << " reaction_ms=" << this->settings.reaction_ms << " economy=" << this->settings.economy
			    << " construction=" << this->settings.construction << " research=" << this->settings.research
			    << " scouting=" << this->settings.scouting << " defense=" << this->settings.defense
			    << " attacks=" << this->settings.attacks << " retreat=" << this->settings.retreat
			    << " workers=" << this->settings.workers << " army=" << this->settings.army
			    << " dropped=" << this->sequence - static_cast<int64_t>(this->lines.size()) << "\n";
		}
		else {
			out << "AI_PROFILE version=2 strategy=" << strategy_name(this->settings.strategy)
			    << " player=" << this->settings.player << " seed=" << this->settings.seed
			    << " apm=" << this->settings.actions_per_minute << " aps=" << this->settings.actions_per_second
			    << " reaction_ms=" << this->settings.reaction_ms << " economy=" << this->settings.economy
			    << " construction=" << this->settings.construction << " research=" << this->settings.research
			    << " scouting=" << this->settings.scouting << " defense=" << this->settings.defense
			    << " attacks=" << this->settings.attacks << " retreat=" << this->settings.retreat
			    << " workers=" << this->settings.workers << " army=" << this->settings.army
			    << " dropped=" << this->sequence - static_cast<int64_t>(this->lines.size()) << "\n";
		}
		for (const auto &line : this->lines) {
			out << line;
		}
		return out.str();
	}

	std::string perf_json() const {
		return this->telemetry.to_json();
	}

private:
	Profile settings;
	std::shared_ptr<event::EconomyActionHandler> production;
	ActionBudget budget;
	uint64_t random;
	std::unique_ptr<StrategyPolicy> policy;
	std::set<player_id_t> computer_players;
	WorldObservation observation;
	Telemetry telemetry;
	int64_t sequence = 0;
	int consecutive_idle = 0;
	uint64_t last_seen_epoch = 0;
	std::atomic<bool> released{false};
	std::optional<Order> pending;
	std::deque<std::string> lines;
	std::chrono::steady_clock::time_point report_at{std::chrono::steady_clock::now()};
	std::shared_ptr<openage::scenario::trigger::TriggerRuntime> triggers;
	std::optional<MissionDirector> mission;
};

} // namespace
} // namespace openage::gamestate::ai

export namespace openage::gamestate::ai {

/** Attach only explicitly configured players; existing scenario behavior is unchanged otherwise. */
std::vector<std::shared_ptr<openage::event::EventHandler>> configure(
	const std::string &json,
	const std::shared_ptr<openage::event::EventLoop> &loop,
	const std::shared_ptr<openage::event::EventEntity> &target,
	const std::shared_ptr<GameState> &state,
	const std::shared_ptr<event::EconomyActionHandler> &production,
	std::shared_ptr<openage::scenario::trigger::TriggerRuntime> triggers = nullptr,
	bool replacement = false,
	std::optional<player_id_t> resumed_human = std::nullopt) {
	const auto parsed = util::json::parse(json);
	const auto &config = parsed.has("ai") ? parsed.at("ai") : parsed;
	if (not config.is_object() or not config.at("players").is_array()) {
		throw Error{MSG(err) << "AI configuration requires a players array"};
	}
	for (const auto &[key, value] : config.as_object()) {
		(void)value;
		if (key != "players" and key != "population_limit") {
			throw Error{MSG(err) << "Unknown AI configuration field: " << key};
		}
	}
	if (replacement) {
		ENSURE(not config.has("population_limit") and not parsed.has("ai_replay_operations"),
		       "Replacement AI configuration accepts player profiles only");
	}
	std::vector<std::shared_ptr<openage::event::EventHandler>> result;
	std::set<player_id_t> players;
	std::vector<Profile> profiles;
	std::map<player_id_t, MissionPlan> mission_plans;
	for (const auto &entry : config.at("players").as_array()) {
		if (not parse_flag(entry, "enabled", true)) {
			continue;
		}
		auto settings = parse_profile(entry);
		if (resumed_human) {
			if (settings.player == *resumed_human) {
				continue;
			}
			ENSURE(not entry.has("mission"), "AI mission plans require live scenario instance bindings");
		}
		if (entry.has("protected_instances")) {
			if (not entry.at("protected_instances").is_array()) {
				throw Error{MSG(err) << "protected_instances must be an array"};
			}
			ENSURE(not resumed_human or entry.at("protected_instances").as_array().empty(),
			       "AI protected instances require live scenario instance bindings");
			for (const auto &name : entry.at("protected_instances").as_array()) {
				const auto id = state->get_entity_id_by_instance(name.as_string());
				if (not id) {
					throw Error{MSG(err) << "Unknown protected scenario instance: " << name.as_string()};
				}
				settings.protected_units.insert(*id);
			}
		}
		if (not state->get_players().contains(settings.player) or state->get_player(settings.player)->is_gaia
		    or not players.insert(settings.player).second) {
			throw Error{MSG(err) << "AI requires distinct existing non-Gaia player IDs"};
		}
		if (entry.has("mission")) {
			mission_plans.emplace(settings.player, parse_mission_plan(entry.at("mission"), state.get()));
		}
		log::log(INFO << "AI configured player=" << settings.player
		              << " strategy=" << strategy_name(settings.strategy)
		              << " apm=" << settings.actions_per_minute
		              << " aps=" << settings.actions_per_second
		              << " reaction_ms=" << settings.reaction_ms);
		profiles.push_back(std::move(settings));
	}
	std::ranges::sort(profiles, {}, &Profile::player);
	for (auto &settings : profiles) {
		std::optional<MissionPlan> mission_plan;
		if (const auto it = mission_plans.find(settings.player); it != mission_plans.end()) {
			mission_plan = std::move(it->second);
		}
		result.push_back(std::make_shared<Controller>(
			std::move(settings), production, players, triggers, std::move(mission_plan), replacement));
	}
	if (replacement) {
		return result;
	}
	if (config.has("population_limit")) {
		state->set_population_limit(config.at("population_limit").as_int());
	}
	for (const auto &handler : result) {
		loop->add_event_handler(handler);
		if (not parsed.has("ai_replay_operations")) {
			loop->create_event(handler, target, state, time::time_t::zero());
		}
		else {
			for (const auto &record : parsed.at("ai_replay_operations").as_array()) {
				const auto line = record.as_string();
				const auto player_start = line.find("player=");
				const auto time_start = line.find("time=");
				if (player_start == std::string::npos or time_start == std::string::npos) {
					throw Error{MSG(err) << "Recorded AI operation lacks a player or exact time"};
				}
				if (std::stoull(line.substr(player_start + 7)) == std::dynamic_pointer_cast<Controller>(handler)->player_id()) {
					loop->create_event(handler, target, state, time::time_t::from_raw_value(std::stoll(line.substr(time_start + 5))), {{"recorded", line}});
				}
			}
		}
	}
	return result;
}

/** Stop the selected AI from submitting future orders, preserving issued game orders. */
void release_player(const std::vector<std::shared_ptr<openage::event::EventHandler>> &controllers,
                    player_id_t player) {
	for (const auto &handler : controllers) {
		const auto controller = std::static_pointer_cast<Controller>(handler);
		if (controller->player_id() == player) {
			controller->release();
		}
	}
}

/** Check whether an installed controller can still issue orders. */
bool has_active_players(const std::vector<std::shared_ptr<openage::event::EventHandler>> &controllers) {
	return std::ranges::any_of(controllers, [](const auto &handler) {
		return std::static_pointer_cast<Controller>(handler)->active();
	});
}

/** Encode controller state and queued wakeups at the settled event boundary. */
std::string save_checkpoint(const std::vector<std::shared_ptr<openage::event::EventHandler>> &controllers,
                            const openage::event::EventLoop &loop) {
	std::vector<std::string> entries;
	for (const auto &handler : controllers) {
		const auto controller = std::static_pointer_cast<Controller>(handler);
		if (controller->active()) {
			entries.push_back(controller->save_checkpoint(loop));
		}
	}
	if (entries.empty()) {
		return {};
	}
	CheckpointArchive<false> out;
	out(entries);
	return out.finish();
}

/** Restore controllers against the loaded world before their next decisions are dispatched. */
std::vector<std::shared_ptr<openage::event::EventHandler>> load_checkpoint(
	std::string_view bytes, time::time_t shift, const std::map<entity_id_t, entity_id_t> &ids,
	const std::shared_ptr<openage::event::EventLoop> &loop,
	const std::shared_ptr<openage::event::EventEntity> &target,
	const std::shared_ptr<GameState> &state,
	const std::shared_ptr<event::EconomyActionHandler> &production,
	const std::shared_ptr<openage::scenario::trigger::TriggerRuntime> &triggers) {
	std::vector<std::string> entries;
	if (not bytes.empty()) {
		CheckpointArchive<true> in{bytes};
		in(entries);
		in.finish();
	}
	std::set<player_id_t> players;
	std::vector<std::shared_ptr<openage::event::EventHandler>> controllers;
	std::vector<std::vector<std::pair<time::time_t, std::string>>> wakeups;
	for (const auto &entry : entries) {
		auto [controller, scheduled] = Controller::load_checkpoint(entry, shift, *state, ids, production, triggers);
		ENSURE(players.insert(controller->player_id()).second, "Duplicate AI checkpoint seat");
		controllers.push_back(std::move(controller));
		wakeups.push_back(std::move(scheduled));
	}
	for (size_t i = 0; i < controllers.size(); ++i) {
		const auto controller = std::static_pointer_cast<Controller>(controllers[i]);
		controller->set_computer_players(players);
		loop->replace_event_handler(controller);
		for (const auto &[at, recorded] : wakeups[i]) {
			const auto params = recorded.empty() ? openage::event::EventHandler::param_map{} :
			                                      openage::event::EventHandler::param_map{{"recorded", recorded}};
			loop->create_event(controller, target, state, at, params);
		}
	}
	return controllers;
}

/** Retire checkpoint predecessors while their already queued events drain. */
void release_all(const std::vector<std::shared_ptr<openage::event::EventHandler>> &controllers) {
	for (const auto &handler : controllers) {
		std::static_pointer_cast<Controller>(handler)->release();
	}
}

/** Attach new controllers at the branch point and retire their predecessors. */
void activate_replacements(
	const std::vector<std::shared_ptr<openage::event::EventHandler>> &originals,
	const std::vector<std::shared_ptr<openage::event::EventHandler>> &replacements,
	player_id_t human,
	const std::shared_ptr<openage::event::EventLoop> &loop,
	const std::shared_ptr<openage::event::EventEntity> &target,
	const std::shared_ptr<GameState> &state,
	time::time_t at) {
	std::set<player_id_t> players;
	for (const auto &handler : replacements) {
		const auto player = std::static_pointer_cast<Controller>(handler)->player_id();
		if (player != human) {
			release_player(originals, player);
			players.insert(player);
		}
	}
	for (const auto &handler : originals) {
		const auto controller = std::static_pointer_cast<Controller>(handler);
		if (controller->active()) {
			players.insert(controller->player_id());
		}
	}
	for (const auto &handler : originals) {
		std::static_pointer_cast<Controller>(handler)->set_computer_players(players);
	}
	for (const auto &handler : replacements) {
		const auto controller = std::static_pointer_cast<Controller>(handler);
		if (controller->player_id() == human) {
			controller->release();
		}
		else {
			controller->set_computer_players(players);
			loop->create_event(handler, target, state, at);
		}
	}
}

/** Bounded canonical operation log; callers compare independent player streams in ID order. */
std::string snapshot(const std::vector<std::shared_ptr<openage::event::EventHandler>> &controllers,
                     const GameState &game,
                     time::time_t at) {
	std::ostringstream out;
	for (const auto &handler : controllers) {
		const auto player = std::dynamic_pointer_cast<Controller>(handler)->player_id();
		const auto economy = game.player_economy(player);
		out << "AI_STATE player=" << player << " wood=" << economy.wood << " food=" << economy.food
		    << " gold=" << economy.gold << " stone=" << economy.stone << " pop=" << economy.population
		    << "/" << economy.population_capacity << "\n";
		std::vector<entity_id_t> ids;
		for (const auto &[id, entity] : game.get_game_entities()) {
			if (owner_of(*entity, at) == player and not entity->is_dead() and entity->has_component(component_t::POSITION)) {
				ids.push_back(id);
			}
		}
		std::ranges::sort(ids);
		for (const auto id : ids) {
			const auto &entity = game.get_game_entity(id);
			const auto pos = position_of(*entity, at);
			const auto live = entity->try_get_component_as<component::Live>(component_t::LIVE);
			out << "AI_UNIT id=" << id << " type=" << entity->definition << " ne=" << pos.ne.get_raw_value()
			    << " se=" << pos.se.get_raw_value() << " hp="
			    << (live ? live->get_attribute_value(at, "de2_base.data.util.attribute.types.Health").value_or(-1) : -1) << "\n";
		}
	}
	return out.str();
}

std::string trace(const std::vector<std::shared_ptr<openage::event::EventHandler>> &controllers) {
	std::string result;
	for (const auto &handler : controllers) {
		result += std::dynamic_pointer_cast<Controller>(handler)->trace();
	}
	return result;
}

std::string perf_report(const std::vector<std::shared_ptr<openage::event::EventHandler>> &controllers) {
	std::ostringstream out;
	out << "{\"players\":[";
	bool first = true;
	for (const auto &handler : controllers) {
		const auto controller = std::static_pointer_cast<Controller>(handler);
		if (not controller->active()) {
			continue;
		}
		if (not first) {
			out << ",";
		}
		first = false;
		out << controller->perf_json();
	}
	out << "]}";
	return out.str();
}

namespace tests {

void action_limits() {
	TESTTHROWS(ActionBudget(0, 1));
	TESTTHROWS(ActionBudget(1, 0));
	const auto zero_actor_order = Order{"PRODUCE", 0, {}, 0, "opt"}.all_actors();
	TESTEQUALS(zero_actor_order.size(), size_t{1});
	TESTEQUALS(zero_actor_order.front(), entity_id_t{0});
	TESTEQUALS(Order{.kind = "RESIGN"}.all_actors().empty(), true);
	Player player{0, nullptr};
	player.set_allowed_actions({"villager"});
	TESTEQUALS(player.allows_action("villager"), true);
	TESTEQUALS(player.allows_action("foreign_unique_unit"), false);
	player.disable_action("villager");
	TESTEQUALS(player.allows_action("villager"), false);
	ActionBudget budget{48, 2};
	TESTEQUALS(budget.consume(0), true);
	TESTEQUALS(budget.verify_invariants(0), true);
	TESTEQUALS(budget.consume(0), false);
	TESTEQUALS(budget.consume(1000), false);
	TESTEQUALS(budget.consume(1250), true);
	TESTEQUALS(budget.verify_invariants(1250), true);
	TESTEQUALS(budget.consume(2500), true);
	TESTEQUALS(budget.verify_invariants(2500), true);
	ActionBudget burst{600, 2};
	TESTEQUALS(burst.next_available_ms(0), 0);
	TESTEQUALS(burst.consume(0), true);
	TESTEQUALS(burst.consume(100), true);
	TESTEQUALS(burst.consume(200), false);
	const int64_t ready_ms = burst.next_available_ms(200);
	TESTEQUALS(ready_ms, 1000);
	TESTEQUALS(burst.consume(ready_ms), true);
	TESTEQUALS(burst.verify_invariants(1000), true);

	ActionBudget per_min{2, 2};
	TESTEQUALS(per_min.consume(0), true);
	TESTEQUALS(per_min.consume(500), false);
	TESTEQUALS(per_min.next_available_ms(500), 30000);
	TESTEQUALS(per_min.consume(30000), true);
	TESTEQUALS(per_min.consume(30500), false);
	TESTEQUALS(per_min.next_available_ms(30500), 60000);
	TESTEQUALS(per_min.consume(60000), true);
	TESTEQUALS(per_min.verify_invariants(60000), true);
	TESTEQUALS(parse_profile(util::json::parse("{\"difficulty\":\"easiest\"}")).actions_per_minute, 12);
	TESTEQUALS(parse_profile(util::json::parse("{}")).strategy == StrategyKind::Baseline, true);
	TESTEQUALS(parse_profile(util::json::parse("{\"strategy\":\"baseline\"}")).strategy == StrategyKind::Baseline, true);
	TESTEQUALS(parse_profile(util::json::parse("{}")).military_buildings, false);
	TESTEQUALS(parse_profile(util::json::parse("{\"military_buildings\":true}")).military_buildings, true);
	TESTEQUALS(parse_profile(util::json::parse("{}")).economy_buildings, false);
	TESTEQUALS(parse_profile(util::json::parse("{\"economy_buildings\":true}")).economy_buildings, true);
	TESTEQUALS(parse_profile(util::json::parse("{\"strategy\":\"hd_reference\"}")).strategy == StrategyKind::HdReference, true);
	TESTTHROWS(parse_profile(util::json::parse("{\"strategy\":\"unknown\"}")));
	TESTTHROWS(parse_profile(util::json::parse("{\"strategy\":1}")));
	TESTTHROWS(parse_profile(util::json::parse("{\"difficulty\":\"unknown\"}")));
	TESTTHROWS(parse_profile(util::json::parse("{\"military_buildings\":1}")));
	TESTTHROWS(parse_profile(util::json::parse("{\"economy_buildings\":1}")));
	TESTTHROWS(parse_profile(util::json::parse("{\"workers\":-1}")));
	TESTTHROWS(parse_profile(util::json::parse("{\"max_orders\":0}")));
	TESTTHROWS(parse_profile(util::json::parse("{\"reaction_ms\":50}")));
}

void telemetry_and_spatial() {
	SpatialGrid grid;
	const int64_t danger_radius = coord::phys_t{7}.get_raw_value();
	std::vector<entity_id_t> nearby;
	TESTEQUALS(grid.any_within_manhattan({1, 1, 0}, danger_radius, true), false);
	grid.query_within_manhattan({1, 1, 0}, danger_radius, nearby);
	TESTEQUALS(nearby.empty(), true);

	grid.reset(32, 32);
	grid.insert(10, {1, 1, 0});
	grid.insert(20, {7.5, 1, 0});
	grid.insert(30, {8.5, 1, 0});
	grid.insert(5, {-2, -2, 0});
	grid.insert(40, {40, 40, 0});

	TESTEQUALS(grid.any_within_manhattan({1, 1, 0}, danger_radius, true), true);
	TESTEQUALS(grid.any_within_manhattan({20, 20, 0}, danger_radius, true), false);

	SpatialGrid boundary;
	boundary.reset(32, 32);
	boundary.insert(100, {8, 1, 0});
	TESTEQUALS(boundary.any_within_manhattan({1, 1, 0}, danger_radius, true), false);
	TESTEQUALS(boundary.any_within_manhattan({1, 1, 0}, danger_radius, false), true);
	TESTEQUALS(boundary.any_within_manhattan({0, 1, 0}, danger_radius, false), false);

	grid.query_within_manhattan({8, 1, 0}, coord::phys_t{1}.get_raw_value(), nearby, false);
	TESTEQUALS(nearby == (std::vector<entity_id_t>{20, 30}), true);
	grid.query_within_manhattan({-1, -1, 0}, coord::phys_t{3}.get_raw_value(), nearby, false);
	TESTEQUALS(nearby == (std::vector<entity_id_t>{5}), true);
	grid.query_within_manhattan({39, 40, 0}, coord::phys_t{2}.get_raw_value(), nearby, false);
	TESTEQUALS(nearby == (std::vector<entity_id_t>{40}), true);

	Telemetry telemetry{1, "baseline"};
	const int64_t samples[]{5, 15, 35, 80, 200, 400, 900, 1500, 3000, 5000};
	for (size_t i = 0; i < static_cast<size_t>(PerfPhase::Count); ++i) {
		const auto phase = static_cast<PerfPhase>(i);
		for (const auto sample : samples) {
			telemetry.record_phase(phase, sample);
		}
		const auto &stats = telemetry.phase_stats(phase);
		TESTEQUALS(stats.calls, 10);
		TESTEQUALS(stats.max_us, 5000);
		TESTEQUALS(stats.total_us, 11135);
		const auto p50 = stats.percentile_upper_us(0.50);
		const auto p95 = stats.percentile_upper_us(0.95);
		const auto p99 = stats.percentile_upper_us(0.99);
		TESTEQUALS(p50 <= p95 and p95 <= p99, true);
	}
	telemetry.record_invoke(1200);
	telemetry.record_visibility_sync(true);
	telemetry.record_visibility_sync(false);
	telemetry.record_economy_sync(false);
	telemetry.record_observation(4, 12);
	telemetry.record_proposal("BUILD");
	telemetry.record_proposal("ATTACK");
	telemetry.record_dispatch("ATTACK", DispatchReason::Accepted);
	telemetry.record_dispatch("BUILD", DispatchReason::RejectBudget);
	telemetry.record_dispatch("BUILD", DispatchReason::RejectSiteBlocked);

	const auto parsed = util::json::parse(telemetry.to_json());
	TESTEQUALS(parsed.at("player").as_int(), 1);
	TESTEQUALS(parsed.at("strategy").as_string(), "baseline");
	TESTEQUALS(parsed.at("invoke_calls").as_int(), 1);
	TESTEQUALS(parsed.at("visibility_hits").as_int(), 1);
	TESTEQUALS(parsed.at("visibility_misses").as_int(), 1);
	TESTEQUALS(parsed.at("economy_hits").as_int(), 1);
	TESTEQUALS(parsed.at("orders_proposed").as_int(), 2);
	TESTEQUALS(parsed.at("dispatches_accepted").as_int(), 1);
	TESTEQUALS(parsed.at("dispatches_rejected").as_int(), 2);
	TESTEQUALS(parsed.at("phases").at("sync_world").at("calls").as_int(), 10);
	TESTEQUALS(parsed.at("rejected_by_reason").has("accepted"), false);
	TESTEQUALS(parsed.at("rejected_by_reason").at("reject_budget").as_int(), 1);
	TESTEQUALS(parsed.at("rejected_by_reason").at("reject_site_blocked").as_int(), 1);
}

struct MinimalTestWorld {
	std::shared_ptr<openage::event::EventLoop> loop;
	std::shared_ptr<nyan::Database> db;
	std::shared_ptr<GameState> state;
	std::shared_ptr<Map> map;
};

MinimalTestWorld make_minimal_map_world(size_t map_side) {
	const auto loop = std::make_shared<openage::event::EventLoop>();
	const auto db = nyan::Database::create();
	const std::map<std::string, std::string> virtual_files{
		{"engine/util/path_type.nyan",
		 "!version 0.2.0\n\nPathType():\n    pass\n\nLand(PathType):\n    pass\n"},
		{"engine/util/graphics.nyan",
		 "!version 0.2.0\n\nTerrain():\n    sprite : file\n\nTestSprite(Terrain):\n    Terrain.sprite = \"test.terrain\"\n"},
		{"engine/util/terrain.nyan",
		 "!version 0.2.0\n\nimport engine.util.graphics\nimport engine.util.path_type\n\n"
		 "Terrain():\n    path_costs : dict(children(engine.util.path_type.PathType), int)\n"
		 "    terrain_graphic : engine.util.graphics.Terrain\n\n"
		 "TestTerrain(Terrain):\n    Terrain.path_costs = {engine.util.path_type.Land: 1}\n"
		 "    Terrain.terrain_graphic = engine.util.graphics.TestSprite\n"},
		{"engine/util/create.nyan",
		 "!version 0.2.0\n\nCreatableGameEntity():\n    pass\n"},
	};
	auto load = [&](const std::string &name) {
		return std::make_shared<nyan::File>(name, std::string{virtual_files.at(name)});
	};
	db->load("engine/util/terrain.nyan", load);
	db->load("engine/util/create.nyan", load);

	const auto state = std::make_shared<GameState>(db, loop);
	state->set_mod_manager(std::make_shared<assets::ModManager>(util::Path{}));
	TerrainFactory terrain_factory;
	const size_t step = std::min<size_t>(16, map_side);
	std::vector<std::shared_ptr<TerrainChunk>> chunks;
	for (size_t y = 0; y < map_side; y += step) {
		for (size_t x = 0; x < map_side; x += step) {
			const util::Vector2s extent{std::min(step, map_side - x), std::min(step, map_side - y)};
			chunks.push_back(terrain_factory.add_chunk_with_tiles(
				state, extent, coord::tile_delta{static_cast<coord::tile_t>(x), static_cast<coord::tile_t>(y)},
				{"engine.util.terrain.TestTerrain"}));
		}
	}
	auto terrain = terrain_factory.add_terrain({map_side, map_side}, std::move(chunks));
	auto map = std::make_shared<Map>(state, terrain);
	state->set_map(map);
	return MinimalTestWorld{loop, db, state, map};
}

void historical_hd_policies() {
	const auto classic = parse_profile(util::json::parse(R"({"strategy":"hd_3_5_ai","difficulty":"easy"})"));
	const auto modern = parse_profile(util::json::parse(R"({"strategy":"hd_3_6_ai","difficulty":"hard"})"));
	const auto peaceful = parse_profile(util::json::parse(R"({"strategy":"hd_3_6_ai","attacks":false,"workers":7})"));
	TESTEQUALS(make_policy(classic)->name() == "hd_3_5_ai", true);
	TESTEQUALS(make_policy(modern)->name() == "hd_3_6_ai", true);
	TESTEQUALS(classic.economy_buildings and modern.military_buildings and modern.attacks, true);
	TESTEQUALS(peaceful.attacks, false);
	TESTEQUALS(peaceful.workers, 7);

	const std::string_view britons = "BRITON-CIV";
	const std::string_view franks = "FRANKISH-CIV";
	const auto classic_opening = select_hd_opening(classic, britons);
	const auto pressure_opening = select_hd_opening(modern, britons);
	const auto castle_opening = select_hd_opening(modern, franks);
	TESTEQUALS(hd_age_workers(pressure_opening, AgePhase::Dark, modern.difficulty)
	               < hd_age_workers(classic_opening, AgePhase::Dark, classic.difficulty),
	           true);
	TESTEQUALS(hd_age_workers(castle_opening, AgePhase::Feudal, modern.difficulty)
	               < hd_age_workers(pressure_opening, AgePhase::Feudal, modern.difficulty),
	           true);
	const Stockpile stockpile{.food = 300, .wood = 300, .gold = 300, .stone = 300};
	const auto pressure = compute_gatherer_targets(
		30, AgePhase::Feudal, ArmyFocus::ArcherLine, stockpile, false, true, true, false, 0, pressure_opening);
	const auto castle = compute_gatherer_targets(
		30, AgePhase::Feudal, ArmyFocus::CavalryLine, stockpile, false, true, true, false, 0, castle_opening);
	TESTEQUALS(pressure.sum(), 30);
	TESTEQUALS(castle.sum(), 30);
	TESTEQUALS(pressure.wood > castle.wood and pressure.food < castle.food, true);

	auto world = make_minimal_map_world(16);
	const auto cpu = std::make_shared<Player>(0, world.db->new_view());
	const auto human = std::make_shared<Player>(1, world.db->new_view());
	world.state->add_player(cpu);
	world.state->add_player(human);
	TESTEQUALS(classic_age_unlocked(*world.state, {0}, 0, AgePhase::Dark), false);
	TESTEQUALS(classic_age_unlocked(*world.state, {0, 1}, 0, AgePhase::Dark), true);
	human->set_source_player("BRITON-CIV", false);
	TESTEQUALS(classic_age_unlocked(*world.state, {0}, 0, AgePhase::Dark), true);
	human->set_source_player("BRITON-CIV", true);
	human->record_research(nyan::fqon_t{CASTLE_AGE_FQON});
	TESTEQUALS(classic_age_unlocked(*world.state, {0}, 0, AgePhase::Dark), true);
	TESTEQUALS(classic_age_unlocked(*world.state, {0}, 0, AgePhase::Castle), false);

	Blackboard bb;
	bb.age = AgePhase::Feudal;
	bb.hd_opening = classic_opening;
	const auto at = time::time_t{300};
	const auto entered_at = time::time_t{290};
	auto squad_state = [&](const Profile &settings, int64_t combat_count) {
		return evaluate_squad_state(SquadState::Idle, bb, settings, combat_count, 0, true, true, at, entered_at).next_state;
	};
	TESTEQUALS(squad_state(classic, 8) == SquadState::Idle, true);
	bb.under_attack.active = true;
	TESTEQUALS(squad_state(classic, 8) == SquadState::Defend, true);
	bb.under_attack.active = false;
	bb.hd_opening = pressure_opening;
	TESTEQUALS(squad_state(modern, 4) == SquadState::Engage, true);
	bb.hd_opening = castle_opening;
	TESTEQUALS(squad_state(modern, 8) == SquadState::Idle, true);
}

void autonomous_commerce() {
	for (const std::string_view strategy : {"hd_reference", "hd_3_5_ai", "hd_3_6_ai"}) {
		auto world = make_minimal_map_world(16);
		auto &game = *world.state;
		game.set_fog_enabled(false);
		const auto dbv = world.db->new_view();
		const auto human = std::make_shared<Player>(0, dbv);
		const auto donor = std::make_shared<Player>(1, dbv);
		const auto ally = std::make_shared<Player>(2, dbv);
		const auto other_human = std::make_shared<Player>(3, dbv);
		for (const auto &player : {human, donor, ally, other_human}) {
			game.add_player(player);
		}
		game.set_stance(1, 0, DiplomaticStance::Ally, true);
		const auto at = time::time_t::zero();
		auto build = dbv->get_object("engine.util.terrain.Terrain");
		auto add = [&](entity_id_t id, player_id_t owner, const std::string &definition, int64_t population) {
			auto entity = std::make_shared<GameEntity>(id);
			entity->definition = definition;
			entity->population_used = population;
			entity->add_component(std::make_shared<component::Position>(world.loop, coord::phys3{4, 4, 0}, at));
			entity->add_component(std::make_shared<component::Ownership>(world.loop, owner, at));
			if (definition.ends_with(".Market")) {
				entity->add_component(std::make_shared<component::Build>(world.loop, build, at));
			}
			game.add_game_entity(entity);
		};
		add(1, 0, "test.Market", 0);
		add(2, 0, "test.Villager", 1);
		add(3, 1, "test.Market", 0);
		add(4, 2, "test.Villager", 1);
		for (entity_id_t id = 5; id <= 10; ++id) {
			add(id, 1, "test.Villager", 1);
		}
		donor->record_research(nyan::fqon_t{CASTLE_AGE_FQON});
		donor->set_resource(commerce::RES_WOOD, 3000);
		donor->set_resource(commerce::RES_GOLD, 1000);
		human->set_resource(commerce::RES_GOLD, 100);
		auto production = std::make_shared<event::EconomyActionHandler>(nullptr);
		const auto commander = std::make_shared<event::Commander>(world.loop);
		world.loop->add_event_handler(std::make_shared<commerce::TributeHandler>());
		world.loop->add_event_handler(std::make_shared<commerce::MarketExchangeHandler>());
		const auto config = std::string{R"({"players":[{"player":1,"strategy":")"} + std::string{strategy}
		                  + R"(","construction":false,"scouting":false,"research":false,"defense":false,"attacks":false},{"player":2,"economy":false,"construction":false,"scouting":false,"research":false,"defense":false}]})";
		const auto controllers = configure(config, world.loop, commander, world.state, production);
		world.loop->reach_time(time::time_t{12}, world.state);
		TESTEQUALS(human->get_resource(commerce::RES_WOOD), 100);
		TESTEQUALS(donor->get_resource(commerce::RES_WOOD), 2870);
		TESTEQUALS(donor->get_resource(commerce::RES_FOOD), 100);
		TESTEQUALS(trace(controllers).contains("TRIBUTE actor=0"), true);
		TESTEQUALS(trace(controllers).contains("MARKET_BUY actor=0"), true);

		for (const auto receiver : {player_id_t{1}, player_id_t{3}}) {
			world.loop->create_event("game.tribute", commander, world.state, time::time_t{13}, {
				{"sender", player_id_t{0}}, {"receiver", receiver},
				{"resource", std::string{"gold"}}, {"amount", int64_t{10}},
			});
		}
		world.loop->reach_time(time::time_t{13}, world.state);
		TESTEQUALS(human->get_resource(commerce::RES_GOLD), 74);
		TESTEQUALS(other_human->get_resource(commerce::RES_GOLD), 10);
		game.set_stance(1, 0, DiplomaticStance::Neutral, true);
		game.set_stance(1, 2, DiplomaticStance::Ally, true);
		world.loop->reach_time(time::time_t{150}, world.state);
		TESTEQUALS(ally->get_resource(commerce::RES_WOOD) > 0, true);
		const auto history = game.get_tribute_ledger().history;
		TESTEQUALS(history[1].sender, player_id_t{0});
		TESTEQUALS(history[1].receiver, player_id_t{1});
		TESTEQUALS(history[1].tax_paid, 3);
		TESTEQUALS(std::ranges::any_of(history, [](const auto &record) {
			return record.sender == 1 and record.receiver == 2;
		}), true);

		game.set_stance(1, 2, DiplomaticStance::Neutral, true);
		CommercePlanner planner;
		const auto settings = parse_profile(util::json::parse(
			std::string{R"({"player":1,"strategy":")"} + std::string{strategy} + R"("})"));
		Blackboard bb;
		bb.threat.own_workers = 10;
		bb.tc_count = 1;
		EscrowLedger escrow;
		auto decide = [&](time::time_t when) {
			return planner.choose_defeat_order(game, bb, settings, *donor, {}, escrow, when);
		};
		TESTEQUALS(decide(time::time_t{300}).has_value(), false);
		bb.tc_count = 0;
		bb.threat.own_workers = 1;
		bb.threat.enemy_military = 12;
		bb.threat.military_level = -3;
		bb.under_attack.active = true;
		const auto collapse = time::time_t{305};
		const auto delay = time::time_t::from_int(commerce_policy(settings.strategy).resign_after);
		TESTEQUALS(decide(collapse).has_value(), false);
		TESTEQUALS(decide(collapse + delay - time::time_t{1}).has_value(), false);
		const auto resignation = decide(collapse + delay);
		TESTEQUALS(resignation and resignation->kind == "RESIGN", true);
		bb.under_attack.active = false;
		const auto recovery = collapse + delay + time::time_t{1};
		TESTEQUALS(decide(recovery).has_value(), false);
		game.set_stance(1, 3, DiplomaticStance::Enemy, true);
		bb.threat.own_workers = 0;
		const auto wiped = recovery + time::time_t{1};
		TESTEQUALS(decide(wiped).has_value(), false);
		const auto after_wipe = decide(wiped + delay);
		TESTEQUALS(after_wipe and after_wipe->kind == "RESIGN", true);
	}

	auto world = make_minimal_map_world(16);
	const auto player = std::make_shared<Player>(1, world.db->new_view());
	world.state->add_player(player);
	const auto commander = std::make_shared<event::Commander>(world.loop);
	const auto production = std::make_shared<event::EconomyActionHandler>(nullptr);
	world.loop->add_event_handler(std::make_shared<commerce::ResignHandler>(production));
	const auto controllers = configure(
		R"({"ai":{"players":[{"player":1,"strategy":"hd_3_6_ai"}]},"ai_replay_operations":["AI ms=0 player=1 seq=1 time=0 RESIGN actor=0 target=0 option= ne=0 se=0"]})",
		world.loop, commander, world.state, production);
	world.loop->reach_time(time::time_t::zero(), world.state);
	TESTEQUALS(player->is_resigned(), true);
	TESTEQUALS(trace(controllers).contains("RESIGN actor=0"), true);
}

void observation_cache() {
	auto world = make_minimal_map_world(16);
	auto &loop = world.loop;
	auto &db = world.db;
	auto &state = world.state;
	state->enable_fog(false);

	const auto p0 = std::make_shared<Player>(0, db->new_view());
	const auto p1 = std::make_shared<Player>(1, db->new_view());
	state->add_player(p0);
	state->add_player(p1);

	const time::time_t t0 = time::time_t::zero();
	auto add_unit = [&](entity_id_t id, player_id_t owner_id, coord::phys3 pos) {
		auto entity = std::make_shared<GameEntity>(id);
		entity->line_of_sight = 3.0;
		entity->population_used = 1;
		entity->population_provided = 5;
		entity->add_component(std::make_shared<component::Position>(loop, pos, t0));
		entity->add_component(std::make_shared<component::Ownership>(loop, owner_id, t0));
		state->add_game_entity(entity);
		return entity;
	};

	add_unit(1, 0, {4, 4, 0});
	TESTEQUALS(state->ensure_visibility_updated(t0), true);
	TESTEQUALS(state->ensure_visibility_updated(t0), false);
	const auto view = state->visibility(0);
	TESTEQUALS(view != nullptr, true);
	const size_t counted = static_cast<size_t>(std::ranges::count_if(view->tiles, [](auto tile) {
		return tile != TileVisibility::Unexplored;
	}));
	TESTEQUALS(view->explored_tiles, counted);
	TESTEQUALS(view->explored_tiles > 0, true);

	TESTEQUALS(state->ensure_player_economies_updated(t0), true);
	TESTEQUALS(state->ensure_player_economies_updated(t0), false);
	p0->add_resource("de2_base.data.util.resource.types.Wood", 250);
	TESTEQUALS(state->ensure_player_economies_updated(t0), false);
	TESTEQUALS(state->player_economy(0).wood, 250);

	state->set_population_limit(50);
	TESTEQUALS(state->ensure_player_economies_updated(t0), true);

	add_unit(2, 1, {10, 10, 0});
	TESTEQUALS(state->ensure_visibility_updated(t0), true);
	TESTEQUALS(state->ensure_player_economies_updated(t0), true);

	TESTEQUALS(state->set_stance(0, 1, DiplomaticStance::Ally, true), true);
	TESTEQUALS(state->ensure_visibility_updated(t0), true);
	TESTEQUALS(state->ensure_player_economies_updated(t0), true);

	state->remove_game_entity(2);
	TESTEQUALS(state->ensure_visibility_updated(t0), true);
	TESTEQUALS(state->ensure_player_economies_updated(t0), true);

	const time::time_t t1{1};
	TESTEQUALS(state->ensure_visibility_updated(t1), true);
	TESTEQUALS(state->ensure_player_economies_updated(t1), true);

	const uint64_t epoch_before = state->get_structure_epoch();
	TESTEQUALS(state->ensure_visibility_for_player(0, time::time_t{2}, time::time_t{5}), false);
	TESTEQUALS(state->ensure_visibility_for_player(0, time::time_t{6}, time::time_t{5}), false);
	TESTEQUALS(state->ensure_visibility_for_player(0, time::time_t{7}, time::time_t{5}), true);
	TESTEQUALS(state->ensure_visibility_for_player(0, time::time_t{8}, time::time_t{5}), false);

	add_unit(3, 0, {6, 6, 0});
	TESTEQUALS(state->get_structure_epoch() > epoch_before, true);
	TESTEQUALS(state->ensure_player_population_updated(time::time_t{7}), true);
	TESTEQUALS(state->ensure_player_population_updated(time::time_t{7}), false);
	TESTEQUALS(state->player_economy(0).population, 2);
	TESTEQUALS(state->player_economy(0).population_capacity, 10);
}

void escrow_invariants() {
	EscrowLedger ledger;
	const time::time_t t0 = time::time_t::zero();
	TESTEQUALS(ledger.verify_invariants(), true);
	TESTTHROWS(ledger.reserve("bad", EscrowPriority::AgeUp, Stockpile{.food = -1}, t0, time::time_t{10}));
	TESTTHROWS(ledger.reserve("bad", EscrowPriority::AgeUp, Stockpile{.food = 10}, t0, time::time_t::zero()));

	ledger.reserve("house", EscrowPriority::House, Stockpile{.wood = 25}, t0, time::time_t{30});
	ledger.reserve("age_up", EscrowPriority::AgeUp, Stockpile{.food = 500}, t0, time::time_t{45});
	ledger.reserve("age_up", EscrowPriority::AgeUp, Stockpile{.food = 500}, time::time_t{2}, time::time_t{45});
	TESTEQUALS(ledger.size(), size_t{2});
	TESTEQUALS(ledger.verify_invariants(), true);

	const Stockpile stock{.food = 520, .wood = 100};
	TESTEQUALS(ledger.can_afford(stock, Stockpile{.wood = 25}, EscrowPriority::House), true);
	TESTEQUALS(ledger.can_afford(stock, Stockpile{.food = 500}, EscrowPriority::AgeUp), true);
	TESTEQUALS(ledger.can_afford(stock, Stockpile{.food = 50}, EscrowPriority::Villager), false);
	TESTEQUALS(ledger.available_for(stock, EscrowPriority::Villager).food, 20);
	TESTEQUALS(ledger.available_for(stock, EscrowPriority::Villager).wood, 75);

	ledger.expire_stale(time::time_t{35});
	TESTEQUALS(ledger.size(), size_t{1});
	TESTEQUALS(ledger.available_for(stock, EscrowPriority::Villager).wood, 100);
	TESTEQUALS(ledger.verify_invariants(), true);

	ledger.release("age_up");
	TESTEQUALS(ledger.size(), size_t{0});
	TESTEQUALS(ledger.total_reserved().sum(), 0);
	TESTEQUALS(ledger.verify_invariants(), true);
}

void gatherer_ratio() {
	const Stockpile low{};
	TESTEQUALS(compute_gatherer_targets(0, AgePhase::Dark, ArmyFocus::MilitiaInfantry, low, false, true, true).sum(), 0);
	const auto w6 = compute_gatherer_targets(6, AgePhase::Dark, ArmyFocus::MilitiaInfantry, low, false, true, true);
	TESTEQUALS(w6.food, 6);
	TESTEQUALS(w6.wood, 0);
	const auto w10 = compute_gatherer_targets(10, AgePhase::Dark, ArmyFocus::MilitiaInfantry, low, false, true, true);
	TESTEQUALS(w10.food, 6);
	TESTEQUALS(w10.wood, 4);
	const auto w14 = compute_gatherer_targets(14, AgePhase::Dark, ArmyFocus::MilitiaInfantry, low, false, true, true);
	TESTEQUALS(w14.food, 10);
	TESTEQUALS(w14.wood, 4);
	const auto w15 = compute_gatherer_targets(15, AgePhase::Dark, ArmyFocus::MilitiaInfantry, low, false, true, true);
	TESTEQUALS(w15.food, 10);
	TESTEQUALS(w15.wood, 5);

	for (int64_t n : {1, 7, 20, 33, 45}) {
		const auto arch = compute_gatherer_targets(n, AgePhase::Feudal, ArmyFocus::ArcherLine, Stockpile{.food = 200, .wood = 200, .gold = 200}, false, true, true);
		const auto cav = compute_gatherer_targets(n, AgePhase::Castle, ArmyFocus::CavalryLine, Stockpile{.food = 200, .wood = 200, .gold = 200}, false, false, false);
		TESTEQUALS(arch.sum(), n);
		TESTEQUALS(cav.sum(), n);
		TESTEQUALS(cav.gold, 0);
		TESTEQUALS(cav.stone, 0);
	}
	const auto archer20 = compute_gatherer_targets(20, AgePhase::Feudal, ArmyFocus::ArcherLine, Stockpile{.food = 200, .wood = 200, .gold = 200}, false, true, true);
	const auto cav20 = compute_gatherer_targets(20, AgePhase::Feudal, ArmyFocus::CavalryLine, Stockpile{.food = 200, .wood = 200, .gold = 200}, false, true, true);
	TESTEQUALS(archer20.wood >= cav20.wood, true);
	TESTEQUALS(archer20.gold >= cav20.gold, true);

	const auto survival6 = compute_gatherer_targets(6, AgePhase::Dark, ArmyFocus::MilitiaInfantry, low, false, true, true, true);
	TESTEQUALS(survival6.sum(), 6);
	TESTEQUALS(survival6.wood > 0, true);
}

void threat_and_force() {
	UnderAttackState ua;
	const int64_t inside = coord::phys_t{10}.get_raw_value();
	const int64_t hysteresis = coord::phys_t{20}.get_raw_value();
	const int64_t outside = coord::phys_t{30}.get_raw_value();

	TESTEQUALS(ua.update(true, outside, {30, 30, 0}, time::time_t{1}), false);
	TESTEQUALS(ua.active, false);
	TESTEQUALS(ua.update(true, inside, {10, 10, 0}, time::time_t{5}), true);
	TESTEQUALS(ua.active, true);
	TESTEQUALS(ua.update(false, outside, {0, 0, 0}, time::time_t{15}), false);
	TESTEQUALS(ua.active, true);
	TESTEQUALS(ua.update(true, hysteresis, {12, 12, 0}, time::time_t{20}), false);
	TESTEQUALS(ua.active, true);
	TESTEQUALS(ua.update(false, outside, {0, 0, 0}, time::time_t{37}), false);
	TESTEQUALS(ua.active, true);
	TESTEQUALS(ua.update(false, outside, {0, 0, 0}, time::time_t{38}), true);
	TESTEQUALS(ua.active, false);

	ThreatSummary cav_threat{};
	cav_threat.enemy_cavalry = 4;
	cav_threat.enemy_archers = 1;
	TESTEQUALS(select_army_focus(AgePhase::Feudal, cav_threat, 0) == ArmyFocus::CounterSpear, true);
	ThreatSummary arch_threat{};
	arch_threat.enemy_cavalry = 1;
	arch_threat.enemy_archers = 5;
	TESTEQUALS(select_army_focus(AgePhase::Feudal, arch_threat, 0) == ArmyFocus::CounterSkirmisher, true);
	ThreatSummary fort_threat{};
	fort_threat.own_siege = 0;
	fort_threat.enemy_fortifications = 1;
	TESTEQUALS(select_army_focus(AgePhase::Castle, fort_threat, 0) == ArmyFocus::SiegePush, true);

	Profile settings;
	settings.attacks = true;
	settings.defense = true;
	settings.retreat = true;
	settings.army = 12;

	Blackboard bb;
	bb.age = AgePhase::Feudal;
	bb.under_attack.active = true;
	TESTEQUALS(evaluate_squad_state(SquadState::Advance, bb, settings, 8, 8, true, true, time::time_t{40}, time::time_t{10}).next_state == SquadState::Defend, true);

	bb.under_attack.active = false;
	bb.threat.enemy_fortifications = 1;
	bb.threat.own_siege = 0;
	const auto fort_eval = evaluate_squad_state(SquadState::Engage, bb, settings, 8, 8, true, true, time::time_t{40}, time::time_t{10});
	TESTEQUALS(fort_eval.next_state == SquadState::Retreat, true);
	TESTEQUALS(fort_eval.reason, "fortification_no_siege");

	bb.threat.enemy_fortifications = 0;
	TESTEQUALS(evaluate_squad_state(SquadState::Engage, bb, settings, 4, 10, true, true, time::time_t{40}, time::time_t{10}).next_state == SquadState::Retreat, true);
	TESTEQUALS(evaluate_squad_state(SquadState::Retreat, bb, settings, 8, 8, false, true, time::time_t{45}, time::time_t{40}).next_state == SquadState::Retreat, true);
	TESTEQUALS(evaluate_squad_state(SquadState::Retreat, bb, settings, 8, 8, false, true, time::time_t{50}, time::time_t{40}).next_state == SquadState::Regroup, true);
	TESTEQUALS(evaluate_squad_state(SquadState::Regroup, bb, settings, 8, 8, false, true, time::time_t{58}, time::time_t{50}).next_state == SquadState::Idle, true);
	TESTEQUALS(evaluate_squad_state(SquadState::Idle, bb, settings, 8, 0, false, true, time::time_t{60}, time::time_t{58}).next_state == SquadState::Assemble, true);
	TESTEQUALS(evaluate_squad_state(SquadState::Assemble, bb, settings, 8, 8, false, true, time::time_t{68}, time::time_t{60}).next_state == SquadState::Advance, true);
	TESTEQUALS(evaluate_squad_state(SquadState::Advance, bb, settings, 8, 8, true, true, time::time_t{70}, time::time_t{68}).next_state == SquadState::Engage, true);

	class WalkableGrid final : public scenario::NavigationGrid {
	public:
		bool is_walkable(scenario::CellPosition) const override {
			return true;
		}
		double cost(scenario::CellPosition) const override {
			return 1.0;
		}
	};

	auto world = make_minimal_map_world(32);
	world.map->set_navigation_service(std::make_shared<WalkableGrid>(), {});
	auto dbv = world.db->new_view();
	nyan::Object dummy_ability = dbv->get_object("engine.util.terrain.Terrain");
	const time::time_t t0 = time::time_t::zero();

	VisibilitySnapshot view;
	view.width = 32;
	view.height = 32;
	view.tiles.assign(32 * 32, TileVisibility::Unexplored);
	for (size_t y = 8; y <= 24; ++y) {
		for (size_t x = 8; x <= 24; ++x) {
			view.tiles[y * 32 + x] = TileVisibility::Visible;
		}
	}

	WorldObservation obs;
	obs.reset(32, 32);
	auto make_fighter = [&](entity_id_t id, coord::phys3 pos) {
		auto entity = std::make_shared<GameEntity>(id);
		entity->add_component(std::make_shared<component::Position>(world.loop, pos, t0));
		entity->add_component(std::make_shared<component::Ownership>(world.loop, 0, t0));
		entity->add_component(std::make_shared<component::Attack>(world.loop, dummy_ability, t0));
		entity->add_component(std::make_shared<component::Move>(world.loop, dummy_ability, t0));
		entity->add_component(std::make_shared<component::CommandQueue>(world.loop));
		return entity;
	};
	for (entity_id_t id : {101, 102, 103, 104}) {
		obs.owned.push_back(make_fighter(id, {16, 16, 0}));
	}

	ForceController controller;
	std::map<entity_id_t, time::time_t> cooldown;
	uint64_t rng = 1;
	bb.has_home = true;
	bb.home_anchor = {16, 16, 0};
	bb.threat.own_military = 4;
	const auto scout_order = controller.choose_offense_or_scout(*world.state, view, obs, bb, settings, cooldown, rng, time::time_t{10});
	TESTEQUALS(scout_order.has_value(), true);
	TESTEQUALS(scout_order->kind, "MOVE");
	TESTEQUALS(scout_order->actor, entity_id_t{101});

	cooldown[101] = time::time_t{15};
	const auto locked_scout = controller.choose_offense_or_scout(*world.state, view, obs, bb, settings, cooldown, rng, time::time_t{10});
	TESTEQUALS(locked_scout.has_value(), false);

	cooldown.erase(101);
	const auto active_goal_hold = controller.choose_offense_or_scout(*world.state, view, obs, bb, settings, cooldown, rng, time::time_t{11});
	TESTEQUALS(active_goal_hold.has_value(), false);
	cooldown[101] = time::time_t{15};

	auto enemy = make_fighter(201, {17, 16, 0});
	obs.enemies.push_back(enemy);
	obs.enemy_positions.push_back({17, 16, 0});
	obs.enemy_grid.insert(201, {17, 16, 0});
	bb.under_attack.active = true;
	bb.under_attack.threat_pos = {17, 16, 0};
	controller.update_state(bb, settings, obs, time::time_t{11});
	const auto defend = controller.choose_urgent_defense_or_retreat(obs, bb, settings, cooldown, time::time_t{11});
	TESTEQUALS(defend.has_value(), true);
	TESTEQUALS(defend->kind, "ATTACK");
	TESTEQUALS(defend->actors.size(), size_t{3});
	TESTEQUALS(defend->target, entity_id_t{201});
}

void build_scheduler() {
	class RingBlockedGrid final : public scenario::NavigationGrid {
	public:
		bool block_all = false;
		coord::tile origin{32, 32};
		int min_clear_chebyshev = 8;

		bool is_walkable(scenario::CellPosition cell) const override {
			if (this->block_all) {
				return false;
			}
			const int d = std::max(std::abs(cell.x - static_cast<int>(this->origin.ne)),
			                       std::abs(cell.y - static_cast<int>(this->origin.se)));
			return d >= this->min_clear_chebyshev;
		}
		double cost(scenario::CellPosition) const override {
			return 1.0;
		}
	};

	auto world = make_minimal_map_world(64);
	auto grid = std::make_shared<RingBlockedGrid>();
	world.map->set_navigation_service(grid, {});

	VisibilitySnapshot view;
	view.width = 64;
	view.height = 64;
	view.tiles.assign(64 * 64, TileVisibility::Visible);

	BuildScheduler scheduler;
	TESTEQUALS(scheduler.current_town_radius(), BuildScheduler::MIN_TOWN_RADIUS);

	int probes = 0;
	const auto first = scheduler.find_site(*world.state, view, {32, 32}, 1, time::time_t{1}, probes);
	TESTEQUALS(first.has_value(), false);
	TESTEQUALS(scheduler.current_town_radius(), BuildScheduler::MIN_TOWN_RADIUS + BuildScheduler::RADIUS_STEP);

	const auto second = scheduler.find_site(*world.state, view, {32, 32}, 1, time::time_t{2}, probes);
	TESTEQUALS(second.has_value(), true);
	const coord::phys3 chosen{
		coord::phys_t{static_cast<double>(second->first)},
		coord::phys_t{static_cast<double>(second->second)},
		0,
	};

	scheduler.on_build_rejected(chosen, time::time_t{2});
	TESTEQUALS(scheduler.is_tile_failed(*second, time::time_t{10}), true);
	TESTEQUALS(scheduler.is_tile_failed(*second, time::time_t{25}), false);
	const int expanded = scheduler.current_town_radius();
	scheduler.on_build_accepted(chosen);
	TESTEQUALS(scheduler.current_town_radius() < expanded, true);

	grid->block_all = true;
	int max_probes = 0;
	const auto blocked = scheduler.find_site(*world.state, view, {32, 32}, 1, time::time_t{30}, max_probes);
	TESTEQUALS(blocked.has_value(), false);
	TESTEQUALS(max_probes <= BuildScheduler::MAX_SITE_PROBES, true);

	grid->block_all = false;
	grid->min_clear_chebyshev = 0;
	TESTEQUALS(BuildScheduler::spec_for(".House", 6, true).builders, 2);
	TESTEQUALS(BuildScheduler::spec_for(".TownCenter", 10, false).builders, 4);
	TESTEQUALS(BuildScheduler::spec_for(".Farm", 10, false).radius_x, 1.5);

	int p_drop = 0;
	const auto drop = scheduler.find_dropsite(*world.state, view, {20, 20}, {32, 32}, 1.0, 1.0, time::time_t{31}, p_drop);
	TESTEQUALS(drop.has_value(), true);
	TESTEQUALS(drop->first >= 20 and drop->second >= 20, true);
	TESTEQUALS(std::abs(drop->first - 20) + std::abs(drop->second - 20) <= 8, true);

	int p_adj = 0;
	const auto adj_drop = scheduler.find_dropsite(*world.state, view, {20, 20}, {32, 32}, 1.0, 1.0, time::time_t{31}, p_adj, 1);
	TESTEQUALS(adj_drop.has_value(), true);
	TESTEQUALS(std::abs(adj_drop->first - 20) + std::abs(adj_drop->second - 20) <= 4, true);

	Blackboard bb;
	bb.has_home = true;
	bb.home_anchor = {32, 32, 0};
	bb.tc_positions.push_back({32, 32, 0});
	int p_farm = 0;
	const auto farm = scheduler.find_farm_site(*world.state, view, bb, time::time_t{31}, p_farm);
	TESTEQUALS(farm.has_value(), true);
	TESTEQUALS(std::max(std::abs(farm->first - 32), std::abs(farm->second - 32)) <= 5, true);

	int p_dir = 0;
	const coord::phys3 enemy_hint{48, 32, 0};
	const auto forward = scheduler.find_directional_town_site(
		*world.state, view, {32, 32}, enemy_hint, true, 1.5, 1.5, 0.75, time::time_t{31}, p_dir);
	TESTEQUALS(forward.has_value(), true);
	TESTEQUALS(forward->first >= 32, true);
}

void mission_director() {
	TESTTHROWS(parse_mission_plan(util::json::parse(R"([])")));
	TESTTHROWS(parse_mission_plan(util::json::parse(R"({"tasks":[],"extra":1})")));
	TESTTHROWS(parse_mission_plan(util::json::parse(R"({})")));
	TESTTHROWS(parse_mission_plan(util::json::parse(
		R"({"leased_units":[{"instances":[],"release_when_trigger":"original.1"}],"tasks":[]})")));
	TESTTHROWS(parse_mission_plan(util::json::parse(
		R"({"leased_units":[{"instances":["camp.hero"]}],"tasks":[]})")));
	TESTTHROWS(parse_mission_plan(util::json::parse(
		R"({"tasks":[{"id":"m","kind":"move_to_area","area":[10,5,4,9]}]})")));
	TESTTHROWS(parse_mission_plan(util::json::parse(
		R"({"tasks":[{"id":"d","kind":"destroy_target"}]})")));
	TESTTHROWS(parse_mission_plan(util::json::parse(
		R"({"tasks":[{"id":"c","kind":"collect_resources","resources":{"food":0,"wood":0}}]})")));
	TESTTHROWS(parse_mission_plan(util::json::parse(
		R"({"tasks":[{"id":"dup","kind":"move_to_area","area":[1,1,2,2]},{"id":"dup","kind":"defend_area","area":[3,3,4,4]}]})")));

	auto world = make_minimal_map_world(32);
	auto dbv = world.db->new_view();
	auto cpu = std::make_shared<Player>(0, dbv);
	auto foe = std::make_shared<Player>(1, dbv);
	world.state->add_player(cpu);
	world.state->add_player(foe);
	world.state->set_stance(0, 1, DiplomaticStance::Enemy, true);
	nyan::Object dummy_ability = dbv->get_object("engine.util.terrain.Terrain");
	const time::time_t t0 = time::time_t::zero();
	const time::time_t t1{1};

	auto make_unit = [&](entity_id_t id, player_id_t owner, coord::phys3 pos) {
		auto entity = std::make_shared<GameEntity>(id);
		auto pos_comp = std::make_shared<component::Position>(world.loop);
		pos_comp->set_position(t0, pos);
		entity->add_component(pos_comp);
		entity->add_component(std::make_shared<component::Ownership>(world.loop, owner, t0));
		entity->add_component(std::make_shared<component::Attack>(world.loop, dummy_ability, t0));
		entity->add_component(std::make_shared<component::Move>(world.loop, dummy_ability, t0));
		entity->add_component(std::make_shared<component::CommandQueue>(world.loop));
		world.state->add_game_entity(entity);
		return entity;
	};

	auto u101 = make_unit(101, 0, {8, 8, 0});
	auto u102 = make_unit(102, 0, {8, 8, 0});
	make_unit(103, 0, {8, 8, 0});
	make_unit(104, 0, {8, 8, 0});
	make_unit(201, 1, {26, 26, 0});
	world.state->register_named_entity("camp.hero", 101);
	world.state->register_named_entity("camp.hero2", 104);
	world.state->register_named_entity("camp.target", 201);

	auto triggers = std::make_shared<openage::scenario::trigger::TriggerRuntime>(world.loop, world.state);
	triggers->register_handlers();
	class BlockedCenterGrid final : public scenario::NavigationGrid {
	public:
		bool is_walkable(scenario::CellPosition cell) const override {
			return not (cell.x == 26 and cell.y == 26);
		}
		double cost(scenario::CellPosition) const override {
			return 1.0;
		}
	};
	auto nav_grid = std::make_shared<BlockedCenterGrid>();
	world.map->set_navigation_service(nav_grid, {});
	triggers->add_objective("obj.handover");
	triggers->add_objective("obj.stage2");
	MissionTriggerDefinition lease_trigger;
	lease_trigger.trigger_id = "original.9";
	lease_trigger.initially_enabled = true;
	const auto lease_tid = triggers->add_trigger(lease_trigger);

	const auto plan_json = util::json::parse(R"({
		"leased_units": [
			{"instances": ["camp.hero"], "release_when_trigger": "original.9"},
			{"instances": ["camp.hero2"], "release_when_objective": "obj.handover"}
		],
		"tasks": [
			{"id": "stage1_move", "kind": "move_to_area", "area": [12, 12, 15, 15], "min_units": 2, "allow_economy": false},
			{"id": "stage2_destroy", "kind": "destroy_target", "open_when_objective": "obj.stage2", "targets": ["camp.target"], "area": [24, 24, 28, 28], "min_units": 2, "allow_economy": false},
			{"id": "stage3_collect", "kind": "collect_resources", "resources": {"food": 100, "gold": 50}},
			{"id": "stage4_defend", "kind": "defend_area", "area": [6, 6, 10, 10], "min_units": 2, "allow_economy": false}
		]
	})");
	MissionDirector director{0, parse_mission_plan(plan_json, world.state.get())};

	VisibilitySnapshot view;
	view.width = 32;
	view.height = 32;
	view.tiles.assign(32 * 32, TileVisibility::Visible);
	view.entities = {
		{101, 0, 8.0, 8.0},
		{102, 0, 8.0, 8.0},
		{103, 0, 8.0, 8.0},
		{104, 0, 8.0, 8.0},
	};

	Profile settings;
	settings.player = 0;
	WorldObservation obs;
	std::map<entity_id_t, time::time_t> cooldown;

	const auto *leased = &director.refresh_leases(triggers.get());
	TESTEQUALS(leased->size(), size_t{2});
	TESTEQUALS(leased->contains(101), true);
	TESTEQUALS(leased->contains(104), true);
	build_observation(*world.state, view, settings, t0, obs, leased);
	TESTEQUALS(obs.owned.size(), size_t{2});

	triggers->evaluate_trigger(lease_tid, t1);
	leased = &director.refresh_leases(triggers.get());
	TESTEQUALS(leased->size(), size_t{1});
	TESTEQUALS(leased->contains(101), false);
	TESTEQUALS(leased->contains(104), true);
	build_observation(*world.state, view, settings, t0, obs, leased);
	TESTEQUALS(obs.owned.size(), size_t{3});

	triggers->mission_state().set_objective_state("obj.handover", openage::scenario::trigger::ObjectiveState::ACTIVE);
	leased = &director.refresh_leases(triggers.get());
	TESTEQUALS(leased->empty(), true);
	build_observation(*world.state, view, settings, t0, obs, leased);
	TESTEQUALS(obs.owned.size(), size_t{4});

	const auto &d1 = director.evaluate(*world.state, triggers.get(), obs, t0);
	TESTEQUALS(d1.has_active_task, true);
	TESTEQUALS(d1.task_id, "stage1_move");
	TESTEQUALS(d1.tactical_ready, true);
	const auto move_order = director.propose_tactical_order(*world.state, view, obs, cooldown, t0);
	TESTEQUALS(move_order.has_value(), true);
	TESTEQUALS(move_order->kind, "MOVE");
	TESTEQUALS(move_order->actors.size(), size_t{4});

	u101->try_get_component_as<component::Position>(component_t::POSITION)->set_position(t1, {13, 13, 0});
	u102->try_get_component_as<component::Position>(component_t::POSITION)->set_position(t1, {13, 13, 0});
	const auto &gated = director.evaluate(*world.state, triggers.get(), obs, t1);
	TESTEQUALS(director.plan_ref().tasks[0].status == MissionTaskStatus::Completed, true);
	TESTEQUALS(director.plan_ref().tasks[1].status == MissionTaskStatus::Pending, true);
	TESTEQUALS(gated.has_active_task, false);

	triggers->mission_state().set_objective_state("obj.stage2", openage::scenario::trigger::ObjectiveState::ACTIVE);
	const auto &d2 = director.evaluate(*world.state, triggers.get(), obs, t1);
	TESTEQUALS(d2.has_active_task, true);
	TESTEQUALS(d2.task_id, "stage2_destroy");
	TESTEQUALS(d2.kind == MissionTaskKind::DestroyTarget, true);
	const auto march_fog = director.propose_tactical_order(*world.state, view, obs, cooldown, t1);
	TESTEQUALS(march_fog.has_value(), true);
	TESTEQUALS(march_fog->kind, "MOVE");
	TESTEQUALS(march_fog->actors.size(), size_t{4});
	TESTEQUALS(march_fog->destination.ne != coord::phys_t{26.5}
	               or march_fog->destination.se != coord::phys_t{26.5},
	           true);
	TESTEQUALS(nav_grid->is_walkable({static_cast<int>(march_fog->destination.ne.to_double()),
	                                  static_cast<int>(march_fog->destination.se.to_double())}),
	           true);

	u101->try_get_component_as<component::Position>(component_t::POSITION)
		->set_position(t1 + time::time_t{2}, {25, 25, 0});
	const auto march_dedup = director.propose_tactical_order(*world.state, view, obs, cooldown, t1);
	TESTEQUALS(march_dedup.has_value(), true);
	TESTEQUALS(march_dedup->kind, "MOVE");
	TESTEQUALS(march_dedup->actors.size(), size_t{3});

	view.entities.push_back({201, 1, 26.0, 26.0});
	build_observation(*world.state, view, settings, t1, obs, leased);
	const auto attack_target = director.propose_tactical_order(*world.state, view, obs, cooldown, t1);
	TESTEQUALS(attack_target.has_value(), true);
	TESTEQUALS(attack_target->kind, "ATTACK");
	TESTEQUALS(attack_target->target, entity_id_t{201});
	TESTEQUALS(attack_target->actors.size(), size_t{4});
	TESTEQUALS(std::find(attack_target->actors.begin(), attack_target->actors.end(), entity_id_t{101})
	               != attack_target->actors.end(),
	           true);

	world.state->remove_game_entity(201);
	view.entities.pop_back();
	build_observation(*world.state, view, settings, t1, obs, leased);

	const auto &d3 = director.evaluate(*world.state, triggers.get(), obs, t1);
	TESTEQUALS(director.plan_ref().tasks[1].status == MissionTaskStatus::Completed, true);
	TESTEQUALS(d3.has_active_task, true);
	TESTEQUALS(d3.task_id, "stage3_collect");
	TESTEQUALS(d3.resource_deficit.has_value(), true);
	TESTEQUALS(d3.resource_deficit->food, 100);
	TESTEQUALS(d3.resource_deficit->gold, 50);

	cpu->add_resource(nyan::fqon_t{FOOD_FQON}, 100);
	const auto &d3b = director.evaluate(*world.state, triggers.get(), obs, t1);
	TESTEQUALS(d3b.task_id, "stage3_collect");
	TESTEQUALS(d3b.resource_deficit->food, 0);
	TESTEQUALS(d3b.resource_deficit->gold, 50);

	cpu->add_resource(nyan::fqon_t{GOLD_FQON}, 50);
	const auto &d4 = director.evaluate(*world.state, triggers.get(), obs, t1);
	TESTEQUALS(director.plan_ref().tasks[2].status == MissionTaskStatus::Completed, true);
	TESTEQUALS(d4.has_active_task, true);
	TESTEQUALS(d4.task_id, "stage4_defend");

	const auto rally = director.propose_tactical_order(*world.state, view, obs, cooldown, t1);
	TESTEQUALS(rally.has_value(), true);
	TESTEQUALS(rally->kind, "MOVE");

	make_unit(202, 1, {9, 9, 0});
	view.entities.push_back({202, 1, 9.0, 9.0});
	build_observation(*world.state, view, settings, t1, obs, leased);
	const auto defend = director.propose_tactical_order(*world.state, view, obs, cooldown, t1);
	TESTEQUALS(defend.has_value(), true);
	TESTEQUALS(defend->kind, "ATTACK");
	TESTEQUALS(defend->target, entity_id_t{202});
	TESTEQUALS(defend->actors.size(), size_t{4});

	TESTEQUALS(director.is_mission_ended(triggers.get()), false);
	triggers->mission_state().declare_victory("test");
	TESTEQUALS(director.is_mission_ended(triggers.get()), true);
}

void ranged_projectile_hit_dodge_and_ai() {
	const auto moderate = parse_profile(util::json::parse(R"({"strategy":"hd_3_6_ai","difficulty":"moderate"})"));
	const auto hard = parse_profile(util::json::parse(R"({"strategy":"hd_3_6_ai","difficulty":"hard"})"));
	TESTEQUALS(moderate.dodge_projectiles, false);
	TESTEQUALS(hard.dodge_projectiles, true);

	class DodgeGrid final : public scenario::NavigationGrid {
	public:
		bool is_walkable(scenario::CellPosition) const override {
			return true;
		}
		double cost(scenario::CellPosition) const override {
			return 1.0;
		}
	};

	auto world = make_minimal_map_world(32);
	world.map->set_navigation_service(std::make_shared<DodgeGrid>(), {});
	const std::map<std::string, std::string> live_files{
		{"engine/util/attribute.nyan",
		 "!version 0.2.0\n\nAttribute():\n    pass\n\nHealth(Attribute):\n    pass\n\n"
		 "AttributeSetting():\n    attribute : Attribute\n    min_value : float\n    max_value : float\n    starting_value : float\n\n"
		 "HealthSetting(AttributeSetting):\n    AttributeSetting.attribute = Health\n    AttributeSetting.min_value = 0.0\n    AttributeSetting.max_value = 100.0\n    AttributeSetting.starting_value = 100.0\n"},
		{"engine/ability/type.nyan",
		 "!version 0.2.0\n\nimport engine.util.attribute\nimport engine.util.path_type\n\nAbility():\n    pass\n\n"
		 "Live(Ability):\n    attributes : set(engine.util.attribute.AttributeSetting)\n\n"
		 "TestLive(Live):\n    Live.attributes = {engine.util.attribute.HealthSetting}\n\n"
		 "Move(Ability):\n    speed : float\n    path_type : engine.util.path_type.PathType\n\n"
		 "TestMove(Move):\n    Move.speed = 1.0\n    Move.path_type = engine.util.path_type.Land\n"},
	};
	auto load_live = [&](const std::string &name) {
		return std::make_shared<nyan::File>(name, std::string{live_files.at(name)});
	};
	world.db->load("engine/ability/type.nyan", load_live);
	auto view = world.db->new_view();

	auto p0 = std::make_shared<Player>(0, view);
	auto p1 = std::make_shared<Player>(1, view);
	world.state->add_player(p0);
	world.state->add_player(p1);
	world.state->set_stance(0, 1, DiplomaticStance::Enemy, true);

	const time::time_t t0{0};
	const time::time_t t_impact = t0 + time::time_t::from_double(0.5);
	const nyan::fqon_t health_fqon = "engine.util.attribute.Health";
	auto live_ability = view->get_object("engine.ability.type.TestLive");
	auto move_ability = view->get_object("engine.ability.type.TestMove");

	auto make_actor = [&](entity_id_t id, player_id_t owner, coord::phys3 pos) {
		auto entity = std::make_shared<GameEntity>(id);
		entity->add_component(std::make_shared<component::Position>(world.loop, pos, t0));
		auto pos_comp = entity->try_get_component_as<component::Position>(component::component_t::POSITION);
		pos_comp->set_position(t0, pos);
		entity->add_component(std::make_shared<component::Ownership>(world.loop, owner, t0));
		auto live = std::make_shared<component::Live>(world.loop, live_ability, t0);
		live->add_attribute(t0, health_fqon, std::make_shared<curve::Discrete<int64_t>>(world.loop, 0, "", nullptr, 100));
		entity->add_component(live);
		entity->add_component(std::make_shared<component::Move>(world.loop, move_ability, t0));
		entity->add_component(std::make_shared<component::CommandQueue>(world.loop));
		world.state->add_game_entity(entity);
		return entity;
	};

	auto stationary = make_actor(10, 1, {10, 10, 0});
	auto dodger = make_actor(11, 1, {14, 14, 0});
	auto dodger_pos = dodger->try_get_component_as<component::Position>(component::component_t::POSITION);
	dodger_pos->set_position(t_impact, {14, 16, 0});

	auto apply_handler = std::make_shared<event::ApplyDiscreteEffectHandler>();
	world.loop->add_event_handler(apply_handler);
	event::ProjectileImpactHandler impact_handler;

	const uint64_t pid1 = world.state->add_projectile(ActiveProjectile{
		.attacker_id = 1,
		.owner = 0,
		.target_id = 10,
		.start = {6, 10, 0},
		.aim_point = {10, 10, 0},
		.launch_time = t0,
		.impact_time = t_impact,
		.speed = 8.0,
		.hit_radius = 0.45,
	});
	TESTEQUALS(world.state->get_active_projectiles(t0).size(), size_t{1});

	const auto event_target = std::make_shared<event::Commander>(world.loop);
	impact_handler.invoke(*world.loop, event_target, world.state, t_impact, {
		{"projectile_id", pid1},
		{"attacker_id", entity_id_t{1}},
		{"target_id", entity_id_t{10}},
		{"killer", player_id_t{0}},
		{"damage", int64_t{7}},
		{"health_fqon", health_fqon},
		{"aim_ne", 10.0},
		{"aim_se", 10.0},
		{"hit_radius", 0.45},
		{"splash_radius", 0.0},
	});
	world.loop->reach_time(t_impact, world.state);
	TESTEQUALS(world.state->get_active_projectiles(t0).empty(), true);
	auto hp10 = stationary->try_get_component_as<component::Live>(component::component_t::LIVE)
	                ->get_attribute_value(t_impact, health_fqon);
	TESTEQUALS(hp10.has_value() and *hp10 == 93, true);

	const uint64_t pid2 = world.state->add_projectile(ActiveProjectile{
		.attacker_id = 1,
		.owner = 0,
		.target_id = 11,
		.start = {10, 14, 0},
		.aim_point = {14, 14, 0},
		.launch_time = t0,
		.impact_time = t_impact,
		.speed = 8.0,
		.hit_radius = 0.45,
	});
	impact_handler.invoke(*world.loop, event_target, world.state, t_impact, {
		{"projectile_id", pid2},
		{"attacker_id", entity_id_t{1}},
		{"target_id", entity_id_t{11}},
		{"killer", player_id_t{0}},
		{"damage", int64_t{7}},
		{"health_fqon", health_fqon},
		{"aim_ne", 14.0},
		{"aim_se", 14.0},
		{"hit_radius", 0.45},
		{"splash_radius", 0.0},
	});
	world.loop->reach_time(t_impact, world.state);
	auto hp11 = dodger->try_get_component_as<component::Live>(component::component_t::LIVE)
	                ->get_attribute_value(t_impact, health_fqon);
	TESTEQUALS(hp11.has_value() and *hp11 == 100, true);

	// Test AI automatic projectile dodging (Hard+ vs Moderate)
	world.state->add_projectile(ActiveProjectile{
		.attacker_id = 1,
		.owner = 0,
		.target_id = 10,
		.start = {6, 10, 0},
		.aim_point = {10, 10, 0},
		.launch_time = t0,
		.impact_time = t0 + time::time_t::from_double(0.6),
		.speed = 8.0,
		.hit_radius = 0.45,
	});
	WorldObservation obs;
	obs.owned = {stationary};
	ForceController force;
	std::map<entity_id_t, time::time_t> cooldown;
	TESTEQUALS(force.choose_projectile_dodge(*world.state, obs, moderate, cooldown, t0).has_value(), false);
	const auto dodge_order = force.choose_projectile_dodge(*world.state, obs, hard, cooldown, t0);
	TESTEQUALS(dodge_order.has_value(), true);
	TESTEQUALS(dodge_order->kind, "MOVE");
	TESTEQUALS(dodge_order->actor, entity_id_t{10});
	TESTEQUALS(std::abs(dodge_order->destination.se.to_double() - 10.0) > 1.0, true);
}

} // namespace tests
} // namespace openage::gamestate::ai
