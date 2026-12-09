// Copyright 2013-2023 the openage authors. See copying.md for legal info.

#pragma once

#include <exception>

// pxd: from libcpp cimport bool
#include <cstdarg>
#include <cstdio>
#include <iostream>
#include <memory>
#include <stdexcept>
// pxd: from libcpp.string cimport string
#include <string>

#include "../util/compiler.h"
// pxd: from libopenage.log.message cimport message
#include "../log/message.h"
#include "assert_flags.h"

// pxd: from libopenage.error.backtrace cimport Backtrace
namespace openage {
namespace error {
// forward-declaration to avoid the header include.
class Backtrace;
} // namespace error
} // namespace openage

namespace openage {
namespace pyinterface {
// forward-declaration for use in the 'friend' declaration below.
class PyException;
} // namespace pyinterface
} // namespace openage


namespace openage {
namespace error {

/**
 * Openage base exception type; the constructor usage is analogous to
 * log::log().
 *
 * pxd:
 *
 * cppclass Error:
 *     message msg
 *
 *     string type_name() except +
 *     const char *what() except +
 *     void rethrow_cause() except +
 *     void trim_backtrace() except +
 *     @staticmethod
 *     void debug_break_on_create(bool state) except +
 *
 *     Backtrace *backtrace
 */
class OAAPI Error : public std::runtime_error {
public:
	/**
	 * @param msg
	 *     As with log::log()
	 * @param generate_backtrace
	 *     If true, some platform-specific code is run to collect
	 *     traceback information (e.g.: backtrace (3))
	 *     (default true).
	 *     The performance impacts should be not too bad, as only
	 *     program counter pointers are collected.
	 * @param store_cause
	 *     If true, a pointer to the causing exception is
	 *     collected and stored (default true).
	 */
	Error(const log::message &msg, bool generate_backtrace = true, bool store_cause = true);


	/**
	 * Stores a pointer to the currently-handled exception in this->cause.
	 */
	void store_cause();


	/**
	 * Calls this->backtrace->trim_to_current_stack_frame(),
	 * if this->backtrace is not nullptr.
	 *
	 * Designed to be used in catch clauses, to strip away all those
	 * unneeded symbols from program init upwards.
	 *
	 * Automatically called for cause exceptions, and when storing cause exceptions,
	 * and by the to_py converter.
	 */
	void trim_backtrace();


	/**
	 * The error message.
	 */
	log::message msg;


	/**
	 * The (optional) backtrace.
	 */
	std::shared_ptr<Backtrace> backtrace;


	/**
	 * Re-throws the exception cause, if the exception has one.
	 * Otherwise, does nothing.
	 *
	 * Use this when handling the exception, to handle the cause.
	 */
	void rethrow_cause() const;


	/**
	 * The type name of the exception (for pretty-printing in case
	 * the exception hierarchy is used).
	 * Uses typeid internally.
	 */
	virtual std::string type_name() const;


	/**
	 * Returns the message's content.
	 */
	const char *what() const noexcept override;

	/**
	 * Turn on debug breaks in the constructor
	 */
	static void debug_break_on_create(bool state);

private:
	friend pyinterface::PyException;


	/**
	 * Constructs an empty error.
	 * For use by our friend, pyinterface::PyException.
	 */
	Error();


	/**
	 * Re-throw this with rethrow_cause().
	 */
	std::exception_ptr cause;
};


std::ostream &operator<<(std::ostream &os, const Error &e);


[[deprecated("add message to the ENSURE before pushing, please")]] inline std::string no_ensuring_message() {
	return std::string{};
}

// ENSURE(condition, errormessage << variable << etcetc)
#define ENSURE(...) \
	do { \
		if (not OPENAGE_ENS_FIRST(__VA_ARGS__)) [[unlikely]] { \
			throw ::openage::error::Error(MSG(err) OPENAGE_ENS_REST(__VA_ARGS__)); \
		} \
	} \
	while (0)

/*
 *  expands to the first argument
 * Modified for MSVC using the technique by Jeff Walden
 * https://stackoverflow.com/a/9338429
 */
#define OPENAGE_PP_GLUE(macro, args) macro args
#define OPENAGE_ENS_FIRST(...) OPENAGE_PP_GLUE(OPENAGE_ENS_FIRST_HELPER, (__VA_ARGS__, throwaway))
#define OPENAGE_ENS_FIRST_HELPER(first, ...) (first)

/*
 * Standard alternative to GCC's ##__VA_ARGS__ trick (Richard Hansen)
 * http://stackoverflow.com/a/11172679/4742108
 *
 * If there's only one argument, expands to << ::openage::error::no_ensuring_message()
 * If there is more than one argument, expands to a '<<' followed by everything but
 * the first argument. Only supports up to 2 arguments but can be trivially expanded.
 */
#define OPENAGE_ENS_REST(...) OPENAGE_PP_GLUE(OPENAGE_ENS_REST_HELPER(OPENAGE_ENS_NUM(__VA_ARGS__)), (__VA_ARGS__))
#define OPENAGE_ENS_REST_HELPER(qty) OPENAGE_ENS_REST_HELPER1(qty)
#define OPENAGE_ENS_REST_HELPER1(qty) OPENAGE_ENS_REST_HELPER2(qty)
#define OPENAGE_ENS_REST_HELPER2(qty) OPENAGE_ENS_REST_HELPER_##qty
#define OPENAGE_ENS_REST_HELPER_ONE(first) << ::openage::error::no_ensuring_message()
#define OPENAGE_ENS_REST_HELPER_TWOORMORE(first, ...) << __VA_ARGS__
#define OPENAGE_ENS_NUM(...) OPENAGE_ENS_NUM_IMPL((__VA_ARGS__, TWOORMORE, ONE, throwaway))
#define OPENAGE_ENS_NUM_IMPL(args) OPENAGE_ENS_SELECT_2ND args
#define OPENAGE_ENS_SELECT_2ND(a1, a2, a3, ...) a3

inline std::string format_is_true_msg(const char *fmt, ...) {
	va_list args;
	va_start(args, fmt);
	va_list args_copy;
	va_copy(args_copy, args);
	const int len = std::vsnprintf(nullptr, 0, fmt, args);
	va_end(args);
	if (len <= 0) {
		va_end(args_copy);
		return fmt ? std::string{fmt} : std::string{};
	}
	std::string buf(static_cast<size_t>(len) + 1, '\0');
	std::vsnprintf(buf.data(), buf.size(), fmt, args_copy);
	va_end(args_copy);
	buf.resize(static_cast<size_t>(len));
	return buf;
}

/**
 * Compiler-style assertion: fails hard with a formatted Error instead of
 * allowing null dereference or out-of-bounds segfaults.
 * Usage: Is_True(cond, ("format %s", arg));
 */
#define Is_True(Condition, MsgTuple) \
	do { \
		if (not (Condition)) [[unlikely]] { \
			throw ::openage::error::Error( \
				MSG(err) << "Assertion failed (" #Condition "): " \
				         << ::openage::error::format_is_true_msg MsgTuple); \
		} \
	} \
	while (0)

/**
 * Release-strippable, runtime-flag-configurable debug assertions.
 *
 * In Release builds (NDEBUG defined, unless OPENAGE_ENABLE_DEBUG_ASSERTS is set),
 * these expand to no-ops with zero runtime overhead.
 * In Debug builds, each assertion is gated by an AssertFlag (or bitwise combination)
 * and optional assertion name, configurable via `--assert-flags` / `OPENAGE_ASSERT_FLAGS`.
 */
#if OPENAGE_DEBUG_ASSERTS_COMPILED
#define OPENAGE_ASSERT_FLAG_ENABLED(Flags) \
	(::openage::error::AssertConfig::is_enabled((Flags)))

#define OPENAGE_ASSERT_NAMED_ENABLED(Flags, Name) \
	(::openage::error::AssertConfig::is_enabled((Flags), (Name)))

#define OPENAGE_ASSERT_FLAG(Flags, Condition, MsgTuple) \
	do { \
		if (::openage::error::AssertConfig::is_enabled((Flags)) and not (Condition)) [[unlikely]] { \
			::openage::error::handle_assert_failure( \
				MSG(err) << "Debug assertion failed (" #Condition "): " \
				         << ::openage::error::format_is_true_msg MsgTuple); \
		} \
	} \
	while (0)

#define OPENAGE_ASSERT_FLAG_NAMED(Flags, Name, Condition, MsgTuple) \
	do { \
		if (::openage::error::AssertConfig::is_enabled((Flags), (Name)) and not (Condition)) [[unlikely]] { \
			::openage::error::handle_assert_failure( \
				MSG(err) << "Debug assertion [" << (Name) << "] failed (" #Condition "): " \
				         << ::openage::error::format_is_true_msg MsgTuple); \
		} \
	} \
	while (0)
#else
#define OPENAGE_ASSERT_FLAG_ENABLED(Flags) (false)
#define OPENAGE_ASSERT_NAMED_ENABLED(Flags, Name) (false)
#define OPENAGE_ASSERT_FLAG(Flags, Condition, MsgTuple) ((void)0)
#define OPENAGE_ASSERT_FLAG_NAMED(Flags, Name, Condition, MsgTuple) ((void)0)
#endif

#define OPENAGE_ASSERT_PATH(Condition, MsgTuple) \
	OPENAGE_ASSERT_FLAG(::openage::error::AssertFlag::Pathfinding, Condition, MsgTuple)

#define OPENAGE_ASSERT_PATH_NAMED(Name, Condition, MsgTuple) \
	OPENAGE_ASSERT_FLAG_NAMED(::openage::error::AssertFlag::Pathfinding, Name, Condition, MsgTuple)

} // namespace error

using error::Error;

} // namespace openage
