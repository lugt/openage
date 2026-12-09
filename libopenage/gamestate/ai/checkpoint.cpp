// Copyright 2026+ the openage authors. See copying.md for legal info.

module;

#include <bit>
#include <cmath>
#include <concepts>
#include <cstdint>
#include <deque>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "coord/phys.h"
#include "coord/tile.h"
#include "error/error.h"
#include "gamestate/types.h"
#include "time/time.h"

export module openage.gamestate.ai.checkpoint;

import openage.gamestate.save_container;

export namespace openage::gamestate::ai {

/** Re-key controller memory to the entities recreated by the save loader. */
template <typename V>
void remap_checkpoint_keys(std::map<entity_id_t, V> &memory, const std::map<entity_id_t, entity_id_t> &ids) {
	std::map<entity_id_t, V> restored;
	for (auto &[id, value] : memory) {
		if (const auto found = ids.find(id); found != ids.end()) {
			restored.emplace(found->second, std::move(value));
		}
	}
	memory = std::move(restored);
}

/** Portable, ordered encoding for value fields owned by AI controllers. */
template <bool Reading>
class CheckpointArchive {
public:
	static constexpr bool reading = Reading;

	explicit CheckpointArchive(std::string_view input = {}, time::time_t shift = time::TIME_ZERO) :
		input{input}, shift{shift} {}

	void rebase_milliseconds(int64_t &value) const {
		const auto raw = this->shift.get_raw_value();
		const auto unit = time::time_t{1}.get_raw_value();
		value = shifted(value, (raw / unit) * 1000 + (raw % unit) * 1000 / unit);
	}

	template <typename... T>
	void operator()(T &... fields) {
		(this->field(fields), ...);
	}

	std::string finish() {
		ENSURE(this->input.empty(), "Trailing AI checkpoint data");
		return std::move(this->output);
	}

private:
	static int64_t shifted(int64_t value, int64_t delta) {
		ENSURE((delta <= 0 or value <= std::numeric_limits<int64_t>::max() - delta)
		           and (delta >= 0 or value >= std::numeric_limits<int64_t>::min() - delta),
		       "Invalid runtime checkpoint time");
		return value + delta;
	}
	template <typename T>
	static T make_value() {
		if constexpr (std::same_as<T, coord::phys3>) {
			return {0, 0, 0};
		}
		else if constexpr (std::same_as<T, coord::tile>) {
			return {0, 0};
		}
		else if constexpr (requires { typename T::first_type; typename T::second_type; }) {
			return {make_value<typename T::first_type>(), make_value<typename T::second_type>()};
		}
		else {
			return {};
		}
	}

	template <std::integral T>
	void field(T &value) {
		if constexpr (std::same_as<std::remove_const_t<T>, bool>) {
			uint8_t encoded = value;
			this->field(encoded);
			ENSURE(encoded <= 1, "Invalid AI checkpoint flag");
			if constexpr (Reading) {
				value = encoded != 0;
			}
		}
		else {
			using wire_t = std::conditional_t<std::is_signed_v<T>, int64_t, uint64_t>;
			if constexpr (Reading) {
				const auto encoded = save_container::read_integer<wire_t>(this->input);
				ENSURE(std::in_range<T>(encoded), "AI checkpoint integer outside its range");
				value = static_cast<T>(encoded);
			}
			else {
				save_container::write_integer(this->output, static_cast<wire_t>(value));
			}
		}
	}

	template <typename T>
	requires std::is_enum_v<T>
	void field(T &value) {
		auto encoded = static_cast<std::underlying_type_t<T>>(value);
		this->field(encoded);
		if constexpr (Reading) {
			value = static_cast<T>(encoded);
		}
	}

	void field(std::string &value) {
		auto size = value.size();
		this->field(size);
		if constexpr (Reading) {
			value = save_container::take(this->input, size);
		}
		else {
			this->output += value;
		}
	}

	void field(double &value) {
		auto bits = std::bit_cast<uint64_t>(value);
		this->field(bits);
		if constexpr (Reading) {
			value = std::bit_cast<double>(bits);
			ENSURE(std::isfinite(value), "Non-finite AI checkpoint number");
		}
	}

	void field(coord::tile &value) { (*this)(value.ne, value.se); }

	void field(time::time_t &value) {
		auto raw = value.get_raw_value();
		this->field(raw);
		if constexpr (Reading) {
			value = time::time_t::from_raw_value(shifted(raw, this->shift.get_raw_value()));
		}
	}

	void field(coord::phys3 &value) {
		auto ne = value.ne.get_raw_value();
		auto se = value.se.get_raw_value();
		auto up = value.up.get_raw_value();
		(*this)(ne, se, up);
		if constexpr (Reading) {
			value = {coord::phys_t::from_raw_value(ne), coord::phys_t::from_raw_value(se), coord::phys_t::from_raw_value(up)};
		}
	}

	template <typename T, typename U>
	void field(std::pair<T, U> &value) {
		(*this)(value.first, value.second);
	}

	template <typename T>
	void field(std::optional<T> &value) {
		bool present = value.has_value();
		this->field(present);
		if constexpr (Reading) {
			value.reset();
			if (present) {
				value.emplace(make_value<T>());
			}
		}
		if (present) {
			this->field(*value);
		}
	}

	template <typename C>
	void sequence(C &value) {
		auto size = value.size();
		this->field(size);
		if constexpr (Reading) {
			ENSURE(size <= this->input.size(), "Invalid AI checkpoint collection length");
			value.clear();
			while (size-- > 0) {
				auto item = make_value<typename C::value_type>();
				this->field(item);
				value.push_back(std::move(item));
			}
		}
		else {
			for (auto &item : value) {
				this->field(item);
			}
		}
	}

	template <typename T>
	void field(std::vector<T> &value) {
		this->sequence(value);
	}

	template <typename T>
	void field(std::deque<T> &value) {
		this->sequence(value);
	}

	template <typename T>
	void field(std::set<T> &value) {
		std::vector<T> ordered(value.begin(), value.end());
		this->sequence(ordered);
		if constexpr (Reading) {
			value = {ordered.begin(), ordered.end()};
			ENSURE(value.size() == ordered.size(), "Duplicate AI checkpoint set entry");
		}
	}

	template <typename K, typename V>
	void field(std::map<K, V> &value) {
		std::vector<std::pair<K, V>> ordered(value.begin(), value.end());
		this->sequence(ordered);
		if constexpr (Reading) {
			value = {ordered.begin(), ordered.end()};
			ENSURE(value.size() == ordered.size(), "Duplicate AI checkpoint map entry");
		}
	}

	template <typename T>
	requires requires(T &value, CheckpointArchive &ar) { value.checkpoint(ar); }
	void field(T &value) {
		value.checkpoint(*this);
	}

	std::string_view input;
	time::time_t shift;
	std::string output;
};

} // namespace openage::gamestate::ai
