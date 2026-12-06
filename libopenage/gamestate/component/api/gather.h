// Copyright 2026 the openage authors. See copying.md for legal info.

#pragma once

#include <mutex>
#include <optional>
#include <unordered_map>

#include "coord/phys.h"
#include "gamestate/component/api_component.h"
#include "gamestate/component/types.h"
#include "gamestate/types.h"


namespace openage::gamestate::component {

/** Decoded or synthetic resource-gathering parameters for a resource spot. */
struct GatherSpec {
	double rate = 0.0;
	int64_t capacity = 0;
	nyan::fqon_t resource;
	nyan::fqon_t container;
	std::optional<nyan::Object> ability;
};

/** Resources in transit to a drop site. */
struct GatherCargo {
	int64_t amount = 0;
	nyan::fqon_t resource;
	nyan::fqon_t container;
};

/**
 * Gather abilities keyed by the resource spot they target. A unit may have
 * several abilities with different collection speeds and carrying capacities.
 */
class Gather final : public APIComponent {
public:
	using APIComponent::APIComponent;

	component_t get_type() const override;
	void add_ability(const nyan::Object &ability);
	const nyan::Object *find_ability(const nyan::fqon_t &spot) const;
	void add_spec(const nyan::fqon_t &spot, GatherSpec spec);
	std::optional<GatherSpec> find_spec(const nyan::fqon_t &spot) const;
	GatherCargo get_cargo() const;
	void set_cargo(GatherCargo cargo);
	void cancel_order();

	uint64_t order{0};
	entity_id_t target_spot_id{0};
	nyan::fqon_t target_resource;
	std::optional<coord::phys3> last_spot_pos;
	uint32_t retry_count{0};

private:
	mutable std::mutex cargo_mutex;
	GatherCargo cargo;
	std::unordered_map<nyan::fqon_t, nyan::Object> abilities;
	std::unordered_map<nyan::fqon_t, GatherSpec> specs;
};

} // namespace openage::gamestate::component
