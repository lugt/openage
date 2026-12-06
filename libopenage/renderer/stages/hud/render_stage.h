// Copyright 2023-2026 the openage authors. See copying.md for legal info.

#pragma once

#include <memory>
#include <shared_mutex>
#include <vector>

#include <eigen3/Eigen/Dense>

#include "util/path.h"

namespace openage {

namespace time {
class Clock;
}

namespace renderer {
class Renderer;
class RenderPass;
class ShaderProgram;
class Texture2d;
class Geometry;
class Window;

namespace camera {
class Camera;
}

namespace resources {
class AssetManager;
}

namespace hud {
class HudDragObject;
class DragRenderEntity;

/**
 * Plain-data description of a world-space selection overlay quad.
 * The HUD stage draws these without coupling to gamestate: the
 * Presenter converts selection entries + entity positions into these
 * quads every frame and hands them over via
 * \p set_selection_overlays.
 *
 * Coordinates: world_center is in scene3 world space (the same space
 * the camera UBO transforms). half_width / half_height are in world
 * (tile) units. color is rgba in 0..1.
 */
struct SelectionOverlayQuad {
	Eigen::Vector3f world_center;
	float half_width;
	float half_height;
	Eigen::Vector4f health_color;
	float health_fraction;
	float sprite_top;
	bool is_building = false;
	int overlay_kind = 0; // 0=Selection, 1=FarmPreview, 2=MoveMarker, 3=RallyFlag
	float marker_progress = 0.0f;
};

/**
 * Renderer for the "Heads-Up Display" (HUD).
 * Draws UI elements that are not part of the GUI, e.g. health bars, selection boxes, minimap, etc.
 *
 * TODO: Currently only supports drag selection.
 */
class HudRenderStage {
public:
	/**
	 * Create a new render stage for the HUD.
	 *
	 * @param window openage window targeted for rendering.
	 * @param renderer openage low-level renderer.
	 * @param camera Camera used for the rendered scene.
	 * @param shaderdir Directory containing the shader source files.
	 * @param asset_manager Asset manager for loading resources.
	 * @param clock Simulation clock for timing animations.
	 */
	HudRenderStage(const std::shared_ptr<Window> &window,
	               const std::shared_ptr<renderer::Renderer> &renderer,
	               const std::shared_ptr<renderer::camera::Camera> &camera,
	               const util::Path &shaderdir,
	               const std::shared_ptr<renderer::resources::AssetManager> &asset_manager,
	               const std::shared_ptr<time::Clock> clock);
	~HudRenderStage() = default;

	/**
	 * Get the render pass of the HUD renderer.
	 *
	 * @return Render pass for HUD drawing.
	 */
	std::shared_ptr<renderer::RenderPass> get_render_pass();

	/**
	 * Get the dedicated render pass for world-space ground selection rings.
	 * Added between terrain and world passes so rings draw beneath units/buildings.
	 *
	 * @return Render pass for selection ring drawing.
	 */
	std::shared_ptr<renderer::RenderPass> get_selection_ring_render_pass();

	/**
	 * Get the dedicated render pass for world-space selection health bars.
	 * Added to the presenter's render_passes right after the HUD pass
	 * so health bars composite on top of terrain/units but under the GUI.
	 *
	 * @return Render pass for selection health bar drawing.
	 */
	std::shared_ptr<renderer::RenderPass> get_selection_render_pass();

	/**
	 * Replace the current set of world-space selection overlay quads.
	 * Safe to call every frame; the quads are consumed in \p update().
	 * Thread-safe (guarded by the stage mutex).
	 *
	 * @param quads New overlay quads (moved in).
	 */
	void set_selection_overlays(std::vector<SelectionOverlayQuad> quads);

	/**
	 * Add a new render entity for drag selection.
	 *
	 * @param render_entity New render entity.
	 */
	void add_drag_entity(const std::shared_ptr<DragRenderEntity> entity);

	/**
	 * Remove the render object for drag selection.
	 *
	 * @param render_entity Render entity to remove.
	 */
	void remove_drag_entity();

	/**
	 * Update the render entities and render positions.
	 */
	void update();

	/**
	 * Resize the FBO for the HUD rendering. This basically updates the output
	 * texture size.
	 *
	 * @param width New width of the FBO.
	 * @param height New height of the FBO.
	 */
	void resize(size_t width, size_t height);

private:
	/**
	 * Create the render pass for HUD drawing.
	 *
	 * Called during initialization of the HUD renderer.
	 *
	 * @param width Width of the FBO.
	 * @param height Height of the FBO.
	 * @param shaderdir Directory containing the shader source files.
	 */
	void initialize_render_pass(size_t width,
	                            size_t height,
	                            const util::Path &shaderdir);

	/**
	 * Reference to the openage renderer.
	 */
	std::shared_ptr<renderer::Renderer> renderer;

	/**
	 * Camera for model uniforms.
	 */
	std::shared_ptr<renderer::camera::Camera> camera;

	/**
	 * Texture manager for loading assets.
	 */
	std::shared_ptr<renderer::resources::AssetManager> asset_manager;

	/**
	 * Render pass for the HUD drawing.
	 */
	std::shared_ptr<renderer::RenderPass> render_pass;

	/**
	 * Render object for the drag select rectangle.
	 */
	std::shared_ptr<HudDragObject> drag_object;

	/**
	 * Shader for rendering the drag select rectangle.
	 */
	std::shared_ptr<renderer::ShaderProgram> drag_select_shader;

	/**
	 * Shader for rendering world-space selection overlay quads.
	 * Binds the camera UBO so quads follow entity positions and scale
	 * with zoom.
	 */
	std::shared_ptr<renderer::ShaderProgram> selection_shader;

	/**
	 * Shared quad geometry used for every selection overlay renderable.
	 * Created once in \p initialize_render_pass from make_quad().
	 */
	std::shared_ptr<renderer::Geometry> selection_geometry;

	/**
	 * Current selection overlay quads, pushed by the Presenter each
	 * frame via \p set_selection_overlays. Guarded by \p mutex.
	 */
	std::vector<SelectionOverlayQuad> selection_quads;

	/**
	 * Dedicated render pass for ground selection rings (composited under world objects).
	 */
	std::shared_ptr<renderer::RenderPass> selection_ring_render_pass;

	/**
	 * Output texture for the selection ring FBO.
	 */
	std::shared_ptr<renderer::Texture2d> selection_ring_output_texture;

	/**
	 * Depth texture for the selection ring FBO.
	 */
	std::shared_ptr<renderer::Texture2d> selection_ring_depth_texture;

	/**
	 * Dedicated render pass for selection health bars. Owns its own FBO
	 * (output + depth textures) so the drag-rect pass lifecycle is
	 * undisturbed. Cleared and rebuilt every \p update().
	 */
	std::shared_ptr<renderer::RenderPass> selection_render_pass;

	/**
	 * Output texture for the selection overlay FBO.
	 */
	std::shared_ptr<renderer::Texture2d> selection_output_texture;

	/**
	 * Depth texture for the selection overlay FBO.
	 */
	std::shared_ptr<renderer::Texture2d> selection_depth_texture;

	/**
	 * Simulation clock for timing animations.
	 */
	std::shared_ptr<time::Clock> clock;

	/**
	 * Output texture.
	 */
	std::shared_ptr<renderer::Texture2d> output_texture;

	/**
	 * Depth texture.
	 */
	std::shared_ptr<renderer::Texture2d> depth_texture;

	/**
	 * Mutex for protecting threaded access.
	 */
	std::shared_mutex mutex;
};
} // namespace hud
} // namespace renderer
} // namespace openage
