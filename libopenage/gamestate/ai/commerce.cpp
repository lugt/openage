// Copyright 2026+ the openage authors. See copying.md for legal info.

module;

#include <algorithm>
#include <array>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include "coord/phys.h"
#include "error/error.h"
#include "gamestate/component/api/build.h"
#include "gamestate/component/types.h"
#include "gamestate/game_entity.h"
#include "gamestate/game_state.h"
#include "gamestate/player.h"
#include "gamestate/visibility.h"
#include "time/time.h"

export module openage.gamestate.ai.commerce;

import nyan;
import openage.gamestate.ai.blackboard;
import openage.gamestate.ai.checkpoint;
import openage.gamestate.ai.types;
import openage.gamestate.commerce;

export namespace openage::gamestate::ai {

/** Version-specific policy parameters for player-level economy and defeat. */
struct CommercePolicy {
	AgePhase trade_age;
	int64_t land_traders;
	int64_t water_traders;
	int64_t gold_target;
	int64_t tribute_reserve;
	int64_t tribute_interval;
	int64_t resign_after;
	int64_t resign_workers;
};

CommercePolicy commerce_policy(StrategyKind strategy) {
	switch (strategy) {
	case StrategyKind::Hd35:
		return {AgePhase::Imperial, 4, 2, 250, 850, 120, 120, 2};
	case StrategyKind::Hd36:
		return {AgePhase::Castle, 12, 6, 600, 450, 45, 25, 5};
	case StrategyKind::Baseline:
	case StrategyKind::HdReference:
		return {AgePhase::Castle, 6, 3, 350, 600, 75, 60, 3};
	}
	throw Error{MSG(err) << "Unknown AI commerce strategy"};
}

/** Plans affordable, visible commerce and sustained defeat through ordinary orders. */
class CommercePlanner {
public:
	template <typename Archive>
	void checkpoint(Archive &ar) {
		ar(this->peak_workers, this->defeat_since, this->defeat_aid_sent, this->market_retry,
		   this->tribute_retry, this->route_scan_at, this->route_retries);
	}

	void remap_checkpoint(const std::map<entity_id_t, entity_id_t> &ids) {
		remap_checkpoint_keys(this->route_retries, ids);
	}
	std::optional<Order> choose_defeat_order(const GameState &game,
	                                         const Blackboard &bb,
	                                         const Profile &settings,
	                                         const Player &player,
	                                         const Stockpile &stock,
	                                         const EscrowLedger &escrow,
	                                         time::time_t at) {
		if (not settings.resign or not this->evaluate_defeat(game, bb, settings, commerce_policy(settings.strategy), at)) {
			return std::nullopt;
		}
		if (settings.strategy == StrategyKind::Hd36 and settings.tribute and not this->defeat_aid_sent) {
			if (auto aid = this->choose_tribute(game, bb, settings, player, stock, escrow, at, true)) {
				return aid;
			}
		}
		return Order{.kind = "RESIGN"};
	}

	std::optional<Order> choose_player_order(const GameState &game,
	                                         const Blackboard &bb,
	                                         const Profile &settings,
	                                         const Player &player,
	                                         const Stockpile &stock,
	                                         const EscrowLedger &escrow,
	                                         time::time_t at) {
		const bool can_gift = settings.tribute and not bb.under_attack.active and at >= this->tribute_retry;
		const bool can_exchange = settings.trade and settings.economy and at >= this->market_retry;
		if ((not can_gift and not can_exchange) or bb.market_count == 0
		    or not commerce::player_has_completed_market(game, settings.player, at)) {
			return std::nullopt;
		}
		if (can_gift) {
			if (auto aid = this->choose_tribute(game, bb, settings, player, stock, escrow, at, false)) {
				return aid;
			}
		}
		if (can_exchange) {
			return this->choose_exchange(game, bb, commerce_policy(settings.strategy), player, stock, escrow);
		}
		return std::nullopt;
	}

	/** Routes for idle existing traders and one eligible trader line to expand. */
	struct TradePlan {
		std::optional<Order> route;
		std::string_view train;
	};

	TradePlan choose_routes(const GameState &game,
	                        const VisibilitySnapshot &view,
	                        const WorldObservation &obs,
	                        const Blackboard &bb,
	                        const Profile &settings,
	                        const Stockpile &stock,
	                        time::time_t at) {
		if (not settings.trade or not settings.economy
		    or at < this->route_scan_at or bb.under_attack.active) {
			return {};
		}
		this->route_scan_at = at + time::time_t{5};
		std::erase_if(this->route_retries, [&](const auto &entry) { return entry.second <= at; });
		std::vector<GameEntity *> partners;
		for (const auto &visible : view.entities) {
			if (not commerce::is_active_ally(game, settings.player, visible.owner) or not game.has_game_entity(visible.id)) {
				continue;
			}
			const auto &post = game.get_game_entity(visible.id);
			if (is_trade_post(*post)) {
				partners.push_back(post.get());
			}
		}
		if (partners.empty()) {
			return {};
		}

		const auto rules = commerce_policy(settings.strategy);
		const auto cap = std::max<int64_t>(1, game.get_population_limit() / 10);
		TradePlan result;
		for (const auto &[post_suffix, trader_suffix, target] : std::array{
			     TradeLine{".Market", ".TradeCart", rules.land_traders},
			     TradeLine{".Dock", ".TradeCog", rules.water_traders}}) {
			GameEntity *home = nullptr;
			for (const auto &entity : obs.owned) {
				if (entity->definition.ends_with(post_suffix) and is_trade_post(*entity)) {
					home = entity.get();
					break;
				}
			}
			if (not home) {
				continue;
			}
			GameEntity *best = nullptr;
			GameEntity *alternative = nullptr;
			int64_t best_distance = 0;
			int64_t alternative_distance = 0;
			for (auto *post : partners) {
				if (not post->definition.ends_with(post_suffix)) {
					continue;
				}
				// Keep visible enemy activity away from trade posts.
				const auto pos = position_of(*post, at);
				if (obs.enemy_grid.any_within_manhattan(pos, coord::phys_t{8}.get_raw_value(), true)) {
					continue;
				}
				const auto distance = manhattan_distance(position_of(*home, at), pos);
				if (distance > best_distance) {
					alternative = best;
					alternative_distance = best_distance;
					best = post;
					best_distance = distance;
				}
				else if (distance > alternative_distance) {
					alternative = post;
					alternative_distance = distance;
				}
			}
			if (not best) {
				continue;
			}
			int64_t trader_count = 0;
			bool route_running = false;
			for (const auto &trader : obs.owned) {
				if (not trader->definition.ends_with(trader_suffix) or trader->trader_routes.empty()) {
					continue;
				}
				++trader_count;
				if (trader->trade_state.active) {
					route_running = true;
					continue;
				}
				const auto retry = this->route_retries.find(trader->get_id());
				if (retry != this->route_retries.end() and at < retry->second) {
					continue;
				}
				const auto *partner = alternative and trader->trade_state.target_post == best->get_id() ? alternative : best;
				return {Order{.kind = "TRADE", .actor = trader->get_id(), .target = partner->get_id()}, {}};
			}
			if (result.train.empty() and bb.age >= rules.trade_age and (trader_count == 0 or route_running)
			    and trader_count < std::min(target, cap)
			    and stock.gold < rules.gold_target and best_distance >= coord::phys_t{10}.get_raw_value()) {
				result.train = trader_suffix;
			}
		}
		return result;
	}

	void on_submission(const Order &order, time::time_t at) {
		if (order.kind == "TRADE") {
			this->route_retries[order.actor] = at + time::time_t{45};
		}
		else if (order.kind == "TRIBUTE") {
			this->tribute_retry = at + time::time_t{30};
			this->defeat_aid_sent = this->defeat_since.has_value();
		}
		else if (order.kind == "MARKET_BUY" or order.kind == "MARKET_SELL") {
			this->market_retry = at + time::time_t{20};
		}
	}

private:
	struct TradeLine {
		std::string_view post;
		std::string_view trader;
		int64_t target;
	};

	static bool is_trade_post(GameEntity &entity) {
		const auto build = entity.try_get_component_as<component::Build>(component::component_t::BUILD);
		return not entity.is_dead() and not entity.trade_post_routes.empty()
		    and build and not build->is_under_construction();
	}

	bool evaluate_defeat(const GameState &game,
	                     const Blackboard &bb,
	                     const Profile &settings,
	                     const CommercePolicy &rules,
	                     time::time_t at) {
		this->peak_workers = std::max(this->peak_workers, bb.threat.own_workers);
		bool supported = false;
		bool active_enemy = false;
		const auto support_population = std::clamp<int64_t>(game.get_population_limit() / 8, 6, 20);
		for (const auto &[id, player] : game.get_players()) {
			if (commerce::is_active_ally(game, settings.player, id)
			    and game.player_economy(id).population >= support_population) {
				supported = true;
				break;
			}
			if (id != settings.player and not player->is_gaia and not player->is_eliminated()
			    and game.get_stance(settings.player, id) == DiplomaticStance::Enemy) {
				active_enemy = true;
			}
		}
		const auto &threat = bb.threat;
		const bool wiped_out = threat.own_workers == 0 and threat.own_military == 0 and active_enemy;
		const bool overrun = bb.under_attack.active and threat.enemy_military >= 5 and threat.military_level <= -2;
		const bool collapsing = game.match_time(at) >= time::time_t{300} and this->peak_workers >= 6 and not supported
		                     and bb.tc_count == 0 and threat.own_workers <= rules.resign_workers
		                     and (overrun or wiped_out);
		if (not collapsing) {
			this->defeat_since.reset();
			this->defeat_aid_sent = false;
			return false;
		}
		if (not this->defeat_since) {
			this->defeat_since = at;
		}
		return at - *this->defeat_since >= time::time_t::from_int(rules.resign_after);
	}

	std::optional<Order> choose_tribute(const GameState &game,
	                                    const Blackboard &bb,
	                                    const Profile &settings,
	                                    const Player &player,
	                                    const Stockpile &stock,
	                                    const EscrowLedger &escrow,
	                                    time::time_t at,
	                                    bool before_resign) {
		const bool early_sling = settings.strategy == StrategyKind::Hd36
		                      or (settings.strategy == StrategyKind::Hd35 and settings.difficulty >= Difficulty::Hardest);
		if (at < this->tribute_retry or (not before_resign and bb.age < (early_sling ? AgePhase::Feudal : AgePhase::Castle))) {
			return std::nullopt;
		}
		this->tribute_retry = at + time::time_t{10};
		if (before_resign and (bb.market_count == 0 or not commerce::player_has_completed_market(game, settings.player, at))) {
			return std::nullopt;
		}
		const auto rules = commerce_policy(settings.strategy);
		const auto ledger = game.get_tribute_ledger();
		const auto since = (at - time::time_t::from_int(rules.tribute_interval)).to_double();
		if (not before_resign and std::ranges::any_of(ledger.history, [&](const auto &record) {
			    return record.sender == settings.player and record.at_seconds > since;
		    })) {
			return std::nullopt;
		}
		std::optional<player_id_t> receiver;
		int64_t receiver_population = 0;
		const auto own_population = game.player_economy(settings.player).population;
		for (const auto &[id, ally] : game.get_players()) {
			(void)ally;
			if (not commerce::is_active_ally(game, settings.player, id)) {
				continue;
			}
			const auto population = game.player_economy(id).population;
			if (population == 0
			    or (not before_resign and not early_sling and population >= own_population)) {
				continue;
			}
			if (not receiver or population < receiver_population
			    or (population == receiver_population and id < *receiver)) {
				receiver = id;
				receiver_population = population;
			}
		}
		if (not receiver) {
			return std::nullopt;
		}
		const int64_t amount = before_resign ? 200 : 100;
		const auto required = amount + static_cast<int64_t>(
			commerce::rounded_tribute_tax(amount, commerce::tribute_tax_rate(player)));
		const int64_t reserve = before_resign ? 0 : rules.tribute_reserve;
		const auto &resources = std::array{
			std::pair{FOOD_FQON, &Stockpile::food}, std::pair{WOOD_FQON, &Stockpile::wood},
			std::pair{GOLD_FQON, &Stockpile::gold}, std::pair{STONE_FQON, &Stockpile::stone}};
		std::string_view resource;
		int64_t best_surplus = 0;
		for (const auto &[fqon, field] : resources) {
			Stockpile cost;
			cost.*field = required + reserve;
			const auto surplus = stock.*field - reserve;
			if (surplus > best_surplus and escrow.can_afford(stock, cost, EscrowPriority::Army)) {
				resource = fqon;
				best_surplus = surplus;
			}
		}
		if (resource.empty()) {
			return std::nullopt;
		}
		return Order{.kind = "TRIBUTE", .option = std::string{resource}, .recipient = *receiver, .amount = amount};
	}

	static std::optional<Order> choose_exchange(const GameState &game,
	                                            const Blackboard &bb,
	                                            const CommercePolicy &rules,
	                                            const Player &player,
	                                            const Stockpile &stock,
	                                            const EscrowLedger &escrow) {
		const auto prices = game.get_market_state();
		for (const auto &[commodity, name, stored] : std::array{
			     std::tuple{MarketCommodity::Food, "food", stock.food},
			     std::tuple{MarketCommodity::Wood, "wood", stock.wood}}) {
			const auto quote = commerce::quote_market_buy(prices, player, commodity, 1);
			if (stored < 70 and (bb.under_attack.active or bb.threat.own_workers >= 6)
			    and escrow.can_afford(stock, Stockpile{.gold = quote.gold_amount + rules.gold_target / 2}, EscrowPriority::Army)) {
				return Order{.kind = "MARKET_BUY", .option = name};
			}
		}
		if (stock.gold >= rules.gold_target / 2) {
			return std::nullopt;
		}
		for (const auto &[commodity, name, reserve] : std::array{
			     std::tuple{MarketCommodity::Wood, "wood", Stockpile{.wood = rules.tribute_reserve}},
			     std::tuple{MarketCommodity::Food, "food", Stockpile{.food = rules.tribute_reserve}},
			     std::tuple{MarketCommodity::Stone, "stone", Stockpile{.stone = rules.tribute_reserve}}}) {
			if (escrow.can_afford(stock, reserve, EscrowPriority::Army)
			    and commerce::quote_market_sell(prices, player, commodity, 1).gold_amount >= 25) {
				return Order{.kind = "MARKET_SELL", .option = name};
			}
		}
		return std::nullopt;
	}

	int64_t peak_workers = 0;
	std::optional<time::time_t> defeat_since;
	bool defeat_aid_sent = false;
	time::time_t market_retry = time::time_t::zero();
	time::time_t tribute_retry = time::time_t::zero();
	time::time_t route_scan_at = time::time_t::zero();
	std::map<entity_id_t, time::time_t> route_retries;
};

} // namespace openage::gamestate::ai
