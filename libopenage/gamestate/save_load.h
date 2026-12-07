// Copyright 2026+ the openage authors. See copying.md for legal info.

#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "../util/compiler.h"

// pxd: from libcpp.string cimport string

namespace openage::util {
class Path;
}

namespace openage::gamestate {
class GameSimulation;

/**
 * Validate a binary save and render its section directory and decoded records as text.
 * pxd: string dump_save(const string &snapshot) except +
 */
OAAPI std::string dump_save(const std::string &snapshot);

/**
 * Encode normalized V2 records for the native save loader.
 * pxd: string pack_save(const string &records) except +
 */
OAAPI std::string pack_save(const std::string &records);

/**
 * Metadata for a saved game file on disk.
 */
struct SaveSlotInfo {
	std::string name;
	std::string path;
	std::string summary;
};

/**
 * Serialize/deserialize live GameSimulation state for Save & Load.
 */
class GameSaveManager {
public:
	/** Resolve the writable save location without requiring it to exist. */
	static std::string directory(const util::Path &root);

	static std::string serialize(GameSimulation &sim);

	static bool deserialize(GameSimulation &sim,
	                        const std::string &snapshot,
	                        std::string *error_out = nullptr);

	static bool save_to_file(GameSimulation &sim,
	                         const std::string &file_path,
	                         std::string *error_out = nullptr);

	static bool load_from_file(GameSimulation &sim,
	                           const std::string &file_path,
	                           std::string *error_out = nullptr,
	                           std::string *initial_snapshot = nullptr);

	/** Open a save in a freshly initialized game using the selected human seat. */
	static bool load_for_play(GameSimulation &sim, const std::string &file_path,
	                          uint64_t player, std::string *error_out = nullptr,
	                          std::string *initial_snapshot = nullptr);

	static std::vector<SaveSlotInfo> list_saves(const std::string &saves_dir);
};

} // namespace openage::gamestate
