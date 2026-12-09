// Copyright 2022-2025 the openage authors. See copying.md for legal info.

#include "render_stage.h"

#include "renderer/opengl/render_target.h"

#include "renderer/camera/camera.h"
#include "renderer/camera/frustum_3d.h"
#include "renderer/opengl/context.h"
#include "renderer/render_pass.h"
#include "renderer/render_target.h"
#include "renderer/resources/assets/asset_manager.h"
#include "renderer/resources/shader_source.h"
#include "renderer/resources/texture_info.h"
#include "renderer/resources/texture_data.h"
#include "renderer/shader_program.h"
#include "renderer/stages/world/object.h"
#include "renderer/stages/world/render_entity.h"
#include "renderer/texture.h"
#include "renderer/window.h"
#include "time/clock.h"


namespace openage::renderer::world {

bool WorldRenderStage::ENABLE_FRUSTUM_CULLING = false;

WorldRenderStage::WorldRenderStage(const std::shared_ptr<Window> &window,
                                   const std::shared_ptr<renderer::Renderer> &renderer,
                                   const std::shared_ptr<renderer::camera::Camera> &camera,
                                   const util::Path &shaderdir,
                                   const std::shared_ptr<renderer::resources::AssetManager> &asset_manager,
                                   const std::shared_ptr<time::Clock> clock) :
	renderer{renderer},
	camera{camera},
	asset_manager{asset_manager},
	render_objects{},
	clock{clock},
	default_geometry{this->renderer->add_mesh_geometry(WorldObject::get_mesh())} {
	renderer::opengl::GlContext::check_error();

	auto size = window->get_size();
	this->initialize_render_pass(size[0], size[1], shaderdir);
	this->init_uniform_ids();

	window->add_resize_callback([this](size_t width, size_t height, double /*scale*/) {
		this->resize(width, height);
	});

	log::log(INFO << "Created render stage 'World'");
}

std::shared_ptr<renderer::RenderPass> WorldRenderStage::get_render_pass() {
	return this->render_pass;
}

std::shared_ptr<renderer::RenderPass> WorldRenderStage::get_placement_render_pass() {
	return this->placement_render_pass;
}

void WorldRenderStage::set_placement_preview(std::optional<PlacementPreview> preview) {
	if (this->placement_preview == preview) {
		return;
	}
	this->placement_preview = std::move(preview);
	if (not this->placement_preview) {
		this->placement_render_pass->clear_renderables();
		this->placement_object.reset();
		this->placement_entity.reset();
		return;
	}
	const auto &[animation, position, angle, owner] = *this->placement_preview;
	if (not this->placement_entity) {
		this->placement_entity = std::make_shared<RenderEntity>();
		this->placement_object = std::make_shared<WorldObject>(this->asset_manager);
	}
	this->placement_entity->update_placement_preview(position, angle, animation, owner);
	if (this->placement_object->get_uniforms().empty()) {
		this->placement_object->set_render_entity(this->placement_entity);
	}
}

void WorldRenderStage::add_render_entity(const std::shared_ptr<RenderEntity> entity) {
	std::unique_lock lock{this->mutex};

	auto world_object = std::make_shared<WorldObject>(this->asset_manager);
	world_object->set_render_entity(entity);
	this->render_objects.push_back(world_object);
}

void WorldRenderStage::update() {
	std::unique_lock lock{this->mutex};
	// Sample simulation-time curves (positions, animations, removals) using
	// simulation time rather than wall-clock real time so pausing (e.g. Esc
	// menu) or changing game speed never desynchronizes unit interpolation.
	auto current_time = this->clock->get_time();
	std::erase_if(this->render_objects, [this, current_time](const auto &object) {
		if (not object->is_removed(current_time)) {
			return false;
		}
		this->render_objects_by_id.erase(object->get_id());
		this->render_pass->remove_renderables(object->get_uniforms());
		return true;
	});
	auto &camera_frustum = this->camera->get_frustum_2d();
	for (auto &obj : this->render_objects) {
		obj->fetch_updates(current_time);
		if (obj->is_changed()) {
			this->render_objects_by_id[obj->get_id()] = obj;
		}
		if (obj->is_hidden_by_fog(current_time, this->visibility.get())) {
			if (not obj->get_uniforms().empty()) {
				this->render_pass->remove_renderables(obj->get_uniforms());
				obj->clear_uniforms();
			}
			obj->clear_changed_flag();
			continue;
		}

		if (WorldRenderStage::ENABLE_FRUSTUM_CULLING
		    and not obj->is_visible(camera_frustum, current_time)) {
			obj->clear_changed_flag();
			continue;
		}

		if (obj->is_changed() or obj->get_uniforms().empty()) {
			this->update_renderables(*obj, *this->render_pass, current_time, 1.0f, true);
		}
		obj->update_uniforms(current_time, this->visibility.get());
		obj->clear_changed_flag();
	}
	if (this->placement_object) {
		const auto at = time::TIME_ZERO;
		auto &object = *this->placement_object;
		object.fetch_updates(at);
		this->update_renderables(object, *this->placement_render_pass, at, 0.52f, false);
		object.update_uniforms(at, nullptr);
		object.clear_changed_flag();
	}
}

void WorldRenderStage::update_renderables(WorldObject &object, RenderPass &pass, const time::time_t &at,
                                          float opacity, bool world_depth) {
	if (not object.requires_renderable()) {
		return;
	}
	pass.remove_renderables(object.get_uniforms());
	const auto layer_positions = object.get_layer_positions(at);
	const auto model_matrix = object.get_model_matrix();

	std::vector<std::shared_ptr<renderer::UniformInput>> uniforms;
	for (auto layer_pos : layer_positions) {
		auto layer = this->display_shader->new_uniform_input(
			"model", model_matrix,
			"flip_x", false,
			"flip_y", false,
			"u_id", object.get_id(),
			"fog_brightness", 1.0f,
			"opacity", opacity);

		// The preview is blended onto the screen once, from its own color pass.
		pass.add_renderables(Renderable{layer, this->default_geometry, world_depth, world_depth}, layer_pos);
		uniforms.push_back(layer);
	}
	object.clear_requires_renderable();
	object.set_uniforms(std::move(uniforms));
}

std::optional<uint32_t> WorldRenderStage::pick(size_t x, size_t y) const {
	const auto [width, height] = this->id_texture->get_info().get_size();
	if (x >= width or y >= height) {
		return std::nullopt;
	}
	const auto target = std::dynamic_pointer_cast<opengl::GlRenderTarget>(this->render_pass->get_target());
	const auto pixel = target ? target->read_uint_pixel(1, x, y)
	                          : this->id_texture->into_data().read_pixel<uint32_t>(x, y);
	return pixel == 0 ? std::nullopt : std::optional<uint32_t>{pixel - 1};
}

float WorldRenderStage::get_sprite_top(uint32_t id) const {
	if (const auto it = this->render_objects_by_id.find(id); it != this->render_objects_by_id.end()) {
		return it->second->get_sprite_top();
	}
	const auto object = std::ranges::find_if(this->render_objects, [id](const auto &obj) {
		return obj->get_id() == id;
	});
	return object == this->render_objects.end() ? 0.0f : (*object)->get_sprite_top();
}

void WorldRenderStage::resize(size_t width, size_t height) {
	this->output_texture = renderer->add_texture(resources::Texture2dInfo(width, height, resources::pixel_format::rgba8));
	this->depth_texture = renderer->add_texture(resources::Texture2dInfo(width, height, resources::pixel_format::depth24));
	this->id_texture = renderer->add_texture(resources::Texture2dInfo(width, height, resources::pixel_format::r32ui));

	auto fbo = this->renderer->create_texture_target({this->output_texture, this->depth_texture, this->id_texture});
	this->render_pass->set_target(fbo);
	this->resize_placement_target(width, height);
}

void WorldRenderStage::resize_placement_target(size_t width, size_t height) {
	auto color = this->renderer->add_texture(resources::Texture2dInfo(width, height, resources::pixel_format::rgba8));
	auto target = this->renderer->create_texture_target({color});
	if (this->placement_render_pass) {
		this->placement_render_pass->set_target(target);
	}
	else {
		this->placement_render_pass = this->renderer->add_render_pass({}, target);
	}
}

void WorldRenderStage::initialize_render_pass(size_t width,
                                              size_t height,
                                              const util::Path &shaderdir) {
	auto vert_shader_file = (shaderdir / "world2d.vert.glsl").open();
	auto vert_shader_src = renderer::resources::ShaderSource(
		resources::shader_lang_t::glsl,
		resources::shader_stage_t::vertex,
		vert_shader_file.read());
	vert_shader_file.close();

	auto frag_shader_file = (shaderdir / "world2d.frag.glsl").open();
	auto frag_shader_src = renderer::resources::ShaderSource(
		resources::shader_lang_t::glsl,
		resources::shader_stage_t::fragment,
		frag_shader_file.read());
	frag_shader_file.close();

	this->output_texture = renderer->add_texture(resources::Texture2dInfo(width, height, resources::pixel_format::rgba8));
	this->depth_texture = renderer->add_texture(resources::Texture2dInfo(width, height, resources::pixel_format::depth24));
	this->id_texture = renderer->add_texture(resources::Texture2dInfo(width, height, resources::pixel_format::r32ui));

	this->display_shader = this->renderer->add_shader({vert_shader_src, frag_shader_src});
	this->display_shader->bind_uniform_buffer("camera", this->camera->get_uniform_buffer());

	auto fbo = this->renderer->create_texture_target({this->output_texture, this->depth_texture, this->id_texture});
	this->render_pass = this->renderer->add_render_pass({}, fbo);
	this->resize_placement_target(width, height);
}

void WorldRenderStage::init_uniform_ids() {
	WorldObject::fog_hidden = this->display_shader->get_uniform_id("fog_hidden");
	WorldObject::fog_brightness = this->display_shader->get_uniform_id("fog_brightness");
	WorldObject::picking_id = this->display_shader->get_uniform_id("u_id");
	WorldObject::player_color = this->display_shader->get_uniform_id("player_color");
	WorldObject::obj_world_position = this->display_shader->get_uniform_id("obj_world_position");
	WorldObject::flip_x = this->display_shader->get_uniform_id("flip_x");
	WorldObject::flip_y = this->display_shader->get_uniform_id("flip_y");
	WorldObject::tex = this->display_shader->get_uniform_id("tex");
	WorldObject::tile_params = this->display_shader->get_uniform_id("tile_params");
	WorldObject::scale = this->display_shader->get_uniform_id("scale");
	WorldObject::subtex_size = this->display_shader->get_uniform_id("subtex_size");
	WorldObject::anchor_offset = this->display_shader->get_uniform_id("anchor_offset");
}

} // namespace openage::renderer::world
