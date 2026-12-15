// Copyright 2023-2024 the openage authors. See copying.md for legal info.

#include "game_state.h"

#include <algorithm>
#include <cmath>
#include <mutex>

#include "error/error.h"
#include "log/log.h"

#include "gamestate/api/util.h"
#include "gamestate/component/api/build.h"
#include "gamestate/component/api/live.h"
#include "gamestate/component/internal/ownership.h"
#include "gamestate/component/internal/position.h"
#include "gamestate/game_entity.h"
#include "gamestate/map.h"
#include "gamestate/player.h"

import nyan;
import openage.gamestate.score;


namespace openage::gamestate {

GameState::GameState(const std::shared_ptr<nyan::Database> &db,
                     const std::shared_ptr<openage::event::EventLoop> &event_loop) :
	event::State{event_loop},
	db_view{db->new_view()},
	event_loop{event_loop} {
}


void GameState::set_event_loop(const std::shared_ptr<openage::event::EventLoop> &loop) {
	if (this->event_loop && this->event_loop != loop) {
		log::log(MSG(warn) << "GameState::set_event_loop: replacing existing loop "
		                   << "handle (P4.4C observability hook); new loop will "
		                   << "receive future dispatch requests");
	}
	this->event_loop = loop;
}

const std::shared_ptr<nyan::View> &GameState::get_db_view() {
	return this->db_view;
}

void GameState::add_game_entity(const std::shared_ptr<GameEntity> &entity) {
	if (this->game_entities.contains(entity->get_id())) [[unlikely]] {
		throw Error(MSG(err) << "Game entity with ID " << entity->get_id() << " already exists");
	}
	const auto id = entity->get_id();
	this->game_entities[id] = entity;
	this->entity_cache[id] = EntityComponentCache{entity, nullptr, nullptr};
	if (entity->line_of_sight > 0) {
		this->sight_entities[id] = entity;
	}
	if (entity->population_used != 0 or entity->population_provided != 0) {
		this->pop_entities[id] = entity;
	}
	this->invalidate_visibility();
	this->invalidate_economies();
}

void GameState::add_player(const std::shared_ptr<Player> &player) {
	if (this->players.contains(player->get_id())) [[unlikely]] {
		throw Error(MSG(err) << "Player with ID " << player->get_id() << " already exists");
	}
	this->players[player->get_id()] = player;
	this->invalidate_visibility();
	this->invalidate_economies();
}

void GameState::set_map(const std::shared_ptr<Map> &map) {
	this->map = map;
	this->invalidate_visibility();
}

void GameState::invalidate_visibility() {
	this->visibility_updated_at.reset();
	this->player_visibility_updated_at.clear();
}

void GameState::invalidate_economies() {
	this->economies_updated_at.reset();
	this->population_dirty = true;
	++this->structure_epoch;
}

const std::shared_ptr<GameEntity> &GameState::get_game_entity(entity_id_t id) const {
	if (!this->game_entities.contains(id)) [[unlikely]] {
		throw Error(MSG(err) << "Game entity with ID " << id << " does not exist");
	}
	return this->game_entities.at(id);
}

bool GameState::has_game_entity(entity_id_t id) const {
	return this->game_entities.contains(id);
}

void GameState::remove_game_entity(entity_id_t id) {
	auto it = this->game_entities.find(id);
	if (it == this->game_entities.end()) [[unlikely]] {
		log::log(MSG(warn) << "GameState: remove_game_entity called for ID "
		                   << id << " which is not in the index (already removed?)");
		return;
	}
	it->second->remove_from_renderer();
	this->game_entities.erase(it);
	this->entity_cache.erase(id);
	this->sight_entities.erase(id);
	this->pop_entities.erase(id);
	this->invalidate_visibility();
	this->invalidate_economies();
	log::log(MSG(info) << "GameState: removed game entity " << id
	                   << " from index (" << this->game_entities.size()
	                   << " remaining)");
}

DiplomaticStance GameState::get_stance(player_id_t source, player_id_t target) const {
	if (source == target) {
		return DiplomaticStance::Self;
	}
	std::shared_lock lock{this->diplomacy_mutex};
	const auto found = this->diplomacy.find({source, target});
	return found == this->diplomacy.end() ? DiplomaticStance::Enemy : found->second;
}

bool GameState::are_allied(player_id_t a, player_id_t b) const {
	std::shared_lock lock{this->diplomacy_mutex};
	const auto outgoing = this->diplomacy.find({a, b});
	const auto incoming = this->diplomacy.find({b, a});
	return outgoing != this->diplomacy.end() and outgoing->second == DiplomaticStance::Ally
	   and incoming != this->diplomacy.end() and incoming->second == DiplomaticStance::Ally;
}

bool GameState::set_stance(player_id_t source, player_id_t target, DiplomaticStance stance, bool reciprocal) {
	if (source == target or stance == DiplomaticStance::Self
	    or not this->players.contains(source) or not this->players.contains(target)) {
		return false;
	}
	{
		std::unique_lock lock{this->diplomacy_mutex};
		this->diplomacy[{source, target}] = stance;
		if (reciprocal) {
			this->diplomacy[{target, source}] = stance;
		}
	}
	this->invalidate_visibility();
	++this->structure_epoch;
	return true;
}

void GameState::set_player_name(player_id_t player, std::string name) {
	this->player_names.insert_or_assign(player, std::move(name));
}

std::string GameState::get_player_name(player_id_t player) const {
	const auto found = this->player_names.find(player);
	if (found != this->player_names.end() and not found->second.empty()) {
		return found->second;
	}
	return player == 2 ? "Gaia" : ("Player " + std::to_string(player + 1));
}

std::shared_ptr<const VisibilitySnapshot> GameState::visibility(player_id_t player) const {
	std::shared_lock lock{this->visibility_mutex};
	const auto found = this->visibility_by_player.find(player);
	return found == this->visibility_by_player.end() ? nullptr : found->second;
}

bool GameState::can_see(player_id_t player, entity_id_t entity) const {
	const auto view = this->visibility(player);
	if (not view or view->contains(entity)) {
		return true;
	}
	const auto it = this->game_entities.find(entity);
	if (it == this->game_entities.end() or not it->second or not it->second->visible_in_fog
	    or not it->second->resource_spot) {
		return false;
	}
	if (it->second->is_dead() and not it->second->is_harvestable_carcass()) {
		return false;
	}
	const auto pos = it->second->try_get_component_as<component::Position>(component::component_t::POSITION);
	if (not pos) {
		return false;
	}
	const auto &keys = pos->get_positions().get_container();
	if (keys.begin() == keys.end()) {
		return false;
	}
	const auto point = std::prev(keys.end())->value;
	return view->at(static_cast<int64_t>(std::floor(point.ne.to_double())),
	                static_cast<int64_t>(std::floor(point.se.to_double())))
	    != TileVisibility::Unexplored;
}

PlayerEconomy GameState::player_economy(player_id_t player) const {
	std::shared_lock lock{this->economy_mutex};
	const auto found = this->player_economies.find(player);
	return found == this->player_economies.end() ? PlayerEconomy{} : found->second;
}

std::string GameState::action_feedback(player_id_t player) const {
	std::shared_lock lock{this->economy_mutex};
	const auto found = this->economy_feedback.find(player);
	return found == this->economy_feedback.end() ? std::string{} : found->second.message;
}

GameState::ActionFeedback GameState::action_feedback_event(player_id_t player) const {
	std::shared_lock lock{this->economy_mutex};
	const auto found = this->economy_feedback.find(player);
	return found == this->economy_feedback.end() ? ActionFeedback{} : found->second;
}

void GameState::set_action_feedback(player_id_t player, std::string message, bool is_error) {
	std::unique_lock lock{this->economy_mutex};
	this->economy_feedback.insert_or_assign(player, ActionFeedback{std::move(message), this->next_feedback_seq++, is_error});
}

void GameState::add_ground_marker(coord::phys3 position, bool is_rally, player_id_t owner) {
	std::unique_lock lock{this->economy_mutex};
	const auto now = std::chrono::steady_clock::now();
	if (this->ground_markers.size() >= 32) {
		this->ground_markers.erase(this->ground_markers.begin());
	}
	this->ground_markers.push_back(GroundMarker{position, now, is_rally, owner});
}

std::vector<GameState::GroundMarker> GameState::active_ground_markers(std::chrono::milliseconds max_age) {
	std::unique_lock lock{this->economy_mutex};
	const auto now = std::chrono::steady_clock::now();
	std::erase_if(this->ground_markers, [&](const GroundMarker &m) {
		return (now - m.created_at) >= max_age;
	});
	return this->ground_markers;
}

std::vector<PlayerScore> GameState::player_scores() const {
	std::shared_lock lock{this->economy_mutex};
	return this->scores;
}

void GameState::ensure_score_costs() {
	if (this->score_costs_initialized) {
		return;
	}
	const auto children = this->db_view->get_obj_children_all("engine.util.create.CreatableGameEntity");
	std::vector<nyan::fqon_t> names{children.begin(), children.end()};
	std::ranges::sort(names);
	for (const auto &name : names) {
		const auto option = this->db_view->get_object(name);
		this->score_costs.try_emplace(option.get_object("CreatableGameEntity.game_entity").get_name(),
		                              option.get_object("CreatableGameEntity.cost").get_name());
	}
	this->score_costs_initialized = true;
}

int64_t GameState::entity_score_value(const GameEntity &entity, player_id_t owner) {
	if (entity.definition.empty()) {
		return 0;
	}
	this->ensure_score_costs();
	const auto found = this->score_costs.find(entity.definition);
	if (found == this->score_costs.end()) {
		return 0; // Decorations and scenario-only objects have no production cost.
	}
	const auto view = this->get_player(owner)->get_db_view();
	const auto cost = view->get_object(found->second);
	if (not cost.extends("engine.util.cost.type.ResourceCost")) {
		return 0;
	}
	int64_t value = 0;
	for (const auto &entry : cost.get_set("ResourceCost.amount")) {
		const auto amount = view->get_object(std::dynamic_pointer_cast<nyan::ObjectValue>(entry.get_ptr())->get_name());
		const auto resource = amount.get_object("ResourceAmount.type").get_name();
		if (score::is_scored_resource(resource)) {
			value += api::get_nyan_int_or_float(amount, "ResourceAmount.amount");
		}
	}
	return value;
}

void GameState::record_enemy_loss(entity_id_t target, player_id_t killer, time::time_t at, bool killed) {
	const auto &entity = this->get_game_entity(target);
	const auto ownership = entity->try_get_component_as<component::Ownership>(component::component_t::OWNERSHIP);
	if (not ownership or not this->players.contains(killer)) {
		return;
	}
	const auto victim = ownership->get_owners().get(at);
	if (this->get_stance(killer, victim) == DiplomaticStance::Enemy
	    and not this->get_player(victim)->is_gaia and not this->get_player(killer)->is_gaia) {
		auto &ledger = this->get_player(killer)->score_ledger;
		ledger.destroyed_value += this->entity_score_value(*entity, victim);
		if (killed and not entity->has_component(component::component_t::BUILD)) {
			const auto live = entity->try_get_component_as<component::Live>(component::component_t::LIVE);
			if (live) {
				++ledger.units_killed;
				++this->get_player(victim)->score_ledger.units_lost;
				ledger.killed_hp += live->get_attribute_max("de2_base.data.util.attribute.types.Health").value_or(0);
			}
		}
		this->invalidate_economies();
	}
}

void GameState::set_population_limit(int64_t limit) {
	if (limit < 1) {
		throw Error{MSG(err) << "Population limit must be positive"};
	}
	this->population_limit = limit;
	this->invalidate_economies();
}

void GameState::update_player_economies(time::time_t at) {
	decltype(this->player_economies) next;
	for (const auto &[id, player] : this->players) {
		next.emplace(id, PlayerEconomy{
			.wood = player->get_resource("de2_base.data.util.resource.types.Wood"),
			.food = player->get_resource("de2_base.data.util.resource.types.Food"),
			.gold = player->get_resource("de2_base.data.util.resource.types.Gold"),
			.stone = player->get_resource("de2_base.data.util.resource.types.Stone"),
		});
	}
	this->ensure_score_costs();
	std::unordered_map<player_id_t, int64_t> investments;
	std::map<std::pair<player_id_t, nyan::fqon_t>, int64_t> values;
	for (const auto &[id, entity] : this->game_entities) {
		if (entity->is_dead()) {
			continue;
		}
		const bool counts_pop = entity->population_used != 0 or entity->population_provided != 0;
		const bool counts_score = not entity->definition.empty() and this->score_costs.contains(entity->definition);
		if (not counts_pop and not counts_score and not this->match_statistics) {
			continue;
		}
		const auto ownership = entity->try_get_component_as<component::Ownership>(component::component_t::OWNERSHIP);
		if (not ownership) {
			continue;
		}
		const auto owner = ownership->get_owners().get(at);
		const auto pit = this->players.find(owner);
		if (pit == this->players.end()) {
			continue;
		}
		const auto build = entity->try_get_component_as<component::Build>(component::component_t::BUILD);
		const bool finished = not build or not build->is_under_construction();
		auto &economy = next.at(owner);
		if (this->match_statistics and not pit->second->is_gaia) {
			const auto live = entity->try_get_component_as<component::Live>(component::component_t::LIVE);
			if (live) {
				economy.total_hp += std::max<int64_t>(0, live->get_attribute_value(at, "de2_base.data.util.attribute.types.Health").value_or(0));
			}
			if (not build and entity->has_component(component::component_t::ATTACK)
			    and entity->has_component(component::component_t::MOVE)
			    and not entity->has_component(component::component_t::GATHER)) {
				++economy.military_units;
			}
		}
		if (counts_pop) {
			economy.population += entity->population_used;
			if (finished) {
				economy.population_capacity += entity->population_provided;
			}
		}
		if (counts_score and finished and not pit->second->is_gaia) {
			const auto key = std::pair{owner, entity->definition};
			auto found = values.find(key);
			if (found == values.end()) {
				found = values.emplace(key, this->entity_score_value(*entity, owner)).first;
			}
			investments[owner] += found->second;
			if (this->match_statistics and build) {
				economy.building_value += found->second;
			}
		}
	}
	for (auto &[id, economy] : next) {
		economy.population_capacity = std::min(economy.population_capacity, this->population_limit);
	}
	std::vector<PlayerScore> ranking;
	for (const auto &[id, player] : this->players) {
		if (player->is_gaia) {
			continue;
		}
		const auto &economy = next.at(id);
		const auto view = this->visibility(id);
		const int64_t explored = view ? static_cast<int64_t>(view->explored_tiles) : 0;
		auto row = score::calculate(player->score_ledger,
		                            economy.wood + economy.food + economy.gold + economy.stone,
		                            investments[id], explored, view ? view->tiles.size() : 0);
		row.player = id;
		row.name = this->get_player_name(id);
		row.eliminated = player->is_eliminated();
		ranking.push_back(std::move(row));
	}
	std::ranges::sort(ranking, [](const auto &a, const auto &b) {
		return a.total != b.total ? a.total > b.total : a.player < b.player;
	});
	{
		std::unique_lock lock{this->economy_mutex};
		this->scores = std::move(ranking);
		this->player_economies = std::move(next);
	}
	this->economies_updated_at = at;
	this->population_dirty = false;
}

bool GameState::ensure_player_economies_updated(time::time_t at) {
	if (this->economies_updated_at and *this->economies_updated_at == at) {
		std::unique_lock lock{this->economy_mutex};
		for (const auto &[id, player] : this->players) {
			const auto found = this->player_economies.find(id);
			if (found != this->player_economies.end()) {
				found->second.wood = player->get_resource("de2_base.data.util.resource.types.Wood");
				found->second.food = player->get_resource("de2_base.data.util.resource.types.Food");
				found->second.gold = player->get_resource("de2_base.data.util.resource.types.Gold");
				found->second.stone = player->get_resource("de2_base.data.util.resource.types.Stone");
			}
		}
		return false;
	}
	this->update_player_economies(at);
	return true;
}

bool GameState::ensure_player_population_updated(time::time_t at) {
	if (not this->population_dirty) {
		std::unique_lock lock{this->economy_mutex};
		for (const auto &[id, player] : this->players) {
			const auto found = this->player_economies.find(id);
			if (found != this->player_economies.end()) {
				found->second.wood = player->get_resource("de2_base.data.util.resource.types.Wood");
				found->second.food = player->get_resource("de2_base.data.util.resource.types.Food");
				found->second.gold = player->get_resource("de2_base.data.util.resource.types.Gold");
				found->second.stone = player->get_resource("de2_base.data.util.resource.types.Stone");
			}
		}
		return false;
	}

	decltype(this->player_economies) next;
	for (const auto &[id, player] : this->players) {
		next.emplace(id, PlayerEconomy{
			.wood = player->get_resource("de2_base.data.util.resource.types.Wood"),
			.food = player->get_resource("de2_base.data.util.resource.types.Food"),
			.gold = player->get_resource("de2_base.data.util.resource.types.Gold"),
			.stone = player->get_resource("de2_base.data.util.resource.types.Stone"),
		});
	}
	for (const auto &[id, entity] : this->pop_entities) {
		if (entity->is_dead()) {
			continue;
		}
		auto &cached = this->entity_cache[id];
		if (not cached.owner) {
			cached.owner = entity->try_get_component_as<component::Ownership>(component::component_t::OWNERSHIP);
		}
		if (not cached.owner) {
			continue;
		}
		const auto owner = cached.owner->get_owners().get(at);
		const auto econ_it = next.find(owner);
		if (econ_it == next.end()) {
			continue;
		}
		const auto build = entity->try_get_component_as<component::Build>(component::component_t::BUILD);
		const bool finished = not build or not build->is_under_construction();
		econ_it->second.population += entity->population_used;
		if (finished) {
			econ_it->second.population_capacity += entity->population_provided;
		}
	}
	for (auto &[id, economy] : next) {
		economy.population_capacity = std::min(economy.population_capacity, this->population_limit);
	}
	{
		std::unique_lock lock{this->economy_mutex};
		if (this->match_statistics) {
			for (auto &[id, economy] : next) {
				if (const auto previous = this->player_economies.find(id); previous != this->player_economies.end()) {
					economy.total_hp = previous->second.total_hp;
					economy.military_units = previous->second.military_units;
					economy.building_value = previous->second.building_value;
				}
			}
		}
		this->player_economies = std::move(next);
	}
	this->population_dirty = false;
	return true;
}

void GameState::restore_exploration(std::map<player_id_t, VisibilitySnapshot> snapshots) {
	decltype(this->visibility_by_player) restored;
	for (auto &[player, snapshot] : snapshots) {
		if (not this->players.contains(player) or not this->map
		    or snapshot.width != this->map->get_size()[0] or snapshot.height != this->map->get_size()[1]
		    or snapshot.tiles.size() != snapshot.width * snapshot.height) {
			throw Error{MSG(err) << "Invalid restored exploration for player " << player};
		}
		snapshot.explored_tiles = static_cast<size_t>(std::ranges::count_if(snapshot.tiles, [](auto tile) {
			return tile != TileVisibility::Unexplored;
		}));
		restored.emplace(player, std::make_shared<VisibilitySnapshot>(std::move(snapshot)));
	}
	{
		std::unique_lock lock{this->visibility_mutex};
		this->visibility_by_player = std::move(restored);
	}
	this->invalidate_visibility();
	this->invalidate_economies();
}

bool GameState::ensure_visibility_updated(time::time_t at) {
	if (not this->fog_of_war or not this->map) {
		return false;
	}
	if (this->visibility_updated_at and *this->visibility_updated_at == at) {
		return false;
	}
	this->update_visibility(at);
	return true;
}

std::shared_ptr<VisibilitySnapshot> GameState::build_visibility_for_viewer(player_id_t viewer, time::time_t at) {
	const auto &size = this->map->get_size();
	auto snapshot = std::make_shared<VisibilitySnapshot>();
	snapshot->width = size[0];
	snapshot->height = size[1];

	auto resolve_cached = [](EntityComponentCache &entry) {
		if (not entry.pos) {
			entry.pos = entry.entity->try_get_component_as<component::Position>(component::component_t::POSITION);
		}
		if (not entry.owner) {
			entry.owner = entry.entity->try_get_component_as<component::Ownership>(component::component_t::OWNERSHIP);
		}
		return entry.pos != nullptr and entry.owner != nullptr;
	};

	if (this->no_fog_cheat or this->get_player(viewer)->is_resigned()) {
		snapshot->tiles.resize(size[0] * size[1], TileVisibility::Visible);
		snapshot->explored_tiles = snapshot->tiles.size();
		snapshot->entities.reserve(this->entity_cache.size());
		for (auto &[id, entry] : this->entity_cache) {
			const auto &entity = entry.entity;
			if ((entity->is_dead() and not entity->is_harvestable_carcass()) or entity->is_embarked()
			    or not resolve_cached(entry)) {
				continue;
			}
			const auto current = entry.pos->get_positions().get(at);
			const auto entity_owner = entry.owner->get_owners().get(at);
			snapshot->entities.push_back({id, entity_owner, current.ne.to_double(), current.se.to_double(), entity->is_relic()});
		}
		std::ranges::sort(snapshot->entities, {}, &VisibleEntity::id);
		return snapshot;
	}

	snapshot->tiles.resize(size[0] * size[1],
	                       this->reveal_map_cheat ? TileVisibility::Explored : TileVisibility::Unexplored);
	size_t explored = this->reveal_map_cheat ? snapshot->tiles.size() : 0;
	if (not this->reveal_map_cheat) {
		if (auto previous = this->visibility(viewer); previous
		    and previous->width == snapshot->width and previous->height == snapshot->height) {
			for (size_t idx = 0; idx < snapshot->tiles.size(); ++idx) {
				if (previous->tiles[idx] != TileVisibility::Unexplored) {
					snapshot->tiles[idx] = TileVisibility::Explored;
					++explored;
				}
			}
		}
	}

	for (const auto &[id, sight_entity] : this->sight_entities) {
		if (sight_entity->is_dead() or sight_entity->is_embarked() or sight_entity->line_of_sight <= 0) {
			continue;
		}
		auto cache_it = this->entity_cache.find(id);
		if (cache_it == this->entity_cache.end() or not resolve_cached(cache_it->second)) {
			continue;
		}
		const auto src_owner = cache_it->second.owner->get_owners().get(at);
		const bool contributes = src_owner == viewer
		                      or (this->share_allied_vision and this->are_allied(viewer, src_owner));
		if (not contributes) {
			continue;
		}
		const auto current = cache_it->second.pos->get_positions().get(at);
		const double x = current.ne.to_double();
		const double y = current.se.to_double();
		const double radius = std::min(sight_entity->line_of_sight, std::hypot(size[0], size[1]));
		const double radius_squared = radius * radius;
		const auto x0 = std::max<int64_t>(0, std::floor(x - radius));
		const auto y0 = std::max<int64_t>(0, std::floor(y - radius));
		const auto x1 = std::min<int64_t>(size[0] - 1, std::floor(x + radius));
		const auto y1 = std::min<int64_t>(size[1] - 1, std::floor(y + radius));
		// Compare tile centers in map units so a diagonal tile is only
		// revealed if it lies inside the same radius as a cardinal tile.
		for (auto row = y0; row <= y1; ++row) {
			for (auto col = x0; col <= x1; ++col) {
				const double dx = col + 0.5 - x;
				const double dy = row + 0.5 - y;
				if (dx * dx + dy * dy <= radius_squared) {
					auto &tile = snapshot->tiles[row * size[0] + col];
					if (tile == TileVisibility::Unexplored) {
						++explored;
					}
					tile = TileVisibility::Visible;
				}
			}
		}
		if (x >= 0 and y >= 0 and x < size[0] and y < size[1]) {
			auto &tile = snapshot->tiles[static_cast<size_t>(y) * size[0] + static_cast<size_t>(x)];
			if (tile == TileVisibility::Unexplored) {
				++explored;
			}
			tile = TileVisibility::Visible;
		}
	}
	snapshot->explored_tiles = explored;

	for (auto &[id, entry] : this->entity_cache) {
		const auto &entity = entry.entity;
		const bool alive = not entity->is_dead();
		if ((not alive and not entity->is_harvestable_carcass()) or entity->is_embarked()
		    or not resolve_cached(entry)) {
			continue;
		}
		const auto current = entry.pos->get_positions().get(at);
		const double mx = current.ne.to_double();
		const double my = current.se.to_double();
		const auto owner = entry.owner->get_owners().get(at);
		if ((alive and owner == viewer)
		    or snapshot->at(std::floor(mx), std::floor(my)) == TileVisibility::Visible) {
			snapshot->entities.push_back({id, owner, mx, my, entity->is_relic()});
		}
	}
	std::ranges::sort(snapshot->entities, {}, &VisibleEntity::id);
	return snapshot;
}

void GameState::update_visibility_for_player(player_id_t viewer, time::time_t at) {
	if (not this->fog_of_war or not this->map) {
		return;
	}
	const auto pit = this->players.find(viewer);
	if (pit == this->players.end() or pit->second->is_gaia) {
		return;
	}
	auto snapshot = this->build_visibility_for_viewer(viewer, at);
	{
		std::unique_lock lock{this->visibility_mutex};
		this->visibility_by_player.insert_or_assign(viewer, std::move(snapshot));
	}
	this->player_visibility_updated_at[viewer] = at;
	this->economies_updated_at.reset();
}

bool GameState::ensure_visibility_for_player(player_id_t viewer, time::time_t at, time::time_t max_age) {
	if (not this->fog_of_war or not this->map) {
		return false;
	}
	if (const auto found = this->player_visibility_updated_at.find(viewer);
	    found != this->player_visibility_updated_at.end()
	    and at >= found->second and at - found->second <= max_age
	    and this->visibility(viewer) != nullptr) {
		return false;
	}
	this->update_visibility_for_player(viewer, at);
	return true;
}

void GameState::update_visibility(time::time_t at) {
	if (not this->fog_of_war or not this->map) {
		return;
	}
	struct SightSource {
		VisibleEntity entity;
		double radius;
		bool alive;
	};
	std::vector<SightSource> sources;
	sources.reserve(this->entity_cache.size());
	std::unordered_map<player_id_t, std::vector<size_t>> sight_by_owner;
	for (auto &[id, entry] : this->entity_cache) {
		const auto &entity = entry.entity;
		const bool alive = not entity->is_dead();
		if ((not alive and not entity->is_harvestable_carcass()) or entity->is_embarked()) {
			continue;
		}
		if (not entry.pos) {
			entry.pos = entity->try_get_component_as<component::Position>(component::component_t::POSITION);
		}
		if (not entry.owner) {
			entry.owner = entity->try_get_component_as<component::Ownership>(component::component_t::OWNERSHIP);
		}
		if (entry.pos and entry.owner) {
			const auto current = entry.pos->get_positions().get(at);
			const auto entity_owner = entry.owner->get_owners().get(at);
			if (alive and entity->line_of_sight > 0) {
				sight_by_owner[entity_owner].push_back(sources.size());
			}
			sources.push_back({{id, entity_owner, current.ne.to_double(), current.se.to_double()},
			                   entity->line_of_sight, alive});
		}
	}

	const auto &size = this->map->get_size();
	decltype(this->visibility_by_player) next;
	for (const auto &[viewer, player] : this->players) {
		if (player->is_gaia) {
			continue;
		}
		auto snapshot = std::make_shared<VisibilitySnapshot>();
		snapshot->width = size[0];
		snapshot->height = size[1];
		if (this->no_fog_cheat or player->is_resigned()) {
			snapshot->tiles.resize(size[0] * size[1], TileVisibility::Visible);
			snapshot->explored_tiles = snapshot->tiles.size();
			for (const auto &source : sources) {
				snapshot->entities.push_back(source.entity);
			}
			std::ranges::sort(snapshot->entities, {}, &VisibleEntity::id);
			next.emplace(viewer, std::move(snapshot));
			continue;
		}
		snapshot->tiles.resize(size[0] * size[1],
		                       this->reveal_map_cheat ? TileVisibility::Explored : TileVisibility::Unexplored);
		size_t explored = this->reveal_map_cheat ? snapshot->tiles.size() : 0;
		if (not this->reveal_map_cheat) {
			if (auto previous = this->visibility(viewer); previous
			    and previous->width == snapshot->width and previous->height == snapshot->height) {
				for (size_t idx = 0; idx < snapshot->tiles.size(); ++idx) {
					if (previous->tiles[idx] != TileVisibility::Unexplored) {
						snapshot->tiles[idx] = TileVisibility::Explored;
						++explored;
					}
				}
			}
		}
		for (const auto &[src_owner, indices] : sight_by_owner) {
			const bool contributes = src_owner == viewer
			                      or (this->share_allied_vision and this->are_allied(viewer, src_owner));
			if (not contributes) {
				continue;
			}
			for (const size_t source_idx : indices) {
				const auto &source = sources[source_idx];
				const auto [id, owner, x, y, is_relic_marker] = source.entity;
				(void)id;
				(void)owner;
				(void)is_relic_marker;
				const double radius = std::min(source.radius, std::hypot(size[0], size[1]));
				const double radius_squared = radius * radius;
				const auto x0 = std::max<int64_t>(0, std::floor(x - radius));
				const auto y0 = std::max<int64_t>(0, std::floor(y - radius));
				const auto x1 = std::min<int64_t>(size[0] - 1, std::floor(x + radius));
				const auto y1 = std::min<int64_t>(size[1] - 1, std::floor(y + radius));
				// Compare tile centers in map units so a diagonal tile is only
				// revealed if it lies inside the same radius as a cardinal tile.
				for (auto row = y0; row <= y1; ++row) {
					for (auto col = x0; col <= x1; ++col) {
						const double dx = col + 0.5 - x;
						const double dy = row + 0.5 - y;
						if (dx * dx + dy * dy <= radius_squared) {
							auto &tile = snapshot->tiles[row * size[0] + col];
							if (tile == TileVisibility::Unexplored) {
								++explored;
							}
							tile = TileVisibility::Visible;
						}
					}
				}
				if (x >= 0 and y >= 0 and x < size[0] and y < size[1]) {
					auto &tile = snapshot->tiles[static_cast<size_t>(y) * size[0] + static_cast<size_t>(x)];
					if (tile == TileVisibility::Unexplored) {
						++explored;
					}
					tile = TileVisibility::Visible;
				}
			}
		}
		snapshot->explored_tiles = explored;
		for (const auto &source : sources) {
			const auto &marker = source.entity;
			if ((source.alive and marker.owner == viewer)
			    or snapshot->at(std::floor(marker.x), std::floor(marker.y)) == TileVisibility::Visible) {
				snapshot->entities.push_back(marker);
			}
		}
		std::ranges::sort(snapshot->entities, {}, &VisibleEntity::id);
		next.emplace(viewer, std::move(snapshot));
	}
	{
		std::unique_lock lock{this->visibility_mutex};
		this->visibility_by_player = std::move(next);
	}
	this->visibility_updated_at = at;
	for (const auto &[viewer, player] : this->players) {
		if (not player->is_gaia) {
			this->player_visibility_updated_at[viewer] = at;
		}
	}
	this->economies_updated_at.reset();
}

void GameState::register_named_entity(const nyan::fqon_t &instance_fqon,
                                      entity_id_t id) {
	this->named_entities[instance_fqon] = id;
}

std::optional<entity_id_t> GameState::get_entity_id_by_instance(
	const nyan::fqon_t &instance_fqon) const {
	auto it = this->named_entities.find(instance_fqon);
	if (it == this->named_entities.end()) {
		return std::nullopt;
	}
	return it->second;
}

const std::unordered_map<nyan::fqon_t, entity_id_t> &GameState::get_named_entities() const {
	return this->named_entities;
}

void GameState::clear_named_entities() {
	this->named_entities.clear();
}

const std::unordered_map<entity_id_t, std::shared_ptr<GameEntity>> &GameState::get_game_entities() const {
	return this->game_entities;
}

const std::shared_ptr<Player> &GameState::get_player(player_id_t id) const {
	if (!this->players.contains(id)) [[unlikely]] {
		throw Error(MSG(err) << "Player with ID " << id << " does not exist");
	}
	return this->players.at(id);
}

const std::unordered_map<player_id_t, std::shared_ptr<Player>> &GameState::get_players() const {
	return this->players;
}

const std::shared_ptr<Map> &GameState::get_map() const {
	return this->map;
}

const std::shared_ptr<assets::ModManager> &GameState::get_mod_manager() const {
	return this->mod_manager;
}

void GameState::set_mod_manager(const std::shared_ptr<assets::ModManager> &mod_manager) {
	this->mod_manager = mod_manager;
}

MarketPriceState GameState::get_market_state() const {
	{
		std::shared_lock lock{this->market_mutex};
		if (this->market_initialized) {
			return this->market_state;
		}
	}
	std::unique_lock lock{this->market_mutex};
	if (not this->market_initialized) {
		MarketPriceState init;
		if (this->db_view) {
			try {
				const auto read_price = [&](const char *fqon, int64_t fallback) -> int64_t {
					const auto obj = this->db_view->get_object(fqon);
					return std::llround(obj.get_float("ExchangeRate.base_price") * 100.0);
				};
				init.food_price = read_price("de2_base.data.util.resource.market_trading.MarketFoodExchangeRate", 100);
				init.wood_price = read_price("de2_base.data.util.resource.market_trading.MarketWoodExchangeRate", 100);
				init.stone_price = read_price("de2_base.data.util.resource.market_trading.MarketStoneExchangeRate", 130);
				const auto buy_pool = this->db_view->get_object("de2_base.data.util.resource.market_trading.MarketBuyExchangePool");
				init.base_fee = std::max(0.0, buy_pool.get_float("ExchangeMode.fee_multiplier") - 1.0);
				const auto price_mode = this->db_view->get_object("de2_base.data.util.resource.market_trading.MarketBuyPriceMode");
				init.price_step = std::max<int64_t>(1, std::llround(price_mode.get_float("Dynamic.change_value") * 100.0));
				init.min_price = std::max<int64_t>(1, std::llround(price_mode.get_float("Dynamic.min_price") * 100.0));
				init.max_price = std::max<int64_t>(init.min_price, std::llround(price_mode.get_float("Dynamic.max_price") * 100.0));
				this->market_initialized = true;
			}
			catch (...) {
				// Leave initialized=false when assets have not loaded market_trading yet.
			}
		}
		this->market_state = init;
	}
	return this->market_state;
}

void GameState::set_market_state(const MarketPriceState &next) {
	std::unique_lock lock{this->market_mutex};
	this->market_state = next;
	this->market_initialized = true;
}

TributeLedger GameState::get_tribute_ledger() const {
	std::shared_lock lock{this->tribute_mutex};
	return this->tribute_ledger;
}

void GameState::record_tribute(const TributeRecord &rec) {
	std::unique_lock lock{this->tribute_mutex};
	this->tribute_ledger.history.push_back(rec);
}

void GameState::set_tribute_ledger(const TributeLedger &ledger) {
	std::unique_lock lock{this->tribute_mutex};
	this->tribute_ledger = ledger;
}

void GameState::attach_renderer(const std::shared_ptr<renderer::RenderFactory> &rf) {
	std::unique_lock lock{this->projectile_mutex};
	this->render_factory = rf;
}

std::shared_ptr<renderer::RenderFactory> GameState::get_render_factory() const {
	std::shared_lock lock{this->projectile_mutex};
	return this->render_factory;
}

uint64_t GameState::add_projectile(ActiveProjectile projectile) {
	std::unique_lock lock{this->projectile_mutex};
	const uint64_t pid = this->next_projectile_id++;
	projectile.id = pid;
	this->active_projectiles.emplace(pid, std::move(projectile));
	return pid;
}

void GameState::remove_projectile(uint64_t id) {
	std::unique_lock lock{this->projectile_mutex};
	this->active_projectiles.erase(id);
}

std::vector<ActiveProjectile> GameState::get_active_projectiles(time::time_t at) const {
	std::shared_lock lock{this->projectile_mutex};
	std::vector<ActiveProjectile> out;
	out.reserve(this->active_projectiles.size());
	for (const auto &[id, proj] : this->active_projectiles) {
		if (proj.impact_time >= at) {
			out.push_back(proj);
		}
	}
	return out;
}

} // namespace openage::gamestate
