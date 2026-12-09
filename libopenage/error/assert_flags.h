// Copyright 2026+ the openage authors. See copying.md for legal info.

#pragma once

#include <cstdint>
// pxd: from libcpp cimport bool
// pxd: from libcpp.string cimport string
#include <string>
#include <string_view>

#include "../log/message.h"
#include "../util/compiler.h"


namespace openage::error {

/**
 * Bitmask flags controlling runtime-configurable debug assertions.
 * Flags can be combined with bitwise `|` (e.g. AssertFlag::Pathfinding | AssertFlag::Movement)
 * and toggled at runtime via CLI (`--assert-flags`), environment (`OPENAGE_ASSERT_FLAGS`),
 * or the AssertConfig C++ API.
 */
enum class AssertFlag : uint64_t {
	None = 0,
	General = 1ULL << 0,
	Pathfinding = 1ULL << 1,
	Movement = 1ULL << 2,
	Gamestate = 1ULL << 3,
	Economy = 1ULL << 4,
	Combat = 1ULL << 5,
	AI = 1ULL << 6,
	Visibility = 1ULL << 7,
	Renderer = 1ULL << 8,
	Network = 1ULL << 9,
	PathfindingStrict = 1ULL << 10,

	// Built-in flag combinations.
	Navigation = Pathfinding | Movement,
	Simulation = Pathfinding | Movement | Gamestate | Economy | Combat | AI | Visibility,
	Default = General | Pathfinding | Movement | Gamestate | Economy | Combat | AI | Visibility | Renderer | Network,
	All = ~uint64_t{0},
};

constexpr AssertFlag operator|(AssertFlag a, AssertFlag b) noexcept {
	return static_cast<AssertFlag>(static_cast<uint64_t>(a) | static_cast<uint64_t>(b));
}

constexpr AssertFlag operator&(AssertFlag a, AssertFlag b) noexcept {
	return static_cast<AssertFlag>(static_cast<uint64_t>(a) & static_cast<uint64_t>(b));
}

constexpr AssertFlag operator~(AssertFlag a) noexcept {
	return static_cast<AssertFlag>(~static_cast<uint64_t>(a));
}

constexpr AssertFlag &operator|=(AssertFlag &a, AssertFlag b) noexcept {
	a = a | b;
	return a;
}

constexpr AssertFlag &operator&=(AssertFlag &a, AssertFlag b) noexcept {
	a = a & b;
	return a;
}

constexpr bool has_any_flag(AssertFlag mask, AssertFlag flags) noexcept {
	return (static_cast<uint64_t>(mask) & static_cast<uint64_t>(flags)) != 0;
}

/**
 * Failure behavior when a runtime-enabled assertion fails.
 */
enum class AssertMode : uint8_t {
	Throw = 0,
	Log = 1,
};

/**
 * Global runtime configuration for debug assertions:
 * - Flag bitmask and flag combinations (e.g. `pathfinding+movement`, `navigation`, `all`, `none`)
 * - Per-assertion name overrides (`+pathfinding.astar_budget`, `-movement.replan_limit`)
 * - Named numeric/string parameters (`pathfinding.max_expansions=65536`, `mode=log`)
 *
 * pxd:
 * cppclass AssertConfig:
 *     @staticmethod
 *     void configure(const string &spec) except +
 *     @staticmethod
 *     void reset_defaults() noexcept
 *     @staticmethod
 *     string describe() except +
 */
class OAAPI AssertConfig {
public:
	/**
	 * Apply a comma-separated specification string, left-to-right:
	 *   - `all`, `default`, `none`/`off`: set the base flag mask
	 *   - `flag`, `flag1|flag2`, `flag1+flag2`: enable flag(s)
	 *   - `+flag`, `+name`: enable flag(s) or force-enable a specific named assertion
	 *   - `-flag`, `-name`: disable flag(s) or force-disable a specific named assertion
	 *   - `key=value`: set a runtime assertion parameter (`mode=throw|log`, numeric thresholds)
	 */
	static void configure(const std::string &spec);

	/** Reset flags, overrides, mode, and parameters to build defaults (and re-read OPENAGE_ASSERT_FLAGS). */
	static void reset_defaults() noexcept;

	/** Set the exact flag bitmask directly. */
	static void set_flags(AssertFlag flags) noexcept;

	/** Enable one or more flags in the active mask. */
	static void enable_flags(AssertFlag flags) noexcept;

	/** Disable one or more flags in the active mask. */
	static void disable_flags(AssertFlag flags) noexcept;

	/** Return the currently active flag bitmask. */
	static AssertFlag get_flags() noexcept;

	/** Force-enable a specific named assertion regardless of its flag group. */
	static void enable_assertion(std::string_view name);

	/** Force-disable a specific named assertion even when its flag group is enabled. */
	static void disable_assertion(std::string_view name);

	/** Check whether an assertion gated by `flags` (and optional `name`) is currently active. */
	static bool is_enabled(AssertFlag flags, std::string_view name = {}) noexcept;

	/** Set or read failure mode (Throw vs Log). */
	static void set_mode(AssertMode mode) noexcept;
	static AssertMode get_mode() noexcept;

	/** Set or query runtime assertion parameters (e.g. `pathfinding.max_expansions`). */
	static void set_param(std::string_view key, std::string_view value);
	static int64_t get_param_int(std::string_view key, int64_t default_value) noexcept;
	static double get_param_double(std::string_view key, double default_value) noexcept;

	/** Return a human-readable summary of the active assertion configuration. */
	static std::string describe();
};

/**
 * Dispatch an assertion failure according to AssertConfig::get_mode()
 * (throw Error in Throw mode, or log error in Log mode).
 */
OAAPI void handle_assert_failure(const log::message &msg);

/**
 * Compile-time switch: debug assertions compile out to no-ops in Release builds
 * (`NDEBUG` defined) unless `OPENAGE_ENABLE_DEBUG_ASSERTS` is explicitly defined.
 */
#if !defined(NDEBUG) || defined(OPENAGE_ENABLE_DEBUG_ASSERTS)
#define OPENAGE_DEBUG_ASSERTS_COMPILED 1
#else
#define OPENAGE_DEBUG_ASSERTS_COMPILED 0
#endif

} // namespace openage::error
