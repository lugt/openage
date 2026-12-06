// Copyright 2015-2024 the openage authors. See copying.md for legal info.

#pragma once

// pxd: from libcpp cimport bool
// pxd: from libcpp.string cimport string
// pxd: from libcpp.vector cimport vector
#include <string>

// pxd: from libopenage.util.path cimport Path
#include "util/path.h"

#include <vector>

#include "util/compiler.h"

namespace openage {

/**
 * Window parameters struct.
 *
 * pxd:
 *
 * cppclass window_arguments:
 *     int width
 *     int height
 *     bool vsync
 *     bool ignore_user_input
 *     string mode
 */
struct window_arguments {
	int width;
	int height;
	bool vsync;
	bool ignore_user_input{false};
	std::string mode;
};

/**
 * Used for passing arguments to run_game.
 *
 * pxd:
 *
 * cppclass main_arguments:
 *     Path root_path
 *     bool gl_debug
 *     bool headless
 *     bool scenario_mode
 *     string scenario_player_setup_fqon
 *     string scenario_fqon
 *     string ai_config
 *     string takeover_ai_config
 *     string replay_save
 *     string play_replay
 *     string record_replay
 *     string load_save
 *     unsigned int save_player
 *     double takeover_at
 *     unsigned int replay_player
 *     vector[string] mods
 *     window_arguments window_args
 */
struct main_arguments {
	util::Path root_path;
	bool gl_debug;
	bool headless;
	bool scenario_mode;
	std::string scenario_player_setup_fqon;
	std::string scenario_fqon;
	std::string ai_config;
	std::string takeover_ai_config;
	std::string replay_save;
	std::string play_replay;
	std::string record_replay;
	std::string load_save;
	unsigned int save_player{0};
	double takeover_at{-1};
	unsigned int replay_player{0};
	std::vector<std::string> mods;
	window_arguments window_args;
};


/**
 * runs the game.
 *
 * pxd: int run_game(const main_arguments &args) except +
 */
OAAPI int run_game(const main_arguments &args);

} // namespace openage
