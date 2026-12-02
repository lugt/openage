// Copyright 2022-2023 the openage authors. See copying.md for legal info.

#include "window_event_handler.h"

#include <QCloseEvent>
#include <QEvent>
#include <QInputEvent>
#include <QKeyEvent>
#include <QMouseEvent>

#include "log/log.h"


namespace openage::renderer {


bool WindowEventHandler::eventFilter(QObject * /* obj */, QEvent *event) {
	const auto type = event->type();
	if (this->ignore_user_input
	    and (dynamic_cast<QInputEvent *>(event) or type == QEvent::InputMethod
	         or type == QEvent::ContextMenu or type == QEvent::Gesture
	         or type == QEvent::GestureOverride or type == QEvent::DragEnter
	         or type == QEvent::DragMove or type == QEvent::DragLeave or type == QEvent::Drop)) {
		if (type == QEvent::KeyPress and static_cast<QKeyEvent *>(event)->key() == Qt::Key_Escape) {
			this->event_queue.push_back(std::make_shared<QCloseEvent>());
		}
		// Consume input before either QML or gameplay callbacks can see it.
		event->accept();
		return true;
	}


	auto add_to_queue = [this, event]() {
		this->event_queue.push_back(std::shared_ptr<QEvent>(event->clone()));
	};

	switch (event->type()) {
	case QEvent::MouseButtonDblClick:
	case QEvent::MouseButtonPress:
	case QEvent::MouseButtonRelease:
	case QEvent::MouseMove:
		this->pointer_position = static_cast<const QMouseEvent *>(event)->position();
		[[fallthrough]];
	case QEvent::KeyPress:
	case QEvent::KeyRelease:
	case QEvent::Wheel:
		if (this->queue_input_events) {
			add_to_queue();
		}
		return false;
	case QEvent::FocusOut:
	case QEvent::WindowDeactivate:
		this->game_buttons = {};
		[[fallthrough]];
	case QEvent::Leave:
		this->pointer_position.reset();
		add_to_queue();
		return false;
	case QEvent::Resize:
		add_to_queue();
		// pass on the event
		return false;
	// ScreenChangeInternal is fired when the window moves to a different
	// screen or the screen's DPR changes (e.g. user changes the display scale
	// at runtime, or the window is dragged to a different-DPR monitor). We
	// queue it so GlWindow::update() can re-read devicePixelRatio() and resize
	// the physical framebuffer accordingly. This may fire WITHOUT an
	// accompanying Resize, so handling it explicitly is required.
	case QEvent::ScreenChangeInternal:
		add_to_queue();
		// pass on the event
		return false;
	case QEvent::Close:
		add_to_queue();
		// filter out the event
		return true;

	default:
		break;
	}

	// true: event is filtered = ignored
	// false: event is forwarded to its registered qt handler
	return false;
}


void WindowEventHandler::route_input(const QEvent &event, std::optional<QPointF> window_position) {
	const auto type = event.type();
	bool send_to_game = not event.isAccepted();

	if (type == QEvent::MouseButtonPress or type == QEvent::MouseButtonDblClick) {
		const auto *mouse = static_cast<const QMouseEvent *>(&event);
		this->game_buttons.setFlag(mouse->button(), send_to_game);
	}
	else if (type == QEvent::MouseButtonRelease) {
		const auto *mouse = static_cast<const QMouseEvent *>(&event);
		send_to_game = this->game_buttons.testFlag(mouse->button());
		this->game_buttons.setFlag(mouse->button(), false);
	}
	else if (type == QEvent::MouseMove) {
		const auto *mouse = static_cast<const QMouseEvent *>(&event);
		// Forward even a missing release so the presenter can cancel a stale drag.
		send_to_game = bool(this->game_buttons)
		            or (send_to_game and mouse->buttons() == Qt::NoButton);
		this->game_buttons &= mouse->buttons();
	}

	if (not send_to_game) {
		return;
	}
	if (window_position) {
		const auto &mouse = static_cast<const QMouseEvent &>(event);
		if (mouse.position() != *window_position) {
			auto restored = std::make_shared<QMouseEvent>(
				type, *window_position, mouse.scenePosition(), mouse.globalPosition(),
				mouse.button(), mouse.buttons(), mouse.modifiers(), mouse.source(), mouse.pointingDevice());
			restored->setTimestamp(mouse.timestamp());
			restored->setAccepted(event.isAccepted());
			this->event_queue.push_back(std::move(restored));
			return;
		}
	}
	this->event_queue.emplace_back(event.clone());
}


std::vector<std::shared_ptr<QEvent>> WindowEventHandler::pop_events() {
	auto ret = this->event_queue;
	this->event_queue.clear();
	return ret;
}


} // namespace openage::renderer
