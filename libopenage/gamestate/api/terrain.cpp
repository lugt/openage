// Copyright 2023-2024 the openage authors. See copying.md for legal info.

#include "terrain.h"

#include <memory>
#include <unordered_map>
#include <unordered_set>

#include "error/error.h"
#include "gamestate/api/util.h"
#include "pathfinding/definitions.h"

import nyan;


namespace openage::gamestate::api {

bool APITerrain::is_terrain(const nyan::Object &obj) {
	return obj.extends("engine.util.terrain.Terrain");
}

const std::string APITerrain::get_terrain_path(const nyan::Object &terrain) {
	nyan::Object terrain_texture_obj = terrain.get_object("Terrain.terrain_graphic");
	std::string terrain_path = terrain_texture_obj.get_file("Terrain.sprite");

	return resolve_file_path(terrain, terrain_path);
}

const std::unordered_map<nyan::fqon_t, int> APITerrain::get_path_costs(const nyan::Object &terrain) {
	std::unordered_map<nyan::fqon_t, int> result;

	nyan::dict_t path_costs = terrain.get_dict("Terrain.path_costs");
	for (const auto &pair : path_costs) {
		auto key = std::dynamic_pointer_cast<nyan::ObjectValue>(pair.first.get_ptr());
		auto value = std::dynamic_pointer_cast<nyan::Int>(pair.second.get_ptr());
		ENSURE(key and value, "Expected a path type and integer cost in " << terrain.get_name() << ".path_costs");
		ENSURE(value->get() >= path::COST_MIN and value->get() <= path::COST_IMPASSABLE,
		       "Terrain " << terrain.get_name() << " has invalid path cost " << value->get()
		                  << " for " << key->get_name());

		result.emplace(key->get_name(), value->get());
	}

	return result;
}

std::unordered_set<nyan::fqon_t> APITerrain::get_terrain_types(const nyan::Object &terrain) {
	std::unordered_set<nyan::fqon_t> result;
	if (not terrain.has("Terrain.types")) {
		return result;
	}
	for (const auto &entry : terrain.get_set("Terrain.types")) {
		if (auto ref = std::dynamic_pointer_cast<nyan::ObjectValue>(entry.get_ptr())) {
			result.insert(ref->get_name());
		}
	}
	return result;
}

} // namespace openage::gamestate::api
