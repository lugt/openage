// Copyright 2026+ the openage authors. See copying.md for legal info.

module;

#include <algorithm>
#include <any>
#include <bit>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <limits>
#include <map>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <QSaveFile>
#include <QTemporaryDir>

#include "config.h"
#include "coord/phys.h"
#include "cvar/cvar.h"
#include "error/error.h"
#include "event/event_loop.h"
#include "event/eventhandler.h"
#include "gamestate/component/api/build.h"
#include "gamestate/component/api/live.h"
#include "gamestate/component/internal/commands/types.h"
#include "gamestate/component/internal/ownership.h"
#include "gamestate/component/internal/position.h"
#include "gamestate/entity_factory.h"
#include "gamestate/event/economy_action.h"
#include "gamestate/event/send_command.h"
#include "gamestate/game.h"
#include "gamestate/game_entity.h"
#include "gamestate/game_state.h"
#include "gamestate/map.h"
#include "gamestate/player.h"
#include "gamestate/save_load.h"
#include "gamestate/simulation.h"
#include "scenario/mission_pack.h"
#include "scenario/static_occupancy_grid.h"
#include "scenario/trigger/trigger_runtime.h"
#include "testing/testing.h"
#include "time/time_loop.h"
#include "util/fslike/directory.h"

export module openage.gamestate.replay;

import openage.gamestate.save_container;

namespace openage::gamestate::replay {

using param_map = openage::event::EventHandler::param_map;
using save_container::read_integer;
using save_container::write_integer;

export struct Command {
	std::string handler;
	param_map::map_t params;
};

export struct Batch {
	time::time_t at;
	std::vector<Command> commands;
};

export struct Recording {
	std::string scenario;
	std::string setup;
	std::string ai;
	std::vector<Batch> batches;
	std::vector<std::pair<std::string, std::string>> modpacks;
	std::string initial_snapshot{};
};

namespace {

constexpr std::string_view magic{"OAREPL\r\n"};

uint32_t count(size_t size) {
	ENSURE(size <= std::numeric_limits<uint32_t>::max(), "Replay record is too large");
	return static_cast<uint32_t>(size);
}

void put_string(std::string &out, std::string_view value) {
	write_integer(out, count(value.size()));
	out.append(value);
}

std::string get_string(std::string_view &data) {
	return std::string{save_container::take(data, read_integer<uint32_t>(data))};
}

constexpr uint16_t compact_timeline = 2;

void put_varint(std::string &out, uint64_t value) {
	while (value >= 128) {
		write_integer(out, static_cast<uint8_t>((value & 127) | 128));
		value >>= 7;
	}
	write_integer(out, static_cast<uint8_t>(value));
}

uint64_t get_varint(std::string_view &data) {
	uint64_t value = 0;
	for (unsigned shift = 0; shift < 64; shift += 7) {
		const auto byte = read_integer<uint8_t>(data);
		ENSURE(shift != 63 or byte <= 1, "Replay variable integer overflow");
		value |= uint64_t{byte & 127u} << shift;
		if (byte < 128) {
			return value;
		}
	}
	throw Error{MSG(err) << "Invalid replay variable integer"};
}

enum class Field : uint8_t {
	Boolean = 1,
	Unsigned,
	Signed,
	Number,
	String,
	Position,
	Angle,
	Entities,
	Order,
	Stance,
};

using component::command::command_t;

void put_field(std::string &out, const std::any &value, save_container::StringTable &strings) {
	if (const auto p = std::any_cast<bool>(&value)) {
		write_integer(out, static_cast<uint8_t>(Field::Boolean));
		write_integer(out, static_cast<uint8_t>(*p));
	}
	else if (const auto p = std::any_cast<uint64_t>(&value)) {
		write_integer(out, static_cast<uint8_t>(Field::Unsigned));
		write_integer(out, *p);
	}
	else if (const auto p = std::any_cast<int64_t>(&value)) {
		write_integer(out, static_cast<uint8_t>(Field::Signed));
		write_integer(out, *p);
	}
	else if (const auto p = std::any_cast<double>(&value)) {
		write_integer(out, static_cast<uint8_t>(Field::Number));
		write_integer(out, std::bit_cast<uint64_t>(*p));
	}
	else if (const auto p = std::any_cast<std::string>(&value)) {
		write_integer(out, static_cast<uint8_t>(Field::String));
		write_integer(out, strings.intern(*p));
	}
	else if (const auto p = std::any_cast<coord::phys3>(&value)) {
		write_integer(out, static_cast<uint8_t>(Field::Position));
		write_integer(out, p->ne.get_raw_value());
		write_integer(out, p->se.get_raw_value());
		write_integer(out, p->up.get_raw_value());
	}
	else if (const auto p = std::any_cast<coord::phys_angle_t>(&value)) {
		write_integer(out, static_cast<uint8_t>(Field::Angle));
		write_integer(out, p->get_raw_value());
	}
	else if (const auto p = std::any_cast<std::vector<entity_id_t>>(&value)) {
		write_integer(out, static_cast<uint8_t>(Field::Entities));
		write_integer(out, count(p->size()));
		for (const auto entity : *p) {
			write_integer(out, entity);
		}
	}
	else if (const auto p = std::any_cast<command_t>(&value)) {
		write_integer(out, static_cast<uint8_t>(Field::Order));
		write_integer(out, static_cast<uint8_t>(*p));
	}
	else if (const auto p = std::any_cast<DiplomaticStance>(&value)) {
		write_integer(out, static_cast<uint8_t>(Field::Stance));
		write_integer(out, static_cast<uint8_t>(*p));
	}
	else {
		throw Error{MSG(err) << "Unsupported replay parameter type " << value.type().name()};
	}
}

std::any get_field(std::string_view &data, const std::vector<std::string> *strings) {
	switch (static_cast<Field>(read_integer<uint8_t>(data))) {
	case Field::Boolean: {
		const auto value = read_integer<uint8_t>(data);
		ENSURE(value <= 1, "Invalid replay boolean");
		return value != 0;
	}
	case Field::Unsigned:
		return read_integer<uint64_t>(data);
	case Field::Signed:
		return read_integer<int64_t>(data);
	case Field::Number: {
		const auto value = std::bit_cast<double>(read_integer<uint64_t>(data));
		ENSURE(std::isfinite(value), "Invalid replay number");
		return value;
	}
	case Field::String:
		return strings ? std::string{save_container::resolve_string(data, *strings)} : get_string(data);
	case Field::Position:
		return coord::phys3{
			coord::phys_t::from_raw_value(read_integer<int64_t>(data)),
			coord::phys_t::from_raw_value(read_integer<int64_t>(data)),
			coord::phys_t::from_raw_value(read_integer<int64_t>(data)),
		};
	case Field::Angle:
		return coord::phys_angle_t::from_raw_value(read_integer<int32_t>(data));
	case Field::Entities: {
		const auto size = read_integer<uint32_t>(data);
		ENSURE(size <= data.size() / sizeof(entity_id_t), "Invalid replay entity count");
		std::vector<entity_id_t> entities;
		entities.reserve(size);
		for (uint32_t i = 0; i < size; ++i) {
			entities.push_back(read_integer<entity_id_t>(data));
		}
		return entities;
	}
	case Field::Order: {
		const auto value = read_integer<uint8_t>(data);
		ENSURE(value <= static_cast<uint8_t>(command_t::TRADE), "Unknown replay order");
		return static_cast<command_t>(value);
	}
	case Field::Stance: {
		const auto value = read_integer<uint8_t>(data);
		ENSURE(value <= static_cast<uint8_t>(DiplomaticStance::Enemy), "Unknown replay diplomatic stance");
		return static_cast<DiplomaticStance>(value);
	}
	}
	throw Error{MSG(err) << "Unknown replay parameter type"};
}

bool supported_handler(std::string_view handler) {
	return handler == "game.spawn_entity" or handler == "game.send_command"
	    or handler == "game.group_move" or handler == "game.gather"
	    or handler == "game.economy_action" or handler == "game.diplomacy"
	    or handler == "game.market_exchange" or handler == "game.tribute"
	    or handler == "game.resign" or handler == "scenario.original_selection";
}

std::string encode(const Recording &recording) {
	std::string info;
	put_string(info, recording.scenario);
	put_string(info, recording.setup);
	put_string(info, recording.ai);
	write_integer(info, count(recording.modpacks.size()));
	for (const auto &[id, version] : recording.modpacks) {
		put_string(info, id);
		put_string(info, version);
	}
	save_container::StringTable strings;
	std::string timeline;
	uint64_t previous = 0;
	bool first = true;
	for (const auto &batch : recording.batches) {
		const auto raw = batch.at.get_raw_value();
		ENSURE(raw >= 0 and (first or static_cast<uint64_t>(raw) > previous)
		           and batch.at <= time::TIME_MAX / 1000,
		       "Invalid replay batch time");
		const auto at = static_cast<uint64_t>(raw);
		put_varint(timeline, at - previous);
		put_varint(timeline, count(batch.commands.size()));
		previous = at;
		first = false;
		for (const auto &command : batch.commands) {
			ENSURE(supported_handler(command.handler), "Unknown replay command " << command.handler);
			write_integer(timeline, strings.intern(command.handler));
			write_integer(timeline, count(command.params.size()));
			std::map<std::string_view, const std::any *> sorted;
			for (const auto &[key, value] : command.params) {
				sorted.emplace(key, &value);
			}
			for (const auto &[key, value] : sorted) {
				write_integer(timeline, strings.intern(key));
				put_field(timeline, *value, strings);
			}
		}
	}
	std::vector<save_container::Section> sections{
		{"RINF", std::move(info)},
		{"CMDS", std::move(timeline), compact_timeline},
		{"STRS", strings.encode()},
	};
	if (not recording.initial_snapshot.empty()) {
		ENSURE(recording.ai.empty() and recording.initial_snapshot.starts_with(save_container::magic),
		       "Replay initial state requires a binary save and cannot include separate AI profiles");
		sections.push_back({"INIT", recording.initial_snapshot});
	}
	return save_container::encode(sections, magic);
}

Recording decode(std::istream &input) {
	Recording recording;
	bool has_info = false;
	bool has_timeline = false;
	const auto directory = save_container::read_directory(input, magic);
	std::optional<std::vector<std::string>> strings;
	const auto table = std::ranges::find(directory, "STRS", &save_container::Entry::tag);
	if (table != directory.end()) {
		ENSURE(table->version == save_container::section_version, "Unsupported replay string table version");
		strings = save_container::read_strings(save_container::read_section(input, *table));
	}
	for (const auto &entry : directory) {
		if (entry.tag == "STRS") {
			continue;
		}
		if (entry.tag == "INIT") {
			ENSURE(entry.version == save_container::section_version and entry.flags == save_container::required,
			       "Unsupported replay initial state");
			recording.initial_snapshot = save_container::read_section(input, entry);
			ENSURE(recording.initial_snapshot.starts_with(save_container::magic), "Invalid replay initial save");
			continue;
		}
		if (entry.tag != "RINF" and entry.tag != "CMDS") {
			ENSURE(not (entry.flags & save_container::required), "Unknown required replay section " << entry.tag);
			continue;
		}
		const bool compact = entry.tag == "CMDS" and entry.version == compact_timeline;
		ENSURE(entry.version == save_container::section_version or compact, "Unsupported replay section version");
		ENSURE(not compact or strings, "Missing replay string table");
		const auto bytes = save_container::read_section(input, entry);
		std::string_view data{bytes};
		if (entry.tag == "RINF") {
			has_info = true;
			recording.scenario = get_string(data);
			recording.setup = get_string(data);
			recording.ai = get_string(data);
			const auto modpacks = read_integer<uint32_t>(data);
			for (uint32_t i = 0; i < modpacks; ++i) {
				auto id = get_string(data);
				recording.modpacks.emplace_back(std::move(id), get_string(data));
			}
			ENSURE(data.empty(), "Unexpected replay metadata");
			continue;
		}

		has_timeline = true;
		auto previous = time::TIME_MIN;
		while (not data.empty()) {
			int64_t raw;
			if (compact) {
				const auto prior = previous == time::TIME_MIN ? 0 : previous.get_raw_value();
				const auto delta = get_varint(data);
				ENSURE(delta <= static_cast<uint64_t>((time::TIME_MAX / 1000).get_raw_value() - prior),
				       "Replay batch time overflow");
				raw = prior + static_cast<int64_t>(delta);
			}
			else {
				raw = read_integer<int64_t>(data);
			}
			const auto at = time::time_t::from_raw_value(raw);
			ENSURE(at >= time::time_t::zero() and at > previous and at <= time::TIME_MAX / 1000, "Invalid replay batch time");
			previous = at;
			Batch batch{at, {}};
			const auto commands = compact ? get_varint(data) : read_integer<uint32_t>(data);
			ENSURE(commands <= data.size() / 8, "Invalid replay command count");
			for (uint64_t i = 0; i < commands; ++i) {
				Command command{compact ? save_container::resolve_string(data, *strings) : get_string(data), {}};
				ENSURE(supported_handler(command.handler), "Unknown replay command " << command.handler);
				const auto fields = read_integer<uint32_t>(data);
				for (uint32_t j = 0; j < fields; ++j) {
					std::string key = compact ? save_container::resolve_string(data, *strings) : get_string(data);
					ENSURE(command.params.try_emplace(std::move(key), get_field(data, compact ? &*strings : nullptr)).second,
					       "Duplicate replay parameter");
				}
				batch.commands.push_back(std::move(command));
			}
			recording.batches.push_back(std::move(batch));
		}
	}
	ENSURE(has_info and has_timeline and not recording.batches.empty(), "Replay has no complete timeline");
	ENSURE(recording.initial_snapshot.empty() or recording.ai.empty(), "Replay initial state cannot contain active AI");
	return recording;
}

} // namespace

/** Read a checked native game recording. */
export Recording read(const std::string &path) {
	std::ifstream input{path, std::ios::binary};
	ENSURE(input, "Cannot open replay " << path);
	return decode(input);
}

/** Atomically publish a completed recording. */
export void write(const std::string &path, const Recording &recording) {
	const auto bytes = encode(recording);
	QSaveFile output{QString::fromStdString(path)};
	ENSURE(output.open(QIODevice::WriteOnly)
	           and output.write(bytes.data(), static_cast<qint64>(bytes.size())) == static_cast<qint64>(bytes.size())
	           and output.commit(),
	       "Cannot write replay " << path << ": " << output.errorString().toStdString());
}

} // namespace openage::gamestate::replay

namespace openage::gamestate::replay::tests {

export void codec() {
	using namespace replay;
	const auto at = time::time_t::from_raw_value(998);
	const coord::phys3 position{coord::phys_t{-2}, coord::phys_t::from_raw_value(123), coord::phys_t{0}};
	const Recording recording{"mission", "setup", "", {
		{time::time_t::zero(), {}},
		{time::time_t::from_raw_value(81), {}},
		{at, {{"game.send_command", {
			{"type", component::command::command_t::MOVE},
			{"entity_ids", std::vector<entity_id_t>{99, 3}},
			{"target", position},
		}}, {"game.resign", {{"player", player_id_t{2}}, {"reason", std::string{"player_resigned"}}}}}},
	}, {}};
	const auto bytes = encode(recording);
	std::istringstream input{bytes};
	const auto restored = decode(input);
	TESTEQUALS(restored.scenario, recording.scenario);
	TESTEQUALS(restored.batches.size(), 3u);
	TESTEQUALS(restored.batches[1].at.get_raw_value(), 81);
	TESTEQUALS(restored.batches[1].commands.empty(), true);
	TESTEQUALS(restored.batches[2].at.get_raw_value(), at.get_raw_value());
	const auto &commands = restored.batches[2].commands;
	TESTEQUALS(commands.size(), 2u);
	TESTEQUALS(commands[0].handler, "game.send_command");
	TESTEQUALS(std::any_cast<coord::phys3>(commands[0].params.at("target")).se.get_raw_value(), 123);
	TESTEQUALS(std::any_cast<const std::vector<entity_id_t> &>(commands[0].params.at("entity_ids"))[1], 3u);
	TESTEQUALS(std::any_cast<player_id_t>(commands[1].params.at("player")), 2u);
	TESTEQUALS(std::any_cast<std::string>(commands[1].params.at("reason")), "player_resigned");
	TESTEQUALS(encode(restored), bytes);

	auto corrupted = bytes;
	corrupted[32] ^= 1;
	std::istringstream bad{corrupted};
	TESTTHROWS(decode(bad));
}

namespace {

class StopRecording final : public openage::event::OnceEventHandler {
public:
	StopRecording(GameSimulation &simulation, std::string export_path) :
		OnceEventHandler{"test.replay.stop"},
		simulation{simulation},
		export_path{std::move(export_path)} {}

	void setup_event(const std::shared_ptr<openage::event::Event> &,
	                 const std::shared_ptr<openage::event::State> &) override {}

	void invoke(openage::event::EventLoop &, const std::shared_ptr<openage::event::EventEntity> &,
	            const std::shared_ptr<openage::event::State> &, const time::time_t &,
	            const param_map &) override {
		this->simulation.export_replay(this->export_path);
		this->simulation.stop();
	}

	time::time_t predict_invoke_time(const std::shared_ptr<openage::event::EventEntity> &,
	                                 const std::shared_ptr<openage::event::State> &,
	                                 const time::time_t &at) override {
		return at;
	}

private:
	GameSimulation &simulation;
	std::string export_path;
};

} // namespace

export void takeover() {
	const auto directory = std::make_shared<util::fslike::Directory>(config::buildsystem_sourcefile_dir);
	const auto root = directory->root();
	QTemporaryDir recordings;
	TESTEQUALS(recordings.isValid(), true);
	const auto path = recordings.filePath(QStringLiteral("game.oareplay")).toStdString();
	const auto replacement = R"({"players":[
		{"player":0,"strategy":"hd_reference","workers":0,"construction":false,"research":false,"scouting":false,"defense":false,"attacks":false,"tribute":false},
		{"player":1,"strategy":"hd_reference","workers":0,"construction":false,"research":false,"scouting":false,"defense":false,"attacks":false,"tribute":false}
	]})";
	enum class Mode { Record, Play, Live };
	auto start = [&](Mode mode, double takeover_at = -1, const std::string &profiles = {},
	                 const std::string &target = {}) {
		auto sim = std::make_shared<GameSimulation>(
			root, std::make_shared<cvar::CVarManager>(root), std::make_shared<time::TimeLoop>());
		const auto &archive = target.empty() ? path : target;
		sim->configure_replay(mode == Mode::Play ? archive : "", mode == Mode::Record ? archive : "",
		                      takeover_at, 0, true, profiles);
		sim->set_modpacks({"de2_base"});
		sim->initialize();
		const auto state = sim->get_game()->get_state();
		const auto loop = sim->get_event_loop();
		const auto factory = sim->get_entity_factory();
		state->add_player(factory->add_player(loop, state, "", 1));
		auto spawn = [&](const std::string &definition, const coord::phys3 &position) {
			const auto entity = factory->add_game_entity(loop, state, 0, definition, false);
			entity->try_get_component_as<component::Build>(component::component_t::BUILD)->set_progress(100);
			entity->try_get_component_as<component::Position>(component::component_t::POSITION)->set_position(time::TIME_ZERO, position);
			entity->try_get_component_as<component::Ownership>(component::component_t::OWNERSHIP)->set_owner(time::TIME_ZERO, 0);
			state->add_game_entity(entity);
			return entity;
		};
		spawn("de2_base.data.game_entity.generic.house.house.House", {5, 5, 0});
		const auto trainer = spawn("de2_base.data.game_entity.generic.town_center.town_center.TownCenter", {9, 5, 0});
		const auto training = std::ranges::find_if(trainer->action_options, [](const ActionOption &option) {
			return option.kind == ActionKind::Train and option.subject.ends_with(".Villager");
		});
		TESTEQUALS(training != trainer->action_options.end(), true);
		state->get_player(0)->add_resource("de2_base.data.util.resource.types.Food", 200);
		sim->initialize_replay("");
		return std::tuple{sim, trainer->get_id(), training->id, time::time_t::from_double(training->seconds)};
	};

	const auto [live, actor, option, duration] = start(Mode::Record);
	const auto zero = time::time_t::zero();
	const auto prefix_path = recordings.filePath(QStringLiteral("prefix.oareplay")).toStdString();
	live->enable_match_statistics();
	live->submit_player_event("game.economy_action", zero, {
		{"actor", actor}, {"option", option}, {"issuer", player_id_t{0}},
	});
	live->get_event_loop()->create_event(std::make_shared<StopRecording>(*live, prefix_path), live->get_commander(),
	                                    live->get_game()->get_state(), zero);
	live->run();
	live->export_replay();
	const auto prefix = replay::read(prefix_path);
	TESTEQUALS(prefix.batches.size(), 1u);
	TESTEQUALS(prefix.batches.front().commands.empty(), true);
	TESTTHROWS(live->export_replay(prefix_path));
	const auto live_economy = live->get_game()->get_state()->player_economy(0);
	TESTEQUALS(live->match_performance().batches, 1);
	TESTEQUALS(live_economy.total_hp > 0, true);
	TESTEQUALS(live_economy.building_value > 0, true);
	const auto live_queue = live->get_economy_handler()->queue_snapshot(actor, zero);
	TESTEQUALS(live_queue.size(), 1u);
	TESTEQUALS(duration > time::time_t{2}, true);

	auto tape = replay::read(path);
	TESTEQUALS(tape.batches.front().commands.size(), 1u);
	tape.batches.push_back({time::time_t{2}, {{"game.resign", {{"player", player_id_t{0}}}}}});
	replay::write(path, tape);

	const auto [spectator, spectator_actor, spectator_option, spectator_duration] = start(Mode::Play);
	spectator->run();
	TESTEQUALS(spectator->get_game()->get_state()->get_player(0)->is_eliminated(), true);

	{
		const auto [snapshot, snapshot_actor, snapshot_option, snapshot_duration] = start(Mode::Play, 1);
		snapshot->run();
		const auto save_path = recordings.filePath(QStringLiteral("branch.oasave")).toStdString();
		std::string save_error;
		TESTEQUALS(GameSaveManager::save_to_file(*snapshot, save_path, &save_error), true);
		{
			const auto [resume, resume_actor, resume_option, resume_duration] = start(Mode::Live);
			resume->initialize_from_save(save_path, 1, replacement);
			TESTEQUALS(resume->replay_player(), player_id_t{1});
			TESTEQUALS(resume->has_ai(), true);
			TESTEQUALS(resume->get_economy_handler()->checkpoint().jobs.size(), 1u);
			const auto ai_state = resume->ai_snapshot(zero);
			TESTEQUALS(ai_state.contains("AI_STATE player=0"), true);
			TESTEQUALS(ai_state.contains("AI_STATE player=1"), false);
		}
		{
			const auto active_save = recordings.filePath(QStringLiteral("active-ai.oasave")).toStdString();
			const auto [source, source_actor, source_option, source_duration] = start(Mode::Live);
			source->initialize_from_save(save_path, 1, R"({"players":[{"player":0,"strategy":"baseline",
				"workers":4,"army":0,"construction":false,"research":false,"scouting":false,"defense":false}]})");
			const auto source_state = source->get_game()->get_state();
			const auto source_loop = source->get_event_loop();
			const auto spawn = [&](const std::string &definition, const coord::phys3 &point) {
				auto entity = source->get_entity_factory()->add_game_entity(source_loop, source_state, 0, definition, false);
				entity->try_get_component_as<component::Position>(component::component_t::POSITION)->set_position(zero, point);
				entity->try_get_component_as<component::Ownership>(component::component_t::OWNERSHIP)->set_owner(zero, 0);
				source_state->add_game_entity(entity);
				return entity;
			};
			const auto worker = spawn("de2_base.data.game_entity.generic.villager.villager.Villager", {14, 14, 0});
			const auto producer = spawn("de2_base.data.game_entity.generic.town_center.town_center.TownCenter", {23, 15, 0});
			producer->try_get_component_as<component::Build>(component::component_t::BUILD)->set_progress(100);
			const auto foundation = spawn("de2_base.data.game_entity.generic.house.house.House", {15, 15, 0});
			const auto build = foundation->try_get_component_as<component::Build>(component::component_t::BUILD);
			build->set_progress(25);
			build->exact_progress = 25.5;
			build->build_seconds = 6.0;
			build->schedule_gen = 1;
			worker->construction_order = 1;
			worker->building_site = foundation->get_id();
			build->assignments.emplace(worker->get_id(), worker->construction_order);
			build->active_builders.insert(worker->get_id());
			source_loop->create_event("game.construction", source->get_commander(), source_state, time::time_t{1},
			                          {{"entity_id", foundation->get_id()}, {"gen", uint64_t{1}}});
			const auto checkpoint_at = time::time_t::from_double(0.5);
			source_loop->reach_time(checkpoint_at, source_state);
			TESTEQUALS(GameSaveManager::save_to_file(*source, active_save, &save_error), true);
			const auto [loaded, loaded_actor, loaded_option, loaded_duration] = start(Mode::Live);
			loaded->initialize_from_save(active_save, 1);
			TESTEQUALS(loaded->has_ai(), true);
			TESTEQUALS(GameSaveManager::load_from_file(*loaded, active_save, &save_error), true);
			TESTEQUALS(loaded->has_ai(), true);
			const auto loaded_state = loaded->get_game()->get_state();
			const auto loaded_loop = loaded->get_event_loop();
			auto setup_trigger = [](const auto &loop, const auto &state) {
				auto runtime = std::make_shared<::openage::scenario::trigger::TriggerRuntime>(loop, state);
				runtime->register_handlers();
				gamestate::MissionTriggerDefinition definition;
				definition.trigger_id = "checkpoint.delay";
				definition.delay = 3.0;
				const auto trigger = runtime->add_trigger(definition);
				return std::pair{runtime, trigger};
			};
			const auto [original_trigger, original_id] = setup_trigger(source_loop, source_state);
			const auto [restored_trigger, restored_id] = setup_trigger(loaded_loop, loaded_state);
			original_trigger->evaluate_trigger(original_id, checkpoint_at);
			restored_trigger->load_checkpoint(original_trigger->save_checkpoint(), -checkpoint_at);
			TESTEQUALS(restored_trigger->trigger(restored_id)->state() == ::openage::scenario::trigger::TriggerState::WAITING_DELAY, true);
			const auto at = time::time_t{2};
			source_loop->reach_time(at, source_state);
			loaded_loop->reach_time(at - checkpoint_at, loaded_state);
			TESTEQUALS(loaded_state->match_time(at - checkpoint_at).get_raw_value(), source_state->match_time(at).get_raw_value());
			const auto construction = [](const GameState &state) {
				for (const auto &[id, entity] : state.get_game_entities()) {
					const auto build = entity->try_get_component_as<component::Build>(component::component_t::BUILD);
					if (build and build->is_under_construction()) {
						return build->exact_progress;
					}
				}
				return 0.0;
			};
			TESTEQUALS(construction(*source_state) > 25.5, true);
			TESTEQUALS(construction(*loaded_state), construction(*source_state));
			const auto source_jobs = source->get_economy_handler()->checkpoint().jobs;
			const auto loaded_jobs = loaded->get_economy_handler()->checkpoint().jobs;
			TESTEQUALS(source_jobs.size(), 2u);
			TESTEQUALS(loaded_jobs.size(), source_jobs.size());
			TESTEQUALS(loaded_state->get_player(0)->get_resource("de2_base.data.util.resource.types.Food"),
			           source_state->get_player(0)->get_resource("de2_base.data.util.resource.types.Food"));
			TESTEQUALS(restored_trigger->trigger(restored_id)->fire_count(), 0u);
			loaded_loop->reach_time(time::time_t{3}, loaded_state);
			TESTEQUALS(restored_trigger->trigger(restored_id)->fire_count(), 1u);
		}
		{
			const auto seeded_path = recordings.filePath(QStringLiteral("seeded.oareplay")).toStdString();
			const auto seeded_prefix = recordings.filePath(QStringLiteral("seeded-prefix.oareplay")).toStdString();
			const auto [recording, base_actor, training_option, training_duration] = start(Mode::Record, -1, {}, seeded_path);
			recording->initialize_from_save(save_path, 1);
			TESTEQUALS(recording->replay_player(), player_id_t{1});
			const auto checkpoint = recording->get_economy_handler()->checkpoint();
			TESTEQUALS(checkpoint.jobs.size(), 1u);
			const auto restored_actor = checkpoint.jobs.begin()->first;
			recording->submit_player_event("game.economy_action", zero, {
				{"actor", restored_actor}, {"option", training_option}, {"issuer", player_id_t{0}},
			});
			recording->get_event_loop()->create_event(std::make_shared<StopRecording>(*recording, seeded_prefix),
			                                         recording->get_commander(), recording->get_game()->get_state(), zero);
			recording->run();
			recording->export_replay();
			TESTEQUALS(replay::read(seeded_path).initial_snapshot.empty(), false);
			TESTEQUALS(recording->get_economy_handler()->queue_snapshot(restored_actor, zero).size(), 2u);

			const auto [playback, play_actor, play_option, play_duration] = start(Mode::Play, -1, {}, seeded_path);
			playback->run();
			const auto queue = playback->get_economy_handler()->queue_snapshot(restored_actor, zero);
			TESTEQUALS(queue.size(), 2u);
			TESTEQUALS(queue.front().progress > 0.0, true);
		}
		const auto [loaded, loaded_actor, loaded_option, loaded_duration] = start(Mode::Live);
		TESTEQUALS(GameSaveManager::load_for_play(*loaded, save_path, 999, &save_error), false);
		TESTEQUALS(GameSaveManager::load_for_play(*loaded, save_path, 1, &save_error), true);
		TESTEQUALS(loaded->is_playing_replay(), false);
		TESTEQUALS(loaded->replay_player(), player_id_t{1});
		const auto source_state = snapshot->get_game()->get_state();
		const auto loaded_state = loaded->get_game()->get_state();
		// The debug map has no navigation service unless the fixture supplies one.
		for (const auto &state : {source_state, loaded_state}) {
			const auto &map = state->get_map();
			const auto &size = map->get_size();
			const auto occupancy = std::make_shared<scenario::StaticOccupancyGrid>(
				0, 0, static_cast<int>(size[0]), static_cast<int>(size[1]));
			map->set_navigation_service(std::make_shared<scenario::TerrainNavigationGrid>(occupancy, nullptr), {});
		}
		const auto loaded_loop = loaded->get_event_loop();
		const auto loaded_economy = loaded->get_economy_handler();
		const auto saved_jobs = snapshot->get_economy_handler()->queue_snapshot(snapshot_actor, time::time_t{1});
		TESTEQUALS(saved_jobs.size(), 1u);
		const auto rebuilt = loaded_economy->checkpoint().jobs;
		TESTEQUALS(rebuilt.size(), 1u);
		const auto restored_actor = rebuilt.begin()->first;
		const auto restored_jobs = loaded_economy->queue_snapshot(restored_actor, zero);
		TESTEQUALS(restored_jobs.size(), 1u);
		TESTEQUALS(restored_jobs.front().progress, saved_jobs.front().progress);
		const auto remaining = snapshot_duration - time::time_t{1};
		loaded_loop->reach_time(remaining - time::time_t::from_raw_value(1), loaded_state);
		TESTEQUALS(loaded_economy->queue_snapshot(restored_actor, remaining).size(), 1u);
		loaded_loop->reach_time(remaining, loaded_state);
		TESTEQUALS(loaded_economy->queue_snapshot(restored_actor, remaining).empty(), true);
		TESTEQUALS(loaded_state->get_player(0)->is_eliminated(), false);

		// Save on both sides of the completion boundary, including exactly at it.
		const auto source_loop = snapshot->get_event_loop();
		const auto quantum = time::time_t::from_raw_value(1);
		const auto millisecond = time::time_t{1} / 1000;
		const auto incomplete_count = source_state->get_game_entities().size();
		for (const auto offset : {-millisecond, -quantum, zero, quantum, millisecond}) {
			const auto cut = snapshot_duration + offset;
			source_loop->reach_time(cut, source_state);
			const auto expected_count = incomplete_count + (offset >= zero ? 1 : 0);
			TESTEQUALS(source_state->get_game_entities().size(), expected_count);
			TESTEQUALS(GameSaveManager::save_to_file(*snapshot, save_path, &save_error), true);
			const auto load_at = loaded_loop->checkpoint_time();
			TESTEQUALS(GameSaveManager::load_for_play(*loaded, save_path, 1, &save_error), true);
			TESTEQUALS(loaded_state->get_game_entities().size(), expected_count);
			if (offset < zero) {
				const auto due = load_at - offset;
				loaded_loop->reach_time(due - quantum, loaded_state);
				TESTEQUALS(loaded_state->get_game_entities().size(), incomplete_count);
				loaded_loop->reach_time(due, loaded_state);
				TESTEQUALS(loaded_state->get_game_entities().size(), incomplete_count + 1);
			}
			loaded_loop->reach_time(load_at + millisecond + quantum, loaded_state);
			TESTEQUALS(loaded_state->get_game_entities().size(), incomplete_count + 1);
			TESTEQUALS(loaded_economy->checkpoint().jobs.empty(), true);
		}

		loaded_state->add_player(loaded->get_entity_factory()->add_player(loaded_loop, loaded_state, "", 2));
		TESTEQUALS(GameSaveManager::load_for_play(*loaded, save_path, 1, &save_error), false);
		TESTEQUALS(save_error.find("Save player IDs do not match") != std::string::npos, true);
	}

	const auto [branch, branch_actor, branch_option, branch_duration] = start(Mode::Play, 1, replacement);
	TESTEQUALS(branch->has_ai(), false);
	branch->submit_player_event("game.resign", zero, {{"player", player_id_t{0}}});
	branch->run();
	const auto state = branch->get_game()->get_state();
	const auto loop = branch->get_event_loop();
	TESTEQUALS(branch->is_playing_replay(), false);
	TESTEQUALS(branch->has_ai(), true);
	TESTEQUALS(loop->checkpoint_time().get_raw_value(), time::time_t{1}.get_raw_value());
	TESTEQUALS(state->get_player(0)->is_eliminated(), false);
	const auto queue = branch->get_economy_handler()->queue_snapshot(branch_actor, time::time_t{1});
	TESTEQUALS(queue.size(), 1u);
	TESTEQUALS(queue.front().progress > live_queue.front().progress, true);

	branch->submit_player_event("game.economy_action", time::time_t{1}, {
		{"actor", branch_actor}, {"option", branch_option}, {"issuer", player_id_t{0}},
	});
	loop->reach_time(time::time_t{2}, state);
	TESTEQUALS(branch->get_economy_handler()->queue_snapshot(branch_actor, time::time_t{2}).size(), 2u);
	loop->reach_time(branch_duration + time::time_t{1}, state);
	TESTEQUALS(branch->get_economy_handler()->queue_snapshot(branch_actor, branch_duration + time::time_t{1}).size(), 1u);
	TESTEQUALS(state->get_player(0)->is_eliminated(), false);

	const auto combat_time = branch_duration + time::time_t{2};
	const auto unit = branch->get_entity_factory()->add_game_entity(
		loop, state, 0, "de2_base.data.game_entity.generic.villager.villager.Villager", false);
	unit->try_get_component_as<component::Position>(component::component_t::POSITION)->set_position(combat_time, {2, 2, 0});
	unit->try_get_component_as<component::Ownership>(component::component_t::OWNERSHIP)->set_owner(combat_time, 0);
	state->add_game_entity(unit);
	const auto live_component = unit->try_get_component_as<component::Live>(component::component_t::LIVE);
	const auto unit_hp = live_component->get_attribute_max("de2_base.data.util.attribute.types.Health").value();
	state->set_stance(1, 0, DiplomaticStance::Enemy, true);
	for (int i = 0; i < 2; ++i) {
		loop->create_event("game.death", branch->get_commander(), state, combat_time,
		                   {{"target_id", unit->get_id()}, {"killer", player_id_t{1}}});
	}
	loop->reach_time(combat_time, state);
	TESTEQUALS(state->get_player(1)->score_ledger.units_killed, 1);
	TESTEQUALS(state->get_player(0)->score_ledger.units_lost, 1);
	TESTEQUALS(state->get_player(1)->score_ledger.killed_hp, unit_hp);

	const auto [manual, manual_actor, manual_option, manual_duration] = start(Mode::Play, -1, replacement);
	TESTEQUALS(manual->request_replay_takeover(999), false);
	TESTEQUALS(manual->request_replay_takeover(1), true);
	TESTEQUALS(manual->request_replay_takeover(0), false);
	manual->run();
	TESTEQUALS(manual->replay_player(), player_id_t{1});
	TESTEQUALS(manual->is_playing_replay(), false);
	TESTEQUALS(manual->has_ai(), true);
	TESTEQUALS(manual->match_performance().batches, 1);
	TESTEQUALS(manual->get_event_loop()->checkpoint_time().get_raw_value(), zero.get_raw_value());
	TESTEQUALS(manual->get_economy_handler()->queue_snapshot(manual_actor, zero).size(), 1u);
}

} // namespace openage::gamestate::replay::tests
