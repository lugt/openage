// Copyright 2026+ the openage authors. See copying.md for legal info.

#pragma once

#include <cstdint>
#include <string>

namespace openage::util {
class Path;
}

namespace openage::gamestate::tests {

/**
 * Create a live GameSimulation session for differential parity or RL stepping.
 * Returns a non-zero session handle and populates initial_observation_json.
 */
uint64_t parity_session_create(const util::Path &path,
                               const std::string &scenario_json,
                               std::string &initial_observation_json);

/**
 * Advance a parity session by executing commands and reaching target time.
 * Returns JSON containing command_results and the resulting checkpoint.
 */
std::string parity_session_step(uint64_t handle, const std::string &step_json);

/** Serialize the session's live GameSimulation state into native .oasave bytes. */
std::string parity_session_save(uint64_t handle);

/** Restore a native .oasave snapshot into the session and return its checkpoint JSON. */
std::string parity_session_load(uint64_t handle, const std::string &snapshot_bytes);

/** Destroy a parity session and release its GameSimulation. */
void parity_session_destroy(uint64_t handle);

/**
 * Execute a full differential parity trace (and optional mid-run save/reload check).
 * Returns canonical JSON trace output.
 */
std::string run_parity_trace(const util::Path &path, const std::string &request_json);

} // namespace openage::gamestate::tests
