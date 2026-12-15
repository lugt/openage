// Copyright 2026-2026 the openage authors. See copying.md for legal info.

#include "attack.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <numbers>
#include <optional>
#include <utility>
#include <vector>

#include "coord/phys.h"
#include "coord/tile.h"
#include "curve/continuous.h"
#include "curve/segmented.h"
#include "event/event_loop.h"
#include "gamestate/component/api/attack.h"
#include "gamestate/component/api/build.h"
#include "gamestate/component/api/live.h"
#include "gamestate/component/internal/command_queue.h"
#include "gamestate/component/internal/commands/attack.h"
#include "gamestate/component/internal/commands/types.h"
#include "gamestate/component/internal/position.h"
#include "gamestate/component/internal/ownership.h"
#include "gamestate/component/types.h"
#include "gamestate/game_entity.h"
#include "gamestate/game_state.h"
#include "gamestate/map.h"
#include "gamestate/player.h"
#include "gamestate/system/idle.h"
#include "gamestate/system/move.h"
#include "gamestate/types.h"
#include "log/log.h"
#include "log/message.h"
#include "pathfinding/attack_approach.h"
#include "renderer/render_factory.h"
#include "renderer/stages/world/render_entity.h"


namespace openage::gamestate::event {

AttackHandler::AttackHandler() :
	openage::event::OnceEventHandler{"game.attack"} {
}

void AttackHandler::setup_event(const std::shared_ptr<openage::event::Event> & /* event */,
                                const std::shared_ptr<openage::event::State> & /* state */) {
	// TODO
}

void AttackHandler::invoke(openage::event::EventLoop &loop,
                           const std::shared_ptr<openage::event::EventEntity> &target,
                           const std::shared_ptr<openage::event::State> &state,
                           const time::time_t &time,
                           const param_map &params) {
	auto gstate = std::dynamic_pointer_cast<openage::gamestate::GameState>(state);

	std::vector<gamestate::entity_id_t> ids = params.get(
		"entity_ids",
		std::vector<gamestate::entity_id_t>{});
	auto target_id = params.get("target_id", gamestate::entity_id_t{0});

	log::log(MSG(info) << "AttackHandler: invoke for " << ids.size()
	                   << " attacker(s) at t=" << time
	                   << " target_id=" << target_id);

	for (auto attacker_id : ids) {
		if (not gstate->has_game_entity(attacker_id)) {
			log::log(MSG(warn) << "AttackHandler: attacker " << attacker_id
			                   << " not found in state");
			continue;
		}
		auto entity = gstate->get_game_entity(attacker_id);

		if (entity->is_dead() or entity->is_embarked()) {
			continue;
		}
		std::shared_ptr<component::Attack> attack_comp;
		if (entity->has_component(component::component_t::ATTACK)) {
			attack_comp = std::dynamic_pointer_cast<component::Attack>(
				entity->get_component(component::component_t::ATTACK));
		}
		if (not attack_comp or (entity->is_transformable and not entity->unpacked)) {
			log::log(MSG(warn) << "AttackHandler: attacker " << attacker_id
			                   << " has no Attack component or is packed");
			continue;
		}

		// A fresh ATTACK (SendCommandHandler) enqueues an AttackCommand and
		// emits this event; a follow-up re-evaluation (scheduled below after
		// an approach move) carries no new command. Distinguish by whether an
		// ATTACK command is waiting in the queue: if so, this is a new attack
		// (which also overrides any pending command); otherwise reuse the
		// target already recorded on the Attack component.
		const bool followup = params.get("followup", false);
		bool is_new_attack = false;
		entity_id_t resolved_target = target_id;
		auto command_queue = std::dynamic_pointer_cast<component::CommandQueue>(
			entity->get_component(component::component_t::COMMANDQUEUE));
		if (not followup and command_queue and not command_queue->get_queue().empty(time)) {
			while (not command_queue->get_queue().empty(time)) {
				auto command = command_queue->pop_command(time);
				if (not command) {
					break;
				}
				if (command->get_type() == component::command::command_t::ATTACK) {
					auto attack_cmd = std::dynamic_pointer_cast<component::command::AttackCommand>(command);
					resolved_target = attack_cmd->get_target();
					is_new_attack = true;
					break;
				}
				log::log(MSG(warn) << "AttackHandler: discarded pending command type="
				                   << static_cast<int>(command->get_type())
				                   << " for attacker " << attacker_id
				                   << " (overridden by new ATTACK)");
			}
		}
		if (not is_new_attack) {
			if (not attack_comp->is_active()) {
				log::log(MSG(warn) << "AttackHandler: no AttackCommand and no active "
				                   << "attack for attacker " << attacker_id
				                   << " (spurious event)");
				continue;
			}
			resolved_target = attack_comp->get_target_id();
			if (followup and (resolved_target != target_id
			                  or params.get("order_id", uint64_t{0}) != attack_comp->get_order_id())) {
				continue;
			}
		}

		if (not gstate->has_game_entity(resolved_target)) {
			log::log(MSG(warn) << "AttackHandler: target " << resolved_target
			                   << " not found; "
			                   << (is_new_attack ? "attack dropped"
			                                     : "target gone, stopping attack"));
			if (attack_comp->is_active()) {
				if (attack_comp->is_approaching()) {
					system::Move::halt(entity, gstate, time);
				}
				attack_comp->stop_attack();
				if (entity->has_component(component::component_t::IDLE)) {
					system::Idle::idle(entity, time);
				}
			}
			continue;
		}
		auto target_entity = gstate->get_game_entity(resolved_target);
		if (target_entity->is_dead() or target_entity->is_embarked()) {
			attack_comp->stop_attack();
			continue;
		}
		auto source_owner = entity->try_get_component_as<component::Ownership>(component::component_t::OWNERSHIP);
		auto target_owner = target_entity->try_get_component_as<component::Ownership>(component::component_t::OWNERSHIP);
		if (source_owner and gstate->get_player(source_owner->get_owners().get(time))->is_eliminated()) {
			attack_comp->stop_attack();
			continue;
		}
		if (source_owner and target_owner
		    and not (entity->wildlife_predator and gstate->get_player(source_owner->get_owners().get(time))->is_gaia)
		    and gstate->get_stance(source_owner->get_owners().get(time), target_owner->get_owners().get(time))
		            != DiplomaticStance::Enemy) {
			if (attack_comp->is_active()) {
				if (attack_comp->is_approaching()) {
					system::Move::halt(entity, gstate, time);
				}
				attack_comp->stop_attack();
				if (entity->has_component(component::component_t::IDLE)) {
					system::Idle::idle(entity, time);
				}
			}
			continue;
		}

		auto attacker_pos_comp = std::dynamic_pointer_cast<component::Position>(
			entity->get_component(component::component_t::POSITION));
		auto target_pos_comp = std::dynamic_pointer_cast<component::Position>(
			target_entity->get_component(component::component_t::POSITION));
		if (not(attacker_pos_comp and target_pos_comp)) {
			log::log(MSG(warn) << "AttackHandler: attacker " << attacker_id
			                   << " or target " << resolved_target
			                   << " missing Position component");
			continue;
		}

		double range = attack_comp->get_attack_range();
		auto attacker_pos = attacker_pos_comp->get_positions().get(time);
		auto target_pos = target_pos_comp->get_positions().get(time);
		double dist = pathfinding::attack_distance(*entity, attacker_pos, *target_entity, target_pos);
		bool in_range = dist <= range;
		log::log(MSG(info) << "AttackHandler: attacker=" << attacker_id
		                   << " target=" << resolved_target
		                   << " dist=" << dist
		                   << " range=" << range
		                   << " in_range=" << in_range
		                   << " new_attack=" << is_new_attack);

		if (is_new_attack) {
			if (entity->has_component(component::component_t::MOVE)) {
				system::Move::halt(entity, gstate, time);
				if (entity->has_component(component::component_t::IDLE)) {
					system::Idle::idle(entity, time);
				}
			}
			attack_comp->start_attack(resolved_target, time);
		}

		auto schedule_followup = [&](const time::time_t &when, int retries = 0) {
			openage::event::EventHandler::param_map::map_t followup_params{
				{"entity_ids", std::vector<entity_id_t>{attacker_id}},
				{"target_id", resolved_target},
				{"followup", true},
				{"order_id", attack_comp->get_order_id()},
				{"approach_retries", retries},
			};
			loop.create_event("game.attack", target, state, when, followup_params);
		};
		if (in_range) {
			attack_comp->set_approaching(false);

			// Cooldown gate: only land a hit when the cooldown has
			// elapsed since the last hit. The first hit is allowed
			// immediately because start_attack() initialised
			// next_attack_time to the attack start time.
			if (time >= attack_comp->get_next_attack_time()) {
				attacker_pos_comp->set_position(time, attacker_pos);
				if (attacker_pos != target_pos) {
					attacker_pos_comp->set_angle(time, (target_pos - attacker_pos).to_angle());
				}
				entity->play_animation(attack_comp->get_ability(), time);
				if (attack_comp->is_convert()) {
					auto attacker_owner = entity->try_get_component_as<component::Ownership>(component::component_t::OWNERSHIP);
					auto target_owner = target_entity->try_get_component_as<component::Ownership>(component::component_t::OWNERSHIP);
					if (not attacker_owner or not target_owner
					    or entity->carrying_relic
					    or target_entity->has_component(component::component_t::BUILD)
					    or target_entity->definition.ends_with(".Monk")
					    or target_owner->get_owners().get(time) == attacker_owner->get_owners().get(time)) {
						attack_comp->stop_attack();
						continue;
					}
					++attack_comp->convert_rounds;
					if (attack_comp->convert_rounds >= 4) {
						gstate->record_enemy_loss(resolved_target, attacker_owner->get_owners().get(time), time);
						target_owner->set_owner(time, attacker_owner->get_owners().get(time));
						gstate->invalidate_visibility();
						gstate->invalidate_economies();
						if (auto target_attack = target_entity->try_get_component_as<component::Attack>(component::component_t::ATTACK)) {
							target_attack->stop_attack();
						}
						attack_comp->stop_attack();
						if (entity->has_component(component::component_t::IDLE)) {
							system::Idle::idle(entity, time);
						}
						continue;
					}
					auto next_hit = time + time::time_t::from_double(attack_comp->get_cooldown());
					attack_comp->set_next_attack_time(next_hit);
					schedule_followup(next_hit);
					continue;
				}
				const auto live = target_entity->try_get_component_as<component::Live>(
					component::component_t::LIVE);
				int64_t damage = live and live->get_resistance()
				               ? attack_comp->get_damage_against(*live->get_resistance())
				               : attack_comp->get_damage();
				auto health_fqon = attack_comp->get_health_attribute_fqon();
				const player_id_t killer_id = source_owner ? source_owner->get_owners().get(time) : player_id_t{UINT64_MAX};

				if (attack_comp->is_ranged_projectile()) {
					const double min_range = attack_comp->get_min_range();
					if (dist >= min_range and damage > 0 and not health_fqon.empty()) {
						const auto spec = attack_comp->get_projectile_spec();
						coord::phys3 aim_point = target_pos;
						const double raw_horiz = std::hypot(
							(target_pos.ne - attacker_pos.ne).to_double(),
							(target_pos.se - attacker_pos.se).to_double());
						const bool has_ballistics = source_owner
						    and gstate->get_player(killer_id)->has_researched(
								"de2_base.data.tech.generic.ballistics.ballistics.Ballistics");
						if (has_ballistics) {
							const double dt = 0.1;
							const auto next_pos = target_pos_comp->get_positions().get(
								time + time::time_t::from_double(dt));
							const double vx = (next_pos.ne - target_pos.ne).to_double() / dt;
							const double vy = (next_pos.se - target_pos.se).to_double() / dt;
							double t_est = raw_horiz / std::max(spec.speed, 1.0);
							for (int iter = 0; iter < 2; ++iter) {
								const double lead_ne = target_pos.ne.to_double() + vx * t_est;
								const double lead_se = target_pos.se.to_double() + vy * t_est;
								t_est = std::hypot(lead_ne - attacker_pos.ne.to_double(),
								                   lead_se - attacker_pos.se.to_double())
								      / std::max(spec.speed, 1.0);
							}
							aim_point.ne = coord::phys_t{target_pos.ne.to_double() + vx * t_est};
							aim_point.se = coord::phys_t{target_pos.se.to_double() + vy * t_est};
						}

						uint64_t seed = static_cast<uint64_t>(attacker_id) * 0x9E3779B97F4A7C15ULL
						              ^ static_cast<uint64_t>(resolved_target) * 0xBF58476D1CE4E5B9ULL
						              ^ static_cast<uint64_t>(time.get_raw_value()) * 0x94D049BB133111EBULL;
						seed ^= seed >> 30;
						seed *= 0xBF58476D1CE4E5B9ULL;
						seed ^= seed >> 27;
						const double roll = static_cast<double>(seed & 0xFFFFULL) / 65536.0;
						const double angle_rad = static_cast<double>((seed >> 16) & 0xFFFFULL)
						                       / 65536.0 * (2.0 * std::numbers::pi);
						if (roll * 100.0 > spec.accuracy) {
							const double spread = std::max(0.1, spec.dispersion)
							                    * std::max(0.5, dist / std::max(range, 1.0));
							aim_point.ne = coord::phys_t{aim_point.ne.to_double() + std::cos(angle_rad) * spread};
							aim_point.se = coord::phys_t{aim_point.se.to_double() + std::sin(angle_rad) * spread};
						}

						const double horiz_dist = std::hypot(
							(aim_point.ne - attacker_pos.ne).to_double(),
							(aim_point.se - attacker_pos.se).to_double());
						const double flight_time = std::max(0.08, horiz_dist / std::max(spec.speed, 1.0));
						const auto impact_time = time + time::time_t::from_double(flight_time);
						const double hit_radius = std::max(
							0.45,
							std::max(target_entity->footprint().radius_x(),
							         target_entity->footprint().radius_y()));

						if (auto rf = gstate->get_render_factory(); rf and not spec.sprite_path.empty()) {
							auto proj_render = rf->add_world_render_entity();
							coord::phys3 launch_pos = attacker_pos;
							launch_pos.up = launch_pos.up + coord::phys_t{0.6};
							curve::Continuous<coord::phys3> pos_curve{
								gstate->get_event_loop(), 0, "", nullptr, launch_pos};
							const double arc_height = std::clamp(horiz_dist * 0.12, 0.25, 2.5);
							for (int k = 0; k <= 6; ++k) {
								const double u = static_cast<double>(k) / 6.0;
								const auto kt = time + time::time_t::from_double(flight_time * u);
								coord::phys3 kp{
									coord::phys_t{attacker_pos.ne.to_double() + (aim_point.ne - attacker_pos.ne).to_double() * u},
									coord::phys_t{attacker_pos.se.to_double() + (aim_point.se - attacker_pos.se).to_double() * u},
									coord::phys_t{attacker_pos.up.to_double() * (1.0 - u)
									              + aim_point.up.to_double() * u
									              + 0.6 * (1.0 - u) + 0.2 * u
									              + arc_height * 4.0 * u * (1.0 - u)},
								};
								pos_curve.set_insert(kt, kp);
							}
							curve::Segmented<coord::phys_angle_t> angle_curve{gstate->get_event_loop(), 0};
							const auto face = (aim_point != attacker_pos)
							                      ? (aim_point - attacker_pos).to_angle()
							                      : coord::phys_angle_t::zero();
							angle_curve.set_insert(time, face);
							proj_render->update(0, pos_curve, angle_curve, spec.sprite_path, time,
							                    static_cast<uint32_t>(killer_id));
							proj_render->mark_removed(impact_time);
						}

						const uint64_t proj_id = gstate->add_projectile(ActiveProjectile{
							.attacker_id = attacker_id,
							.owner = killer_id,
							.target_id = resolved_target,
							.start = attacker_pos,
							.aim_point = aim_point,
							.launch_time = time,
							.impact_time = impact_time,
							.speed = spec.speed,
							.hit_radius = hit_radius,
							.splash_radius = spec.splash_radius,
						});
						loop.create_event("game.projectile_impact", target, state, impact_time, {
							{"projectile_id", proj_id},
							{"attacker_id", attacker_id},
							{"target_id", resolved_target},
							{"killer", killer_id},
							{"damage", damage},
							{"health_fqon", health_fqon},
							{"aim_ne", aim_point.ne.to_double()},
							{"aim_se", aim_point.se.to_double()},
							{"hit_radius", hit_radius},
							{"splash_radius", spec.splash_radius},
						});
						gstate->emit_audio_cue(
							spec.splash_radius > 0.0 ? "combat.siege" : "combat.arrow",
							attacker_pos,
							true,
							killer_id);
					}
					auto next_hit = time + time::time_t::from_double(attack_comp->get_cooldown());
					attack_comp->set_next_attack_time(next_hit);
					schedule_followup(next_hit);
					continue;
				}

				if (damage > 0 and not health_fqon.empty()) {
					// P3.2: route damage through the dedicated
					// game.apply_discrete_effect event so the Live curve
					// is mutated by ApplyDiscreteEffectHandler rather
					// than by direct set_attribute here. The handler is
					// responsible for the read-modify-write; AttackHandler
					// only knows the damage amount and target attribute.
					openage::event::EventHandler::param_map::map_t effect_params{
						{"target_id", resolved_target},
						{"amount", damage},
						{"killer", killer_id},
						{"attribute_fqon", health_fqon},
					};
					loop.create_event("game.apply_discrete_effect",
					                  target, state, time, effect_params);
					{
						gstate->emit_audio_cue("combat.melee", target_pos, true, killer_id);

						if (auto victim_entity = gstate->get_game_entity(resolved_target)) {
							if (auto victim_owner = victim_entity->try_get_component_as<component::Ownership>(
								    component::component_t::OWNERSHIP)) {
								auto victim_pid = victim_owner->get_owners().get(time);
								if (victim_pid != 0 and victim_pid != killer_id) {
									bool is_town = victim_entity->has_component(component::component_t::BUILD)
									    or victim_entity->definition.find("Villager") != std::string::npos;
									gstate->emit_audio_cue(
										is_town ? "ui.under_attack_town" : "ui.under_attack",
										target_pos,
										false,
										victim_pid);
								}
							}
						}
					}
					log::log(MSG(info) << "AttackHandler: hit attacker=" << attacker_id
					                   << " target=" << resolved_target
					                   << " damage=" << damage
					                   << " dispatched ApplyDiscreteEffect event at t=" << time);

					if (entity->definition.find("demolition_") != std::string::npos) {
						for (const auto &[other_id, other_entity] : gstate->get_game_entities()) {
							if (other_id == attacker_id or other_id == resolved_target
							    or not other_entity or other_entity->is_dead() or other_entity->is_embarked()) {
								continue;
							}
							auto other_owner = other_entity->try_get_component_as<component::Ownership>(
								component::component_t::OWNERSHIP);
							auto other_pos = other_entity->try_get_component_as<component::Position>(
								component::component_t::POSITION);
							if (not other_pos or not other_entity->has_component(component::component_t::LIVE)) {
								continue;
							}
							if (source_owner and other_owner
							    and gstate->get_stance(killer_id, other_owner->get_owners().get(time))
							            != DiplomaticStance::Enemy) {
								continue;
							}
							const auto p = other_pos->get_positions().get(time);
							if (std::hypot((p.ne - target_pos.ne).to_double(),
							               (p.se - target_pos.se).to_double()) <= 2.5) {
								loop.create_event("game.apply_discrete_effect", target, state, time, {
									{"target_id", other_id},
									{"amount", damage},
									{"killer", killer_id},
									{"attribute_fqon", health_fqon},
								});
							}
						}
						attack_comp->stop_attack();
						loop.create_event("game.death", target, state, time, {
							{"target_id", attacker_id},
							{"killer", killer_id},
						});
						continue;
					}
				}
				else {
					log::log(MSG(warn) << "AttackHandler: cannot hit attacker=" << attacker_id
					                   << " target=" << resolved_target
					                   << " damage=" << damage
					                   << " health_fqon_set=" << (not health_fqon.empty()));
				}

				// Schedule the next cooldown tick regardless of whether
				// the effect was dispatched. next_attack_time is set on
				// the Attack component so a concurrent re-entry from the
				// same event pass does not double-fire.
				auto next_hit = time + time::time_t::from_double(attack_comp->get_cooldown());
				attack_comp->set_next_attack_time(next_hit);

				schedule_followup(next_hit);
			}
			else {
				schedule_followup(attack_comp->get_next_attack_time());
			}
		}
		else if (entity->has_component(component::component_t::MOVE)) {
			attack_comp->set_approaching(true);
			auto map = gstate->get_map();
			auto navigation = map ? map->get_navigation_service(*entity) : nullptr;
			auto move_time = time::time_t::zero();
			if (navigation) {
				const auto approach = pathfinding::find_attack_approach(
					gstate, attacker_id, resolved_target, *navigation, time);
				if (approach.status == pathfinding::AttackApproachStatus::APPROACH_FOUND) {
					std::vector<coord::phys3> route;
					route.reserve(approach.waypoints.size() + 1);
					for (const auto &cell : approach.waypoints) {
						route.push_back(coord::tile{cell.x, cell.y}.to_phys3_center());
					}
					if (route.size() == 1) {
						// The current tile's center can be in range even when
						// the unit's current position in that tile is not.
						route.insert(route.begin(), attacker_pos);
					}
					move_time = system::Move::move_along_path(entity, gstate, std::move(route), time);
				}
			}
			else {
				move_time = system::Move::move_default(entity, gstate, target_pos, time);
			}

			const auto retries = params.get("approach_retries", 0);
			if (move_time > time::time_t::zero()) {
				schedule_followup(time + move_time);
			}
			else if (navigation and retries < 6) {
				// Nearby troops may still be moving into position. Retry
				// briefly, without keeping unreachable orders alive forever.
				schedule_followup(time + time::time_t::from_double(0.5), retries + 1);
			}
			else {
				attack_comp->stop_attack();
			}
		}
		else {
			attack_comp->stop_attack();
		}
	}
}

time::time_t AttackHandler::predict_invoke_time(const std::shared_ptr<openage::event::EventEntity> & /* target */,
                                                const std::shared_ptr<openage::event::State> & /* state */,
                                                const time::time_t &at) {
	return at;
}

HealHandler::HealHandler() :
	openage::event::OnceEventHandler{"game.heal"} {}

void HealHandler::setup_event(const std::shared_ptr<openage::event::Event> &,
                              const std::shared_ptr<openage::event::State> &) {}

void HealHandler::invoke(openage::event::EventLoop &loop,
                         const std::shared_ptr<openage::event::EventEntity> &target,
                         const std::shared_ptr<openage::event::State> &state,
                         const time::time_t &time,
                         const param_map &params) {
	auto gstate = std::dynamic_pointer_cast<openage::gamestate::GameState>(state);
	const auto target_id = params.get("target_id", entity_id_t{0});
	if (not gstate->has_game_entity(target_id)) {
		return;
	}
	auto patient = gstate->get_game_entity(target_id);
	auto patient_live = patient->try_get_component_as<component::Live>(component::component_t::LIVE);
	auto patient_pos_comp = patient->try_get_component_as<component::Position>(component::component_t::POSITION);
	auto patient_owner = patient->try_get_component_as<component::Ownership>(component::component_t::OWNERSHIP);
	if (patient->is_dead() or not patient_live or not patient_pos_comp or not patient_owner) {
		return;
	}
	const nyan::fqon_t health = "de2_base.data.util.attribute.types.Health";
	const auto current_hp = patient_live->get_attribute_value(time, health);
	const auto max_hp = patient_live->get_attribute_max(health);
	if (not current_hp or not max_hp or *current_hp >= *max_hp) {
		return;
	}
	const auto patient_pos = patient_pos_comp->get_positions().get(time);
	const bool followup = params.get("followup", false);
	for (const auto healer_id : params.get("entity_ids", std::vector<entity_id_t>{})) {
		if (not gstate->has_game_entity(healer_id)) {
			continue;
		}
		auto healer = gstate->get_game_entity(healer_id);
		auto healer_pos_comp = healer->try_get_component_as<component::Position>(component::component_t::POSITION);
		auto healer_owner = healer->try_get_component_as<component::Ownership>(component::component_t::OWNERSHIP);
		if (healer->is_dead() or healer->carrying_relic or not healer->heal_ability or not healer_pos_comp or not healer_owner
		    or healer_owner->get_owners().get(time) != patient_owner->get_owners().get(time)
		    or patient->has_component(component::component_t::BUILD)) {
			continue;
		}
		const auto order = followup ? params.get("order_id", uint64_t{0}) : ++healer->heal_order;
		if (followup and order != healer->heal_order) {
			continue;
		}
		const auto healer_pos = healer_pos_comp->get_positions().get(time);
		const double dist = (patient_pos - healer_pos).length();
		const double max_range = healer->heal_ability->get_float("RangedContinuousEffect.max_range");
		if (dist <= max_range + 0.5) {
			healer->play_animation(*healer->heal_ability, time);
			const auto next_hp = std::min(*max_hp, *current_hp + 2);
			patient_live->set_attribute(time, health, next_hp);
			if (next_hp < *max_hp) {
				loop.create_event("game.heal", target, state, time + time::time_t::from_double(0.5), {
					{"entity_ids", std::vector<entity_id_t>{healer_id}},
					{"target_id", target_id},
					{"followup", true},
					{"order_id", order},
				});
			}
			else if (healer->has_component(component::component_t::IDLE)) {
				system::Idle::idle(healer, time);
			}
		}
		else if (healer->has_component(component::component_t::MOVE)) {
			const auto move_time = system::Move::move_default(healer, gstate, patient_pos, time);
			if (move_time > time::time_t::zero()) {
				loop.create_event("game.heal", target, state, time + move_time, {
					{"entity_ids", std::vector<entity_id_t>{healer_id}},
					{"target_id", target_id},
					{"followup", true},
					{"order_id", order},
				});
			}
		}
	}
}

time::time_t HealHandler::predict_invoke_time(const std::shared_ptr<openage::event::EventEntity> &,
                                              const std::shared_ptr<openage::event::State> &,
                                              const time::time_t &at) {
	return at;
}

ProjectileImpactHandler::ProjectileImpactHandler() :
	openage::event::OnceEventHandler{"game.projectile_impact"} {}

void ProjectileImpactHandler::setup_event(const std::shared_ptr<openage::event::Event> &,
                                          const std::shared_ptr<openage::event::State> &) {}

void ProjectileImpactHandler::invoke(openage::event::EventLoop &loop,
                                     const std::shared_ptr<openage::event::EventEntity> &target,
                                     const std::shared_ptr<openage::event::State> &state,
                                     const time::time_t &time,
                                     const param_map &params) {
	auto gstate = std::dynamic_pointer_cast<openage::gamestate::GameState>(state);
	const auto proj_id = params.get("projectile_id", uint64_t{0});
	gstate->remove_projectile(proj_id);

	const auto target_id = params.get("target_id", entity_id_t{0});
	const auto killer_id = params.get("killer", player_id_t{UINT64_MAX});
	const auto damage = params.get("damage", int64_t{0});
	const auto health_fqon = params.get("health_fqon", nyan::fqon_t{});
	if (damage <= 0 or health_fqon.empty()) {
		return;
	}
	const double aim_ne = params.get("aim_ne", 0.0);
	const double aim_se = params.get("aim_se", 0.0);
	const double hit_radius = params.get("hit_radius", 0.45);
	const double splash_radius = params.get("splash_radius", 0.0);

	if (splash_radius > 0.0) {
		for (const auto &[other_id, other] : gstate->get_game_entities()) {
			if (not other or other->is_dead() or other->is_embarked()
			    or not other->has_component(component::component_t::LIVE)) {
				continue;
			}
			auto owner_comp = other->try_get_component_as<component::Ownership>(component::component_t::OWNERSHIP);
			if (owner_comp and gstate->get_stance(killer_id, owner_comp->get_owners().get(time))
			                       != DiplomaticStance::Enemy) {
				continue;
			}
			auto pos_comp = other->try_get_component_as<component::Position>(component::component_t::POSITION);
			if (not pos_comp) {
				continue;
			}
			const auto pos = pos_comp->get_positions().get(time);
			const double d = std::hypot(pos.ne.to_double() - aim_ne, pos.se.to_double() - aim_se);
			if (d <= splash_radius) {
				const double scale = std::max(0.5, 1.0 - 0.5 * (d / splash_radius));
				const auto scaled = std::max<int64_t>(1, static_cast<int64_t>(std::llround(damage * scale)));
				loop.create_event("game.apply_discrete_effect", target, state, time, {
					{"target_id", other_id},
					{"amount", scaled},
					{"killer", killer_id},
					{"attribute_fqon", health_fqon},
				});
			}
		}
		return;
	}

	if (gstate->has_game_entity(target_id)) {
		auto target_entity = gstate->get_game_entity(target_id);
		if (not target_entity->is_dead() and not target_entity->is_embarked()
		    and target_entity->has_component(component::component_t::LIVE)) {
			if (auto pos_comp = target_entity->try_get_component_as<component::Position>(
					component::component_t::POSITION)) {
				const auto actual = pos_comp->get_positions().get(time);
				const double d = std::hypot(actual.ne.to_double() - aim_ne, actual.se.to_double() - aim_se);
				if (d <= hit_radius) {
					loop.create_event("game.apply_discrete_effect", target, state, time, {
						{"target_id", target_id},
						{"amount", damage},
						{"killer", killer_id},
						{"attribute_fqon", health_fqon},
					});
					return;
				}
			}
		}
	}

	// Target dodged or shot scattered: check for a stray hit on another live enemy at aim_point.
	for (const auto &[other_id, other] : gstate->get_game_entities()) {
		if (other_id == target_id or not other or other->is_dead() or other->is_embarked()
		    or not other->has_component(component::component_t::LIVE)) {
			continue;
		}
		auto owner_comp = other->try_get_component_as<component::Ownership>(component::component_t::OWNERSHIP);
		if (not owner_comp
		    or gstate->get_stance(killer_id, owner_comp->get_owners().get(time)) != DiplomaticStance::Enemy) {
			continue;
		}
		auto pos_comp = other->try_get_component_as<component::Position>(component::component_t::POSITION);
		if (not pos_comp) {
			continue;
		}
		const auto pos = pos_comp->get_positions().get(time);
		if (std::hypot(pos.ne.to_double() - aim_ne, pos.se.to_double() - aim_se) <= 0.45) {
			loop.create_event("game.apply_discrete_effect", target, state, time, {
				{"target_id", other_id},
				{"amount", std::max<int64_t>(1, damage / 2)},
				{"killer", killer_id},
				{"attribute_fqon", health_fqon},
			});
			return;
		}
	}
}

time::time_t ProjectileImpactHandler::predict_invoke_time(const std::shared_ptr<openage::event::EventEntity> &,
                                                          const std::shared_ptr<openage::event::State> &,
                                                          const time::time_t &at) {
	return at;
}

} // namespace openage::gamestate::event
