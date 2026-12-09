// Copyright 2026+ the openage authors. See copying.md for legal info.

module;

#include <algorithm>
#include <array>
#include <cstdint>
#include <deque>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "coord/tile.h"
#include "error/error.h"
#include "gamestate/component/internal/ownership.h"
#include "gamestate/component/internal/position.h"
#include "gamestate/component/types.h"
#include "gamestate/game_entity.h"
#include "gamestate/game_state.h"
#include "gamestate/player.h"
#include "gamestate/types.h"
#include "gamestate/visibility.h"
#include "testing/testing.h"
#include "util/json_minimal.h"

export module openage.gamestate.ai.types;

import nyan;

export namespace openage::gamestate::ai {

enum class StrategyKind {
	Baseline,
	HdReference,
	Hd35,
	Hd36,
};

bool is_historical_hd(StrategyKind kind) {
	return kind == StrategyKind::Hd35 or kind == StrategyKind::Hd36;
}

std::string_view strategy_name(StrategyKind kind) {
	switch (kind) {
	case StrategyKind::Baseline:
		return "baseline";
	case StrategyKind::HdReference:
		return "hd_reference";
	case StrategyKind::Hd35:
		return "hd_3_5_ai";
	case StrategyKind::Hd36:
		return "hd_3_6_ai";
	}
	throw Error{MSG(err) << "Unknown AI strategy"};
}

StrategyKind parse_strategy(std::string_view name) {
	for (const auto kind : {StrategyKind::Baseline, StrategyKind::HdReference, StrategyKind::Hd35, StrategyKind::Hd36}) {
		if (name == strategy_name(kind)) {
			return kind;
		}
	}
	throw Error{MSG(err) << "Unknown AI strategy: " << name};
}

enum class Difficulty {
	Easiest,
	Easy,
	Moderate,
	Hard,
	Hardest,
	Extreme,
};

/** Resolved deterministic computer-player profile; limits apply across all modules. */
struct Profile {
	player_id_t player = 1;
	StrategyKind strategy = StrategyKind::Baseline;
	Difficulty difficulty = Difficulty::Moderate;
	int64_t actions_per_minute = 48;
	int64_t actions_per_second = 2;
	int64_t reaction_ms = 1000;
	uint64_t seed = 1;
	bool economy = true;
	bool trade = false;
	bool tribute = false;
	bool resign = false;
	bool construction = true;
	bool military_buildings = false;
	bool economy_buildings = false;
	bool research = true;
	bool scouting = true;
	bool defense = true;
	bool attacks = false;
	bool retreat = true;
	bool dodge_projectiles = false;
	int64_t workers = 20;
	int64_t army = 12;
	int64_t max_orders = 10000;
	std::set<entity_id_t> protected_units;

	template <typename Archive>
	void checkpoint(Archive &ar) {
		ar(this->player, this->strategy, this->difficulty, this->actions_per_minute,
		   this->actions_per_second, this->reaction_ms, this->seed, this->economy, this->trade,
		   this->tribute, this->resign, this->construction, this->military_buildings,
		   this->economy_buildings, this->research, this->scouting, this->defense, this->attacks,
		   this->retreat, this->dodge_projectiles, this->workers, this->army, this->max_orders,
		   this->protected_units);
	}
};

int64_t parse_int(const util::json::Value &value, const char *key, int64_t fallback) {
	if (value.has(key) and not value.at(key).is_int()) {
		throw Error{MSG(err) << "AI integer required: " << key};
	}
	return value.has(key) ? value.at(key).as_int() : fallback;
}

bool parse_flag(const util::json::Value &value, const char *key, bool fallback) {
	if (value.has(key) and not value.at(key).is_bool()) {
		throw Error{MSG(err) << "AI boolean required: " << key};
	}
	return value.has(key) ? value.at(key).as_bool() : fallback;
}

Profile parse_profile(const util::json::Value &value) {
	if (not value.is_object()) {
		throw Error{MSG(err) << "AI player profile must be an object"};
	}
	const std::set<std::string> fields{
		"player", "strategy", "difficulty", "seed", "enabled", "actions_per_minute",
		"actions_per_second", "protected_instances", "reaction_ms", "economy",
		"construction", "military_buildings", "economy_buildings", "research",
		"scouting", "defense", "attacks", "retreat", "workers", "army", "max_orders",
		"mission", "trade", "tribute", "resign",
	};
	for (const auto &[key, item] : value.as_object()) {
		(void)item;
		if (not fields.contains(key)) {
			throw Error{MSG(err) << "Unsupported AI profile field: " << key};
		}
	}
	if (value.has("mission") and not value.at("mission").is_object()) {
		throw Error{MSG(err) << "AI mission field must be an object"};
	}
	Profile result;
	if (value.has("strategy")) {
		if (not value.at("strategy").is_string()) {
			throw Error{MSG(err) << "AI strategy must be a string"};
		}
		result.strategy = parse_strategy(value.at("strategy").as_string());
	}
	const std::string difficulty = value.has("difficulty") ? value.at("difficulty").as_string() : "moderate";
	struct Preset {
		Difficulty level;
		int64_t apm;
		int64_t aps;
		int64_t reaction_ms;
	};
	const std::map<std::string, Preset> presets{
		{"easiest", {Difficulty::Easiest, 12, 1, 2500}},
		{"easy", {Difficulty::Easy, 24, 1, 1800}},
		{"moderate", {Difficulty::Moderate, 48, 2, 1200}},
		{"hard", {Difficulty::Hard, 72, 2, 800}},
		{"hardest", {Difficulty::Hardest, 108, 3, 600}},
		{"extreme", {Difficulty::Extreme, 144, 3, 400}},
	};
	const auto found = presets.find(difficulty);
	if (found == presets.end()) {
		throw Error{MSG(err) << "Unknown AI difficulty: " << difficulty};
	}
	result.difficulty = found->second.level;
	result.actions_per_minute = parse_int(value, "actions_per_minute", found->second.apm);
	result.actions_per_second = parse_int(value, "actions_per_second", found->second.aps);
	result.reaction_ms = parse_int(value, "reaction_ms", found->second.reaction_ms);
	const auto player = parse_int(value, "player", 1);
	const auto seed = parse_int(value, "seed", 1);
	if (player < 0 or seed < 0 or result.actions_per_minute < 1 or result.actions_per_minute > 600
	    or result.actions_per_second < 1 or result.actions_per_second > 9 or result.reaction_ms < 100
	    or result.reaction_ms > 60000) {
		throw Error{MSG(err) << "Invalid AI player, seed or action limits"};
	}
	result.player = player;
	result.seed = seed;
	const bool historical = is_historical_hd(result.strategy);
	const bool strategic_commerce = historical or result.strategy == StrategyKind::HdReference;
	result.trade = parse_flag(value, "trade", strategic_commerce);
	result.tribute = parse_flag(value, "tribute", strategic_commerce);
	result.resign = parse_flag(value, "resign", strategic_commerce);
	const auto tier = std::min<int64_t>(static_cast<int64_t>(result.difficulty), 4);
	result.economy = parse_flag(value, "economy", true);
	result.construction = parse_flag(value, "construction", true);
	result.military_buildings = parse_flag(value, "military_buildings", historical);
	result.economy_buildings = parse_flag(value, "economy_buildings", historical);
	result.research = parse_flag(value, "research", true);
	result.scouting = parse_flag(value, "scouting", true);
	result.defense = parse_flag(value, "defense", true);
	result.attacks = parse_flag(value, "attacks", historical);
	result.retreat = parse_flag(value, "retreat", true);
	result.dodge_projectiles = parse_flag(value, "dodge_projectiles", result.difficulty >= Difficulty::Hard);
	const auto workers = result.strategy == StrategyKind::Hd36 ? 45 + tier * 15 : 35 + tier * 10;
	const auto army = result.strategy == StrategyKind::Hd36 ? 24 + tier * 12 : 16 + tier * 8;
	result.workers = parse_int(value, "workers", historical ? workers : 20);
	result.army = parse_int(value, "army", historical ? army : 12);
	result.max_orders = parse_int(value, "max_orders", 10000);
	if (result.workers < 0 or result.army < 0 or result.max_orders < 1 or result.max_orders > 100000) {
		throw Error{MSG(err) << "Invalid AI population targets or trace bound"};
	}
	return result;
}

/** Sliding windows and spacing prevent both sustained overload and saved-token bursts. */
class ActionBudget {
public:
	ActionBudget(int64_t per_minute, int64_t per_second) :
		minute{per_minute}, second{per_second} {
		if (per_minute < 1 or per_second < 1) {
			throw Error{MSG(err) << "AI action budgets must be positive"};
		}
	}

	bool consume(int64_t now) {
		while (not this->orders.empty() and this->orders.front() <= now - 60000) {
			this->orders.pop_front();
		}
		const auto recent = std::ranges::count_if(this->orders, [&](auto at) { return at > now - 1000; });
		if (this->orders.size() >= static_cast<size_t>(this->minute) or recent >= this->second
		    or (not this->orders.empty() and now - this->orders.back() < this->min_spacing_ms())) {
			return false;
		}
		this->orders.push_back(now);
		return true;
	}

	int64_t next_available_ms(int64_t now) const {
		int64_t ready = now;
		if (this->orders.empty()) {
			return ready;
		}
		const int64_t min_step = this->min_spacing_ms();
		for (int pass = 0; pass < 3; ++pass) {
			int64_t next = std::max(ready, this->orders.back() + min_step);
			const auto sec_idx = static_cast<size_t>(this->second);
			if (this->orders.size() >= sec_idx) {
				const auto threshold = this->orders[this->orders.size() - sec_idx] + 1000;
				if (threshold > next) {
					next = threshold;
				}
			}
			const auto min_idx = static_cast<size_t>(this->minute);
			if (this->orders.size() >= min_idx) {
				const auto threshold = this->orders[this->orders.size() - min_idx] + 60000;
				if (threshold > next) {
					next = threshold;
				}
			}
			if (next == ready) {
				break;
			}
			ready = next;
		}
		return ready;
	}

	bool verify_invariants(int64_t now) const {
		if (this->minute < 1 or this->second < 1) {
			return false;
		}
		size_t active_minute = 0;
		int64_t active_second = 0;
		const int64_t min_step = this->min_spacing_ms();
		std::optional<int64_t> prev;
		for (const auto at : this->orders) {
			if (at > now) {
				return false;
			}
			if (prev) {
				if (at < *prev or at - *prev < min_step) {
					return false;
				}
			}
			prev = at;
			if (at > now - 60000) {
				++active_minute;
			}
			if (at > now - 1000) {
				++active_second;
			}
		}
		return active_minute <= static_cast<size_t>(this->minute) and active_second <= this->second;
	}

	template <typename Archive>
	void checkpoint(Archive &ar) {
		ar(this->orders);
		if constexpr (Archive::reading) {
			ENSURE(this->orders.size() <= static_cast<size_t>(this->minute) and std::ranges::is_sorted(this->orders),
			       "Invalid saved AI action budget");
			for (auto &order : this->orders) {
				ar.rebase_milliseconds(order);
			}
		}
	}

private:
	int64_t min_spacing_ms() const {
		return (60000 + this->minute - 1) / this->minute;
	}

	int64_t minute;
	int64_t second;
	std::deque<int64_t> orders;
};

struct Order {
	std::string kind;
	entity_id_t actor = 0;
	std::vector<entity_id_t> actors{};
	entity_id_t target = 0;
	nyan::fqon_t option{};
	coord::phys3 destination{0, 0, 0};
	player_id_t recipient = 0;
	int64_t amount = 0;

	template <typename Archive>
	void checkpoint(Archive &ar) {
		ar(this->kind, this->actor, this->actors, this->target, this->option, this->destination,
		   this->recipient, this->amount);
	}

	bool is_player_order() const {
		return this->kind == "TRIBUTE" or this->kind == "RESIGN"
		    or this->kind == "MARKET_BUY" or this->kind == "MARKET_SELL";
	}

	std::vector<entity_id_t> all_actors() const {
		if (this->is_player_order()) {
			return {};
		}
		if (not this->actors.empty()) {
			return this->actors;
		}
		return {this->actor};
	}
};

enum class DispatchReason : size_t {
	Accepted = 0,
	RejectBudget,
	RejectStaleEntity,
	RejectNotOwned,
	RejectProtected,
	RejectFogHidden,
	RejectActionDisallowed,
	RejectNoResources,
	RejectPopCapped,
	RejectPrereq,
	RejectSiteBlocked,
	RejectUnreachable,
	RejectQueueFull,
	RejectAlreadyResearched,
	RejectSilent,
	Count,
};

std::string_view dispatch_reason_name(DispatchReason reason) {
	switch (reason) {
	case DispatchReason::Accepted:
		return "accepted";
	case DispatchReason::RejectBudget:
		return "reject_budget";
	case DispatchReason::RejectStaleEntity:
		return "reject_stale_entity";
	case DispatchReason::RejectNotOwned:
		return "reject_not_owned";
	case DispatchReason::RejectProtected:
		return "reject_protected";
	case DispatchReason::RejectFogHidden:
		return "reject_fog_hidden";
	case DispatchReason::RejectActionDisallowed:
		return "reject_action_disallowed";
	case DispatchReason::RejectNoResources:
		return "reject_no_resources";
	case DispatchReason::RejectPopCapped:
		return "reject_pop_capped";
	case DispatchReason::RejectPrereq:
		return "reject_prereq";
	case DispatchReason::RejectSiteBlocked:
		return "reject_site_blocked";
	case DispatchReason::RejectUnreachable:
		return "reject_unreachable";
	case DispatchReason::RejectQueueFull:
		return "reject_queue_full";
	case DispatchReason::RejectAlreadyResearched:
		return "reject_already_researched";
	case DispatchReason::RejectSilent:
		return "reject_silent";
	case DispatchReason::Count:
		break;
	}
	return "unknown";
}

DispatchReason classify_feedback_error(std::string_view message) {
	if (message.find("already researched") != std::string_view::npos) {
		return DispatchReason::RejectAlreadyResearched;
	}
	if (message.find("Prerequisites") != std::string_view::npos) {
		return DispatchReason::RejectPrereq;
	}
	if (message.find("Not enough resources") != std::string_view::npos) {
		return DispatchReason::RejectNoResources;
	}
	if (message.find("Population capacity") != std::string_view::npos) {
		return DispatchReason::RejectPopCapped;
	}
	if (message.find("queue is full") != std::string_view::npos) {
		return DispatchReason::RejectQueueFull;
	}
	if (message.find("cannot reach") != std::string_view::npos) {
		return DispatchReason::RejectUnreachable;
	}
	if (message.find("Cannot build") != std::string_view::npos
	    or message.find("construction is unavailable") != std::string_view::npos) {
		return DispatchReason::RejectSiteBlocked;
	}
	return DispatchReason::RejectSilent;
}

struct DispatchOutcome {
	bool accepted = false;
	DispatchReason reason = DispatchReason::Accepted;
	std::string detail;
};

player_id_t owner_of(GameEntity &entity, time::time_t at) {
	const auto ownership = entity.try_get_component_as<component::Ownership>(component::component_t::OWNERSHIP);
	return ownership ? ownership->get_owners().get(at) : UINT64_MAX;
}

coord::phys3 position_of(GameEntity &entity, time::time_t at) {
	const auto pos = entity.try_get_component_as<component::Position>(component::component_t::POSITION);
	ENSURE(pos != nullptr, "AI queried position of entity without Position component.");
	return pos->get_positions().get(at);
}

int64_t manhattan_distance(const coord::phys3 &a, const coord::phys3 &b) {
	return std::abs((a.ne - b.ne).get_raw_value()) + std::abs((a.se - b.se).get_raw_value());
}

/** Deterministic flat grid index using 8-tile cells to keep local spatial queries O(1) expected. */
class SpatialGrid {
public:
	static constexpr int64_t CELL_TILES = 8;

	struct Entry {
		entity_id_t id;
		coord::phys3 pos;
	};

	void reset(size_t map_width, size_t map_height) {
		this->cols = std::max<size_t>(1, (map_width + CELL_TILES - 1) / CELL_TILES);
		this->rows = std::max<size_t>(1, (map_height + CELL_TILES - 1) / CELL_TILES);
		const size_t total = this->cols * this->rows;
		if (this->buckets.size() != total) {
			this->buckets.resize(total);
		}
		for (auto &bucket : this->buckets) {
			bucket.clear();
		}
	}

	void insert(entity_id_t id, const coord::phys3 &pos) {
		if (this->buckets.empty()) {
			return;
		}
		const auto cx = this->cell_coord_raw(pos.ne.get_raw_value(), this->cols);
		const auto cy = this->cell_coord_raw(pos.se.get_raw_value(), this->rows);
		this->buckets[cy * this->cols + cx].push_back(Entry{id, pos});
	}

	bool any_within_manhattan(const coord::phys3 &pos, int64_t raw_dist, bool strict = true) const {
		if (this->buckets.empty() or raw_dist < 0 or (strict and raw_dist == 0)) {
			return false;
		}
		const auto [min_cx, max_cx, min_cy, max_cy] = this->cell_bounds(pos, raw_dist);
		for (size_t cy = min_cy; cy <= max_cy; ++cy) {
			for (size_t cx = min_cx; cx <= max_cx; ++cx) {
				for (const auto &entry : this->buckets[cy * this->cols + cx]) {
					const auto dist = manhattan_distance(pos, entry.pos);
					if (strict ? dist < raw_dist : dist <= raw_dist) {
						return true;
					}
				}
			}
		}
		return false;
	}

	void query_within_manhattan(const coord::phys3 &pos, int64_t raw_dist, std::vector<entity_id_t> &out, bool strict = false) const {
		out.clear();
		if (this->buckets.empty() or raw_dist < 0 or (strict and raw_dist == 0)) {
			return;
		}
		const auto [min_cx, max_cx, min_cy, max_cy] = this->cell_bounds(pos, raw_dist);
		for (size_t cy = min_cy; cy <= max_cy; ++cy) {
			for (size_t cx = min_cx; cx <= max_cx; ++cx) {
				for (const auto &entry : this->buckets[cy * this->cols + cx]) {
					const auto dist = manhattan_distance(pos, entry.pos);
					if (strict ? dist < raw_dist : dist <= raw_dist) {
						out.push_back(entry.id);
					}
				}
			}
		}
		std::ranges::sort(out);
	}

private:
	static int64_t cell_raw_size() {
		return coord::phys_t{CELL_TILES}.get_raw_value();
	}

	size_t cell_coord_raw(int64_t raw, size_t limit) const {
		if (raw <= 0) {
			return 0;
		}
		const int64_t cell = raw / cell_raw_size();
		return static_cast<size_t>(std::min<int64_t>(cell, static_cast<int64_t>(limit) - 1));
	}

	std::array<size_t, 4> cell_bounds(const coord::phys3 &pos, int64_t raw_dist) const {
		const int64_t x = pos.ne.get_raw_value();
		const int64_t y = pos.se.get_raw_value();
		const int64_t min_x_raw = x > std::numeric_limits<int64_t>::min() + raw_dist ? x - raw_dist : std::numeric_limits<int64_t>::min();
		const int64_t max_x_raw = x < std::numeric_limits<int64_t>::max() - raw_dist ? x + raw_dist : std::numeric_limits<int64_t>::max();
		const int64_t min_y_raw = y > std::numeric_limits<int64_t>::min() + raw_dist ? y - raw_dist : std::numeric_limits<int64_t>::min();
		const int64_t max_y_raw = y < std::numeric_limits<int64_t>::max() - raw_dist ? y + raw_dist : std::numeric_limits<int64_t>::max();
		return {
			this->cell_coord_raw(min_x_raw, this->cols),
			this->cell_coord_raw(max_x_raw, this->cols),
			this->cell_coord_raw(min_y_raw, this->rows),
			this->cell_coord_raw(max_y_raw, this->rows),
		};
	}

	size_t cols = 0;
	size_t rows = 0;
	std::vector<std::vector<Entry>> buckets;
};

struct WorldObservation {
	std::vector<std::shared_ptr<GameEntity>> owned;
	std::vector<std::shared_ptr<GameEntity>> enemies;
	std::vector<coord::phys3> enemy_positions;
	std::vector<std::shared_ptr<GameEntity>> resources;
	std::vector<std::pair<std::shared_ptr<GameEntity>, coord::phys3>> safe_resources;
	SpatialGrid enemy_grid;
	size_t owned_scanned = 0;
	size_t visible_scanned = 0;

	void reset(size_t map_width, size_t map_height) {
		this->owned.clear();
		this->enemies.clear();
		this->enemy_positions.clear();
		this->resources.clear();
		this->safe_resources.clear();
		this->enemy_grid.reset(map_width, map_height);
		this->owned_scanned = 0;
		this->visible_scanned = 0;
	}
};

void build_observation(const GameState &game,
                       const VisibilitySnapshot &view,
                       const Profile &settings,
                       time::time_t at,
                       WorldObservation &obs,
                       const std::set<entity_id_t> *extra_protected = nullptr) {
	ENSURE(std::ranges::is_sorted(view.entities, {}, &VisibleEntity::id),
	       "VisibilitySnapshot entities must be sorted by ID.");
	obs.reset(view.width, view.height);
	obs.visible_scanned = view.entities.size();
	for (const auto &visible : view.entities) {
		if (not game.has_game_entity(visible.id)) {
			continue;
		}
		const auto &entity = game.get_game_entity(visible.id);
		if ((entity->is_dead() and not entity->is_harvestable_carcass())
		    or not entity->has_component(component::component_t::POSITION)) {
			continue;
		}
		if (not entity->is_dead() and visible.owner == settings.player
		    and not settings.protected_units.contains(visible.id)
		    and (extra_protected == nullptr or not extra_protected->contains(visible.id))) {
			obs.owned.push_back(entity);
		}
		if (not entity->is_dead() and visible.owner != settings.player
		    and game.get_stance(settings.player, visible.owner) == DiplomaticStance::Enemy
		    and game.get_players().contains(visible.owner)
		    and not game.get_player(visible.owner)->is_gaia) {
			const auto epos = position_of(*entity, at);
			obs.enemies.push_back(entity);
			obs.enemy_positions.push_back(epos);
			obs.enemy_grid.insert(visible.id, epos);
		}
		if (entity->resource_spot and entity->resource_spot->remaining > 0) {
			obs.resources.push_back(entity);
		}
	}
	obs.owned_scanned = obs.owned.size();
	obs.safe_resources.reserve(obs.resources.size());
	if (obs.enemies.empty()) {
		for (const auto &resource : obs.resources) {
			obs.safe_resources.emplace_back(resource, position_of(*resource, at));
		}
	}
	else {
		const int64_t danger_radius = coord::phys_t{7}.get_raw_value();
		for (const auto &resource : obs.resources) {
			const auto res_pos = position_of(*resource, at);
			if (not obs.enemy_grid.any_within_manhattan(res_pos, danger_radius, true)) {
				obs.safe_resources.emplace_back(resource, res_pos);
			}
		}
	}
}

} // namespace openage::gamestate::ai
