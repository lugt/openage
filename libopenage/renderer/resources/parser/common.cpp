// Copyright 2023-2024 the openage authors. See copying.md for legal info.

#include "common.h"

#include <charconv>
#include <cmath>
#include <stdexcept>
#include <system_error>

#include "error/error.h"
#include "testing/testing.h"
#include "util/strings.h"


namespace openage::renderer::resources::parser {

void require_arguments(const std::vector<std::string> &args, size_t count) {
	ENSURE(not args.empty(), "Missing asset metadata attribute");
	ENSURE(args.size() >= count,
	       "Asset metadata attribute " << args.front() << " requires at least "
	                                   << count - 1 << " arguments, got " << args.size() - 1);
}

std::vector<std::string> parse_keyword_argument(const std::string &arg) {
	auto parts = util::split(arg, '=');
	ENSURE(parts.size() == 2 and not parts[0].empty() and not parts[1].empty(),
	       "Expected name=value in asset metadata, got " << arg);
	return parts;
}

template <typename T>
static T parse_integer(const std::string &arg, int base) {
	T value{};
	const auto end = arg.data() + arg.size();
	const auto result = std::from_chars(arg.data(), end, value, base);
	ENSURE(result.ec == std::errc{} and result.ptr == end,
	       "Invalid integer in asset metadata: " << arg);
	return value;
}

size_t parse_unsigned(const std::string &arg, int base) {
	return parse_integer<size_t>(arg, base);
}

int parse_signed(const std::string &arg) {
	return parse_integer<int>(arg, 10);
}

float parse_float(const std::string &arg) {
	size_t parsed{};
	float value{};
	try {
		value = std::stof(arg, &parsed);
	}
	catch (const std::logic_error &) {
		throw Error{MSG(err) << "Invalid number in asset metadata: " << arg};
	}
	ENSURE(parsed == arg.size() and std::isfinite(value), "Invalid number in asset metadata: " << arg);
	return value;
}

std::string parse_quoted_path(const std::string &arg) {
	ENSURE(arg.size() > 2 and arg.front() == '"' and arg.back() == '"',
	       "Expected a quoted path in asset metadata, got " << arg);
	return arg.substr(1, arg.size() - 2);
}

size_t parse_version(const std::vector<std::string> &args) {
	require_arguments(args, 2);
	return parse_unsigned(args[1]);
}

TextureData parse_texture(const std::vector<std::string> &args) {
	require_arguments(args, 3);
	// TODO: Splitting at the space char assumes that the path string contains no
	// space. While the space char is not allowed because of nyan naming requirements,
	// it should result in an error if wrongly used here.
	TextureData texture;

	texture.texture_id = parse_unsigned(args[1]);

	texture.path = parse_quoted_path(args[2]);

	return texture;
}

float parse_scalefactor(const std::vector<std::string> &args) {
	require_arguments(args, 2);
	return parse_float(args[1]);
}

} // namespace openage::renderer::resources::parser

namespace openage::renderer::resources::parser::tests {

void argument_bounds() {
	TESTEQUALS(parse_version({"version", "1"}), 1);
	TESTEQUALS(parse_texture({"texture", "0", "\"tile.texture\""}).path, "tile.texture");
	TESTTHROWS(parse_version({"version"}));
	TESTTHROWS(parse_texture({"texture", "0"}));
	TESTTHROWS(parse_texture({"texture", "0", "tile.texture"}));
	TESTTHROWS(parse_scalefactor({"scalefactor"}));
	TESTTHROWS(parse_scalefactor({"scalefactor", "nan"}));
	TESTTHROWS(parse_version({"version", "-1"}));
	TESTTHROWS(parse_version({"version", "1x"}));
	TESTTHROWS(parse_keyword_argument("mode"));
	TESTTHROWS(parse_keyword_argument("mode="));
	TESTTHROWS(parse_keyword_argument("=loop"));
	const auto option = parse_keyword_argument("mode=loop");
	TESTEQUALS(option.back(), "loop");
}

} // namespace openage::renderer::resources::parser::tests
