// Copyright 2023-2023 the openage authors. See copying.md for legal info.

#include "send_command.h"

#include <algorithm>
#include <cmath>
#include <vector>

#include "coord/phys.h"
#include "event/event_loop.h"
#include "gamestate/component/internal/command_queue.h"
#include "gamestate/component/internal/commands/attack.h"
#include "gamestate/component/internal/ownership.h"
#include "gamestate/component/internal/position.h"
#include "gamestate/component/api/attack.h"
#include "gamestate/system/idle.h"
#include "gamestate/system/move.h"
#include "gamestate/component/internal/commands/move.h"
#include "gamestate/component/types.h"
#include "gamestate/game_entity.h"
#include "gamestate/component/api/gather.h"
#include "gamestate/game_state.h"
#include "gamestate/player.h"
#include "gamestate/types.h"
#include "log/log.h"


namespace openage::gamestate {
namespace component {
class CommandQueue;

namespace command {
class IdleCommand;
class MoveCommand;
} // namespace command
} // namespace component

namespace event {

Commander::Commander(const std::shared_ptr<openage::event::EventLoop> &loop) :
	openage::event::EventEntity{loop} {
}

size_t Commander::id() const {
	return 0;
}

std::string Commander::idstr() const {
	return "command_target";
}


SendCommandHandler::SendCommandHandler() :
	openage::event::OnceEventHandler{"game.send_command"} {
}

void SendCommandHandler::setup_event(const std::shared_ptr<openage::event::Event> & /* event */,
                                     const std::shared_ptr<openage::event::State> & /* state */) {
	// TODO
}

void SendCommandHandler::invoke(openage::event::EventLoop &loop,
                                const std::shared_ptr<openage::event::EventEntity> &target,
                                const std::shared_ptr<openage::event::State> &state,
                                const time::time_t &time,
                                const param_map &params) {
	auto gstate = std::dynamic_pointer_cast<openage::gamestate::GameState>(state);

	auto command_type = params.get("type", component::command::command_t::NONE);
	std::vector<gamestate::entity_id_t> ids = params.get("entity_ids",
	                                                     std::vector<gamestate::entity_id_t>{});
	const bool has_issuer = params.check_type<player_id_t>("issuer");
	const auto issuer = params.get("issuer", player_id_t{});
	if (has_issuer
	    and (not gstate->get_players().contains(issuer)
	         or gstate->get_player(issuer)->is_eliminated())) {
		return;
	}
	std::erase_if(ids, [&](entity_id_t id) {
		if (not gstate->has_game_entity(id)) {
			return true;
		}
		const auto entity = gstate->get_game_entity(id);
		const auto owner = entity->try_get_component_as<component::Ownership>(component::component_t::OWNERSHIP);
		if (entity->is_dead() or entity->is_embarked()) {
			return true;
		}
		if (owner) {
			const auto pid = owner->get_owners().get(time);
			if (gstate->get_players().contains(pid) and gstate->get_player(pid)->is_eliminated()) {
				return true;
			}
			if (has_issuer and pid != issuer) {
				return true;
			}
		}
		else if (has_issuer) {
			return true;
		}
		return false;
	});
	if (command_type == component::command::command_t::SET_RALLY) {
		const auto dest = params.get("target", coord::phys3{0, 0, 0});
		const auto target_entity_id = params.get("target_id", gamestate::entity_id_t{0});
		bool set_any = false;
		player_id_t rally_owner = has_issuer ? issuer : 0;
		for (auto id : ids) {
			const auto entity = gstate->get_game_entity(id);
			if (not entity->has_component(component::component_t::PRODUCTION)
			    and std::ranges::none_of(entity->action_options, [](const ActionOption &opt) {
				    return opt.kind == ActionKind::Train;
			    })) {
				continue;
			}
			entity->rally_point = {true, dest, target_entity_id};
			set_any = true;
			if (rally_owner == 0) {
				if (const auto ow = entity->try_get_component_as<component::Ownership>(component::component_t::OWNERSHIP)) {
					rally_owner = ow->get_owners().get(time);
				}
			}
		}
		if (set_any) {
			gstate->add_ground_marker(dest, true, rally_owner);
			gstate->emit_audio_cue("ui.gatherpoint_set", dest, true, rally_owner);
		}
		return;
	}
	if (not ids.empty() and command_type == component::command::command_t::MOVE) {
		const auto dest = params.get("target", coord::phys3{0, 0, 0});
		const player_id_t marker_owner = has_issuer ? issuer : 0;
		gstate->add_ground_marker(dest, false, marker_owner);
		gstate->emit_audio_cue("ui.button_soft", dest, true, marker_owner);
	}
	if (not ids.empty()
	    and (command_type == component::command::command_t::MOVE
	         or command_type == component::command::command_t::ATTACK)) {
		if (auto first = gstate->get_game_entity(ids.front())) {
			player_id_t cmd_owner = has_issuer ? issuer : 0;
			if (cmd_owner == 0) {
				if (auto ow = first->try_get_component_as<component::Ownership>(component::component_t::OWNERSHIP)) {
					cmd_owner = ow->get_owners().get(time);
				}
			}
			const auto &def = first->definition;
			std::string arch = "unit.infantry";
			if (def.find("Villager") != std::string::npos) {
				arch = "unit.villager";
			}
			else if (def.find("Knight") != std::string::npos or def.find("Cavalry") != std::string::npos
			         or def.find("Scout") != std::string::npos or def.find("Camel") != std::string::npos) {
				arch = "unit.cavalry";
			}
			else if (def.find("Archer") != std::string::npos or def.find("Skirmisher") != std::string::npos) {
				arch = "unit.archer";
			}
			else if (def.find("Monk") != std::string::npos) {
				arch = "unit.monk";
			}
			else if (def.find("Ram") != std::string::npos or def.find("Mangonel") != std::string::npos
			         or def.find("Trebuchet") != std::string::npos) {
				arch = "unit.siege";
			}
			else if (def.find("Ship") != std::string::npos or def.find("Galley") != std::string::npos
			         or def.find("Transport") != std::string::npos) {
				arch = "unit.ship";
			}
			gstate->emit_audio_cue(
				arch + (command_type == component::command::command_t::ATTACK ? ".attack_order" : ".move"),
				coord::phys3{0, 0, 0},
				false,
				cmd_owner);
		}
	}
	for (auto id : ids) {
		auto entity = gstate->get_game_entity(id);
		++entity->repair_order;
		if (command_type != component::command::command_t::TRADE) {
			entity->trade_state.active = false;
			++entity->trade_state.order;
		}
		if (command_type != component::command::command_t::EMBARK
		    and command_type != component::command::command_t::DISEMBARK) {
			++entity->transport_order;
		}
		if (command_type != component::command::command_t::RELIC_PICKUP
		    and command_type != component::command::command_t::RELIC_DEPOSIT
		    and command_type != component::command::command_t::RELIC_DROP) {
			++entity->relic_order;
		}
	}
	if (command_type == component::command::command_t::EMBARK) {
		const auto transport_id = params.get("target_id", gamestate::entity_id_t{0});
		for (auto id : ids) {
			auto entity = gstate->get_game_entity(id);
			++entity->heal_order;
			++entity->construction_order;
			if (entity->building_site != 0) {
				loop.create_event("game.construction", target, state, time, {
					{"entity_id", entity->building_site}, {"worker", id}, {"depart", true},
				});
				entity->building_site = 0;
			}
			if (auto gather = entity->try_get_component_as<component::Gather>(component::component_t::GATHER)) {
				gather->cancel_order();
			}
			if (auto attack = entity->try_get_component_as<component::Attack>(component::component_t::ATTACK)) {
				attack->stop_attack();
			}
		}
		openage::event::EventHandler::param_map::map_t embark_params{
			{"action", std::string{"embark"}},
			{"transport_id", transport_id},
			{"passenger_ids", ids},
		};
		if (has_issuer) {
			embark_params.emplace("issuer", issuer);
		}
		loop.create_event("game.transport", target, state, time, embark_params);
		return;
	}
	if (command_type == component::command::command_t::DISEMBARK) {
		const auto dest = params.get("target", coord::phys3{0, 0, 0});
		for (auto id : ids) {
			auto entity = gstate->get_game_entity(id);
			++entity->heal_order;
			++entity->construction_order;
			if (auto gather = entity->try_get_component_as<component::Gather>(component::component_t::GATHER)) {
				gather->cancel_order();
			}
			if (auto attack = entity->try_get_component_as<component::Attack>(component::component_t::ATTACK)) {
				attack->stop_attack();
			}
			openage::event::EventHandler::param_map::map_t disembark_params{
				{"action", std::string{"disembark"}},
				{"transport_id", id},
				{"target", dest},
			};
			if (has_issuer) {
				disembark_params.emplace("issuer", issuer);
			}
			loop.create_event("game.transport", target, state, time, disembark_params);
		}
		return;
	}
	if (command_type == component::command::command_t::TRADE) {
		const auto post_id = params.get("target_id", gamestate::entity_id_t{0});
		for (auto id : ids) {
			openage::event::EventHandler::param_map::map_t trade_params{
				{"trader_id", id},
				{"target_post_id", post_id},
			};
			if (has_issuer) {
				trade_params.emplace("issuer", issuer);
			}
			loop.create_event("game.trade", target, state, time, trade_params);
		}
		return;
	}
	if (command_type == component::command::command_t::RELIC_PICKUP
	    or command_type == component::command::command_t::RELIC_DEPOSIT
	    or command_type == component::command::command_t::RELIC_DROP) {
		const auto target_id = params.get("target_id", gamestate::entity_id_t{0});
		const std::string action =
			command_type == component::command::command_t::RELIC_PICKUP  ? "pickup" :
			command_type == component::command::command_t::RELIC_DEPOSIT ? "deposit" : "drop";
		for (auto id : ids) {
			openage::event::EventHandler::param_map::map_t relic_params{
				{"action", action},
				{"monk_id", id},
				{"target_id", target_id},
			};
			if (has_issuer) {
				relic_params.emplace("issuer", issuer);
			}
			loop.create_event("game.relic", target, state, time, relic_params);
		}
		return;
	}
	if (command_type == component::command::command_t::GATHER) {
		const auto target_id = params.get("target_id", entity_id_t{});
		const auto manual_depot = params.get("manual_depot", entity_id_t{});
		if (ids.size() > 1 and target_id != 0 and gstate->has_game_entity(target_id)) {
			const auto target_entity = gstate->get_game_entity(target_id);
			if (const auto tpos = target_entity->try_get_component_as<component::Position>(component::component_t::POSITION)) {
				const auto tpoint = tpos->get_positions().get(time);
				std::ranges::sort(ids, [&](entity_id_t a, entity_id_t b) {
					auto dist = [&](entity_id_t eid) {
						const auto pos = gstate->get_game_entity(eid)->try_get_component_as<component::Position>(component::component_t::POSITION);
						if (not pos) {
							return 1e9;
						}
						const auto p = pos->get_positions().get(time);
						return std::hypot((p.ne - tpoint.ne).to_double(), (p.se - tpoint.se).to_double());
					};
					return std::pair{dist(a), a} < std::pair{dist(b), b};
				});
			}
		}
		for (auto id : ids) {
			++gstate->get_game_entity(id)->heal_order;
			openage::event::EventHandler::param_map::map_t order{
				{"worker_id", id},
				{"resource_id", target_id},
			};
			if (manual_depot != 0) {
				order.emplace("manual_depot", manual_depot);
			}
			loop.create_event("game.gather", target, state, time, order);
		}
		return;
	}
	if (command_type == component::command::command_t::HEAL) {
		auto target_id = params.get("target_id", gamestate::entity_id_t{0});
		for (auto id : ids) {
			auto entity = gstate->get_game_entity(id);
			++entity->heal_order;
		++entity->construction_order;
			if (entity->building_site != 0) {
				loop.create_event("game.construction", target, state, time, {
					{"entity_id", entity->building_site}, {"worker", id}, {"depart", true},
				});
				entity->building_site = 0;
			}
			if (auto attack = entity->try_get_component_as<component::Attack>(component::component_t::ATTACK)) {
				attack->stop_attack();
			}
		}
		loop.create_event("game.heal", target, state, time, {
			{"entity_ids", ids}, {"target_id", target_id},
		});
		return;
	}
	for (auto id : ids) {
		auto entity = gstate->get_game_entity(id);
		++entity->heal_order;
		++entity->construction_order;
		if (entity->building_site != 0) {
			loop.create_event("game.construction", target, state, time, {
				{"entity_id", entity->building_site}, {"worker", id}, {"depart", true},
			});
			entity->building_site = 0;
		}
		auto command_queue = std::dynamic_pointer_cast<component::CommandQueue>(
			entity->get_component(component::component_t::COMMANDQUEUE));

		if (auto gather = entity->try_get_component_as<component::Gather>(component::component_t::GATHER);
		    gather and (command_type == component::command::command_t::MOVE
		                or command_type == component::command::command_t::ATTACK
		                or command_type == component::command::command_t::IDLE)) {
			gather->cancel_order();
		}
		switch (command_type) {
		case component::command::command_t::IDLE: {
			while (not command_queue->get_queue().empty(time)) {
				command_queue->pop_command(time);
			}
			if (auto attack = entity->try_get_component_as<component::Attack>(component::component_t::ATTACK)) {
				attack->stop_attack();
			}
			system::Move::halt(entity, gstate, time);
			if (entity->has_component(component::component_t::IDLE)) {
				system::Idle::idle(entity, time);
			}
			break;
		}
		case component::command::command_t::MOVE: {
			if (entity->is_transformable and entity->unpacked) {
				if (const auto owner = entity->try_get_component_as<component::Ownership>(component::component_t::OWNERSHIP)) {
					gstate->set_action_feedback(owner->get_owners().get(time), "Pack Trebuchet before moving.", true);
				}
				break;
			}
			auto dest = params.get("target", coord::phys3{0, 0, 0});
			log::log(MSG(info) << "SendCommandHandler: MOVE for " << ids.size()
			                   << " entities at t=" << time
			                   << " dest=(" << dest.ne << "," << dest.se << ")");
			command_queue->add_command(
				time,
				std::make_shared<component::command::MoveCommand>(dest));
			break;
		}

		case component::command::command_t::ATTACK: {
			if (entity->is_transformable and not entity->unpacked) {
				if (const auto owner = entity->try_get_component_as<component::Ownership>(component::component_t::OWNERSHIP)) {
					gstate->set_action_feedback(owner->get_owners().get(time), "Unpack Trebuchet before attacking.", true);
				}
				break;
			}
			auto target_id = params.get("target_id", gamestate::entity_id_t{0});
			log::log(MSG(info) << "SendCommandHandler: ATTACK for " << ids.size()
			                   << " entities at t=" << time
			                   << " target_id=" << target_id);
			// Enqueue the AttackCommand (carries attacker+target) so it flows
			// through the standard CommandQueue dispatch path. The command is
			// consumed by AttackHandler (game.attack event) below -- it is NOT
			// processed by the activity graph.
			command_queue->add_command(
				time,
				std::make_shared<component::command::AttackCommand>(id, target_id));
			break;
		}

		// TODO(Phase A6/C1-C3): construct the matching command class for each
		// remaining type. We intentionally log instead of silently dropping so test
		// data wiring problems surface instead of looking like no-op orders.
		case component::command::command_t::BUILD:
		case component::command::command_t::TRAIN:
		default:
			log::log(MSG(warn) << "SendCommandHandler: unhandled command_type "
			                   << static_cast<int>(command_type)
			                   << " (command class not yet implemented)");
			break;
		}
	}

	// ATTACK is processed by the event-driven AttackSystem, not the activity
	// graph. Emit one "game.attack" event (carrying all attacker IDs + the
	// target ID) so AttackHandler can consume the AttackCommand(s) we just
	// enqueued. create_event() pushes this directly into the event_queue, so
	// it fires in the current execute_events pass -- before the add_command()
	// change reschedules process_command (which travels through the changes
	// set and fires in a later reach_time iteration). That ordering means the
	// ATTACK is consumed before the activity graph looks at the queue, so the
	// activity never loops on an unconsumed ATTACK command.
	if (command_type == component::command::command_t::ATTACK) {
		auto target_id = params.get("target_id", gamestate::entity_id_t{0});
		openage::event::EventHandler::param_map::map_t attack_params{
			{"entity_ids", ids},
			{"target_id", target_id},
		};
		loop.create_event("game.attack", target, state, time, attack_params);
	}
}

time::time_t SendCommandHandler::predict_invoke_time(const std::shared_ptr<openage::event::EventEntity> & /* target */,
                                                     const std::shared_ptr<openage::event::State> & /* state */,
                                                     const time::time_t &at) {
	return at;
}

} // namespace event
} // namespace openage::gamestate
