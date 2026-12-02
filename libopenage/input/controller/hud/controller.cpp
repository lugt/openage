// Copyright 2023-2024 the openage authors. See copying.md for legal info.

#include "controller.h"

#include <eigen3/Eigen/Dense>

#include "input/controller/hud/binding_context.h"

#include "renderer/stages/hud/render_entity.h"
#include "renderer/stages/hud/render_stage.h"


namespace openage::input::hud {

Controller::Controller(const std::shared_ptr<renderer::hud::HudRenderStage> &hud_renderer) :
	hud_renderer{hud_renderer} {}

bool Controller::process(const event_arguments &ev_args,
                         const std::shared_ptr<BindingContext> &ctx) {
	if (not ctx->is_bound(ev_args.e)) {
		return false;
	}

	auto bind = ctx->lookup(ev_args.e);
	bind.action(ev_args, this->shared_from_this());

	return true;
}

void Controller::start_selection(const coord::input &start) {
	this->clear_preview();
	this->selection_start = start;
}

void Controller::move_selection(const coord::input &current) {
	if (not this->selection_start or not is_selection_drag(*this->selection_start, current)) {
		this->clear_preview();
		return;
	}
	if (not this->drag_entity) {
		this->drag_entity = std::make_shared<renderer::hud::DragRenderEntity>(*this->selection_start);
		if (this->hud_renderer) {
			this->hud_renderer->add_drag_entity(this->drag_entity);
		}
	}
	this->drag_entity->update(current);
}

void Controller::cancel_selection() {
	this->selection_start.reset();
	this->clear_preview();
}

void Controller::clear_preview() {
	if (this->drag_entity and this->hud_renderer) {
		this->hud_renderer->remove_drag_entity();
	}
	this->drag_entity.reset();
}

const std::shared_ptr<renderer::hud::DragRenderEntity> &Controller::get_drag_entity() const {
	return this->drag_entity;
}

void setup_defaults(const std::shared_ptr<BindingContext> &ctx) {
	binding_func_t drag_selection_init{[](const event_arguments &args,
	                                       const std::shared_ptr<Controller> controller) {
		controller->start_selection(args.mouse);
	}};

	binding_action drag_selection_init_action{drag_selection_init};

	binding_func_t drag_selection_move{[](const event_arguments &args,
	                                       const std::shared_ptr<Controller> controller) {
		controller->move_selection(args.mouse);
	}};
	ctx->bind(event_class::MOUSE_MOVE, binding_action{drag_selection_move});

	binding_func_t drag_selection_end{[](const event_arguments &args,
	                                      const std::shared_ptr<Controller> controller) {
		if (args.e.cc.code == Qt::LeftButton and args.e.state == QEvent::MouseButtonRelease) {
			controller->cancel_selection();
		}
	}};
	ctx->bind(event_class::MOUSE_BUTTON, binding_action{drag_selection_end});

	auto bind_drag = [&](Qt::KeyboardModifiers modifiers) {
		const auto mod = static_cast<modset_t>(modifiers);
		ctx->bind({event_class::MOUSE_BUTTON, Qt::MouseButton::LeftButton, mod, QEvent::MouseButtonPress},
		          drag_selection_init_action);
		ctx->bind({event_class::MOUSE_BUTTON_DBL, Qt::MouseButton::LeftButton, mod, QEvent::MouseButtonDblClick},
		          drag_selection_init_action);
	};

	for (auto modifiers : {Qt::KeyboardModifiers{},
	                       Qt::KeyboardModifiers{Qt::ShiftModifier},
	                       Qt::KeyboardModifiers{Qt::ControlModifier},
	                       Qt::ControlModifier | Qt::ShiftModifier,
	                       Qt::KeyboardModifiers{Qt::AltModifier}}) {
		bind_drag(modifiers);
	}
#ifdef __APPLE__
	bind_drag(Qt::MetaModifier);
	bind_drag(Qt::MetaModifier | Qt::ShiftModifier);
#endif
}

} // namespace openage::input::hud
