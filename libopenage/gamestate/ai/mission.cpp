// Copyright 2026+ the openage authors. See copying.md for legal info.

module;

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "coord/phys.h"
#include "coord/tile.h"
#include "error/error.h"
#include "gamestate/component/api/attack.h"
#include "gamestate/component/api/build.h"
#include "gamestate/component/internal/position.h"
#include "gamestate/component/types.h"
#include "gamestate/game_entity.h"
#include "gamestate/game_state.h"
#include "gamestate/map.h"
#include "gamestate/player.h"
#include "gamestate/types.h"
#include "gamestate/visibility.h"
#include "log/log.h"
#include "pathfinding/grid_astar.h"
#include "scenario/trigger/mission_state.h"
#include "scenario/trigger/trigger_definition.h"
#include "scenario/trigger/trigger_instance.h"
#include "scenario/trigger/trigger_runtime.h"
#include "time/time.h"
#include "util/json_minimal.h"

export module openage.gamestate.ai.mission;

import nyan;
import openage.gamestate.ai.types;
import openage.gamestate.ai.blackboard;

export namespace openage::gamestate::ai {

enum class MissionTaskKind {
	MoveToArea,
	DestroyTarget,
	DefendArea,
	CollectResources,
	BuildStructures,
	TrainUnits,
};

enum class MissionTaskStatus {
	Pending,
	Active,
	Completed,
};

enum class UnitScope {
	All,
	Military,
	Workers,
	Instances,
};

struct AreaRect {
	int64_t x1 = 0;
	int64_t y1 = 0;
	int64_t x2 = 0;
	int64_t y2 = 0;

	template <typename Archive>
	void checkpoint(Archive &ar) {
		ar(this->x1, this->y1, this->x2, this->y2);
	}

	bool contains(const coord::phys3 &pos) const {
		const auto x = static_cast<int64_t>(std::floor(pos.ne.to_double()));
		const auto y = static_cast<int64_t>(std::floor(pos.se.to_double()));
		return x >= this->x1 and x <= this->x2 and y >= this->y1 and y <= this->y2;
	}

	coord::phys3 center() const {
		return coord::phys3{
			coord::phys_t::from_double(static_cast<double>(this->x1 + this->x2 + 1) * 0.5),
			coord::phys_t::from_double(static_cast<double>(this->y1 + this->y2 + 1) * 0.5),
			0,
		};
	}
};

struct UnitLease {
	std::vector<std::string> instance_names;
	std::set<entity_id_t> resolved_ids;
	std::string release_when_trigger;
	std::string release_when_objective;
	bool released = false;

	template <typename Archive>
	void checkpoint(Archive &ar) {
		ar(this->instance_names, this->resolved_ids, this->release_when_trigger,
		   this->release_when_objective, this->released);
	}
};

struct MissionTask {
	std::string id;
	MissionTaskKind kind = MissionTaskKind::MoveToArea;
	std::string open_when_trigger;
	std::string open_when_objective;
	std::string complete_when_trigger;
	std::string complete_when_objective;
	std::optional<AreaRect> area;
	std::optional<AreaRect> area_bounds;
	std::vector<std::string> target_names;
	std::set<entity_id_t> target_ids;
	UnitScope unit_scope = UnitScope::All;
	std::vector<std::string> allowed_instance_names;
	std::set<entity_id_t> allowed_unit_ids;
	int64_t min_units = 1;
	bool engage_en_route = true;
	std::optional<bool> allow_economy;
	std::optional<bool> allow_scouting;
	std::string subject_suffix;
	int64_t count = 1;
	Stockpile resources;
	MissionTaskStatus status = MissionTaskStatus::Pending;

	template <typename Archive>
	void checkpoint(Archive &ar) {
		ar(this->id, this->kind, this->open_when_trigger, this->open_when_objective,
		   this->complete_when_trigger, this->complete_when_objective, this->area, this->area_bounds,
		   this->target_names, this->target_ids, this->unit_scope, this->allowed_instance_names,
		   this->allowed_unit_ids, this->min_units, this->engage_en_route, this->allow_economy,
		   this->allow_scouting, this->subject_suffix, this->count, this->resources, this->status);
	}
};

struct MissionPlan {
	std::vector<UnitLease> leased_units;
	std::vector<MissionTask> tasks;

	template <typename Archive>
	void checkpoint(Archive &ar) {
		ar(this->leased_units, this->tasks);
	}
};

struct MissionDirective {
	bool has_active_task = false;
	std::string task_id;
	MissionTaskKind kind = MissionTaskKind::MoveToArea;
	std::optional<bool> allow_economy;
	std::optional<bool> allow_scouting;
	std::optional<AreaRect> area;
	std::optional<AreaRect> area_bounds;
	std::optional<Stockpile> resource_deficit;
	std::optional<Stockpile> resource_targets;
	std::string subject_suffix;
	int64_t target_count = 0;
	int64_t min_units = 1;
	bool engage_en_route = true;
	bool tactical_ready = false;

	template <typename Archive>
	void checkpoint(Archive &ar) {
		ar(this->has_active_task, this->task_id, this->kind, this->allow_economy, this->allow_scouting,
		   this->area, this->area_bounds, this->resource_deficit, this->resource_targets,
		   this->subject_suffix, this->target_count, this->min_units, this->engage_en_route, this->tactical_ready);
	}
};

std::string_view mission_task_kind_name(MissionTaskKind kind) {
	switch (kind) {
	case MissionTaskKind::MoveToArea:
		return "move_to_area";
	case MissionTaskKind::DestroyTarget:
		return "destroy_target";
	case MissionTaskKind::DefendArea:
		return "defend_area";
	case MissionTaskKind::CollectResources:
		return "collect_resources";
	case MissionTaskKind::BuildStructures:
		return "build_structures";
	case MissionTaskKind::TrainUnits:
		return "train_units";
	}
	throw Error{MSG(err) << "Unknown mission task kind"};
}

} // namespace openage::gamestate::ai

namespace openage::gamestate::ai {
namespace {

MissionTaskKind parse_task_kind(std::string_view text) {
	for (const auto kind : {
			 MissionTaskKind::MoveToArea,
			 MissionTaskKind::DestroyTarget,
			 MissionTaskKind::DefendArea,
			 MissionTaskKind::CollectResources,
			 MissionTaskKind::BuildStructures,
			 MissionTaskKind::TrainUnits,
		 }) {
		if (text == mission_task_kind_name(kind)) {
			return kind;
		}
	}
	throw Error{MSG(err) << "Unknown AI mission task kind: " << text};
}

UnitScope parse_unit_scope(std::string_view text) {
	if (text == "all") {
		return UnitScope::All;
	}
	if (text == "military") {
		return UnitScope::Military;
	}
	if (text == "workers") {
		return UnitScope::Workers;
	}
	if (text == "instances") {
		return UnitScope::Instances;
	}
	throw Error{MSG(err) << "Unknown AI mission restrict_units scope: " << text};
}

AreaRect parse_area_rect(const util::json::Value &value, const char *field_name) {
	if (not value.is_array() or value.as_array().size() != 4) {
		throw Error{MSG(err) << "AI mission " << field_name << " must be [x1, y1, x2, y2]"};
	}
	const auto &arr = value.as_array();
	for (const auto &elem : arr) {
		if (not elem.is_int()) {
			throw Error{MSG(err) << "AI mission " << field_name << " coordinates must be integers"};
		}
	}
	const AreaRect rect{
		.x1 = arr[0].as_int(),
		.y1 = arr[1].as_int(),
		.x2 = arr[2].as_int(),
		.y2 = arr[3].as_int(),
	};
	if (rect.x1 > rect.x2 or rect.y1 > rect.y2) {
		throw Error{MSG(err) << "AI mission " << field_name << " bounds are inverted"};
	}
	return rect;
}

std::string parse_req_string(const util::json::Value &value, const char *field_name) {
	if (not value.has(field_name) or not value.at(field_name).is_string() or value.at(field_name).as_string().empty()) {
		throw Error{MSG(err) << "AI mission field must be a non-empty string: " << field_name};
	}
	return value.at(field_name).as_string();
}

std::string parse_opt_string(const util::json::Value &value, const char *field_name) {
	if (not value.has(field_name)) {
		return {};
	}
	if (not value.at(field_name).is_string()) {
		throw Error{MSG(err) << "AI mission field must be a string: " << field_name};
	}
	return value.at(field_name).as_string();
}

std::vector<std::string> parse_string_list(const util::json::Value &value, const char *field_name) {
	if (not value.is_array()) {
		throw Error{MSG(err) << "AI mission field must be an array of strings: " << field_name};
	}
	std::vector<std::string> result;
	for (const auto &entry : value.as_array()) {
		if (not entry.is_string() or entry.as_string().empty()) {
			throw Error{MSG(err) << "AI mission " << field_name << " entries must be non-empty strings"};
		}
		result.push_back(entry.as_string());
	}
	return result;
}

void resolve_instances(const std::vector<std::string> &names,
                       const GameState *state,
                       std::set<entity_id_t> &out,
                       const char *role_label) {
	if (not state) {
		return;
	}
	for (const auto &name : names) {
		const auto id = state->get_entity_id_by_instance(name);
		if (not id) {
			throw Error{MSG(err) << "Unknown AI mission " << role_label << " instance: " << name};
		}
		out.insert(*id);
	}
}

void reject_unknown_keys(const util::json::Value &obj,
                         const std::set<std::string> &allowed,
                         const char *context) {
	for (const auto &[key, item] : obj.as_object()) {
		(void)item;
		if (not allowed.contains(key)) {
			throw Error{MSG(err) << "Unsupported " << context << " field: " << key};
		}
	}
}

bool trigger_fired(const openage::scenario::trigger::TriggerRuntime *triggers, std::string_view id) {
	if (id.empty() or triggers == nullptr) {
		return false;
	}
	const auto instance = triggers->trigger(openage::scenario::trigger::make_trigger_id(std::string{id}));
	if (not instance) {
		return false;
	}
	const auto st = instance->state();
	return instance->fire_count() > 0
	    or st == openage::scenario::trigger::TriggerState::FIRED
	    or st == openage::scenario::trigger::TriggerState::COMPLETED;
}

bool objective_opened(const openage::scenario::trigger::TriggerRuntime *triggers, std::string_view id) {
	if (id.empty() or triggers == nullptr) {
		return false;
	}
	const auto st = triggers->mission_state().objective_state(std::string{id});
	return st == openage::scenario::trigger::ObjectiveState::ACTIVE
	    or st == openage::scenario::trigger::ObjectiveState::COMPLETED;
}

bool objective_completed(const openage::scenario::trigger::TriggerRuntime *triggers, std::string_view id) {
	if (id.empty() or triggers == nullptr) {
		return false;
	}
	return triggers->mission_state().objective_state(std::string{id})
	    == openage::scenario::trigger::ObjectiveState::COMPLETED;
}

bool is_moving(GameEntity &entity, time::time_t at) {
	const auto pos = entity.try_get_component_as<component::Position>(component::component_t::POSITION);
	if (not pos) {
		return false;
	}
	const auto &curve = pos->get_positions();
	const auto cur = curve.get(at);
	const auto ahead = curve.get(at + time::time_t::from_double(0.5));
	return cur.ne != ahead.ne or cur.se != ahead.se;
}

coord::phys3 resolve_walkable_dest(const GameState &game,
                                   const coord::phys3 &desired,
                                   const std::optional<AreaRect> &area) {
	const auto map = game.get_map();
	const auto nav = map ? map->get_navigation_service() : nullptr;
	if (not nav or not nav->grid()) {
		return desired;
	}
	const auto &grid = *nav->grid();
	const auto size = map->get_size();
	const int64_t width = static_cast<int64_t>(size[0]);
	const int64_t height = static_cast<int64_t>(size[1]);
	if (width < 3 or height < 3) {
		return desired;
	}
	const int64_t cx = static_cast<int64_t>(std::floor(desired.ne.to_double()));
	const int64_t cy = static_cast<int64_t>(std::floor(desired.se.to_double()));
	auto in_bounds = [&](int64_t tx, int64_t ty) {
		return tx >= 1 and ty >= 1 and tx <= width - 2 and ty <= height - 2;
	};
	if (in_bounds(cx, cy) and grid.is_walkable({static_cast<int>(cx), static_cast<int>(cy)})) {
		return desired;
	}
	auto search = [&](bool require_in_area) -> std::optional<coord::phys3> {
		int64_t best_dist2 = std::numeric_limits<int64_t>::max();
		std::optional<coord::tile> best;
		for (int64_t r = 1; r <= 6; ++r) {
			bool found_in_ring = false;
			for (int64_t dy = -r; dy <= r; ++dy) {
				for (int64_t dx = -r; dx <= r; ++dx) {
					if (std::max(std::abs(dx), std::abs(dy)) != r) {
						continue;
					}
					const int64_t tx = cx + dx;
					const int64_t ty = cy + dy;
					if (not in_bounds(tx, ty)) {
						continue;
					}
					if (require_in_area and area) {
						if (tx < area->x1 or tx > area->x2 or ty < area->y1 or ty > area->y2) {
							continue;
						}
					}
					if (not grid.is_walkable({static_cast<int>(tx), static_cast<int>(ty)})) {
						continue;
					}
					const int64_t dist2 = dx * dx + dy * dy;
					if (dist2 < best_dist2) {
						best_dist2 = dist2;
						best = coord::tile{static_cast<coord::tile_t>(tx), static_cast<coord::tile_t>(ty)};
						found_in_ring = true;
					}
				}
			}
			if (found_in_ring and best) {
				return best->to_phys3_center();
			}
		}
		return std::nullopt;
	};
	if (area) {
		if (const auto inside = search(true)) {
			return *inside;
		}
	}
	if (const auto anywhere = search(false)) {
		return *anywhere;
	}
	return desired;
}

} // namespace
} // namespace openage::gamestate::ai

export namespace openage::gamestate::ai {

/** Parse and validate an explicit per-player campaign mission task plan. */
MissionPlan parse_mission_plan(const util::json::Value &value, const GameState *state = nullptr) {
	if (not value.is_object()) {
		throw Error{MSG(err) << "AI mission block must be a JSON object"};
	}
	reject_unknown_keys(value, {"leased_units", "tasks"}, "AI mission");
	if (not value.has("tasks") or not value.at("tasks").is_array()) {
		throw Error{MSG(err) << "AI mission requires a tasks array"};
	}

	MissionPlan plan;
	if (value.has("leased_units")) {
		if (not value.at("leased_units").is_array()) {
			throw Error{MSG(err) << "AI mission leased_units must be an array"};
		}
		for (const auto &entry : value.at("leased_units").as_array()) {
			if (not entry.is_object()) {
				throw Error{MSG(err) << "AI mission lease entry must be an object"};
			}
			reject_unknown_keys(entry, {"instances", "release_when_trigger", "release_when_objective"}, "AI mission lease");
			if (not entry.has("instances")) {
				throw Error{MSG(err) << "AI mission lease requires instances"};
			}
			UnitLease lease;
			lease.instance_names = parse_string_list(entry.at("instances"), "instances");
			if (lease.instance_names.empty()) {
				throw Error{MSG(err) << "AI mission lease instances must not be empty"};
			}
			lease.release_when_trigger = parse_opt_string(entry, "release_when_trigger");
			lease.release_when_objective = parse_opt_string(entry, "release_when_objective");
			if (lease.release_when_trigger.empty() and lease.release_when_objective.empty()) {
				throw Error{MSG(err) << "AI mission lease requires release_when_trigger or release_when_objective"};
			}
			resolve_instances(lease.instance_names, state, lease.resolved_ids, "leased");
			plan.leased_units.push_back(std::move(lease));
		}
	}

	const std::set<std::string> task_keys{
		"id",
		"kind",
		"open_when_trigger",
		"open_when_objective",
		"complete_when_trigger",
		"complete_when_objective",
		"area",
		"area_bounds",
		"targets",
		"restrict_units",
		"instances",
		"min_units",
		"engage_en_route",
		"allow_economy",
		"allow_scouting",
		"subject_suffix",
		"count",
		"resources",
	};
	std::set<std::string> seen_ids;
	for (const auto &entry : value.at("tasks").as_array()) {
		if (not entry.is_object()) {
			throw Error{MSG(err) << "AI mission task entry must be an object"};
		}
		reject_unknown_keys(entry, task_keys, "AI mission task");

		MissionTask task;
		task.id = parse_req_string(entry, "id");
		if (not seen_ids.insert(task.id).second) {
			throw Error{MSG(err) << "Duplicate AI mission task id: " << task.id};
		}
		task.kind = parse_task_kind(parse_req_string(entry, "kind"));
		task.open_when_trigger = parse_opt_string(entry, "open_when_trigger");
		task.open_when_objective = parse_opt_string(entry, "open_when_objective");
		task.complete_when_trigger = parse_opt_string(entry, "complete_when_trigger");
		task.complete_when_objective = parse_opt_string(entry, "complete_when_objective");
		if (entry.has("area")) {
			task.area = parse_area_rect(entry.at("area"), "area");
		}
		if (entry.has("area_bounds")) {
			task.area_bounds = parse_area_rect(entry.at("area_bounds"), "area_bounds");
		}
		if (entry.has("targets")) {
			task.target_names = parse_string_list(entry.at("targets"), "targets");
			resolve_instances(task.target_names, state, task.target_ids, "target");
		}
		if (entry.has("restrict_units")) {
			if (not entry.at("restrict_units").is_string()) {
				throw Error{MSG(err) << "AI mission restrict_units must be a string"};
			}
			task.unit_scope = parse_unit_scope(entry.at("restrict_units").as_string());
		}
		if (entry.has("instances")) {
			if (not entry.has("restrict_units")) {
				task.unit_scope = UnitScope::Instances;
			}
			else if (task.unit_scope != UnitScope::Instances) {
				throw Error{MSG(err) << "AI mission task instances requires restrict_units='instances'"};
			}
			task.allowed_instance_names = parse_string_list(entry.at("instances"), "instances");
			resolve_instances(task.allowed_instance_names, state, task.allowed_unit_ids, "allowed");
		}
		if (task.unit_scope == UnitScope::Instances and task.allowed_instance_names.empty()) {
			throw Error{MSG(err) << "AI mission task with restrict_units='instances' requires instances"};
		}
		if (entry.has("min_units")) {
			if (not entry.at("min_units").is_int() or entry.at("min_units").as_int() < 1) {
				throw Error{MSG(err) << "AI mission min_units must be a positive integer"};
			}
			task.min_units = entry.at("min_units").as_int();
		}
		if (entry.has("count")) {
			if (not entry.at("count").is_int() or entry.at("count").as_int() < 1) {
				throw Error{MSG(err) << "AI mission count must be a positive integer"};
			}
			task.count = entry.at("count").as_int();
		}
		task.engage_en_route = parse_flag(entry, "engage_en_route", true);
		if (entry.has("allow_economy")) {
			if (not entry.at("allow_economy").is_bool()) {
				throw Error{MSG(err) << "AI mission allow_economy must be a boolean"};
			}
			task.allow_economy = entry.at("allow_economy").as_bool();
		}
		if (entry.has("allow_scouting")) {
			if (not entry.at("allow_scouting").is_bool()) {
				throw Error{MSG(err) << "AI mission allow_scouting must be a boolean"};
			}
			task.allow_scouting = entry.at("allow_scouting").as_bool();
		}
		task.subject_suffix = parse_opt_string(entry, "subject_suffix");
		if (entry.has("resources")) {
			const auto &res = entry.at("resources");
			if (not res.is_object()) {
				throw Error{MSG(err) << "AI mission resources must be an object"};
			}
			reject_unknown_keys(res, {"food", "wood", "gold", "stone"}, "AI mission resources");
			task.resources.food = parse_int(res, "food", 0);
			task.resources.wood = parse_int(res, "wood", 0);
			task.resources.gold = parse_int(res, "gold", 0);
			task.resources.stone = parse_int(res, "stone", 0);
			if (task.resources.food < 0 or task.resources.wood < 0 or task.resources.gold < 0 or task.resources.stone < 0) {
				throw Error{MSG(err) << "AI mission resource amounts must be non-negative"};
			}
		}

		if ((task.kind == MissionTaskKind::MoveToArea or task.kind == MissionTaskKind::DefendArea)
		    and not task.area.has_value()) {
			throw Error{MSG(err) << "AI mission tactical area task requires area: " << task.id};
		}
		if (task.kind == MissionTaskKind::DestroyTarget and task.target_names.empty() and not task.area.has_value()) {
			throw Error{MSG(err) << "AI mission destroy_target requires targets or area: " << task.id};
		}
		if ((task.kind == MissionTaskKind::BuildStructures or task.kind == MissionTaskKind::TrainUnits)
		    and task.subject_suffix.empty()) {
			throw Error{MSG(err) << "AI mission production/build task requires subject_suffix: " << task.id};
		}
		if (task.kind == MissionTaskKind::CollectResources and task.resources.sum() <= 0) {
			throw Error{MSG(err) << "AI mission collect_resources requires positive target amounts: " << task.id};
		}

		plan.tasks.push_back(std::move(task));
	}
	return plan;
}

/** Coordinates campaign objective stages and script-to-AI unit ownership handoff. */
class MissionDirector {
public:
	const MissionPlan &checkpoint_plan() const { return this->plan; }

	template <typename Archive>
	void checkpoint(Archive &ar) {
		ar(this->leased_cache, this->dispatched_move_task, this->current);
	}

	void remap_checkpoint(const std::map<entity_id_t, entity_id_t> &ids) {
		auto remap_set = [&ids](std::set<entity_id_t> &units) {
			std::set<entity_id_t> restored;
			for (const auto unit : units) {
				const auto found = ids.find(unit);
				if (found != ids.end()) {
					restored.insert(found->second);
				}
			}
			units = std::move(restored);
		};
		for (auto &lease : this->plan.leased_units) {
			remap_set(lease.resolved_ids);
		}
		for (auto &task : this->plan.tasks) {
			remap_set(task.allowed_unit_ids);
			remap_set(task.target_ids);
		}
		remap_set(this->leased_cache);
		std::map<entity_id_t, std::string> restored;
		for (auto &[unit, task] : this->dispatched_move_task) {
			if (const auto found = ids.find(unit); found != ids.end()) {
				restored.emplace(found->second, std::move(task));
			}
		}
		this->dispatched_move_task = std::move(restored);
	}
	static constexpr size_t MAX_SQUAD_BATCH = 12;

	MissionDirector(player_id_t player_id, MissionPlan plan) :
		player_id{player_id},
		plan{std::move(plan)} {}

	const std::set<entity_id_t> &refresh_leases(const openage::scenario::trigger::TriggerRuntime *triggers) {
		this->leased_cache.clear();
		for (auto &lease : this->plan.leased_units) {
			if (not lease.released) {
				const bool trig_ok = not lease.release_when_trigger.empty()
				                  and trigger_fired(triggers, lease.release_when_trigger);
				const bool obj_ok = not lease.release_when_objective.empty()
				                 and objective_opened(triggers, lease.release_when_objective);
				if (trig_ok or obj_ok) {
					lease.released = true;
					log::log(INFO << "AI mission player=" << this->player_id
					              << " lease=released count=" << lease.resolved_ids.size());
				}
			}
			if (not lease.released) {
				this->leased_cache.insert(lease.resolved_ids.begin(), lease.resolved_ids.end());
			}
		}
		return this->leased_cache;
	}

	bool is_mission_ended(const openage::scenario::trigger::TriggerRuntime *triggers) const {
		return triggers != nullptr
		   and triggers->mission_state().lifecycle() != openage::scenario::trigger::MissionLifecycle::RUNNING;
	}

	const MissionDirective &evaluate(const GameState &game,
	                                 const openage::scenario::trigger::TriggerRuntime *triggers,
	                                 const WorldObservation &obs,
	                                 time::time_t at) {
		auto has_explicit_complete = [](const MissionTask &task) {
			return not task.complete_when_trigger.empty() or not task.complete_when_objective.empty();
		};

		std::erase_if(this->dispatched_move_task, [&](const auto &entry) {
			return not game.has_game_entity(entry.first) or game.get_game_entity(entry.first)->is_dead();
		});
		for (auto &task : this->plan.tasks) {
			if (task.status == MissionTaskStatus::Completed) {
				continue;
			}
			if (task.status == MissionTaskStatus::Active or has_explicit_complete(task)) {
				if (this->is_task_complete(task, game, triggers, obs, at)) {
					task.status = MissionTaskStatus::Completed;
					std::erase_if(this->dispatched_move_task, [&](const auto &entry) {
						return entry.second == task.id;
					});
					log::log(INFO << "AI mission player=" << this->player_id
					              << " task=" << task.id << " state=completed");
				}
			}
		}

		const MissionTask *active = nullptr;
		for (size_t idx = 0; idx < this->plan.tasks.size(); ++idx) {
			auto &task = this->plan.tasks[idx];
			if (task.status == MissionTaskStatus::Completed) {
				continue;
			}
			if (task.status == MissionTaskStatus::Active) {
				active = &task;
				break;
			}
			if (this->is_task_open(task, idx, triggers)) {
				task.status = MissionTaskStatus::Active;
				log::log(INFO << "AI mission player=" << this->player_id
				              << " task=" << task.id
				              << " kind=" << mission_task_kind_name(task.kind)
				              << " state=active");
				active = &task;
				break;
			}
		}

		this->current = MissionDirective{};
		if (active == nullptr) {
			return this->current;
		}

		this->current.has_active_task = true;
		this->current.task_id = active->id;
		this->current.kind = active->kind;
		this->current.allow_economy = active->allow_economy;
		this->current.allow_scouting = active->allow_scouting;
		this->current.area = active->area;
		this->current.area_bounds = active->area_bounds;
		this->current.subject_suffix = active->subject_suffix;
		this->current.target_count = active->count;
		this->current.min_units = active->min_units;
		this->current.engage_en_route = active->engage_en_route;

		if (active->kind == MissionTaskKind::CollectResources) {
			const auto player = game.get_player(this->player_id);
			Stockpile deficit;
			if (player) {
				const auto stock = stockpile_of(*player);
				deficit.food = std::max<int64_t>(0, active->resources.food - stock.food);
				deficit.wood = std::max<int64_t>(0, active->resources.wood - stock.wood);
				deficit.gold = std::max<int64_t>(0, active->resources.gold - stock.gold);
				deficit.stone = std::max<int64_t>(0, active->resources.stone - stock.stone);
			}
			this->current.resource_targets = active->resources;
			this->current.resource_deficit = deficit;
		}
		else if (active->kind == MissionTaskKind::MoveToArea
		         or active->kind == MissionTaskKind::DestroyTarget
		         or active->kind == MissionTaskKind::DefendArea) {
			int64_t own_workers = 0;
			int64_t eligible_count = 0;
			for (const auto &entity : obs.owned) {
				if (entity->has_component(component::component_t::GATHER)) {
					++own_workers;
				}
				if (is_unit_eligible(*entity, *active, false)) {
					++eligible_count;
				}
			}
			if (eligible_count == 0 and active->unit_scope == UnitScope::All) {
				for (const auto &entity : obs.owned) {
					if (is_unit_eligible(*entity, *active, true)) {
						++eligible_count;
					}
				}
			}
			this->current.tactical_ready = (active->allow_economy == false)
			                            or own_workers == 0
			                            or eligible_count >= active->min_units;
		}
		return this->current;
	}

	std::optional<Order> propose_tactical_order(const GameState &game,
	                                            const VisibilitySnapshot &view,
	                                            const WorldObservation &obs,
	                                            const std::map<entity_id_t, time::time_t> &cooldown,
	                                            time::time_t at) {
		if (not this->current.has_active_task or not this->current.tactical_ready) {
			return std::nullopt;
		}
		const MissionTask *task = this->find_task(this->current.task_id);
		if (not task) {
			return std::nullopt;
		}
		if (task->kind != MissionTaskKind::MoveToArea
		    and task->kind != MissionTaskKind::DestroyTarget
		    and task->kind != MissionTaskKind::DefendArea) {
			return std::nullopt;
		}

		std::vector<std::shared_ptr<GameEntity>> eligible = this->gather_eligible(obs, *task, cooldown, at);
		if (eligible.empty()) {
			return std::nullopt;
		}

		if (task->kind == MissionTaskKind::MoveToArea) {
			if (task->engage_en_route and not obs.enemies.empty()) {
				const int64_t aggro_raw = coord::phys_t{6}.get_raw_value();
				if (const auto target_id = pick_threat_near_squad(obs, eligible, task->area_bounds, aggro_raw, true, at)) {
					auto order = make_attack_order(eligible, target_id);
					this->clear_move_task(order);
					return order;
				}
			}
			std::vector<std::shared_ptr<GameEntity>> marching;
			for (const auto &unit : eligible) {
				if (not task->area->contains(position_of(*unit, at))
				    and not this->should_skip_moving(unit->get_id(), *unit, task->id, at)) {
					marching.push_back(unit);
				}
			}
			if (not marching.empty()) {
				const coord::phys3 dest = resolve_walkable_dest(game, task->area->center(), task->area);
				auto order = make_move_order(marching, dest);
				this->record_move_task(order, task->id);
				return order;
			}
			return std::nullopt;
		}

		if (task->kind == MissionTaskKind::DestroyTarget) {
			const int64_t aggro_raw = coord::phys_t{5}.get_raw_value();
			if (const auto mobile_threat = pick_threat_near_squad(obs, eligible, task->area_bounds, aggro_raw, true, at)) {
				auto order = make_attack_order(eligible, mobile_threat);
				this->clear_move_task(order);
				return order;
			}
			for (const auto target_id : task->target_ids) {
				if (game.has_game_entity(target_id) and not game.get_game_entity(target_id)->is_dead()
				    and view.contains(target_id)) {
					auto order = make_attack_order(eligible, target_id);
					this->clear_move_task(order);
					return order;
				}
			}
			if (task->area) {
				const coord::phys3 area_center = task->area->center();
				entity_id_t in_area_enemy = 0;
				int64_t best_dist = std::numeric_limits<int64_t>::max();
				for (size_t i = 0; i < obs.enemies.size(); ++i) {
					const auto &epos = obs.enemy_positions[i];
					if (not task->area->contains(epos)) {
						continue;
					}
					const auto dist = manhattan_distance(epos, area_center);
					if (dist < best_dist) {
						best_dist = dist;
						in_area_enemy = obs.enemies[i]->get_id();
					}
				}
				if (in_area_enemy != 0) {
					auto order = make_attack_order(eligible, in_area_enemy);
					this->clear_move_task(order);
					return order;
				}
				const coord::phys3 dest = resolve_walkable_dest(game, area_center, task->area);
				const int64_t arrival_margin = coord::phys_t{3}.get_raw_value();
				std::vector<std::shared_ptr<GameEntity>> marching;
				for (const auto &unit : eligible) {
					if (manhattan_distance(position_of(*unit, at), dest) > arrival_margin
					    and not this->should_skip_moving(unit->get_id(), *unit, task->id, at)) {
						marching.push_back(unit);
					}
				}
				if (not marching.empty()) {
					auto order = make_move_order(marching, dest);
					this->record_move_task(order, task->id);
					return order;
				}
			}
			return std::nullopt;
		}

		// DefendArea
		const coord::phys3 center = task->area->center();
		const int64_t max_defend_radius = coord::phys_t{28}.get_raw_value();
		entity_id_t best_enemy = 0;
		bool best_mobile = false;
		int64_t best_dist = std::numeric_limits<int64_t>::max();
		for (size_t i = 0; i < obs.enemies.size(); ++i) {
			const auto &enemy = obs.enemies[i];
			const auto &epos = obs.enemy_positions[i];
			if (task->area_bounds and not task->area_bounds->contains(epos)) {
				continue;
			}
			const int64_t dist = manhattan_distance(epos, center);
			if (not task->area_bounds and dist > max_defend_radius) {
				continue;
			}
			const bool is_mobile = not enemy->has_component(component::component_t::BUILD);
			if (best_enemy == 0
			    or (is_mobile and not best_mobile)
			    or (is_mobile == best_mobile and dist < best_dist)) {
				best_enemy = enemy->get_id();
				best_mobile = is_mobile;
				best_dist = dist;
			}
		}
		if (best_enemy != 0) {
			auto order = make_attack_order(eligible, best_enemy);
			this->clear_move_task(order);
			return order;
		}
		const int64_t rally_margin = coord::phys_t{4}.get_raw_value();
		std::vector<std::shared_ptr<GameEntity>> strays;
		for (const auto &unit : eligible) {
			const auto pos = position_of(*unit, at);
			if (not task->area->contains(pos) and manhattan_distance(pos, center) > rally_margin
			    and not this->should_skip_moving(unit->get_id(), *unit, task->id, at)) {
				strays.push_back(unit);
			}
		}
		if (not strays.empty()) {
			const coord::phys3 dest = resolve_walkable_dest(game, center, task->area);
			auto order = make_move_order(strays, dest);
			this->record_move_task(order, task->id);
			return order;
		}
		return std::nullopt;
	}

	const MissionPlan &plan_ref() const {
		return this->plan;
	}

	const MissionDirective &directive() const {
		return this->current;
	}

private:
	const MissionTask *find_task(std::string_view id) const {
		for (const auto &task : this->plan.tasks) {
			if (task.id == id) {
				return &task;
			}
		}
		return nullptr;
	}

	static bool is_unit_eligible(const GameEntity &entity,
	                             const MissionTask &task,
	                             bool allow_non_combat_fallback) {
		if (not entity.has_component(component::component_t::MOVE) or entity.resource_spot) {
			return false;
		}
		if (entity.has_component(component::component_t::BUILD)) {
			return false;
		}
		switch (task.unit_scope) {
		case UnitScope::Instances:
			return task.allowed_unit_ids.contains(entity.get_id());
		case UnitScope::Workers:
			return entity.has_component(component::component_t::GATHER);
		case UnitScope::Military:
			return entity.has_component(component::component_t::ATTACK)
			   and not entity.has_component(component::component_t::GATHER);
		case UnitScope::All:
			if (entity.has_component(component::component_t::GATHER)) {
				return false;
			}
			return allow_non_combat_fallback or entity.has_component(component::component_t::ATTACK);
		}
		return false;
	}

	std::vector<std::shared_ptr<GameEntity>> gather_eligible(const WorldObservation &obs,
	                                                         const MissionTask &task,
	                                                         const std::map<entity_id_t, time::time_t> &cooldown,
	                                                         time::time_t at) const {
		auto collect = [&](bool fallback) {
			std::vector<std::shared_ptr<GameEntity>> out;
			for (const auto &entity : obs.owned) {
				const auto id = entity->get_id();
				if (cooldown.contains(id) and cooldown.at(id) > at) {
					continue;
				}
				if (not is_unit_eligible(*entity, task, fallback)) {
					continue;
				}
				const auto attack = entity->try_get_component_as<component::Attack>(component::component_t::ATTACK);
				if (attack and attack->is_active()) {
					continue;
				}
				out.push_back(entity);
			}
			return out;
		};
		auto result = collect(false);
		if (result.empty() and task.unit_scope == UnitScope::All) {
			result = collect(true);
		}
		return result;
	}

	static entity_id_t pick_threat_near_squad(const WorldObservation &obs,
	                                          const std::vector<std::shared_ptr<GameEntity>> &squad,
	                                          const std::optional<AreaRect> &bounds,
	                                          int64_t radius_raw,
	                                          bool mobile_only,
	                                          time::time_t at) {
		for (const auto &unit : squad) {
			const auto upos = position_of(*unit, at);
			entity_id_t best_id = 0;
			int64_t best_dist = std::numeric_limits<int64_t>::max();
			for (size_t i = 0; i < obs.enemies.size(); ++i) {
				const auto &enemy = obs.enemies[i];
				if (mobile_only and enemy->has_component(component::component_t::BUILD)) {
					continue;
				}
				const auto &epos = obs.enemy_positions[i];
				if (bounds and not bounds->contains(epos)) {
					continue;
				}
				const auto d = manhattan_distance(upos, epos);
				if (d <= radius_raw and d < best_dist) {
					best_dist = d;
					best_id = enemy->get_id();
				}
			}
			if (best_id != 0) {
				return best_id;
			}
		}
		return 0;
	}

	static Order make_attack_order(const std::vector<std::shared_ptr<GameEntity>> &actors, entity_id_t target_id) {
		std::vector<entity_id_t> ids;
		ids.reserve(std::min(actors.size(), MAX_SQUAD_BATCH));
		for (const auto &entity : actors) {
			ids.push_back(entity->get_id());
			if (ids.size() >= MAX_SQUAD_BATCH) {
				break;
			}
		}
		return Order{
			.kind = "ATTACK",
			.actor = ids.front(),
			.actors = std::move(ids),
			.target = target_id,
		};
	}

	static Order make_move_order(const std::vector<std::shared_ptr<GameEntity>> &actors, const coord::phys3 &dest) {
		std::vector<entity_id_t> ids;
		ids.reserve(std::min(actors.size(), MAX_SQUAD_BATCH));
		for (const auto &entity : actors) {
			ids.push_back(entity->get_id());
			if (ids.size() >= MAX_SQUAD_BATCH) {
				break;
			}
		}
		return Order{
			.kind = "MOVE",
			.actor = ids.front(),
			.actors = std::move(ids),
			.target = 0,
			.option = {},
			.destination = dest,
		};
	}

	bool is_task_open(const MissionTask &task,
	                  size_t idx,
	                  const openage::scenario::trigger::TriggerRuntime *triggers) const {
		if (not task.open_when_trigger.empty()) {
			return trigger_fired(triggers, task.open_when_trigger);
		}
		if (not task.open_when_objective.empty()) {
			return objective_opened(triggers, task.open_when_objective);
		}
		for (size_t prev = 0; prev < idx; ++prev) {
			if (this->plan.tasks[prev].status != MissionTaskStatus::Completed) {
				return false;
			}
		}
		return true;
	}

	bool is_task_complete(const MissionTask &task,
	                      const GameState &game,
	                      const openage::scenario::trigger::TriggerRuntime *triggers,
	                      const WorldObservation &obs,
	                      time::time_t at) const {
		if (not task.complete_when_trigger.empty()) {
			return trigger_fired(triggers, task.complete_when_trigger);
		}
		if (not task.complete_when_objective.empty()) {
			return objective_completed(triggers, task.complete_when_objective);
		}

		switch (task.kind) {
		case MissionTaskKind::MoveToArea: {
			if (not task.area) {
				return false;
			}
			int64_t in_area = 0;
			for (const auto &entity : obs.owned) {
				if (is_unit_eligible(*entity, task, true) and task.area->contains(position_of(*entity, at))) {
					++in_area;
				}
			}
			return in_area >= task.min_units;
		}
		case MissionTaskKind::DestroyTarget: {
			if (task.target_ids.empty()) {
				return false;
			}
			return std::ranges::all_of(task.target_ids, [&](entity_id_t target_id) {
				return not game.has_game_entity(target_id) or game.get_game_entity(target_id)->is_dead();
			});
		}
		case MissionTaskKind::DefendArea:
			return false;
		case MissionTaskKind::CollectResources: {
			const auto player = game.get_player(this->player_id);
			return player != nullptr and stockpile_of(*player).fits(task.resources);
		}
		case MissionTaskKind::BuildStructures: {
			int64_t count = 0;
			for (const auto &entity : obs.owned) {
				if (not entity->definition.ends_with(task.subject_suffix)) {
					continue;
				}
				const auto build = entity->try_get_component_as<component::Build>(component::component_t::BUILD);
				if (not build or not build->is_under_construction()) {
					++count;
				}
			}
			return count >= task.count;
		}
		case MissionTaskKind::TrainUnits: {
			int64_t count = 0;
			for (const auto &entity : obs.owned) {
				if (entity->definition.ends_with(task.subject_suffix)) {
					++count;
				}
			}
			return count >= task.count;
		}
		}
		return false;
	}

	void record_move_task(const Order &order, const std::string &task_id) {
		for (const auto id : order.actors) {
			this->dispatched_move_task[id] = task_id;
		}
	}

	void clear_move_task(const Order &order) {
		for (const auto id : order.actors) {
			this->dispatched_move_task.erase(id);
		}
	}

	bool should_skip_moving(entity_id_t id,
	                        GameEntity &entity,
	                        const std::string &task_id,
	                        time::time_t at) const {
		const auto it = this->dispatched_move_task.find(id);
		return it != this->dispatched_move_task.end() and it->second == task_id and is_moving(entity, at);
	}

	player_id_t player_id = 0;
	MissionPlan plan;
	std::set<entity_id_t> leased_cache;
	std::map<entity_id_t, std::string> dispatched_move_task;
	MissionDirective current;
};

} // namespace openage::gamestate::ai
