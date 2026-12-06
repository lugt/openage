// Copyright 2026 the openage authors. See copying.md for legal info.

#include "gather.h"

#include "error/error.h"
#include "gamestate/component/types.h"


namespace openage::gamestate::component {

component_t Gather::get_type() const {
	return component_t::GATHER;
}

GatherCargo Gather::get_cargo() const {
	std::lock_guard lock{this->cargo_mutex};
	return this->cargo;
}

void Gather::set_cargo(GatherCargo cargo) {
	std::lock_guard lock{this->cargo_mutex};
	this->cargo = std::move(cargo);
}

void Gather::cancel_order() {
	++this->order;
	this->target_spot_id = 0;
	this->target_resource.clear();
	this->last_spot_pos.reset();
}

void Gather::add_ability(const nyan::Object &ability) {
	for (const auto &value : ability.get_set("Gather.targets")) {
		auto ref = std::dynamic_pointer_cast<nyan::ObjectValue>(value.get_ptr());
		this->abilities.emplace(ref->get_name(), ability);
	}
}

const nyan::Object *Gather::find_ability(const nyan::fqon_t &spot) const {
	auto found = this->abilities.find(spot);
	if (found != this->abilities.end()) {
		return &found->second;
	}
	if (this->abilities.empty()) {
		return nullptr;
	}
	const auto view = this->get_ability().get_view();
	const auto definition = view->get_object(spot);
	const nyan::Object *result = nullptr;
	nyan::fqon_t selected;
	for (const auto &[target, ability] : this->abilities) {
		if (not definition.extends(target)) {
			continue;
		}
		if (result and view->get_object(selected).extends(target)) {
			continue;
		}
		if (result and not view->get_object(target).extends(selected)) {
			throw Error{MSG(err) << "Ambiguous gather targets for resource spot " << spot};
		}
		selected = target;
		result = &ability;
	}
	return result;
}

void Gather::add_spec(const nyan::fqon_t &spot, GatherSpec spec) {
	this->specs.insert_or_assign(spot, std::move(spec));
}

std::optional<GatherSpec> Gather::find_spec(const nyan::fqon_t &spot) const {
	if (const auto *ability = this->find_ability(spot)) {
		GatherSpec spec;
		spec.rate = ability->get_object("Gather.gather_rate").get_float("ResourceRate.rate");
		const auto container = ability->get_object("Gather.container");
		spec.capacity = container.get_int("ResourceContainer.max_amount");
		spec.container = container.get_name();
		if (container.has("ResourceContainer.resource")) {
			spec.resource = container.get_object("ResourceContainer.resource").get_name();
		}
		spec.ability = *ability;
		return spec;
	}
	if (const auto found = this->specs.find(spot); found != this->specs.end()) {
		return found->second;
	}
	const auto view = this->get_ability().get_view();
	try {
		const auto definition = view->get_object(spot);
		std::optional<GatherSpec> result;
		nyan::fqon_t selected;
		for (const auto &[target, spec] : this->specs) {
			if (not definition.extends(target)) {
				continue;
			}
			if (result and view->get_object(selected).extends(target)) {
				continue;
			}
			selected = target;
			result = spec;
		}
		return result;
	}
	catch (...) {
		return std::nullopt;
	}
}

} // namespace openage::gamestate::component
