// Copyright 2026 the openage authors. See copying.md for legal info.

#include "presenter/hud_qml_adapter.h"
#include "presenter/sound_controller.h"

#include "error/error.h"
#include "event/event_loop.h"
#include "gamestate/chat_console.h"
#include "gamestate/game.h"
#include "gamestate/game_state.h"
#include "gamestate/player.h"
#include "gamestate/save_load.h"
#include "gamestate/simulation.h"
#include "time/clock.h"
#include "time/time_loop.h"
#include "presenter/viewmodel/mission_view.h"
#include "presenter/viewmodel/selected_entity_view.h"
#include "presenter/viewmodel/selection_model.h"
#include "scenario/trigger/mission_state.h"
#include "scenario/trigger/trigger_runtime.h"

#include <algorithm>
#include <cmath>
#include <memory>
#include <QBuffer>
#include <QClipboard>
#include <QDir>
#include <QFileInfo>
#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <string>
#include <utility>

import openage.gamestate.commerce;
import openage.gamestate.island_map;


namespace openage::presenter {

namespace {

QString safe_slot_name(QString name) {
	for (auto &ch : name) {
		if (not ch.isLetterOrNumber() and ch != QLatin1Char('_') and ch != QLatin1Char('-')) {
			ch = QLatin1Char('_');
		}
	}
	return name;
}

QString available_slot(const QDir &dir, const QString &name, const QString &extension) {
	auto candidate = name;
	for (int suffix = 2; QFileInfo::exists(dir.filePath(candidate + extension)); ++suffix) {
		candidate = QStringLiteral("%1-%2").arg(name).arg(suffix);
	}
	return candidate;
}

} // namespace


HudQmlAdapter::HudQmlAdapter(QObject *parent) :
	QObject(parent) {}


HudQmlAdapter::~HudQmlAdapter() = default;


void HudQmlAdapter::attach(
	viewmodel::SelectionModel &model,
	openage::gamestate::GameSimulation &sim) {
	// Store the simulation as a non-owning shared_ptr with a
	// no-op deleter so the adapter can hand a shared_ptr to
	// SelectedEntityView's constructor (which requires a
	// shared_ptr<GameState>). The Simulation is owned by the
	// caller; the adapter must not outlive it.
	this->sim_ = std::shared_ptr<openage::gamestate::GameSimulation>(
		&sim, [](auto *) {});
	this->chat_console_ = std::make_unique<gamestate::ChatConsole>(sim, sim.replay_player());
	this->replay_viewer_ = sim.replay_player();
	this->refresh_match();

	model.subscribe_selection_changed(
		[this](openage::presenter::viewmodel::SelectionSnapshot new_snap,
		       openage::presenter::viewmodel::SelectionSnapshot /*old*/) {
			this->refresh_selection(new_snap.primary);
		});
	model.subscribe_health_changed(
		[this](openage::gamestate::entity_id_t id, qint64 new_hp) {
			QMetaObject::invokeMethod(this, [this, id, new_hp] {
				if (this->sel_id_ == static_cast<qint64>(id)) {
					this->sel_hp_cur_ = new_hp;
					this->sel_alive_ = new_hp > 0;
					emit this->health_changed();
				}
			});
		});
	if (const auto &runtime = sim.get_trigger_runtime()) {
		runtime->mission_state().set_objective_listener([this] {
			this->refresh_mission();
		});
		runtime->mission_state().set_defeat_listener([this](const std::string &) {
			this->refresh_mission();
		});
	}
	model.subscribe_mission_state_changed(
		[this](const std::string &) {
			this->refresh_mission();
		});

	this->refresh_selection(model.selected_entity_id());
	this->refresh_mission();
}


void HudQmlAdapter::refresh_selection(std::optional<gamestate::entity_id_t> entity_id) {
	Is_True(this->sim_ != nullptr, ("HudQmlAdapter::refresh_selection: sim_ is null"));
	std::optional<viewmodel::SelectedEntityView> view;
	if (entity_id) {
		const auto game = this->sim_->get_game();
		Is_True(game != nullptr and game->get_state() != nullptr,
		        ("HudQmlAdapter::refresh_selection: game or state is null"));
		view.emplace(game->get_state(), *entity_id);
	}
	// Snapshot reads happen on the simulation's notifying thread. Only the
	// adapter's Qt thread updates the properties that QML reads.
	QMetaObject::invokeMethod(this, [this, view = std::move(view)] {
		this->sel_id_ = view ? static_cast<qint64>(view->entity_id()) : -1;
		this->sel_name_ = view ? QString::fromStdString(view->scenario_object_id().value_or("")) : QString{};
		this->sel_owner_ = view ? view->owner_player_id() : -1;
		this->sel_alive_ = view && view->is_alive();
		this->sel_hp_cur_ = view ? view->hp_current().value_or(0) : 0;
		this->sel_hp_max_ = view ? view->hp_max().value_or(0) : 0;
		this->sel_atk_dmg_ = view ? view->attack_damage().value_or(0) : 0;
		this->sel_atk_rng_ = view ? view->attack_range().value_or(0.0) : 0.0;
		this->sel_atk_cd_ = view ? view->attack_cooldown().value_or(0.0) : 0.0;
		this->sel_atk_active_ = view && view->attack_is_active();
		emit this->selected_changed();
		emit this->health_changed();
	});
}


void HudQmlAdapter::set_minimap(QImage image) {
	if (image == this->minimap_image) {
		return;
	}
	this->minimap_image = std::move(image);
	QBuffer buffer;
	buffer.open(QIODevice::WriteOnly);
	this->minimap_image.save(&buffer, "PNG");
	this->minimap_url = QStringLiteral("data:image/png;base64,") + QString::fromLatin1(buffer.data().toBase64());
	emit this->map_changed();
}

void HudQmlAdapter::set_diplomacy(QVariantList players) {
	if (players != this->relations) {
		this->relations = std::move(players);
		if (this->relations.isEmpty()) {
			this->close_diplomacy();
		}
		emit this->diplomacy_changed();
	}
}

void HudQmlAdapter::toggleDiplomacy() {
	if (not this->close_diplomacy() and not this->relations.isEmpty()) {
		this->diplomacy_open_ = true;
		emit this->diplomacy_open_changed();
	}
}

bool HudQmlAdapter::close_diplomacy() {
	if (not this->diplomacy_open_) {
		return false;
	}
	this->diplomacy_open_ = false;
	emit this->diplomacy_open_changed();
	return true;
}

void HudQmlAdapter::set_commerce_selection(bool market_visible, int transport_count, int transport_capacity) {
	if (this->market_visible_ == market_visible
	    and this->transport_count_ == transport_count
	    and this->transport_capacity_ == transport_capacity) {
		return;
	}
	this->market_visible_ = market_visible;
	this->transport_count_ = transport_count;
	this->transport_capacity_ = transport_capacity;
	emit this->selection_details_changed();
}

void HudQmlAdapter::resignGame() {
	this->closeMenu();
	emit this->resign_requested();
}

void HudQmlAdapter::dismissDefeatBanner() {
	if (not this->defeat_dismissed_) {
		this->defeat_dismissed_ = true;
		emit this->mission_changed();
	}
}

void HudQmlAdapter::set_selection_details(QVariantList cards, QVariantList actions, int construction,
                                          bool can_stop, QVariantMap command_icons) {
	if (this->cards == cards and this->actions == actions and this->construction == construction
	    and this->stop_enabled == can_stop and this->command_images == command_icons) {
		return;
	}
	QVariantList previous_ids;
	QVariantList current_ids;
	for (const auto &card : this->cards) {
		previous_ids.append(card.toMap().value("id"));
	}
	for (const auto &card : cards) {
		current_ids.append(card.toMap().value("id"));
	}
	if (previous_ids != current_ids) {
		this->command_page_.clear();
	}
	this->cards = std::move(cards);
	this->command_images = std::move(command_icons);
	this->actions = std::move(actions);
	if (not this->command_page_.isEmpty()) {
		bool has_page = false;
		for (const auto &action : this->actions) {
			has_page = has_page or action.toMap().value("category").toString() == this->command_page_;
		}
		if (not has_page) {
			this->command_page_.clear();
		}
	}
	this->construction = construction;
	this->stop_enabled = can_stop;
	emit this->selection_details_changed();
}

QVariantList HudQmlAdapter::command_options() const {
	QVariantList result;
	QVariantMap groups;
	for (const auto &entry : this->actions) {
		const auto action = entry.toMap();
		if (not action.value("build").toBool()) {
			if (this->command_page_.isEmpty()) {
				result.append(action);
			}
			continue;
		}
		const auto category = action.value("category").toString();
		if (category.isEmpty()) {
			// Actions without a declared category remain accessible.
			if (this->command_page_.isEmpty()) {
				result.append(action);
			}
		}
		else if (this->command_page_ == category) {
			result.append(action);
		}
		else if (this->command_page_.isEmpty() and not groups.contains(category)) {
			groups.insert(category, QVariantMap{
				{"page", category}, {"name", category == "economic" ? tr("Economic buildings") : tr("Military buildings")},
				{"icon", action.value("icon")}, {"navigation", true},
			});
		}
	}
	if (this->command_page_.isEmpty()) {
		QVariantList navigation;
		for (const auto &category : {QStringLiteral("economic"), QStringLiteral("military")}) {
			if (groups.contains(category)) {
				navigation.append(groups.value(category));
			}
		}
		navigation.append(result);
		result = std::move(navigation);
	}
	else {
		result.append(QVariantMap{{"page", ""}, {"name", tr("Back")}, {"navigation", true}, {"back", true}});
	}
	return result;
}

bool HudQmlAdapter::activateCommand(int index) {
	const auto commands = this->command_options();
	if (index < 0 or index >= commands.size()) {
		return false;
	}
	const auto command = commands[index].toMap();
	if (command.value("back").toBool()) {
		return false;
	}
	if (command.value("navigation").toBool()) {
		this->command_page_ = command.value("page").toString();
		emit this->selection_details_changed();
	}
	else {
		this->requestAction(command.value("id").toString(), command.value("build").toBool());
	}
	return true;
}

bool HudQmlAdapter::backCommands() {
	if (this->command_page_.isEmpty()) {
		return false;
	}
	this->command_page_.clear();
	emit this->selection_details_changed();
	return true;
}

void HudQmlAdapter::set_production_queue(QVariantList queue) {
	if (this->prod_queue_ != queue) {
		this->prod_queue_ = std::move(queue);
		emit this->production_queue_changed();
	}
}

void HudQmlAdapter::set_action_status(QString status) {
	if (this->status != status) {
		this->status = std::move(status);
		emit this->action_status_changed();
	}
}

void HudQmlAdapter::show_toast(QString message) {
	if (message.isEmpty()) {
		return;
	}
	this->toast_message_ = std::move(message);
	++this->toast_seq_;
	emit this->toast_changed();
}

void HudQmlAdapter::toggleMapUnits() {
	this->show_units = not this->show_units;
	emit this->map_options_changed();
}

void HudQmlAdapter::toggleMapViewport() {
	this->show_viewport = not this->show_viewport;
	emit this->map_options_changed();
}

bool HudQmlAdapter::is_interactive(qreal x, qreal y, qreal width, qreal height) const {
	if (this->menu_open_) {
		return true;
	}
	const auto objective_top = width < this->economy_bar_width() + 316 ? this->economy_bar_height() + 20 : 12;
	const bool map_and_commands = y >= height - this->command_bar_height() and y < height;
	const bool economy_bar = x >= 12 and x < 12 + this->economy_bar_width()
	                      and x < width - 12 and y >= 12 and y < 12 + this->economy_bar_height();
	const bool diplomacy = this->diplomacy_open_ and this->diplomacy_bounds_.contains(x, y);
	const auto command_top = height - this->command_bar_height();
	const int commerce_height = (this->market_visible_ ? 110 : 0) + (this->transport_capacity_ > 0 ? 30 : 0);
	const bool commerce = commerce_height > 0 and not this->local_resigned_
	                   and x >= 8 and x < 258 and y >= command_top - commerce_height - 24 and y < command_top - 8;
	const bool defeat_banner_visible = (this->ms_defeat_ or this->local_resigned_)
	                                and not this->ms_victory_ and not this->defeat_dismissed_;
	const qreal defeat_x0 = (width - 380) * 0.5;
	const qreal defeat_y0 = (height - 185) * 0.5;
	const bool defeat_banner = defeat_banner_visible
	                        and x >= defeat_x0 and x < defeat_x0 + 380
	                        and y >= defeat_y0 and y < defeat_y0 + 185;
	const bool objectives = x >= width - 292 and x >= 12 and x < width - 12
	                     and y >= objective_top and y < objective_top + 110;
	const bool chat_box = this->chat_open_
	                   and x >= 12 and x < std::min<qreal>(540, width - 12)
	                   and y >= height - this->command_bar_height() - 220
	                   and y < height - this->command_bar_height();
	const bool menu_btn = x >= 12 + this->economy_bar_width() + 8 and x < 12 + this->economy_bar_width() + 104
	                   and y >= 12 and y < 12 + 32;
	const bool leaderboard = not this->ranking.isEmpty() and x >= width - 252 and x < width - 12
	                      and y >= height - this->command_bar_height() - 44 - 26 * this->ranking.size()
	                      and y < height - this->command_bar_height() - 12;
	return map_and_commands or economy_bar or diplomacy or commerce or objectives or chat_box or menu_btn or leaderboard or defeat_banner;
}

void HudQmlAdapter::openChat() {
	if (not this->chat_open_) {
		this->chat_open_ = true;
		emit this->chat_open_changed();
	}
}

void HudQmlAdapter::closeChat() {
	if (this->chat_open_) {
		this->chat_open_ = false;
		emit this->chat_open_changed();
	}
}

void HudQmlAdapter::pasteToChat() {
	if (const auto *clipboard = QGuiApplication::clipboard()) {
		const QString text = clipboard->text();
		if (not text.isEmpty()) {
			emit this->chat_paste_requested(text);
		}
	}
}

void HudQmlAdapter::submitChat(const QString &text) {
	if (not this->chat_console_) {
		this->closeChat();
		return;
	}
	const auto result = this->chat_console_->execute(text.toStdString(), this->sim_->replay_player());
	QVariantList next;
	const auto history = this->chat_console_->get_history();
	const size_t start = history.size() > 8 ? history.size() - 8 : 0;
	for (size_t i = start; i < history.size(); ++i) {
		const auto &entry = history[i];
		QString color = QStringLiteral("#e8edf2");
		if (entry.kind == gamestate::ChatEntryKind::CHEAT) {
			color = QStringLiteral("#ffd166");
		}
		else if (entry.kind == gamestate::ChatEntryKind::SYSTEM) {
			color = QStringLiteral("#7dd3fc");
		}
		else if (entry.kind == gamestate::ChatEntryKind::PYTHON) {
			color = QStringLiteral("#a7f3d0");
		}
		else if (entry.kind == gamestate::ChatEntryKind::ERROR) {
			color = QStringLiteral("#fca5a5");
		}
		QVariantMap row;
		row.insert(QStringLiteral("sender"), QString::fromStdString(entry.sender_name));
		row.insert(QStringLiteral("text"), QString::fromStdString(entry.text));
		row.insert(QStringLiteral("color"), color);
		next.push_back(std::move(row));
	}
	this->chat_messages_ = std::move(next);
	emit this->chat_messages_changed();
	if (this->sound_controller_) {
		bool ok = false;
		int taunt_num = text.trimmed().toInt(&ok);
		if (ok and taunt_num >= 1 and taunt_num <= 105) {
			this->sound_controller_->play_taunt(taunt_num);
		}
		else {
			this->sound_controller_->play_ui("ui.chat", 150);
		}
	}
	if (not result.response.empty()) {
		this->set_action_status(QString::fromStdString(result.response));
	}
	if (this->sim_ and this->sim_->get_game() and this->sim_->get_game()->get_state()) {
		this->refresh_economy(this->sim_->replay_player());
		this->refresh_mission();
	}
	this->closeChat();
}

bool HudQmlAdapter::fog_enabled() const {
	if (this->sim_ and this->sim_->get_game() and this->sim_->get_game()->get_state()) {
		return not this->sim_->get_game()->get_state()->is_no_fog_cheat();
	}
	return true;
}

bool HudQmlAdapter::has_objectives() const {
	return this->sim_ and this->sim_->get_trigger_runtime();
}

bool HudQmlAdapter::replay_playing() const {
	return this->sim_ and this->sim_->is_playing_replay();
}

bool HudQmlAdapter::replay_recording() const {
	return this->sim_ and this->sim_->records_replay();
}

qreal HudQmlAdapter::replay_duration() const {
	return this->sim_ ? this->sim_->replay_duration().value_or(time::TIME_ZERO).to_double() : 0;
}

void HudQmlAdapter::refresh_match() {
	if (not this->sim_ or not this->sim_->get_game()) {
		return;
	}
	const bool active = this->replay_playing();
	const bool mode_changed = this->replay_active_ != active;
	if (mode_changed and not active and this->replay_paused_) {
		if (not this->menu_open_) {
			this->sim_->get_time_loop()->get_clock()->set_speed(time::speed_t::from_double(this->game_speed_));
		}
		this->replay_paused_ = false;
	}
	QVariantList rows;
	QVariantList ai;
	QVariantMap performance;
	qreal at;
	{
		const auto loop = this->sim_->get_event_loop();
		const auto lock = loop->lock_for_checkpoint();
		const auto state = this->sim_->get_game()->get_state();
		at = loop->checkpoint_time().to_double();
		const auto stats = this->sim_->match_performance();
		performance = {
			{"batches", static_cast<qlonglong>(stats.batches)},
			{"total_us", static_cast<qlonglong>(stats.elapsed_us)},
			{"max_us", static_cast<qlonglong>(stats.peak_us)},
			{"cpu_samples", static_cast<qlonglong>(stats.cpu_samples)},
			{"cpu_total_us", static_cast<qlonglong>(stats.cpu_us)},
			{"cpu_max_us", static_cast<qlonglong>(stats.cpu_peak_us)},
		};
		for (const auto &score : state->player_scores()) {
			const auto p = state->get_player(score.player);
			const auto econ = state->player_economy(score.player);
			const auto &ledger = p->score_ledger;
			rows.append(QVariantMap{
				{"id", QVariant::fromValue<qulonglong>(score.player)},
				{"name", QString::fromStdString(score.name)},
				{"eliminated", score.eliminated},
				{"food", static_cast<qlonglong>(econ.food)},
				{"wood", static_cast<qlonglong>(econ.wood)},
				{"gold", static_cast<qlonglong>(econ.gold)},
				{"stone", static_cast<qlonglong>(econ.stone)},
				{"army", static_cast<qlonglong>(econ.military_units)},
				{"hp", static_cast<qlonglong>(econ.total_hp)},
				{"buildingValue", static_cast<qlonglong>(econ.building_value)},
				{"pop", static_cast<qlonglong>(econ.population)},
				{"popCap", static_cast<qlonglong>(econ.population_capacity)},
				{"techs", static_cast<qlonglong>(p->get_researched().size())},
				{"kills", static_cast<qlonglong>(ledger.units_killed)},
				{"deaths", static_cast<qlonglong>(ledger.units_lost)},
				{"killedHp", static_cast<qlonglong>(ledger.killed_hp)},
				{"score", static_cast<qlonglong>(score.total)},
			});
		}
		const auto report = QByteArray::fromStdString(this->sim_->ai_perf_report());
		ai = QJsonDocument::fromJson(report).object().value(QStringLiteral("players")).toArray().toVariantList();
	}
	std::ranges::sort(rows, {}, [](const QVariant &row) { return row.toMap().value("id").toULongLong(); });
	QVariantList seats;
	for (const auto &row : active ? rows : QVariantList{}) {
		const auto player = row.toMap();
		seats.append(QVariantMap{
			{"id", player.value("id")},
			{"name", player.value("name")},
			{"eliminated", player.value("eliminated")},
		});
	}
	const bool clock_changed = active and this->replay_time_ != at;
	this->replay_active_ = active;
	this->replay_time_ = at;
	if (rows != this->match_players_) {
		this->match_players_ = std::move(rows);
		emit this->match_players_changed();
	}
	if (seats != this->replay_seats_) {
		this->replay_seats_ = std::move(seats);
		emit this->replay_seats_changed();
	}
	if (ai != this->match_ai_) {
		this->match_ai_ = std::move(ai);
		emit this->match_ai_changed();
	}
	if (performance != this->match_performance_) {
		this->match_performance_ = std::move(performance);
		emit this->match_performance_changed();
	}
	if (mode_changed or clock_changed) {
		emit this->replay_changed();
	}
}

void HudQmlAdapter::viewReplayPlayer(qulonglong player) {
	if (this->replay_playing() and player != this->replay_viewer_
	    and std::ranges::any_of(this->replay_seats_, [=](const QVariant &row) {
		return row.toMap().value("id").toULongLong() == player;
	})) {
		this->replay_viewer_ = player;
		emit this->replay_view_requested(player);
		emit this->replay_changed();
	}
}

void HudQmlAdapter::toggleReplayPause() {
	if (this->replay_playing() and not this->menu_open_) {
		this->replay_paused_ = not this->replay_paused_;
		const auto speed = this->replay_paused_ ? 0.0 : this->game_speed_;
		this->sim_->get_time_loop()->get_clock()->set_speed(time::speed_t::from_double(speed));
		emit this->replay_changed();
	}
}

void HudQmlAdapter::takeOverReplay() {
	if (not this->replay_playing()) {
		return;
	}
	if (not this->sim_->request_replay_takeover(this->replay_viewer_)) {
		this->menu_status_ = tr("This seat is unavailable for takeover.");
		emit this->menu_status_changed();
		return;
	}
	if (this->replay_paused_) {
		this->replay_paused_ = false;
		if (not this->menu_open_) {
			this->sim_->get_time_loop()->get_clock()->set_speed(time::speed_t::from_double(this->game_speed_));
		}
		emit this->replay_changed();
	}
	this->closeMenu();
}

void HudQmlAdapter::saveReplay(const QString &slot) {
	if (this->replay_playing()) {
		this->saveGame(slot);
	}
}

void HudQmlAdapter::openMenu() {
	if (not this->menu_open_) {
		this->menu_open_ = true;
		this->menu_page_ = QStringLiteral("main");
		this->menu_status_.clear();
		if (this->sim_ and this->sim_->get_time_loop() and this->sim_->get_time_loop()->get_clock()) {
			auto clock = this->sim_->get_time_loop()->get_clock();
			const qreal cur = clock->get_speed().to_double();
			if (cur > 0.0) {
				this->pre_menu_speed_ = cur;
				this->game_speed_ = cur;
			}
			clock->set_speed(time::speed_t::from_double(0.0));
		}
		this->refreshSaves();
		emit this->menu_page_changed();
		emit this->menu_status_changed();
		emit this->settings_changed();
		emit this->menu_open_changed();
	}
}

void HudQmlAdapter::closeMenu() {
	if (this->menu_open_) {
		this->menu_open_ = false;
		if (this->sim_ and this->sim_->get_time_loop() and this->sim_->get_time_loop()->get_clock()) {
			this->sim_->get_time_loop()->get_clock()->set_speed(
				time::speed_t::from_double(this->replay_paused_ ? 0.0 : this->pre_menu_speed_));
		}
		emit this->menu_open_changed();
	}
}

void HudQmlAdapter::toggleMenu() {
	if (this->menu_open_) {
		this->closeMenu();
	}
	else {
		this->openMenu();
	}
}

void HudQmlAdapter::setMenuPage(const QString &page) {
	if (this->menu_page_ != page) {
		this->menu_page_ = page;
		this->menu_status_.clear();
		if (page == QLatin1String("saveload")) {
			this->refreshSaves();
		}
		emit this->menu_page_changed();
		emit this->menu_status_changed();
	}
}

void HudQmlAdapter::refreshSaves() {
	QVariantList list;
	for (const auto &slot : gamestate::GameSaveManager::list_saves(this->saves_dir_)) {
		list.append(QVariantMap{
			{QStringLiteral("name"), QString::fromStdString(slot.name)},
			{QStringLiteral("summary"), QString::fromStdString(slot.summary)},
		});
	}
	this->save_slots_ = std::move(list);
	emit this->save_slots_changed();
}

QString HudQmlAdapter::defaultSaveName() const {
	const auto game = this->sim_ ? this->sim_->get_game() : nullptr;
	if (not game) {
		return QStringLiteral("game");
	}
	auto scenario = QString::fromStdString(this->sim_->get_scenario_fqon());
	if (scenario.isEmpty()) {
		scenario = QStringLiteral("random-map");
	}
	else {
		auto parts = scenario.split(QLatin1Char('.'));
		if (parts.size() > 1 and parts.back() == QLatin1String("Mission")) {
			parts.removeLast();
		}
		scenario = parts.size() > 1
			? parts[parts.size() - 2] + QLatin1Char('-') + parts.back()
			: parts.back();
	}
	const auto loop = this->sim_->get_event_loop();
	const auto lock = loop->lock_for_checkpoint();
	const auto &players = game->get_state()->get_players();
	const auto seats = std::ranges::count_if(players, [](const auto &entry) { return not entry.second->is_gaia; });
	const auto seconds = static_cast<qint64>(game->get_state()->match_time(loop->checkpoint_time()).to_double());
	return QStringLiteral("%1-%2p-%3-%4-%5")
		.arg(safe_slot_name(scenario))
		.arg(seats)
		.arg(seconds / 3600, 2, 10, QLatin1Char('0'))
		.arg(seconds / 60 % 60, 2, 10, QLatin1Char('0'))
		.arg(seconds % 60, 2, 10, QLatin1Char('0'));
}

void HudQmlAdapter::saveGame(const QString &slotName) {
	if (not this->sim_) {
		return;
	}
	const auto dir = QDir{QString::fromStdString(this->saves_dir_)};
	const auto extension = QStringLiteral(".oasave");
	const auto name = slotName.trimmed();
	const auto clean = available_slot(dir, name.isEmpty() ? this->defaultSaveName() : safe_slot_name(name), extension);
	const auto path = dir.filePath(clean + extension).toStdString();
	std::string err;
	if (gamestate::GameSaveManager::save_to_file(*this->sim_, path, &err)) {
		this->menu_status_ = QStringLiteral("Saved: %1").arg(clean);
		this->refreshSaves();
	}
	else {
		this->menu_status_ = QStringLiteral("Save failed: %1").arg(QString::fromStdString(err));
	}
	emit this->menu_status_changed();
}

void HudQmlAdapter::exportReplay(const QString &slotName) {
	if (not this->replay_recording()) {
		return;
	}
	auto name = slotName.trimmed();
	const auto extension = QStringLiteral(".oareplay");
	if (name.endsWith(extension, Qt::CaseInsensitive)) {
		name.chop(extension.size());
	}
	const auto dir = QDir{QString::fromStdString(this->saves_dir_)};
	if (not QDir{}.mkpath(dir.absolutePath())) {
		this->menu_status_ = tr("Could not create the save directory.");
	}
	else {
		name = available_slot(dir, name.isEmpty() ? this->defaultSaveName() : safe_slot_name(name), extension);
		try {
			this->sim_->export_replay(dir.filePath(name + extension).toStdString());
			this->menu_status_ = tr("Replay saved: %1").arg(name + extension);
		}
		catch (const std::exception &ex) {
			this->menu_status_ = tr("Replay save failed: %1").arg(QString::fromUtf8(ex.what()));
		}
	}
	emit this->menu_status_changed();
}

void HudQmlAdapter::loadGame(const QString &slotName) {
	if (not this->sim_) {
		return;
	}
	if (this->replay_playing() or this->sim_->records_replay()) {
		this->menu_status_ = tr("Loading a save is unavailable during recording or playback.");
		emit this->menu_status_changed();
		return;
	}
	const auto clean = slotName.trimmed();
	if (clean.isEmpty()) {
		return;
	}
	const std::string path = this->saves_dir_ + "/" + clean.toStdString() + ".oasave";
	std::string err;
	if (gamestate::GameSaveManager::load_from_file(*this->sim_, path, &err)) {
		this->menu_status_ = QStringLiteral("Loaded: %1").arg(clean);
		this->defeat_dismissed_ = false;
		this->ms_defeat_ = false;
		this->ms_defeat_reason_.clear();
		this->discovery_player_.reset();
		this->refresh_economy(this->sim_->replay_player());
		this->refresh_mission();
		emit this->mission_changed();
		emit this->game_loaded();
		emit this->settings_changed();
		this->closeMenu();
	}
	else {
		this->menu_status_ = QStringLiteral("Load failed: %1").arg(QString::fromStdString(err));
	}
	emit this->menu_status_changed();
}

void HudQmlAdapter::setGameSpeed(qreal speed) {
	const qreal clamped = std::clamp(speed, 0.5, 4.0);
	this->game_speed_ = clamped;
	this->pre_menu_speed_ = clamped;
	if (not this->menu_open_ and not this->replay_paused_ and this->sim_ and this->sim_->get_time_loop() and this->sim_->get_time_loop()->get_clock()) {
		this->sim_->get_time_loop()->get_clock()->set_speed(time::speed_t::from_double(clamped));
	}
	emit this->settings_changed();
}

void HudQmlAdapter::toggleFogSetting() {
	if (this->sim_ and (this->replay_playing() or this->sim_->records_replay())) {
		return;
	}
	if (this->sim_ and this->sim_->get_game() and this->sim_->get_game()->get_state()) {
		auto state = this->sim_->get_game()->get_state();
		state->set_no_fog_cheat(not state->is_no_fog_cheat());
		const auto now = this->sim_->get_time_loop() ? this->sim_->get_time_loop()->get_clock()->get_time() : time::time_t{0};
		state->update_visibility(now);
		emit this->settings_changed();
	}
}

void HudQmlAdapter::set_sound_controller(const std::shared_ptr<SoundController> &sound_controller) {
	this->sound_controller_ = sound_controller;
	emit this->settings_changed();
}

bool HudQmlAdapter::audio_muted() const {
	return this->sound_controller_ ? this->sound_controller_->is_muted() : false;
}

qreal HudQmlAdapter::music_volume() const {
	return this->sound_controller_ ? static_cast<qreal>(this->sound_controller_->get_music_volume()) : 0.0;
}

qreal HudQmlAdapter::sfx_volume() const {
	return this->sound_controller_ ? static_cast<qreal>(this->sound_controller_->get_sfx_volume()) : 0.0;
}

QString HudQmlAdapter::voice_language() const {
	if (not this->sound_controller_) {
		return QStringLiteral("en");
	}
	return QString::fromStdString(this->sound_controller_->get_voice_language());
}

void HudQmlAdapter::toggleAudioMuted() {
	if (not this->sound_controller_) {
		return;
	}
	this->sound_controller_->set_muted(not this->sound_controller_->is_muted());
	if (not this->sound_controller_->is_muted()) {
		this->sound_controller_->play_ui("ui.button_ui", 50);
	}
	emit this->settings_changed();
}

void HudQmlAdapter::setMusicVolume(qreal volume) {
	if (not this->sound_controller_) {
		return;
	}
	this->sound_controller_->set_music_volume(static_cast<float>(std::clamp(volume, 0.0, 1.0)));
	this->sound_controller_->play_ui("ui.button_soft", 50);
	emit this->settings_changed();
}

void HudQmlAdapter::setSfxVolume(qreal volume) {
	if (not this->sound_controller_) {
		return;
	}
	this->sound_controller_->set_sfx_volume(static_cast<float>(std::clamp(volume, 0.0, 1.0)));
	this->sound_controller_->play_ui("ui.button_ui", 50);
	emit this->settings_changed();
}

void HudQmlAdapter::toggleVoiceLanguage() {
	if (not this->sound_controller_) {
		return;
	}
	const std::string next = (this->sound_controller_->get_voice_language() == "en") ? "zh" : "en";
	this->sound_controller_->set_voice_language(next);
	this->sound_controller_->play_taunt(1);
	emit this->settings_changed();
}

void HudQmlAdapter::nextMusicTrack() {
	if (not this->sound_controller_) {
		return;
	}
	this->sound_controller_->play_ui("ui.button_ui", 50);
	this->sound_controller_->next_music_track();
}

void HudQmlAdapter::set_idle_villagers(int count) {
	if (this->idle_villagers_ == count) {
		return;
	}
	this->idle_villagers_ = count;
	emit this->idle_villagers_changed();
}

void HudQmlAdapter::refresh_economy(gamestate::player_id_t player) {
	const auto state = this->sim_->get_game()->get_state();
	const auto map = state->get_map();
	const bool fog_enabled = state->is_fog_enabled();
	const auto vision = fog_enabled ? state->visibility(player) : nullptr;
	const auto explored = vision ? vision->explored_tiles
	                     : (map and not fog_enabled ? map->get_size()[0] * map->get_size()[1] : size_t{0});
	if (this->discovery_map_.lock() != map or this->discovery_player_ != player
	    or this->discovery_explored_tiles_ != explored) {
		this->discovery_map_ = map;
		this->discovery_player_ = player;
		this->discovery_explored_tiles_ = explored;
		int count = 0;
		if (map and (vision or not fog_enabled)) {
			const auto topology = gamestate::island_map::IslandMap::for_map(*map);
			const auto islands = topology->detect_islands_for_player(vision.get());
			count = std::ranges::count_if(islands, &gamestate::island_map::IslandDiscovery::discovered);
		}
		if (count != this->discovered_island_count_) {
			this->discovered_island_count_ = count;
			emit this->island_discovery_changed();
		}
	}
	QVariantList rows;
	for (const auto &score : state->player_scores()) {
		rows.push_back(QVariantMap{
			{"player", static_cast<qulonglong>(score.player)},
			{"name", QString::fromStdString(score.name)},
			{"score", static_cast<qlonglong>(score.total)},
			{"eliminated", score.eliminated},
			{"details", tr("Military: %1\nResources and surviving assets: %2\nTechnology and exploration: %3")
			                .arg(score.military).arg(score.economy).arg(score.technology)},
		});
	}
	if (rows != this->ranking) {
		this->ranking = std::move(rows);
		emit this->leaderboard_changed();
	}
	const auto snapshot = state->player_economy(player);
	const auto sim_now = (this->sim_ and this->sim_->get_time_loop() and this->sim_->get_time_loop()->get_clock())
	                       ? this->sim_->get_time_loop()->get_clock()->get_time()
	                       : time::time_t{0};
	bool res_changed = false;
	const bool next_resigned = state->get_players().contains(player) and state->get_player(player)->is_resigned();
	if (next_resigned != this->local_resigned_) {
		this->local_resigned_ = next_resigned;
		res_changed = true;
	}
	const bool next_has_market = gamestate::commerce::player_has_completed_market(*state, player, sim_now);
	if (next_has_market != this->has_market_) {
		this->has_market_ = next_has_market;
		res_changed = true;
	}
	if (state->get_players().contains(player)) {
		const auto &p = *state->get_player(player);
		const auto &researched = p.get_researched();
		auto has_age = [&](const std::string_view suffix) {
			return std::ranges::any_of(researched, [&](const nyan::fqon_t &tech) {
				return tech.ends_with(suffix);
			});
		};
		const QString next_age = has_age(".ImperialAge") ? tr("Imperial Age")
		                       : has_age(".CastleAge")   ? tr("Castle Age")
		                       : has_age(".FeudalAge")   ? tr("Feudal Age")
		                                                 : tr("Dark Age");
		if (next_age != this->current_age_) {
			this->current_age_ = next_age;
			res_changed = true;
		}
		const auto market = state->get_market_state();
		const int fee_pct = static_cast<int>(std::llround(gamestate::commerce::market_fee_rate(market, p) * 100.0));
		const int tax_pct = static_cast<int>(std::llround(gamestate::commerce::tribute_tax_rate(p) * 100.0));
		const qint64 bf = gamestate::commerce::quote_market_buy(market, p, gamestate::MarketCommodity::Food, 1).gold_amount;
		const qint64 sf = gamestate::commerce::quote_market_sell(market, p, gamestate::MarketCommodity::Food, 1).gold_amount;
		const qint64 bw = gamestate::commerce::quote_market_buy(market, p, gamestate::MarketCommodity::Wood, 1).gold_amount;
		const qint64 sw = gamestate::commerce::quote_market_sell(market, p, gamestate::MarketCommodity::Wood, 1).gold_amount;
		const qint64 bs = gamestate::commerce::quote_market_buy(market, p, gamestate::MarketCommodity::Stone, 1).gold_amount;
		const qint64 ss = gamestate::commerce::quote_market_sell(market, p, gamestate::MarketCommodity::Stone, 1).gold_amount;
		if (fee_pct != this->market_fee_pct_ or tax_pct != this->tribute_tax_pct_
		    or bf != this->mk_buy_food_ or sf != this->mk_sell_food_
		    or bw != this->mk_buy_wood_ or sw != this->mk_sell_wood_
		    or bs != this->mk_buy_stone_ or ss != this->mk_sell_stone_) {
			this->market_fee_pct_ = fee_pct;
			this->tribute_tax_pct_ = tax_pct;
			this->mk_buy_food_ = bf;
			this->mk_sell_food_ = sf;
			this->mk_buy_wood_ = bw;
			this->mk_sell_wood_ = sw;
			this->mk_buy_stone_ = bs;
			this->mk_sell_stone_ = ss;
			res_changed = true;
		}
	}
	if (snapshot != this->economy or res_changed) {
		this->economy = snapshot;
		emit this->economy_changed();
	}
}

void HudQmlAdapter::refresh_mission() {
	const auto &runtime = this->sim_->get_trigger_runtime();
	if (not runtime) {
		// No objectives or victory state exist outside a scenario.
		return;
	}
	viewmodel::MissionView view{runtime->mission_state()};
	QString resources;
	QString route;
	for (const auto &objective : view.objectives()) {
		if (objective.id == "mission_01.march") {
			route = objective.state == "COMPLETED"
			        ? tr("Destroy the outpost, then lead the scout along the road to the village.")
			        : tr("Lead the scout to the first bend in the road.");
		}
		if (objective.id == "mission_02.stockpile") {
			const auto game = this->sim_->get_game();
			Is_True(game != nullptr and game->get_state() != nullptr,
			        ("HudQmlAdapter::refresh_mission: game or state is null"));
			const auto player = game->get_state()->get_player(0);
			Is_True(player != nullptr, ("HudQmlAdapter::refresh_mission: player 0 is null"));
			resources = tr("Food %1/50   Wood %2/50   Gold %3/50")
			                .arg(player->get_resource("de2_base.data.util.resource.types.Food"))
			                .arg(player->get_resource("de2_base.data.util.resource.types.Wood"))
			                .arg(player->get_resource("de2_base.data.util.resource.types.Gold"));
			break;
		}
	}
	const auto &instruction = runtime->mission_state().instruction();
	if (not instruction.empty()) {
		route = QString::fromStdString(instruction);
	}
	QMetaObject::invokeMethod(this, [this, view = std::move(view), resources, route] {
		this->ms_route_ = route;
		this->ms_stockpile_ = resources;
		this->ms_lifecycle_ = QString::fromStdString(view.lifecycle());
		this->ms_victory_ = view.is_victory();
		this->ms_reason_ = QString::fromStdString(view.victory_reason());
		this->ms_defeat_ = view.is_defeat();
		this->ms_defeat_reason_ = QString::fromStdString(view.defeat_reason());
		this->ms_defeat_state_ = QStringLiteral("INACTIVE");
		for (const auto &objective : view.objectives()) {
			if (objective.id == "mission_01.defeat_enemy") {
				this->ms_defeat_state_ = QString::fromStdString(objective.state);
				break;
			}
		}
		emit this->mission_changed();
	});
}


} // namespace openage::presenter
