// Copyright 2026+ the openage authors. See copying.md for legal info.

#include "parity_runner.h"

#include <algorithm>
#include <cmath>
#include <iomanip>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "coord/phys.h"
#include "coord/tile.h"
#include "cvar/cvar.h"
#include "error/error.h"
#include "event/event_loop.h"
#include "gamestate/action_option.h"
#include "gamestate/component/api/build.h"
#include "gamestate/component/api/footprint.h"
#include "gamestate/component/api/gather.h"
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
#include "gamestate/manager.h"
#include "gamestate/map.h"
#include "gamestate/player.h"
#include "gamestate/save_load.h"
#include "gamestate/simulation.h"
#include "gamestate/terrain.h"
#include "gamestate/terrain_factory.h"
#include "scenario/static_occupancy_grid.h"
#include "time/time_loop.h"
#include "util/json_minimal.h"
#include "util/path.h"

namespace openage::gamestate::tests {
namespace {

using component::component_t;

const nyan::fqon_t RES_PREFIX = "de2_base.data.util.resource.types.";
const nyan::fqon_t ATTR_HEALTH = "de2_base.data.util.attribute.types.Health";

std::string json_escape(const std::string &value) {
	std::ostringstream out;
	out << '"';
	for (const unsigned char ch : value) {
		switch (ch) {
		case '"':
			out << "\\\"";
			break;
		case '\\':
			out << "\\\\";
			break;
		case '\n':
			out << "\\n";
			break;
		case '\r':
			out << "\\r";
			break;
		case '\t':
			out << "\\t";
			break;
		default:
			if (ch < 0x20) {
				out << "\\u" << std::hex << std::setw(4) << std::setfill('0') << static_cast<int>(ch) << std::dec;
			}
			else {
				out << static_cast<char>(ch);
			}
		}
	}
	out << '"';
	return out.str();
}

std::string format_number(double value) {
	std::ostringstream out;
	out << std::fixed << std::setprecision(4) << value;
	return out.str();
}

std::string short_resource_name(const nyan::fqon_t &fqon) {
	if (fqon.starts_with(RES_PREFIX)) {
		return fqon.substr(RES_PREFIX.size());
	}
	return fqon;
}

std::vector<std::pair<int, int>> entity_footprint_tiles(const GameEntity &entity) {
	std::vector<std::pair<int, int>> tiles;
	if (not entity.has_footprint()) {
		return tiles;
	}
	const auto bounds = entity.footprint().bounds();
	const int x0 = static_cast<int>(std::floor(bounds.min_x));
	const int x1 = static_cast<int>(std::ceil(bounds.max_x));
	const int y0 = static_cast<int>(std::floor(bounds.min_y));
	const int y1 = static_cast<int>(std::ceil(bounds.max_y));
	for (int tx = x0; tx < x1; ++tx) {
		for (int ty = y0; ty < y1; ++ty) {
			if (bounds.contains(static_cast<double>(tx) + 0.5, static_cast<double>(ty) + 0.5)) {
				tiles.emplace_back(tx, ty);
			}
		}
	}
	return tiles;
}

std::pair<std::shared_ptr<Map>, std::shared_ptr<scenario::StaticOccupancyGrid>>
install_open_grass_map(const std::shared_ptr<GameState> &state, int width, int height) {
	TerrainFactory terrain_factory;
	const nyan::fqon_t grass = "de2_base.data.terrain.grass.grass.Grass";
	std::vector<std::shared_ptr<TerrainChunk>> chunks;
	for (int cy = 0; cy < height; cy += 8) {
		for (int cx = 0; cx < width; cx += 8) {
			const auto cw = static_cast<size_t>(std::min(8, width - cx));
			const auto ch = static_cast<size_t>(std::min(8, height - cy));
			chunks.push_back(terrain_factory.add_chunk_with_tiles(
				state, {cw, ch}, {cx, cy}, {grass}));
		}
	}
	auto terrain = terrain_factory.add_terrain(
		{static_cast<size_t>(width), static_cast<size_t>(height)},
		std::move(chunks));
	auto map = std::make_shared<Map>(state, terrain);
	auto occ = std::make_shared<scenario::StaticOccupancyGrid>(0, 0, width, height);
	state->set_map(map);
	return {map, occ};
}

struct ParitySession {
	std::shared_ptr<GameSimulation> simulation;
	std::shared_ptr<GameState> state;
	std::shared_ptr<openage::event::EventLoop> loop;
	std::shared_ptr<openage::event::EventEntity> commander;
	std::shared_ptr<EntityFactory> factory;
	time::time_t now{time::time_t::zero()};
	time::time_t time_offset{time::time_t::zero()};
	entity_id_t last_site{0};
	std::vector<player_id_t> tracked_players{0};
	std::map<std::string, entity_id_t> case_id_to_entity;
	std::map<entity_id_t, std::string> entity_to_case_id;
	std::map<std::string, std::string> case_id_to_fqon;
	int created_counter{0};

	void bind_case_id(const std::string &case_id, entity_id_t eid, const std::string &fqon) {
		this->case_id_to_entity[case_id] = eid;
		this->entity_to_case_id[eid] = case_id;
		this->case_id_to_fqon[case_id] = fqon;
	}

	std::optional<entity_id_t> resolve_actor(const std::string &token) const {
		if (token == "last_site") {
			if (this->last_site != 0 and this->state->has_game_entity(this->last_site)) {
				return this->last_site;
			}
			return std::nullopt;
		}
		if (const auto it = this->case_id_to_entity.find(token); it != this->case_id_to_entity.end()) {
			if (this->state->has_game_entity(it->second)) {
				return it->second;
			}
			return std::nullopt;
		}
		if (const auto id = this->state->get_entity_id_by_instance(token)) {
			if (this->state->has_game_entity(*id)) {
				return *id;
			}
		}
		return std::nullopt;
	}

	std::string format_player_resources(player_id_t pid) const {
		const auto player = this->state->get_player(pid);
		std::ostringstream out;
		out << "{"
		    << "\"Food\":" << player->get_resource(RES_PREFIX + "Food") << ","
		    << "\"Wood\":" << player->get_resource(RES_PREFIX + "Wood") << ","
		    << "\"Stone\":" << player->get_resource(RES_PREFIX + "Stone") << ","
		    << "\"Gold\":" << player->get_resource(RES_PREFIX + "Gold")
		    << "}";
		return out.str();
	}

	void remap_after_load(time::time_t reloaded_at) {
		// Remap case_ids by matching definition + closest position to pre-save entities,
		// or exact entity_id if preserved by the save loader.
		std::map<std::string, entity_id_t> new_map;
		std::map<entity_id_t, std::string> new_rev;
		std::set<entity_id_t> claimed;

		for (const auto &[case_id, old_eid] : this->case_id_to_entity) {
			if (this->state->has_game_entity(old_eid)) {
				const auto ent = this->state->get_game_entity(old_eid);
				if (ent->definition == this->case_id_to_fqon[case_id]) {
					new_map[case_id] = old_eid;
					new_rev[old_eid] = case_id;
					claimed.insert(old_eid);
				}
			}
		}
		for (const auto &[case_id, fqon] : this->case_id_to_fqon) {
			if (new_map.contains(case_id)) {
				continue;
			}
			for (const auto &[eid, ent] : this->state->get_game_entities()) {
				if (claimed.contains(eid)) {
					continue;
				}
				if (ent->definition == fqon) {
					new_map[case_id] = eid;
					new_rev[eid] = case_id;
					claimed.insert(eid);
					break;
				}
			}
		}
		this->case_id_to_entity = std::move(new_map);
		this->entity_to_case_id = std::move(new_rev);
		this->now = reloaded_at;
	}

	std::string export_checkpoint_json(double logical_at_s, time::time_t sim_at) {
		this->state->update_visibility(sim_at);
		this->state->update_player_economies(sim_at);

		std::ostringstream out;
		out << "{";
		out << "\"at_s\":" << format_number(logical_at_s) << ",";

		// Players
		out << "\"players\":{";
		bool first_player = true;
		for (const auto pid : this->tracked_players) {
			const auto player = this->state->get_player(pid);
			const auto econ = this->state->player_economy(pid);
			if (not first_player) {
				out << ",";
			}
			first_player = false;
			out << json_escape(std::to_string(pid)) << ":{";
			out << "\"resources\":" << this->format_player_resources(pid) << ",";
			out << "\"population\":" << econ.population << ",";
			out << "\"population_capacity\":" << econ.population_capacity << ",";
			std::vector<std::string> techs(player->get_researched().begin(), player->get_researched().end());
			std::ranges::sort(techs);
			out << "\"researched_techs\":[";
			for (size_t i = 0; i < techs.size(); ++i) {
				if (i > 0) {
					out << ",";
				}
				out << json_escape(techs[i]);
			}
			out << "]}";
		}
		out << "},";

		// Entities (deterministic order by case_id)
		out << "\"entities\":{";
		bool first_entity = true;
		for (const auto &[case_id, eid] : this->case_id_to_entity) {
			if (not first_entity) {
				out << ",";
			}
			first_entity = false;
			out << json_escape(case_id) << ":{";
			if (not this->state->has_game_entity(eid)) {
				out << "\"entity_id\":" << eid << ",\"missing\":true,\"dead\":true}";
				continue;
			}
			const auto ent = this->state->get_game_entity(eid);
			const auto owner_comp = ent->try_get_component_as<component::Ownership>(component_t::OWNERSHIP);
			const auto pos_comp = ent->try_get_component_as<component::Position>(component_t::POSITION);
			const auto live_comp = ent->try_get_component_as<component::Live>(component_t::LIVE);
			const auto gather_comp = ent->try_get_component_as<component::Gather>(component_t::GATHER);
			const auto build_comp = ent->try_get_component_as<component::Build>(component_t::BUILD);

			const int64_t owner = owner_comp ? static_cast<int64_t>(owner_comp->get_owners().get(sim_at)) : -1;
			const auto pos = pos_comp ? pos_comp->get_positions().get(sim_at) : coord::phys3{0, 0, 0};
			const int64_t hp = live_comp ? live_comp->get_attribute_value(sim_at, ATTR_HEALTH).value_or(-1) : -1;
			const int64_t max_hp = live_comp ? live_comp->get_attribute_max(ATTR_HEALTH).value_or(-1) : -1;

			out << "\"entity_id\":" << eid << ",";
			out << "\"missing\":false,";
			out << "\"genie_id\":" << ent->genie_id << ",";
			out << "\"definition\":" << json_escape(ent->definition) << ",";
			out << "\"owner\":" << owner << ",";
			out << "\"dead\":" << (ent->is_dead() ? "true" : "false") << ",";
			out << "\"pos\":[" << format_number(pos.ne.to_double()) << "," << format_number(pos.se.to_double()) << "],";
			out << "\"hp\":" << hp << ",";
			out << "\"max_hp\":" << max_hp << ",";

			if (gather_comp) {
				const auto cargo = gather_comp->get_cargo();
				out << "\"carried_resource\":" << (cargo.resource.empty() ? "null" : json_escape(short_resource_name(cargo.resource))) << ",";
				out << "\"carried_amount\":" << cargo.amount << ",";
			}
			else {
				out << "\"carried_resource\":null,\"carried_amount\":null,";
			}

			if (ent->resource_spot) {
				out << "\"resource_remaining\":" << ent->resource_spot->remaining.load() << ",";
			}
			else {
				out << "\"resource_remaining\":null,";
			}

			if (build_comp) {
				out << "\"build_progress\":" << build_comp->get_progress() << ",";
				out << "\"builders_count\":" << build_comp->active_builders.size() << ",";
			}
			else {
				out << "\"build_progress\":null,\"builders_count\":null,";
			}

			const auto tiles = entity_footprint_tiles(*ent);
			out << "\"footprint_tiles\":[";
			for (size_t i = 0; i < tiles.size(); ++i) {
				if (i > 0) {
					out << ",";
				}
				out << "[" << tiles[i].first << "," << tiles[i].second << "]";
			}
			out << "]}";
		}
		out << "}}";
		return out.str();
	}

	std::string execute_command(const util::json::Value &cmd, time::time_t sim_at, double logical_at_s) {
		const int64_t seq = cmd.has("seq") ? cmd.at("seq").as_int() : 0;
		const std::string type = cmd.at("type").as_string();
		const player_id_t player_id = cmd.has("player") ? static_cast<player_id_t>(cmd.at("player").as_int()) : 0;
		const std::string res_before = this->format_player_resources(player_id);

		bool accepted = false;
		std::string reason;
		std::string created_case_id;
		entity_id_t created_entity_id = 0;
		std::vector<std::pair<int, int>> foundation_tiles;

		if (type == "move") {
			const auto actor_id = this->resolve_actor(cmd.at("actor").as_string());
			if (not actor_id) {
				reason = "missing_actor";
			}
			else {
				const coord::phys3 dest{
					coord::phys_t::from_double(cmd.at("x").as_number()),
					coord::phys_t::from_double(cmd.at("y").as_number()),
					0,
				};
				this->loop->create_event("game.send_command", this->commander, this->state, sim_at, {
					{"type", component::command::command_t::MOVE},
					{"entity_ids", std::vector<entity_id_t>{*actor_id}},
					{"target", dest},
					{"issuer", player_id},
				});
				this->loop->reach_time(sim_at, this->state);
				accepted = true;
			}
		}
		else if (type == "stop" or type == "idle") {
			const auto actor_id = this->resolve_actor(cmd.at("actor").as_string());
			if (not actor_id) {
				reason = "missing_actor";
			}
			else {
				this->loop->create_event("game.send_command", this->commander, this->state, sim_at, {
					{"type", component::command::command_t::IDLE},
					{"entity_ids", std::vector<entity_id_t>{*actor_id}},
					{"issuer", player_id},
				});
				this->loop->reach_time(sim_at, this->state);
				accepted = true;
			}
		}
		else if (type == "gather") {
			const auto actor_id = this->resolve_actor(cmd.at("actor").as_string());
			const auto target_id = this->resolve_actor(cmd.at("target").as_string());
			if (not actor_id) {
				reason = "missing_actor";
			}
			else if (not target_id) {
				reason = "missing_target";
			}
			else {
				this->loop->create_event("game.send_command", this->commander, this->state, sim_at, {
					{"type", component::command::command_t::GATHER},
					{"entity_ids", std::vector<entity_id_t>{*actor_id}},
					{"target_id", *target_id},
					{"issuer", player_id},
				});
				this->loop->reach_time(sim_at, this->state);
				accepted = true;
			}
		}
		else if (type == "build") {
			const auto actor_id = this->resolve_actor(cmd.at("actor").as_string());
			if (not actor_id) {
				reason = "missing_actor";
			}
			else {
				const auto actor = this->state->get_game_entity(*actor_id);
				const std::string building_key = cmd.at("building").as_string();
				const std::string suffix = "." + building_key;
				const auto opt = std::ranges::find_if(actor->action_options, [&](const auto &o) {
					return o.kind == ActionKind::Build
					    and (o.subject == building_key or o.subject.ends_with(suffix));
				});
				if (opt == actor->action_options.end()) {
					reason = "missing_build_option";
				}
				else {
					entity_id_t prev_max_id = 0;
					for (const auto &[eid, _] : this->state->get_game_entities()) {
						prev_max_id = std::max(prev_max_id, eid);
					}
					const coord::phys3 pos{
						coord::phys_t::from_double(cmd.at("x").as_number()),
						coord::phys_t::from_double(cmd.at("y").as_number()),
						0,
					};
					this->state->update_visibility(sim_at);
					this->loop->create_event("game.economy_action", this->commander, this->state, sim_at, {
						{"actor", *actor_id},
						{"option", opt->id},
						{"position", pos},
						{"issuer", player_id},
					});
					this->loop->reach_time(sim_at, this->state);
					for (const auto &[eid, ent] : this->state->get_game_entities()) {
						if (eid > prev_max_id and ent->definition == opt->subject) {
							created_entity_id = eid;
							this->last_site = eid;
							foundation_tiles = entity_footprint_tiles(*ent);
							created_case_id = cmd.has("result_case_id")
								? cmd.at("result_case_id").as_string()
								: ("created_" + std::to_string(++this->created_counter));
							this->bind_case_id(created_case_id, eid, ent->definition);
							accepted = true;
							break;
						}
					}
					if (not accepted) {
						reason = "build_rejected";
					}
				}
			}
		}
		else if (type == "build_site") {
			const auto actor_id = this->resolve_actor(cmd.at("actor").as_string());
			const auto site_id = this->resolve_actor(cmd.at("site").as_string());
			if (not actor_id) {
				reason = "missing_actor";
			}
			else if (not site_id) {
				reason = "missing_site";
			}
			else {
				this->loop->create_event("game.economy_action", this->commander, this->state, sim_at, {
					{"actor", *actor_id},
					{"site", *site_id},
					{"issuer", player_id},
				});
				this->loop->reach_time(sim_at, this->state);
				accepted = true;
			}
		}
		else if (type == "research") {
			const auto actor_id = this->resolve_actor(cmd.at("actor").as_string());
			if (not actor_id) {
				reason = "missing_actor";
			}
			else {
				const auto actor = this->state->get_game_entity(*actor_id);
				const std::string tech_key = cmd.at("tech").as_string();
				const std::string suffix = "." + tech_key;
				const auto opt = std::ranges::find_if(actor->action_options, [&](const auto &o) {
					return o.kind == ActionKind::Research
					    and (o.subject == tech_key or o.subject.ends_with(suffix));
				});
				if (opt == actor->action_options.end()) {
					reason = "missing_research_option";
				}
				else {
					const auto player = this->state->get_player(player_id);
					const bool already = player->has_researched(opt->subject);
					this->loop->create_event("game.economy_action", this->commander, this->state, sim_at, {
						{"actor", *actor_id},
						{"option", opt->id},
						{"issuer", player_id},
					});
					this->loop->reach_time(sim_at, this->state);
					const std::string res_now = this->format_player_resources(player_id);
					const bool cost_empty = opt->cost.empty();
					if (not already and (res_now != res_before or cost_empty or player->has_researched(opt->subject))) {
						accepted = true;
					}
					else {
						reason = "research_rejected";
					}
				}
			}
		}
		else if (type == "train") {
			const auto actor_id = this->resolve_actor(cmd.at("actor").as_string());
			if (not actor_id) {
				reason = "missing_actor";
			}
			else {
				const auto actor = this->state->get_game_entity(*actor_id);
				const std::string unit_key = cmd.at("unit").as_string();
				const std::string suffix = "." + unit_key;
				const auto opt = std::ranges::find_if(actor->action_options, [&](const auto &o) {
					return o.kind == ActionKind::Train
					    and (o.subject == unit_key or o.subject.ends_with(suffix));
				});
				if (opt == actor->action_options.end()) {
					reason = "missing_train_option";
				}
				else {
					this->loop->create_event("game.economy_action", this->commander, this->state, sim_at, {
						{"actor", *actor_id},
						{"option", opt->id},
						{"issuer", player_id},
					});
					this->loop->reach_time(sim_at, this->state);
					const std::string res_now = this->format_player_resources(player_id);
					if (res_now != res_before or opt->cost.empty()) {
						accepted = true;
					}
					else {
						reason = "train_rejected";
					}
				}
			}
		}
		else if (type == "add_resource") {
			const auto fqon = RES_PREFIX + cmd.at("resource").as_string();
			this->state->get_player(player_id)->add_resource(fqon, cmd.at("amount").as_int());
			accepted = true;
		}
		else {
			throw Error{MSG(err) << "Unsupported parity command type: " << type};
		}

		const std::string res_after = this->format_player_resources(player_id);
		std::ostringstream out;
		out << "{";
		out << "\"seq\":" << seq << ",";
		out << "\"at_s\":" << format_number(logical_at_s) << ",";
		out << "\"player\":" << player_id << ",";
		out << "\"type\":" << json_escape(type) << ",";
		out << "\"accepted\":" << (accepted ? "true" : "false") << ",";
		out << "\"reason\":" << (reason.empty() ? "null" : json_escape(reason)) << ",";
		out << "\"created_case_id\":" << (created_case_id.empty() ? "null" : json_escape(created_case_id)) << ",";
		out << "\"created_entity_id\":" << (created_entity_id == 0 ? "null" : std::to_string(created_entity_id)) << ",";
		out << "\"foundation_tiles\":[";
		for (size_t i = 0; i < foundation_tiles.size(); ++i) {
			if (i > 0) {
				out << ",";
			}
			out << "[" << foundation_tiles[i].first << "," << foundation_tiles[i].second << "]";
		}
		out << "],";
		out << "\"resources_before\":" << res_before << ",";
		out << "\"resources_after\":" << res_after;
		out << "}";
		return out.str();
	}
};

std::mutex g_sessions_mutex;
uint64_t g_next_session_id = 1;
std::unordered_map<uint64_t, std::unique_ptr<ParitySession>> g_sessions;

std::unique_ptr<ParitySession> build_session(const util::Path &path, const util::json::Value &config) {
	auto session = std::make_unique<ParitySession>();
	const std::string player_setup_fqon = config.has("player_setup_fqon")
		? config.at("player_setup_fqon").as_string()
		: "ww_mvp.campaign.william_wallace.mission_01.PlayerSetup";
	const std::string scenario_fqon = config.has("scenario_fqon")
		? config.at("scenario_fqon").as_string()
		: "ww_mvp.campaign.william_wallace.mission_01.Mission";
	std::vector<std::string> modpacks{"de2_base", "ww_mvp"};
	if (config.has("modpacks")) {
		modpacks.clear();
		for (const auto &mp : config.at("modpacks").as_array()) {
			modpacks.push_back(mp.as_string());
		}
	}

	session->simulation = std::make_shared<GameSimulation>(
		path,
		std::make_shared<cvar::CVarManager>(path),
		std::make_shared<time::TimeLoop>(),
		player_setup_fqon,
		scenario_fqon);
	session->simulation->set_modpacks(modpacks);
	session->simulation->initialize();

	session->state = session->simulation->get_game()->get_state();
	session->loop = session->simulation->get_event_loop();
	session->commander = session->simulation->get_commander();
	session->factory = session->simulation->get_entity_factory();

	if (config.has("tracked_players")) {
		session->tracked_players.clear();
		for (const auto &p : config.at("tracked_players").as_array()) {
			session->tracked_players.push_back(static_cast<player_id_t>(p.as_int()));
		}
	}

	if (config.has("sandbox_map")) {
		const auto &map_cfg = config.at("sandbox_map");
		const int width = static_cast<int>(map_cfg.at("width").as_int());
		const int height = static_cast<int>(map_cfg.at("height").as_int());
		auto [map, occ] = install_open_grass_map(session->state, width, height);

		// Remove default scenario entities so the sandbox contains only declared entities.
		std::vector<entity_id_t> existing_ids;
		for (const auto &[eid, _] : session->state->get_game_entities()) {
			existing_ids.push_back(eid);
		}
		for (const auto eid : existing_ids) {
			session->state->remove_game_entity(eid);
		}

		if (config.has("initial_resources")) {
			for (const auto &entry : config.at("initial_resources").as_array()) {
				const auto pid = static_cast<player_id_t>(entry.at("player").as_int());
				const auto player = session->state->get_player(pid);
				for (const auto *name : {"Food", "Wood", "Stone", "Gold"}) {
					if (entry.has(name)) {
						player->set_resource(RES_PREFIX + name, entry.at(name).as_int());
					}
				}
			}
		}

		std::map<entity_id_t, component::FootprintBounds> static_obs;
		if (config.has("entities")) {
			for (const auto &ent_cfg : config.at("entities").as_array()) {
				const std::string case_id = ent_cfg.at("case_id").as_string();
				const std::string fqon = ent_cfg.at("fqon").as_string();
				const auto owner = static_cast<player_id_t>(ent_cfg.has("owner") ? ent_cfg.at("owner").as_int() : 0);
				const coord::phys3 pos{
					coord::phys_t::from_double(ent_cfg.at("x").as_number()),
					coord::phys_t::from_double(ent_cfg.at("y").as_number()),
					0,
				};
				auto ent = session->factory->add_game_entity(session->loop, session->state, owner, fqon);
				ent->try_get_component_as<component::Position>(component_t::POSITION)->set_position(time::time_t::zero(), pos);
				ent->try_get_component_as<component::Ownership>(component_t::OWNERSHIP)->set_owner(time::time_t::zero(), owner);
				if (ent_cfg.has("felled") and ent_cfg.at("felled").as_bool() and ent->resource_spot) {
					ent->resource_spot->felled = true;
				}
				if (ent_cfg.has("resource_remaining") and ent->resource_spot) {
					ent->resource_spot->remaining = ent_cfg.at("resource_remaining").as_int();
				}
				if (ent_cfg.has("build_progress")) {
					if (auto build = ent->try_get_component_as<component::Build>(component_t::BUILD)) {
						build->set_progress(static_cast<int>(ent_cfg.at("build_progress").as_int()));
					}
				}
				session->state->add_game_entity(ent);
				session->bind_case_id(case_id, ent->get_id(), fqon);

				const bool is_static = ent_cfg.has("static")
					? ent_cfg.at("static").as_bool()
					: (not ent->has_component(component_t::MOVE));
				if (is_static and ent->has_footprint()) {
					auto fp = ent->footprint();
					fp.set_is_static(true);
					fp.set_center(pos.ne.to_double(), pos.se.to_double());
					ent->set_footprint(fp);
					occ->occupy(ent->get_id(), fp.bounds(), true);
					static_obs.emplace(ent->get_id(), fp.bounds());
				}
			}
		}
		map->set_terrain_navigation(occ, static_obs);
		session->state->update_visibility(time::time_t::zero());
		session->state->update_player_economies(time::time_t::zero());
	}
	else {
		for (const auto &[eid, entity] : session->state->get_game_entities()) {
			if (entity->has_component(component_t::MOVE)) {
				entity->get_manager()->run_activity_system(time::time_t::zero());
			}
		}
		if (config.has("track_instances")) {
			for (const auto &inst : config.at("track_instances").as_array()) {
				const std::string name = inst.as_string();
				if (const auto eid = session->state->get_entity_id_by_instance(name)) {
					const auto ent = session->state->get_game_entity(*eid);
					session->bind_case_id(name, *eid, ent->definition);
				}
			}
		}
	}

	return session;
}

} // namespace

uint64_t parity_session_create(const util::Path &path,
                               const std::string &scenario_json,
                               std::string &initial_observation_json) {
	const auto config = util::json::parse(scenario_json);
	auto session = build_session(path, config);
	initial_observation_json = session->export_checkpoint_json(0.0, time::time_t::zero());

	std::lock_guard lock{g_sessions_mutex};
	const uint64_t handle = g_next_session_id++;
	g_sessions.emplace(handle, std::move(session));
	return handle;
}

std::string parity_session_step(uint64_t handle, const std::string &step_json) {
	ParitySession *session = nullptr;
	{
		std::lock_guard lock{g_sessions_mutex};
		const auto it = g_sessions.find(handle);
		if (it == g_sessions.end()) {
			throw Error{MSG(err) << "Unknown parity session handle: " << handle};
		}
		session = it->second.get();
	}

	const auto req = util::json::parse(step_json);
	const double dt = req.has("dt") ? req.at("dt").as_number() : 0.0;
	const double current_logical = (session->now - session->time_offset).to_double();
	const double target_logical = req.has("target_time_s")
		? req.at("target_time_s").as_number()
		: (current_logical + dt);

	std::vector<std::string> cmd_results;
	if (req.has("commands")) {
		for (const auto &cmd : req.at("commands").as_array()) {
			const double cmd_logical = cmd.has("at_s") ? cmd.at("at_s").as_number() : current_logical;
			const auto cmd_sim = session->time_offset + time::time_t::from_double(cmd_logical);
			if (cmd_sim > session->now) {
				session->loop->reach_time(cmd_sim, session->state);
				session->now = cmd_sim;
			}
			cmd_results.push_back(session->execute_command(cmd, session->now, cmd_logical));
		}
	}

	const auto target_sim = session->time_offset + time::time_t::from_double(target_logical);
	if (target_sim > session->now) {
		session->loop->reach_time(target_sim, session->state);
		session->now = target_sim;
	}

	const std::string ckpt = session->export_checkpoint_json(target_logical, session->now);
	std::ostringstream out;
	out << "{\"command_results\":[";
	for (size_t i = 0; i < cmd_results.size(); ++i) {
		if (i > 0) {
			out << ",";
		}
		out << cmd_results[i];
	}
	out << "],\"checkpoint\":" << ckpt << "}";
	return out.str();
}

std::string parity_session_save(uint64_t handle) {
	ParitySession *session = nullptr;
	{
		std::lock_guard lock{g_sessions_mutex};
		const auto it = g_sessions.find(handle);
		if (it == g_sessions.end()) {
			throw Error{MSG(err) << "Unknown parity session handle: " << handle};
		}
		session = it->second.get();
	}
	session->state->update_visibility(session->now);
	return GameSaveManager::serialize(*session->simulation);
}

std::string parity_session_load(uint64_t handle, const std::string &snapshot_bytes) {
	ParitySession *session = nullptr;
	{
		std::lock_guard lock{g_sessions_mutex};
		const auto it = g_sessions.find(handle);
		if (it == g_sessions.end()) {
			throw Error{MSG(err) << "Unknown parity session handle: " << handle};
		}
		session = it->second.get();
	}
	std::string error;
	if (not GameSaveManager::deserialize(*session->simulation, snapshot_bytes, &error)) {
		throw Error{MSG(err) << "Failed to deserialize parity save: " << error};
	}
	const auto reloaded_at = session->loop->checkpoint_time();
	session->remap_after_load(reloaded_at);
	const double logical_at_s = (session->now - session->time_offset).to_double();
	return session->export_checkpoint_json(logical_at_s, session->now);
}

void parity_session_destroy(uint64_t handle) {
	std::lock_guard lock{g_sessions_mutex};
	g_sessions.erase(handle);
}

std::string run_parity_trace(const util::Path &path, const std::string &request_json) {
	const auto req = util::json::parse(request_json);
	auto session = build_session(path, req.at("scenario"));

	std::vector<util::json::Value> commands;
	if (req.has("commands")) {
		for (const auto &cmd : req.at("commands").as_array()) {
			commands.push_back(cmd);
		}
	}
	std::ranges::stable_sort(commands, [](const auto &a, const auto &b) {
		const double ta = a.at("at_s").as_number();
		const double tb = b.at("at_s").as_number();
		if (ta != tb) {
			return ta < tb;
		}
		const int64_t sa = a.has("seq") ? a.at("seq").as_int() : 0;
		const int64_t sb = b.has("seq") ? b.at("seq").as_int() : 0;
		return sa < sb;
	});

	std::vector<double> checkpoint_times;
	if (req.has("checkpoint_times")) {
		for (const auto &t : req.at("checkpoint_times").as_array()) {
			checkpoint_times.push_back(t.as_number());
		}
	}
	std::ranges::sort(checkpoint_times);

	const bool do_save_reload = req.has("save_reload_at_s");
	const double save_reload_at_s = do_save_reload ? req.at("save_reload_at_s").as_number() : -1.0;

	std::string saved_snapshot;
	time::time_t saved_sim_time{time::time_t::zero()};
	bool saved_taken = false;

	std::vector<std::string> command_results;
	std::vector<std::string> checkpoints;

	// Build unified timeline of (time_s, kind: 0=cmd, 1=save, 2=checkpoint, index)
	struct ActionPoint {
		double t;
		int kind;
		size_t idx;
	};
	std::vector<ActionPoint> timeline;
	for (size_t i = 0; i < commands.size(); ++i) {
		timeline.push_back({commands[i].at("at_s").as_number(), 0, i});
	}
	if (do_save_reload) {
		timeline.push_back({save_reload_at_s, 1, 0});
	}
	for (size_t i = 0; i < checkpoint_times.size(); ++i) {
		timeline.push_back({checkpoint_times[i], 2, i});
	}
	std::ranges::stable_sort(timeline, [](const ActionPoint &a, const ActionPoint &b) {
		if (a.t != b.t) {
			return a.t < b.t;
		}
		return a.kind < b.kind;
	});

	for (const auto &pt : timeline) {
		const auto target_sim = time::time_t::from_double(pt.t);
		if (target_sim > session->now) {
			session->loop->reach_time(target_sim, session->state);
			session->now = target_sim;
		}
		if (pt.kind == 0) {
			command_results.push_back(session->execute_command(commands[pt.idx], session->now, pt.t));
		}
		else if (pt.kind == 1 and not saved_taken) {
			session->state->update_visibility(session->now);
			saved_sim_time = session->loop->checkpoint_time();
			saved_snapshot = GameSaveManager::serialize(*session->simulation);
			saved_taken = true;
		}
		else if (pt.kind == 2) {
			checkpoints.push_back(session->export_checkpoint_json(pt.t, session->now));
		}
	}

	std::vector<std::string> reloaded_checkpoints;
	std::vector<std::string> reloaded_command_results;
	if (do_save_reload and saved_taken) {
		std::string error;
		if (not GameSaveManager::deserialize(*session->simulation, saved_snapshot, &error)) {
			throw Error{MSG(err) << "Failed to deserialize parity save: " << error};
		}
		const auto reloaded_base = session->loop->checkpoint_time();
		session->remap_after_load(reloaded_base);
		// Shift simulation clock relative to the save checkpoint so suffix offsets match exactly.
		const auto offset_shift = reloaded_base - saved_sim_time;
		session->time_offset = offset_shift;

		for (const auto &pt : timeline) {
			if (pt.t < save_reload_at_s) {
				continue;
			}
			if (pt.t == save_reload_at_s and pt.kind <= 1) {
				continue;
			}
			const auto target_sim = reloaded_base + (time::time_t::from_double(pt.t) - saved_sim_time);
			if (target_sim > session->now) {
				session->loop->reach_time(target_sim, session->state);
				session->now = target_sim;
			}
			if (pt.kind == 0) {
				reloaded_command_results.push_back(session->execute_command(commands[pt.idx], session->now, pt.t));
			}
			else if (pt.kind == 2) {
				reloaded_checkpoints.push_back(session->export_checkpoint_json(pt.t, session->now));
			}
		}
	}

	std::ostringstream out;
	out << "{\"engine\":\"openage\",\"command_results\":[";
	for (size_t i = 0; i < command_results.size(); ++i) {
		if (i > 0) {
			out << ",";
		}
		out << command_results[i];
	}
	out << "],\"checkpoints\":[";
	for (size_t i = 0; i < checkpoints.size(); ++i) {
		if (i > 0) {
			out << ",";
		}
		out << checkpoints[i];
	}
	out << "]";
	if (do_save_reload) {
		out << ",\"save_reload_at_s\":" << format_number(save_reload_at_s);
		out << ",\"reloaded_command_results\":[";
		for (size_t i = 0; i < reloaded_command_results.size(); ++i) {
			if (i > 0) {
				out << ",";
			}
			out << reloaded_command_results[i];
		}
		out << "],\"reloaded_checkpoints\":[";
		for (size_t i = 0; i < reloaded_checkpoints.size(); ++i) {
			if (i > 0) {
				out << ",";
			}
			out << reloaded_checkpoints[i];
		}
		out << "]";
	}
	out << "}";
	return out.str();
}

} // namespace openage::gamestate::tests
