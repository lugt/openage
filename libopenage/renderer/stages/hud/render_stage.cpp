// Copyright 2023-2024 the openage authors. See copying.md for legal info.

#include "render_stage.h"

#include "renderer/camera/camera.h"
#include "renderer/opengl/context.h"
#include "renderer/render_pass.h"
#include "renderer/render_target.h"
#include "renderer/resources/assets/asset_manager.h"
#include "renderer/resources/shader_source.h"
#include "renderer/resources/texture_info.h"
#include "renderer/shader_program.h"
#include "renderer/stages/hud/object.h"
#include "renderer/texture.h"
#include "renderer/window.h"
#include "time/clock.h"


namespace openage::renderer::hud {

HudRenderStage::HudRenderStage(const std::shared_ptr<Window> &window,
                               const std::shared_ptr<renderer::Renderer> &renderer,
                               const std::shared_ptr<renderer::camera::Camera> &camera,
                               const util::Path &shaderdir,
                               const std::shared_ptr<renderer::resources::AssetManager> &asset_manager,
                               const std::shared_ptr<time::Clock> clock) :
	renderer{renderer},
	camera{camera},
	asset_manager{asset_manager},
	drag_object{nullptr},
	clock{clock} {
	renderer::opengl::GlContext::check_error();

	auto size = window->get_size();
	this->initialize_render_pass(size[0], size[1], shaderdir);

	window->add_resize_callback([this](size_t width, size_t height, double /*scale*/) {
		this->resize(width, height);
	});

	log::log(INFO << "Created render stage 'HUD'");
}

std::shared_ptr<renderer::RenderPass> HudRenderStage::get_render_pass() {
	return this->render_pass;
}

std::shared_ptr<renderer::RenderPass> HudRenderStage::get_selection_ring_render_pass() {
	return this->selection_ring_render_pass;
}

std::shared_ptr<renderer::RenderPass> HudRenderStage::get_selection_render_pass() {
	return this->selection_render_pass;
}

void HudRenderStage::set_selection_overlays(std::vector<SelectionOverlayQuad> quads) {
	std::unique_lock lock{this->mutex};
	this->selection_quads = std::move(quads);
}

void HudRenderStage::add_drag_entity(const std::shared_ptr<DragRenderEntity> entity) {
	std::unique_lock lock{this->mutex};

	if (this->render_pass) {
		this->render_pass->clear_renderables();
	}
	auto hud_object = std::make_shared<HudDragObject>(this->asset_manager);
	hud_object->set_render_entity(entity);
	hud_object->set_camera(this->camera);
	this->drag_object = hud_object;
}

void HudRenderStage::remove_drag_entity() {
	std::unique_lock lock{this->mutex};

	this->drag_object = nullptr;
	this->render_pass->clear_renderables();
}

void HudRenderStage::update() {
	std::unique_lock lock{this->mutex};
	auto current_time = this->clock->get_real_time();

	if (this->drag_object) {
		this->drag_object->fetch_updates(current_time);
		if (this->drag_object->requires_renderable()) {
			auto geometry = this->renderer->add_mesh_geometry(resources::MeshData::make_quad());
			auto transform_unifs = this->drag_select_shader->new_uniform_input(
				"in_col",
				Eigen::Vector4f{0.0f, 0.0f, 0.0f, 0.2f});

			Renderable display_obj{
				transform_unifs,
				geometry,
				true,
				true,
			};

			this->render_pass->add_renderables(std::move(display_obj));
			this->drag_object->clear_requires_renderable();

			this->drag_object->set_uniforms(transform_unifs);
			this->drag_object->set_geometry(geometry);
		}
		this->drag_object->update_uniforms(current_time);
		this->drag_object->update_geometry(current_time);
	}

	// Rebuild the world-space selection overlay renderables every frame.
	// Ground rings go into selection_ring_render_pass (composited beneath
	// world units/buildings); health bars go into selection_render_pass
	// (composited above world units/buildings).
	if (this->selection_ring_render_pass) [[likely]] {
		this->selection_ring_render_pass->clear_renderables();
	}
	if (this->selection_render_pass) [[likely]] {
		this->selection_render_pass->clear_renderables();
	}
	for (const auto &quad : this->selection_quads) {
		const Eigen::Vector2f half_size{quad.half_width, quad.half_height};
		if (this->selection_ring_render_pass) [[likely]] {
			auto ring = this->selection_shader->new_uniform_input(
				"obj_world_position", quad.world_center, "half_size", half_size,
				"health_color", quad.health_color, "overlay_bar", false,
				"is_building", quad.is_building,
				"overlay_kind", quad.overlay_kind,
				"marker_progress", quad.marker_progress,
				"health_fraction", quad.health_fraction, "sprite_top", quad.sprite_top);
			this->selection_ring_render_pass->add_renderables(Renderable{ring, this->selection_geometry, true, false});
		}
		if (this->selection_render_pass and quad.overlay_kind == 0 and quad.health_fraction >= 0.0f) {
			auto bar = this->selection_shader->new_uniform_input(
				"obj_world_position", quad.world_center, "half_size", half_size,
				"health_color", quad.health_color, "overlay_bar", true,
				"is_building", quad.is_building,
				"overlay_kind", quad.overlay_kind,
				"marker_progress", quad.marker_progress,
				"health_fraction", quad.health_fraction, "sprite_top", quad.sprite_top);
			this->selection_render_pass->add_renderables(Renderable{bar, this->selection_geometry, true, false});
		}
	}
}

void HudRenderStage::resize(size_t width, size_t height) {
	// Lock the whole resize: update() and set_selection_overlays() run
	// on the render thread while the resize callback fires on the window
	// thread. This also closes the pre-existing race on the main
	// render_pass / output_texture / depth_texture.
	std::unique_lock lock{this->mutex};

	this->output_texture = renderer->add_texture(resources::Texture2dInfo(width, height, resources::pixel_format::rgba8));
	this->depth_texture = renderer->add_texture(resources::Texture2dInfo(width, height, resources::pixel_format::depth24));

	auto fbo = this->renderer->create_texture_target({this->output_texture, this->depth_texture});
	this->render_pass->set_target(fbo);

	// Resize the selection overlay FBOs to match the window.
	if (this->selection_ring_render_pass) {
		this->selection_ring_output_texture = renderer->add_texture(resources::Texture2dInfo(width, height, resources::pixel_format::rgba8));
		this->selection_ring_depth_texture = renderer->add_texture(resources::Texture2dInfo(width, height, resources::pixel_format::depth24));

		auto ring_fbo = this->renderer->create_texture_target({this->selection_ring_output_texture, this->selection_ring_depth_texture});
		this->selection_ring_render_pass->set_target(ring_fbo);
	}
	if (this->selection_render_pass) {
		this->selection_output_texture = renderer->add_texture(resources::Texture2dInfo(width, height, resources::pixel_format::rgba8));
		this->selection_depth_texture = renderer->add_texture(resources::Texture2dInfo(width, height, resources::pixel_format::depth24));

		auto sel_fbo = this->renderer->create_texture_target({this->selection_output_texture, this->selection_depth_texture});
		this->selection_render_pass->set_target(sel_fbo);
	}
}

void HudRenderStage::initialize_render_pass(size_t width,
                                            size_t height,
                                            const util::Path &shaderdir) {
	// Drag select shader
	auto vert_shader_file = (shaderdir / "hud_drag_select.vert.glsl").open();
	auto vert_shader_src = renderer::resources::ShaderSource(
		resources::shader_lang_t::glsl,
		resources::shader_stage_t::vertex,
		vert_shader_file.read());
	vert_shader_file.close();

	auto frag_shader_file = (shaderdir / "hud_drag_select.frag.glsl").open();
	auto frag_shader_src = renderer::resources::ShaderSource(
		resources::shader_lang_t::glsl,
		resources::shader_stage_t::fragment,
		frag_shader_file.read());
	frag_shader_file.close();

	this->drag_select_shader = this->renderer->add_shader({vert_shader_src, frag_shader_src});

	// Texture targets
	this->output_texture = renderer->add_texture(resources::Texture2dInfo(width, height, resources::pixel_format::rgba8));
	this->depth_texture = renderer->add_texture(resources::Texture2dInfo(width, height, resources::pixel_format::depth24));

	auto fbo = this->renderer->create_texture_target({this->output_texture, this->depth_texture});
	this->render_pass = this->renderer->add_render_pass({}, fbo);

	// Selection overlay shader (world-space, camera-projected quad per
	// selected entity). Binds the camera UBO so obj_world_position is
	// transformed by the same view/proj as the world render stage.
	auto sel_vert_file = (shaderdir / "hud_selection_overlay.vert.glsl").open();
	auto sel_vert_src = renderer::resources::ShaderSource(
		resources::shader_lang_t::glsl,
		resources::shader_stage_t::vertex,
		sel_vert_file.read());
	sel_vert_file.close();

	auto sel_frag_file = (shaderdir / "hud_selection_overlay.frag.glsl").open();
	auto sel_frag_src = renderer::resources::ShaderSource(
		resources::shader_lang_t::glsl,
		resources::shader_stage_t::fragment,
		sel_frag_file.read());
	sel_frag_file.close();

	this->selection_shader = this->renderer->add_shader({sel_vert_src, sel_frag_src});
	this->selection_shader->bind_uniform_buffer("camera", this->camera->get_uniform_buffer());

	// Shared quad geometry: every selection overlay reuses this.
	this->selection_geometry = this->renderer->add_mesh_geometry(resources::MeshData::make_quad());

	// Own FBO for ground selection rings (composited under world entities).
	this->selection_ring_output_texture = renderer->add_texture(resources::Texture2dInfo(width, height, resources::pixel_format::rgba8));
	this->selection_ring_depth_texture = renderer->add_texture(resources::Texture2dInfo(width, height, resources::pixel_format::depth24));

	auto ring_fbo = this->renderer->create_texture_target({this->selection_ring_output_texture, this->selection_ring_depth_texture});
	this->selection_ring_render_pass = this->renderer->add_render_pass({}, ring_fbo);

	// Own FBO for selection health bars (output + depth), sized to window.
	this->selection_output_texture = renderer->add_texture(resources::Texture2dInfo(width, height, resources::pixel_format::rgba8));
	this->selection_depth_texture = renderer->add_texture(resources::Texture2dInfo(width, height, resources::pixel_format::depth24));

	auto sel_fbo = this->renderer->create_texture_target({this->selection_output_texture, this->selection_depth_texture});
	this->selection_render_pass = this->renderer->add_render_pass({}, sel_fbo);
}

} // namespace openage::renderer::hud
