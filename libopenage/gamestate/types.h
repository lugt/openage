// Copyright 2023-2023 the openage authors. See copying.md for legal info.

#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include <nyan/nyan.h>

namespace openage::gamestate {

/**
 * Game entity IDs.
 */
using entity_id_t = uint64_t;

/**
 * Player IDs.
 */
using player_id_t = uint64_t;

/** Cumulative resource values; live assets and exploration are derived from the world. */
struct ScoreLedger {
	int64_t destroyed_value = 0;
	int64_t research_value = 0;
	int64_t units_killed = 0;
	int64_t units_lost = 0;
	int64_t killed_hp = 0;
	bool operator==(const ScoreLedger &) const = default;
};

/** Lifecycle state of a non-Gaia player. */
enum class PlayerStatus : uint8_t {
	Active = 0,
	Resigned = 1,
	Defeated = 2,
};

/** Tradeable commodities in the global Market exchange. */
enum class MarketCommodity : uint8_t {
	Food = 0,
	Wood = 1,
	Stone = 2,
};

/** Global Market commodity prices (expressed as Gold per 100 units before fees). */
struct MarketPriceState {
	int64_t food_price = 100;
	int64_t wood_price = 100;
	int64_t stone_price = 130;
	int64_t min_price = 30;
	int64_t max_price = 9990;
	int64_t price_step = 3;
	int64_t lot_size = 100;
	double base_fee = 0.30;
	double guilds_fee = 0.15;

	int64_t price_for(MarketCommodity commodity) const {
		switch (commodity) {
		case MarketCommodity::Food: return this->food_price;
		case MarketCommodity::Wood: return this->wood_price;
		case MarketCommodity::Stone: return this->stone_price;
		}
		return this->food_price;
	}

	void set_price(MarketCommodity commodity, int64_t price) {
		switch (commodity) {
		case MarketCommodity::Food: this->food_price = price; break;
		case MarketCommodity::Wood: this->wood_price = price; break;
		case MarketCommodity::Stone: this->stone_price = price; break;
		}
	}

	bool operator==(const MarketPriceState &) const = default;
};

/** Completed tribute transaction between players. */
struct TributeRecord {
	player_id_t sender = 0;
	player_id_t receiver = 0;
	nyan::fqon_t resource;
	int64_t amount_received = 0;
	int64_t tax_paid = 0;
	double at_seconds = 0.0;
	bool operator==(const TributeRecord &) const = default;
};

/** Ledger of diplomatic and scenario tributes for scoring and triggers. */
struct TributeLedger {
	std::vector<TributeRecord> history;

	int64_t total_sent(player_id_t sender) const {
		int64_t total = 0;
		for (const auto &entry : this->history) {
			if (entry.sender == sender) {
				total += entry.amount_received;
			}
		}
		return total;
	}

	int64_t total_sent_to(player_id_t sender, player_id_t receiver, const nyan::fqon_t &resource = {}) const {
		int64_t total = 0;
		for (const auto &entry : this->history) {
			if (entry.sender == sender and entry.receiver == receiver
			    and (resource.empty() or entry.resource == resource)) {
				total += entry.amount_received;
			}
		}
		return total;
	}

	int64_t total_received(player_id_t receiver) const {
		int64_t total = 0;
		for (const auto &entry : this->history) {
			if (entry.receiver == receiver) {
				total += entry.amount_received;
			}
		}
		return total;
	}
};

/** Immutable score row published by the simulation for presentation. */
struct PlayerScore {
	player_id_t player = 0;
	std::string name;
	int64_t military = 0;
	int64_t economy = 0;
	int64_t technology = 0;
	int64_t total = 0;
	bool eliminated = false;
	bool operator==(const PlayerScore &) const = default;
};

struct PlayerEconomy {
	int64_t wood = 0;
	int64_t food = 0;
	int64_t gold = 0;
	int64_t stone = 0;
	int64_t population = 0;
	int64_t population_capacity = 0;
	int64_t military_units = 0;
	int64_t total_hp = 0;
	int64_t building_value = 0;

	bool operator==(const PlayerEconomy &) const = default;
};

/**
 * Per-slot configuration passed into \p Game at construction.
 *
 * Carries the FQON of the nyan PlayerSetup (== civ) the slot will use.
 * Other slot fields (color, team, AI flag, ...) are deliberately omitted
 * here: they are useful for full RTS matchmaking but the tutorial only
 * needs the civ choice to demonstrate A4's civ-patch application path.
 * Future expansion is additive - extend the struct without breaking
 * existing call sites.
 */
struct PlayerDescriptor {
	/**
	 * Fully-qualified nyan object name of the PlayerSetup the slot
	 * initialises with, e.g. "data.civ.britons.britons".
	 *
	 * If empty, the slot is created without applying any civ patches or
	 * starting resources. (Useful for debug-only observer slots; production
	 * code should always populate this.)
	 */
	nyan::fqon_t player_setup_fqon;
};

} // namespace openage::gamestate
