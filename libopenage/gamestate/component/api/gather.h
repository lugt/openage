// Copyright 2026 the openage authors. See copying.md for legal info.

#pragma once

#include <optional>
#include <unordered_map>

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

	uint64_t order{0};
	int64_t carried_amount{0};
	nyan::fqon_t carried_resource;
	nyan::fqon_t carried_container;
	entity_id_t target_spot_id{0};
	uint32_t retry_count{0};

private:
	std::unordered_map<nyan::fqon_t, nyan::Object> abilities;
	std::unordered_map<nyan::fqon_t, GatherSpec> specs;
};

} // namespace openage::gamestate::component
