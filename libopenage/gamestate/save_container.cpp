// Copyright 2026+ the openage authors. See copying.md for legal info.

module;

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <istream>
#include <limits>
#include <set>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

#include "error/error.h"

export module openage.gamestate.save_container;


namespace openage::gamestate::save_container {

/** Container signature and initial section schema version. */
export inline constexpr std::string_view magic{"OASAVE\r\n"};
export inline constexpr uint16_t section_version = 1;
export inline constexpr uint16_t required = 1;

/** Section payload, identified by its four-byte tag. */
export struct Section {
	std::string tag;
	std::string data;
	uint16_t version = section_version;
	uint16_t flags = required;
};

/** On-disk location and integrity information for a section. */
export struct Entry {
	std::string tag;
	uint16_t version;
	uint16_t flags;
	uint64_t offset;
	uint64_t size;
	uint32_t checksum;
};

/** Length-delimited record or field. */
export struct Item {
	uint16_t id;
	uint16_t flags;
	std::string_view data;
};

/** Append a fixed-width, little-endian integer. */
export template <typename T>
void write_integer(std::string &out, T value) {
	auto bits = std::bit_cast<std::make_unsigned_t<T>>(value);
	for (size_t i = 0; i < sizeof(T); ++i) {
		out.push_back(static_cast<char>(bits & 0xff));
		bits >>= 8;
	}
}

/** Consume an exact byte range from the input. */
export std::string_view take(std::string_view &in, size_t size) {
	ENSURE(size <= in.size(), "Truncated save data");
	const auto result = in.substr(0, size);
	in.remove_prefix(size);
	return result;
}

/** Consume a fixed-width, little-endian integer. */
export template <typename T>
T read_integer(std::string_view &in) {
	const auto bytes = take(in, sizeof(T));
	std::make_unsigned_t<T> bits = 0;
	for (auto it = bytes.rbegin(); it != bytes.rend(); ++it) {
		bits = static_cast<decltype(bits)>((bits << 8) | static_cast<unsigned char>(*it));
	}
	return std::bit_cast<T>(bits);
}

/** Encode a tagged record or field. */
export void write_item(std::string &out, uint16_t id, uint16_t flags, std::string_view data) {
	ENSURE(data.size() <= std::numeric_limits<uint32_t>::max(), "Save record is too large");
	write_integer(out, id);
	write_integer(out, flags);
	write_integer(out, static_cast<uint32_t>(data.size()));
	out.append(data);
}

/** Decode a tagged record or field and advance the input. */
export Item read_item(std::string_view &in) {
	const auto id = read_integer<uint16_t>(in);
	const auto flags = read_integer<uint16_t>(in);
	const auto size = read_integer<uint32_t>(in);
	return {id, flags, take(in, size)};
}

namespace {

constexpr uint16_t version = 1;
constexpr uint16_t header_size = 32;
constexpr uint16_t entry_size = 32;

constexpr auto crc_table = [] {
	std::array<uint32_t, 256> table{};
	for (uint32_t i = 0; i < table.size(); ++i) {
		uint32_t value = i;
		for (int bit = 0; bit < 8; ++bit) {
			value = (value >> 1) ^ ((value & 1) ? 0xedb88320u : 0u);
		}
		table[i] = value;
	}
	return table;
}();

uint32_t crc32(std::string_view bytes) {
	uint32_t value = 0xffffffff;
	for (const auto byte : bytes) {
		value = (value >> 8) ^ crc_table[(value ^ static_cast<unsigned char>(byte)) & 0xff];
	}
	return value ^ 0xffffffff;
}

std::string read_bytes(std::istream &in, uint64_t offset, uint64_t size) {
	ENSURE(size <= std::string{}.max_size() and size <= static_cast<uint64_t>(std::numeric_limits<std::streamsize>::max()),
	       "Save section is too large");
	in.seekg(static_cast<std::streamoff>(offset));
	std::string bytes(static_cast<size_t>(size), '\0');
	ENSURE(in.read(bytes.data(), static_cast<std::streamsize>(bytes.size())), "Cannot read save data");
	return bytes;
}

bool valid_tag(std::string_view tag) {
	return tag.size() == 4 and std::ranges::all_of(tag, [](char ch) {
		return (ch >= 'A' and ch <= 'Z') or (ch >= '0' and ch <= '9');
	});
}

} // namespace

/** Write sections followed by their directory. */
export std::string encode(const std::vector<Section> &sections) {
	ENSURE(sections.size() <= std::numeric_limits<uint16_t>::max(), "Too many save sections");
	std::string out(header_size, '\0');
	std::string directory;
	std::set<std::string_view> tags;
	for (const auto &[tag, data, schema_version, flags] : sections) {
		ENSURE(valid_tag(tag) and tags.insert(tag).second, "Invalid or duplicate save section " << tag);
		directory += tag;
		write_integer(directory, schema_version);
		write_integer(directory, flags);
		write_integer(directory, static_cast<uint64_t>(out.size()));
		write_integer(directory, static_cast<uint64_t>(data.size()));
		write_integer(directory, crc32(data));
		write_integer(directory, uint32_t{0});
		out += data;
	}

	std::string header{magic};
	write_integer(header, version);
	write_integer(header, header_size);
	write_integer(header, entry_size);
	write_integer(header, static_cast<uint16_t>(sections.size()));
	write_integer(header, static_cast<uint64_t>(out.size()));
	write_integer(header, crc32(directory));
	write_integer(header, uint32_t{0});
	out.replace(0, header_size, header);
	out += directory;
	return out;
}

/** Validate and return the section directory without reading section payloads. */
export std::vector<Entry> read_directory(std::istream &in) {
	in.seekg(0, std::ios::end);
	const auto end = in.tellg();
	ENSURE(end >= header_size, "Invalid openage save header");
	const auto file_size = static_cast<uint64_t>(end);
	const auto header_bytes = read_bytes(in, 0, header_size);
	std::string_view header{header_bytes};
	ENSURE(take(header, magic.size()) == magic and read_integer<uint16_t>(header) == version,
	       "Unsupported openage save format");
	const auto header_bytes_count = read_integer<uint16_t>(header);
	const auto stride = read_integer<uint16_t>(header);
	const auto count = read_integer<uint16_t>(header);
	const auto directory_offset = read_integer<uint64_t>(header);
	const auto checksum = read_integer<uint32_t>(header);
	const auto directory_size = uint64_t{count} * stride;
	ENSURE(header_bytes_count >= header_size and stride >= entry_size
	           and directory_offset >= header_bytes_count and directory_offset <= file_size
	           and directory_size == file_size - directory_offset,
	       "Invalid openage save directory");
	const auto directory_bytes = read_bytes(in, directory_offset, directory_size);
	ENSURE(crc32(directory_bytes) == checksum, "Save directory checksum mismatch");
	std::string_view directory{directory_bytes};
	std::vector<Entry> entries;
	std::set<std::string> tags;
	for (uint16_t i = 0; i < count; ++i) {
		auto row = take(directory, stride);
		Entry entry{
			std::string{take(row, 4)},
			read_integer<uint16_t>(row),
			read_integer<uint16_t>(row),
			read_integer<uint64_t>(row),
			read_integer<uint64_t>(row),
			read_integer<uint32_t>(row),
		};
		ENSURE(valid_tag(entry.tag) and tags.insert(entry.tag).second, "Invalid or duplicate save section " << entry.tag);
		ENSURE(entry.offset >= header_bytes_count and entry.offset <= directory_offset
		           and entry.size <= directory_offset - entry.offset,
		       "Save section is outside the payload: " << entry.tag);
		entries.push_back(std::move(entry));
	}

	auto by_offset = entries;
	std::ranges::sort(by_offset, [](const Entry &left, const Entry &right) {
		return left.offset < right.offset or (left.offset == right.offset and left.size < right.size);
	});
	uint64_t next_offset = header_bytes_count;
	for (const auto &entry : by_offset) {
		ENSURE(entry.offset >= next_offset, "Overlapping save sections");
		next_offset = entry.offset + entry.size;
	}
	return entries;
}

/** Read and validate one section identified by a directory entry. */
export std::string read_section(std::istream &in, const Entry &entry) {
	auto data = read_bytes(in, entry.offset, entry.size);
	ENSURE(crc32(data) == entry.checksum, "Save checksum mismatch for " << entry.tag);
	return data;
}


} // namespace openage::gamestate::save_container
