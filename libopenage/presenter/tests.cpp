// Copyright 2026+ the openage authors. See copying.md for legal info.

module;

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <functional>
#include <limits>
#include <memory>
#include <string>
#include <vector>

#include <QCoreApplication>
#include <QEventLoop>
#include <QFocusEvent>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQuickItem>
#include <QQuickRenderControl>
#include <QQuickWindow>
#include <QResizeEvent>
#include <QTemporaryDir>
#include <QTimer>
#include <QWheelEvent>

#include "config.h"
#include "engine/engine.h"
#include "event/event_loop.h"
#include "event/eventhandler.h"
#include "gamestate/component/internal/commands/types.h"
#include "gamestate/component/internal/ownership.h"
#include "gamestate/component/internal/position.h"
#include "gamestate/component/types.h"
#include "gamestate/event/send_command.h"
#include "gamestate/event/send_command.h"
#include "gamestate/game.h"
#include "gamestate/game_entity.h"
#include "gamestate/save_load.h"
#include "gamestate/simulation.h"
#include "gamestate/types.h"
#include "input/controller/game/controller.h"
#include "input/controller/hud/binding_context.h"
#include "input/controller/hud/controller.h"
#include "input/event.h"
#include "presenter/hud_qml_adapter.h"
#include "presenter/presenter.h"
#include "presenter/sound_controller.h"
#include "audio/audio_manager.h"
#include "audio/opus_dynamic_loader.h"
#include "audio/opus_in_memory_loader.h"
#include "gamestate/game_state.h"
#include "presenter/viewmodel/selection_model.h"
#include "renderer/camera/camera.h"
#include "renderer/gui/guisys/public/gui_application.h"
#include "renderer/stages/hud/render_entity.h"
#include "renderer/window_event_handler.h"
#include "renderer/window.h"
#include "rng/rng.h"
#include "testing/testing.h"
#include "time/time_loop.h"
#include "util/fslike/directory.h"

export module openage.presenter.tests;

import nyan;

export namespace openage::presenter::tests {

/** Exercise shipped HUD pointer actions offscreen or in the native game window. */
void hud_clicks(bool native = false) {
	qtgui::GuiApplication application;
	QQuickRenderControl control;
	std::shared_ptr<renderer::Window> native_window;
	std::unique_ptr<QQuickWindow> offscreen_window;
	if (native) {
		renderer::window_settings settings;
		settings.width = 1280;
		settings.height = 720;
		native_window = renderer::Window::create("openage mission HUD regression", settings);
		native_window->set_render_callback([] {});
	}
	else {
		offscreen_window = std::make_unique<QQuickWindow>(&control);
	}
	auto *quick_window = native ? qobject_cast<QQuickWindow *>(native_window->get_qt_window().get()) : offscreen_window.get();
	TESTEQUALS(quick_window != nullptr, true);
	auto &window = *quick_window;
	QQmlEngine engine;
	HudQmlAdapter hud;
	QTemporaryDir saves;
	TESTEQUALS(saves.isValid(), true);
	hud.set_saves_dir(saves.path().toStdString());
	engine.rootContext()->setContextProperty("missionHud", &hud);
	QQmlComponent component{&engine, QUrl::fromLocalFile(
		QString::fromUtf8(config::buildsystem_sourcefile_dir) + "assets/qml/MissionHud.qml")};
	if (component.isError()) {
		TESTFAILMSG(component.errorString().toStdString());
	}
	std::unique_ptr<QObject> object{component.create()};
	auto *root = qobject_cast<QQuickItem *>(object.get());
	TESTEQUALS(root != nullptr, true);
	root->setParentItem(window.contentItem());
	int game_presses = 0;
	if (native_window) {
		native_window->add_mouse_button_callback([&](const QMouseEvent &event) {
			game_presses += event.type() == QEvent::MouseButtonPress;
		});
	}
	std::function<QQuickItem *(QQuickItem *, const QString &)> find_button;
	find_button = [&](QQuickItem *item, const QString &label) -> QQuickItem * {
		if (item->isVisible() and (item->property("label").toString() == label
		                         or item->property("fallbackText").toString() == label)) {
			return item;
		}
		for (auto *child : item->childItems()) {
			if (auto *found = find_button(child, label)) {
				return found;
			}
		}
		return nullptr;
	};
	auto polish = [&] {
		if (not native_window) {
			control.polishItems();
			return;
		}
		QEventLoop events;
		QTimer deadline;
		deadline.setSingleShot(true);
		bool rendered = false;
		const auto connection = QObject::connect(&window, &QQuickWindow::frameSwapped, &events, [&] {
			rendered = true;
			events.quit();
		});
		QObject::connect(&deadline, &QTimer::timeout, &events, &QEventLoop::quit);
		native_window->update();
		deadline.start(2000);
		events.exec();
		QObject::disconnect(connection);
		TESTEQUALS(rendered, true);
	};
	auto click = [&](const QString &label) {
		polish();
		auto *button = find_button(root, label);
		TESTEQUALS(button != nullptr, true);
		const auto point = button->mapToScene(QPointF{button->width() / 2, button->height() / 2});
		const int previous_game_presses = game_presses;
		const bool enabled = button->isEnabled();
		for (const auto type : {QEvent::MouseButtonPress, QEvent::MouseButtonRelease}) {
			QMouseEvent event{type, point, point, Qt::LeftButton,
			                 type == QEvent::MouseButtonPress ? Qt::LeftButton : Qt::NoButton, Qt::NoModifier};
			QCoreApplication::sendEvent(&window, &event);
		}
		if (native_window) {
			native_window->update();
			if (enabled) {
				TESTEQUALS(game_presses, previous_game_presses);
			}
		}
	};
	int stops = 0;
	QString requested;
	QObject::connect(&hud, &HudQmlAdapter::action_requested, [&requested](const QString &option, bool) {
		requested = option;
	});
	QObject::connect(&hud, &HudQmlAdapter::stop_requested, [&stops] {
		++stops;
	});
	int unloads = 0;
	int resignations = 0;
	int market_orders = 0;
	QObject::connect(&hud, &HudQmlAdapter::unload_transport_requested, [&unloads] { ++unloads; });
	QObject::connect(&hud, &HudQmlAdapter::resign_requested, [&resignations] { ++resignations; });
	QObject::connect(&hud, &HudQmlAdapter::market_exchange_requested,
	                 [&market_orders](const QString &commodity, bool buy, int lots) {
		TESTEQUALS(commodity.toStdString(), "stone");
		TESTEQUALS(buy, false);
		TESTEQUALS(lots, 1);
		++market_orders;
	});
	for (const auto size : {QSize{1280, 720}, QSize{960, 640}}) {
		window.resize(size);
		root->setSize(size);
		hud.openMenu();
		click("Settings");
		TESTEQUALS(hud.menu_page().toStdString(), "settings");
		click("2.0x");
		TESTEQUALS(hud.game_speed(), 2.0);
		const bool units = hud.map_units();
		click(units ? "Minimap Units: ON" : "Minimap Units: OFF");
		TESTEQUALS(hud.map_units(), not units);
		click("Back");
		TESTEQUALS(hud.menu_page().toStdString(), "main");
		click("Save / Load Game");
		TESTEQUALS(hud.menu_page().toStdString(), "saveload");
		click("Back");
		click("Save Game Replay As");
		TESTEQUALS(hud.menu_page().toStdString(), "exportreplay");
		TESTEQUALS(find_button(root, "Save Replay") == nullptr, true);
		click("Back");
		click("Resume Game (Esc)");
		TESTEQUALS(hud.menu_open(), false);
		click("Match data");
		click("AI performance");
		click("Match overview");
		click("Match data");
		TESTEQUALS(hud.menu_open(), false);
		hud.set_selection_details({}, {}, 0, true, {});
		const int previous_stops = stops;
		click("Stop");
		TESTEQUALS(stops, previous_stops + 1);
		hud.set_selection_details({}, {}, 0, false, {});
		click("Stop");
		TESTEQUALS(stops, previous_stops + 1);

		QVariantMap villager{{"id", 1}, {"name", "Villager"}, {"canGather", true},
		                    {"carriedResource", "Wood"}, {"carriedAmount", 2}};
		const QVariantList actions{
			QVariantMap{{"id", "house"}, {"name", "House"}, {"build", true}, {"category", "economic"}},
			QVariantMap{{"id", "barracks"}, {"name", "Barracks"}, {"build", true}, {"category", "military"}},
		};
		const auto resource_label = root->findChild<QQuickItem *>("selectedResources");
		TESTEQUALS(resource_label != nullptr, true);
		hud.set_selection_details({QVariantMap{{"id", 3}, {"name", "Oak Tree"},
		                                      {"remainingResource", "Wood"}, {"remainingAmount", 97}}},
		                          {}, 0, false, {});
		TESTEQUALS(resource_label->property("text").toString().toStdString(), "Wood remaining: 97");
		hud.set_selection_details({villager}, actions, 0, true, {});
		TESTEQUALS(resource_label->property("text").toString().toStdString(), "Carrying Wood: 2");
		TESTEQUALS(hud.command_options().size(), 2);
		click("Ec");
		TESTEQUALS(hud.command_page().toStdString(), "economic");
		TESTEQUALS(hud.command_options().size(), 2);
		click("Ho");
		TESTEQUALS(requested.toStdString(), "house");
		// Health/resource refreshes must not kick the user out of a submenu.
		villager["carriedAmount"] = 3;
		hud.set_selection_details({villager}, actions, 1, true, {});
		TESTEQUALS(resource_label->property("text").toString().toStdString(), "Carrying Wood: 3");
		TESTEQUALS(hud.command_page().toStdString(), "economic");
		click("Back");
		TESTEQUALS(hud.command_page().isEmpty(), true);
		TESTEQUALS(hud.activateCommand(1), true);
		TESTEQUALS(hud.command_page().toStdString(), "military");
		TESTEQUALS(hud.activateCommand(0), true);
		TESTEQUALS(requested.toStdString(), "barracks");
		hud.set_selection_details({QVariantMap{{"id", 2}, {"name", "Villager"}}}, actions, 0, true, {});
		TESTEQUALS(hud.command_page().isEmpty(), true);
		hud.set_commerce_selection(true, 2, 5);
		const int previous_orders = market_orders;
		const int previous_unloads = unloads;
		click("Sell · 91");
		click("Unload passengers (2/5)");
		TESTEQUALS(market_orders, previous_orders + 1);
		TESTEQUALS(unloads, previous_unloads + 1);
		hud.set_commerce_selection(false, 0, 0);

		hud.openMenu();
		const int previous_resignations = resignations;
		click("Resign");
		TESTEQUALS(hud.menu_page().toStdString(), "resign");
		TESTEQUALS(resignations, previous_resignations);
		click("Confirm resignation");
		TESTEQUALS(resignations, previous_resignations + 1);
		TESTEQUALS(hud.menu_open(), false);
		if (native_window) {
			hud.openChat();
			polish();
			auto *input = window.activeFocusItem();
			TESTEQUALS(input != nullptr, true);
			QKeyEvent typing{QEvent::KeyPress, Qt::Key_A, Qt::NoModifier, "a"};
			QCoreApplication::sendEvent(&window, &typing);
			TESTEQUALS(input->property("text").toString().toStdString(), "a");
			QKeyEvent escape{QEvent::KeyPress, Qt::Key_Escape, Qt::NoModifier};
			QCoreApplication::sendEvent(&window, &escape);
			TESTEQUALS(hud.chat_open(), false);
		}
	}
}

/** Selection and HUD attachment must work without a scenario runtime or assets. */
void without_scenario() {
	auto temporary = std::filesystem::temp_directory_path() / ("openage-presenter-" + std::to_string(rng::random_seed()));
	std::filesystem::create_directories(temporary / "assets" / "converted");
	auto directory = std::make_shared<util::fslike::Directory>(temporary.string());
	auto root = directory->root();
	std::filesystem::create_directories(temporary / "cfg");
	TESTEQUALS(gamestate::GameSaveManager::directory(root), (temporary / "cfg" / "saves").string());
	TESTEQUALS(std::filesystem::exists(temporary / "cfg" / "saves"), false);
	auto simulation = std::make_shared<gamestate::GameSimulation>(
		root, nullptr, std::make_shared<time::TimeLoop>());
	TESTEQUALS(simulation->get_trigger_runtime(), nullptr);
	viewmodel::SelectionModel selection{simulation};
	HudQmlAdapter hud;
	hud.attach(selection, *simulation);
	selection.set_selected(std::nullopt);
	TESTEQUALS(hud.selected_entity_id(), -1);
	TESTEQUALS(hud.mission_is_victory(), false);
	TESTEQUALS(hud.mission_route().isEmpty(), true);
	TESTEQUALS(hud.mission_stockpile().isEmpty(), true);
	(root / "assets" / "converted").rmdir();
	(root / "assets").rmdir();
	(root / "cfg").rmdir();
	root.rmdir();
}

/** Automation must discard gameplay input, retain window events and let Escape close. */
void automation_input() {
	renderer::WindowEventHandler guarded{true};
	QKeyEvent key{QEvent::KeyPress, Qt::Key_A, Qt::NoModifier};
	QMouseEvent mouse{QEvent::MouseMove, QPointF{1, 2}, QPointF{1, 2}, Qt::NoButton, Qt::NoButton, Qt::NoModifier};
	QWheelEvent wheel{QPointF{1, 2}, QPointF{1, 2}, QPoint{}, QPoint{0, 120}, Qt::NoButton, Qt::NoModifier, Qt::NoScrollPhase, false};
	TESTEQUALS(guarded.eventFilter(nullptr, &key), true);
	TESTEQUALS(guarded.eventFilter(nullptr, &mouse), true);
	TESTEQUALS(guarded.eventFilter(nullptr, &wheel), true);
	TESTEQUALS(guarded.pop_events().empty(), true);

	QKeyEvent shortcut{QEvent::ShortcutOverride, Qt::Key_A, Qt::ControlModifier};
	shortcut.setAccepted(false);
	TESTEQUALS(guarded.eventFilter(nullptr, &shortcut), true);
	TESTEQUALS(shortcut.isAccepted(), true);
	QKeyEvent escape{QEvent::KeyPress, Qt::Key_Escape, Qt::NoModifier};
	TESTEQUALS(guarded.eventFilter(nullptr, &escape), true);
	auto events = guarded.pop_events();
	TESTEQUALS(events.size(), 1);
	TESTEQUALS(events.front()->type(), QEvent::Close);

	QResizeEvent resize{QSize{1280, 720}, QSize{1024, 768}};
	TESTEQUALS(guarded.eventFilter(nullptr, &resize), false);
	events = guarded.pop_events();
	TESTEQUALS(events.size(), 1);
	TESTEQUALS(events.front()->type(), QEvent::Resize);

	renderer::WindowEventHandler ordinary{false};
	TESTEQUALS(ordinary.eventFilter(nullptr, &key), false);
	TESTEQUALS(ordinary.eventFilter(nullptr, &mouse), false);
	TESTEQUALS(ordinary.pop_events().size(), 2);
}

/** Wheel/trackpad classification and focus-loss queueing. */
void input_edge_cases() {
	// Wheel and trackpad delta classification.
	QWheelEvent wheel_up{QPointF{10, 10}, QPointF{10, 10}, QPoint{}, QPoint{0, 120},
	                     Qt::NoButton, Qt::NoModifier, Qt::NoScrollPhase, false};
	QWheelEvent wheel_down{QPointF{10, 10}, QPointF{10, 10}, QPoint{}, QPoint{0, -120},
	                       Qt::NoButton, Qt::NoModifier, Qt::NoScrollPhase, false};
	QWheelEvent wheel_horiz{QPointF{10, 10}, QPointF{10, 10}, QPoint{20, 0}, QPoint{120, 0},
	                        Qt::NoButton, Qt::NoModifier, Qt::NoScrollPhase, false};
	QWheelEvent wheel_zero{QPointF{10, 10}, QPointF{10, 10}, QPoint{}, QPoint{},
	                       Qt::NoButton, Qt::NoModifier, Qt::ScrollEnd, false};
	QWheelEvent trackpad_up{QPointF{10, 10}, QPointF{10, 10}, QPoint{0, 15}, QPoint{},
	                        Qt::NoButton, Qt::NoModifier, Qt::ScrollUpdate, false};
	QWheelEvent trackpad_down{QPointF{10, 10}, QPointF{10, 10}, QPoint{0, -15}, QPoint{},
	                          Qt::NoButton, Qt::NoModifier, Qt::ScrollUpdate, false};

	TESTEQUALS(input::Event{wheel_up}.cc.code, 1);
	TESTEQUALS(input::Event{wheel_down}.cc.code, -1);
	TESTEQUALS(input::Event{wheel_horiz}.cc.code, 0);
	TESTEQUALS(input::Event{wheel_zero}.cc.code, 0);
	TESTEQUALS(input::Event{trackpad_up}.cc.code, 1);
	TESTEQUALS(input::Event{trackpad_down}.cc.code, -1);

	// Leave, FocusOut, and WindowDeactivate must reach the window callbacks.
	renderer::WindowEventHandler handler{false, false};
	QEvent leave{QEvent::Leave};
	QFocusEvent focus_out{QEvent::FocusOut, Qt::ActiveWindowFocusReason};
	QEvent deactivate{QEvent::WindowDeactivate};
	TESTEQUALS(handler.eventFilter(nullptr, &leave), false);
	TESTEQUALS(handler.eventFilter(nullptr, &focus_out), false);
	TESTEQUALS(handler.eventFilter(nullptr, &deactivate), false);
	auto queued = handler.pop_events();
	TESTEQUALS(queued.size(), 3);
	TESTEQUALS(queued[0]->type(), QEvent::Leave);
	TESTEQUALS(queued[1]->type(), QEvent::FocusOut);
	TESTEQUALS(queued[2]->type(), QEvent::WindowDeactivate);
}

/** Verify click jitter, drag cleanup, and HUD/game button ownership without a native window. */
void mouse_selection_regression() {
	// Modifier changes during a gesture must not strand its preview.
	auto hud_ctrl = std::make_shared<input::hud::Controller>();
	auto hud_ctx = std::make_shared<input::hud::BindingContext>();
	input::hud::setup_defaults(hud_ctx);

	QMouseEvent lmb_press{QEvent::MouseButtonPress, QPointF{100, 100}, QPointF{100, 100},
	                      Qt::LeftButton, Qt::LeftButton, Qt::NoModifier};
	QMouseEvent slight_move{QEvent::MouseMove, QPointF{101, 101}, QPointF{101, 101},
	                        Qt::NoButton, Qt::LeftButton, Qt::NoModifier};
	QMouseEvent shift_move{QEvent::MouseMove, QPointF{220, 180}, QPointF{220, 180},
	                       Qt::NoButton, Qt::LeftButton, Qt::ShiftModifier};
	QMouseEvent shift_release{QEvent::MouseButtonRelease, QPointF{220, 180}, QPointF{220, 180},
	                          Qt::LeftButton, Qt::NoButton, Qt::ShiftModifier};

	TESTEQUALS(hud_ctrl->process(input::event_arguments{input::Event{lmb_press}, coord::input{100, 100}, coord::input_delta{0, 0}, {}}, hud_ctx), true);
	TESTEQUALS(hud_ctrl->get_drag_entity() == nullptr, true);
	TESTEQUALS(hud_ctrl->process(input::event_arguments{input::Event{slight_move}, coord::input{101, 101}, coord::input_delta{1, 1}, {}}, hud_ctx), true);
	TESTEQUALS(hud_ctrl->get_drag_entity() == nullptr, true);
	TESTEQUALS(hud_ctrl->process(input::event_arguments{input::Event{shift_move}, coord::input{220, 180}, coord::input_delta{120, 80}, {}}, hud_ctx), true);
	TESTEQUALS(hud_ctrl->get_drag_entity() != nullptr, true);
	TESTEQUALS(hud_ctrl->process(input::event_arguments{input::Event{shift_release}, coord::input{220, 180}, coord::input_delta{0, 0}, {}}, hud_ctx), true);
	TESTEQUALS(hud_ctrl->get_drag_entity() == nullptr, true);

	QMouseEvent ctrl_press{QEvent::MouseButtonPress, QPointF{50, 60}, QPointF{50, 60},
	                       Qt::LeftButton, Qt::LeftButton, Qt::ControlModifier};
	QMouseEvent ctrl_release{QEvent::MouseButtonRelease, QPointF{90, 90}, QPointF{90, 90},
	                         Qt::LeftButton, Qt::NoButton, Qt::ControlModifier | Qt::AltModifier};
	TESTEQUALS(hud_ctrl->process(input::event_arguments{input::Event{ctrl_press}, coord::input{50, 60}, coord::input_delta{0, 0}, {}}, hud_ctx), true);
	TESTEQUALS(hud_ctrl->get_drag_entity() == nullptr, true);
	TESTEQUALS(hud_ctrl->process(input::event_arguments{input::Event{ctrl_release}, coord::input{90, 90}, coord::input_delta{0, 0}, {}}, hud_ctx), true);
	TESTEQUALS(hud_ctrl->get_drag_entity() == nullptr, true);
	hud_ctrl->start_selection({100, 100});
	hud_ctrl->move_selection({180, 190});
	TESTEQUALS(hud_ctrl->get_drag_entity() != nullptr, true);
	hud_ctrl->cancel_selection();
	hud_ctrl->move_selection({220, 180});
	TESTEQUALS(hud_ctrl->get_drag_entity() == nullptr, true);

	// Model the acceptance flags Qt Quick sets after delivering each event.
	renderer::WindowEventHandler router{false, false};
	router.eventFilter(nullptr, &lmb_press);
	lmb_press.accept();
	TESTEQUALS(router.get_pointer_position().value() == lmb_press.position(), true);
	router.route_input(lmb_press);
	shift_move.ignore();
	router.route_input(shift_move);
	shift_release.ignore();
	router.route_input(shift_release);
	TESTEQUALS(router.pop_events().empty(), true);

	lmb_press.ignore();
	router.route_input(lmb_press);
	shift_move.accept();
	router.route_input(shift_move);
	shift_release.accept();
	const QPointF window_release{250, 200};
	router.route_input(shift_release, window_release);
	const auto map_drag = router.pop_events();
	TESTEQUALS(map_drag.size(), 3);
	TESTEQUALS(map_drag.back()->type(), QEvent::MouseButtonRelease);
	TESTEQUALS(static_cast<const QMouseEvent &>(*map_drag.back()).position() == window_release, true);

	router.route_input(lmb_press);
	QMouseEvent hover{QEvent::MouseMove, QPointF{220, 180}, QPointF{220, 180},
	                  Qt::NoButton, Qt::NoButton, Qt::NoModifier};
	hover.accept();
	router.route_input(hover);
	router.route_input(shift_release);
	const auto interrupted_drag = router.pop_events();
	TESTEQUALS(interrupted_drag.size(), 2);
	TESTEQUALS(interrupted_drag.back()->type(), QEvent::MouseMove);

	router.route_input(lmb_press);
	QFocusEvent focus_out{QEvent::FocusOut, Qt::ActiveWindowFocusReason};
	router.eventFilter(nullptr, &focus_out);
	TESTEQUALS(router.get_pointer_position().has_value(), false);
	router.route_input(shift_release);
	const auto unfocused_drag = router.pop_events();
	TESTEQUALS(unfocused_drag.size(), 2);
	TESTEQUALS(unfocused_drag.back()->type(), QEvent::FocusOut);
}

/** Verify AudioManager mixing/mute/volume, SoundController manifest/voice switching, and GameState cue queue. */
void audio_engine() {
	// 1. GameState audio cue queue: disabled by default (headless zero-overhead), active when enabled.
	gamestate::GameState state{nyan::Database::create(), nullptr};
	state.emit_audio_cue("combat.melee", coord::phys3{1, 2, 0}, true, 1);
	TESTEQUALS(state.drain_audio_cues().size(), 0);

	state.set_audio_events_enabled(true);
	state.emit_audio_cue("combat.melee", coord::phys3{1, 2, 0}, true, 1);
	state.emit_audio_cue("econ.chop", coord::phys3{3, 4, 0}, true, 1);
	auto drained = state.drain_audio_cues();
	TESTEQUALS(drained.size(), 2);
	TESTEQUALS(drained[0].cue, "combat.melee");
	TESTEQUALS(drained[1].cue, "econ.chop");
	TESTEQUALS(state.drain_audio_cues().size(), 0);

	// 2. AudioManager volume, mute, and empty mix callback safety.
	audio::AudioManager mgr{nullptr};
	mgr.set_master_volume(0.5f);
	TESTEQUALS(mgr.get_master_volume() > 0.45f and mgr.get_master_volume() < 0.55f, true);
	mgr.set_category_volume(audio::category_t::MUSIC, 0.25f);
	TESTEQUALS(mgr.get_category_volume(audio::category_t::MUSIC) > 0.20f
	               and mgr.get_category_volume(audio::category_t::MUSIC) < 0.30f,
	           true);
	mgr.set_muted(true);
	TESTEQUALS(mgr.is_muted(), true);
	std::vector<int16_t> buf(256, 42);
	mgr.audio_callback(buf.data(), static_cast<int>(buf.size()));
	for (int16_t s : buf) {
		TESTEQUALS(s, 0);
	}
	mgr.set_muted(false);

	// 3. SoundController with converted audio bundle (if present on disk).
	auto root = std::make_shared<util::fslike::Directory>(config::buildsystem_sourcefile_dir)->root();
	auto audio_dir = root / "assets" / "converted" / "audio";
	SoundController sc{audio_dir};
	TESTEQUALS(sc.get_voice_language(), "en");
	sc.set_voice_language("zh");
	TESTEQUALS(sc.get_voice_language(), "zh");
	sc.set_voice_language("en");
	if ((audio_dir / "manifest.json").is_file()) {
		TESTEQUALS(sc.loaded_cue_count() > 100, true);
	}

	// 4. OpusDynamicLoader & OpusInMemoryLoader EOF/boundary robustness.
	auto sample_music = audio_dir / "music" / "dlc2" / "315992818.opus";
	if (sample_music.is_file()) {
		audio::OpusInMemoryLoader mem_music{sample_music};
		size_t total = mem_music.get_resource().size();
		TESTEQUALS(total > 0 and (total % 2) == 0, true);
		audio::OpusDynamicLoader dyn{sample_music};
		std::vector<int16_t> chunk(1024, 0);
		TESTEQUALS(dyn.load_chunk(chunk.data(), total, 1024), 0);
		TESTEQUALS(dyn.load_chunk(chunk.data(), total + 64, 1024), 0);
		TESTEQUALS(dyn.load_chunk(chunk.data(), 0, 0), 0);
		if (total >= 512) {
			size_t tail = dyn.load_chunk(chunk.data(), total - 512, 1024);
			TESTEQUALS(tail <= 512 and (tail % 2) == 0, true);
		}
	}
	auto sample_sfx = audio_dir / "sfx" / "1010371078.opus";
	if (sample_sfx.is_file()) {
		audio::OpusInMemoryLoader mem{sample_sfx};
		auto pcm = mem.get_resource();
		TESTEQUALS(not pcm.empty() and (pcm.size() % 2) == 0, true);
	}
}

} // namespace openage::presenter::tests

namespace openage::presenter::tests {
namespace {

class Wallace4GatherStepHandler final : public openage::event::OnceEventHandler {
public:
	Wallace4GatherStepHandler(std::weak_ptr<gamestate::GameSimulation> sim,
	                          std::weak_ptr<presenter::Presenter> pres) :
		openage::event::OnceEventHandler{"demo.wallace4_gather"},
		sim{std::move(sim)},
		pres{std::move(pres)} {}

	void setup_event(const std::shared_ptr<openage::event::Event> &,
	                 const std::shared_ptr<openage::event::State> &) override {}

	time::time_t predict_invoke_time(const std::shared_ptr<openage::event::EventEntity> &,
	                                 const std::shared_ptr<openage::event::State> &,
	                                 const time::time_t &at) override {
		return at;
	}

	void invoke(openage::event::EventLoop &loop,
	            const std::shared_ptr<openage::event::EventEntity> &target,
	            const std::shared_ptr<openage::event::State> &state,
	            const time::time_t &time,
	            const param_map &params) override {
		auto sim_ptr = this->sim.lock();
		auto pres_ptr = this->pres.lock();
		auto gstate = std::dynamic_pointer_cast<gamestate::GameState>(state);
		if (not sim_ptr or not pres_ptr or not gstate) {
			return;
		}

		const int step = params.get("step", 0);
		auto controller = pres_ptr->get_game_controller();
		auto camera = pres_ptr->get_camera();

		auto entity_pos = [&](gamestate::entity_id_t id) -> std::optional<coord::phys3> {
			auto ent = gstate->get_game_entity(id);
			if (not ent) {
				return std::nullopt;
			}
			auto pos = ent->try_get_component_as<gamestate::component::Position>(
				gamestate::component::component_t::POSITION);
			if (not pos) {
				return std::nullopt;
			}
			return pos->get_positions().get(time);
		};

		auto distance_sq = [&](const coord::phys3 &a, const coord::phys3 &b) {
			const double dx = a.ne.to_double() - b.ne.to_double();
			const double dy = a.se.to_double() - b.se.to_double();
			return dx * dx + dy * dy;
		};

		std::optional<gamestate::entity_id_t> tc_id;
		std::vector<gamestate::entity_id_t> villagers;
		std::vector<gamestate::entity_id_t> sheep;
		std::vector<gamestate::entity_id_t> forage_or_trees;

		for (const auto &[id, ent] : gstate->get_game_entities()) {
			if (not ent or ent->is_dead()) {
				continue;
			}
			if (auto own = ent->try_get_component_as<gamestate::component::Ownership>(
					gamestate::component::component_t::OWNERSHIP)) {
				if (own->get_owners().get(time) == 0) {
					if (ent->definition.find("TownCenter") != std::string::npos) {
						tc_id = id;
					}
					else if (ent->definition.find("Villager") != std::string::npos) {
						villagers.push_back(id);
					}
				}
			}
			if (ent->resource_spot and ent->resource_spot->remaining > 0) {
				if (ent->definition.find("Unit594") != std::string::npos
				    or ent->definition.find("Sheep") != std::string::npos) {
					sheep.push_back(id);
				}
				else if (ent->definition.find("BerryBush") != std::string::npos
				         or ent->definition.find("Unit411") != std::string::npos
				         or ent->definition.find("Unit349") != std::string::npos) {
					forage_or_trees.push_back(id);
				}
			}
		}

		std::ranges::sort(villagers);

		coord::phys3 anchor{10, 10, 0};
		if (tc_id) {
			if (auto p = entity_pos(*tc_id)) {
				anchor = *p;
			}
		}
		else if (not villagers.empty()) {
			if (auto p = entity_pos(villagers.front())) {
				anchor = *p;
			}
		}

		auto nearest_id = [&](const std::vector<gamestate::entity_id_t> &candidates,
		                      const coord::phys3 &ref) -> std::optional<gamestate::entity_id_t> {
			std::optional<gamestate::entity_id_t> best;
			double best_d2 = std::numeric_limits<double>::max();
			for (auto id : candidates) {
				if (auto p = entity_pos(id)) {
					double d2 = distance_sq(*p, ref);
					if (d2 < best_d2) {
						best_d2 = d2;
						best = id;
					}
				}
			}
			return best;
		};

		if (step == 0) {
			log::log(INFO << "wallace_mission4_gather_demo: step 0 - focusing TC and selecting villagers ("
			              << villagers.size() << " villagers, " << sheep.size() << " sheep, "
			              << forage_or_trees.size() << " forage/trees)");
			if (camera) {
				camera->look_at_coord(anchor.to_scene3());
			}
			if (controller and not villagers.empty()) {
				std::vector<gamestate::entity_id_t> select_ids;
				for (size_t i = 0; i < std::min<size_t>(5, villagers.size()); ++i) {
					select_ids.push_back(villagers[i]);
				}
				controller->set_selected(std::move(select_ids));
			}
			loop.create_event("demo.wallace4_gather", target, state,
			                  time + time::time_t::from_double(1.5),
			                  {{"step", 1}});
		}
		else if (step == 1) {
			auto sheep_id = nearest_id(sheep, anchor);
			if (sheep_id and not villagers.empty()) {
				std::vector<gamestate::entity_id_t> sheep_workers;
				for (size_t i = 0; i < std::min<size_t>(5, villagers.size()); ++i) {
					sheep_workers.push_back(villagers[i]);
				}
				log::log(INFO << "wallace_mission4_gather_demo: step 1 - ordering "
				              << sheep_workers.size() << " villagers to gather sheep " << *sheep_id);
				loop.create_event("game.send_command", sim_ptr->get_commander(), state, time, {
					{"type", gamestate::component::command::command_t::GATHER},
					{"target_id", *sheep_id},
					{"entity_ids", sheep_workers},
					{"issuer", gamestate::player_id_t{0}},
				});
				if (camera) {
					if (auto sp = entity_pos(*sheep_id)) {
						camera->look_at_coord(sp->to_scene3());
					}
				}
			}
			loop.create_event("demo.wallace4_gather", target, state,
			                  time + time::time_t::from_double(5.0),
			                  {{"step", 2}});
		}
		else if (step == 2) {
			auto res_id = nearest_id(forage_or_trees, anchor);
			if (res_id and villagers.size() > 5) {
				std::vector<gamestate::entity_id_t> extra_workers;
				for (size_t i = 5; i < std::min<size_t>(7, villagers.size()); ++i) {
					extra_workers.push_back(villagers[i]);
				}
				log::log(INFO << "wallace_mission4_gather_demo: step 2 - ordering "
				              << extra_workers.size() << " villagers to gather resource " << *res_id);
				loop.create_event("game.send_command", sim_ptr->get_commander(), state, time, {
					{"type", gamestate::component::command::command_t::GATHER},
					{"target_id", *res_id},
					{"entity_ids", extra_workers},
					{"issuer", gamestate::player_id_t{0}},
				});
			}
			if (tc_id and res_id) {
				if (auto rp = entity_pos(*res_id)) {
					if (controller) {
						controller->set_selected({*tc_id});
					}
					log::log(INFO << "wallace_mission4_gather_demo: step 2 - setting TC rally point onto resource "
					              << *res_id);
					loop.create_event("game.send_command", sim_ptr->get_commander(), state, time, {
						{"type", gamestate::component::command::command_t::SET_RALLY},
						{"entity_ids", std::vector<gamestate::entity_id_t>{*tc_id}},
						{"target", *rp},
						{"target_id", *res_id},
						{"issuer", gamestate::player_id_t{0}},
					});
				}
			}
			loop.create_event("demo.wallace4_gather", target, state,
			                  time + time::time_t::from_double(3.0),
			                  {{"step", 3}});
		}
		else if (step == 3) {
			if (tc_id) {
				if (auto tc = gstate->get_game_entity(*tc_id)) {
					for (const auto &opt : tc->action_options) {
						if (opt.kind == gamestate::ActionKind::Train
						    and opt.subject.find("Villager") != std::string::npos) {
							log::log(INFO << "wallace_mission4_gather_demo: step 3 - training villager at TC ("
							              << opt.subject << ")");
							loop.create_event("game.economy_action", sim_ptr->get_commander(), state, time, {
								{"actor", *tc_id},
								{"option", opt.id},
								{"issuer", gamestate::player_id_t{0}},
							});
							break;
						}
					}
				}
			}
			loop.create_event("demo.wallace4_gather", target, state,
			                  time + time::time_t::from_double(4.0),
			                  {{"step", 4}});
		}
		else if (step == 4) {
			auto sheep_id = nearest_id(sheep, anchor);
			if (sheep_id) {
				if (camera) {
					if (auto sp = entity_pos(*sheep_id)) {
						camera->look_at_coord(sp->to_scene3());
					}
				}
			}
			if (controller and not villagers.empty()) {
				std::vector<gamestate::entity_id_t> select_ids;
				for (size_t i = 0; i < std::min<size_t>(5, villagers.size()); ++i) {
					select_ids.push_back(villagers[i]);
				}
				controller->set_selected(std::move(select_ids));
			}
			log::log(INFO << "wallace_mission4_gather_demo: step 4 - centered on sheep gatherers; window remains open for inspection");
		}
	}

private:
	std::weak_ptr<gamestate::GameSimulation> sim;
	std::weak_ptr<presenter::Presenter> pres;
};

} // namespace
} // namespace openage::presenter::tests

export namespace openage::presenter::tests {

void wallace_mission4_gather_demo(const util::Path &root) {
	const std::filesystem::path source_root{config::buildsystem_sourcefile_dir};
	const std::filesystem::path mission4_dir = source_root / "assets" / "converted" / "campaigns" / "cam1" / "1_Wallace_4";
	const std::filesystem::path active_dir = source_root / "assets" / "converted" / "ww_mvp" / "campaign" / "william_wallace";

	if (std::filesystem::is_directory(mission4_dir) and std::filesystem::is_directory(active_dir)) {
		for (const auto *filename : {
			     "mission_01.nyan",
			     "original_entities.nyan",
			     "original_terrain.nyan",
			     "scenario.json",
			     "trigger_graph.json",
		     }) {
			const auto src = mission4_dir / filename;
			const auto dst = active_dir / filename;
			if (std::filesystem::is_regular_file(src)) {
				std::filesystem::copy_file(src, dst, std::filesystem::copy_options::overwrite_existing);
			}
		}
	}

	renderer::window_settings win_settings;
	win_settings.width = 1280;
	win_settings.height = 720;
	win_settings.mode = renderer::window_mode::WINDOWED;

	engine::Engine engine{
		engine::Engine::mode::FULL,
		root,
		{"de2_base", "ww_mvp"},
		win_settings,
		true,
		"ww_mvp.campaign.william_wallace.mission_01.PlayerSetup",
		"ww_mvp.campaign.william_wallace.mission_01.Mission",
	};
	engine.initialize_runtime();

	auto sim = engine.get_simulation();
	auto pres = engine.get_presenter();
	auto loop = sim->get_event_loop();
	auto gstate = sim->get_game()->get_state();
	auto handler = std::make_shared<Wallace4GatherStepHandler>(sim, pres);
	loop->add_event_handler(handler);
	loop->create_event("demo.wallace4_gather",
	                   sim->get_commander(),
	                   gstate,
	                   time::time_t::from_double(0.5),
	                   {{"step", 0}});

	engine.loop();
}

} // namespace openage::presenter::tests
