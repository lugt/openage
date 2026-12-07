// Copyright 2018-2023 the openage authors. See copying.md for legal info.

#include "world.h"

#include <unordered_map>
#include <utility>

#include "gamestate/activity/activity.h"
#include "gamestate/component/internal/activity.h"
#include "gamestate/game_entity.h"
#include "gamestate/game_state.h"
#include "gamestate/manager.h"
#include "gamestate/system/idle.h"
#include "log/log.h"
#include "log/message.h"
#include "renderer/render_factory.h"
#include "time/time.h"


namespace openage::gamestate {

World::World(const std::shared_ptr<GameState> &state) :
	state{state} {
	// TODO
}

void World::attach_renderer(const std::shared_ptr<renderer::RenderFactory> &render_factory) {
	this->render_factory = render_factory;

	log::log(MSG(info) << "World::attach_renderer: kicking activity for "
	                   << state->get_game_entities().size() << " entities");
	for (auto entity_ref : state->get_game_entities()) {
		if (entity_ref.second->is_embarked()) {
			continue;
		}
		auto world_render_entity = this->render_factory->add_world_render_entity();
		entity_ref.second->set_render_entity(world_render_entity);

		// A loaded entity already has its event gate primed.
		const auto at = time::TIME_ZERO;
		const auto activity = entity_ref.second->try_get_component_as<component::Activity>(component::component_t::ACTIVITY);
		if (activity and activity->get_node(at) == activity->get_start_activity()->get_start()) {
			entity_ref.second->get_manager()->run_activity_system(at);
		}
		else {
			system::Idle::idle(entity_ref.second, at);
		}
		entity_ref.second->refresh_action_animation(*this->state, at);
	}
}


} // namespace openage::gamestate
