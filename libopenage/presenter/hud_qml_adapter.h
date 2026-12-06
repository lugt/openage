// Copyright 2026 the openage authors. See copying.md for legal info.
//
// P4.4A: HudQmlAdapter -- the QObject bridge between the Qt-free
// ViewModel layer (SelectedEntityView / MissionView /
// SelectionModel) and the QML HUD. The ViewModel never touches
// Qt; the adapter mirrors the model's snapshot into Q_PROPERTYs
// and emits change signals so the QML re-reads. This keeps the
// C++ viewmodel testable headlessly (demo 22/23) while the GUI
// binds to standard Qt properties.

#pragma once

#include <QObject>
#include <QRectF>
#include <QString>
#include <QStringList>
#include <QVariantList>
#include <QVariantMap>
#include <QImage>
#include <cstdint>
#include <memory>
#include <optional>

#include "gamestate/types.h"
#include "presenter/viewmodel/selection_model.h"


namespace openage::gamestate {
class ChatConsole;
class GameSimulation;
class Map;
}


namespace openage::presenter {

class SoundController;


class HudQmlAdapter : public QObject {
	Q_OBJECT

	Q_PROPERTY(qint64 selectedEntityId READ selected_entity_id
		NOTIFY selected_changed)
	Q_PROPERTY(QString selectedName READ selected_name
		NOTIFY selected_changed)
	Q_PROPERTY(qint64 selectedOwnerPlayerId READ selected_owner_player_id
		NOTIFY selected_changed)
	Q_PROPERTY(bool selectedIsAlive READ selected_is_alive
		NOTIFY health_changed)

	Q_PROPERTY(qint64 selectedHpCurrent READ selected_hp_current
		NOTIFY health_changed)
	Q_PROPERTY(qint64 selectedHpMax READ selected_hp_max
		NOTIFY health_changed)

	Q_PROPERTY(qint64 selectedAttackDamage READ selected_attack_damage
		NOTIFY selected_changed)
	Q_PROPERTY(qreal selectedAttackRange READ selected_attack_range
		NOTIFY selected_changed)
	Q_PROPERTY(qreal selectedAttackCooldown READ selected_attack_cooldown
		NOTIFY selected_changed)
	Q_PROPERTY(bool selectedAttackIsActive READ selected_attack_is_active
		NOTIFY selected_changed)

	Q_PROPERTY(QString missionLifecycle READ mission_lifecycle
		NOTIFY mission_changed)
	Q_PROPERTY(bool missionIsVictory READ mission_is_victory
		NOTIFY mission_changed)
	Q_PROPERTY(QString missionVictoryReason READ mission_victory_reason
		NOTIFY mission_changed)
	Q_PROPERTY(bool missionIsDefeat READ mission_is_defeat
		NOTIFY mission_changed)
	Q_PROPERTY(QString missionDefeatReason READ mission_defeat_reason
		NOTIFY mission_changed)
	Q_PROPERTY(int discoveredIslands READ discovered_islands NOTIFY island_discovery_changed)
	Q_PROPERTY(bool localPlayerResigned READ local_player_resigned
		NOTIFY economy_changed)
	Q_PROPERTY(bool defeatBannerDismissed READ defeat_banner_dismissed
		NOTIFY mission_changed)
	Q_PROPERTY(bool hasCompletedMarket READ has_completed_market
		NOTIFY economy_changed)
	Q_PROPERTY(int marketFeePercent READ market_fee_percent
		NOTIFY economy_changed)
	Q_PROPERTY(int tributeTaxPercent READ tribute_tax_percent
		NOTIFY economy_changed)
	Q_PROPERTY(qint64 marketBuyFood READ market_buy_food NOTIFY economy_changed)
	Q_PROPERTY(qint64 marketSellFood READ market_sell_food NOTIFY economy_changed)
	Q_PROPERTY(qint64 marketBuyWood READ market_buy_wood NOTIFY economy_changed)
	Q_PROPERTY(qint64 marketSellWood READ market_sell_wood NOTIFY economy_changed)
	Q_PROPERTY(qint64 marketBuyStone READ market_buy_stone NOTIFY economy_changed)
	Q_PROPERTY(qint64 marketSellStone READ market_sell_stone NOTIFY economy_changed)
	Q_PROPERTY(bool selectedMarketVisible READ selected_market_visible NOTIFY selection_details_changed)
	Q_PROPERTY(int selectedTransportCount READ selected_transport_count NOTIFY selection_details_changed)
	Q_PROPERTY(int selectedTransportCapacity READ selected_transport_capacity NOTIFY selection_details_changed)
	Q_PROPERTY(bool canUnloadTransport READ can_unload_transport NOTIFY selection_details_changed)
	Q_PROPERTY(QVariantList selectionCards READ selection_cards NOTIFY selection_details_changed)
	Q_PROPERTY(QVariantList actionOptions READ action_options NOTIFY selection_details_changed)
	Q_PROPERTY(QVariantList commandOptions READ command_options NOTIFY selection_details_changed)
	Q_PROPERTY(QString commandPage READ command_page NOTIFY selection_details_changed)
	Q_PROPERTY(QVariantMap commandIcons READ command_icons NOTIFY selection_details_changed)
	Q_PROPERTY(QVariantList productionQueue READ production_queue NOTIFY production_queue_changed)
	Q_PROPERTY(QString actionStatus READ action_status NOTIFY action_status_changed)
	Q_PROPERTY(QString toastMessage READ toast_message NOTIFY toast_changed)
	Q_PROPERTY(quint64 toastSeq READ toast_seq NOTIFY toast_changed)
	Q_PROPERTY(int constructionProgress READ construction_progress NOTIFY selection_details_changed)
	Q_PROPERTY(bool canStop READ can_stop NOTIFY selection_details_changed)
	Q_PROPERTY(int commandBarHeight READ command_bar_height CONSTANT)
	Q_PROPERTY(int economyBarWidth READ economy_bar_width CONSTANT)
	Q_PROPERTY(int economyBarHeight READ economy_bar_height CONSTANT)
	Q_PROPERTY(QVariantList leaderboard READ leaderboard NOTIFY leaderboard_changed)
	Q_PROPERTY(qint64 wood READ wood NOTIFY economy_changed)
	Q_PROPERTY(qint64 food READ food NOTIFY economy_changed)
	Q_PROPERTY(qint64 gold READ gold NOTIFY economy_changed)
	Q_PROPERTY(qint64 stone READ stone NOTIFY economy_changed)
	Q_PROPERTY(qint64 population READ population NOTIFY economy_changed)
	Q_PROPERTY(qint64 populationCapacity READ population_capacity NOTIFY economy_changed)
	Q_PROPERTY(QString currentAge READ current_age NOTIFY economy_changed)
	Q_PROPERTY(int idleVillagers READ idle_villagers NOTIFY idle_villagers_changed)
	Q_PROPERTY(bool mapUnits READ map_units NOTIFY map_options_changed)
	Q_PROPERTY(bool mapViewport READ map_viewport NOTIFY map_options_changed)
	Q_PROPERTY(QString minimap READ minimap NOTIFY map_changed)
	Q_PROPERTY(QVariantList diplomacy READ diplomacy NOTIFY diplomacy_changed)
	Q_PROPERTY(bool diplomacyOpen READ diplomacy_open NOTIFY diplomacy_open_changed)
	Q_PROPERTY(QString missionRoute READ mission_route NOTIFY mission_changed)
	Q_PROPERTY(QString missionStockpile READ mission_stockpile NOTIFY mission_changed)
	Q_PROPERTY(QString missionDefeatEnemyState READ mission_defeat_enemy_state
		NOTIFY mission_changed)
	Q_PROPERTY(bool chatOpen READ chat_open NOTIFY chat_open_changed)
	Q_PROPERTY(QVariantList chatMessages READ chat_messages NOTIFY chat_messages_changed)
	Q_PROPERTY(bool menuOpen READ menu_open NOTIFY menu_open_changed)
	Q_PROPERTY(bool hasObjectives READ has_objectives CONSTANT)
	Q_PROPERTY(bool replayPlaying READ replay_playing NOTIFY replay_changed)
	Q_PROPERTY(QVariantList matchPlayers READ match_players NOTIFY match_players_changed)
	Q_PROPERTY(QVariantList replaySeats READ replay_seats NOTIFY replay_seats_changed)
	Q_PROPERTY(QVariantList matchAi READ match_ai NOTIFY match_ai_changed)
	Q_PROPERTY(QVariantMap matchPerformance READ match_performance NOTIFY match_performance_changed)
	Q_PROPERTY(qulonglong replayViewer READ replay_viewer NOTIFY replay_changed)
	Q_PROPERTY(qreal replayTime READ replay_time NOTIFY replay_changed)
	Q_PROPERTY(qreal replayDuration READ replay_duration NOTIFY replay_changed)
	Q_PROPERTY(bool replayPaused READ replay_paused NOTIFY replay_changed)
	Q_PROPERTY(QString menuPage READ menu_page NOTIFY menu_page_changed)
	Q_PROPERTY(QString menuStatus READ menu_status NOTIFY menu_status_changed)
	Q_PROPERTY(bool replayRecording READ replay_recording CONSTANT)
	Q_PROPERTY(QVariantList saveSlots READ save_slots NOTIFY save_slots_changed)
	Q_PROPERTY(qreal gameSpeed READ game_speed NOTIFY settings_changed)
	Q_PROPERTY(bool fogEnabled READ fog_enabled NOTIFY settings_changed)
	Q_PROPERTY(bool audioMuted READ audio_muted NOTIFY settings_changed)
	Q_PROPERTY(qreal musicVolume READ music_volume NOTIFY settings_changed)
	Q_PROPERTY(qreal sfxVolume READ sfx_volume NOTIFY settings_changed)
	Q_PROPERTY(QString voiceLanguage READ voice_language NOTIFY settings_changed)

public:
	explicit HudQmlAdapter(QObject *parent = nullptr);
	~HudQmlAdapter() override;

	/**
	 * Subscribe to a SelectionModel and hold a reference to the
	 * simulation so the adapter can rebuild SelectedEntityView /
	 * MissionView snapshots on every event.
	 *
	 * Lifetime: the SelectionModel and GameSimulation must
	 * outlive this adapter (the adapter's event callbacks are
	 * stored in the model; the model fires them at any time).
	 * The presenter owns all three with the same lifetime.
	 */
	void attach(
		viewmodel::SelectionModel &model,
		openage::gamestate::GameSimulation &sim);

	qint64 selected_entity_id() const { return this->sel_id_; }
	QString selected_name() const { return this->sel_name_; }
	qint64 selected_owner_player_id() const { return this->sel_owner_; }
	bool selected_is_alive() const { return this->sel_alive_; }
	qint64 selected_hp_current() const { return this->sel_hp_cur_; }
	qint64 selected_hp_max() const { return this->sel_hp_max_; }
	qint64 selected_attack_damage() const { return this->sel_atk_dmg_; }
	qreal selected_attack_range() const { return this->sel_atk_rng_; }
	qreal selected_attack_cooldown() const { return this->sel_atk_cd_; }
	bool selected_attack_is_active() const { return this->sel_atk_active_; }
	QString mission_lifecycle() const { return this->ms_lifecycle_; }
	bool mission_is_victory() const { return this->ms_victory_; }
	QString mission_victory_reason() const { return this->ms_reason_; }
	bool mission_is_defeat() const { return this->ms_defeat_; }
	QString mission_defeat_reason() const { return this->ms_defeat_reason_; }
	int discovered_islands() const { return this->discovered_island_count_; }
	bool local_player_resigned() const { return this->local_resigned_; }
	bool defeat_banner_dismissed() const { return this->defeat_dismissed_; }
	bool has_completed_market() const { return this->has_market_; }
	int market_fee_percent() const { return this->market_fee_pct_; }
	int tribute_tax_percent() const { return this->tribute_tax_pct_; }
	qint64 market_buy_food() const { return this->mk_buy_food_; }
	qint64 market_sell_food() const { return this->mk_sell_food_; }
	qint64 market_buy_wood() const { return this->mk_buy_wood_; }
	qint64 market_sell_wood() const { return this->mk_sell_wood_; }
	qint64 market_buy_stone() const { return this->mk_buy_stone_; }
	qint64 market_sell_stone() const { return this->mk_sell_stone_; }
	bool selected_market_visible() const { return this->market_visible_; }
	int selected_transport_count() const { return this->transport_count_; }
	int selected_transport_capacity() const { return this->transport_capacity_; }
	bool can_unload_transport() const { return this->transport_count_ > 0; }
	void set_commerce_selection(bool market_visible, int transport_count, int transport_capacity);
	QVariantList selection_cards() const { return this->cards; }
	QVariantMap command_icons() const { return this->command_images; }
	QVariantList action_options() const { return this->actions; }
	/** Commands on the current villager build page, including navigation. */
	QVariantList command_options() const;
	QString command_page() const { return this->command_page_; }
	Q_INVOKABLE bool activateCommand(int index);
	Q_INVOKABLE bool backCommands();
	QVariantList production_queue() const { return this->prod_queue_; }
	void set_production_queue(QVariantList queue);
	Q_INVOKABLE void cancelQueueItem(int index) { emit cancel_queue_requested(index); }
	QString action_status() const { return this->status; }
	void set_action_status(QString status);
	QString toast_message() const { return this->toast_message_; }
	quint64 toast_seq() const { return this->toast_seq_; }
	void show_toast(QString message);
	Q_INVOKABLE void requestAction(const QString &option, bool build) { emit action_requested(option, build); }
	int construction_progress() const { return this->construction; }
	bool can_stop() const { return this->stop_enabled; }
	int command_bar_height() const { return 146; }
	int economy_bar_width() const { return 430; }
	int economy_bar_height() const { return 42; }
	QVariantList leaderboard() const { return this->ranking; }
	qint64 wood() const { return this->economy.wood; }
	qint64 food() const { return this->economy.food; }
	qint64 gold() const { return this->economy.gold; }
	qint64 stone() const { return this->economy.stone; }
	qint64 population() const { return this->economy.population; }
	qint64 population_capacity() const { return this->economy.population_capacity; }
	QString current_age() const { return this->current_age_; }
	int idle_villagers() const { return this->idle_villagers_; }
	void set_idle_villagers(int count);
	Q_INVOKABLE void jumpIdleVillager() { emit idle_villager_requested(); }
	void refresh_economy(gamestate::player_id_t player);
	bool map_units() const { return this->show_units; }
	bool map_viewport() const { return this->show_viewport; }
	void set_selection_details(QVariantList cards, QVariantList actions, int construction, bool can_stop,
	                           QVariantMap command_icons);
	Q_INVOKABLE void selectCard(int index) { emit card_requested(index); }
	Q_INVOKABLE void stopSelected() { emit stop_requested(); }
	Q_INVOKABLE void clearSelection() { emit clear_requested(); }
	Q_INVOKABLE void toggleMapUnits();
	Q_INVOKABLE void toggleMapViewport();
	QString minimap() const { return this->minimap_url; }
	QVariantList diplomacy() const { return this->relations; }
	void set_minimap(QImage image);
	void set_diplomacy(QVariantList players);
	bool diplomacy_open() const { return this->diplomacy_open_; }
	Q_INVOKABLE void toggleDiplomacy();
	bool close_diplomacy();
	Q_INVOKABLE void setDiplomacyBounds(const QRectF &bounds) { this->diplomacy_bounds_ = bounds; }
	Q_INVOKABLE void moveCamera(qreal x, qreal y) { emit camera_requested(x, y); }
	Q_INVOKABLE void changeDiplomacy(int player, int stance) { emit diplomacy_requested(player, stance); }
	Q_INVOKABLE void marketExchange(const QString &commodity, bool buy, int lots = 1) {
		emit market_exchange_requested(commodity, buy, lots);
	}
	Q_INVOKABLE void sendTribute(int targetPlayer, const QString &resource, qint64 amount) {
		emit tribute_requested(targetPlayer, resource, amount);
	}
	Q_INVOKABLE void requestUnloadTransport() { emit unload_transport_requested(); }
	Q_INVOKABLE void resignGame();
	Q_INVOKABLE void dismissDefeatBanner();
	bool is_interactive(qreal x, qreal y, qreal width, qreal height) const;
	QString mission_route() const { return this->ms_route_; }
	QString mission_stockpile() const { return this->ms_stockpile_; }
	QString mission_defeat_enemy_state() const { return this->ms_defeat_state_; }
	bool chat_open() const { return this->chat_open_; }
	QVariantList chat_messages() const { return this->chat_messages_; }
	Q_INVOKABLE void openChat();
	Q_INVOKABLE void closeChat();
	Q_INVOKABLE void submitChat(const QString &text);
	Q_INVOKABLE void pasteToChat();
	bool has_objectives() const;
	bool replay_playing() const;
	bool replay_recording() const;
	QVariantList match_players() const { return this->match_players_; }
	QVariantList replay_seats() const { return this->replay_seats_; }
	QVariantList match_ai() const { return this->match_ai_; }
	QVariantMap match_performance() const { return this->match_performance_; }
	qulonglong replay_viewer() const { return this->replay_viewer_; }
	qreal replay_time() const { return this->replay_time_; }
	qreal replay_duration() const;
	bool replay_paused() const { return this->replay_paused_; }
	void refresh_match();
	Q_INVOKABLE void viewReplayPlayer(qulonglong player);
	Q_INVOKABLE void toggleReplayPause();
	bool menu_open() const { return this->menu_open_; }
	QString menu_page() const { return this->menu_page_; }
	QString menu_status() const { return this->menu_status_; }
	QVariantList save_slots() const { return this->save_slots_; }
	qreal game_speed() const { return this->game_speed_; }
	bool fog_enabled() const;
	bool audio_muted() const;
	qreal music_volume() const;
	qreal sfx_volume() const;
	QString voice_language() const;
	void set_sound_controller(const std::shared_ptr<SoundController> &sound_controller);
	void set_saves_dir(std::string dir) { this->saves_dir_ = std::move(dir); }
	Q_INVOKABLE void openMenu();
	Q_INVOKABLE void closeMenu();
	Q_INVOKABLE void takeOverReplay();
	Q_INVOKABLE void saveReplay(const QString &slot);
	Q_INVOKABLE void toggleMenu();
	Q_INVOKABLE void setMenuPage(const QString &page);
	Q_INVOKABLE void refreshSaves();
	Q_INVOKABLE QString defaultSaveName() const;
	Q_INVOKABLE void saveGame(const QString &slotName);
	Q_INVOKABLE void exportReplay(const QString &slotName);
	Q_INVOKABLE void loadGame(const QString &slotName);
	Q_INVOKABLE void setGameSpeed(qreal speed);
	Q_INVOKABLE void toggleFogSetting();
	Q_INVOKABLE void toggleAudioMuted();
	Q_INVOKABLE void setMusicVolume(qreal volume);
	Q_INVOKABLE void setSfxVolume(qreal volume);
	Q_INVOKABLE void toggleVoiceLanguage();
	Q_INVOKABLE void nextMusicTrack();
	Q_INVOKABLE void quitGame() { emit quit_requested(); }

signals:
	void replay_changed();
	void match_players_changed();
	void replay_seats_changed();
	void match_ai_changed();
	void match_performance_changed();
	void replay_view_requested(qulonglong player);
	void selection_details_changed();
	void production_queue_changed();
	void cancel_queue_requested(int index);
	void action_status_changed();
	void toast_changed();
	void action_requested(const QString &option, bool build);
	void map_options_changed();
	void card_requested(int index);
	void stop_requested();
	void clear_requested();
	void map_changed();
	void diplomacy_changed();
	void diplomacy_open_changed();
	void camera_requested(qreal x, qreal y);
	void diplomacy_requested(int player, int stance);
	void island_discovery_changed();
	void market_exchange_requested(const QString &commodity, bool buy, int lots);
	void tribute_requested(int targetPlayer, const QString &resource, qint64 amount);
	void unload_transport_requested();
	void resign_requested();
	void selected_changed();
	void health_changed();
	void mission_changed();
	void economy_changed();
	void idle_villagers_changed();
	void idle_villager_requested();
	void leaderboard_changed();
	void chat_open_changed();
	void chat_messages_changed();
	void chat_paste_requested(const QString &text);
	void menu_open_changed();
	void menu_page_changed();
	void menu_status_changed();
	void save_slots_changed();
	void settings_changed();
	void game_loaded();
	void quit_requested();

private:
	void refresh_selection(std::optional<gamestate::entity_id_t> entity_id);
	void refresh_mission();

	qint64 sel_id_{-1};
	QString sel_name_;
	qint64 sel_owner_{-1};
	bool sel_alive_{false};
	qint64 sel_hp_cur_{0};
	qint64 sel_hp_max_{0};
	qint64 sel_atk_dmg_{0};
	qreal sel_atk_rng_{0.0};
	qreal sel_atk_cd_{0.0};
	bool sel_atk_active_{false};
	QString ms_lifecycle_{"RUNNING"};
	bool ms_victory_{false};
	QString ms_reason_;
	bool ms_defeat_{false};
	QString ms_defeat_reason_;
	std::weak_ptr<gamestate::Map> discovery_map_;
	std::optional<gamestate::player_id_t> discovery_player_;
	size_t discovery_explored_tiles_{0};
	int discovered_island_count_{0};
	bool local_resigned_{false};
	bool defeat_dismissed_{false};
	bool has_market_{false};
	int market_fee_pct_{30};
	int tribute_tax_pct_{30};
	qint64 mk_buy_food_{130};
	qint64 mk_sell_food_{70};
	qint64 mk_buy_wood_{130};
	qint64 mk_sell_wood_{70};
	qint64 mk_buy_stone_{169};
	qint64 mk_sell_stone_{91};
	bool market_visible_{false};
	int transport_count_{0};
	int transport_capacity_{0};
	QString minimap_url;
	QImage minimap_image;
	QVariantList relations;
	bool diplomacy_open_{false};
	QRectF diplomacy_bounds_;
	QVariantList cards;
	QVariantMap command_images;
	QVariantList actions;
	QString command_page_;
	QVariantList prod_queue_;
	QString status;
	QString toast_message_;
	quint64 toast_seq_{0};
	int construction = -1;
	bool stop_enabled = false;
	bool show_units = true;
	bool show_viewport = true;
	QString ms_route_;
	QString ms_stockpile_;
	QString ms_defeat_state_{"INACTIVE"};
	gamestate::PlayerEconomy economy;
	QString current_age_{tr("Dark Age")};
	int idle_villagers_{0};
	QVariantList ranking;
	bool chat_open_{false};
	QVariantList chat_messages_;
	QVariantList match_players_;
	QVariantList replay_seats_;
	QVariantList match_ai_;
	QVariantMap match_performance_;
	qulonglong replay_viewer_{0};
	qreal replay_time_{0};
	bool replay_active_{false};
	bool replay_paused_{false};
	bool menu_open_{false};
	QString menu_page_{"main"};
	QString menu_status_;
	QVariantList save_slots_;
	qreal game_speed_{1.0};
	qreal pre_menu_speed_{1.0};
	std::string saves_dir_{"saves"};

	std::shared_ptr<openage::gamestate::GameSimulation> sim_;
	std::shared_ptr<SoundController> sound_controller_;
	std::unique_ptr<openage::gamestate::ChatConsole> chat_console_;
};


} // namespace openage::presenter
