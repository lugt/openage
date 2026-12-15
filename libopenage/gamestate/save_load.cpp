// Copyright 2026+ the openage authors. See copying.md for legal info.

#include "save_load.h"

#include <algorithm>
#include <any>
#include <bit>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <limits>
#include <locale>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include <QByteArray>
#include <QSaveFile>

#include "coord/phys.h"
#include "error/error.h"
#include "event/event.h"
#include "event/event_loop.h"
#include "gamestate/activity/activity.h"
#include "gamestate/component/api/attack.h"
#include "gamestate/component/api/build.h"
#include "gamestate/component/api/gather.h"
#include "gamestate/component/api/live.h"
#include "gamestate/component/api/move.h"
#include "gamestate/component/internal/activity.h"
#include "gamestate/component/internal/ownership.h"
#include "gamestate/component/internal/position.h"
#include "gamestate/component/types.h"
#include "gamestate/entity_factory.h"
#include "gamestate/event/economy_action.h"
#include "gamestate/event/gather.h"
#include "gamestate/event/send_command.h"
#include "gamestate/game.h"
#include "gamestate/game_entity.h"
#include "gamestate/game_state.h"
#include "gamestate/manager.h"
#include "gamestate/map.h"
#include "gamestate/player.h"
#include "gamestate/simulation.h"
#include "gamestate/system/activity.h"
#include "log/log.h"
#include "scenario/dynamic_occupancy.h"
#include "scenario/trigger/trigger_runtime.h"
#include "testing/testing.h"
#include "time/clock.h"
#include "time/time_loop.h"
#include "util/path.h"

import openage.gamestate.commerce;
import openage.gamestate.relic;
import openage.gamestate.ai.checkpoint;
import openage.gamestate.save_container;
import openage.gamestate.wildlife;


namespace openage::gamestate {

namespace {

const nyan::fqon_t ATTR_HEALTH = "de2_base.data.util.attribute.types.Health";
constexpr std::string_view SAVE_VERSION = "OPENAGE_SAVE_V2";
using ProductionCheckpoint = event::EconomyActionHandler::Checkpoint;
using GatherPhase = event::GatherHandler::Phase;

struct ProductionCompletion {
	entity_id_t actor;
	time::time_t at;
	uint64_t token = 0;
};

struct SavedResource {
	int64_t remaining;
	bool felled;
	bool dead;
};

struct SavedGather {
	uint64_t order;
	entity_id_t target;
	std::string resource;
	uint32_t retries;
	component::GatherCargo cargo;
	std::optional<coord::phys3> last_spot;
};

struct SavedAction {
	entity_id_t actor;
	time::time_t at;
	std::string handler;
	openage::event::EventHandler::param_map::map_t params;
};

struct SavedConstruction {
	double progress = 0.0;
	double seconds = 0.0;
	time::time_t last_update{};
	uint64_t generation = 0;
	bool ordered = false;
	std::map<entity_id_t, uint64_t> assignments;
	std::set<entity_id_t> active;

	template <typename Archive>
	void checkpoint(Archive &ar) {
		ar(this->progress, this->seconds, this->last_update, this->generation,
		   this->ordered, this->assignments, this->active);
	}
};

struct SavedProjectile {
	ActiveProjectile trajectory{.start = {0, 0, 0}, .aim_point = {0, 0, 0}, .launch_time = {}, .impact_time = {}};
	int64_t damage = 0;
	std::string attribute;

	template <typename Archive>
	void checkpoint(Archive &ar) {
		auto &p = this->trajectory;
		ar(p.attacker_id, p.owner, p.target_id, p.start, p.aim_point, p.launch_time, p.impact_time,
		   p.speed, p.hit_radius, p.splash_radius, this->damage, this->attribute);
	}
};

std::string checkpoint_hex(const std::string &bytes) {
	return QByteArray::fromStdString(bytes).toHex().toStdString();
}

std::string read_checkpoint_hex(const std::string &text) {
	const auto decoded = QByteArray::fromHex(QByteArray::fromStdString(text));
	ENSURE(not decoded.isEmpty() and decoded.toHex().toStdString() == text, "Invalid checkpoint encoding");
	return decoded.toStdString();
}

std::string escape_field(std::string_view input) {
	std::string out;
	out.reserve(input.size());
	for (char ch : input) {
		if (ch == '\\') {
			out += "\\\\";
		}
		else if (ch == '|') {
			out += "\\p";
		}
		else if (ch == '\n') {
			out += "\\n";
		}
		else if (ch == '\r') {
			out += "\\r";
		}
		else {
			out.push_back(ch);
		}
	}
	return out;
}

std::string unescape_field(std::string_view input) {
	std::string out;
	out.reserve(input.size());
	for (size_t i = 0; i < input.size(); ++i) {
		if (input[i] == '\\' and i + 1 < input.size()) {
			const char next = input[++i];
			if (next == '\\') {
				out.push_back('\\');
			}
			else if (next == 'p') {
				out.push_back('|');
			}
			else if (next == 'n') {
				out.push_back('\n');
			}
			else if (next == 'r') {
				out.push_back('\r');
			}
			else {
				out.push_back(next);
			}
		}
		else {
			out.push_back(input[i]);
		}
	}
	return out;
}

std::vector<std::string> split_pipe(std::string_view line) {
	std::vector<std::string> fields;
	size_t start = 0;
	for (size_t i = 0; i <= line.size(); ++i) {
		if (i == line.size() or line[i] == '|') {
			fields.push_back(unescape_field(line.substr(start, i - start)));
			start = i + 1;
		}
	}
	return fields;
}

template <typename T>
T parse_integer(std::string_view text) {
	T value{};
	const auto end = text.data() + text.size();
	const auto result = std::from_chars(text.data(), end, value);
	ENSURE(result.ec == std::errc{} and result.ptr == end, "Invalid save integer: " << text);
	return value;
}

double parse_decimal(const std::string &text) {
	std::istringstream in{text};
	in.imbue(std::locale::classic());
	double value{};
	ENSURE((in >> std::noskipws >> value) and in.eof() and std::isfinite(value), "Invalid save decimal: " << text);
	return value;
}

struct RecordSchema {
	std::string_view section;
	uint16_t id;
	std::string_view name;
	std::string_view types;
};

constexpr std::string_view entity_types = "sudddiiuus";
constexpr uint16_t entity_block_version = 3;
constexpr uint32_t entity_row_size = 72;
constexpr uint32_t entity_rows_per_block = 64 * 1024 / entity_row_size;
constexpr size_t entity_id_offset = 60;
constexpr size_t entity_block_entry_size = 40;
constexpr size_t entity_block_header_size = 8;

// Keep these record and field IDs stable when extending a section.
constexpr RecordSchema schemas[]{
	{"META", 1, SAVE_VERSION, "iduuuu"},
	{"PLAY", 1, "PLAYER", "us"},
	{"PLAY", 2, "PLAYER_STATUS", "uids"},
	{"PLAY", 3, "SCORE", "uii"},
	{"PLAY", 4, "RES", "usi"},
	{"PLAY", 5, "TECH", "us"},
	{"PLAY", 6, "DIPLO", "uui"},
	{"VISI", 1, "EXPLORED", "uuus"},
	{"ENTS", 1, "ENTITY", entity_types},
	{"CURV", 1, "POSITION_KEY", "uiiii"},
	{"CURV", 2, "ANGLE_KEY", "uii"},
	{"ECON", 1, "MARKET", "iii"},
	{"ECON", 2, "TRIBUTE", "uusiid"},
	{"ECON", 3, "TRADE_PROFIT", "ui"},
	{"ECON", 4, "TRADE_ROUTE", "uuuiuu"},
	{"PROD", 1, "PRODUCTION", "u"},
	{"PROD", 2, "JOB", "uuuiidussdc"},
	{"PROD", 3, "COMPLETION", "ui"},
	{"PROD", 4, "ORPHAN_PRODUCER", "u"},
	{"ACTN", 1, "RESOURCE_STATE", "uiuu"},
	{"ACTN", 2, "GATHER_STATE", "uuusussiiiiu"},
	{"ACTN", 3, "GATHER_STEP", "uiuuuuu"},
	{"ACTN", 4, "MOVE_WAYPOINT", "uiiiii"},
	{"ACTN", 5, "MOVE_ARRIVAL", "uisii"},
	{"ACTN", 6, "MOVE_RETRY", "uiiiiu"},
	{"ACTN", 7, "CONSTRUCTION_STATE", "ux"},
	{"ACTN", 8, "CONSTRUCTION_STEP", "uiuuuuuu"},
	{"ACTN", 9, "ATTACK_STATE", "uuiuu"},
	{"ACTN", 10, "ATTACK_STEP", "uii"},
	{"ACTN", 11, "PROJECTILE_IMPACT", "x"},
	{"ACTN", 12, "REPAIR_STEP", "uiuuuuii"},
	{"ACTN", 13, "HEAL_STEP", "uiuu"},
	{"ACTN", 14, "TRANSPORT_STEP", "uiuuuiii"},
	{"ACTN", 15, "RALLY_POINT", "uiiiu"},
	{"ACTN", 16, "WILDLIFE_STATE", "x"},
	{"ACTN", 17, "ACTIVITY_GATE", "uui"},
	{"ACTN", 18, "RELIC_STATE", "uii"},
	{"ECON", 5, "TRADE_STEP", "uiuu"},
	{"AIST", 1, "AI_STATE", "x"},
	{"AIST", 2, "POPULATION_LIMIT", "i"},
	{"AIST", 3, "MATCH_TIME", "i"},
	{"TRIG", 1, "TRIGGER_STATE", "x"},
	{"TRIG", 2, "SCENARIO_ENTITY", "su"},
};

constexpr std::string_view sections[]{"META", "PLAY", "VISI", "ENTS", "ECON", "PROD", "CURV", "ACTN", "AIST", "TRIG"};

constexpr uint16_t compact_version = 2;

bool uses_strings(std::string_view tag) {
	return tag == "PLAY" or tag == "ENTS" or tag == "ECON" or tag == "PROD" or tag == "ACTN";
}

uint64_t visibility_tiles(uint64_t width, uint64_t height) {
	ENSURE(width != 0 and height != 0 and width <= uint64_t{256 * 1024 * 1024} / height,
	       "Invalid save visibility dimensions");
	return width * height;
}

std::string pack_visibility(std::string_view tiles, uint64_t count) {
	ENSURE(tiles.size() == count, "Invalid visibility size");
	std::string bitmap((count + 7) / 8, '\0');
	for (size_t i = 0; i < tiles.size(); ++i) {
		ENSURE(tiles[i] == '0' or tiles[i] == '1', "Invalid visibility tile");
		if (tiles[i] == '1') {
			bitmap[i / 8] |= static_cast<char>(1u << (i % 8));
		}
	}
	return bitmap;
}

void print_visibility(std::ostream &out, std::string_view bitmap, uint64_t count) {
	ENSURE(bitmap.size() == (count + 7) / 8, "Invalid visibility bitmap length");
	if (count % 8 != 0) {
		ENSURE((static_cast<unsigned char>(bitmap.back()) >> (count % 8)) == 0,
		       "Nonzero visibility bitmap padding");
	}
	out << '|';
	for (uint64_t i = 0; i < count; ++i) {
		out.put((static_cast<unsigned char>(bitmap[i / 8]) & (1u << (i % 8))) ? '1' : '0');
	}
}

std::string encode_field(char type, const std::string &value) {
	std::string bytes;
	if (type == 'u') {
		save_container::write_integer(bytes, parse_integer<uint64_t>(value));
	}
	else if (type == 'i') {
		save_container::write_integer(bytes, parse_integer<int64_t>(value));
	}
	else if (type == 'd') {
		save_container::write_integer(bytes, std::bit_cast<uint64_t>(parse_decimal(value)));
	}
	else if (type == 'x') {
		return read_checkpoint_hex(value);
	}
	else {
		return value;
	}
	return bytes;
}

void print_field(std::ostream &out, char type, std::string_view bytes,
                 const std::vector<std::string> *strings) {
	if (type == 'c') {
		while (not bytes.empty()) {
			const std::string_view resource = strings
				? std::string_view{save_container::resolve_string(bytes, *strings)}
				: save_container::take(bytes, save_container::read_integer<uint32_t>(bytes));
			out << '|' << escape_field(resource) << '|' << save_container::read_integer<int64_t>(bytes);
		}
		return;
	}
	out << '|';
	if (type == 'x') {
		out << checkpoint_hex(std::string{bytes});
		return;
	}
	if (type == 's') {
		if (strings) {
			const auto &value = save_container::resolve_string(bytes, *strings);
			ENSURE(bytes.empty(), "Trailing string reference data");
			out << escape_field(value);
		}
		else {
			out << escape_field(bytes);
		}
		return;
	}
	ENSURE(bytes.size() == 8, "Invalid numeric save field size");
	if (type == 'i') {
		out << save_container::read_integer<int64_t>(bytes);
	}
	else {
		const auto bits = save_container::read_integer<uint64_t>(bytes);
		if (type == 'u') {
			out << bits;
		}
		else {
			const auto value = std::bit_cast<double>(bits);
			ENSURE(std::isfinite(value), "Invalid floating-point save field");
			out << value;
		}
	}
}

entity_id_t read_entity_id(std::string_view row) {
	row.remove_prefix(entity_id_offset);
	return save_container::read_integer<entity_id_t>(row);
}

std::string pack_entity_blocks(std::string_view rows) {
	using save_container::write_integer;
	const auto row_count = rows.size() / entity_row_size;
	const auto block_count = (row_count + entity_rows_per_block - 1) / entity_rows_per_block;
	ENSURE(block_count <= std::numeric_limits<uint32_t>::max(), "Too many entity blocks");
	std::string directory;
	write_integer(directory, static_cast<uint32_t>(block_count));
	write_integer(directory, entity_row_size);
	std::string payloads;
	const auto directory_size = entity_block_header_size + block_count * entity_block_entry_size;
	while (not rows.empty()) {
		const auto count = std::min<size_t>(rows.size() / entity_row_size, entity_rows_per_block);
		const auto block = save_container::take(rows, count * entity_row_size);
		const auto compressed = save_container::compress_payload(block);
		const auto codec = uint32_t{not compressed.empty()};
		const auto stored = codec ? std::string_view{compressed} : block;
		write_integer(directory, read_entity_id(block));
		write_integer(directory, read_entity_id(block.substr(block.size() - entity_row_size)));
		write_integer(directory, static_cast<uint64_t>(directory_size + payloads.size()));
		write_integer(directory, static_cast<uint32_t>(stored.size()));
		write_integer(directory, static_cast<uint32_t>(count));
		write_integer(directory, save_container::payload_checksum(stored));
		write_integer(directory, codec);
		payloads.append(stored);
	}
	directory += payloads;
	return directory;
}

void unpack_entity_blocks(std::ostream &out, std::string_view section,
                          const save_container::Entry &entry, bool inspect,
                          const std::vector<std::string> &strings) {
	using save_container::read_integer;
	using save_container::take;
	auto header = section;
	const auto blocks = read_integer<uint32_t>(header);
	ENSURE(read_integer<uint32_t>(header) == entity_row_size, "Unsupported entity row width");
	ENSURE(blocks <= header.size() / entity_block_entry_size, "Truncated entity block directory");
	auto directory = take(header, size_t{blocks} * entity_block_entry_size);
	size_t next_offset = section.size() - header.size();
	std::optional<entity_id_t> previous;
	for (uint32_t block = 0; block < blocks; ++block) {
		const auto first = read_integer<entity_id_t>(directory);
		const auto last = read_integer<entity_id_t>(directory);
		const auto offset = read_integer<uint64_t>(directory);
		const auto size = read_integer<uint32_t>(directory);
		const auto count = read_integer<uint32_t>(directory);
		const auto checksum = read_integer<uint32_t>(directory);
		const auto codec = read_integer<uint32_t>(directory);
		ENSURE(count > 0 and count <= entity_rows_per_block and first <= last
		           and (not previous or *previous < first),
		       "Invalid entity ID range in block " << block);
		ENSURE(offset == next_offset and size <= section.size() - next_offset,
		       "Invalid entity block extent " << block);
		const auto stored = section.substr(next_offset, size);
		ENSURE(save_container::payload_checksum(stored) == checksum, "Entity block checksum mismatch " << block);
		const auto raw_size = count * entity_row_size;
		ENSURE((codec == 0 and size == raw_size) or (codec == 1 and size < raw_size),
		       "Invalid entity block encoding " << block);
		const auto decoded = codec == 1 ? save_container::decompress_payload(stored, raw_size) : std::string{};
		auto rows = codec == 1 ? std::string_view{decoded} : stored;
		ENSURE(read_entity_id(rows) == first and read_entity_id(rows.substr(raw_size - entity_row_size)) == last,
		       "Entity IDs differ from block directory " << block);
		if (inspect) {
			out << "# ENTS block=" << block << " ids=" << first << ".." << last
			    << " offset=" << entry.offset + offset << " rows=" << count
			    << " bytes=" << size << " decoded=" << raw_size << " codec=" << codec << '\n';
		}
		for (uint32_t i = 0; i < count; ++i) {
			auto row = take(rows, entity_row_size);
			const auto id = read_entity_id(row);
			ENSURE(not previous or id > *previous, "Unordered entity IDs in block " << block);
			previous = id;
			out << "ENTITY";
			for (const auto field : entity_types) {
				const auto width = field == 's' ? sizeof(uint32_t) : sizeof(uint64_t);
				print_field(out, field, take(row, width), &strings);
			}
			out << '\n';
		}
		next_offset += size;
	}
	ENSURE(next_offset == section.size(), "Trailing entity block data");
}

std::string pack_snapshot(std::string text) {
	save_container::StringTable strings;
	std::vector<save_container::Section> payloads;
	for (const auto tag : sections) {
		const bool entity_section = tag == "ENTS";
		const auto version = entity_section ? entity_block_version
		                   : uses_strings(tag) or tag == "VISI" ? compact_version : save_container::section_version;
		payloads.push_back({std::string{tag}, {}, version,
		                    tag == "ACTN" ? uint16_t{0} : save_container::required, not entity_section});
	}
	std::optional<entity_id_t> previous_entity_id;
	std::istringstream in{std::move(text)};
	for (std::string line; std::getline(in, line);) {
		auto fields = split_pipe(line);
		const auto schema = std::ranges::find(schemas, fields.front(), &RecordSchema::name);
		ENSURE(schema != std::end(schemas), "Unknown save record " << fields.front());
		if (schema->name == "JOB") {
			constexpr size_t cost_index = 11;
			ENSURE(fields.size() >= cost_index and (fields.size() - cost_index) % 2 == 0, "Invalid production costs");
			std::string costs;
			for (size_t i = cost_index; i < fields.size(); i += 2) {
				save_container::write_integer(costs, strings.intern(fields[i]));
				save_container::write_integer(costs, parse_integer<int64_t>(fields[i + 1]));
			}
			fields.resize(cost_index);
			fields.push_back(std::move(costs));
		}
		ENSURE(fields.size() == schema->types.size() + 1, "Unexpected field count for " << schema->name);
		const bool entity_row = schema->section == "ENTS";
		std::string record;
		for (size_t i = 0; i < schema->types.size(); ++i) {
			std::string bytes;
			if (schema->section == "VISI" and i == 3) {
				const auto count = visibility_tiles(parse_integer<uint64_t>(fields[2]), parse_integer<uint64_t>(fields[3]));
				bytes = pack_visibility(fields[i + 1], count);
			}
			else if (schema->types[i] == 's' and uses_strings(schema->section)) {
				save_container::write_integer(bytes, strings.intern(fields[i + 1]));
			}
			else {
				bytes = encode_field(schema->types[i], fields[i + 1]);
			}
			if (entity_row) {
				record += bytes;
			}
			else {
				save_container::write_item(record, static_cast<uint16_t>(i + 1), save_container::required, bytes);
			}
		}
		const auto section = std::ranges::find(payloads, schema->section, &save_container::Section::tag);
		if (entity_row) {
			ENSURE(record.size() == entity_row_size, "Unexpected entity row width");
			const auto id = read_entity_id(record);
			ENSURE(not previous_entity_id or id > *previous_entity_id, "Unordered entity IDs in save");
			previous_entity_id = id;
			section->data += record;
		}
		else {
			save_container::write_item(section->data, schema->id, save_container::required, record);
		}
	}
	const auto entities = std::ranges::find(payloads, "ENTS", &save_container::Section::tag);
	entities->data = pack_entity_blocks(entities->data);
	std::erase_if(payloads, [](const auto &section) {
		return section.data.empty() and (section.tag == "ACTN" or section.tag == "AIST" or section.tag == "TRIG");
	});
	payloads.push_back({"STRS", strings.encode()});
	return save_container::encode(payloads);
}

void print_section_info(std::ostream &out, const save_container::Entry &entry) {
	out << "# [" << entry.tag << "] version=" << entry.version << " offset=" << entry.offset
	    << " bytes=" << entry.size << " decoded=" << entry.decoded_size
	    << " codec=" << entry.codec << " required=" << bool(entry.flags & save_container::required) << '\n';
}

void unpack_section(std::ostream &out, std::istream &in, const save_container::Entry &entry, bool inspect,
                    const std::vector<std::string> *strings = nullptr) {
	const bool compact = entry.version == compact_version;
	const bool entity_blocks = entry.tag == "ENTS" and entry.version == entity_block_version;
	const bool known = std::ranges::find(sections, entry.tag) != std::end(sections)
	                and (entry.version == save_container::section_version
	                     or (compact and (uses_strings(entry.tag) or entry.tag == "VISI"))
	                     or entity_blocks);
	const bool required = entry.flags & save_container::required;
	const auto expected_flags = entry.tag == "ACTN" ? 0 : save_container::required;
	ENSURE(inspect or (known and entry.flags == expected_flags) or (not known and not required),
	       "Unsupported required save section " << entry.tag << " version " << entry.version);
	if (inspect) {
		print_section_info(out, entry);
	}
	if (not known) {
		return;
	}
	if ((compact and uses_strings(entry.tag)) or entity_blocks) {
		ENSURE(strings, "Missing save string table");
	}
	else {
		strings = nullptr;
	}
	ENSURE(not entity_blocks or entry.codec == 0, "Entity block directory must be directly addressable");
	const auto section = save_container::read_section(in, entry);
	if (entity_blocks) {
		unpack_entity_blocks(out, section, entry, inspect, *strings);
		return;
	}
	std::string_view records{section};
	while (not records.empty()) {
		auto record = save_container::read_item(records);
		const auto schema = std::ranges::find_if(schemas, [&](const RecordSchema &candidate) {
			return candidate.section == entry.tag and candidate.id == record.id;
		});
		if (schema == std::end(schemas)) {
			ENSURE(inspect or not (record.flags & save_container::required), "Unsupported required save record " << record.id);
			if (inspect) {
				out << "# Unknown record " << record.id << " bytes=" << record.data.size() << '\n';
			}
			continue;
		}
		std::vector<std::optional<std::string_view>> fields(schema->types.size());
		while (not record.data.empty()) {
			const auto field = save_container::read_item(record.data);
			if (field.id == 0 or field.id > fields.size()) {
				ENSURE(inspect or not (field.flags & save_container::required), "Unsupported required save field " << field.id);
				if (inspect) {
					out << "# Unknown " << schema->name << " field " << field.id << " bytes=" << field.data.size() << '\n';
				}
				continue;
			}
			ENSURE(not fields[field.id - 1], "Duplicate save field " << field.id);
			fields[field.id - 1] = field.data;
		}
		out << schema->name;
		for (size_t i = 0; i < fields.size(); ++i) {
			ENSURE(fields[i], "Missing field " << (i + 1) << " in " << schema->name);
			if (compact and entry.tag == "VISI" and i == 3) {
				auto width = *fields[1];
				auto height = *fields[2];
				print_visibility(out, *fields[i], visibility_tiles(save_container::read_integer<uint64_t>(width),
				                                                   save_container::read_integer<uint64_t>(height)));
			}
			else {
				print_field(out, schema->types[i], *fields[i], strings);
			}
		}
		out << '\n';
	}
}

std::string decode_snapshot(std::string_view bytes, bool inspect) {
	std::istringstream in{std::string{bytes}};
	const auto directory = save_container::read_directory(in);
	std::optional<std::vector<std::string>> strings;
	std::ostringstream out;
	const auto table = std::ranges::find(directory, "STRS", &save_container::Entry::tag);
	if (table != directory.end()) {
		ENSURE(table->version == save_container::section_version, "Unsupported save string table version");
		strings = save_container::read_strings(save_container::read_section(in, *table));
		if (inspect) {
			print_section_info(out, *table);
		}
	}
	out.imbue(std::locale::classic());
	out << std::setprecision(std::numeric_limits<double>::max_digits10);
	for (const auto tag : sections) {
		const auto entry = std::ranges::find(directory, tag, &save_container::Entry::tag);
		ENSURE(inspect or tag == "CURV" or tag == "ACTN" or tag == "AIST" or tag == "TRIG"
		           or entry != directory.end(),
		       "Missing save section " << tag);
		if (entry != directory.end()) {
			unpack_section(out, in, *entry, inspect, strings ? &*strings : nullptr);
		}
	}
	for (const auto &entry : directory) {
		if (entry.tag != "STRS" and std::ranges::find(sections, entry.tag) == std::end(sections)) {
			unpack_section(out, in, entry, inspect);
		}
	}
	return out.str();
}

time::time_t rebase_time(time::time_t at, time::time_t saved_at, time::time_t now) {
	const auto value = at.get_raw_value();
	const auto shift = (now - saved_at).get_raw_value();
	ENSURE((shift >= 0 and value <= time::TIME_MAX.get_raw_value() - shift)
	           or (shift < 0 and value >= time::TIME_MIN.get_raw_value() - shift),
	       "Restored event time is outside the simulation time range");
	return time::time_t::from_raw_value(value + shift);
}

void write_production(std::ostream &out, const ProductionCheckpoint &checkpoint,
                      const openage::event::EventLoop &loop, const std::set<entity_id_t> &saved_entities) {
	out << "PRODUCTION|" << checkpoint.next_token << '\n';
	std::map<entity_id_t, uint64_t> active;
	for (const auto &[actor, jobs] : checkpoint.jobs) {
		if (jobs.empty()) {
			continue;
		}
		if (not saved_entities.contains(actor)) {
			out << "ORPHAN_PRODUCER|" << actor << '\n';
		}
		active.emplace(actor, jobs.front().token);
		for (const auto &job : jobs) {
			out << "JOB|" << actor << '|' << job.owner << '|' << job.token << '|' << job.population << '|'
			    << job.started_at.get_raw_value() << '|' << job.duration << '|' << static_cast<int>(job.option.kind)
			    << '|' << escape_field(job.option.id) << '|' << escape_field(job.option.subject) << '|' << job.option.seconds;
			for (const auto &[resource, amount] : job.option.cost) {
				out << '|' << escape_field(resource) << '|' << amount;
			}
			out << '\n';
		}
	}
	if (active.empty()) {
		return;
	}
	for (const auto &scheduled : loop.get_queue().get_event_queue().get_sorted_events()) {
		if (scheduled->get_eventhandler()->id() != "game.economy_action" or scheduled->get_entity().expired()) {
			continue;
		}
		const auto &params = scheduled->get_params();
		if (not params.get("finish", false)) {
			continue;
		}
		const auto actor = params.get("actor", entity_id_t{});
		const auto found = active.find(actor);
		if (found != active.end() and params.get("token", uint64_t{}) == found->second) {
			out << "COMPLETION|" << actor << '|' << scheduled->get_time().get_raw_value() << '\n';
			active.erase(found);
		}
	}
	ENSURE(active.empty(), "A production job is missing its scheduled completion");
}

void write_actions(std::ostream &out, const openage::event::EventLoop &loop, const GameState &state,
                   const std::set<entity_id_t> &entities, time::time_t now) {
	std::map<uint64_t, ActiveProjectile> projectiles;
	for (const auto &projectile : state.get_active_projectiles(now)) {
		projectiles.emplace(projectile.id, projectile);
	}
	for (const auto &scheduled : loop.get_queue().get_event_queue().get_sorted_events()) {
		const auto &handler = scheduled->get_eventhandler()->id();
		const auto &params = scheduled->get_params();
		const auto at = scheduled->get_time().get_raw_value();
		if (scheduled->get_entity().expired()) {
			continue;
		}
		if (handler == "game.projectile_impact") {
			const auto found = projectiles.find(params.get("projectile_id", uint64_t{}));
			if (found != projectiles.end()) {
				SavedProjectile impact{found->second, params.get("damage", int64_t{}),
				                       params.get("health_fqon", nyan::fqon_t{})};
				ai::CheckpointArchive<false> archive;
				archive(impact);
				out << "PROJECTILE_IMPACT|" << checkpoint_hex(archive.finish()) << '\n';
			}
		}
		else if (handler == "game.construction") {
			const auto site = params.get("entity_id", entity_id_t{});
			if (not entities.contains(site)) {
				continue;
			}
			const auto build = state.get_game_entity(site)->try_get_component_as<component::Build>(component::component_t::BUILD);
			if (not build or not build->is_under_construction()) {
				continue;
			}
			const auto worker = params.get("worker", entity_id_t{});
			const auto is_worker_step = params.check_type<entity_id_t>("worker");
			if (is_worker_step ? not entities.contains(worker) : params.get("gen", uint64_t{}) != build->schedule_gen) {
				continue;
			}
			out << "CONSTRUCTION_STEP|" << site << '|' << at << '|' << is_worker_step << '|' << worker
			    << '|' << params.get("depart", false) << '|' << params.get("arrive", false)
			    << '|' << params.get("retry", uint32_t{})
			    << '|' << (is_worker_step ? params.get("order", uint64_t{}) : params.get("gen", uint64_t{})) << '\n';
		}
		else if (handler == "game.attack" and params.get("followup", false)) {
			for (const auto actor : params.get("entity_ids", std::vector<entity_id_t>{})) {
				if (not entities.contains(actor)) {
					continue;
				}
				const auto attack = state.get_game_entity(actor)->try_get_component_as<component::Attack>(component::component_t::ATTACK);
				if (attack and attack->is_active() and attack->get_order_id() == params.get("order_id", uint64_t{})
				    and entities.contains(attack->get_target_id())) {
					out << "ATTACK_STEP|" << actor << '|' << at << '|' << params.get("approach_retries", 0) << '\n';
				}
			}
		}
		else if (handler == "game.economy_action" and params.check_type<uint64_t>("repair_order")) {
			const auto actor = params.get("actor", entity_id_t{});
			const auto target = params.get("repair_target", entity_id_t{});
			if (not entities.contains(actor) or not entities.contains(target)) {
				continue;
			}
			const auto &worker = state.get_game_entity(actor);
			const auto move = worker->try_get_component_as<component::Move>(component::component_t::MOVE);
			if (move and worker->repair_order == params.get("repair_order", uint64_t{})
			    and move->generation == params.get("move_generation", uint64_t{})) {
				out << "REPAIR_STEP|" << actor << '|' << at << '|' << target
				    << '|' << params.get("issuer", player_id_t{}) << '|' << worker->repair_order
				    << '|' << move->generation << '|' << params.get("repaired", int64_t{})
				    << '|' << params.get("repair_hp", int64_t{}) << '\n';
			}
		}
		else if (handler == "game.heal" and params.get("followup", false)) {
			const auto target = params.get("target_id", entity_id_t{});
			if (not entities.contains(target)) {
				continue;
			}
			for (const auto actor : params.get("entity_ids", std::vector<entity_id_t>{})) {
				if (entities.contains(actor) and state.get_game_entity(actor)->heal_order == params.get("order_id", uint64_t{})) {
					out << "HEAL_STEP|" << actor << '|' << at << '|' << target
					    << '|' << params.get("order_id", uint64_t{}) << '\n';
				}
			}
		}
		else if (handler == "game.trade") {
			const auto trader = params.get("trader_id", entity_id_t{});
			const auto phase = params.get("phase", commerce::TradeHandler::Phase::Start);
			if (entities.contains(trader) and phase != commerce::TradeHandler::Phase::Start) {
				const auto &route = state.get_game_entity(trader)->trade_state;
				if (route.active and route.order == params.get("order", uint64_t{})) {
					out << "TRADE_STEP|" << trader << '|' << at << '|' << static_cast<unsigned>(phase)
					    << '|' << params.get("allied_only", false) << '\n';
				}
			}
		}
		else if (handler == "game.transport") {
			const auto transport = params.get("transport_id", entity_id_t{});
			const auto action = params.get("action", std::string{});
			const auto embark = action == "embark_arrive";
			const auto passenger = params.get("passenger_id", entity_id_t{});
			const auto actor = embark ? passenger : transport;
			const auto order = params.get("order", uint64_t{});
			if ((embark or action == "disembark_arrive") and entities.contains(transport)
			    and entities.contains(actor) and state.get_game_entity(actor)->transport_order == order) {
				out << "TRANSPORT_STEP|" << transport << '|' << at << '|' << embark << '|' << passenger
				    << '|' << order << '|' << params.get("retries", 0)
				    << '|' << params.get("land_x", 0) << '|' << params.get("land_y", 0) << '\n';
			}
		}
		else if (handler == "game.gather") {
			const auto worker = params.get("worker_id", entity_id_t{});
			if (not entities.contains(worker)) {
				continue;
			}
			const auto gather = state.get_game_entity(worker)->try_get_component_as<component::Gather>(component::component_t::GATHER);
			const auto phase = params.get("phase", GatherPhase::Start);
			if (not gather or (phase != GatherPhase::Start and params.get("order", uint64_t{}) != gather->order)) {
				continue;
			}
			out << "GATHER_STEP|" << worker << '|' << at << '|' << params.get("resource_id", entity_id_t{})
			    << '|' << static_cast<unsigned>(phase) << '|' << params.get("depot", entity_id_t{})
			    << '|' << params.get("manual_depot", entity_id_t{}) << '|' << params.get("fell_strike", false) << '\n';
		}
		else if (handler == "game.waypoint_reached" or handler == "game.movement_arrived") {
			const auto actor = params.get("entity_id", entity_id_t{});
			if (not entities.contains(actor)) {
				continue;
			}
			const auto x = params.get("waypoint_x", int64_t{});
			const auto y = params.get("waypoint_y", int64_t{});
			if (handler == "game.waypoint_reached") {
				out << "MOVE_WAYPOINT|" << actor << '|' << at << '|' << x << '|' << y
				    << '|' << params.get("segment_index", int64_t{}) << '|' << params.get("segment_count", int64_t{}) << '\n';
			}
			else if (params.check_type<coord::phys3>("retry_target")) {
				const auto move = state.get_game_entity(actor)->try_get_component_as<component::Move>(component::component_t::MOVE);
				if (move and params.get("generation", uint64_t{}) == move->generation) {
					const auto point = params.get("retry_target", coord::phys3{0, 0, 0});
					out << "MOVE_RETRY|" << actor << '|' << at << '|' << point.ne.get_raw_value()
					    << '|' << point.se.get_raw_value() << '|' << point.up.get_raw_value()
					    << '|' << params.get("attempt", uint32_t{}) << '\n';
				}
			}
			else {
				out << "MOVE_ARRIVAL|" << actor << '|' << at << '|' << escape_field(params.get("status", std::string{"OK"}))
				    << '|' << x << '|' << y << '\n';
			}
		}
	}
}

void read_job(ProductionCheckpoint &checkpoint, const std::vector<std::string> &fields) {
	ENSURE(fields.size() >= 11 and (fields.size() - 11) % 2 == 0, "Malformed production job");
	const auto actor = parse_integer<entity_id_t>(fields[1]);
	const auto kind = parse_integer<int>(fields[7]);
	ENSURE(kind == static_cast<int>(ActionKind::Train) or kind == static_cast<int>(ActionKind::Research)
	           or kind == static_cast<int>(ActionKind::Transform),
	       "Invalid production action kind");
	ActionOption option{static_cast<ActionKind>(kind), fields[8], fields[9], {}, parse_decimal(fields[10])};
	for (size_t i = 11; i < fields.size(); i += 2) {
		const auto amount = parse_integer<int64_t>(fields[i + 1]);
		ENSURE(amount >= 0 and option.cost.emplace(fields[i], amount).second, "Invalid production cost");
	}
	checkpoint.jobs[actor].push_back({
		parse_integer<player_id_t>(fields[2]),
		std::move(option),
		parse_integer<int64_t>(fields[4]),
		time::time_t::from_raw_value(parse_integer<int64_t>(fields[5])),
		parse_decimal(fields[6]),
		parse_integer<uint64_t>(fields[3]),
	});
}

coord::phys3 read_point(const std::vector<std::string> &fields, size_t first) {
	using raw = coord::phys_t::raw_type;
	return {coord::phys_t::from_raw_value(parse_integer<raw>(fields[first])),
	        coord::phys_t::from_raw_value(parse_integer<raw>(fields[first + 1])),
	        coord::phys_t::from_raw_value(parse_integer<raw>(fields[first + 2]))};
}

bool read_flag(std::string_view value) {
	ENSURE(value == "0" or value == "1", "Invalid saved action flag");
	return value == "1";
}

SavedAction read_action(const std::vector<std::string> &fields) {
	SavedAction action{parse_integer<entity_id_t>(fields.at(1)),
	                   time::time_t::from_raw_value(parse_integer<int64_t>(fields.at(2))), {}, {}};
	if (fields[0] == "GATHER_STEP") {
		ENSURE(fields.size() == 8, "Malformed gather step");
		const auto phase = parse_integer<unsigned>(fields[4]);
		ENSURE(phase <= static_cast<unsigned>(GatherPhase::Deposit), "Unknown saved gather phase");
		action.handler = "game.gather";
		action.params = {{"resource_id", parse_integer<entity_id_t>(fields[3])},
		                 {"phase", static_cast<GatherPhase>(phase)},
		                 {"depot", parse_integer<entity_id_t>(fields[5])},
		                 {"manual_depot", parse_integer<entity_id_t>(fields[6])},
		                 {"fell_strike", read_flag(fields[7])}};
	}
	else if (fields[0] == "MOVE_RETRY") {
		ENSURE(fields.size() == 7, "Malformed movement retry");
		action.handler = "game.movement_arrived";
		action.params = {{"retry_target", read_point(fields, 3)},
		                 {"attempt", parse_integer<uint32_t>(fields[6])}};
	}
	else if (fields[0] == "MOVE_WAYPOINT") {
		ENSURE(fields.size() == 7, "Malformed movement waypoint");
		action.handler = "game.waypoint_reached";
		action.params = {{"waypoint_x", parse_integer<int64_t>(fields[3])},
		                 {"waypoint_y", parse_integer<int64_t>(fields[4])},
		                 {"segment_index", parse_integer<int64_t>(fields[5])},
		                 {"segment_count", parse_integer<int64_t>(fields[6])}};
	}
	else {
		ENSURE(fields.size() == 6, "Malformed movement arrival");
		action.handler = "game.movement_arrived";
		action.params = {{"status", fields[3]}, {"waypoint_x", parse_integer<int64_t>(fields[4])},
		                 {"waypoint_y", parse_integer<int64_t>(fields[5])}};
	}
	return action;
}

} // namespace


std::string GameSaveManager::directory(const util::Path &root) {
	return (root / "cfg" / "saves").resolve_native_path("w");
}

std::string GameSaveManager::serialize(GameSimulation &sim) {
	const auto game = sim.get_game();
	const auto state = game ? game->get_state() : nullptr;
	const auto loop = sim.get_event_loop();
	const auto handler = sim.get_economy_handler();
	if (not state or not loop or not handler) {
		return {};
	}
	const auto checkpoint_lock = loop->lock_for_checkpoint();
	const auto clock = sim.get_time_loop() ? sim.get_time_loop()->get_clock() : nullptr;
	const auto now = loop->checkpoint_time();

	std::ostringstream out;
	out.imbue(std::locale::classic());
	out << std::setprecision(std::numeric_limits<double>::max_digits10);
	out << SAVE_VERSION << '|'
	    << now.get_raw_value() << "|"
	    << (clock ? clock->get_speed().to_double() : 1.0) << "|"
	    << (state->is_fog_enabled() ? 1 : 0) << "|"
	    << (state->is_reveal_map_cheat() ? 1 : 0) << "|"
	    << (state->is_no_fog_cheat() ? 1 : 0) << "|"
	    << (state->fast_actions() ? 1 : 0) << "\n";
	if (const auto ai = sim.save_ai_checkpoint(); not ai.empty()) {
		out << "AI_STATE|" << checkpoint_hex(ai) << '\n';
	}
	if (state->get_population_limit() != std::numeric_limits<int64_t>::max()) {
		out << "POPULATION_LIMIT|" << state->get_population_limit() << '\n';
	}
	if (const auto elapsed = state->match_time(now); elapsed != now) {
		out << "MATCH_TIME|" << elapsed.get_raw_value() << '\n';
	}

	const auto market = state->get_market_state();
	out << "MARKET|" << market.food_price << "|" << market.wood_price << "|" << market.stone_price << "\n";
	for (const auto &entry : state->get_tribute_ledger().history) {
		out << "TRIBUTE|" << entry.sender << "|" << entry.receiver << "|" << escape_field(entry.resource)
		    << "|" << entry.amount_received << "|" << entry.tax_paid << "|" << entry.at_seconds << "\n";
	}

	std::vector<player_id_t> player_ids;
	for (const auto &[pid, _] : state->get_players()) {
		player_ids.push_back(pid);
	}
	std::ranges::sort(player_ids);
	for (player_id_t pid : player_ids) {
		const auto player = state->get_player(pid);
		Is_True(player != nullptr, ("GameSaveManager::serialize: player %u is null", pid));
		out << "PLAYER|" << pid << "|" << escape_field(state->get_player_name(pid)) << "\n";

		if (player->is_eliminated()) {
			out << "PLAYER_STATUS|" << pid << "|" << static_cast<int>(player->status) << "|"
			    << player->resigned_at.value_or(-1.0) << "|" << escape_field(player->defeat_reason) << "\n";
		}
		if (player->trade_profit > 0) {
			out << "TRADE_PROFIT|" << pid << "|" << player->trade_profit << "\n";
		}
		out << "SCORE|" << pid << "|" << player->score_ledger.destroyed_value
		    << "|" << player->score_ledger.research_value << "\n";
		if (const auto visibility = state->visibility(pid)) {
			out << "EXPLORED|" << pid << "|" << visibility->width << "|" << visibility->height << "|";
			for (const auto tile : visibility->tiles) {
				out << (tile == TileVisibility::Unexplored ? '0' : '1');
			}
			out << "\n";
		}

		std::vector<std::pair<std::string, int64_t>> res_list;
		for (const auto &[fqon, amt] : player->get_resources()) {
			res_list.emplace_back(fqon, amt);
		}
		std::ranges::sort(res_list);
		for (const auto &[fqon, amt] : res_list) {
			out << "RES|" << pid << "|" << escape_field(fqon) << "|" << amt << "\n";
		}

		std::vector<std::string> techs;
		for (const auto &t : player->get_researched()) {
			techs.push_back(t);
		}
		std::ranges::sort(techs);
		for (const auto &t : techs) {
			out << "TECH|" << pid << "|" << escape_field(t) << "\n";
		}
	}

	for (player_id_t a : player_ids) {
		for (player_id_t b : player_ids) {
			if (a != b) {
				out << "DIPLO|" << a << "|" << b << "|" << static_cast<int>(state->get_stance(a, b)) << "\n";
			}
		}
	}

	std::vector<entity_id_t> entity_ids;
	for (const auto &[eid, entity] : state->get_game_entities()) {
		if (entity and (not entity->is_dead() or entity->is_harvestable_carcass())) {
			entity_ids.push_back(eid);
		}
	}
	std::ranges::sort(entity_ids);
	std::set<entity_id_t> saved_entities;
	for (entity_id_t eid : entity_ids) {
		const auto &entity = state->get_game_entity(eid);
		auto pos_comp = entity->try_get_component_as<component::Position>(component::component_t::POSITION);
		auto own_comp = entity->try_get_component_as<component::Ownership>(component::component_t::OWNERSHIP);
		if (not pos_comp or not own_comp) {
			continue;
		}
		saved_entities.insert(eid);
		const auto pos = pos_comp->get_positions().get(now);
		const auto owner = own_comp->get_owners().get(now);
		int64_t hp = -1;
		if (auto live = entity->try_get_component_as<component::Live>(component::component_t::LIVE)) {
			if (auto val = live->get_attribute_value(now, "de2_base.data.util.attribute.types.Health")) {
				hp = *val;
			}
		}
		int64_t build_progress = -1;
		if (auto build = entity->try_get_component_as<component::Build>(component::component_t::BUILD)) {
			build_progress = build->get_progress();
		}
		out << "ENTITY|" << escape_field(entity->definition) << "|"
		    << owner << "|"
		    << pos.ne.to_double() << "|" << pos.se.to_double() << "|" << pos.up.to_double() << "|"
		    << hp << "|" << build_progress << "|" << (entity->unpacked ? 1 : 0)
		    << "|" << eid << "|" << (entity->embarked_in ? std::to_string(*entity->embarked_in) : std::string{}) << "\n";
		if (entity->carrying_relic or entity->garrisoned_relics > 0) {
			out << "RELIC_STATE|" << eid << "|" << (entity->carrying_relic ? 1 : 0)
			    << "|" << entity->garrisoned_relics << "\n";
		}
		if (const auto activity = entity->try_get_component_as<component::Activity>(component::component_t::ACTIVITY);
		    activity and not entity->is_dead() and not entity->is_embarked()) {
			if (const auto node = activity->get_node(now)) {
				out << "ACTIVITY_GATE|" << eid << '|' << node->get_id()
				    << '|' << activity->get_primer_time().get_raw_value() << '\n';
			}
		}
		for (const auto &key : pos_comp->get_positions().get_container()) {
			const auto &point = key.val();
			out << "POSITION_KEY|" << eid << '|' << key.time().get_raw_value() << '|'
			    << point.ne.get_raw_value() << '|' << point.se.get_raw_value() << '|' << point.up.get_raw_value() << '\n';
		}
		for (const auto &key : pos_comp->get_angles().get_container()) {
			out << "ANGLE_KEY|" << eid << '|' << key.time().get_raw_value() << '|'
			    << key.val().get_raw_value() << '\n';
		}
		const auto &trade = entity->trade_state;
		if (trade.active or trade.carried_gold > 0) {
			out << "TRADE_ROUTE|" << eid << "|" << trade.home_post << "|" << trade.target_post
			    << "|" << trade.carried_gold << "|" << trade.active << "|" << trade.returning << "\n";
		}
		if (const auto &spot = entity->resource_spot) {
			out << "RESOURCE_STATE|" << eid << '|' << spot->remaining.load() << '|' << spot->felled << '|' << entity->is_dead() << '\n';
		}
		if (const auto &rally = entity->rally_point; rally.active) {
			out << "RALLY_POINT|" << eid << '|' << rally.target.ne.get_raw_value()
			    << '|' << rally.target.se.get_raw_value() << '|' << rally.target.up.get_raw_value()
			    << '|' << rally.target_entity << '\n';
		}
		if (auto build = entity->try_get_component_as<component::Build>(component::component_t::BUILD);
		    build and build->is_under_construction()) {
			SavedConstruction construction{
				build->exact_progress, build->build_seconds, build->last_update, build->schedule_gen,
				build->ordered_by_player, build->assignments, build->active_builders,
			};
			ai::CheckpointArchive<false> archive;
			archive(construction);
			out << "CONSTRUCTION_STATE|" << eid << '|' << checkpoint_hex(archive.finish()) << '\n';
		}
		if (const auto gather = entity->try_get_component_as<component::Gather>(component::component_t::GATHER)) {
			const auto cargo = gather->get_cargo();
			if (gather->order != 0 or cargo.amount != 0) {
				const auto point = gather->last_spot_pos.value_or(coord::phys3{0, 0, 0});
				out << "GATHER_STATE|" << eid << '|' << gather->order << '|' << gather->target_spot_id
				    << '|' << escape_field(gather->target_resource) << '|' << gather->retry_count
				    << '|' << escape_field(cargo.resource) << '|' << escape_field(cargo.container) << '|' << cargo.amount
				    << '|' << point.ne.get_raw_value() << '|' << point.se.get_raw_value() << '|' << point.up.get_raw_value()
				    << '|' << gather->last_spot_pos.has_value() << '\n';
			}
		}
	}
	write_production(out, handler->checkpoint(), *loop, saved_entities);
	for (const auto id : saved_entities) {
		const auto attack = state->get_game_entity(id)->try_get_component_as<component::Attack>(component::component_t::ATTACK);
		if (attack and attack->is_active() and saved_entities.contains(attack->get_target_id())) {
			out << "ATTACK_STATE|" << id << '|' << attack->get_target_id() << '|' << attack->get_next_attack_time().get_raw_value()
			    << '|' << attack->is_approaching() << '|' << attack->convert_rounds << '\n';
		}
	}
	write_actions(out, *loop, *state, saved_entities, now);
	if (const auto checkpoint = wildlife::save_checkpoint(*loop, *state, now); not checkpoint.empty()) {
		out << "WILDLIFE_STATE|" << checkpoint_hex(checkpoint) << '\n';
	}
	if (const auto &runtime = sim.get_trigger_runtime()) {
		out << "TRIGGER_STATE|" << checkpoint_hex(runtime->save_checkpoint()) << '\n';
		const auto &current = state->get_named_entities();
		const std::map<nyan::fqon_t, entity_id_t> names{current.begin(), current.end()};
		for (const auto &[name, id] : names) {
			if (saved_entities.contains(id)) {
				out << "SCENARIO_ENTITY|" << escape_field(name) << '|' << id << '\n';
			}
		}
	}
	return pack_snapshot(std::move(out).str());
}

std::string dump_save(const std::string &snapshot) {
	return decode_snapshot(snapshot, true);
}

std::string pack_save(const std::string &records) {
	std::istringstream input{records};
	std::string text;
	bool has_header = false;
	bool has_production = false;
	for (std::string line; std::getline(input, line);) {
		if (line.ends_with('\r')) {
			line.pop_back();
		}
		if (line.empty() or line.starts_with('#')) {
			continue;
		}
		const auto name = std::string_view{line}.substr(0, line.find('|'));
		ENSURE(has_header != (name == SAVE_VERSION), "Expected exactly one V2 save header at the beginning");
		has_header = true;
		if (name == "PRODUCTION") {
			ENSURE(not has_production, "Duplicate production checkpoint");
			has_production = true;
		}
		text += line;
		text += '\n';
	}
	ENSURE(has_header and has_production, "Expected V2 save metadata and a production checkpoint");
	return pack_snapshot(std::move(text));
}

bool GameSaveManager::deserialize(GameSimulation &sim,
                                  const std::string &snapshot,
                                  std::string *error_out) {
	std::string snapshot_text;
	try {
		snapshot_text = snapshot.starts_with(save_container::magic) ? decode_snapshot(snapshot, false) : snapshot;
	}
	catch (const std::exception &ex) {
		if (error_out) {
			*error_out = ex.what();
		}
		return false;
	}
	const auto game = sim.get_game();
	const auto state = game ? game->get_state() : nullptr;
	const auto &factory = sim.get_entity_factory();
	const auto &loop = sim.get_event_loop();
	const auto handler = sim.get_economy_handler();
	const auto commander = sim.get_commander();
	if (not state or not factory or not loop or not handler or not commander) {
		if (error_out) {
			*error_out = "GameSimulation is not initialized.";
		}
		return false;
	}

	const auto checkpoint_lock = loop->lock_for_checkpoint();
	std::istringstream in{std::move(snapshot_text)};
	std::string line;
	if (not std::getline(in, line)) {
		if (error_out) {
			*error_out = "Empty save file.";
		}
		return false;
	}
	const auto header = split_pipe(line);
	const bool legacy = header[0] == "OPENAGE_SAVE_V1";
	if (header.size() != 7 or (not legacy and header[0] != SAVE_VERSION)) {
		if (error_out) {
			*error_out = "Unsupported or corrupted save header.";
		}
		return false;
	}

	struct EntityRecord {
		std::string fqon;
		player_id_t owner{0};
		double ne{0.0};
		double se{0.0};
		double up{0.0};
		int64_t hp{-1};
		int64_t build_progress{-1};
		bool unpacked{false};
		std::optional<entity_id_t> saved_id;
		std::optional<entity_id_t> carrier;
	};
	struct ResRecord {
		player_id_t pid{0};
		std::string fqon;
		int64_t amount{0};
	};
	struct TechRecord {
		player_id_t pid{0};
		std::string fqon;
	};
	struct DiploRecord {
		player_id_t a{0};
		player_id_t b{0};
		int stance{0};
	};
	struct PlayerNameRecord {
		player_id_t pid{0};
		std::string name;
	};

	struct StatusRecord {
		PlayerStatus status;
		std::optional<double> resigned_at;
		std::string reason;
	};
	std::map<player_id_t, StatusRecord> statuses;
	std::map<player_id_t, int64_t> trade_profits;
	std::map<entity_id_t, std::pair<bool, int64_t>> relic_states;
	std::map<entity_id_t, GameEntity::TradeState> trade_routes;
	struct TradeStep {
		time::time_t at;
		commerce::TradeHandler::Phase phase;
		bool allied_only;
	};
	std::map<entity_id_t, TradeStep> trade_steps;
	std::optional<MarketPriceState> market;
	TributeLedger tribute;
	std::map<player_id_t, ScoreLedger> score_records;
	std::map<player_id_t, VisibilitySnapshot> exploration_records;
	std::vector<PlayerNameRecord> player_names;
	std::vector<ResRecord> res_records;
	std::vector<TechRecord> tech_records;
	std::vector<DiploRecord> diplo_records;
	std::vector<EntityRecord> entity_records;
	struct PositionCurves {
		std::vector<curve::Keyframe<coord::phys3>> positions;
		std::vector<curve::Keyframe<coord::phys_angle_t>> angles;
	};
	std::map<entity_id_t, PositionCurves> curves;
	std::map<entity_id_t, SavedResource> resource_states;
	std::map<entity_id_t, SavedGather> gather_states;
	std::vector<SavedAction> actions;
	ProductionCheckpoint production;
	std::vector<ProductionCompletion> completions;
	std::set<entity_id_t> orphan_producers;
	bool has_production = false;
	std::string ai_checkpoint;
	std::string wildlife_checkpoint;
	struct SavedActivity {
		activity::node_id_t id;
		time::time_t primer;
		std::shared_ptr<activity::Node> node;
	};
	std::map<entity_id_t, SavedActivity> activity_gates;
	std::string trigger_checkpoint;
	std::map<std::string, entity_id_t> named_entities;
	std::map<entity_id_t, SavedConstruction> constructions;
	struct SavedAttack {
		entity_id_t target;
		time::time_t next;
		bool approaching;
		uint64_t convert_rounds;
	};
	std::map<entity_id_t, SavedAttack> attacks;
	std::vector<SavedProjectile> projectiles;
	std::map<entity_id_t, GameEntity::RallyPoint> rally_points;
	std::optional<int64_t> population_limit;
	std::optional<time::time_t> match_time;
	const auto now = loop->checkpoint_time();
	time::time_t saved_at = now;
	try {
		if (not legacy) {
			saved_at = time::time_t::from_raw_value(parse_integer<int64_t>(header[1]));
			ENSURE(saved_at >= time::TIME_ZERO and now >= time::TIME_ZERO, "Invalid save timestamp");
		}
	}
	catch (const std::exception &ex) {
		if (error_out) {
			*error_out = ex.what();
		}
		return false;
	}

	while (std::getline(in, line)) {
		if (line.empty()) {
			continue;
		}
		const auto f = split_pipe(line);
		if (f.empty()) {
			continue;
		}
		try {
			if (f[0] == "AI_STATE") {
				ENSURE(f.size() == 2 and ai_checkpoint.empty() and not f[1].empty(), "Invalid or duplicate AI checkpoint");
				ai_checkpoint = read_checkpoint_hex(f[1]);
			}
			else if (f[0] == "WILDLIFE_STATE") {
				ENSURE(f.size() == 2 and wildlife_checkpoint.empty() and not f[1].empty(), "Invalid or duplicate wildlife checkpoint");
				wildlife_checkpoint = read_checkpoint_hex(f[1]);
			}
			else if (f[0] == "ACTIVITY_GATE") {
				ENSURE(f.size() == 4, "Invalid activity checkpoint");
				const auto id = parse_integer<entity_id_t>(f[1]);
				const auto node = parse_integer<activity::node_id_t>(f[2]);
				const auto at = time::time_t::from_raw_value(parse_integer<int64_t>(f[3]));
				const auto primer = at == time::TIME_MIN ? at : rebase_time(at, saved_at, now);
				ENSURE(activity_gates.emplace(id, SavedActivity{node, primer, nullptr}).second, "Duplicate activity checkpoint");
			}
			else if (f[0] == "RELIC_STATE") {
				ENSURE(f.size() == 4, "Invalid relic checkpoint");
				const auto id = parse_integer<entity_id_t>(f[1]);
				const bool carrying = parse_integer<int64_t>(f[2]) != 0;
				const auto garrisoned = parse_integer<int64_t>(f[3]);
				relic_states[id] = {carrying, garrisoned};
			}
			else if (f[0] == "TRIGGER_STATE") {
				ENSURE(f.size() == 2 and trigger_checkpoint.empty() and sim.get_trigger_runtime(), "Invalid trigger checkpoint");
				trigger_checkpoint = read_checkpoint_hex(f[1]);
			}
			else if (f[0] == "SCENARIO_ENTITY") {
				ENSURE(f.size() == 3 and named_entities.emplace(f[1], parse_integer<entity_id_t>(f[2])).second,
				       "Invalid or duplicate scenario entity binding");
			}
			else if (f[0] == "PROJECTILE_IMPACT") {
				ENSURE(f.size() == 2, "Malformed projectile impact");
				const auto bytes = read_checkpoint_hex(f[1]);
				ai::CheckpointArchive<true> archive{bytes, now - saved_at};
				SavedProjectile projectile;
				archive(projectile);
				archive.finish();
				const auto &p = projectile.trajectory;
				ENSURE(p.impact_time >= now and p.launch_time <= p.impact_time and state->get_players().contains(p.owner)
				           and p.speed > 0 and p.hit_radius >= 0 and p.splash_radius >= 0,
				       "Invalid saved projectile");
				projectiles.push_back(std::move(projectile));
			}
			else if (f[0] == "ATTACK_STATE") {
				ENSURE(f.size() == 6, "Malformed attack state");
				const SavedAttack attack{parse_integer<entity_id_t>(f[2]),
					rebase_time(time::time_t::from_raw_value(parse_integer<int64_t>(f[3])), saved_at, now),
					read_flag(f[4]), parse_integer<uint64_t>(f[5])};
				ENSURE(attacks.emplace(parse_integer<entity_id_t>(f[1]), attack).second, "Duplicate attack state");
			}
			else if (f[0] == "ATTACK_STEP") {
				ENSURE(f.size() == 4, "Malformed attack step");
				actions.push_back({parse_integer<entity_id_t>(f[1]), time::time_t::from_raw_value(parse_integer<int64_t>(f[2])),
				                   "game.attack", {{"approach_retries", parse_integer<int>(f[3])}, {"followup", true}}});
			}
			else if (f[0] == "REPAIR_STEP") {
				ENSURE(f.size() == 9, "Malformed repair step");
				actions.push_back({parse_integer<entity_id_t>(f[1]), time::time_t::from_raw_value(parse_integer<int64_t>(f[2])),
				                   "game.economy_action", {
					                   {"repair_target", parse_integer<entity_id_t>(f[3])}, {"issuer", parse_integer<player_id_t>(f[4])},
					                   {"repair_order", parse_integer<uint64_t>(f[5])}, {"move_generation", parse_integer<uint64_t>(f[6])},
					                   {"repaired", parse_integer<int64_t>(f[7])}, {"repair_hp", parse_integer<int64_t>(f[8])},
				                   }});
			}
			else if (f[0] == "HEAL_STEP") {
				ENSURE(f.size() == 5, "Malformed heal step");
				actions.push_back({parse_integer<entity_id_t>(f[1]), time::time_t::from_raw_value(parse_integer<int64_t>(f[2])),
				                   "game.heal", {{"target_id", parse_integer<entity_id_t>(f[3])},
				                                 {"order_id", parse_integer<uint64_t>(f[4])}, {"followup", true}}});
			}
			else if (f[0] == "TRADE_STEP") {
				using Phase = commerce::TradeHandler::Phase;
				ENSURE(f.size() == 5, "Malformed trade step");
				const auto at = time::time_t::from_raw_value(parse_integer<int64_t>(f[2]));
				const auto phase = parse_integer<unsigned>(f[3]);
				ENSURE(at >= saved_at and phase >= static_cast<unsigned>(Phase::ToTarget)
				           and phase <= static_cast<unsigned>(Phase::ToHome), "Invalid saved trade step");
				ENSURE(trade_steps.emplace(parse_integer<entity_id_t>(f[1]), TradeStep{rebase_time(at, saved_at, now),
				                           static_cast<Phase>(phase), read_flag(f[4])}).second, "Duplicate trade step");
			}
			else if (f[0] == "TRANSPORT_STEP") {
				ENSURE(f.size() == 9, "Malformed transport step");
				const auto embark = read_flag(f[3]);
				SavedAction action{parse_integer<entity_id_t>(f[1]), time::time_t::from_raw_value(parse_integer<int64_t>(f[2])),
				                   "game.transport", {{"order", parse_integer<uint64_t>(f[5])}}};
				action.params.emplace("action", std::string{embark ? "embark_arrive" : "disembark_arrive"});
				if (embark) {
					action.params.emplace("passenger_id", parse_integer<entity_id_t>(f[4]));
					action.params.emplace("retries", parse_integer<int>(f[6]));
				}
				else {
					action.params.emplace("land_x", parse_integer<int>(f[7]));
					action.params.emplace("land_y", parse_integer<int>(f[8]));
				}
				actions.push_back(std::move(action));
			}
			else if (f[0] == "RALLY_POINT") {
				ENSURE(f.size() == 6, "Malformed rally point");
				const GameEntity::RallyPoint rally{true, read_point(f, 2), parse_integer<entity_id_t>(f[5])};
				ENSURE(rally_points.emplace(parse_integer<entity_id_t>(f[1]), rally).second, "Duplicate rally point");
			}
			else if (f[0] == "CONSTRUCTION_STATE") {
				ENSURE(f.size() == 3, "Malformed construction state");
				const auto bytes = read_checkpoint_hex(f[2]);
				ai::CheckpointArchive<true> archive{bytes, now - saved_at};
				SavedConstruction construction;
				archive(construction);
				archive.finish();
				ENSURE(construction.progress >= 0 and construction.progress < 100 and construction.seconds >= 0
				           and constructions.emplace(parse_integer<entity_id_t>(f[1]), std::move(construction)).second,
				       "Invalid or duplicate construction state");
			}
			else if (f[0] == "CONSTRUCTION_STEP") {
				ENSURE(f.size() == 9, "Malformed construction event");
				SavedAction action{parse_integer<entity_id_t>(f[1]), time::time_t::from_raw_value(parse_integer<int64_t>(f[2])),
				                   "game.construction", {}};
				if (read_flag(f[3])) {
					action.params.emplace("worker", parse_integer<entity_id_t>(f[4]));
					action.params.emplace("depart", read_flag(f[5]));
					action.params.emplace("arrive", read_flag(f[6]));
					action.params.emplace("retry", parse_integer<uint32_t>(f[7]));
					action.params.emplace("order", parse_integer<uint64_t>(f[8]));
				}
				else {
					action.params.emplace("gen", parse_integer<uint64_t>(f[8]));
				}
				actions.push_back(std::move(action));
			}
			else if (f[0] == "MATCH_TIME") {
				ENSURE(f.size() == 2 and not match_time, "Invalid or duplicate elapsed match time");
				match_time = time::time_t::from_raw_value(parse_integer<int64_t>(f[1]));
				ENSURE(*match_time >= time::TIME_ZERO, "Invalid elapsed match time");
			}
			else if (f[0] == "POPULATION_LIMIT") {
				ENSURE(f.size() == 2 and not population_limit, "Invalid or duplicate population limit");
				population_limit = parse_integer<int64_t>(f[1]);
				ENSURE(*population_limit > 0, "Invalid saved population limit");
			}
			else if (f[0] == "RESOURCE_STATE") {
				ENSURE(f.size() == 5, "Malformed resource state");
				const SavedResource record{parse_integer<int64_t>(f[2]), read_flag(f[3]), read_flag(f[4])};
				ENSURE(record.remaining >= 0 and resource_states.emplace(parse_integer<entity_id_t>(f[1]), record).second,
				       "Invalid or duplicate resource state");
			}
			else if (f[0] == "GATHER_STATE") {
				ENSURE(f.size() == 13, "Malformed gather state");
				SavedGather record{parse_integer<uint64_t>(f[2]), parse_integer<entity_id_t>(f[3]), f[4],
				                   parse_integer<uint32_t>(f[5]), {parse_integer<int64_t>(f[8]), f[6], f[7]},
				                   read_flag(f[12]) ? std::optional{read_point(f, 9)} : std::nullopt};
				ENSURE(record.cargo.amount >= 0 and gather_states.emplace(parse_integer<entity_id_t>(f[1]), std::move(record)).second,
				       "Invalid or duplicate gather state");
			}
			else if (f[0] == "GATHER_STEP" or f[0] == "MOVE_RETRY" or f[0] == "MOVE_WAYPOINT" or f[0] == "MOVE_ARRIVAL") {
				actions.push_back(read_action(f));
			}
			else if (not legacy and (f[0] == "POSITION_KEY" or f[0] == "ANGLE_KEY")) {
				const bool position = f[0] == "POSITION_KEY";
				ENSURE(f.size() == (position ? 6 : 4), "Malformed save keyframe");
				auto &curve = curves[parse_integer<entity_id_t>(f[1])];
				const auto saved_key_time = time::time_t::from_raw_value(parse_integer<int64_t>(f[2]));
				const auto at = saved_key_time == time::TIME_MIN ? time::TIME_MIN : rebase_time(saved_key_time, saved_at, now);
				if (position) {
					ENSURE(curve.positions.empty() or curve.positions.back().time() < at, "Unordered position keyframes");
					curve.positions.emplace_back(at, coord::phys3{
						coord::phys_t::from_raw_value(parse_integer<coord::phys_t::raw_type>(f[3])),
						coord::phys_t::from_raw_value(parse_integer<coord::phys_t::raw_type>(f[4])),
						coord::phys_t::from_raw_value(parse_integer<coord::phys_t::raw_type>(f[5])),
					});
				}
				else {
					curve.angles.emplace_back(at, coord::phys_angle_t::from_raw_value(
						parse_integer<coord::phys_angle_t::raw_type>(f[3])));
				}
			}
			else if (not legacy and f[0] == "PRODUCTION") {
				ENSURE(f.size() == 2 and not has_production, "Malformed or duplicate production checkpoint");
				production.next_token = parse_integer<uint64_t>(f[1]);
				has_production = true;
			}
			else if (not legacy and f[0] == "ORPHAN_PRODUCER") {
				ENSURE(f.size() == 2 and orphan_producers.insert(parse_integer<entity_id_t>(f[1])).second,
				       "Invalid or duplicate removed producer");
			}
			else if (not legacy and f[0] == "JOB") {
				read_job(production, f);
			}
			else if (not legacy and f[0] == "COMPLETION") {
				ENSURE(f.size() == 3, "Malformed production completion");
				completions.push_back({parse_integer<entity_id_t>(f[1]),
				                       time::time_t::from_raw_value(parse_integer<int64_t>(f[2]))});
			}
			else if (f[0] == "PLAYER" and f.size() >= 3) {
				player_names.push_back({static_cast<player_id_t>(std::stoul(f[1])), f[2]});
			}
			else if (f[0] == "MARKET") {
				MarketPriceState prices;
				if (market or f.size() != 4) {
					if (error_out) { *error_out = "Malformed or duplicate market record."; }
					return false;
				}
				prices.food_price = std::stoll(f[1]);
				prices.wood_price = std::stoll(f[2]);
				prices.stone_price = std::stoll(f[3]);
				const auto valid_price = [&prices](int64_t price) {
					return price >= prices.min_price and price <= prices.max_price;
				};
				if (not valid_price(prices.food_price) or not valid_price(prices.wood_price)
				    or not valid_price(prices.stone_price)) {
					if (error_out) { *error_out = "Market price is out of range."; }
					return false;
				}
				market = prices;
			}
			else if (f[0] == "PLAYER_STATUS") {
				if (f.size() != 5) {
					if (error_out) { *error_out = "Malformed player status record."; }
					return false;
				}
				const auto pid = std::stoull(f[1]);
				const auto status = std::stoi(f[2]);
				const auto resigned_at = std::stod(f[3]);
				if (not state->get_players().contains(pid) or state->get_player(pid)->is_gaia
				    or (status != static_cast<int>(PlayerStatus::Resigned) and status != static_cast<int>(PlayerStatus::Defeated))
				    or not std::isfinite(resigned_at) or statuses.contains(pid)) {
					if (error_out) { *error_out = "Invalid or duplicate player status record."; }
					return false;
				}
				statuses.emplace(pid, StatusRecord{
					static_cast<PlayerStatus>(status),
					resigned_at >= 0.0 ? std::optional{resigned_at} : std::nullopt,
					f[4],
				});
			}
			else if (f[0] == "TRADE_PROFIT") {
				if (f.size() != 3) {
					if (error_out) { *error_out = "Malformed trade profit record."; }
					return false;
				}
				const auto pid = std::stoull(f[1]);
				const auto profit = std::stoll(f[2]);
				if (not state->get_players().contains(pid) or profit < 0 or not trade_profits.emplace(pid, profit).second) {
					if (error_out) { *error_out = "Invalid or duplicate trade profit record."; }
					return false;
				}
			}
			else if (f[0] == "TRADE_ROUTE") {
				if (f.size() != 7 or (f[5] != "0" and f[5] != "1") or (f[6] != "0" and f[6] != "1")) {
					if (error_out) { *error_out = "Malformed trade route record."; }
					return false;
				}
				const auto trader = std::stoull(f[1]);
				const GameEntity::TradeState route{
					f[5] == "1", 0, std::stoull(f[2]), std::stoull(f[3]), std::stoll(f[4]), f[6] == "1",
				};
				if (route.carried_gold < 0 or not trade_routes.emplace(trader, route).second) {
					if (error_out) { *error_out = "Invalid or duplicate trade route record."; }
					return false;
				}
			}
			else if (f[0] == "TRIBUTE") {
				if (f.size() != 7) {
					if (error_out) { *error_out = "Malformed tribute record."; }
					return false;
				}
				TributeRecord record{
					std::stoull(f[1]), std::stoull(f[2]), f[3], std::stoll(f[4]), std::stoll(f[5]), std::stod(f[6]),
				};
				if (not state->get_players().contains(record.sender) or not state->get_players().contains(record.receiver)
				    or record.amount_received <= 0 or record.tax_paid < 0 or not std::isfinite(record.at_seconds)) {
					if (error_out) { *error_out = "Invalid tribute record."; }
					return false;
				}
				tribute.history.push_back(std::move(record));
			}
			else if (f[0] == "SCORE" or f[0] == "EXPLORED") {
				const bool score = f[0] == "SCORE";
				if (f.size() != (score ? 4 : 5)) {
					if (error_out) { *error_out = "Malformed score or exploration record."; }
					return false;
				}
				const auto pid = static_cast<player_id_t>(std::stoull(f[1]));
				if (not state->get_players().contains(pid)) {
					if (error_out) { *error_out = "Score record references an unknown player."; }
					return false;
				}
				if (score) {
					const ScoreLedger ledger{std::stoll(f[2]), std::stoll(f[3])};
					if (ledger.destroyed_value < 0 or ledger.research_value < 0
					    or not score_records.emplace(pid, ledger).second) {
						if (error_out) { *error_out = "Invalid or duplicate score record."; }
						return false;
					}
				}
				else {
					const auto map = state->get_map();
					const auto width = std::stoull(f[2]);
					const auto height = std::stoull(f[3]);
					if (not map or width != map->get_size()[0] or height != map->get_size()[1]
					    or f[4].size() != width * height
					    or f[4].find_first_not_of("01") != std::string::npos
					    or exploration_records.contains(pid)) {
						if (error_out) { *error_out = "Invalid or duplicate exploration record."; }
						return false;
					}
					VisibilitySnapshot visibility;
					visibility.width = width;
					visibility.height = height;
					for (const auto tile : f[4]) {
						visibility.tiles.push_back(tile == '1' ? TileVisibility::Explored : TileVisibility::Unexplored);
					}
					exploration_records.emplace(pid, std::move(visibility));
				}
			}
			else if (f[0] == "RES" and f.size() >= 4) {
				res_records.push_back({static_cast<player_id_t>(std::stoul(f[1])), f[2], std::stoll(f[3])});
			}
			else if (f[0] == "TECH" and f.size() >= 3) {
				tech_records.push_back({static_cast<player_id_t>(std::stoul(f[1])), f[2]});
			}
			else if (f[0] == "DIPLO" and f.size() >= 4) {
				diplo_records.push_back({
					static_cast<player_id_t>(std::stoul(f[1])),
					static_cast<player_id_t>(std::stoul(f[2])),
					std::stoi(f[3]),
				});
			}
			else if (f[0] == "ENTITY") {
				if (f.size() != 9 and f.size() != 11) {
					if (error_out) { *error_out = "Malformed entity record."; }
					return false;
				}
				entity_records.push_back({
					f[1],
					static_cast<player_id_t>(std::stoul(f[2])),
					std::stod(f[3]),
					std::stod(f[4]),
					std::stod(f[5]),
					std::stoll(f[6]),
					std::stoll(f[7]),
					std::stoi(f[8]) != 0,
					f.size() >= 11 ? std::optional<entity_id_t>{std::stoull(f[9])} : std::nullopt,
					f.size() >= 11 and not f[10].empty() ? std::optional<entity_id_t>{std::stoull(f[10])} : std::nullopt,
				});
			}
		}
		catch (const std::exception &ex) {
			if (error_out) {
				*error_out = std::string{"Malformed save record: "} + ex.what();
			}
			return false;
		}
	}

	std::map<entity_id_t, const EntityRecord *> saved_entities;
	for (const auto &record : entity_records) {
		if (record.saved_id and not saved_entities.emplace(*record.saved_id, &record).second) {
			if (error_out) { *error_out = "Duplicate entity ID in save."; }
			return false;
		}
	}
	for (const auto &record : entity_records) {
		if (not record.carrier) {
			continue;
		}
		const auto carrier = saved_entities.find(*record.carrier);
		if (not record.saved_id or carrier == saved_entities.end() or carrier->second == &record
		    or carrier->second->carrier.has_value()) {
			if (error_out) { *error_out = "Invalid transport passenger record."; }
			return false;
		}
	}

	for (const auto &[trader, route] : trade_routes) {
		const auto found = saved_entities.find(trader);
		if (found == saved_entities.end() or (route.active and found->second->carrier)) {
			if (error_out) { *error_out = "Trade route references an invalid trader."; }
			return false;
		}
	}

	try {
		ENSURE(legacy or has_production, "Missing production checkpoint");
		if (not legacy) {
			std::set<player_id_t> saved_players;
			for (const auto &player : player_names) {
				ENSURE(state->get_players().contains(player.pid) and saved_players.insert(player.pid).second,
				       "Save player IDs do not match the current player setup");
			}
			ENSURE(saved_players.size() == state->get_players().size(),
			       "Save player IDs do not match the current player setup");
		}
		for (const auto &[entity, history] : curves) {
			ENSURE(saved_entities.contains(entity) and not history.positions.empty() and not history.angles.empty(),
			       "Invalid position curves for entity " << entity);
		}
		for (auto &action : actions) {
			ENSURE(saved_entities.contains(action.actor) and action.at >= saved_at, "Invalid saved action actor or time");
			action.at = rebase_time(action.at, saved_at, now);
		}
		for (const auto &[name, id] : named_entities) {
			ENSURE(not name.empty() and saved_entities.contains(id), "Unknown saved scenario entity");
		}
		for (const auto &[id, step] : trade_steps) {
			ENSURE(trade_routes.contains(id) and trade_routes.at(id).active, "Trade step has no active route");
		}
		for (const auto &[id, resource] : resource_states) {
			ENSURE(saved_entities.contains(id), "Resource state references an unknown entity");
			(void)resource;
		}
		for (const auto &[id, gather] : gather_states) {
			ENSURE(saved_entities.contains(id), "Gather state references an unknown entity");
			(void)gather;
		}
		std::set<entity_id_t> scheduled;
		for (auto &completion : completions) {
			ENSURE(scheduled.insert(completion.actor).second and production.jobs.contains(completion.actor)
			           and completion.at >= saved_at,
			       "Invalid production completion for actor " << completion.actor);
			completion.at = rebase_time(completion.at, saved_at, now);
		}
		for (auto &[actor, jobs] : production.jobs) {
			ENSURE(saved_entities.contains(actor) != orphan_producers.contains(actor) and scheduled.contains(actor),
			       "Invalid production queue for actor " << actor);
			for (const auto &job : jobs) {
				ENSURE(state->get_players().contains(job.owner), "Production job references an unknown player");
			}
			ENSURE(jobs.front().started_at <= saved_at, "Invalid active production start time");
			jobs.front().started_at = rebase_time(jobs.front().started_at, saved_at, now);
		}
		for (const auto actor : orphan_producers) {
			ENSURE(production.jobs.contains(actor), "Removed producer has no saved jobs");
		}
	}
	catch (const std::exception &ex) {
		if (error_out) {
			*error_out = ex.what();
		}
		return false;
	}

	std::map<entity_id_t, std::shared_ptr<GameEntity>> restored_entities;
	std::vector<std::shared_ptr<GameEntity>> restored_in_order;
	restored_in_order.reserve(entity_records.size());
	for (const auto &er : entity_records) {
		try {
			auto entity = factory->add_game_entity(loop, state, er.owner, er.fqon, false);
			ENSURE(entity != nullptr, "Could not recreate " << er.fqon);
			if (auto pos_comp = entity->try_get_component_as<component::Position>(component::component_t::POSITION)) {
				const auto history = er.saved_id ? curves.find(*er.saved_id) : curves.end();
				if (history == curves.end()) {
					pos_comp->set_position(now, coord::phys3{er.ne, er.se, er.up});
				}
				else {
					pos_comp->restore_curves(std::move(history->second.positions), std::move(history->second.angles));
				}
				if (entity->has_footprint()) {
					const auto restored_pos = pos_comp->get_positions().get(now);
					auto fp = entity->footprint();
					fp.set_center(restored_pos.ne.to_double(), restored_pos.se.to_double());
					entity->set_footprint(fp);
				}
			}
			if (auto own_comp = entity->try_get_component_as<component::Ownership>(component::component_t::OWNERSHIP)) {
				own_comp->set_owner(now, er.owner);
			}
			if (er.hp >= 0) {
				if (auto live = entity->try_get_component_as<component::Live>(component::component_t::LIVE)) {
					live->set_attribute(now, ATTR_HEALTH, er.hp);
				}
			}
			if (er.build_progress >= 0) {
				if (auto build = entity->try_get_component_as<component::Build>(component::component_t::BUILD)) {
					build->set_progress(er.build_progress);
					build->exact_progress = static_cast<double>(er.build_progress);
				}
			}
			entity->unpacked = er.unpacked;
			if (er.saved_id) {
				restored_entities.emplace(*er.saved_id, entity);
			}
			restored_in_order.push_back(std::move(entity));
		}
		catch (const std::exception &ex) {
			if (error_out) { *error_out = "Could not restore " + er.fqon + ": " + ex.what(); }
			return false;
		}
	}

	for (const auto &record : entity_records) {
		if (record.carrier and not restored_entities.at(*record.carrier)->is_transport_ship()) {
			if (error_out) { *error_out = "Passenger references an entity that is not a transport."; }
			return false;
		}
	}
	for (const auto &[trader, route] : trade_routes) {
		if (restored_entities.at(trader)->trader_routes.empty()) {
			if (error_out) { *error_out = "Trade route references an entity without a trade ability."; }
			return false;
		}
	}
	auto restored_id = [&restored_entities](entity_id_t saved_id) {
		const auto found = restored_entities.find(saved_id);
		return found == restored_entities.end() ? std::numeric_limits<entity_id_t>::max() : found->second->get_id();
	};
	auto optional_target = [&restored_id](entity_id_t id) {
		return id == 0 ? entity_id_t{0} : restored_id(id);
	};
	try {
		for (auto &[id, rally] : rally_points) {
			rally.target_entity = restored_entities.contains(rally.target_entity) ? optional_target(rally.target_entity) : 0;
			restored_entities.at(id)->rally_point = rally;
		}
		for (const auto &[id, saved] : attacks) {
			const auto attack = restored_entities.at(id)->try_get_component_as<component::Attack>(component::component_t::ATTACK);
			ENSURE(attack and restored_entities.contains(saved.target), "Invalid saved attack participant");
			attack->start_attack(restored_id(saved.target), saved.next);
			attack->set_approaching(saved.approaching);
			attack->convert_rounds = saved.convert_rounds;
		}
		for (const auto &[site, saved] : constructions) {
			const auto &entity = restored_entities.at(site);
			const auto build = entity->try_get_component_as<component::Build>(component::component_t::BUILD);
			ENSURE(build and build->is_under_construction(), "Saved construction site has no incomplete building");
			build->exact_progress = saved.progress;
			build->build_seconds = saved.seconds;
			build->last_update = saved.last_update;
			build->schedule_gen = saved.generation;
			build->ordered_by_player = saved.ordered;
			for (const auto &[worker_id, order] : saved.assignments) {
				if (const auto worker = restored_entities.find(worker_id); worker != restored_entities.end()) {
					build->assignments.emplace(worker->second->get_id(), order);
					worker->second->construction_order = order;
					worker->second->building_site = entity->get_id();
					if (saved.active.contains(worker_id)) {
						build->active_builders.insert(worker->second->get_id());
					}
				}
			}
		}
		for (const auto &[id, saved] : resource_states) {
			const auto &entity = restored_entities.at(id);
			auto &spot = entity->resource_spot;
			ENSURE(spot and (not saved.dead or (spot->requires_hunting and saved.remaining > 0)), "Invalid resource component in save");
			spot->remaining = saved.remaining;
			spot->felled = saved.felled;
			if (saved.dead) {
				entity->mark_dead();
			}
		}
		for (auto &[id, saved] : activity_gates) {
			const auto entity = restored_entities.at(id);
			const auto activity = entity->try_get_component_as<component::Activity>(component::component_t::ACTIVITY);
			ENSURE(activity and not entity->is_dead(), "Saved activity has no live entity component");
			saved.node = activity::Node::find(activity->get_start_activity()->get_start(), saved.id);
			ENSURE(saved.node and ((saved.node->get_type() == activity::node_t::XOR_EVENT_GATE)
			                       == (saved.primer != time::TIME_MIN)),
			       "Invalid activity graph node or gate deadline");
		}
		for (auto &[id, saved] : gather_states) {
			const auto gather = restored_entities.at(id)->try_get_component_as<component::Gather>(component::component_t::GATHER);
			ENSURE(gather, "Saved worker has no gather ability");
			gather->order = saved.order;
			gather->target_spot_id = optional_target(saved.target);
			gather->target_resource = std::move(saved.resource);
			gather->last_spot_pos = saved.last_spot;
			gather->retry_count = saved.retries;
			gather->set_cargo(std::move(saved.cargo));
		}
		for (auto &action : actions) {
			const auto &entity = restored_entities.at(action.actor);
			if (action.handler == "game.gather") {
				const auto gather = entity->try_get_component_as<component::Gather>(component::component_t::GATHER);
				ENSURE(gather, "Gather step requires a worker");
				for (const auto *key : {"resource_id", "depot", "manual_depot"}) {
					action.params.at(key) = optional_target(std::any_cast<entity_id_t>(action.params.at(key)));
				}
				action.params.emplace("worker_id", entity->get_id());
				action.params.emplace("order", gather->order);
			}
			else if (action.handler == "game.construction") {
				ENSURE(constructions.contains(action.actor), "Construction event has no saved site state");
				action.params.emplace("entity_id", entity->get_id());
				if (const auto found = action.params.find("worker"); found != action.params.end()) {
					found->second = restored_id(std::any_cast<entity_id_t>(found->second));
				}
			}
			else if (action.handler == "game.attack") {
				const auto attack = entity->try_get_component_as<component::Attack>(component::component_t::ATTACK);
				ENSURE(attack and attack->is_active(), "Attack event has no saved attack state");
				action.params.emplace("entity_ids", std::vector<entity_id_t>{entity->get_id()});
				action.params.emplace("target_id", attack->get_target_id());
				action.params.emplace("order_id", attack->get_order_id());
			}
			else if (action.handler == "game.economy_action") {
				const auto move = entity->try_get_component_as<component::Move>(component::component_t::MOVE);
				ENSURE(move and entity->repair_ability, "Saved repair actor cannot repair");
				entity->repair_order = std::any_cast<uint64_t>(action.params.at("repair_order"));
				action.params.at("move_generation") = move->generation;
				action.params.at("repair_target") = restored_id(std::any_cast<entity_id_t>(action.params.at("repair_target")));
				action.params.emplace("actor", entity->get_id());
			}
			else if (action.handler == "game.heal") {
				ENSURE(entity->heal_ability, "Saved heal actor cannot heal");
				entity->heal_order = std::any_cast<uint64_t>(action.params.at("order_id"));
				action.params.at("target_id") = restored_id(std::any_cast<entity_id_t>(action.params.at("target_id")));
				action.params.emplace("entity_ids", std::vector<entity_id_t>{entity->get_id()});
			}
			else if (action.handler == "game.transport") {
				ENSURE(entity->is_transport_ship(), "Saved transport callback requires a transport ship");
				auto order_owner = entity;
				if (const auto found = action.params.find("passenger_id"); found != action.params.end()) {
					order_owner = restored_entities.at(std::any_cast<entity_id_t>(found->second));
					found->second = order_owner->get_id();
				}
				order_owner->transport_order = std::any_cast<uint64_t>(action.params.at("order"));
				action.params.emplace("transport_id", entity->get_id());
			}
			else {
				action.params.emplace("entity_id", entity->get_id());
				if (action.params.contains("retry_target")) {
					const auto move = entity->try_get_component_as<component::Move>(component::component_t::MOVE);
					ENSURE(move, "Movement retry requires a movable unit");
					action.params.emplace("generation", move->generation);
				}
			}
		}
	}
	catch (const std::exception &ex) {
		if (error_out) { *error_out = ex.what(); }
		return false;
	}
	try {
		ProductionCheckpoint remapped;
		remapped.next_token = production.next_token;
		auto orphan_id = std::numeric_limits<entity_id_t>::max();
		for (auto &completion : completions) {
			auto &jobs = production.jobs.at(completion.actor);
			// Keep removed producers absent so the completion event returns their paid costs.
			completion.actor = orphan_producers.contains(completion.actor)
				? orphan_id-- : restored_entities.at(completion.actor)->get_id();
			completion.token = jobs.front().token;
			remapped.jobs.emplace(completion.actor, std::move(jobs));
		}
		handler->restore_checkpoint(std::move(remapped));
	}
	catch (const std::exception &ex) {
		if (error_out) {
			*error_out = ex.what();
		}
		return false;
	}

	state->set_fog_enabled(header[3] != "0");
	state->set_reveal_map_cheat(header[4] != "0");
	state->set_no_fog_cheat(header[5] != "0");
	state->set_fast_actions_cheat(header[6] != "0");

	const auto local_id = sim.replay_player();
	const auto local = state->get_players().contains(local_id) ? state->get_player(local_id) : nullptr;
	const bool was_resigned = local and local->is_resigned();
	state->set_market_state(market.value_or(MarketPriceState{}));
	state->set_tribute_ledger(tribute);
	for (const auto &[id, player] : state->get_players()) {
		const auto status = statuses.find(id);
		player->status = status == statuses.end() ? PlayerStatus::Active : status->second.status;
		player->resigned_at = status == statuses.end() ? std::nullopt : status->second.resigned_at;
		player->defeat_reason = status == statuses.end() ? std::string{} : status->second.reason;
		const auto profit = trade_profits.find(id);
		player->trade_profit = profit == trade_profits.end() ? 0 : profit->second;
		const auto found = score_records.find(id);
		player->score_ledger = found == score_records.end() ? ScoreLedger{} : found->second;
	}
	state->restore_exploration(std::move(exploration_records));
	for (const auto &pn : player_names) {
		if (state->get_player(pn.pid)) {
			state->set_player_name(pn.pid, pn.name);
		}
	}
	for (const auto &rr : res_records) {
		if (auto player = state->get_player(rr.pid)) {
			player->set_resource(rr.fqon, rr.amount);
		}
	}
	for (const auto &tr : tech_records) {
		if (auto player = state->get_player(tr.pid)) {
			player->record_research(tr.fqon);
		}
	}
	for (const auto &dr : diplo_records) {
		state->set_stance(dr.a, dr.b, static_cast<DiplomaticStance>(dr.stance));
	}

	// Remove all existing entities before restoring saved entities.
	std::vector<entity_id_t> existing_ids;
	for (const auto &[eid, _] : state->get_game_entities()) {
		existing_ids.push_back(eid);
	}
	const auto map = state->get_map();
	const auto occupancy = map ? map->get_dynamic_occupancy() : nullptr;
	for (entity_id_t eid : existing_ids) {
		const auto &entity = state->get_game_entity(eid);
		if (const auto activity = entity->try_get_component_as<component::Activity>(component::component_t::ACTIVITY)) {
			activity->cancel_events(now);
		}
		entity->mark_dead();
		state->remove_game_entity(eid);
		if (occupancy) {
			occupancy->remove_entity(eid);
		}
	}

	for (size_t i = 0; i < entity_records.size(); ++i) {
		const auto &entity = restored_in_order[i];
		const auto &record = entity_records[i];
		state->add_game_entity(entity);
		if (record.carrier) {
			continue;
		}
		factory->attach_entity_renderer(entity);
		if (map and not entity->is_dead()) {
			const auto pos = entity->try_get_component_as<component::Position>(component::component_t::POSITION);
			const auto endpoint = pos->get_positions().get(time::TIME_MAX);
			register_entity_in_dynamic_occupancy(*map, *entity, endpoint.ne.to_double(), endpoint.se.to_double());
		}
		const auto saved_activity = record.saved_id ? activity_gates.find(*record.saved_id) : activity_gates.end();
		if (saved_activity != activity_gates.end()) {
			const auto &saved = saved_activity->second;
			system::Activity::restore(now, saved.node, saved.primer, entity, loop, state);
		}
		else if (const auto activity = entity->try_get_component_as<component::Activity>(component::component_t::ACTIVITY);
		         activity and not entity->is_dead()) {
			activity->init(now);
			entity->get_manager()->run_activity_system(now);
		}
	}
	for (const auto &completion : completions) {
		loop->create_event(handler, commander, state, completion.at,
		                   {{"actor", completion.actor}, {"finish", true}, {"token", completion.token}});
	}

	for (const auto &record : entity_records) {
		if (not record.carrier) {
			continue;
		}
		const auto &carrier = restored_entities.at(*record.carrier);
		const auto &passenger = restored_entities.at(*record.saved_id);
		passenger->embarked_in = carrier->get_id();
		carrier->embarked_units.push_back(passenger->get_id());
	}
	for (const auto &[saved_id, rstate] : relic_states) {
		if (const auto found = restored_entities.find(saved_id); found != restored_entities.end()) {
			found->second->carrying_relic = rstate.first;
			found->second->garrisoned_relics = rstate.second;
			if (rstate.second > 0 and found->second->is_monastery()) {
				relic::schedule_monastery_income(*loop, commander, state, found->second, now);
			}
		}
	}

	for (const auto &action : actions) {
		const auto &entity = restored_entities.at(action.actor);
		if (action.handler == "game.gather" or action.handler == "game.construction" or action.handler == "game.attack"
		    or action.handler == "game.economy_action" or action.handler == "game.heal" or action.handler == "game.transport") {
			loop->create_event(action.handler, commander, state, action.at, action.params);
		}
		else {
			loop->create_event(action.handler, entity->get_manager(), state, action.at, action.params);
		}
	}
	loop->discard_handler_events("game.projectile_impact");
	for (const auto &projectile : state->get_active_projectiles(time::TIME_MIN)) {
		state->remove_projectile(projectile.id);
	}
	for (auto &impact : projectiles) {
		auto &p = impact.trajectory;
		p.attacker_id = restored_id(p.attacker_id);
		p.target_id = restored_id(p.target_id);
		const auto id = state->add_projectile(p);
		loop->create_event("game.projectile_impact", commander, state, p.impact_time, {
			{"projectile_id", id}, {"attacker_id", p.attacker_id}, {"target_id", p.target_id},
			{"killer", p.owner}, {"damage", impact.damage}, {"health_fqon", impact.attribute},
			{"aim_ne", p.aim_point.ne.to_double()}, {"aim_se", p.aim_point.se.to_double()},
			{"hit_radius", p.hit_radius}, {"splash_radius", p.splash_radius},
		});
	}
	for (const auto &entity : restored_in_order) {
		if (not entity->is_embarked()) {
			entity->refresh_action_animation(*state, now);
		}
	}
	for (auto &[trader, route] : trade_routes) {
		const auto &entity = restored_entities.at(trader);
		route.home_post = restored_id(route.home_post);
		route.target_post = restored_id(route.target_post);
		entity->trade_state = route;
		if (route.active) {
			using Phase = commerce::TradeHandler::Phase;
			const auto found = trade_steps.find(trader);
			const auto step = found == trade_steps.end()
				? TradeStep{now, route.returning ? Phase::ToHome : Phase::ToTarget, false} : found->second;
			loop->create_event("game.trade", commander, state, step.at, {
				{"trader_id", entity->get_id()},
				{"phase", step.phase},
				{"order", route.order},
				{"allied_only", step.allied_only},
			});
		}
	}

	if (const auto &runtime = sim.get_trigger_runtime(); runtime and local and trigger_checkpoint.empty()) {
		if (local->is_resigned()) {
			runtime->mission_state().declare_defeat(local->defeat_reason);
		}
		else if (was_resigned) {
			runtime->mission_state().restore_before_resignation();
		}
	}

	try {
		std::map<entity_id_t, entity_id_t> entity_remap;
		for (const auto &[id, entity] : restored_entities) {
			entity_remap.emplace(id, entity->get_id());
		}
		if (not trigger_checkpoint.empty()) {
			state->clear_named_entities();
			for (const auto &[name, id] : named_entities) {
				state->register_named_entity(name, restored_id(id));
			}
			sim.get_trigger_runtime()->load_checkpoint(trigger_checkpoint, now - saved_at, entity_remap);
		}
		if (population_limit) {
			state->set_population_limit(*population_limit);
		}
		state->set_match_time_offset(match_time.value_or(saved_at) - now);
		if (not wildlife_checkpoint.empty()) {
			wildlife::load_checkpoint(wildlife_checkpoint, now - saved_at, now, entity_remap, loop, state);
		}
		sim.load_ai_checkpoint(ai_checkpoint, now - saved_at, entity_remap);
	}
	catch (const std::exception &ex) {
		if (error_out) { *error_out = ex.what(); }
		return false;
	}
	state->update_visibility(now);
	state->update_player_economies(now);
	return true;
}


bool GameSaveManager::save_to_file(GameSimulation &sim,
                                   const std::string &file_path,
                                   std::string *error_out) {
	try {
		const std::string payload = GameSaveManager::serialize(sim);
		if (payload.empty()) {
			if (error_out) {
				*error_out = "No active game state to save.";
			}
			return false;
		}
		std::filesystem::path p{file_path};
		if (p.has_parent_path()) {
			std::filesystem::create_directories(p.parent_path());
		}
		QSaveFile out{QString::fromStdString(file_path)};
		if (not out.open(QIODevice::WriteOnly)
		    or out.write(payload.data(), static_cast<qint64>(payload.size())) != static_cast<qint64>(payload.size())
		    or not out.commit()) {
			if (error_out) {
				*error_out = "Could not save " + file_path + ": " + out.errorString().toStdString();
			}
			return false;
		}
		return true;
	}
	catch (const std::exception &ex) {
		if (error_out) {
			*error_out = ex.what();
		}
		return false;
	}
}


bool GameSaveManager::load_from_file(GameSimulation &sim,
                                     const std::string &file_path,
                                     std::string *error_out,
                                     std::string *initial_snapshot) {
	try {
		std::ifstream in{file_path, std::ios::binary};
		if (not in.is_open()) {
			if (error_out) {
				*error_out = "Save file not found: " + file_path;
			}
			return false;
		}
		std::ostringstream buf;
		buf << in.rdbuf();
		auto bytes = std::move(buf).str();
		ENSURE(not initial_snapshot or bytes.starts_with(save_container::magic),
		       "A replay initial checkpoint requires a binary .oasave file");
		if (not GameSaveManager::deserialize(sim, bytes, error_out)) {
			return false;
		}
		if (initial_snapshot) {
			*initial_snapshot = std::move(bytes);
		}
		return true;
	}
	catch (const std::exception &ex) {
		if (error_out) {
			*error_out = ex.what();
		}
		return false;
	}
}


bool GameSaveManager::load_for_play(GameSimulation &sim, const std::string &file_path,
                                    uint64_t player, std::string *error_out,
                                    std::string *initial_snapshot) {
	if (not sim.set_local_player(player)) {
		if (error_out) {
			*error_out = "Save player must be an existing non-Gaia seat.";
		}
		return false;
	}
	return load_from_file(sim, file_path, error_out, initial_snapshot);
}


std::vector<SaveSlotInfo> GameSaveManager::list_saves(const std::string &saves_dir) {
	std::vector<SaveSlotInfo> result;
	std::error_code ec;
	if (not std::filesystem::exists(saves_dir, ec)) {
		return result;
	}
	for (const auto &entry : std::filesystem::directory_iterator(saves_dir, ec)) {
		if (not entry.is_regular_file() or entry.path().extension() != ".oasave") {
			continue;
		}
		std::string summary;
		std::ifstream in{entry.path(), std::ios::binary};
		std::string first_line;
		std::string signature(save_container::magic.size(), '\0');
		if (in.read(signature.data(), static_cast<std::streamsize>(signature.size()))
		    and signature == save_container::magic) {
			try {
				const auto directory = save_container::read_directory(in);
				const auto meta = std::ranges::find(directory, "META", &save_container::Entry::tag);
				ENSURE(meta != directory.end(), "Missing save metadata");
				std::ostringstream text;
				unpack_section(text, in, *meta, false);
				first_line = std::move(text).str();
			}
			catch (const std::exception &) {
				summary = "Invalid save";
			}
		}
		else {
			in.clear();
			in.seekg(0);
			std::getline(in, first_line);
		}
		if (not first_line.empty()) {
			const auto fields = split_pipe(first_line);
			if (fields.size() >= 2 and fields[0] == SAVE_VERSION) {
				int64_t raw{};
				const auto *end = fields[1].data() + fields[1].size();
				const auto parsed = std::from_chars(fields[1].data(), end, raw);
				if (parsed.ec == std::errc{} and parsed.ptr == end) {
					std::ostringstream label;
					label << "t=" << time::time_t::from_raw_value(raw).to_double() << 's';
					summary = label.str();
				}
			}
			else if (fields.size() >= 2 and fields[0] == "OPENAGE_SAVE_V1") {
				summary = "t=" + fields[1] + "s";
			}
		}
		result.push_back({
			entry.path().stem().string(),
			entry.path().string(),
			summary,
		});
	}
	std::ranges::sort(result, {}, &SaveSlotInfo::name);
	return result;
}

namespace tests {

void save_format() {
	const std::string meta = "OPENAGE_SAVE_V2|65536|1|1|0|0|0\n";
	const std::string job = "JOB|10|0|1|1|0|12.5|1|train.id|unit.id|12.5|Food|50\n";
	std::string tiles(4095, '0');
	tiles[0] = tiles[7] = tiles[8] = tiles.back() = '1';
	const auto visibility = "EXPLORED|0|4095|1|" + tiles + "\n";
	std::string entity_text;
	for (uint32_t i = 0; i <= entity_rows_per_block; ++i) {
		entity_text += "ENTITY|unit.id|0|2.5|4|0|25|-1|0|" + std::to_string(i * 2) + "|\n";
	}
	const auto data = meta + visibility + entity_text + "PRODUCTION|2\n" + job + "COMPLETION|10|819200\n";
	const auto snapshot = pack_snapshot(data);
	TESTEQUALS(snapshot.starts_with(save_container::magic), true);
	TESTEQUALS(decode_snapshot(snapshot, false), data);
	const auto dumped = dump_save(snapshot);
	TESTEQUALS(dumped.contains("# [PROD]"), true);
	TESTEQUALS(pack_save(dumped), snapshot);
	TESTTHROWS(pack_save(meta));
	const auto second_block_id = std::to_string(entity_rows_per_block * 2);
	TESTEQUALS(dumped.contains("# ENTS block=1 ids=" + second_block_id + ".." + second_block_id), true);

	std::istringstream in{snapshot};
	std::vector<save_container::Section> payloads;
	for (const auto &entry : save_container::read_directory(in)) {
		if (entry.tag == "VISI") {
			TESTEQUALS(entry.version, compact_version);
			TESTEQUALS(entry.codec, 1u);
			TESTEQUALS(entry.decoded_size, 576u);
			auto damaged = snapshot;
			damaged[entry.offset] ^= 1;
			TESTTHROWS(dump_save(damaged));
		}
		if (entry.tag == "ENTS") {
			TESTEQUALS(entry.version, entity_block_version);
			TESTEQUALS(entry.codec, 0u);
		}
		payloads.push_back({entry.tag, save_container::read_section(in, entry), entry.version, entry.flags, entry.codec != 0});
	}

	// Recompute the outer checksum to exercise validation of an individual block.
	const auto entities = std::ranges::find(payloads, "ENTS", &save_container::Section::tag);
	const auto last_byte = entities->data.size() - 1;
	entities->data[last_byte] ^= 1;
	TESTTHROWS(decode_snapshot(save_container::encode(payloads), false));
	entities->data[last_byte] ^= 1;

	std::string_view meta_records{payloads.front().data};
	const auto meta_record = save_container::read_item(meta_records);
	const auto metadata = std::string{meta_record.data};
	const auto with_extension = [&](uint16_t flags) {
		auto extended = metadata;
		save_container::write_item(extended, 20, flags, "future value");
		payloads.front().data.clear();
		save_container::write_item(payloads.front().data, meta_record.id, meta_record.flags, extended);
		return save_container::encode(payloads);
	};
	payloads.push_back({"THMB", "future section", 1, 0});
	const auto optional = with_extension(0);
	TESTEQUALS(decode_snapshot(optional, false).starts_with(meta), true);
	TESTEQUALS(dump_save(optional).contains("# [THMB]"), true);
	TESTTHROWS(decode_snapshot(with_extension(save_container::required), false));
	payloads.front().data.clear();
	save_container::write_item(payloads.front().data, meta_record.id, meta_record.flags, metadata);
	payloads.back().flags = save_container::required;
	TESTTHROWS(decode_snapshot(save_container::encode(payloads), false));

	auto corrupt = snapshot;
	corrupt[save_container::read_directory(in).front().offset] ^= 1;
	TESTTHROWS(dump_save(corrupt));
	TESTTHROWS(dump_save(snapshot.substr(0, snapshot.size() - 1)));
}

} // namespace tests

} // namespace openage::gamestate
