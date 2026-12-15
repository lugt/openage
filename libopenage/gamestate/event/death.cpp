// Copyright 2026 the openage authors. See copying.md for legal info.

#include "death.h"

#include "event/event_loop.h"
#include "gamestate/component/api/attack.h"
#include "gamestate/component/types.h"
#include "gamestate/entity_factory.h"
#include "gamestate/game_entity.h"
#include "gamestate/system/idle.h"
#include "gamestate/system/move.h"
#include "gamestate/game_state.h"
#include "gamestate/map.h"
#include "gamestate/types.h"
#include "log/log.h"
#include "log/message.h"

import openage.gamestate.naval;
import openage.gamestate.relic;


namespace openage::gamestate::event {


DeathEventHandler::DeathEventHandler(std::shared_ptr<EntityFactory> factory) :
	openage::event::OnceEventHandler{"game.death"},
	factory{std::move(factory)} {
}


void DeathEventHandler::setup_event(
	const std::shared_ptr<openage::event::Event> & /* event */,
	const std::shared_ptr<openage::event::State> & /* state */) {
	// No dependency tracking; the idempotency gate (mark_dead) makes
	// the handler safe even if multiple death events for the same
	// target are scheduled into the queue.
}


void DeathEventHandler::invoke(
	openage::event::EventLoop &loop,
	const std::shared_ptr<openage::event::EventEntity> &target,
	const std::shared_ptr<openage::event::State> &state,
	const time::time_t &time,
	const param_map &params) {

	auto gstate = std::dynamic_pointer_cast<openage::gamestate::GameState>(state);

	auto target_id = params.get("target_id", openage::gamestate::entity_id_t{0});

	// Stale-event safety: target may have been removed between the
	// event being scheduled and this invoke. P3.4 deferred removal
	// makes this branch slightly more common (the death event can
	// arrive before the removal event has settled), so the drop is
	// still a clean no-op.
	if (not gstate->has_game_entity(target_id)) {
		log::log(MSG(info) << "DeathEventHandler: target " << target_id
		                   << " missing at t=" << time
		                   << " -- stale event, dropping (no-op)");
		return;
	}

	auto entity = gstate->get_game_entity(target_id);

	// Idempotency gate: only the FIRST death event for this entity
	// does the mark_dead + dispatch removal + stop_attackers work.
	// Subsequent events for the same target are no-ops (no log spam).
	if (not entity->mark_dead()) {
		return;
	}

	gstate->invalidate_visibility();
	gstate->invalidate_economies();
	gstate->record_enemy_loss(target_id, params.get("killer", player_id_t{UINT64_MAX}), time, true);
	entity->render_death(time);

	{
		coord::phys3 death_pos{0, 0, 0};
		if (auto pos_comp = entity->try_get_component_as<component::Position>(component::component_t::POSITION)) {
			death_pos = pos_comp->get_positions().get(time);
		}
		const auto &def = entity->definition;
		std::string cue = "unit.infantry.death";
		if (entity->has_component(component::component_t::BUILD)) {
			cue = "building.destroy";
		}
		else if (def.find("Villager") != std::string::npos) {
			cue = "unit.villager.death";
		}
		else if (def.find("Knight") != std::string::npos or def.find("Cavalry") != std::string::npos
		         or def.find("Scout") != std::string::npos or def.find("Camel") != std::string::npos) {
			cue = "unit.cavalry.death";
		}
		else if (def.find("Archer") != std::string::npos or def.find("Skirmisher") != std::string::npos) {
			cue = "unit.archer.death";
		}
		gstate->emit_audio_cue(std::move(cue), death_pos, true, 0);
	}
	log::log(MSG(info) << "DeathEventHandler: target " << target_id
	                   << " HP transition fired at t=" << time
	                   << " -- entity marked dead (idempotent gate)");

	// P3.4: dispatch the removal as a separate event so the
	// dispatcher's call stack never mutates the GameState entity
	// container mid-iteration. The RemovalEventHandler (below in the
	// pipeline) is the sole owner of remove_game_entity. DeathHandler
	// only flips the dead flag and stops attackers.
	openage::event::EventHandler::param_map::map_t removal_params{
		{"target_id", target_id},
		{"time", time},
	};
	if (not entity->embarked_units.empty()) {
		naval::kill_embarked_passengers(loop, target, gstate, *entity,
		                                params.get("killer", player_id_t{UINT64_MAX}), time);
	}
	if (this->factory and (entity->carrying_relic or entity->garrisoned_relics > 0)) {
		relic::drop_relics_on_death(loop, gstate, this->factory, *entity, time);
	}
	if (entity->is_harvestable_carcass()) {
		if (const auto map = gstate->get_map()) {
			map->get_dynamic_occupancy()->remove_entity(target_id);
		}
	}
	else {
		loop.create_event("game.removal", target, state, time, removal_params);
	}

	// Stop any attacker that currently has this target set. Iterate
	// over all alive entities and check their Attack component; this
	// is O(N) per death but the Mission 1 entity count is tiny.
	for (const auto &kv : gstate->get_game_entities()) {
		auto other = kv.second;
		if (not other or other->get_id() == target_id) {
			continue;
		}
		if (not other->has_component(
				openage::gamestate::component::component_t::ATTACK)) {
			continue;
		}
		auto attack = std::dynamic_pointer_cast<
			openage::gamestate::component::Attack>(
			other->get_component(
				openage::gamestate::component::component_t::ATTACK));
		if (attack and attack->is_active()
		    and attack->get_target_id() == target_id) {
			const auto idle_at = std::max(time, attack->get_next_attack_time());
			if (attack->is_approaching()) {
				system::Move::halt(other, gstate, time);
			}
			attack->stop_attack();
			if (other->has_component(component::component_t::IDLE)) {
				system::Idle::idle(other, idle_at);
			}
			log::log(MSG(info) << "DeathEventHandler: attacker " << other->get_id()
			                   << " stopped (target " << target_id << " dead)");
		}
	}
}


time::time_t DeathEventHandler::predict_invoke_time(
	const std::shared_ptr<openage::event::EventEntity> & /* target */,
	const std::shared_ptr<openage::event::State> & /* state */,
	const time::time_t &at) {
	return at;
}


} // namespace openage::gamestate::event
