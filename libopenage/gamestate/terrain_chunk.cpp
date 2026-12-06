// Copyright 2018-2024 the openage authors. See copying.md for legal info.

#include "terrain_chunk.h"


namespace openage::gamestate {

TerrainChunk::TerrainChunk(const util::Vector2s size,
                           const coord::tile_delta offset,
                           const std::vector<TerrainTile> &&tiles) :
	size{size},
	offset{offset},
	tiles{std::move(tiles)} {
	if (this->size[0] > MAX_CHUNK_WIDTH || this->size[1] > MAX_CHUNK_HEIGHT) {
		throw Error(MSG(err) << "Terrain chunk size exceeds maximum size: "
		                     << this->size[0] << "x" << this->size[1] << " > "
		                     << MAX_CHUNK_WIDTH << "x" << MAX_CHUNK_HEIGHT);
	}
	ENSURE(this->tiles.size() == this->size[0] * this->size[1],
	       "Terrain chunk tile count " << this->tiles.size() << " does not match size " << this->size);
}

void TerrainChunk::set_render_entity(const std::shared_ptr<renderer::terrain::RenderEntity> &entity) {
	this->render_entity = entity;
}

const util::Vector2s &TerrainChunk::get_size() const {
	return this->size;
}

const coord::tile_delta &TerrainChunk::get_offset() const {
	return this->offset;
}

const std::vector<TerrainTile> &TerrainChunk::get_tiles() const {
	return this->tiles;
}

const TerrainTile &TerrainChunk::get_tile(size_t idx) const {
	return this->tiles.at(idx);
}

const TerrainTile &TerrainChunk::get_tile(const coord::tile &pos) const {
	ENSURE(pos.ne >= 0 and pos.se >= 0
	           and static_cast<size_t>(pos.ne) < this->size[0]
	           and static_cast<size_t>(pos.se) < this->size[1],
	       "Tile (" << pos.ne << ", " << pos.se << ") is out of bounds for chunk " << this->size);
	return this->get_tile(pos.ne + pos.se * this->size[0]);
}

void TerrainChunk::render_update(const time::time_t &time, std::span<const float> corner_heights,
                                 std::span<const std::string> terrain_halo) {
	if (this->render_entity != nullptr) {
		// TODO: Update individual tiles instead of the whole chunk
		std::vector<std::pair<terrain_elevation_t, std::string>> tiles;
		tiles.reserve(this->tiles.size());
		for (const auto &tile : this->tiles) {
			tiles.emplace_back(tile.elevation, tile.terrain_asset_path);
		}

		this->render_entity->update(this->size,
		                            tiles,
		                            time,
		                            corner_heights,
		                            terrain_halo);
	}
}

} // namespace openage::gamestate
