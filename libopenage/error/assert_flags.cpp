// Copyright 2026+ the openage authors. See copying.md for legal info.

#include "assert_flags.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdlib>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

#include "error/error.h"
#include "log/log.h"
#include "log/message.h"
#include "testing/testing.h"


namespace openage::error {

namespace {

struct AssertState {
	std::atomic<uint64_t> flags{static_cast<uint64_t>(AssertFlag::Default)};
	std::atomic<uint8_t> mode{static_cast<uint8_t>(AssertMode::Throw)};
	std::atomic<bool> has_overrides{false};
	mutable std::shared_mutex mutex;
	std::unordered_set<std::string> enabled_names;
	std::unordered_set<std::string> disabled_names;
	std::unordered_map<std::string, std::string> params;
	std::once_flag env_init_once;
};

AssertState &state() {
	static AssertState instance;
	return instance;
}

std::string normalize_token(std::string_view raw) {
	size_t start = 0;
	while (start < raw.size() and std::isspace(static_cast<unsigned char>(raw[start]))) {
		++start;
	}
	size_t end = raw.size();
	while (end > start and std::isspace(static_cast<unsigned char>(raw[end - 1]))) {
		--end;
	}
	std::string out;
	out.reserve(end - start);
	for (size_t i = start; i < end; ++i) {
		out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(raw[i]))));
	}
	return out;
}

std::optional<AssertFlag> parse_single_flag(std::string_view token) {
	if (token == "none" or token == "off" or token == "0") {
		return AssertFlag::None;
	}
	if (token == "all" or token == "on" or token == "*") {
		return AssertFlag::All;
	}
	if (token == "default") {
		return AssertFlag::Default;
	}
	if (token == "general") {
		return AssertFlag::General;
	}
	if (token == "pathfinding" or token == "path") {
		return AssertFlag::Pathfinding;
	}
	if (token == "movement" or token == "move") {
		return AssertFlag::Movement;
	}
	if (token == "navigation" or token == "nav") {
		return AssertFlag::Navigation;
	}
	if (token == "gamestate" or token == "game") {
		return AssertFlag::Gamestate;
	}
	if (token == "economy" or token == "econ") {
		return AssertFlag::Economy;
	}
	if (token == "combat") {
		return AssertFlag::Combat;
	}
	if (token == "ai") {
		return AssertFlag::AI;
	}
	if (token == "visibility" or token == "fog") {
		return AssertFlag::Visibility;
	}
	if (token == "renderer" or token == "render") {
		return AssertFlag::Renderer;
	}
	if (token == "network" or token == "net") {
		return AssertFlag::Network;
	}
	if (token == "pathfinding_strict" or token == "path_strict" or token == "strict") {
		return AssertFlag::PathfindingStrict;
	}
	if (token == "simulation" or token == "sim") {
		return AssertFlag::Simulation;
	}
	return std::nullopt;
}

std::optional<AssertFlag> parse_flag_combo(std::string_view expr) {
	AssertFlag combined = AssertFlag::None;
	size_t pos = 0;
	bool any = false;
	while (pos <= expr.size()) {
		size_t sep = expr.find_first_of("|+", pos);
		if (sep == std::string_view::npos) {
			sep = expr.size();
		}
		const auto part = normalize_token(expr.substr(pos, sep - pos));
		if (not part.empty()) {
			const auto flag = parse_single_flag(part);
			if (not flag) {
				return std::nullopt;
			}
			combined |= *flag;
			any = true;
		}
		if (sep == expr.size()) {
			break;
		}
		pos = sep + 1;
	}
	return any ? std::optional<AssertFlag>{combined} : std::nullopt;
}

void apply_spec_unlocked(const std::string &spec);

void ensure_env_initialized() noexcept {
	auto &s = state();
	std::call_once(s.env_init_once, []() {
		if (const char *env = std::getenv("OPENAGE_ASSERT_FLAGS"); env != nullptr and env[0] != '\0') {
			try {
				apply_spec_unlocked(env);
			}
			catch (const std::exception &ex) {
				log::log(MSG(warn) << "Invalid OPENAGE_ASSERT_FLAGS: " << ex.what());
			}
		}
	});
}

void apply_spec_unlocked(const std::string &spec) {
	auto &s = state();
	size_t pos = 0;
	while (pos <= spec.size()) {
		size_t sep = spec.find(',', pos);
		if (sep == std::string::npos) {
			sep = spec.size();
		}
		const auto token = normalize_token(std::string_view{spec}.substr(pos, sep - pos));
		if (not token.empty()) {
			if (const auto eq = token.find('='); eq != std::string::npos) {
				const auto key = normalize_token(std::string_view{token}.substr(0, eq));
				const auto val = normalize_token(std::string_view{token}.substr(eq + 1));
				if (key == "mode") {
					if (val == "throw" or val == "fail" or val == "abort") {
						s.mode.store(static_cast<uint8_t>(AssertMode::Throw), std::memory_order_relaxed);
					}
					else if (val == "log" or val == "warn") {
						s.mode.store(static_cast<uint8_t>(AssertMode::Log), std::memory_order_relaxed);
					}
					else {
						throw Error{MSG(err) << "Unknown assert mode '" << val << "' (expected throw|log)"};
					}
				}
				else if (not key.empty()) {
					std::unique_lock lock{s.mutex};
					s.params.insert_or_assign(key, val);
				}
			}
			else if (token[0] == '+') {
				const auto body = token.substr(1);
				if (const auto combo = parse_flag_combo(body)) {
					s.flags.fetch_or(static_cast<uint64_t>(*combo), std::memory_order_relaxed);
				}
				else if (not body.empty()) {
					std::unique_lock lock{s.mutex};
					s.disabled_names.erase(body);
					s.enabled_names.insert(body);
					s.has_overrides.store(true, std::memory_order_release);
				}
			}
			else if (token[0] == '-') {
				const auto body = token.substr(1);
				if (const auto combo = parse_flag_combo(body)) {
					s.flags.fetch_and(~static_cast<uint64_t>(*combo), std::memory_order_relaxed);
				}
				else if (not body.empty()) {
					std::unique_lock lock{s.mutex};
					s.enabled_names.erase(body);
					s.disabled_names.insert(body);
					s.has_overrides.store(true, std::memory_order_release);
				}
			}
			else if (token == "none" or token == "off" or token == "0") {
				s.flags.store(0, std::memory_order_relaxed);
				std::unique_lock lock{s.mutex};
				s.enabled_names.clear();
				s.disabled_names.clear();
				s.has_overrides.store(false, std::memory_order_release);
			}
			else if (token == "all" or token == "on" or token == "*") {
				s.flags.store(static_cast<uint64_t>(AssertFlag::All), std::memory_order_relaxed);
			}
			else if (token == "default") {
				s.flags.store(static_cast<uint64_t>(AssertFlag::Default), std::memory_order_relaxed);
			}
			else if (const auto combo = parse_flag_combo(token)) {
				s.flags.fetch_or(static_cast<uint64_t>(*combo), std::memory_order_relaxed);
			}
			else {
				// Treat an unrecognized bare identifier as a named assertion to enable.
				std::unique_lock lock{s.mutex};
				s.disabled_names.erase(token);
				s.enabled_names.insert(token);
				s.has_overrides.store(true, std::memory_order_release);
			}
		}
		if (sep == spec.size()) {
			break;
		}
		pos = sep + 1;
	}
}

} // namespace


void AssertConfig::configure(const std::string &spec) {
	ensure_env_initialized();
	apply_spec_unlocked(spec);
}

void AssertConfig::reset_defaults() noexcept {
	auto &s = state();
	s.flags.store(static_cast<uint64_t>(AssertFlag::Default), std::memory_order_relaxed);
	s.mode.store(static_cast<uint8_t>(AssertMode::Throw), std::memory_order_relaxed);
	{
		std::unique_lock lock{s.mutex};
		s.enabled_names.clear();
		s.disabled_names.clear();
		s.params.clear();
		s.has_overrides.store(false, std::memory_order_release);
	}
}

void AssertConfig::set_flags(AssertFlag flags) noexcept {
	ensure_env_initialized();
	state().flags.store(static_cast<uint64_t>(flags), std::memory_order_relaxed);
}

void AssertConfig::enable_flags(AssertFlag flags) noexcept {
	ensure_env_initialized();
	state().flags.fetch_or(static_cast<uint64_t>(flags), std::memory_order_relaxed);
}

void AssertConfig::disable_flags(AssertFlag flags) noexcept {
	ensure_env_initialized();
	state().flags.fetch_and(~static_cast<uint64_t>(flags), std::memory_order_relaxed);
}

AssertFlag AssertConfig::get_flags() noexcept {
	ensure_env_initialized();
	return static_cast<AssertFlag>(state().flags.load(std::memory_order_relaxed));
}

void AssertConfig::enable_assertion(std::string_view name) {
	ensure_env_initialized();
	const auto key = normalize_token(name);
	if (key.empty()) {
		return;
	}
	auto &s = state();
	std::unique_lock lock{s.mutex};
	s.disabled_names.erase(key);
	s.enabled_names.insert(key);
	s.has_overrides.store(true, std::memory_order_release);
}

void AssertConfig::disable_assertion(std::string_view name) {
	ensure_env_initialized();
	const auto key = normalize_token(name);
	if (key.empty()) {
		return;
	}
	auto &s = state();
	std::unique_lock lock{s.mutex};
	s.enabled_names.erase(key);
	s.disabled_names.insert(key);
	s.has_overrides.store(true, std::memory_order_release);
}

bool AssertConfig::is_enabled(AssertFlag flags, std::string_view name) noexcept {
	ensure_env_initialized();
	const auto &s = state();
	if (not name.empty() and s.has_overrides.load(std::memory_order_acquire)) {
		const auto key = normalize_token(name);
		std::shared_lock lock{s.mutex};
		if (s.disabled_names.contains(key)) {
			return false;
		}
		if (s.enabled_names.contains(key)) {
			return true;
		}
	}
	return (s.flags.load(std::memory_order_relaxed) & static_cast<uint64_t>(flags)) != 0;
}

void AssertConfig::set_mode(AssertMode mode) noexcept {
	ensure_env_initialized();
	state().mode.store(static_cast<uint8_t>(mode), std::memory_order_relaxed);
}

AssertMode AssertConfig::get_mode() noexcept {
	ensure_env_initialized();
	return static_cast<AssertMode>(state().mode.load(std::memory_order_relaxed));
}

void AssertConfig::set_param(std::string_view key, std::string_view value) {
	ensure_env_initialized();
	const auto norm_key = normalize_token(key);
	if (norm_key.empty()) {
		return;
	}
	auto &s = state();
	std::unique_lock lock{s.mutex};
	s.params.insert_or_assign(norm_key, normalize_token(value));
}

int64_t AssertConfig::get_param_int(std::string_view key, int64_t default_value) noexcept {
	ensure_env_initialized();
	const auto &s = state();
	std::shared_lock lock{s.mutex};
	const auto it = s.params.find(normalize_token(key));
	if (it == s.params.end()) {
		return default_value;
	}
	try {
		return std::stoll(it->second);
	}
	catch (...) {
		return default_value;
	}
}

double AssertConfig::get_param_double(std::string_view key, double default_value) noexcept {
	ensure_env_initialized();
	const auto &s = state();
	std::shared_lock lock{s.mutex};
	const auto it = s.params.find(normalize_token(key));
	if (it == s.params.end()) {
		return default_value;
	}
	try {
		return std::stod(it->second);
	}
	catch (...) {
		return default_value;
	}
}

std::string AssertConfig::describe() {
	ensure_env_initialized();
	const auto &s = state();
	std::ostringstream out;
	out << "compiled=" << OPENAGE_DEBUG_ASSERTS_COMPILED
	    << " flags=0x" << std::hex << s.flags.load(std::memory_order_relaxed) << std::dec
	    << " mode=" << (get_mode() == AssertMode::Log ? "log" : "throw");
	std::shared_lock lock{s.mutex};
	if (not s.enabled_names.empty()) {
		out << " enabled=[";
		bool first = true;
		for (const auto &n : s.enabled_names) {
			if (not first) out << ",";
			out << n;
			first = false;
		}
		out << "]";
	}
	if (not s.disabled_names.empty()) {
		out << " disabled=[";
		bool first = true;
		for (const auto &n : s.disabled_names) {
			if (not first) out << ",";
			out << n;
			first = false;
		}
		out << "]";
	}
	if (not s.params.empty()) {
		out << " params={";
		bool first = true;
		for (const auto &[k, v] : s.params) {
			if (not first) out << ",";
			out << k << "=" << v;
			first = false;
		}
		out << "}";
	}
	return out.str();
}

void handle_assert_failure(const log::message &msg) {
	if (AssertConfig::get_mode() == AssertMode::Log) {
		log::log(msg);
		return;
	}
	throw Error{msg};
}

namespace tests {

void assert_flags() {
	struct Guard {
		~Guard() { AssertConfig::reset_defaults(); }
	} guard;

	AssertConfig::reset_defaults();
	TESTEQUALS(AssertConfig::is_enabled(AssertFlag::Pathfinding), true);
	TESTEQUALS(AssertConfig::is_enabled(AssertFlag::PathfindingStrict), false);

	// Disable all, then enable a flag combination.
	AssertConfig::configure("none,pathfinding+movement");
	TESTEQUALS(AssertConfig::is_enabled(AssertFlag::Pathfinding), true);
	TESTEQUALS(AssertConfig::is_enabled(AssertFlag::Movement), true);
	TESTEQUALS(AssertConfig::is_enabled(AssertFlag::AI), false);
	TESTEQUALS(AssertConfig::is_enabled(AssertFlag::Navigation), true);

	// Subtract a flag from the combination.
	AssertConfig::configure("-movement");
	TESTEQUALS(AssertConfig::is_enabled(AssertFlag::Pathfinding), true);
	TESTEQUALS(AssertConfig::is_enabled(AssertFlag::Movement), false);

	// Per-assertion named disable overrides an enabled flag group.
	AssertConfig::configure("-pathfinding.astar_budget");
	TESTEQUALS(AssertConfig::is_enabled(AssertFlag::Pathfinding, "pathfinding.astar_budget"), false);
	TESTEQUALS(AssertConfig::is_enabled(AssertFlag::Pathfinding, "pathfinding.work_probe_budget"), true);

	// Per-assertion named enable overrides a disabled flag group.
	AssertConfig::configure("none,+movement.replan_limit");
	TESTEQUALS(AssertConfig::is_enabled(AssertFlag::Pathfinding), false);
	TESTEQUALS(AssertConfig::is_enabled(AssertFlag::PathfindingStrict, "movement.replan_limit"), true);

	// Runtime parameters and failure mode.
	AssertConfig::configure("pathfinding,pathfinding.max_expansions=128,mode=log");
	TESTEQUALS(AssertConfig::get_param_int("pathfinding.max_expansions", 65536), 128);
	TESTEQUALS(AssertConfig::get_mode() == AssertMode::Log, true);

#if OPENAGE_DEBUG_ASSERTS_COMPILED
	// In Log mode, a failing enabled assertion must not throw.
	OPENAGE_ASSERT_PATH_NAMED("pathfinding.test_log_only", false, ("expected log-only failure"));

	// In Throw mode, a failing enabled assertion must throw Error.
	AssertConfig::configure("mode=throw");
	TESTTHROWS(OPENAGE_ASSERT_PATH_NAMED("pathfinding.test_throw", false, ("expected throw")));

	// Disabling the specific assertion suppresses the throw.
	AssertConfig::configure("-pathfinding.test_throw");
	OPENAGE_ASSERT_PATH_NAMED("pathfinding.test_throw", false, ("must be suppressed"));
#endif
}

} // namespace tests

} // namespace openage::error
