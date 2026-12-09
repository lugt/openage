// Copyright 2023-2023 the openage authors. See copying.md for legal info.

#pragma once

#include <cstdint>
#include <string>
#include <vector>
#include "../../util/compiler.h"
// pxd: from libc.stdint cimport uint64_t
// pxd: from libcpp.string cimport string
// pxd: from libcpp.vector cimport vector
// pxd: from libopenage.util.path cimport Path


namespace openage {
namespace util {
class Path;
} // namespace util

namespace gamestate::tests {

// pxd: void simulation_demo(int demo_id, Path path) except +
OAAPI void simulation_demo(int demo_id, const util::Path &path);

// pxd: string run_wallace_golden(Path path, string scenario_json, vector[double]& timings, string& ai_perf_json) except +
OAAPI std::string run_wallace_golden(const util::Path &path, const std::string &scenario_json, std::vector<double> &timings, std::string &ai_perf_json);

// pxd: uint64_t parity_session_create(Path path, string scenario_json, string& initial_observation_json) except +
OAAPI uint64_t parity_session_create(const util::Path &path, const std::string &scenario_json, std::string &initial_observation_json);

// pxd: string parity_session_step(uint64_t handle, string step_json) except +
OAAPI std::string parity_session_step(uint64_t handle, const std::string &step_json);

// pxd: string parity_session_save(uint64_t handle) except +
OAAPI std::string parity_session_save(uint64_t handle);

// pxd: string parity_session_load(uint64_t handle, string snapshot_bytes) except +
OAAPI std::string parity_session_load(uint64_t handle, const std::string &snapshot_bytes);

// pxd: void parity_session_destroy(uint64_t handle) except +
OAAPI void parity_session_destroy(uint64_t handle);

// pxd: string run_parity_trace(Path path, string request_json) except +
OAAPI std::string run_parity_trace(const util::Path &path, const std::string &request_json);

} // namespace gamestate::tests
} // namespace openage
