// Copyright 2022-2024 the openage authors. See copying.md for legal info.

#include "game_entity.h"

#include <algorithm>
#include <iterator>

#include "error/error.h"
#include "gamestate/api/ability.h"
#include "gamestate/api/animation.h"
#include "gamestate/api/types.h"
#include "gamestate/api/property.h"
#include "gamestate/component/api/idle.h"
#include "gamestate/component/api/gather.h"
#include "gamestate/component/api/move.h"
#include "gamestate/component/base_component.h"
#include "gamestate/component/internal/ownership.h"
#include "gamestate/component/internal/position.h"
#include "gamestate/game_state.h"
#include "gamestate/player.h"
#include "log/message.h"
#include "pathfinding/work_approach.h"
#include "renderer/stages/world/render_entity.h"

namespace openage::gamestate {

GameEntity::GameEntity(entity_id_t id) :
	id{id},
	components{},
	render_entity{nullptr} {
}

GameEntity::ResourceSpot::ResourceSpot(nyan::fqon_t definition,
                                       nyan::fqon_t resource,
                                       int64_t remaining,
                                       bool requires_hunting,
                                       bool requires_felling,
                                       int64_t gatherer_limit) :
	definition{std::move(definition)},
	resource{std::move(resource)},
	remaining{remaining},
	requires_hunting{requires_hunting},
	requires_felling{requires_felling},
	gatherer_limit{gatherer_limit} {}

GameEntity::ResourceSpot::ResourceSpot(const ResourceSpot &other) :
	ResourceSpot{other.definition, other.resource, other.remaining.load(),
	             other.requires_hunting, other.requires_felling, other.gatherer_limit} {
	this->felled = other.felled;
}

GameEntity::ResourceSpot &GameEntity::ResourceSpot::operator=(const ResourceSpot &other) {
	this->definition = other.definition;
	this->resource = other.resource;
	this->remaining = other.remaining.load();
	this->requires_hunting = other.requires_hunting;
	this->requires_felling = other.requires_felling;
	this->felled = other.felled;
	this->gatherer_limit = other.gatherer_limit;
	return *this;
}

nyan::fqon_t GameEntity::get_path_type() {
	const auto move = this->try_get_component_as<component::Move>(component::component_t::MOVE);
	if (not move) {
		return {};
	}
	// Older DE2 conversions put some ship classes on Land.
	if (this->is_ship and this->definition.starts_with("de2_base.")) {
		return "de2_base.data.util.path_type.types.Water";
	}
	if (not move->get_ability().has("Move.path_type")) {
		return {};
	}
	return move->get_ability().get_object("Move.path_type").get_name();
}

bool GameEntity::is_transport_ship() {
	return not this->is_dead() and this->transport_capacity > 0
	   and not this->has_component(component::component_t::BUILD)
	   and this->get_path_type().ends_with(".Water");
}

int64_t GameEntity::effective_transport_capacity(const Player *owner) const {
	int64_t capacity = 5;
	if (owner and owner->has_researched("de2_base.data.tech.generic.careening.careening.Careening")) {
		capacity += 5;
	}
	if (owner and owner->has_researched("de2_base.data.tech.generic.dry_dock.dry_dock.DryDock")) {
		capacity += 10;
	}
	return std::clamp(this->transport_capacity, int64_t{0}, capacity);
}

std::shared_ptr<GameEntity> GameEntity::copy(entity_id_t id) {
	auto copy = std::shared_ptr<GameEntity>(new GameEntity(*this));
	copy->set_id(id);

	return copy;
}

entity_id_t GameEntity::get_id() const {
	return this->id;
}

void GameEntity::set_render_entity(const std::shared_ptr<renderer::world::RenderEntity> &entity) {
	// TODO: Transfer state from old render entity to new one?

	this->render_entity = entity;
	if (this->render_entity) {
		this->render_entity->set_visible_in_fog(this->visible_in_fog);
	}
}

void GameEntity::remove_from_renderer() {
	if (this->render_entity) {
		this->render_entity->mark_removed(this->animation_removal_time.value_or(time::TIME_MIN));
		this->render_entity.reset();
	}
}

void GameEntity::set_death_animation(std::string path, time::time_t duration) {
	this->death_animation = std::move(path);
	this->death_duration = duration;
}

void GameEntity::set_corpse_animation(std::string path, time::time_t duration) {
	this->corpse_animation = std::move(path);
	this->corpse_duration = duration;
}

void GameEntity::add_damage_animation(double max_health_percent, std::string path) {
	this->damage_animations.emplace(max_health_percent, std::move(path));
}

void GameEntity::render_damage(const time::time_t &time, int64_t previous_hp, int64_t current_hp, int64_t max_hp) {
	if (this->damage_animations.empty() or current_hp <= 0 or max_hp <= 0) {
		return;
	}
	auto stage = this->damage_animations.lower_bound(100.0 * current_hp / max_hp);
	auto previous_stage = this->damage_animations.lower_bound(100.0 * previous_hp / max_hp);
	if (stage == previous_stage) {
		return;
	}
	if (stage != this->damage_animations.end()) {
		this->render_update(time, stage->second);
	}
	else if (auto idle = this->try_get_component_as<component::Idle>(component::component_t::IDLE)) {
		this->play_animation(idle->get_ability(), time);
	}
}

void GameEntity::render_death(const time::time_t &time) {
	if (this->death_animation.empty()) {
		return;
	}
	const auto position = this->try_get_component_as<component::Position>(component::component_t::POSITION);
	if (position) {
		position->set_position(time, position->get_positions().get(time));
		position->set_angle(time, position->get_angles().get(time));
	}
	this->render_update(time, this->death_animation);
	auto end = time + this->death_duration;
	if (not this->corpse_animation.empty() and not this->has_component(component::component_t::BUILD)) {
		this->render_update(end, this->corpse_animation);
		end += this->corpse_duration;
	}
	this->animation_removal_time = end;
}

bool GameEntity::render_felled(const time::time_t &time,
                               std::optional<coord::phys_angle_t> fall_angle) {
	if (this->death_animation.empty()) {
		return false;
	}
	const auto position = this->try_get_component_as<component::Position>(component::component_t::POSITION);
	if (position) {
		position->set_position(time, position->get_positions().get(time));
		position->set_angle(time, fall_angle.value_or(position->get_angles().get(time)));
	}
	this->render_update(time, this->death_animation);
	return true;
}

bool GameEntity::play_animation(const nyan::Object &ability, const time::time_t &time) {
	if (this->carrying_relic and this->is_monk()) {
		const bool is_idle = ability.extends("engine.ability.type.Idle");
		const bool is_move = ability.extends("engine.ability.type.Move");
		if (is_idle or is_move) {
			const auto override_fqon = is_idle
				? "de2_base.data.game_entity.generic.monk.monk.Monk.Storage.CarryProgress.Animated.IdleOverride.IdleAnimation"
				: "de2_base.data.game_entity.generic.monk.monk.Monk.Storage.CarryProgress.Animated.MoveOverride.MoveAnimation";
			try {
				const auto override_obj = ability.get_view()->get_object(override_fqon);
				const auto override_path = api::APIAnimation::get_animation_path(override_obj);
				if (not override_path.empty()) {
					this->render_update(time, override_path);
					return true;
				}
			}
			catch (...) {
				// Fall back to standard ability animation if carry override is absent.
			}
		}
	}
	auto path = api::APIAnimation::get_ability_animation_path(ability);
	if (path.empty()) {
		return false;
	}
	this->render_update(time, path);
	return true;
}

void GameEntity::refresh_action_animation(const GameState &state, const time::time_t &at) {
	if (not this->render_entity) {
		return;
	}
	if (this->is_harvestable_carcass() or (this->resource_spot and this->resource_spot->felled)) {
		const auto &path = this->is_harvestable_carcass() and not this->corpse_animation.empty()
			? this->corpse_animation : this->death_animation;
		if (not path.empty()) {
			this->render_update(at, path);
		}
		return;
	}
	const auto position = this->try_get_component_as<component::Position>(component::component_t::POSITION);
	if (const auto move = this->try_get_component_as<component::Move>(component::component_t::MOVE); move and position) {
		const auto &keys = position->get_positions().get_container();
		const auto end = std::prev(keys.end())->time();
		if (end > at and this->play_animation(move->get_ability(), at)) {
			if (const auto idle = this->try_get_component_as<component::Idle>(component::component_t::IDLE)) {
				this->play_animation(idle->get_ability(), end);
			}
			return;
		}
	}
	const auto gather = this->try_get_component_as<component::Gather>(component::component_t::GATHER);
	if (gather and position and gather->target_spot_id != 0 and state.has_game_entity(gather->target_spot_id)) {
		const auto spot = state.get_game_entity(gather->target_spot_id);
		const auto spot_pos = spot->try_get_component_as<component::Position>(component::component_t::POSITION);
		if (spot->resource_spot and spot_pos and pathfinding::is_within_work_reach(*this, position->get_positions().get(at),
		                                                                        *spot, spot_pos->get_positions().get(at))) {
			const auto spec = gather->find_spec(spot->resource_spot->definition);
			if (spec and spec->ability) {
				this->play_animation(*spec->ability, at);
			}
		}
	}
}

void GameEntity::set_manager(const std::shared_ptr<GameEntityManager> &manager) {
	this->manager = manager;
}

const std::shared_ptr<GameEntityManager> &GameEntity::get_manager() const {
	return this->manager;
}

const std::shared_ptr<component::Component> &GameEntity::get_component(component::component_t type) {
	auto it = this->components.find(type);
	if (it == this->components.end()) {
		// Name the entity and the component. A bare
		// "unordered_map::at: key not found" gives no clue which
		// entity of a scene was missing what, and the entity id alone
		// does not say which component was being asked for.
		throw openage::error::Error{
			MSG(err) << "entity " << this->id << " has no "
			         << component::to_string(type) << " component"};
	}
	return it->second;
}

std::shared_ptr<component::Component> GameEntity::try_get_component(component::component_t type) {
	auto it = this->components.find(type);
	if (it == this->components.end()) {
		return nullptr;
	}
	return it->second;
}

void GameEntity::add_component(const std::shared_ptr<component::Component> &component) {
	this->components.insert({component->get_type(), component});
}

bool GameEntity::has_component(component::component_t type) const {
	return this->components.contains(type);
}

void GameEntity::render_update(const time::time_t &time,
                               const std::string &animation_path) {
	if (this->render_entity != nullptr) {
		const auto &pos = dynamic_pointer_cast<component::Position>(
							  this->components.at(component::component_t::POSITION))
		                      ->get_positions();
		const auto &angle = dynamic_pointer_cast<component::Position>(
								this->components.at(component::component_t::POSITION))
		                        ->get_angles();
		const auto ownership = this->try_get_component_as<component::Ownership>(
			component::component_t::OWNERSHIP);
		const auto owner = ownership ? ownership->get_owners().get(time) : 0;
		this->render_entity->update(this->id, pos, angle, animation_path, time, owner);
	}
}

void GameEntity::set_id(entity_id_t id) {
	this->id = id;
}

} // namespace openage::gamestate
