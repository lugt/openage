// Copyright 2026+ the openage authors. See copying.md for legal info.

module;

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <deque>
#include <limits>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "coord/tile.h"
#include "gamestate/api/terrain.h"
#include "gamestate/component/api/move.h"
#include "gamestate/component/types.h"
#include "gamestate/game_entity.h"
#include "gamestate/map.h"
#include "gamestate/terrain.h"
#include "gamestate/terrain_chunk.h"
#include "gamestate/terrain_tile.h"
#include "gamestate/visibility.h"
#include "testing/testing.h"

export module openage.gamestate.island_map;

import nyan;

export namespace openage::gamestate::island_map {

enum class TerrainTypeFlag : uint8_t {
	None = 0,
	Land = 1 << 0,
	Water = 1 << 1,
	Beach = 1 << 2,
	Shallow = 1 << 3,
	Ice = 1 << 4,
	Farm = 1 << 5,
};

constexpr uint8_t to_mask(TerrainTypeFlag flag) {
	return static_cast<uint8_t>(flag);
}

constexpr bool has_flag(uint8_t mask, TerrainTypeFlag flag) {
	return (mask & to_mask(flag)) != 0;
}

/** Per-tile passability, terrain classification, and connected component membership. */
struct TileInfo {
	bool land_passable = false;
	bool water_passable = false;
	bool is_water_tile = false;
	bool is_land_tile = false;
	bool is_shallow_or_beach = false;
	uint8_t terrain_flags = 0;
	int32_t land_component = -1;
	int32_t water_component = -1;
};

/** Connected land island or water body discovered on the terrain grid. */
struct RegionInfo {
	int32_t id = -1;
	bool is_water = false;
	size_t tile_count = 0;
	double centroid_x = 0.0;
	double centroid_y = 0.0;
	int min_x = 0;
	int min_y = 0;
	int max_x = 0;
	int max_y = 0;
	std::vector<coord::tile> coastal_tiles;
	std::vector<int32_t> adjacent_regions;
};

/** Pair of adjacent land and water tiles connecting a water body to a land island. */
struct LandingZone {
	coord::tile land_tile{0, 0};
	coord::tile water_tile{0, 0};
	int32_t land_island = -1;
	int32_t water_body = -1;
};

/** Per-island discovery summary optionally filtered by player fog-of-war state. */
struct IslandDiscovery {
	int32_t island_id = -1;
	size_t total_tiles = 0;
	size_t explored_tiles = 0;
	size_t visible_tiles = 0;
	bool discovered = false;
	bool coastal_seen = false;
	std::vector<int32_t> adjacent_water_bodies;
};

/** True for naval and flying units that can cross deep water. */
bool can_unit_traverse_water(GameEntity &entity) {
	const auto path_type = entity.get_path_type();
	return path_type.ends_with(".Water") or path_type.ends_with(".Air");
}

/** True for ground and flying units that can move on land tiles. */
bool can_unit_traverse_land(GameEntity &entity) {
	const auto path_type = entity.get_path_type();
	return path_type.ends_with(".Land") or path_type.ends_with(".Air");
}

/**
 * Connected-component land/water topology graph and shoreline analyzer.
 *
 * Uses 4-connectivity so component reachability matches deterministic A* grid traversal
 * that disallows cutting corners diagonally across impassable tiles.
 */
class IslandMap {
public:
	static std::shared_ptr<const IslandMap> build_from_tiles(size_t width, size_t height, std::vector<TileInfo> tiles) {
		auto map = std::make_shared<IslandMap>();
		map->width_ = width;
		map->height_ = height;
		map->tiles_ = std::move(tiles);
		if (map->tiles_.size() != width * height or width == 0 or height == 0) {
			return map;
		}
		for (auto &tile : map->tiles_) {
			tile.land_component = -1;
			tile.water_component = -1;
		}

		constexpr std::array<std::pair<int, int>, 4> dirs{{{1, 0}, {-1, 0}, {0, 1}, {0, -1}}};
		auto build_components = [&](bool water_mode) {
			std::vector<RegionInfo> regions;
			const int w = static_cast<int>(width);
			const int h = static_cast<int>(height);
			std::deque<std::pair<int, int>> queue;

			for (int y = 0; y < h; ++y) {
				for (int x = 0; x < w; ++x) {
					auto &start = map->tiles_[static_cast<size_t>(y) * width + static_cast<size_t>(x)];
					const bool passable = water_mode ? start.water_passable : start.land_passable;
					int32_t &comp = water_mode ? start.water_component : start.land_component;
					if (not passable or comp >= 0) {
						continue;
					}
					const int32_t region_id = static_cast<int32_t>(regions.size());
					comp = region_id;
					RegionInfo region;
					region.id = region_id;
					region.is_water = water_mode;
					region.min_x = x;
					region.min_y = y;
					region.max_x = x;
					region.max_y = y;
					double sum_x = 0.0;
					double sum_y = 0.0;

					queue.emplace_back(x, y);
					while (not queue.empty()) {
						const auto [cx, cy] = queue.front();
						queue.pop_front();
						++region.tile_count;
						sum_x += static_cast<double>(cx) + 0.5;
						sum_y += static_cast<double>(cy) + 0.5;
						region.min_x = std::min(region.min_x, cx);
						region.min_y = std::min(region.min_y, cy);
						region.max_x = std::max(region.max_x, cx);
						region.max_y = std::max(region.max_y, cy);

						for (const auto [dx, dy] : dirs) {
							const int nx = cx + dx;
							const int ny = cy + dy;
							if (nx < 0 or ny < 0 or nx >= w or ny >= h) {
								continue;
							}
							auto &neighbor = map->tiles_[static_cast<size_t>(ny) * width + static_cast<size_t>(nx)];
							const bool next_passable = water_mode ? neighbor.water_passable : neighbor.land_passable;
							int32_t &next_comp = water_mode ? neighbor.water_component : neighbor.land_component;
							if (next_passable and next_comp < 0) {
								next_comp = region_id;
								queue.emplace_back(nx, ny);
							}
						}
					}
					if (region.tile_count > 0) {
						region.centroid_x = sum_x / static_cast<double>(region.tile_count);
						region.centroid_y = sum_y / static_cast<double>(region.tile_count);
					}
					regions.push_back(std::move(region));
				}
			}
			return regions;
		};

		map->land_islands_ = build_components(false);
		map->water_bodies_ = build_components(true);

		std::vector<std::set<int32_t>> land_adj(map->land_islands_.size());
		std::vector<std::set<int32_t>> water_adj(map->water_bodies_.size());

		const int w = static_cast<int>(width);
		const int h = static_cast<int>(height);
		for (int y = 0; y < h; ++y) {
			for (int x = 0; x < w; ++x) {
				const auto &tile = map->tiles_[static_cast<size_t>(y) * width + static_cast<size_t>(x)];
				if (tile.land_component >= 0 and tile.water_component >= 0) {
					land_adj[static_cast<size_t>(tile.land_component)].insert(tile.water_component);
					water_adj[static_cast<size_t>(tile.water_component)].insert(tile.land_component);
					map->land_islands_[static_cast<size_t>(tile.land_component)].coastal_tiles.push_back(coord::tile{x, y});
					map->water_bodies_[static_cast<size_t>(tile.water_component)].coastal_tiles.push_back(coord::tile{x, y});
					continue;
				}
				if (tile.land_component >= 0) {
					bool coastal = false;
					for (const auto [dx, dy] : dirs) {
						const int nx = x + dx;
						const int ny = y + dy;
						if (nx < 0 or ny < 0 or nx >= w or ny >= h) {
							continue;
						}
						const auto &neighbor = map->tiles_[static_cast<size_t>(ny) * width + static_cast<size_t>(nx)];
						if (neighbor.water_component >= 0) {
							coastal = true;
							land_adj[static_cast<size_t>(tile.land_component)].insert(neighbor.water_component);
						}
					}
					if (coastal) {
						map->land_islands_[static_cast<size_t>(tile.land_component)].coastal_tiles.push_back(coord::tile{x, y});
					}
				}
				if (tile.water_component >= 0) {
					bool coastal = false;
					for (const auto [dx, dy] : dirs) {
						const int nx = x + dx;
						const int ny = y + dy;
						if (nx < 0 or ny < 0 or nx >= w or ny >= h) {
							continue;
						}
						const auto &neighbor = map->tiles_[static_cast<size_t>(ny) * width + static_cast<size_t>(nx)];
						if (neighbor.land_component >= 0) {
							coastal = true;
							water_adj[static_cast<size_t>(tile.water_component)].insert(neighbor.land_component);
						}
					}
					if (coastal) {
						map->water_bodies_[static_cast<size_t>(tile.water_component)].coastal_tiles.push_back(coord::tile{x, y});
					}
				}
			}
		}

		for (size_t i = 0; i < map->land_islands_.size(); ++i) {
			map->land_islands_[i].adjacent_regions.assign(land_adj[i].begin(), land_adj[i].end());
		}
		for (size_t i = 0; i < map->water_bodies_.size(); ++i) {
			map->water_bodies_[i].adjacent_regions.assign(water_adj[i].begin(), water_adj[i].end());
		}

		return map;
	}

	static std::shared_ptr<const IslandMap> build(const Terrain &terrain) {
		const auto &size = terrain.get_size();
		const size_t width = size[0];
		const size_t height = size[1];
		std::vector<TileInfo> tiles(width * height);
		if (width == 0 or height == 0) {
			return build_from_tiles(width, height, std::move(tiles));
		}

		std::unordered_map<nyan::fqon_t, TileInfo> template_cache;
		auto classify = [&](const nyan::Object &terrain_obj) -> const TileInfo & {
			const auto fqon = terrain_obj.get_name();
			if (const auto it = template_cache.find(fqon); it != template_cache.end()) {
				return it->second;
			}
			TileInfo info;
			info.land_passable = true;
			info.water_passable = false;

			const auto costs = api::APITerrain::get_path_costs(terrain_obj);
			for (const auto &[path_type, cost] : costs) {
				if (path_type.ends_with(".Land")) {
					info.land_passable = cost < 255;
				}
				else if (path_type.ends_with(".Water")) {
					info.water_passable = cost < 255;
				}
			}

			for (const auto &tag : api::APITerrain::get_terrain_types(terrain_obj)) {
				if (tag.ends_with(".Land")) {
					info.terrain_flags |= to_mask(TerrainTypeFlag::Land);
				}
				else if (tag.ends_with(".Water")) {
					info.terrain_flags |= to_mask(TerrainTypeFlag::Water);
				}
				else if (tag.ends_with(".Beach")) {
					info.terrain_flags |= to_mask(TerrainTypeFlag::Beach);
				}
				else if (tag.ends_with(".Shallow")) {
					info.terrain_flags |= to_mask(TerrainTypeFlag::Shallow);
				}
				else if (tag.ends_with(".Ice")) {
					info.terrain_flags |= to_mask(TerrainTypeFlag::Ice);
				}
				else if (tag.ends_with(".Farm")) {
					info.terrain_flags |= to_mask(TerrainTypeFlag::Farm);
				}
			}

			info.is_water_tile = has_flag(info.terrain_flags, TerrainTypeFlag::Water)
			                  or (info.water_passable and not info.land_passable);
			info.is_shallow_or_beach = has_flag(info.terrain_flags, TerrainTypeFlag::Shallow)
			                        or has_flag(info.terrain_flags, TerrainTypeFlag::Beach)
			                        or has_flag(info.terrain_flags, TerrainTypeFlag::Ice)
			                        or (info.land_passable and info.water_passable);
			info.is_land_tile = has_flag(info.terrain_flags, TerrainTypeFlag::Land)
			                 or (info.land_passable and not info.water_passable);

			return template_cache.emplace(fqon, info).first->second;
		};

		for (const auto &chunk : terrain.get_chunks()) {
			const auto extent = chunk->get_size();
			const auto offset = chunk->get_offset();
			for (size_t ly = 0; ly < extent[1]; ++ly) {
				for (size_t lx = 0; lx < extent[0]; ++lx) {
					const size_t gx = static_cast<size_t>(offset.ne) + lx;
					const size_t gy = static_cast<size_t>(offset.se) + ly;
					if (gx < width and gy < height) {
						tiles[gy * width + gx] = classify(chunk->get_tile(ly * extent[0] + lx).terrain);
					}
				}
			}
		}

		return build_from_tiles(width, height, std::move(tiles));
	}

	static std::shared_ptr<const IslandMap> for_map(const Map &map) {
		if (auto cached = map.get_island_map_cache()) {
			return std::static_pointer_cast<const IslandMap>(std::move(cached));
		}
		std::shared_ptr<const IslandMap> built;
		if (const auto &terrain = map.get_terrain()) {
			built = build(*terrain);
		}
		else {
			built = std::make_shared<IslandMap>();
		}
		map.set_island_map_cache(built);
		return built;
	}

	size_t width() const { return this->width_; }
	size_t height() const { return this->height_; }

	bool in_bounds(int x, int y) const {
		return x >= 0 and y >= 0
		   and static_cast<size_t>(x) < this->width_
		   and static_cast<size_t>(y) < this->height_;
	}

	const TileInfo *tile_at(int x, int y) const {
		if (not this->in_bounds(x, y)) {
			return nullptr;
		}
		return &this->tiles_[static_cast<size_t>(y) * this->width_ + static_cast<size_t>(x)];
	}

	int32_t land_island_at(int x, int y) const {
		const auto *tile = this->tile_at(x, y);
		return tile ? tile->land_component : -1;
	}

	int32_t water_body_at(int x, int y) const {
		const auto *tile = this->tile_at(x, y);
		return tile ? tile->water_component : -1;
	}

	bool same_land_island(coord::tile a, coord::tile b) const {
		const int32_t ca = this->land_island_at(static_cast<int>(a.ne), static_cast<int>(a.se));
		const int32_t cb = this->land_island_at(static_cast<int>(b.ne), static_cast<int>(b.se));
		return ca >= 0 and ca == cb;
	}

	bool same_water_body(coord::tile a, coord::tile b) const {
		const int32_t ca = this->water_body_at(static_cast<int>(a.ne), static_cast<int>(a.se));
		const int32_t cb = this->water_body_at(static_cast<int>(b.ne), static_cast<int>(b.se));
		return ca >= 0 and ca == cb;
	}

	const std::vector<RegionInfo> &land_islands() const { return this->land_islands_; }
	const std::vector<RegionInfo> &water_bodies() const { return this->water_bodies_; }

	/** True when at least two meaningful land islands and navigable water separate them. */
	bool is_island_map(size_t min_island_tiles = 16) const {
		if (this->water_bodies_.empty()) {
			return false;
		}
		size_t substantial = 0;
		for (const auto &island : this->land_islands_) {
			if (island.tile_count >= min_island_tiles) {
				++substantial;
			}
		}
		return substantial >= 2;
	}

	/** Return sorted water body IDs touching both \p island_a and \p island_b. */
	std::vector<int32_t> shared_water_bodies(int32_t island_a, int32_t island_b) const {
		std::vector<int32_t> shared;
		if (island_a < 0 or island_b < 0
		    or static_cast<size_t>(island_a) >= this->land_islands_.size()
		    or static_cast<size_t>(island_b) >= this->land_islands_.size()) {
			return shared;
		}
		const auto &adj_a = this->land_islands_[static_cast<size_t>(island_a)].adjacent_regions;
		const auto &adj_b = this->land_islands_[static_cast<size_t>(island_b)].adjacent_regions;
		std::ranges::set_intersection(adj_a, adj_b, std::back_inserter(shared));
		return shared;
	}

	/** Find coastal (land_tile, water_tile) landing pairs connecting \p water_body_id and \p target_island_id. */
	std::vector<LandingZone> find_landing_zones(int32_t water_body_id, int32_t target_island_id) const {
		std::vector<LandingZone> zones;
		if (target_island_id < 0 or static_cast<size_t>(target_island_id) >= this->land_islands_.size()
		    or water_body_id < 0 or static_cast<size_t>(water_body_id) >= this->water_bodies_.size()) {
			return zones;
		}
		constexpr std::array<std::pair<int, int>, 4> dirs{{{1, 0}, {-1, 0}, {0, 1}, {0, -1}}};
		const auto &island = this->land_islands_[static_cast<size_t>(target_island_id)];
		for (const auto &land_tile : island.coastal_tiles) {
			const int lx = static_cast<int>(land_tile.ne);
			const int ly = static_cast<int>(land_tile.se);
			const auto *ltile = this->tile_at(lx, ly);
			if (not ltile) {
				continue;
			}
			if (ltile->water_component == water_body_id) {
				// Shallows/beach tile acts directly as both land and water access; prefer bordering open water if present.
				bool found_neighbor = false;
				for (const auto [dx, dy] : dirs) {
					const auto *nb = this->tile_at(lx + dx, ly + dy);
					if (nb and nb->water_component == water_body_id and nb->is_water_tile) {
						zones.push_back({land_tile, coord::tile{lx + dx, ly + dy}, target_island_id, water_body_id});
						found_neighbor = true;
						break;
					}
				}
				if (not found_neighbor) {
					zones.push_back({land_tile, land_tile, target_island_id, water_body_id});
				}
				continue;
			}
			for (const auto [dx, dy] : dirs) {
				const auto *nb = this->tile_at(lx + dx, ly + dy);
				if (nb and nb->water_component == water_body_id) {
					zones.push_back({land_tile, coord::tile{lx + dx, ly + dy}, target_island_id, water_body_id});
					break;
				}
			}
		}
		std::ranges::sort(zones, [](const LandingZone &a, const LandingZone &b) {
			return std::tuple{a.land_tile.ne, a.land_tile.se, a.water_tile.ne, a.water_tile.se}
			     < std::tuple{b.land_tile.ne, b.land_tile.se, b.water_tile.ne, b.water_tile.se};
		});
		return zones;
	}

	/** Find navigable shoreline water tiles on \p island_id suitable for placing a Dock. */
	std::vector<coord::tile> find_dock_sites(
		int32_t island_id,
		std::optional<int32_t> preferred_water_body = std::nullopt) const {
		std::vector<coord::tile> sites;
		if (island_id < 0 or static_cast<size_t>(island_id) >= this->land_islands_.size()) {
			return sites;
		}
		constexpr std::array<std::pair<int, int>, 4> dirs{{{1, 0}, {-1, 0}, {0, 1}, {0, -1}}};
		std::set<std::pair<int, int>> seen;
		const auto &island = this->land_islands_[static_cast<size_t>(island_id)];
		for (const auto &land_tile : island.coastal_tiles) {
			const int lx = static_cast<int>(land_tile.ne);
			const int ly = static_cast<int>(land_tile.se);
			for (const auto [dx, dy] : dirs) {
				const int wx = lx + dx;
				const int wy = ly + dy;
				const auto *wtile = this->tile_at(wx, wy);
				if (not wtile or not wtile->water_passable or (not wtile->is_water_tile and not wtile->is_shallow_or_beach)) {
					continue;
				}
				if (preferred_water_body and wtile->water_component != *preferred_water_body) {
					continue;
				}
				bool has_water_neighbor = false;
				for (const auto [nx_d, ny_d] : dirs) {
					const auto *wnb = this->tile_at(wx + nx_d, wy + ny_d);
					if (wnb and wnb->water_passable) {
						has_water_neighbor = true;
						break;
					}
				}
				if (has_water_neighbor and seen.emplace(wx, wy).second) {
					sites.push_back(coord::tile{wx, wy});
				}
			}
		}
		return sites;
	}

	/** Compute player-relative island exploration and coastline discovery from fog-of-war state. */
	std::vector<IslandDiscovery> detect_islands_for_player(const VisibilitySnapshot *visibility) const {
		std::vector<IslandDiscovery> result;
		result.reserve(this->land_islands_.size());
		for (const auto &island : this->land_islands_) {
			IslandDiscovery entry;
			entry.island_id = island.id;
			entry.total_tiles = island.tile_count;
			entry.adjacent_water_bodies = island.adjacent_regions;
			if (not visibility or visibility->width != this->width_ or visibility->height != this->height_) {
				entry.explored_tiles = island.tile_count;
				entry.visible_tiles = island.tile_count;
				entry.discovered = island.tile_count > 0;
				entry.coastal_seen = not island.coastal_tiles.empty();
			}
			else {
				for (const auto &ct : island.coastal_tiles) {
					if (visibility->at(ct.ne, ct.se) != TileVisibility::Unexplored) {
						entry.coastal_seen = true;
						break;
					}
				}
			}
			result.push_back(std::move(entry));
		}
		if (visibility and visibility->width == this->width_ and visibility->height == this->height_) {
			for (size_t y = 0; y < this->height_; ++y) {
				for (size_t x = 0; x < this->width_; ++x) {
					const auto &tile = this->tiles_[y * this->width_ + x];
					if (tile.land_component < 0) {
						continue;
					}
					const auto vis = visibility->at(static_cast<int64_t>(x), static_cast<int64_t>(y));
					if (vis == TileVisibility::Unexplored) {
						continue;
					}
					auto &entry = result[static_cast<size_t>(tile.land_component)];
					++entry.explored_tiles;
					if (vis == TileVisibility::Visible) {
						++entry.visible_tiles;
					}
					entry.discovered = true;
				}
			}
		}
		return result;
	}

private:
	size_t width_ = 0;
	size_t height_ = 0;
	std::vector<TileInfo> tiles_;
	std::vector<RegionInfo> land_islands_;
	std::vector<RegionInfo> water_bodies_;
};

namespace tests {

/** Verify connected land islands, water bodies, shallows, landing zones, dock sites, and fog discovery. */
void topology_and_detection() {
	constexpr size_t W = 16;
	constexpr size_t H = 12;
	auto make_water = [] {
		TileInfo t;
		t.water_passable = true;
		t.is_water_tile = true;
		t.terrain_flags = to_mask(TerrainTypeFlag::Water);
		return t;
	};
	auto make_land = [] {
		TileInfo t;
		t.land_passable = true;
		t.is_land_tile = true;
		t.terrain_flags = to_mask(TerrainTypeFlag::Land);
		return t;
	};
	auto make_shallows = [] {
		TileInfo t;
		t.land_passable = true;
		t.water_passable = true;
		t.is_shallow_or_beach = true;
		t.terrain_flags = to_mask(TerrainTypeFlag::Shallow);
		return t;
	};

	std::vector<TileInfo> grid(W * H, make_water());
	// Island A (west): [1..5] x [1..9] = 45 tiles
	for (size_t y = 1; y <= 9; ++y) {
		for (size_t x = 1; x <= 5; ++x) {
			grid[y * W + x] = make_land();
		}
	}
	// Island B (east): [10..14] x [2..8] = 35 tiles
	for (size_t y = 2; y <= 8; ++y) {
		for (size_t x = 10; x <= 14; ++x) {
			grid[y * W + x] = make_land();
		}
	}
	// Inland pond inside Island A at (3, 5) — isolated from the outer ocean
	grid[5 * W + 3] = make_water();
	// Shallow bridge on row 5 from x=6..7 extending off Island A
	grid[5 * W + 6] = make_shallows();
	grid[5 * W + 7] = make_shallows();

	const auto topo = IslandMap::build_from_tiles(W, H, grid);
	TESTEQUALS(topo->is_island_map(16), true);
	TESTEQUALS(topo->land_islands().size(), static_cast<size_t>(2));
	TESTEQUALS(topo->water_bodies().size(), static_cast<size_t>(2));

	const int32_t island_a = topo->land_island_at(2, 2);
	const int32_t island_b = topo->land_island_at(12, 5);
	TESTEQUALS(island_a >= 0, true);
	TESTEQUALS(island_b >= 0, true);
	TESTEQUALS(island_a != island_b, true);
	// Shallows stay connected to Island A and the ocean
	TESTEQUALS(topo->same_land_island({2, 2}, {7, 5}), true);
	TESTEQUALS(topo->same_land_island({2, 2}, {12, 5}), false);

	const int32_t ocean = topo->water_body_at(0, 0);
	const int32_t pond = topo->water_body_at(3, 5);
	TESTEQUALS(ocean >= 0 and pond >= 0 and ocean != pond, true);
	TESTEQUALS(topo->same_water_body({0, 0}, {8, 5}), true);
	TESTEQUALS(topo->same_water_body({0, 0}, {7, 5}), true);
	TESTEQUALS(topo->same_water_body({0, 0}, {3, 5}), false);

	const auto shared = topo->shared_water_bodies(island_a, island_b);
	TESTEQUALS(shared.size(), static_cast<size_t>(1));
	TESTEQUALS(shared.front(), ocean);

	const auto landing = topo->find_landing_zones(ocean, island_b);
	TESTEQUALS(landing.empty(), false);
	TESTEQUALS(landing.front().land_island, island_b);
	TESTEQUALS(landing.front().water_body, ocean);

	const auto docks = topo->find_dock_sites(island_a, ocean);
	TESTEQUALS(docks.empty(), false);

	VisibilitySnapshot vis;
	vis.width = W;
	vis.height = H;
	vis.tiles.assign(W * H, TileVisibility::Unexplored);
	vis.tiles[2 * W + 2] = TileVisibility::Visible;
	vis.tiles[2 * W + 10] = TileVisibility::Explored;
	const auto discovery = topo->detect_islands_for_player(&vis);
	TESTEQUALS(discovery.size(), static_cast<size_t>(2));
	TESTEQUALS(discovery[static_cast<size_t>(island_a)].visible_tiles, static_cast<size_t>(1));
	TESTEQUALS(discovery[static_cast<size_t>(island_a)].coastal_seen, false);
	TESTEQUALS(discovery[static_cast<size_t>(island_b)].discovered, true);
	TESTEQUALS(discovery[static_cast<size_t>(island_b)].coastal_seen, true);
}

} // namespace tests

} // namespace openage::gamestate::island_map
