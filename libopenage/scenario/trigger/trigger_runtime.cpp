// Copyright 2026 the openage authors. See copying.md for legal info.

#include "scenario/trigger/trigger_runtime.h"

#include <map>
#include <stdexcept>

#include "event/event.h"
#include "event/evententity.h"
#include "event/eventhandler.h"
#include "event/event_loop.h"
#include "gamestate/game_state.h"
#include "log/log.h"
#include "log/message.h"
#include "scenario/mission_pack.h"
#include "scenario/trigger/trigger_condition.h"
#include "scenario/trigger/original_scenario.h"
#include "scenario/trigger/trigger_effect.h"
#include "time/time.h"

import openage.gamestate.ai.checkpoint;


namespace openage::scenario::trigger {

std::string TriggerRuntime::save_checkpoint() {
	gamestate::ai::CheckpointArchive<false> out;
	std::map<TriggerId, std::pair<TriggerState, uint32_t>> triggers;
	std::map<TriggerId, std::map<size_t, time::time_t>> timers;
	for (const auto &[id, instance] : this->triggers_) {
		triggers.emplace(id, std::pair{instance->state(), instance->fire_count()});
		const auto &conditions = instance->conditions();
		for (size_t i = 0; i < conditions.size(); ++i) {
			if (const auto timer = std::dynamic_pointer_cast<TimerElapsedCondition>(conditions[i])) {
				timers[id].emplace(i, timer->deadline());
			}
		}
	}
	std::map<std::string, ObjectiveState> objectives;
	for (const auto &id : this->mission_state_.registered_objectives()) {
		objectives.emplace(id, this->mission_state_.objective_state(id));
	}
	std::vector<std::pair<time::time_t, TriggerId>> evaluations;
	for (const auto &pending : this->loop_->get_queue().get_event_queue().get_sorted_events()) {
		if (pending->get_entity().lock() == this->event_entity_ and pending->get_eventhandler()->id() == "trigger.evaluate") {
			evaluations.emplace_back(pending->get_time(), pending->get_params().get("trigger_id", int64_t{}));
		}
	}
	auto lifecycle = this->mission_state_.lifecycle();
	auto victory = this->mission_state_.victory_reason();
	auto defeat = this->mission_state_.defeat_reason();
	auto instruction = this->mission_state_.instruction();
	bool has_original = bool(this->original_);
	out(triggers, timers, objectives, lifecycle, victory, defeat, instruction, evaluations, has_original);
	if (this->original_) {
		this->original_->checkpoint(out);
	}
	return out.finish();
}

void TriggerRuntime::load_checkpoint(std::string_view bytes, time::time_t shift,
                                     const std::map<gamestate::entity_id_t, gamestate::entity_id_t> &ids) {
	gamestate::ai::CheckpointArchive<true> in{bytes, shift};
	std::map<TriggerId, std::pair<TriggerState, uint32_t>> triggers;
	std::map<TriggerId, std::map<size_t, time::time_t>> timers;
	std::map<std::string, ObjectiveState> objectives;
	std::vector<std::pair<time::time_t, TriggerId>> evaluations;
	MissionLifecycle lifecycle{};
	std::string victory, defeat, instruction;
	bool has_original = false;
	in(triggers, timers, objectives, lifecycle, victory, defeat, instruction, evaluations, has_original);
	ENSURE(triggers.size() == this->triggers_.size() and has_original == bool(this->original_)
	           and lifecycle <= MissionLifecycle::DEFEAT, "Save trigger layout does not match current scenario");
	for (const auto &[id, progress] : triggers) {
		ENSURE(this->triggers_.contains(id) and progress.first <= TriggerState::COMPLETED,
		       "Unknown trigger or state in save");
	}
	for (const auto &[at, id] : evaluations) {
		ENSURE(at >= this->loop_->checkpoint_time() and triggers.contains(id), "Invalid saved trigger evaluation");
	}
	for (const auto &[id, deadlines] : timers) {
		ENSURE(this->triggers_.contains(id), "Unknown trigger for saved timer");
		const auto &conditions = this->triggers_.at(id)->conditions();
		for (const auto &[index, deadline] : deadlines) {
			ENSURE(index < conditions.size(), "Unknown saved timer condition");
			const auto timer = std::dynamic_pointer_cast<TimerElapsedCondition>(conditions[index]);
			ENSURE(timer, "Saved timer type does not match scenario");
			timer->restore_deadline(deadline);
		}
	}
	if (this->original_) {
		this->original_->checkpoint(in, ids);
	}
	in.finish();
	this->loop_->discard_target_events(this->event_entity_);
	this->dependency_index_.clear();
	for (const auto &[id, progress] : triggers) {
		const auto &instance = this->triggers_.at(id);
		instance->restore_progress(progress.first, progress.second);
		for (const auto &condition : instance->conditions()) {
			if (const auto removed = std::dynamic_pointer_cast<EntityRemovedCondition>(condition)) {
				removed->rebind(*this->state_);
			}
		}
		this->index_trigger_conditions(instance);
	}
	for (const auto &[id, objective] : objectives) {
		ENSURE(objective <= ObjectiveState::COMPLETED, "Invalid saved objective state");
		this->mission_state_.init_objective(id);
		this->mission_state_.set_objective_state(id, objective);
	}
	this->mission_state_.restore_progress(lifecycle, std::move(victory), std::move(defeat), std::move(instruction));
	for (const auto &[at, id] : evaluations) {
		this->schedule_evaluation(id, at);
	}
}


// ---------------------------------------------------------------------------
// TriggerRuntime
// ---------------------------------------------------------------------------


TriggerRuntime::TriggerRuntime(
	const std::shared_ptr<openage::event::EventLoop> &loop,
	std::shared_ptr<openage::gamestate::GameState> state) :
	state_{std::move(state)},
	loop_{loop},
	event_entity_{std::make_shared<TriggerEventEntity>(loop)} {}


void TriggerRuntime::register_handlers() {
	if (not this->loop_) {
		return;
	}
	register_scenario_effect_handlers(this->loop_);
	this->loop_->add_event_handler(
		std::make_shared<TriggerEvaluateHandler>(
			this->shared_from_this()));
	this->loop_->add_event_handler(
		std::make_shared<SetObjectiveStateHandler>(
			this->shared_from_this()));
	this->loop_->add_event_handler(
		std::make_shared<ActivateTriggerHandler>(
			this->shared_from_this()));
	this->loop_->add_event_handler(
		std::make_shared<DeclareVictoryHandler>(
			this->shared_from_this()));
}


TriggerId TriggerRuntime::add_trigger(
	const gamestate::MissionTriggerDefinition &ir) {

	// Build the runtime-facing definition snapshot.
	TriggerDefinition def;
	def.id = make_trigger_id(ir.trigger_id);
	def.trigger_id = ir.trigger_id;
	def.initially_enabled = ir.initially_enabled;
	def.looping = ir.looping;
	def.delay = openage::time::time_t::from_double(ir.delay);
	def.conditions = ir.conditions;
	def.effects = ir.effects;

	// Construct the condition list. Unknown kinds log a
	// warning and are skipped (the IR's error path is the
	// writer, not the runtime).
	std::vector<std::shared_ptr<TriggerCondition>> conditions;
	for (auto &cir : def.conditions) {
		auto area = this->areas_.find(cir.target_area_id);
		if (cir.kind == "AoE2Condition" and not this->original_) throw std::invalid_argument{"Original condition requires scenario context"};
        auto c = cir.kind == "AoE2Condition" ? this->original_->condition(cir) :
            make_trigger_condition(*this->state_, def.delay, cir, area == this->areas_.end() ? nullptr : &area->second);
		if (c) {
			conditions.push_back(c);
		}
	}

	// Construct the effect list. Same skip-on-unknown-kind.
	std::vector<std::shared_ptr<TriggerEffect>> effects;
	for (auto &eir : def.effects) {
		if (eir.kind == "AoE2Effect" and not this->original_) throw std::invalid_argument{"Original effect requires scenario context"};
        auto e = eir.kind == "AoE2Effect" ? this->original_->effect(eir) : make_trigger_effect(eir);
		if (e) {
			e->set_effect_index(effects.size());
			e->set_parent_trigger_id(def.id);
			effects.push_back(e);
		}
		// Auto-register any objective referenced by a
		// SetObjective / CompleteObjective effect so the
		// SetObjectiveStateHandler's set_objective_state() call
		// lands on a known objective (otherwise it returns false
		// and the state stays unset). This keeps the runtime
		// self-contained: the trigger data is the single source
		// of truth for which objectives exist.
		if (eir.kind == "SetObjective" or eir.kind == "CompleteObjective") {
			this->mission_state_.init_objective(eir.target_scenario_object_id);
		}
	}

	// Build the instance. The instance's constructor wires
	// the effect index / parent_trigger_id (idempotent with
	// what we just set, kept here for clarity).
	auto instance = std::make_shared<TriggerInstance>(
		this->loop_, def, conditions, effects);

	// Index the trigger's conditions so the dependency
	// registry can find it on a notification.
	this->index_trigger_conditions(instance);

	this->triggers_[def.id] = instance;
	return def.id;
}


void TriggerRuntime::add_objective(const std::string &objective_id) {
	this->mission_state_.init_objective(objective_id);
}


void TriggerRuntime::index_trigger_conditions(
	const std::shared_ptr<TriggerInstance> &instance) {

	for (auto &c : instance->conditions()) {
		for (auto &key : c->dependencies()) {
			this->dependency_index_[key].push_back(instance);
		}
	}
}


void TriggerRuntime::notify_entity_removed(gamestate::entity_id_t entity_id, time::time_t at) {
	this->notify_entity_changed(entity_id, at);
}

void TriggerRuntime::load_original(const util::json::Value &config, const std::shared_ptr<gamestate::EntityFactory> &factory) {
    this->original_ = std::make_shared<OriginalScenario>(*this, this->state_, factory, config);
}

void TriggerRuntime::schedule_evaluation(TriggerId id, time::time_t at) {
    this->loop_->create_event("trigger.evaluate", this->event_entity_, this->state_, at, {{"trigger_id", static_cast<int64_t>(id)}});
}

void TriggerRuntime::notify_entity_changed(gamestate::entity_id_t entity_id, time::time_t at) {
    if (this->original_) this->original_->changed(at);

	if (not this->loop_ or not this->state_) {
		return;
	}

	DependencyKey key{DependencyKind::ENTITY,
	                  static_cast<uint64_t>(entity_id)};
	auto it = this->dependency_index_.find(key);
	if (it == this->dependency_index_.end()) {
		// No trigger is subscribed to this entity's
		// removal. Silent no-op -- the dependency
		// registry is keyed on the actual
		// (kind, key) pair, and a notification for
		// a key with no subscribers is the normal
		// case.
		return;
	}

	// Schedule a trigger.evaluate event for every
	// subscribed trigger. The events are scheduled
	// with the reference time `at` (the simulation
	// time at which the removal happened); the
	// dispatch order is determined by the openage
	// event loop's strict-weak-ordering Event
	// comparator, which the P4.1.1 commit established.
	for (auto &instance : it->second) {
		openage::event::EventHandler::param_map::map_t params{
			{"trigger_id",
			 static_cast<int64_t>(instance->trigger_id())},
		};
		this->loop_->create_event(
			"trigger.evaluate", this->event_entity_,
			this->state_, at, params);
	}
}


void TriggerRuntime::evaluate_trigger(
	TriggerId trigger_id,
	openage::time::time_t at) {

	auto it = this->triggers_.find(trigger_id);
	if (it == this->triggers_.end()) {
		log::log(MSG(warn) << "TriggerRuntime::evaluate_trigger: "
		                   << "unknown trigger_id " << trigger_id);
		return;
	}
	auto &instance = it->second;

	// WAITING_DELAY: this evaluation is the delayed fire that the
	// runtime scheduled at (notify_time + delay) when the trigger
	// first armed its delay. Re-check the conditions; fire if they
	// still hold, otherwise cancel the wait back to ARMED.
	if (instance->state() == TriggerState::WAITING_DELAY) {
		if (instance->evaluate_conditions(*this->state_, at)) {
			instance->fire(this->loop_, this->event_entity_, this->state_, at);
    if (this->original_) this->original_->complete_objective(trigger_id);
		}
		else {
			instance->cancel_delayed_fire();
		}
		return;
	}

	if (not instance->evaluate_conditions(*this->state_, at)) {
		// Conditions did not all hold; the trigger stays
		// in its current state. No fire, no effects.
		return;
	}

	// Conditions hold. If the delay is non-zero, defer: transition
	// ARMED -> WAITING_DELAY and schedule a trigger.evaluate at
	// (at + delay) so the conditions are re-checked and the trigger
	// fires once the delay has elapsed. Mission 1's defeat_enemy
	// trigger has delay=0, so the common path is the direct fire
	// below.
	if (instance->definition().delay > openage::time::time_t{0}) {
		instance->begin_delayed_fire();
		openage::time::time_t at_delay = at + instance->definition().delay;
		openage::event::EventHandler::param_map::map_t params{
			{"trigger_id",
			 static_cast<int64_t>(instance->trigger_id())},
		};
		this->loop_->create_event(
			"trigger.evaluate", this->event_entity_,
			this->state_, at_delay, params);
		return;
	}

	// Direct fire (delay == 0). Effects are enqueued in effect_index
	// order; the openage event loop dispatches them in
	// strict-weak-ordering by (time, handler_id,
	// entity_fqon, creation_seq), which is the stable
	// order across runs.
	instance->fire(this->loop_, this->event_entity_, this->state_, at);
    if (this->original_) this->original_->complete_objective(trigger_id);
}


std::shared_ptr<TriggerInstance> TriggerRuntime::trigger(
	TriggerId id) const {

	auto it = this->triggers_.find(id);
	if (it == this->triggers_.end()) {
		return nullptr;
	}
	return it->second;
}


// ---------------------------------------------------------------------------
// TriggerEvaluateHandler
// ---------------------------------------------------------------------------


TriggerEvaluateHandler::TriggerEvaluateHandler(
	const std::shared_ptr<TriggerRuntime> &runtime) :
	openage::event::OnceEventHandler{"trigger.evaluate"},
	runtime{runtime} {}


void TriggerEvaluateHandler::setup_event(
	const std::shared_ptr<openage::event::Event> & /* event */,
	const std::shared_ptr<openage::event::State> & /* state */) {
	// No dependencies. The trigger is selected by trigger_id
	// in the params; the handler dispatches synchronously
	// when the event is reached.
}


void TriggerEvaluateHandler::invoke(
	openage::event::EventLoop & /* loop */,
	const std::shared_ptr<openage::event::EventEntity> & /* target */,
	const std::shared_ptr<openage::event::State> &state,
	const openage::time::time_t &time,
	const param_map &params) {

	(void)state;
	if (not this->runtime) {
		return;
	}
	auto tid = static_cast<TriggerId>(
		params.get("trigger_id", static_cast<int64_t>(NULL_TRIGGER_ID)));
	if (tid == NULL_TRIGGER_ID) {
		return;
	}
	this->runtime->evaluate_trigger(tid, time);
}


openage::time::time_t TriggerEvaluateHandler::predict_invoke_time(
	const std::shared_ptr<openage::event::EventEntity> & /* target */,
	const std::shared_ptr<openage::event::State> & /* state */,
	const openage::time::time_t &at) {
	return at;
}


// ---------------------------------------------------------------------------
// SetObjectiveStateHandler
// ---------------------------------------------------------------------------


SetObjectiveStateHandler::SetObjectiveStateHandler(
	const std::shared_ptr<TriggerRuntime> &runtime) :
	openage::event::OnceEventHandler{"set_objective_state"},
	runtime{runtime} {}


void SetObjectiveStateHandler::setup_event(
	const std::shared_ptr<openage::event::Event> & /* event */,
	const std::shared_ptr<openage::event::State> & /* state */) {}


void SetObjectiveStateHandler::invoke(
	openage::event::EventLoop & /* loop */,
	const std::shared_ptr<openage::event::EventEntity> & /* target */,
	const std::shared_ptr<openage::event::State> &state,
	const openage::time::time_t & /* time */,
	const param_map &params) {

	(void)state;
	if (not this->runtime) {
		return;
	}
	auto objective_id = params.get<std::string>("objective_id", std::string{});
	auto target_state = params.get<std::string>("target_state", std::string{});
	if (objective_id.empty() or target_state.empty()) {
		// Contract: required-lookup failure must NOT be
		// silent. Log + record the diagnostic so the
		// operator can find the offending trigger.
		log::log(MSG(err) << "SetObjectiveStateHandler: empty "
		                   << "objective_id or target_state; "
		                   << "ignoring event");
		return;
	}
	ObjectiveState new_state = ObjectiveState::INACTIVE;
	if (target_state == "INACTIVE") {
		new_state = ObjectiveState::INACTIVE;
	}
	else if (target_state == "ACTIVE") {
		new_state = ObjectiveState::ACTIVE;
	}
	else if (target_state == "COMPLETED") {
		new_state = ObjectiveState::COMPLETED;
	}
	else {
		log::log(MSG(err) << "SetObjectiveStateHandler: unknown "
		                   << "target_state '" << target_state
		                   << "'; ignoring event");
		return;
	}
	this->runtime->mission_state().set_objective_state(objective_id, new_state);
}


openage::time::time_t SetObjectiveStateHandler::predict_invoke_time(
	const std::shared_ptr<openage::event::EventEntity> & /* target */,
	const std::shared_ptr<openage::event::State> & /* state */,
	const openage::time::time_t &at) {
	return at;
}


// ---------------------------------------------------------------------------
// ActivateTriggerHandler
// ---------------------------------------------------------------------------


ActivateTriggerHandler::ActivateTriggerHandler(
	const std::shared_ptr<TriggerRuntime> &runtime) :
	openage::event::OnceEventHandler{"activate_trigger"},
	runtime{runtime} {}


void ActivateTriggerHandler::setup_event(
	const std::shared_ptr<openage::event::Event> & /* event */,
	const std::shared_ptr<openage::event::State> & /* state */) {}


void ActivateTriggerHandler::invoke(
	openage::event::EventLoop & /* loop */,
	const std::shared_ptr<openage::event::EventEntity> & /* target */,
	const std::shared_ptr<openage::event::State> &state,
	const openage::time::time_t & /* time */,
	const param_map &params) {

	(void)state;
	if (not this->runtime) {
		return;
	}
	auto target_trigger_id_str = params.get<std::string>(
		"target_trigger_id", std::string{});
	if (target_trigger_id_str.empty()) {
		log::log(MSG(err) << "ActivateTriggerHandler: empty "
		                   << "target_trigger_id; ignoring event");
		return;
	}
	TriggerId tid = make_trigger_id(target_trigger_id_str);
	auto t = this->runtime->trigger(tid);
	if (not t) {
		log::log(MSG(err) << "ActivateTriggerHandler: unknown "
		                   << "trigger_id '" << target_trigger_id_str
		                   << "'; ignoring event");
		return;
	}
	t->set_enabled(true);
}


openage::time::time_t ActivateTriggerHandler::predict_invoke_time(
	const std::shared_ptr<openage::event::EventEntity> & /* target */,
	const std::shared_ptr<openage::event::State> & /* state */,
	const openage::time::time_t &at) {
	return at;
}


// ---------------------------------------------------------------------------
// DeclareVictoryHandler
// ---------------------------------------------------------------------------


DeclareVictoryHandler::DeclareVictoryHandler(
	const std::shared_ptr<TriggerRuntime> &runtime) :
	openage::event::OnceEventHandler{"declare_victory"},
	runtime{runtime} {}


void DeclareVictoryHandler::setup_event(
	const std::shared_ptr<openage::event::Event> & /* event */,
	const std::shared_ptr<openage::event::State> & /* state */) {}


void DeclareVictoryHandler::invoke(
	openage::event::EventLoop & /* loop */,
	const std::shared_ptr<openage::event::EventEntity> & /* target */,
	const std::shared_ptr<openage::event::State> &state,
	const openage::time::time_t & /* time */,
	const param_map &params) {

	(void)state;
	if (not this->runtime) {
		return;
	}
	auto reason = params.get<std::string>("reason", std::string{});
	if (params.get("defeat", false)) {
		this->runtime->mission_state().declare_defeat(reason);
	}
	else {
		this->runtime->mission_state().declare_victory(reason);
	}
}


openage::time::time_t DeclareVictoryHandler::predict_invoke_time(
	const std::shared_ptr<openage::event::EventEntity> & /* target */,
	const std::shared_ptr<openage::event::State> & /* state */,
	const openage::time::time_t &at) {
	return at;
}


}  // namespace openage::scenario::trigger
