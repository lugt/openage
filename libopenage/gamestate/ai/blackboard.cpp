// Copyright 2026+ the openage authors. See copying.md for legal info.

module;

#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "coord/phys.h"
#include "coord/tile.h"
#include "error/error.h"
#include "gamestate/component/api/build.h"
#include "gamestate/component/api/gather.h"
#include "gamestate/component/types.h"
#include "gamestate/event/economy_action.h"
#include "gamestate/game_entity.h"
#include "gamestate/player.h"
#include "gamestate/types.h"
#include "log/log.h"
#include "time/time.h"

export module openage.gamestate.ai.blackboard;

import nyan;
import openage.gamestate.ai.types;

export namespace openage::gamestate::ai {

inline constexpr std::string_view FOOD_FQON = "de2_base.data.util.resource.types.Food";
inline constexpr std::string_view WOOD_FQON = "de2_base.data.util.resource.types.Wood";
inline constexpr std::string_view GOLD_FQON = "de2_base.data.util.resource.types.Gold";
inline constexpr std::string_view STONE_FQON = "de2_base.data.util.resource.types.Stone";

inline constexpr std::string_view FEUDAL_AGE_FQON = "de2_base.data.tech.generic.feudal_age.feudal_age.FeudalAge";
inline constexpr std::string_view CASTLE_AGE_FQON = "de2_base.data.tech.generic.castle_age.castle_age.CastleAge";
inline constexpr std::string_view IMPERIAL_AGE_FQON = "de2_base.data.tech.generic.imperial_age.imperial_age.ImperialAge";

struct Stockpile {
	int64_t food = 0;
	int64_t wood = 0;
	int64_t gold = 0;
	int64_t stone = 0;

	template <typename Archive>
	void checkpoint(Archive &ar) {
		ar(this->food, this->wood, this->gold, this->stone);
	}

	bool fits(const Stockpile &need) const {
		return this->food >= need.food and this->wood >= need.wood
		   and this->gold >= need.gold and this->stone >= need.stone;
	}

	int64_t sum() const {
		return this->food + this->wood + this->gold + this->stone;
	}
};

Stockpile stockpile_of(const Player &player) {
	return Stockpile{
		.food = player.get_resource(nyan::fqon_t{FOOD_FQON}),
		.wood = player.get_resource(nyan::fqon_t{WOOD_FQON}),
		.gold = player.get_resource(nyan::fqon_t{GOLD_FQON}),
		.stone = player.get_resource(nyan::fqon_t{STONE_FQON}),
	};
}

Stockpile stockpile_from_cost(const std::map<nyan::fqon_t, int64_t> &cost) {
	Stockpile result;
	for (const auto &[res, amount] : cost) {
		if (res == FOOD_FQON) {
			result.food += amount;
		}
		else if (res == WOOD_FQON) {
			result.wood += amount;
		}
		else if (res == GOLD_FQON) {
			result.gold += amount;
		}
		else if (res == STONE_FQON) {
			result.stone += amount;
		}
	}
	return result;
}

enum class UnitRole {
	Villager,
	Infantry,
	AntiCavalry,
	Archer,
	Skirmisher,
	Cavalry,
	Siege,
	Monk,
	Fortification,
	EconomyBuilding,
	MilitaryBuilding,
	Other,
};

UnitRole classify_definition(std::string_view fqon) {
	if (fqon.ends_with(".Villager")) {
		return UnitRole::Villager;
	}
	if (fqon.ends_with(".Spearman") or fqon.ends_with(".Pikeman") or fqon.ends_with(".Helbardier")) {
		return UnitRole::AntiCavalry;
	}
	if (fqon.ends_with(".Militia") or fqon.ends_with(".Swordsman") or fqon.ends_with(".Longswordsman")
	    or fqon.ends_with(".TwoHandedSwordsman") or fqon.ends_with(".Champion")) {
		return UnitRole::Infantry;
	}
	if (fqon.ends_with(".Skirmisher") or fqon.ends_with(".EliteSkirmisher")
	    or fqon.ends_with(".ImperialSkirmisher")) {
		return UnitRole::Skirmisher;
	}
	if (fqon.ends_with(".Archer") or fqon.ends_with(".Crossbowman") or fqon.ends_with(".Arbalest")) {
		return UnitRole::Archer;
	}
	if (fqon.ends_with(".ScoutCavalry") or fqon.ends_with(".LightCavalry") or fqon.ends_with(".Hussar")
	    or fqon.ends_with(".Knight") or fqon.ends_with(".Chevalier") or fqon.ends_with(".Paladin")
	    or fqon.ends_with(".CamelRider") or fqon.ends_with(".CamelScout")) {
		return UnitRole::Cavalry;
	}
	if (fqon.ends_with(".Ram") or fqon.ends_with(".CappedRam") or fqon.ends_with(".SiegeRam")
	    or fqon.ends_with(".Mangonel") or fqon.ends_with(".Onager") or fqon.ends_with(".SiegeOnager")
	    or fqon.ends_with(".Scorpion") or fqon.ends_with(".HeavyScorpion") or fqon.ends_with(".Trebuchet")) {
		return UnitRole::Siege;
	}
	if (fqon.ends_with(".Monk")) {
		return UnitRole::Monk;
	}
	if (fqon.ends_with(".Castle") or fqon.ends_with(".Tower") or fqon.ends_with(".WatchTower")
	    or fqon.ends_with(".GuardTower") or fqon.ends_with(".Keep")
	    or fqon.ends_with(".BombardTower") or fqon.ends_with(".TownCenter")) {
		return UnitRole::Fortification;
	}
	if (fqon.ends_with(".House") or fqon.ends_with(".Mill") or fqon.ends_with(".LumberCamp")
	    or fqon.ends_with(".MiningCamp") or fqon.ends_with(".Farm")
	    or fqon.ends_with(".Blacksmith") or fqon.ends_with(".Market") or fqon.ends_with(".University")) {
		return UnitRole::EconomyBuilding;
	}
	if (fqon.ends_with(".Barracks") or fqon.ends_with(".ArcheryRange") or fqon.ends_with(".Stable")
	    or fqon.ends_with(".SiegeWorkshop") or fqon.ends_with(".Monastery")) {
		return UnitRole::MilitaryBuilding;
	}
	return UnitRole::Other;
}

bool is_combat_role(UnitRole role) {
	return role == UnitRole::Infantry or role == UnitRole::AntiCavalry or role == UnitRole::Archer
	    or role == UnitRole::Skirmisher or role == UnitRole::Cavalry or role == UnitRole::Siege;
}

enum class AgePhase {
	Dark = 0,
	DarkToFeudal,
	Feudal,
	FeudalToCastle,
	Castle,
	CastleToImperial,
	Imperial,
};

std::string_view age_phase_name(AgePhase phase) {
	switch (phase) {
	case AgePhase::Dark:
		return "dark";
	case AgePhase::DarkToFeudal:
		return "dark_to_feudal";
	case AgePhase::Feudal:
		return "feudal";
	case AgePhase::FeudalToCastle:
		return "feudal_to_castle";
	case AgePhase::Castle:
		return "castle";
	case AgePhase::CastleToImperial:
		return "castle_to_imperial";
	case AgePhase::Imperial:
		return "imperial";
	}
	return "dark";
}

AgePhase detect_age_phase(const Player &player,
                          const event::EconomyActionHandler &production,
                          player_id_t pid) {
	const nyan::fqon_t imp{IMPERIAL_AGE_FQON};
	const nyan::fqon_t cas{CASTLE_AGE_FQON};
	const nyan::fqon_t feu{FEUDAL_AGE_FQON};
	if (player.has_researched(imp)) {
		return AgePhase::Imperial;
	}
	if (production.is_research_queued(pid, imp)) {
		return AgePhase::CastleToImperial;
	}
	if (player.has_researched(cas)) {
		return AgePhase::Castle;
	}
	if (production.is_research_queued(pid, cas)) {
		return AgePhase::FeudalToCastle;
	}
	if (player.has_researched(feu)) {
		return AgePhase::Feudal;
	}
	if (production.is_research_queued(pid, feu)) {
		return AgePhase::DarkToFeudal;
	}
	return AgePhase::Dark;
}

struct ThreatSummary {
	int64_t own_military = 0;
	int64_t own_siege = 0;
	int64_t own_workers = 0;
	int64_t enemy_military = 0;
	int64_t enemy_cavalry = 0;
	int64_t enemy_archers = 0;
	int64_t enemy_infantry = 0;
	int64_t enemy_siege = 0;
	int64_t enemy_fortifications = 0;
	int military_level = 0;
	bool enemy_near_home = false;
	int64_t nearest_home_threat_raw = std::numeric_limits<int64_t>::max();
	coord::phys3 nearest_home_threat_pos{0, 0, 0};
	std::optional<coord::phys3> enemy_anchor;
};

/** Town-under-attack state machine with spatial & temporal hysteresis to prevent thrashing. */
struct UnderAttackState {
	int trigger_radius_tiles = 18;
	int release_radius_tiles = 22;
	int cooldown_seconds = 18;

	bool active = false;
	time::time_t activated_at = time::time_t::zero();
	time::time_t last_threat_at = time::time_t::zero();
	coord::phys3 threat_pos{0, 0, 0};

	template <typename Archive>
	void checkpoint(Archive &ar) {
		ar(this->trigger_radius_tiles, this->release_radius_tiles, this->cooldown_seconds,
		   this->active, this->activated_at, this->last_threat_at, this->threat_pos);
	}

	bool update(bool has_threat, int64_t threat_dist_raw, const coord::phys3 &threat_point, time::time_t at) {
		const int64_t trigger_raw = coord::phys_t::from_int(this->trigger_radius_tiles).get_raw_value();
		const int64_t release_raw = coord::phys_t::from_int(this->release_radius_tiles).get_raw_value();
		if (not this->active) {
			if (has_threat and threat_dist_raw <= trigger_raw) {
				this->active = true;
				this->activated_at = at;
				this->last_threat_at = at;
				this->threat_pos = threat_point;
				return true;
			}
			return false;
		}
		if (has_threat and threat_dist_raw <= release_raw) {
			this->last_threat_at = at;
			this->threat_pos = threat_point;
			return false;
		}
		if (at - this->last_threat_at >= time::time_t::from_int(this->cooldown_seconds)) {
			this->active = false;
			return true;
		}
		return false;
	}
};

enum class ArmyFocus {
	MilitiaInfantry,
	ArcherLine,
	CavalryLine,
	CounterSpear,
	CounterSkirmisher,
	SiegePush,
};

std::string_view army_focus_name(ArmyFocus focus) {
	switch (focus) {
	case ArmyFocus::MilitiaInfantry:
		return "militia_infantry";
	case ArmyFocus::ArcherLine:
		return "archer_line";
	case ArmyFocus::CavalryLine:
		return "cavalry_line";
	case ArmyFocus::CounterSpear:
		return "counter_spear";
	case ArmyFocus::CounterSkirmisher:
		return "counter_skirmisher";
	case ArmyFocus::SiegePush:
		return "siege_push";
	}
	return "militia_infantry";
}

ArmyFocus select_army_focus(AgePhase age, const ThreatSummary &threat, uint64_t seed) {
	if (age >= AgePhase::Castle and threat.enemy_fortifications > 0 and threat.own_siege < 2) {
		return ArmyFocus::SiegePush;
	}
	if (threat.enemy_cavalry >= 3 and threat.enemy_cavalry >= threat.enemy_archers) {
		return ArmyFocus::CounterSpear;
	}
	if (threat.enemy_archers >= 3 and threat.enemy_archers > threat.enemy_cavalry) {
		return ArmyFocus::CounterSkirmisher;
	}
	if (age <= AgePhase::DarkToFeudal) {
		return ArmyFocus::MilitiaInfantry;
	}
	if (age <= AgePhase::FeudalToCastle) {
		return (seed % 2 == 0) ? ArmyFocus::ArcherLine : ArmyFocus::CavalryLine;
	}
	return (seed % 2 == 0) ? ArmyFocus::CavalryLine : ArmyFocus::ArcherLine;
}

/** Land opening intent shared by age, economy, production and attack rules. */
enum class HdOpening {
	Classic,
	FeudalPressure,
	FastCastle,
	Expand,
};

/** Choose an opening using the converted scenario's data name when available. */
HdOpening select_hd_opening(const Profile &settings, std::string_view civilization) {
	if (settings.strategy == StrategyKind::Hd35) {
		return HdOpening::Classic;
	}
	if (civilization == "BRITON-CIV" or civilization == "MONGOL-CIV" or civilization == "MAYAN-CIV") {
		return HdOpening::FeudalPressure;
	}
	if (civilization == "FRANKISH-CIV" or civilization == "HUN-CIV") {
		return HdOpening::FastCastle;
	}
	if (civilization == "PERSIAN-CIV" or civilization == "VIKING-CIV") {
		return HdOpening::Expand;
	}
	constexpr std::array land_openings{HdOpening::FeudalPressure, HdOpening::FastCastle, HdOpening::Expand};
	return land_openings[settings.seed % land_openings.size()];
}

/** Worker count at which the opening starts saving for the next age. */
int64_t hd_age_workers(HdOpening opening, AgePhase age, Difficulty difficulty) {
	const auto tier = std::min<int64_t>(static_cast<int64_t>(difficulty), 4);
	switch (opening) {
	case HdOpening::Classic:
		if (age == AgePhase::Dark) {
			return 28 - tier;
		}
		return age == AgePhase::Feudal ? 36 - tier * 2 : 50 - tier * 2;
	case HdOpening::FeudalPressure:
		return age == AgePhase::Dark ? 21 : (age == AgePhase::Feudal ? 34 : 55);
	case HdOpening::FastCastle:
		return age == AgePhase::Dark ? 25 : (age == AgePhase::Feudal ? 27 : 52);
	case HdOpening::Expand:
		return age == AgePhase::Dark ? 26 : (age == AgePhase::Feudal ? 29 : 65);
	}
	throw Error{MSG(err) << "Unknown HD opening"};
}

enum class EscrowPriority : uint8_t {
	House = 0,
	AgeUp = 1,
	Villager = 2,
	KeyTech = 3,
	EconomyBuilding = 4,
	MilitaryBuilding = 5,
	Army = 6,
};

/** Priority-ordered resource reservation ledger preventing lower-priority drains from starving high goals. */
class EscrowLedger {
public:
	struct Reservation {
		std::string tag;
		EscrowPriority priority;
		Stockpile cost;
		time::time_t created_at;
		time::time_t expires_at;

		template <typename Archive>
		void checkpoint(Archive &ar) {
			ar(this->tag, this->priority, this->cost, this->created_at, this->expires_at);
		}
	};

	template <typename Archive>
	void checkpoint(Archive &ar) { ar(this->entries); }

	void reserve(std::string tag, EscrowPriority priority, Stockpile cost, time::time_t now, time::time_t ttl) {
		if (cost.food < 0 or cost.wood < 0 or cost.gold < 0 or cost.stone < 0) {
			throw Error{MSG(err) << "Escrow reservation cost must be non-negative"};
		}
		if (ttl <= time::time_t::zero()) {
			throw Error{MSG(err) << "Escrow reservation TTL must be positive"};
		}
		for (auto &entry : this->entries) {
			if (entry.tag == tag) {
				entry.priority = priority;
				entry.cost = cost;
				entry.created_at = now;
				entry.expires_at = now + ttl;
				return;
			}
		}
		this->entries.push_back(Reservation{
			.tag = std::move(tag),
			.priority = priority,
			.cost = cost,
			.created_at = now,
			.expires_at = now + ttl,
		});
	}

	void release(std::string_view tag) {
		std::erase_if(this->entries, [&](const auto &entry) {
			return entry.tag == tag;
		});
	}

	void clear() {
		this->entries.clear();
	}

	void expire_stale(time::time_t now) {
		std::erase_if(this->entries, [&](const auto &entry) {
			return entry.expires_at <= now;
		});
	}

	Stockpile total_reserved() const {
		Stockpile sum;
		for (const auto &entry : this->entries) {
			sum.food += entry.cost.food;
			sum.wood += entry.cost.wood;
			sum.gold += entry.cost.gold;
			sum.stone += entry.cost.stone;
		}
		return sum;
	}

	Stockpile available_for(const Stockpile &stockpile, EscrowPriority caller) const {
		Stockpile locked;
		for (const auto &entry : this->entries) {
			if (static_cast<uint8_t>(entry.priority) < static_cast<uint8_t>(caller)) {
				locked.food += entry.cost.food;
				locked.wood += entry.cost.wood;
				locked.gold += entry.cost.gold;
				locked.stone += entry.cost.stone;
			}
		}
		return Stockpile{
			.food = std::max<int64_t>(0, stockpile.food - locked.food),
			.wood = std::max<int64_t>(0, stockpile.wood - locked.wood),
			.gold = std::max<int64_t>(0, stockpile.gold - locked.gold),
			.stone = std::max<int64_t>(0, stockpile.stone - locked.stone),
		};
	}

	bool can_afford(const Stockpile &stockpile, const Stockpile &cost, EscrowPriority caller) const {
		return this->available_for(stockpile, caller).fits(cost);
	}

	bool verify_invariants() const {
		std::set<std::string_view> seen;
		Stockpile check;
		for (const auto &entry : this->entries) {
			if (entry.tag.empty() or not seen.insert(entry.tag).second) {
				return false;
			}
			if (entry.cost.food < 0 or entry.cost.wood < 0 or entry.cost.gold < 0 or entry.cost.stone < 0) {
				return false;
			}
			if (entry.expires_at <= entry.created_at) {
				return false;
			}
			check.food += entry.cost.food;
			check.wood += entry.cost.wood;
			check.gold += entry.cost.gold;
			check.stone += entry.cost.stone;
		}
		const auto total = this->total_reserved();
		return check.food == total.food and check.wood == total.wood
		   and check.gold == total.gold and check.stone == total.stone;
	}

	size_t size() const {
		return this->entries.size();
	}

	const std::vector<Reservation> &reservations() const {
		return this->entries;
	}

private:
	std::vector<Reservation> entries;
};

struct Blackboard {
	AgePhase age = AgePhase::Dark;
	ArmyFocus focus = ArmyFocus::MilitiaInfantry;
	std::optional<HdOpening> hd_opening;
	ThreatSummary threat;
	UnderAttackState under_attack;
	coord::phys3 home_anchor{0, 0, 0};
	bool has_home = false;
	std::optional<coord::phys3> remembered_enemy_base;

	int64_t tc_count = 0;
	int64_t barracks_count = 0;
	int64_t range_count = 0;
	int64_t stable_count = 0;
	int64_t siege_workshop_count = 0;
	int64_t blacksmith_count = 0;
	int64_t market_count = 0;
	int64_t university_count = 0;
	int64_t monastery_count = 0;
	int64_t castle_count = 0;
	int64_t tower_count = 0;
	int64_t mill_count = 0;
	int64_t lumber_camp_count = 0;
	int64_t mining_camp_count = 0;
	int64_t farm_count = 0;
	int64_t completed_dark_buildings = 0;
	int64_t completed_feudal_buildings = 0;
	int64_t completed_castle_buildings = 0;
	bool house_under_construction = false;
	int64_t pending_houses = 0;
	bool farm_under_construction = false;

	std::vector<coord::phys3> tc_positions;
	std::vector<coord::phys3> mill_positions;
	std::vector<coord::phys3> wood_dropsites;
	std::vector<coord::phys3> gold_stone_dropsites;
	std::vector<coord::phys3> food_dropsites;
	std::vector<entity_id_t> completed_farm_ids;
	std::vector<entity_id_t> unfinished_sites;
	uint64_t last_structure_epoch = 0;
	std::unordered_map<nyan::fqon_t, UnitRole> role_cache;

	template <typename Archive>
	void checkpoint(Archive &ar) {
		ar(this->age, this->focus, this->hd_opening, this->under_attack,
		   this->home_anchor, this->has_home, this->remembered_enemy_base);
	}

	bool is_feudal_raid() const {
		return this->hd_opening == HdOpening::FeudalPressure
		    and this->age >= AgePhase::Feudal and this->age < AgePhase::Castle;
	}

	UnitRole classify_cached(const nyan::fqon_t &fqon) {
		const auto it = this->role_cache.find(fqon);
		if (it != this->role_cache.end()) {
			return it->second;
		}
		const auto role = classify_definition(fqon);
		this->role_cache.emplace(fqon, role);
		return role;
	}

	void update_structural(const WorldObservation &obs,
	                       time::time_t at,
	                       uint64_t structure_epoch,
	                       bool force = false) {
		if (not force and this->has_home and structure_epoch != 0 and structure_epoch == this->last_structure_epoch) {
			return;
		}
		this->last_structure_epoch = structure_epoch;
		this->tc_count = 0;
		this->barracks_count = 0;
		this->range_count = 0;
		this->stable_count = 0;
		this->siege_workshop_count = 0;
		this->blacksmith_count = 0;
		this->market_count = 0;
		this->university_count = 0;
		this->monastery_count = 0;
		this->castle_count = 0;
		this->tower_count = 0;
		this->mill_count = 0;
		this->lumber_camp_count = 0;
		this->mining_camp_count = 0;
		this->farm_count = 0;
		this->completed_dark_buildings = 0;
		this->completed_feudal_buildings = 0;
		this->completed_castle_buildings = 0;
		this->tc_positions.clear();
		this->mill_positions.clear();
		this->wood_dropsites.clear();
		this->gold_stone_dropsites.clear();
		this->food_dropsites.clear();
		this->has_home = false;
		this->home_anchor = {0, 0, 0};

		std::optional<coord::phys3> fallback_building;
		int64_t sum_ne = 0;
		int64_t sum_se = 0;
		bool dark_mill = false;
		bool dark_lumber = false;
		bool dark_mining = false;
		bool dark_barracks = false;
		bool feudal_smith = false;
		bool feudal_market = false;
		bool feudal_range = false;
		bool feudal_stable = false;
		bool castle_uni = false;
		bool castle_mon = false;
		bool castle_siege = false;
		bool castle_fort = false;

		for (const auto &entity : obs.owned) {
			const auto pos = position_of(*entity, at);
			sum_ne += pos.ne.get_raw_value();
			sum_se += pos.se.get_raw_value();
			if (not entity->has_component(component::component_t::BUILD)) {
				continue;
			}
			const auto build = entity->try_get_component_as<component::Build>(component::component_t::BUILD);
			const bool finished = not build or not build->is_under_construction();
			if (not fallback_building) {
				fallback_building = pos;
			}

			if (entity->definition.ends_with(".TownCenter")) {
				++this->tc_count;
				if (finished) {
					this->tc_positions.push_back(pos);
					this->wood_dropsites.push_back(pos);
					this->gold_stone_dropsites.push_back(pos);
					this->food_dropsites.push_back(pos);
				}
				if (not this->has_home) {
					this->home_anchor = pos;
					this->has_home = true;
				}
			}
			else if (entity->definition.ends_with(".Barracks")) {
				++this->barracks_count;
				dark_barracks = dark_barracks or finished;
			}
			else if (entity->definition.ends_with(".ArcheryRange")) {
				++this->range_count;
				feudal_range = feudal_range or finished;
			}
			else if (entity->definition.ends_with(".Stable")) {
				++this->stable_count;
				feudal_stable = feudal_stable or finished;
			}
			else if (entity->definition.ends_with(".SiegeWorkshop")) {
				++this->siege_workshop_count;
				castle_siege = castle_siege or finished;
			}
			else if (entity->definition.ends_with(".Blacksmith")) {
				++this->blacksmith_count;
				feudal_smith = feudal_smith or finished;
			}
			else if (entity->definition.ends_with(".Market")) {
				++this->market_count;
				feudal_market = feudal_market or finished;
			}
			else if (entity->definition.ends_with(".University")) {
				++this->university_count;
				castle_uni = castle_uni or finished;
			}
			else if (entity->definition.ends_with(".Monastery")) {
				++this->monastery_count;
				castle_mon = castle_mon or finished;
			}
			else if (entity->definition.ends_with(".Castle")) {
				++this->castle_count;
				castle_fort = castle_fort or finished;
			}
			else if (entity->definition.ends_with(".Tower") or entity->definition.ends_with(".WatchTower")
			         or entity->definition.ends_with(".GuardTower") or entity->definition.ends_with(".Keep")
			         or entity->definition.ends_with(".BombardTower")) {
				++this->tower_count;
			}
			else if (entity->definition.ends_with(".Mill")) {
				++this->mill_count;
				dark_mill = dark_mill or finished;
				if (finished) {
					this->mill_positions.push_back(pos);
					this->food_dropsites.push_back(pos);
				}
			}
			else if (entity->definition.ends_with(".LumberCamp")) {
				++this->lumber_camp_count;
				dark_lumber = dark_lumber or finished;
				if (finished) {
					this->wood_dropsites.push_back(pos);
				}
			}
			else if (entity->definition.ends_with(".MiningCamp")) {
				++this->mining_camp_count;
				dark_mining = dark_mining or finished;
				if (finished) {
					this->gold_stone_dropsites.push_back(pos);
				}
			}
			else if (entity->definition.ends_with(".Farm")) {
				++this->farm_count;
			}
		}

		this->completed_dark_buildings = static_cast<int64_t>(dark_mill) + static_cast<int64_t>(dark_lumber)
		                               + static_cast<int64_t>(dark_mining) + static_cast<int64_t>(dark_barracks);
		this->completed_feudal_buildings = static_cast<int64_t>(feudal_smith) + static_cast<int64_t>(feudal_market)
		                                 + static_cast<int64_t>(feudal_range) + static_cast<int64_t>(feudal_stable);
		this->completed_castle_buildings = static_cast<int64_t>(castle_uni) + static_cast<int64_t>(castle_mon)
		                                 + static_cast<int64_t>(castle_siege) + static_cast<int64_t>(castle_fort);

		if (not this->has_home) {
			if (fallback_building) {
				this->home_anchor = *fallback_building;
				this->has_home = true;
			}
			else if (not obs.owned.empty()) {
				const auto count = static_cast<int64_t>(obs.owned.size());
				this->home_anchor = coord::phys3{
					coord::phys_t::from_raw_value(sum_ne / count),
					coord::phys_t::from_raw_value(sum_se / count),
					0,
				};
				this->has_home = true;
			}
		}
	}

	void update_fast(const WorldObservation &obs,
	                 const Player &player,
	                 const event::EconomyActionHandler &production,
	                 const Profile &settings,
	                 time::time_t at) {
		const auto prev_age = this->age;
		const auto prev_focus = this->focus;

		this->age = detect_age_phase(player, production, settings.player);
		this->threat = ThreatSummary{};
		this->house_under_construction = false;
		this->pending_houses = 0;
		this->farm_under_construction = false;
		this->completed_farm_ids.clear();
		this->unfinished_sites.clear();

		int64_t own_power = 0;
		std::vector<entity_id_t> assigned_sites;

		for (const auto &entity : obs.owned) {
			if (entity->building_site != 0) {
				assigned_sites.push_back(entity->building_site);
			}
			const auto role = this->classify_cached(entity->definition);
			if (entity->has_component(component::component_t::BUILD)) {
				const auto build = entity->try_get_component_as<component::Build>(component::component_t::BUILD);
				if (build and build->is_under_construction()) {
					if (entity->population_provided > 0) {
						this->house_under_construction = true;
						++this->pending_houses;
					}
					if (entity->definition.ends_with(".Farm")) {
						this->farm_under_construction = true;
					}
					if (build->ordered_by_player and build->active_builders.empty()) {
						this->unfinished_sites.push_back(entity->get_id());
					}
				}
				else if (entity->definition.ends_with(".Farm")) {
					this->completed_farm_ids.push_back(entity->get_id());
				}
			}

			if (role == UnitRole::Villager or entity->has_component(component::component_t::GATHER)) {
				++this->threat.own_workers;
			}
			else if (role == UnitRole::Siege) {
				++this->threat.own_siege;
				++this->threat.own_military;
				own_power += 4;
			}
			else if (role == UnitRole::Cavalry) {
				++this->threat.own_military;
				own_power += 3;
			}
			else if (is_combat_role(role)
			         or (entity->has_component(component::component_t::ATTACK)
			             and not entity->has_component(component::component_t::BUILD))) {
				++this->threat.own_military;
				own_power += 2;
			}
		}
		if (not this->unfinished_sites.empty() and not assigned_sites.empty()) {
			std::erase_if(this->unfinished_sites, [&](entity_id_t site_id) {
				return std::find(assigned_sites.begin(), assigned_sites.end(), site_id) != assigned_sites.end();
			});
		}

		int64_t enemy_power = 0;
		bool has_enemy_threat = false;
		int64_t best_base_dist = std::numeric_limits<int64_t>::max();
		int64_t best_unit_dist = std::numeric_limits<int64_t>::max();
		std::optional<coord::phys3> nearest_enemy_building;
		std::optional<coord::phys3> nearest_enemy_unit;

		for (size_t i = 0; i < obs.enemies.size(); ++i) {
			const auto &enemy = obs.enemies[i];
			const auto &epos = obs.enemy_positions[i];
			const auto role = this->classify_cached(enemy->definition);
			const int64_t home_dist = this->has_home
			                            ? manhattan_distance(epos, this->home_anchor)
			                            : std::numeric_limits<int64_t>::max();
			const bool is_building = enemy->has_component(component::component_t::BUILD);

			if (is_building) {
				if (home_dist < best_base_dist) {
					best_base_dist = home_dist;
					nearest_enemy_building = epos;
				}
				if (role == UnitRole::Fortification) {
					++this->threat.enemy_fortifications;
					enemy_power += 5;
				}
			}
			else {
				if (home_dist < best_unit_dist) {
					best_unit_dist = home_dist;
					nearest_enemy_unit = epos;
				}
				if (role == UnitRole::Cavalry) {
					++this->threat.enemy_cavalry;
					++this->threat.enemy_military;
					enemy_power += 3;
				}
				else if (role == UnitRole::Archer or role == UnitRole::Skirmisher) {
					++this->threat.enemy_archers;
					++this->threat.enemy_military;
					enemy_power += 2;
				}
				else if (role == UnitRole::Infantry or role == UnitRole::AntiCavalry) {
					++this->threat.enemy_infantry;
					++this->threat.enemy_military;
					enemy_power += 2;
				}
				else if (role == UnitRole::Siege) {
					++this->threat.enemy_siege;
					++this->threat.enemy_military;
					enemy_power += 4;
				}
				else if (enemy->has_component(component::component_t::ATTACK)
				         and not enemy->has_component(component::component_t::GATHER)) {
					++this->threat.enemy_military;
					enemy_power += 2;
				}
			}

			if (not is_building and role != UnitRole::Villager and home_dist < this->threat.nearest_home_threat_raw) {
				has_enemy_threat = true;
				this->threat.nearest_home_threat_raw = home_dist;
				this->threat.nearest_home_threat_pos = epos;
			}
		}

		this->threat.enemy_anchor = nearest_enemy_building ? nearest_enemy_building : nearest_enemy_unit;
		if (this->threat.enemy_anchor) {
			this->remembered_enemy_base = this->threat.enemy_anchor;
		}

		const int64_t diff = own_power - enemy_power;
		if (diff >= 24) {
			this->threat.military_level = 3;
		}
		else if (diff >= 10) {
			this->threat.military_level = 2;
		}
		else if (diff >= 3) {
			this->threat.military_level = 1;
		}
		else if (diff <= -24) {
			this->threat.military_level = -3;
		}
		else if (diff <= -10) {
			this->threat.military_level = -2;
		}
		else if (diff <= -3) {
			this->threat.military_level = -1;
		}
		else {
			this->threat.military_level = 0;
		}

		const bool attack_changed = this->under_attack.update(
			has_enemy_threat, this->threat.nearest_home_threat_raw, this->threat.nearest_home_threat_pos, at);
		this->threat.enemy_near_home = this->under_attack.active;

		this->focus = select_army_focus(this->age, this->threat, settings.seed);
		if (is_historical_hd(settings.strategy)) {
			if (not this->hd_opening) {
				this->hd_opening = select_hd_opening(settings, player.get_source_civilization());
			}
			if (settings.strategy == StrategyKind::Hd36 and this->age == AgePhase::Dark
			    and this->under_attack.active and this->threat.enemy_military >= 2) {
				this->hd_opening = HdOpening::FeudalPressure;
			}
			if (this->focus == ArmyFocus::MilitiaInfantry or this->focus == ArmyFocus::ArcherLine
			    or this->focus == ArmyFocus::CavalryLine) {
				switch (*this->hd_opening) {
				case HdOpening::Classic:
					this->focus = this->age < AgePhase::Castle ? ArmyFocus::MilitiaInfantry : ArmyFocus::CavalryLine;
					break;
				case HdOpening::FeudalPressure:
					this->focus = ArmyFocus::ArcherLine;
					break;
				case HdOpening::FastCastle:
					this->focus = ArmyFocus::CavalryLine;
					break;
				case HdOpening::Expand:
					this->focus = ArmyFocus::ArcherLine;
					break;
				}
			}
		}

		if (this->age != prev_age) {
			log::log(INFO << "AI " << strategy_name(settings.strategy) << " player=" << settings.player
			              << " age=" << age_phase_name(this->age));
		}
		if (attack_changed) {
			log::log(INFO << "AI " << strategy_name(settings.strategy) << " player=" << settings.player
			              << " under_attack=" << (this->under_attack.active ? "true" : "false"));
		}
		if (this->focus != prev_focus) {
			log::log(INFO << "AI " << strategy_name(settings.strategy) << " player=" << settings.player
			              << " focus=" << army_focus_name(this->focus));
		}
	}

	void update(const WorldObservation &obs,
	            const Player &player,
	            const event::EconomyActionHandler &production,
	            const Profile &settings,
	            time::time_t at,
	            uint64_t structure_epoch = 0,
	            bool force_structural = true) {
		this->update_structural(obs, at, structure_epoch, force_structural);
		this->update_fast(obs, player, production, settings, at);
	}
};

} // namespace openage::gamestate::ai
