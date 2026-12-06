// Copyright 2026+ the openage authors. See copying.md for legal info.

#pragma once

#include <chrono>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <unordered_map>
#include <vector>

#include "audio/category.h"
#include "audio/sound.h"
#include "coord/phys.h"
#include "util/path.h"


namespace openage::audio {
class AudioManager;
}

namespace openage::presenter {

/**
 * High-level presenter audio coordinator: manages background music playlist,
 * lazy-loaded sound effects, localized voice taunts (en/zh), rate-limiting,
 * and volume/mute controls on top of audio::AudioManager.
 */
class SoundController {
public:
	explicit SoundController(const util::Path &audio_dir);
	~SoundController();

	SoundController(const SoundController &) = delete;
	SoundController &operator=(const SoundController &) = delete;

	/** True when an audio output device and a valid manifest are loaded. */
	bool is_ready() const;

	/** Start (or restart) the background music playlist. */
	void start_bgm();

	/** Skip to the next background music track. */
	void next_music_track();

	/** Stop BGM and play a one-shot music stinger (e.g. "music.victory" or "music.defeat"). */
	void play_music_stinger(const std::string &cue);

	/** Advance BGM playlist if the current track finished. Call once per frame. */
	void update();

	/** Play a semantic cue (e.g. "ui.button_ui", "combat.melee", "econ.chop"). */
	bool play_cue(const std::string &cue,
	              audio::category_t category = audio::category_t::GAME,
	              int min_interval_ms = 0,
	              int32_t volume = 256);

	/** Play a UI sound cue. */
	bool play_ui(const std::string &cue, int min_interval_ms = 50);

	/** Play the appropriate selection sound for a unit or building definition. */
	void play_entity_select(const std::string &definition, bool is_building);

	/** Play the appropriate move/attack acknowledgment sound for a unit definition. */
	void play_entity_command(const std::string &definition, bool is_attack);

	/** Play a localized taunt by number (1..105) in the active voice language (en/zh). */
	bool play_taunt(int taunt_number);

	/** Handle a simulation-emitted audio cue (with rate limiting & distance filtering). */
	void handle_sim_cue(const std::string &cue,
	                    const coord::phys3 &position,
	                    bool positional,
	                    bool is_local_owner,
	                    const coord::phys3 &camera_center,
	                    double audible_radius = 28.0);

	void set_muted(bool muted);
	bool is_muted() const;

	void set_music_volume(float volume);
	float get_music_volume() const;

	void set_sfx_volume(float volume);
	float get_sfx_volume() const;

	void set_voice_language(const std::string &lang);
	const std::string &get_voice_language() const;

	size_t loaded_cue_count() const {
		return this->cues.size();
	}

private:
	bool load_manifest(const util::Path &manifest_path);
	int ensure_resource_loaded(const std::string &rel_path,
	                           audio::category_t category,
	                           bool streaming);
	void play_bgm_index(size_t index);

	util::Path audio_dir;
	std::unique_ptr<audio::AudioManager> manager;

	// semantic cue -> list of relative .opus paths
	std::unordered_map<std::string, std::vector<std::string>> cues;
	// (category, rel_path) -> resource id in AudioManager
	std::unordered_map<std::string, int> path_to_id;
	int next_resource_id{1};

	// BGM playlist state
	std::vector<std::string> bgm_playlist;
	size_t bgm_index{0};
	bool bgm_active{false};
	bool stinger_playing{false};
	std::optional<audio::Sound> current_bgm;

	// Rate limiting per cue
	std::unordered_map<std::string, std::chrono::steady_clock::time_point> last_played;

	// Voice language ("en" default, "zh" supported)
	std::string voice_language{"en"};
	std::vector<std::string> available_voice_languages;

	std::mt19937 rng;
};

} // namespace openage::presenter
