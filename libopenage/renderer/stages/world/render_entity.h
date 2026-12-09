// Copyright 2022-2024 the openage authors. See copying.md for legal info.

#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>

#include "coord/phys.h"
#include "coord/scene.h"
#include "curve/continuous.h"
#include "curve/discrete.h"
#include "curve/segmented.h"
#include "renderer/stages/render_entity.h"


namespace openage::renderer::world {

/**
 * Render entity for pushing updates to the World renderer.
 */
class RenderEntity final : public renderer::RenderEntity {
public:
	RenderEntity();
	~RenderEntity() = default;

	/**
	 * Update the render entity with information from the gamestate.
	 *
	 * Updating the render entity with this method is thread-safe.
	 *
	 * @param ref_id Game entity ID.
	 * @param position Position of the game entity inside the game world.
	 * @param angle Angle of the game entity inside the game world.
	 * @param animation_path Path to the animation definition.
	 * @param time Simulation time of the update.
	 */
	void update(const uint32_t ref_id,
	            const curve::Continuous<coord::phys3> &position,
	            const curve::Segmented<coord::phys_angle_t> &angle,
	            const std::string animation_path,
	            const time::time_t time = 0.0,
	            uint32_t owner = 0);

	/**
	 * This function is for DEBUGGING and should not be used.
	 *
	 * Update the render entity with information from the gamestate.
	 *
	 * Updating the render entity with this method is thread-safe.
	 *
	 * @param ref_id Game entity ID.
	 * @param position Position of the game entity inside the game world.
	 * @param animation_path Path to the animation definition.
	 * @param time Simulation time of the update.
	 */
	void update(const uint32_t ref_id,
	            const coord::phys3 position,
	            const std::string animation_path,
	            const time::time_t time = 0.0);

	/**
	 * Get the ID of the corresponding game entity.
	 *
	 * Accessing the game entity ID is thread-safe.
	 *
	 * @return Game entity ID.
	 */
	uint32_t get_id();

	// Hold this lock while copying the curves and acknowledging the update.
	std::unique_lock<std::shared_mutex> lock_update() { return std::unique_lock{this->mutex}; }
	void acknowledge_update() { this->changed = false; }
	uint32_t get_locked_id() const { return this->ref_id; }
	uint32_t get_owner() const { return this->owner; }

	/** Set a stationary pose for a render-only placement preview. */
	void update_placement_preview(const coord::phys3 &position, coord::phys_angle_t angle,
	                              const std::string &animation_path, uint32_t owner);

	void mark_removed(const time::time_t &at);
	bool is_removed(const time::time_t &at) const;
	bool is_selectable() const { return not this->removed.load(); }
	void set_visible_in_fog(bool visible) { this->visible_in_fog.store(visible); }
	bool is_visible_in_fog() const { return this->visible_in_fog.load(); }

	/**
	 * Get the position of the entity inside the game world.
	 *
	 * Accessing the position curve REQUIRES a read lock on the render entity
	 * (using \p get_read_lock()) to ensure thread safety.
	 *
	 * @return Position curve of the entity.
	 */
	const curve::Continuous<coord::scene3> &get_position();

	/**
	 * Get the angle of the entity inside the game world.
	 *
	 * Accessing the angle curve REQUIRES a read lock on the render entity
	 * (using \p get_read_lock()) to ensure thread safety.
	 *
	 * @return Angle curve of the entity.
	 */
	const curve::Segmented<coord::phys_angle_t> &get_angle();

	/**
	 * Get the animation definition path.
	 *
	 * Accessing the animation path curve requires a read lock on the render entity
	 * (using \p get_read_lock()) to ensure thread safety.
	 *
	 * @return Path to the animation definition file.
	 */
	const curve::Discrete<std::string> &get_animation_path();

private:
	/**
	 * ID of the game entity in the gamestate.
	 */
	uint32_t ref_id;
	std::atomic<bool> visible_in_fog{false};
	uint32_t owner{0};
	std::atomic<bool> removed{false};
	time::time_t removal_time = time::TIME_MIN;

	/**
	 * Position inside the game world.
	 */
	curve::Continuous<coord::scene3> position;

	/**
	 * Angle of the entity inside the game world.
	 */
	curve::Segmented<coord::phys_angle_t> angle;

	/**
	 * Path to the animation definition file.
	 */
	curve::Discrete<std::string> animation_path;
};
} // namespace openage::renderer::world
