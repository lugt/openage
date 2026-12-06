// Copyright 2026+ the openage authors. See copying.md for legal info.

#include "sound_controller.h"

#include <algorithm>
#include <cmath>

#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>

#include "audio/audio_manager.h"
#include "audio/format.h"
#include "audio/loader_policy.h"
#include "audio/resource_def.h"
#include "log/log.h"


namespace openage::presenter {

namespace {

constexpr size_t MAX_CONCURRENT_GAME_SFX = 12;

int default_cooldown_ms(const std::string &cue) {
	if (cue.starts_with("ui.under_attack")) {
		return 15000;
	}
	if (cue.starts_with("combat.")) {
		return 110;
	}
	if (cue.starts_with("econ.")) {
		return 380;
	}
	if (cue.ends_with(".death")) {
		return 160;
	}
	if (cue.ends_with(".train")) {
		return 250;
	}
	return 80;
}

std::string building_select_cue(const std::string &def) {
	if (def.find("TownCenter") != std::string::npos) {
		return "building.town_center.select";
	}
	if (def.find("Barracks") != std::string::npos) {
		return "building.barracks.select";
	}
	if (def.find("House") != std::string::npos) {
		return "building.house.select";
	}
	if (def.find("Mill") != std::string::npos) {
		return "building.mill.select";
	}
	if (def.find("LumberCamp") != std::string::npos) {
		return "building.lumber_camp.select";
	}
	if (def.find("MiningCamp") != std::string::npos) {
		return "building.mining_camp.select";
	}
	if (def.find("Market") != std::string::npos) {
		return "building.market.select";
	}
	if (def.find("ArcheryRange") != std::string::npos) {
		return "building.archery_range.select";
	}
	if (def.find("Stable") != std::string::npos) {
		return "building.stable.select";
	}
	if (def.find("Blacksmith") != std::string::npos) {
		return "building.blacksmith.select";
	}
	if (def.find("Castle") != std::string::npos) {
		return "building.castle.select";
	}
	if (def.find("Tower") != std::string::npos or def.find("Outpost") != std::string::npos) {
		return "building.tower.select";
	}
	if (def.find("Dock") != std::string::npos) {
		return "building.dock.select";
	}
	if (def.find("Farm") != std::string::npos) {
		return "building.farm.select";
	}
	if (def.find("Wall") != std::string::npos or def.find("Gate") != std::string::npos) {
		return "building.wall.select";
	}
	return "ui.button_select";
}

std::string unit_archetype(const std::string &def) {
	if (def.find("Villager") != std::string::npos) {
		return "unit.villager";
	}
	if (def.find("Knight") != std::string::npos or def.find("Cavalry") != std::string::npos
	    or def.find("Scout") != std::string::npos or def.find("Camel") != std::string::npos
	    or def.find("Hussar") != std::string::npos or def.find("Paladin") != std::string::npos) {
		return "unit.cavalry";
	}
	if (def.find("Archer") != std::string::npos or def.find("Skirmisher") != std::string::npos
	    or def.find("Crossbow") != std::string::npos or def.find("HandCannoneer") != std::string::npos) {
		return "unit.archer";
	}
	if (def.find("Monk") != std::string::npos or def.find("Missionary") != std::string::npos) {
		return "unit.monk";
	}
	if (def.find("Ram") != std::string::npos or def.find("Mangonel") != std::string::npos
	    or def.find("Trebuchet") != std::string::npos or def.find("Scorpion") != std::string::npos
	    or def.find("Bombard") != std::string::npos) {
		return "unit.siege";
	}
	if (def.find("Ship") != std::string::npos or def.find("Galley") != std::string::npos
	    or def.find("Transport") != std::string::npos or def.find("Cog") != std::string::npos) {
		return "unit.ship";
	}
	if (def.find("Sheep") != std::string::npos or def.find("Turkey") != std::string::npos) {
		return "wildlife.sheep";
	}
	return "unit.infantry";
}

} // namespace

SoundController::SoundController(const util::Path &audio_dir) :
	audio_dir{audio_dir},
	rng{std::random_device{}()} {
	auto manifest_path = this->audio_dir / "manifest.json";
	if (not manifest_path.is_file()) {
		log::log(INFO << "SoundController: no audio manifest at " << manifest_path
		              << " (run scripts/extract_wwise_audio.py to enable audio).");
		return;
	}

	if (not this->load_manifest(manifest_path)) {
		return;
	}

	this->manager = std::make_unique<audio::AudioManager>(nullptr);
	if (not this->manager->is_available()) {
		log::log(MSG(warn) << "SoundController: AudioManager unavailable; audio disabled.");
		this->manager.reset();
		return;
	}

	auto bgm_it = this->cues.find("music.bgm");
	if (bgm_it != this->cues.end() and not bgm_it->second.empty()) {
		this->bgm_playlist = bgm_it->second;
		std::shuffle(this->bgm_playlist.begin(), this->bgm_playlist.end(), this->rng);
	}

	log::log(INFO << "SoundController: initialized with " << this->cues.size()
	              << " cues, " << this->bgm_playlist.size()
	              << " BGM tracks, default voice=" << this->voice_language);
}

SoundController::~SoundController() {
	if (this->current_bgm) {
		this->current_bgm->stop();
		this->current_bgm.reset();
	}
	this->manager.reset();
}

bool SoundController::is_ready() const {
	return this->manager != nullptr and this->manager->is_available() and not this->cues.empty();
}

bool SoundController::load_manifest(const util::Path &manifest_path) {
	auto native = manifest_path.resolve_native_path();
	QFile file{QString::fromStdString(native)};
	if (not file.open(QIODevice::ReadOnly)) {
		log::log(MSG(warn) << "SoundController: failed to open " << native);
		return false;
	}
	QJsonParseError err{};
	auto doc = QJsonDocument::fromJson(file.readAll(), &err);
	if (err.error != QJsonParseError::NoError or not doc.isObject()) {
		log::log(MSG(warn) << "SoundController: invalid manifest JSON: "
		                   << err.errorString().toStdString());
		return false;
	}

	auto root = doc.object();
	if (root.contains("default_voice_language") and root.value("default_voice_language").isString()) {
		this->voice_language = root.value("default_voice_language").toString().toStdString();
	}
	if (root.contains("voice_languages") and root.value("voice_languages").isArray()) {
		for (const auto &v : root.value("voice_languages").toArray()) {
			if (v.isString()) {
				this->available_voice_languages.push_back(v.toString().toStdString());
			}
		}
	}

	auto cues_obj = root.value("cues").toObject();
	for (auto it = cues_obj.begin(); it != cues_obj.end(); ++it) {
		if (not it.value().isArray()) {
			continue;
		}
		std::vector<std::string> paths;
		for (const auto &entry : it.value().toArray()) {
			if (entry.isString()) {
				paths.push_back(entry.toString().toStdString());
			}
		}
		if (not paths.empty()) {
			this->cues.emplace(it.key().toStdString(), std::move(paths));
		}
	}
	return not this->cues.empty();
}

int SoundController::ensure_resource_loaded(const std::string &rel_path,
                                            audio::category_t category,
                                            bool streaming) {
	if (not this->manager) {
		return -1;
	}
	std::string cache_key = std::to_string(static_cast<int>(category)) + ":" + rel_path;
	auto it = this->path_to_id.find(cache_key);
	if (it != this->path_to_id.end()) {
		return it->second;
	}

	util::Path full_path = this->audio_dir / rel_path;
	if (not full_path.is_file()) {
		return -1;
	}

	int id = this->next_resource_id++;
	try {
		this->manager->load_resource(audio::resource_def{
			category,
			id,
			full_path,
			audio::format_t::OPUS,
			streaming ? audio::loader_policy_t::DYNAMIC : audio::loader_policy_t::IN_MEMORY,
		});
		this->path_to_id.emplace(std::move(cache_key), id);
		return id;
	}
	catch (const std::exception &e) {
		log::log(MSG(warn) << "SoundController: failed to load " << rel_path << ": " << e.what());
		return -1;
	}
}

void SoundController::play_bgm_index(size_t index) {
	if (not this->is_ready() or this->bgm_playlist.empty()) {
		return;
	}
	this->bgm_index = index % this->bgm_playlist.size();
	const auto &rel_path = this->bgm_playlist[this->bgm_index];

	if (this->current_bgm) {
		this->current_bgm->stop();
		this->current_bgm.reset();
	}
	this->manager->stop_category(audio::category_t::MUSIC);

	int id = this->ensure_resource_loaded(rel_path, audio::category_t::MUSIC, true);
	if (id < 0) {
		return;
	}
	try {
		auto sound = this->manager->get_sound(audio::category_t::MUSIC, id);
		sound.set_volume(256);
		sound.set_looping(false);
		sound.play();
		this->current_bgm = std::move(sound);
		this->bgm_active = true;
		this->stinger_playing = false;
	}
	catch (const std::exception &e) {
		log::log(MSG(warn) << "SoundController: failed to play BGM " << rel_path << ": " << e.what());
	}
}

void SoundController::start_bgm() {
	if (not this->is_ready() or this->bgm_playlist.empty()) {
		return;
	}
	this->play_bgm_index(this->bgm_index);
}

void SoundController::next_music_track() {
	if (not this->is_ready() or this->bgm_playlist.empty()) {
		return;
	}
	this->play_bgm_index((this->bgm_index + 1) % this->bgm_playlist.size());
}

void SoundController::play_music_stinger(const std::string &cue) {
	if (not this->is_ready()) {
		return;
	}
	auto it = this->cues.find(cue);
	if (it == this->cues.end() or it->second.empty()) {
		return;
	}
	if (this->current_bgm) {
		this->current_bgm->stop();
		this->current_bgm.reset();
	}
	this->manager->stop_category(audio::category_t::MUSIC);

	int id = this->ensure_resource_loaded(it->second.front(), audio::category_t::MUSIC, true);
	if (id < 0) {
		return;
	}
	try {
		auto sound = this->manager->get_sound(audio::category_t::MUSIC, id);
		sound.set_volume(256);
		sound.set_looping(false);
		sound.play();
		this->current_bgm = std::move(sound);
		this->stinger_playing = true;
	}
	catch (const std::exception &e) {
		log::log(MSG(warn) << "SoundController: failed to play stinger " << cue << ": " << e.what());
	}
}

void SoundController::update() {
	if (not this->is_ready() or not this->bgm_active or this->bgm_playlist.empty()) {
		return;
	}
	if (this->current_bgm and not this->current_bgm->is_playing()) {
		if (this->stinger_playing) {
			this->stinger_playing = false;
			this->bgm_active = false;
			this->current_bgm.reset();
			return;
		}
		this->next_music_track();
	}
}

bool SoundController::play_cue(const std::string &cue,
                               audio::category_t category,
                               int min_interval_ms,
                               int32_t volume) {
	if (not this->is_ready()) {
		return false;
	}
	auto it = this->cues.find(cue);
	if (it == this->cues.end() or it->second.empty()) {
		return false;
	}

	if (category == audio::category_t::GAME
	    and this->manager->active_sound_count(audio::category_t::GAME) >= MAX_CONCURRENT_GAME_SFX) {
		return false;
	}

	auto now = std::chrono::steady_clock::now();
	if (min_interval_ms > 0) {
		auto prev = this->last_played.find(cue);
		if (prev != this->last_played.end()) {
			auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - prev->second).count();
			if (elapsed < min_interval_ms) {
				return false;
			}
		}
	}

	const auto &variants = it->second;
	size_t pick = 0;
	if (variants.size() > 1) {
		std::uniform_int_distribution<size_t> dist{0, variants.size() - 1};
		pick = dist(this->rng);
	}

	int id = this->ensure_resource_loaded(variants[pick], category, false);
	if (id < 0) {
		return false;
	}

	try {
		auto sound = this->manager->get_sound(category, id);
		sound.set_volume(volume);
		sound.set_looping(false);
		sound.play();
		this->last_played[cue] = now;
		return true;
	}
	catch (const std::exception &e) {
		log::log(MSG(warn) << "SoundController: failed to play cue " << cue << ": " << e.what());
		return false;
	}
}

bool SoundController::play_ui(const std::string &cue, int min_interval_ms) {
	return this->play_cue(cue, audio::category_t::INTERFACE, min_interval_ms, 240);
}

void SoundController::play_entity_select(const std::string &definition, bool is_building) {
	if (not this->is_ready()) {
		return;
	}
	if (is_building) {
		std::string cue = building_select_cue(definition);
		if (not this->play_cue(cue, audio::category_t::INTERFACE, 150, 224)) {
			this->play_ui("ui.button_select", 120);
		}
		return;
	}
	std::string cue = unit_archetype(definition) + ".select";
	if (not this->play_cue(cue, audio::category_t::GAME, 180, 232)) {
		this->play_ui("ui.button_select", 120);
	}
}

void SoundController::play_entity_command(const std::string &definition, bool is_attack) {
	if (not this->is_ready()) {
		return;
	}
	std::string arch = unit_archetype(definition);
	std::string cue = arch + (is_attack ? ".attack_order" : ".move");
	if (not this->play_cue(cue, audio::category_t::GAME, 180, 232)) {
		this->play_cue(arch + ".move", audio::category_t::GAME, 180, 232);
	}
}

bool SoundController::play_taunt(int taunt_number) {
	if (not this->is_ready() or taunt_number < 1 or taunt_number > 105) {
		return false;
	}
	std::string cue = "voice." + this->voice_language + ".taunt_" + std::to_string(taunt_number);
	if (this->play_cue(cue, audio::category_t::TAUNT, 400, 256)) {
		return true;
	}
	// Fallback to English if requested language lacks this taunt
	if (this->voice_language != "en") {
		return this->play_cue("voice.en.taunt_" + std::to_string(taunt_number),
		                      audio::category_t::TAUNT, 400, 256);
	}
	return false;
}

void SoundController::handle_sim_cue(const std::string &cue,
                                     const coord::phys3 &position,
                                     bool positional,
                                     bool is_local_owner,
                                     const coord::phys3 &camera_center,
                                     double audible_radius) {
	if (not this->is_ready()) {
		return;
	}
	if (not positional) {
		if (not is_local_owner) {
			return;
		}
		this->play_cue(cue, audio::category_t::INTERFACE, default_cooldown_ms(cue), 240);
		return;
	}

	double dx = (position.ne - camera_center.ne).to_double();
	double dy = (position.se - camera_center.se).to_double();
	double dist = std::hypot(dx, dy);
	if (dist > audible_radius) {
		return;
	}

	double atten = std::clamp(1.0 - (dist / (audible_radius * 1.25)), 0.25, 1.0);
	int32_t vol = static_cast<int32_t>(std::lround(230.0 * atten));
	this->play_cue(cue, audio::category_t::GAME, default_cooldown_ms(cue), vol);
}

void SoundController::set_muted(bool muted) {
	if (this->manager) {
		this->manager->set_muted(muted);
	}
}

bool SoundController::is_muted() const {
	return this->manager ? this->manager->is_muted() : false;
}

void SoundController::set_music_volume(float volume) {
	if (this->manager) {
		this->manager->set_category_volume(audio::category_t::MUSIC, volume);
	}
}

float SoundController::get_music_volume() const {
	return this->manager ? this->manager->get_category_volume(audio::category_t::MUSIC) : 0.0f;
}

void SoundController::set_sfx_volume(float volume) {
	if (this->manager) {
		this->manager->set_category_volume(audio::category_t::GAME, volume);
		this->manager->set_category_volume(audio::category_t::INTERFACE, volume);
		this->manager->set_category_volume(audio::category_t::TAUNT, volume);
	}
}

float SoundController::get_sfx_volume() const {
	return this->manager ? this->manager->get_category_volume(audio::category_t::GAME) : 0.0f;
}

void SoundController::set_voice_language(const std::string &lang) {
	if (lang == "en" or lang == "zh") {
		this->voice_language = lang;
	}
}

const std::string &SoundController::get_voice_language() const {
	return this->voice_language;
}

} // namespace openage::presenter
