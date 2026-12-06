// Copyright 2026+ the openage authors. See copying.md for legal info.

module;

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "config.h"
#include "coord/phys.h"
#include "coord/tile.h"
#include "cvar/cvar.h"
#include "event/event_loop.h"
#include "event/eventhandler.h"
#include "gamestate/component/api/attack.h"
#include "gamestate/component/api/build.h"
#include "gamestate/component/api/footprint.h"
#include "gamestate/component/api/gather.h"
#include "gamestate/component/api/live.h"
#include "gamestate/component/api/move.h"
#include "gamestate/component/internal/command_queue.h"
#include "gamestate/component/internal/ownership.h"
#include "gamestate/component/internal/position.h"
#include "gamestate/component/types.h"
#include "gamestate/entity_factory.h"
#include "gamestate/event/economy_action.h"
#include "gamestate/event/send_command.h"
#include "gamestate/game.h"
#include "gamestate/game_entity.h"
#include "gamestate/game_state.h"
#include "gamestate/map.h"
#include "gamestate/player.h"
#include "gamestate/save_load.h"
#include "gamestate/simulation.h"
#include "gamestate/system/idle.h"
#include "gamestate/system/move.h"
#include "gamestate/terrain.h"
#include "gamestate/terrain_chunk.h"
#include "gamestate/terrain_factory.h"
#include "gamestate/types.h"
#include "log/log.h"
#include "pathfinding/grid_astar.h"
#include "pathfinding/navigation_service.h"
#include "scenario/dynamic_occupancy.h"
#include "scenario/static_occupancy_grid.h"
#include "scenario/swept_aabb.h"
#include "testing/testing.h"
#include "time/time.h"
#include "time/time_loop.h"
#include "util/fslike/directory.h"

export module openage.gamestate.commerce;

import nyan;
import openage.gamestate.naval;

export namespace openage::gamestate::commerce {

inline const nyan::fqon_t RES_FOOD = "de2_base.data.util.resource.types.Food";
inline const nyan::fqon_t RES_WOOD = "de2_base.data.util.resource.types.Wood";
inline const nyan::fqon_t RES_GOLD = "de2_base.data.util.resource.types.Gold";
inline const nyan::fqon_t RES_STONE = "de2_base.data.util.resource.types.Stone";

inline const nyan::fqon_t GUILDS_TECH = "de2_base.data.tech.generic.guilds.guilds.Guilds";
inline const nyan::fqon_t COINAGE_TECH = "de2_base.data.tech.generic.coinage.coinage.Coinage";
inline const nyan::fqon_t BANKING_TECH = "de2_base.data.tech.generic.banking.banking.Banking";
inline const nyan::fqon_t CARAVAN_TECH = "de2_base.data.tech.generic.caravan.caravan.Caravan";

inline const nyan::fqon_t MARKET_FQON = "de2_base.data.game_entity.generic.market.market.Market";
inline const nyan::fqon_t TRADE_CART_FQON = "de2_base.data.game_entity.generic.trade_cart.trade_cart.TradeCart";
inline const nyan::fqon_t TRADE_COG_FQON = "de2_base.data.game_entity.generic.trade_cog.trade_cog.TradeCog";
inline const nyan::fqon_t MARKET_TRADE_ROUTE =
	"de2_base.data.game_entity.generic.market.market.Market.TradePost.AoE2MarketTradeRoute";
inline const nyan::fqon_t DOCK_TRADE_ROUTE =
	"de2_base.data.game_entity.generic.dock.dock.Dock.TradePost.AoE2DockTradeRoute";

/** Quote summary for buying or selling a commodity at the Market. */
struct MarketQuote {
	int64_t gold_amount = 0;
	int64_t commodity_amount = 0;
	int64_t final_price = 0;
	double fee_rate = 0.30;
};

namespace detail {

using component::component_t;
using component::FootprintBounds;

std::optional<player_id_t> owner_of(GameEntity &entity, const time::time_t &at) {
	const auto owner = entity.try_get_component_as<component::Ownership>(component_t::OWNERSHIP);
	return owner ? std::make_optional(owner->get_owners().get(at)) : std::nullopt;
}

coord::phys3 position_of(GameEntity &entity, const time::time_t &at) {
	const auto pos = entity.try_get_component_as<component::Position>(component_t::POSITION);
	return pos ? pos->get_positions().get(at) : coord::phys3{0, 0, 0};
}

bool is_completed_building(GameEntity &entity) {
	const auto build = entity.try_get_component_as<component::Build>(component_t::BUILD);
	return not build or not build->is_under_construction();
}

std::string to_lower_copy(std::string_view input) {
	std::string out{input};
	for (char &c : out) {
		c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
	}
	return out;
}

std::optional<nyan::fqon_t> resource_from_string(std::string_view text) {
	const auto lower = to_lower_copy(text);
	if (lower == "food" or text == RES_FOOD) {
		return RES_FOOD;
	}
	if (lower == "wood" or text == RES_WOOD) {
		return RES_WOOD;
	}
	if (lower == "gold" or text == RES_GOLD) {
		return RES_GOLD;
	}
	if (lower == "stone" or text == RES_STONE) {
		return RES_STONE;
	}
	return std::nullopt;
}

const char *commodity_label(MarketCommodity commodity) {
	switch (commodity) {
	case MarketCommodity::Food: return "Food";
	case MarketCommodity::Wood: return "Wood";
	case MarketCommodity::Stone: return "Stone";
	}
	return "Food";
}

bool shares_trade_route(const GameEntity &trader, const GameEntity &post) {
	for (const auto &tr : trader.trader_routes) {
		if (std::ranges::find(post.trade_post_routes, tr) != post.trade_post_routes.end()) {
			return true;
		}
	}
	return false;
}

double reach_margin(const GameEntity &site, size_t axis) {
	const double r = site.has_footprint()
	                     ? (axis == 0 ? site.footprint().radius_x() : site.footprint().radius_y())
	                     : 0.5;
	return r + 1.5;
}

bool near_post(const coord::phys3 &trader, const GameEntity &post, const coord::phys3 &center) {
	return std::abs((trader.ne - center.ne).to_double()) <= reach_margin(post, 0)
	   and std::abs((trader.se - center.se).to_double()) <= reach_margin(post, 1);
}

std::vector<coord::phys3> approach_post(
	const Map &map,
	GameEntity &trader,
	const coord::phys3 &from,
	GameEntity &post,
	const coord::phys3 &center) {
	const auto nav = map.get_navigation_service(trader);
	if (not nav) {
		return {};
	}
	const auto start_tile = from.to_tile();
	const auto base_tile = center.to_tile();
	const scenario::CellPosition start_cell{static_cast<int>(start_tile.ne), static_cast<int>(start_tile.se)};
	const pathfinding::MoverFootprint mover{
		trader.has_footprint() ? trader.footprint().radius_x() : 0.3,
		trader.has_footprint() ? trader.footprint().radius_y() : 0.3,
	};
	if (not nav->is_walkable_for_mover(start_cell, mover)) {
		return {};
	}
	const double rx = post.has_footprint() ? post.footprint().radius_x() : 0.5;
	const double ry = post.has_footprint() ? post.footprint().radius_y() : 0.5;
	const int dx = static_cast<int>(std::ceil(rx + 1.5));
	const int dy = static_cast<int>(std::ceil(ry + 1.5));
	const auto occ = map.get_dynamic_occupancy();
	auto bounds_at = [&](const coord::phys3 &p) {
		const double x = p.ne.to_double();
		const double y = p.se.to_double();
		return FootprintBounds{x - mover.radius_x, y - mover.radius_y, x + mover.radius_x, y + mover.radius_y};
	};
	auto can_move = [&](const coord::phys3 &a, const coord::phys3 &b) {
		return not occ or occ->can_occupy(trader.get_id(), ::openage::scenario::swept_aabb(bounds_at(a), bounds_at(b)));
	};

	struct Candidate {
		scenario::CellPosition cell;
		coord::phys3 goal;
		int dist;
	};
	std::vector<Candidate> candidates;
	for (int ox = -dx; ox <= dx; ++ox) {
		for (int oy = -dy; oy <= dy; ++oy) {
			const coord::tile tile{base_tile.ne + ox, base_tile.se + oy};
			const auto goal = tile.to_phys3_center();
			if (not near_post(goal, post, center)) {
				continue;
			}
			if (std::abs((goal.ne - center.ne).to_double()) <= rx + mover.radius_x
			    and std::abs((goal.se - center.se).to_double()) <= ry + mover.radius_y) {
				continue;
			}
			const scenario::CellPosition cell{static_cast<int>(tile.ne), static_cast<int>(tile.se)};
			if (not nav->is_walkable_for_mover(cell, mover)) {
				continue;
			}
			if (occ and not occ->can_occupy(trader.get_id(), bounds_at(goal))) {
				continue;
			}
			const int dist = std::max(std::abs(cell.x - start_cell.x), std::abs(cell.y - start_cell.y));
			candidates.push_back({cell, goal, dist});
		}
	}
	std::ranges::sort(candidates, [](const Candidate &a, const Candidate &b) {
		return std::tuple{a.dist, a.cell.x, a.cell.y} < std::tuple{b.dist, b.cell.x, b.cell.y};
	});

	std::vector<coord::phys3> best;
	size_t shortest = std::numeric_limits<size_t>::max();
	for (const auto &cand : candidates) {
		if (static_cast<size_t>(cand.dist) + 1 >= shortest) {
			break;
		}
		const auto path = nav->request_path(start_cell, cand.cell, mover, [&](scenario::CellPosition a, scenario::CellPosition b) {
			return can_move(a == start_cell ? from : coord::tile{a.x, a.y}.to_phys3_center(),
			                coord::tile{b.x, b.y}.to_phys3_center());
		});
		if (path.result == pathfinding::GridAStarPathfinder::Result::START_BLOCKED) {
			return {};
		}
		if (path.result == pathfinding::GridAStarPathfinder::Result::PATH_FOUND
		    and (path.waypoints.size() > 1 or can_move(from, cand.goal))
		    and path.waypoints.size() < shortest) {
			best = {from};
			for (size_t i = 1; i < path.waypoints.size(); ++i) {
				best.push_back(coord::tile{path.waypoints[i].x, path.waypoints[i].y}.to_phys3_center());
			}
			if (best.size() == 1 and from != cand.goal) {
				best.push_back(cand.goal);
			}
			shortest = path.waypoints.size();
		}
	}
	return best;
}

} // namespace detail

nyan::fqon_t commodity_resource_fqon(MarketCommodity commodity) {
	switch (commodity) {
	case MarketCommodity::Food: return RES_FOOD;
	case MarketCommodity::Wood: return RES_WOOD;
	case MarketCommodity::Stone: return RES_STONE;
	}
	return RES_FOOD;
}

std::optional<MarketCommodity> commodity_from_string(std::string_view text) {
	const auto lower = detail::to_lower_copy(text);
	if (lower == "food" or text == RES_FOOD) {
		return MarketCommodity::Food;
	}
	if (lower == "wood" or text == RES_WOOD) {
		return MarketCommodity::Wood;
	}
	if (lower == "stone" or text == RES_STONE) {
		return MarketCommodity::Stone;
	}
	return std::nullopt;
}

bool player_has_completed_market(const GameState &state, player_id_t owner, const time::time_t &at) {
	for (const auto &[id, entity] : state.get_game_entities()) {
		if (not entity or entity->is_dead()) {
			continue;
		}
		if (not entity->definition.ends_with(".Market")) {
			continue;
		}
		if (detail::owner_of(*entity, at) != owner) {
			continue;
		}
		if (detail::is_completed_building(*entity)) {
			return true;
		}
	}
	return false;
}

double market_fee_rate(const MarketPriceState &market, const Player &player) {
	return player.has_researched(GUILDS_TECH) ? market.guilds_fee : market.base_fee;
}

double tribute_tax_rate(const Player &player) {
	if (player.has_researched(BANKING_TECH)) {
		return 0.0;
	}
	if (player.has_researched(COINAGE_TECH)) {
		return 0.20;
	}
	return 0.30;
}

/** Shared rounded tax quote. The executor checks the result for overflow. */
double rounded_tribute_tax(int64_t amount, double rate) {
	return std::ceil(static_cast<double>(amount) * rate);
}

/** Active mutual allies are eligible for autonomous trade and tribute. */
bool is_active_ally(const GameState &game, player_id_t player, player_id_t other) {
	return player != other and game.get_players().contains(other)
	    and not game.get_player(other)->is_gaia and not game.get_player(other)->is_eliminated()
	    and game.are_allied(player, other);
}

MarketQuote quote_market_buy(
	const MarketPriceState &market,
	const Player &player,
	MarketCommodity commodity,
	int64_t lots) {
	const int64_t clamped_lots = std::clamp<int64_t>(lots, 1, 50);
	const double fee = market_fee_rate(market, player);
	int64_t price = market.price_for(commodity);
	int64_t total_gold = 0;
	for (int64_t i = 0; i < clamped_lots; ++i) {
		total_gold += std::max<int64_t>(1, static_cast<int64_t>(std::llround(static_cast<double>(price) * (1.0 + fee))));
		price = std::min(market.max_price, price + market.price_step);
	}
	return MarketQuote{total_gold, clamped_lots * market.lot_size, price, fee};
}

MarketQuote quote_market_sell(
	const MarketPriceState &market,
	const Player &player,
	MarketCommodity commodity,
	int64_t lots) {
	const int64_t clamped_lots = std::clamp<int64_t>(lots, 1, 50);
	const double fee = market_fee_rate(market, player);
	int64_t price = market.price_for(commodity);
	int64_t total_gold = 0;
	for (int64_t i = 0; i < clamped_lots; ++i) {
		total_gold += std::max<int64_t>(1, static_cast<int64_t>(std::llround(static_cast<double>(price) * (1.0 - fee))));
		price = std::max(market.min_price, price - market.price_step);
	}
	return MarketQuote{total_gold, clamped_lots * market.lot_size, price, fee};
}

/** AoE2 DE quadratic distance formula between two trade posts. */
int64_t compute_trade_gold(double distance_tiles, double map_size_tiles, bool /*is_water_cog*/) {
	const double d = std::max(1.0, distance_tiles);
	const double m = std::max(1.0, map_size_tiles);
	const double gold = (0.46 * d * d / m) + (0.135 * d);
	return std::clamp<int64_t>(static_cast<int64_t>(std::llround(gold)), 1, 500);
}

/** Global Market commodity buy/sell handler (`game.market_exchange`). */
class MarketExchangeHandler final : public openage::event::OnceEventHandler {
public:
	using ChangeCallback = std::function<void(time::time_t)>;

	explicit MarketExchangeHandler(ChangeCallback on_change = {}) :
		OnceEventHandler{"game.market_exchange"},
		on_change{std::move(on_change)} {}

	void setup_event(const std::shared_ptr<openage::event::Event> &,
	                 const std::shared_ptr<openage::event::State> &) override {}

	time::time_t predict_invoke_time(const std::shared_ptr<openage::event::EventEntity> &,
	                                 const std::shared_ptr<openage::event::State> &,
	                                 const time::time_t &at) override {
		return at;
	}

	void invoke(openage::event::EventLoop &,
	            const std::shared_ptr<openage::event::EventEntity> &,
	            const std::shared_ptr<openage::event::State> &state,
	            const time::time_t &at,
	            const param_map &params) override {
		auto game = std::static_pointer_cast<GameState>(state);
		const auto player_id = params.get("player", player_id_t{});
		if (not game->get_players().contains(player_id)) {
			return;
		}
		auto player = game->get_player(player_id);
		if (not player or player->is_gaia or player->is_eliminated()) {
			return;
		}
		if (not player_has_completed_market(*game, player_id, at)) {
			game->set_action_feedback(player_id, "Build a Market first.", true);
			return;
		}

		std::optional<MarketCommodity> commodity;
		if (params.check_type<MarketCommodity>("commodity")) {
			commodity = params.get("commodity", MarketCommodity::Food);
		}
		else if (params.check_type<std::string>("commodity")) {
			commodity = commodity_from_string(params.get("commodity", std::string{}));
		}
		if (not commodity) {
			game->set_action_feedback(player_id, "Unsupported Market commodity.", true);
			return;
		}

		const bool buy = params.get("buy", true);
		const int64_t lots = std::clamp<int64_t>(params.get("lots", int64_t{1}), 1, 50);
		auto market = game->get_market_state();
		const auto res_fqon = commodity_resource_fqon(*commodity);

		if (buy) {
			const auto quote = quote_market_buy(market, *player, *commodity, lots);
			if (not player->has_enough(RES_GOLD, quote.gold_amount)) {
				game->set_action_feedback(player_id, "Not enough Gold to buy at the Market.", true);
				return;
			}
			player->spend(RES_GOLD, quote.gold_amount);
			player->add_resource(res_fqon, quote.commodity_amount);
			market.set_price(*commodity, quote.final_price);
			game->set_market_state(market);
			game->set_action_feedback(
				player_id,
				"Bought " + std::to_string(quote.commodity_amount) + " " + detail::commodity_label(*commodity)
				+ " for " + std::to_string(quote.gold_amount) + " Gold.",
				false);
		}
		else {
			const auto quote = quote_market_sell(market, *player, *commodity, lots);
			if (not player->has_enough(res_fqon, quote.commodity_amount)) {
				game->set_action_feedback(player_id, "Not enough commodity stock to sell.", true);
				return;
			}
			player->spend(res_fqon, quote.commodity_amount);
			player->add_resource(RES_GOLD, quote.gold_amount);
			market.set_price(*commodity, quote.final_price);
			game->set_market_state(market);
			game->set_action_feedback(
				player_id,
				"Sold " + std::to_string(quote.commodity_amount) + " " + detail::commodity_label(*commodity)
				+ " for " + std::to_string(quote.gold_amount) + " Gold.",
				false);
		}

		game->invalidate_economies();
		game->update_player_economies(at);
		if (this->on_change) {
			this->on_change(at);
		}
	}

private:
	ChangeCallback on_change;
};

/** Continuous Trade Cart & Trade Cog caravan trading handler (`game.trade`). */
class TradeHandler final : public openage::event::OnceEventHandler {
public:
	using ChangeCallback = std::function<void(time::time_t)>;

	enum class Phase { Start, ToTarget, ToHome };

	explicit TradeHandler(ChangeCallback on_change = {}) :
		OnceEventHandler{"game.trade"},
		on_change{std::move(on_change)} {}

	void setup_event(const std::shared_ptr<openage::event::Event> &,
	                 const std::shared_ptr<openage::event::State> &) override {}

	time::time_t predict_invoke_time(const std::shared_ptr<openage::event::EventEntity> &,
	                                 const std::shared_ptr<openage::event::State> &,
	                                 const time::time_t &at) override {
		return at;
	}

	void invoke(openage::event::EventLoop &loop,
	            const std::shared_ptr<openage::event::EventEntity> &target,
	            const std::shared_ptr<openage::event::State> &state,
	            const time::time_t &at,
	            const param_map &params) override {
		auto game = std::static_pointer_cast<GameState>(state);
		const auto trader_id = params.get("trader_id", entity_id_t{0});
		if (not game->has_game_entity(trader_id)) {
			return;
		}
		auto trader = game->get_game_entity(trader_id);
		const auto owner_opt = detail::owner_of(*trader, at);
		if (not owner_opt or trader->is_dead() or trader->is_embarked()
		    or trader->trader_routes.empty() or not trader->has_component(detail::component_t::MOVE)) {
			return;
		}
		const auto owner = *owner_opt;
		if (game->get_player(owner)->is_eliminated()) {
			return;
		}
		if (params.check_type<player_id_t>("issuer")
		    and params.get("issuer", player_id_t{}) != owner) {
			return;
		}

		auto phase = params.get("phase", Phase::Start);
		const bool allied_only = params.get("allied_only", false);
		auto stop_trading = [&](std::string msg, bool err) {
			trader->trade_state.active = false;
			if (not msg.empty()) {
				game->set_action_feedback(owner, std::move(msg), err);
			}
			if (trader->has_component(detail::component_t::IDLE)) {
				system::Idle::idle(trader, at);
			}
		};

		auto valid_partner_post = [&](entity_id_t pid) -> std::shared_ptr<GameEntity> {
			if (not game->has_game_entity(pid)) {
				return nullptr;
			}
			auto post = game->get_game_entity(pid);
			const auto post_owner = detail::owner_of(*post, at);
			if (not post_owner or post->is_dead() or not detail::is_completed_building(*post)
			    or *post_owner == owner or not detail::shares_trade_route(*trader, *post)) {
				return nullptr;
			}
			const auto post_player = game->get_player(*post_owner);
			if (post_player->is_gaia or post_player->is_eliminated()
			    or (allied_only and not is_active_ally(*game, owner, *post_owner))) {
				return nullptr;
			}
			return post;
		};

		auto valid_home_post = [&](entity_id_t pid) -> std::shared_ptr<GameEntity> {
			if (not game->has_game_entity(pid)) {
				return nullptr;
			}
			auto post = game->get_game_entity(pid);
			if (post->is_dead() or detail::owner_of(*post, at) != owner
			    or not detail::is_completed_building(*post)
			    or not detail::shares_trade_route(*trader, *post)) {
				return nullptr;
			}
			return post;
		};

		auto find_nearest_home = [&](const coord::phys3 &from) -> std::shared_ptr<GameEntity> {
			std::shared_ptr<GameEntity> best;
			double best_dist = std::numeric_limits<double>::infinity();
			for (const auto &[id, e] : game->get_game_entities()) {
				auto candidate = valid_home_post(id);
				if (not candidate) {
					continue;
				}
				const auto p = detail::position_of(*candidate, at);
				const double d = std::hypot((p.ne - from.ne).to_double(), (p.se - from.se).to_double());
				if (d < best_dist or (d == best_dist and (not best or id < best->get_id()))) {
					best = std::move(candidate);
					best_dist = d;
				}
			}
			return best;
		};

		if (phase == Phase::Start) {
			const auto target_post_id = params.get("target_post_id", entity_id_t{0});
			auto target_post = valid_partner_post(target_post_id);
			if (not target_post) {
				stop_trading("Select another active player's completed Market or Dock to trade.", true);
				return;
			}
			auto home_post = find_nearest_home(detail::position_of(*trader, at));
			if (not home_post) {
				stop_trading("You need an owned Market or Dock to complete a trade route.", true);
				return;
			}
			++trader->repair_order;
			++trader->heal_order;
			++trader->construction_order;
			++trader->transport_order;
			if (auto gather = trader->try_get_component_as<component::Gather>(detail::component_t::GATHER)) {
				gather->cancel_order();
			}
			if (auto attack = trader->try_get_component_as<component::Attack>(detail::component_t::ATTACK)) {
				attack->stop_attack();
			}
			if (auto queue = trader->try_get_component_as<component::CommandQueue>(detail::component_t::COMMANDQUEUE)) {
				while (not queue->get_queue().empty(at)) {
					queue->pop_command(at);
				}
			}
			system::Move::halt(trader, game, at);
			++trader->trade_state.order;
			trader->trade_state.active = true;
			trader->trade_state.home_post = home_post->get_id();
			trader->trade_state.target_post = target_post->get_id();
			phase = trader->trade_state.carried_gold > 0 ? Phase::ToHome : Phase::ToTarget;
		}
		else if (not trader->trade_state.active or params.get("order", uint64_t{0}) != trader->trade_state.order) {
			return;
		}

		const auto map = game->get_map();
		if (not map) {
			stop_trading("", false);
			return;
		}
		const auto map_span = static_cast<double>(std::max(map->get_size()[0], map->get_size()[1]));
		auto schedule = [&](Phase next, const time::time_t &delay) {
			loop.create_event("game.trade", target, state, at + delay, {
				{"trader_id", trader_id},
				{"phase", next},
				{"order", trader->trade_state.order},
				{"allied_only", allied_only},
			});
		};

		if (phase == Phase::ToTarget) {
			auto partner = valid_partner_post(trader->trade_state.target_post);
			if (not partner) {
				stop_trading("Trade partner post is no longer available.", true);
				return;
			}
			auto home = valid_home_post(trader->trade_state.home_post);
			if (not home) {
				home = find_nearest_home(detail::position_of(*trader, at));
				if (not home) {
					stop_trading("No owned Market or Dock remains for trade return.", true);
					return;
				}
				trader->trade_state.home_post = home->get_id();
			}
			const auto t_pos = detail::position_of(*trader, at);
			const auto p_pos = detail::position_of(*partner, at);
			if (detail::near_post(t_pos, *partner, p_pos)) {
				const auto h_pos = detail::position_of(*home, at);
				const double dist = std::hypot((h_pos.ne - p_pos.ne).to_double(),
				                               (h_pos.se - p_pos.se).to_double());
				trader->trade_state.carried_gold = compute_trade_gold(
					dist, map_span, trader->get_path_type().ends_with(".Water"));
				trader->trade_state.returning = true;
				schedule(Phase::ToHome, time::time_t::zero());
				return;
			}
			auto route = detail::approach_post(*map, *trader, t_pos, *partner, p_pos);
			if (route.empty()) {
				stop_trading("Trader cannot reach the target Market or Dock.", true);
				return;
			}
			const auto dur = system::Move::move_along_path(trader, game, std::move(route), at);
			if (dur > time::time_t::zero()) {
				schedule(Phase::ToTarget, dur);
			}
			else {
				stop_trading("Trade route movement failed.", true);
			}
			return;
		}

		if (phase == Phase::ToHome) {
			auto home = valid_home_post(trader->trade_state.home_post);
			if (not home) {
				home = find_nearest_home(detail::position_of(*trader, at));
				if (not home) {
					stop_trading("No owned Market or Dock remains to unload trade gold.", true);
					return;
				}
				trader->trade_state.home_post = home->get_id();
			}
			const auto t_pos = detail::position_of(*trader, at);
			const auto h_pos = detail::position_of(*home, at);
			if (detail::near_post(t_pos, *home, h_pos)) {
				if (trader->trade_state.carried_gold > 0) {
					auto owner_player = game->get_player(owner);
					owner_player->add_resource(RES_GOLD, trader->trade_state.carried_gold);
					owner_player->trade_profit += trader->trade_state.carried_gold;
					trader->trade_state.carried_gold = 0;
					game->invalidate_economies();
					game->update_player_economies(at);
					if (this->on_change) {
						this->on_change(at);
					}
				}
				trader->trade_state.returning = false;
				if (valid_partner_post(trader->trade_state.target_post)) {
					schedule(Phase::ToTarget, time::time_t::zero());
				}
				else {
					stop_trading("Trade route complete; partner post destroyed.", false);
				}
				return;
			}
			auto route = detail::approach_post(*map, *trader, t_pos, *home, h_pos);
			if (route.empty()) {
				stop_trading("Trader cannot return to home Market or Dock.", true);
				return;
			}
			const auto dur = system::Move::move_along_path(trader, game, std::move(route), at);
			if (dur > time::time_t::zero()) {
				schedule(Phase::ToHome, dur);
			}
			else {
				stop_trading("Trade return movement failed.", true);
			}
		}
	}

private:
	ChangeCallback on_change;
};

/** Diplomatic tribute handler between any non-Gaia players (`game.tribute`). */
class TributeHandler final : public openage::event::OnceEventHandler {
public:
	using ChangeCallback = std::function<void(time::time_t)>;

	explicit TributeHandler(ChangeCallback on_change = {}) :
		OnceEventHandler{"game.tribute"},
		on_change{std::move(on_change)} {}

	void setup_event(const std::shared_ptr<openage::event::Event> &,
	                 const std::shared_ptr<openage::event::State> &) override {}

	time::time_t predict_invoke_time(const std::shared_ptr<openage::event::EventEntity> &,
	                                 const std::shared_ptr<openage::event::State> &,
	                                 const time::time_t &at) override {
		return at;
	}

	void invoke(openage::event::EventLoop &,
	            const std::shared_ptr<openage::event::EventEntity> &,
	            const std::shared_ptr<openage::event::State> &state,
	            const time::time_t &at,
	            const param_map &params) override {
		auto game = std::static_pointer_cast<GameState>(state);
		const auto sender_id = params.check_type<player_id_t>("sender")
		                           ? params.get("sender", player_id_t{})
		                           : params.get("source", player_id_t{});
		const auto receiver_id = params.check_type<player_id_t>("receiver")
		                             ? params.get("receiver", player_id_t{})
		                             : params.get("target", player_id_t{});
		if (sender_id == receiver_id
		    or not game->get_players().contains(sender_id)
		    or not game->get_players().contains(receiver_id)) {
			return;
		}
		auto sender = game->get_player(sender_id);
		auto receiver = game->get_player(receiver_id);
		const bool allow_gaia_source = params.get("allow_gaia_source", false);
		if (not sender or not receiver or receiver->is_gaia or receiver->is_eliminated()
		    or sender->is_eliminated() or (sender->is_gaia and not allow_gaia_source)) {
			return;
		}
		if (params.get("allied_only", false) and not is_active_ally(*game, sender_id, receiver_id)) {
			return;
		}
		const auto amount = params.get("amount", int64_t{0});
		if (amount <= 0) {
			return;
		}
		const auto res_opt = detail::resource_from_string(params.get("resource", std::string{}));
		if (not res_opt) {
			game->set_action_feedback(sender_id, "Unsupported tribute resource.", true);
			return;
		}
		const bool bypass_market = params.get("bypass_market", false);
		if (not bypass_market and not sender->is_gaia
		    and not player_has_completed_market(*game, sender_id, at)) {
			game->set_action_feedback(sender_id, "Build a Market before sending tribute.", true);
			return;
		}

		double tax_rate = sender->is_gaia ? 0.0 : tribute_tax_rate(*sender);
		if (const double tax_override = params.get("tax_override", -1.0); tax_override >= 0.0) {
			tax_rate = tax_override;
		}
		const auto max_amount = std::numeric_limits<int64_t>::max();
		const auto rounded_tax = rounded_tribute_tax(amount, tax_rate);
		if (not std::isfinite(rounded_tax) or rounded_tax >= static_cast<double>(max_amount)
		    or receiver->get_resource(*res_opt) > max_amount - amount) {
			game->set_action_feedback(sender_id, "Tribute amount is too large.", true);
			return;
		}
		const auto tax = static_cast<int64_t>(rounded_tax);
		if (tax > max_amount - amount) {
			game->set_action_feedback(sender_id, "Tribute amount including tax is too large.", true);
			return;
		}
		const auto total_cost = amount + tax;

		if (sender->is_gaia) {
			const int64_t available = std::min(total_cost, sender->get_resource(*res_opt));
			if (available > 0) {
				sender->spend(*res_opt, available);
			}
			receiver->add_resource(*res_opt, amount);
		}
		else {
			if (not sender->has_enough(*res_opt, total_cost)) {
				game->set_action_feedback(
					sender_id,
					"Not enough resources for tribute (requires " + std::to_string(total_cost) + " including tax).",
					true);
				return;
			}
			sender->spend(*res_opt, total_cost);
			receiver->add_resource(*res_opt, amount);
		}

		game->record_tribute(TributeRecord{
			sender_id,
			receiver_id,
			*res_opt,
			amount,
			tax,
			at.to_double(),
		});
		game->invalidate_economies();
		game->update_player_economies(at);
		game->set_action_feedback(
			sender_id,
			"Sent " + std::to_string(amount) + " tribute to " + game->get_player_name(receiver_id) + ".",
			false);
		game->set_action_feedback(
			receiver_id,
			"Received " + std::to_string(amount) + " tribute from " + game->get_player_name(sender_id) + ".",
			false);
		if (this->on_change) {
			this->on_change(at);
		}
	}

private:
	ChangeCallback on_change;
};

/** Active player resignation & post-resignation cleanup handler (`game.resign`). */
class ResignHandler final : public openage::event::OnceEventHandler {
public:
	using ResignCallback = std::function<void(player_id_t, const std::string &, time::time_t)>;

	ResignHandler(std::shared_ptr<event::EconomyActionHandler> economy_handler, ResignCallback on_resign = {}) :
		OnceEventHandler{"game.resign"},
		economy_handler{std::move(economy_handler)},
		on_resign{std::move(on_resign)} {}

	void setup_event(const std::shared_ptr<openage::event::Event> &,
	                 const std::shared_ptr<openage::event::State> &) override {}

	time::time_t predict_invoke_time(const std::shared_ptr<openage::event::EventEntity> &,
	                                 const std::shared_ptr<openage::event::State> &,
	                                 const time::time_t &at) override {
		return at;
	}

	void invoke(openage::event::EventLoop &loop,
	            const std::shared_ptr<openage::event::EventEntity> &target,
	            const std::shared_ptr<openage::event::State> &state,
	            const time::time_t &at,
	            const param_map &params) override {
		auto game = std::static_pointer_cast<GameState>(state);
		const auto player_id = params.get("player", player_id_t{});
		const auto reason = params.get("reason", std::string{"resigned"});
		if (not game->get_players().contains(player_id)) {
			return;
		}
		auto player = game->get_player(player_id);
		if (not player or player->is_gaia or player->is_eliminated()) {
			return;
		}

		player->status = PlayerStatus::Resigned;
		player->resigned_at = at.to_double();
		player->defeat_reason = reason;

		if (this->economy_handler) {
			this->economy_handler->cancel_player_jobs(player_id);
		}

		std::vector<entity_id_t> owned_ids;
		for (const auto &[id, entity] : game->get_game_entities()) {
			if (not entity or entity->is_dead()) {
				continue;
			}
			if (detail::owner_of(*entity, at) == player_id) {
				owned_ids.push_back(id);
			}
		}
		std::ranges::sort(owned_ids);

		for (const auto eid : owned_ids) {
			if (not game->has_game_entity(eid)) {
				continue;
			}
			auto entity = game->get_game_entity(eid);
			++entity->repair_order;
			++entity->heal_order;
			++entity->construction_order;
			++entity->transport_order;
			entity->trade_state.active = false;
			++entity->trade_state.order;
			if (entity->building_site != 0) {
				loop.create_event("game.construction", target, state, at, {
					{"entity_id", entity->building_site},
					{"worker", eid},
					{"depart", true},
				});
				entity->building_site = 0;
			}
			if (auto gather = entity->try_get_component_as<component::Gather>(detail::component_t::GATHER)) {
				gather->cancel_order();
			}
			if (auto attack = entity->try_get_component_as<component::Attack>(detail::component_t::ATTACK)) {
				attack->stop_attack();
			}
			if (auto queue = entity->try_get_component_as<component::CommandQueue>(detail::component_t::COMMANDQUEUE)) {
				while (not queue->get_queue().empty(at)) {
					queue->pop_command(at);
				}
			}
			if (entity->has_component(detail::component_t::MOVE)) {
				system::Move::halt(entity, game, at);
			}
			if (entity->embarked_in and game->has_game_entity(*entity->embarked_in)) {
				auto carrier = game->get_game_entity(*entity->embarked_in);
				std::erase(carrier->embarked_units, eid);
				entity->embarked_in.reset();
			}
			loop.create_event("game.death", target, state, at, {
				{"target_id", eid},
				{"killer", std::numeric_limits<player_id_t>::max()},
			});
		}

		game->invalidate_visibility();
		game->invalidate_economies();
		game->update_visibility(at);
		game->update_player_economies(at);
		game->set_action_feedback(player_id, "Player resigned.", false);

		if (this->on_resign) {
			this->on_resign(player_id, reason, at);
		}
	}

private:
	std::shared_ptr<event::EconomyActionHandler> economy_handler;
	ResignCallback on_resign;
};

namespace tests {

/** End-to-end Market exchange, TradeCart/TradeCog loops, Diplomacy tribute, and Resign cleanup. */
void market_trade_tribute_and_resign(const std::string &save_path) {
	auto directory = std::make_shared<util::fslike::Directory>(config::buildsystem_sourcefile_dir);
	const auto root = directory->root();
	auto sim = std::make_shared<GameSimulation>(
		root,
		std::make_shared<cvar::CVarManager>(root),
		std::make_shared<time::TimeLoop>());
	sim->set_modpacks({"de2_base"});
	sim->initialize();

	const auto loop = sim->get_event_loop();
	const auto factory = sim->get_entity_factory();
	const auto game = sim->get_game();
	const auto state = game->get_state();
	const auto commander = sim->get_commander();

	auto p0 = state->get_player(0);
	auto p1 = factory->add_player(loop, state, "", 1);
	auto p3 = factory->add_player(loop, state, "", 3);
	auto gaia = factory->add_player(loop, state, "", 2);
	gaia->is_gaia = true;
	state->add_player(p1);
	state->add_player(p3);
	state->add_player(gaia);
	state->set_stance(0, 1, DiplomaticStance::Ally, true);
	state->set_stance(1, 3, DiplomaticStance::Neutral, true);
	state->set_stance(0, 3, DiplomaticStance::Enemy, true);

	p0->add_resource(RES_FOOD, 500);
	p0->add_resource(RES_WOOD, 500);
	p0->add_resource(RES_GOLD, 1000);
	p0->add_resource(RES_STONE, 200);
	p1->add_resource(RES_GOLD, 500);
	p1->add_resource(RES_WOOD, 500);
	p3->add_resource(RES_GOLD, 500);

	// Mixed 24x16 map: y in [0..9] Land (Grass), y in [10..15] Water (Water).
	constexpr size_t W = 24;
	constexpr size_t H = 16;
	std::vector<nyan::fqon_t> tiles(W * H, "de2_base.data.terrain.grass.grass.Grass");
	for (size_t y = 10; y < H; ++y) {
		for (size_t x = 0; x < W; ++x) {
			tiles[y * W + x] = "de2_base.data.terrain.water.water.Water";
		}
	}
	TerrainFactory tf;
	std::vector<std::shared_ptr<TerrainChunk>> chunks;
	for (size_t cx = 0; cx < W; cx += 16) {
		const size_t cw = std::min<size_t>(16, W - cx);
		std::vector<nyan::fqon_t> sub(cw * H);
		std::vector<uint8_t> elev(cw * H, 0);
		for (size_t y = 0; y < H; ++y) {
			for (size_t x = 0; x < cw; ++x) {
				sub[y * cw + x] = tiles[y * W + cx + x];
			}
		}
		chunks.push_back(tf.add_chunk_with_tiles(
			state, util::Vector2s{cw, H}, coord::tile_delta{static_cast<coord::tile_t>(cx), 0}, sub, elev));
	}
	auto terrain = tf.add_terrain(util::Vector2s{W, H}, std::move(chunks));
	auto map = std::make_shared<Map>(state, terrain);
	auto occ = std::make_shared<scenario::StaticOccupancyGrid>(0, 0, static_cast<int>(W), static_cast<int>(H));
	map->set_terrain_navigation(occ, std::vector<component::FootprintBounds>{});
	state->set_map(map);
	state->set_fog_enabled(true);

	auto at = time::time_t::zero();
	auto spawn = [&](player_id_t owner, const nyan::fqon_t &fqon, double x, double y) {
		auto e = factory->add_game_entity(loop, state, owner, fqon, false);
		e->try_get_component_as<component::Position>(component::component_t::POSITION)->set_position(at, coord::phys3{x, y, 0.0});
		e->try_get_component_as<component::Ownership>(component::component_t::OWNERSHIP)->set_owner(at, owner);
		state->add_game_entity(e);
		register_entity_in_dynamic_occupancy(*map, *e, x, y);
		if (auto b = e->try_get_component_as<component::Build>(component::component_t::BUILD)) {
			b->set_progress(100);
		}
		return e;
	};

	// 1. Market exchange requires completed Market, charges 30% -> 15% with Guilds, shifts global prices.
	loop->create_event("game.market_exchange", commander, state, at, {
		{"player", player_id_t{0}}, {"commodity", std::string{"food"}}, {"buy", true},
	});
	loop->reach_time(at, state);
	TESTEQUALS(p0->get_resource(RES_GOLD), static_cast<int64_t>(1000));

	auto market0 = spawn(0, MARKET_FQON, 3.5, 4.5);
	auto market1 = spawn(1, MARKET_FQON, 19.5, 4.5);
	auto market3 = spawn(3, MARKET_FQON, 11.5, 4.5);

	// Market price starts at 100 for Food -> buy cost with 30% fee is 130, price becomes 103.
	loop->create_event("game.market_exchange", commander, state, at, {
		{"player", player_id_t{0}}, {"commodity", std::string{"food"}}, {"buy", true},
	});
	loop->reach_time(at, state);
	TESTEQUALS(p0->get_resource(RES_FOOD), static_cast<int64_t>(600));
	TESTEQUALS(p0->get_resource(RES_GOLD), static_cast<int64_t>(870));
	TESTEQUALS(state->get_market_state().food_price, static_cast<int64_t>(103));

	// Player 1 sells Stone (130 -> with 30% fee gains 91 gold, global stone price becomes 127).
	p1->add_resource(RES_STONE, 200);
	loop->create_event("game.market_exchange", commander, state, at, {
		{"player", player_id_t{1}}, {"commodity", std::string{"stone"}}, {"buy", false},
	});
	loop->reach_time(at, state);
	TESTEQUALS(p1->get_resource(RES_GOLD), static_cast<int64_t>(591));
	TESTEQUALS(state->get_market_state().stone_price, static_cast<int64_t>(127));

	// Guilds drops Market fee to 15%: buying 100 Wood (100 * 1.15 = 115 Gold).
	p0->record_research(GUILDS_TECH);
	loop->create_event("game.market_exchange", commander, state, at, {
		{"player", player_id_t{0}}, {"commodity", std::string{"wood"}}, {"buy", true},
	});
	loop->reach_time(at, state);
	TESTEQUALS(p0->get_resource(RES_WOOD), static_cast<int64_t>(600));
	TESTEQUALS(p0->get_resource(RES_GOLD), static_cast<int64_t>(870 - 115));

	// 2. TradeCart (Land Market<->Market) & TradeCog (Water Dock<->Dock) automatic round-trip trade.
	auto dock0 = spawn(0, naval::DOCK_FQON, 3.5, 11.5);
	auto dock1 = spawn(1, naval::DOCK_FQON, 19.5, 11.5);
	auto cart = spawn(0, TRADE_CART_FQON, 6.5, 4.5);
	auto cog = spawn(0, TRADE_COG_FQON, 5.5, 11.5);

	const int64_t gold_before_trade = p0->get_resource(RES_GOLD);
	loop->create_event("game.trade", commander, state, at, {
		{"trader_id", cart->get_id()},
		{"target_post_id", market1->get_id()},
		{"issuer", player_id_t{0}},
	});
	loop->create_event("game.trade", commander, state, at, {
		{"trader_id", cog->get_id()},
		{"target_post_id", dock1->get_id()},
		{"issuer", player_id_t{0}},
	});
	at += time::time_t::from_double(60.0);
	loop->reach_time(at, state);
	TESTEQUALS(p0->get_resource(RES_GOLD) > gold_before_trade, true);
	TESTEQUALS(p0->trade_profit > 0, true);
	TESTEQUALS(cart->trade_state.active and cog->trade_state.active, true);
	(void)market0;
	(void)dock0;

	// 3. Diplomatic Tribute: AI<->AI, Human<->AI, 30% -> 20% Coinage -> 0% Banking.
	const int64_t p0_gold0 = p0->get_resource(RES_GOLD);
	const int64_t p1_gold0 = p1->get_resource(RES_GOLD);
	loop->create_event("game.tribute", commander, state, at, {
		{"sender", player_id_t{0}}, {"receiver", player_id_t{1}},
		{"resource", std::string{"gold"}}, {"amount", int64_t{100}},
	});
	loop->reach_time(at, state);
	TESTEQUALS(p0->get_resource(RES_GOLD), p0_gold0 - 130);
	TESTEQUALS(p1->get_resource(RES_GOLD), p1_gold0 + 100);

	loop->create_event("game.tribute", commander, state, at, {
		{"sender", player_id_t{0}}, {"receiver", player_id_t{1}},
		{"resource", std::string{"gold"}}, {"amount", std::numeric_limits<int64_t>::max()},
	});
	loop->reach_time(at, state);
	TESTEQUALS(p0->get_resource(RES_GOLD), p0_gold0 - 130);
	TESTEQUALS(p1->get_resource(RES_GOLD), p1_gold0 + 100);
	TESTEQUALS(state->action_feedback_event(0).is_error, true);

	loop->create_event("game.tribute", commander, state, at, {
		{"sender", player_id_t{0}}, {"receiver", player_id_t{1}},
		{"resource", std::string{"de2_base.data.util.resource.types.Unknown"}}, {"amount", int64_t{100}},
	});
	loop->reach_time(at, state);
	TESTEQUALS(state->get_tribute_ledger().history.size(), size_t{1});
	TESTEQUALS(state->action_feedback_event(0).message, std::string{"Unsupported tribute resource."});

	// AI Player 1 -> AI Player 3 with Coinage (20% tax).
	p1->record_research(COINAGE_TECH);
	const int64_t p3_gold0 = p3->get_resource(RES_GOLD);
	loop->create_event("game.tribute", commander, state, at, {
		{"sender", player_id_t{1}}, {"receiver", player_id_t{3}},
		{"resource", std::string{"gold"}}, {"amount", int64_t{100}},
	});
	loop->reach_time(at, state);
	TESTEQUALS(p1->get_resource(RES_GOLD), p1_gold0 + 100 - 120);
	TESTEQUALS(p3->get_resource(RES_GOLD), p3_gold0 + 100);

	// Banking (0% tax) from Player 3 -> Human Player 0.
	p3->record_research(BANKING_TECH);
	const int64_t p0_gold_pre_bank = p0->get_resource(RES_GOLD);
	loop->create_event("game.tribute", commander, state, at, {
		{"sender", player_id_t{3}}, {"receiver", player_id_t{0}},
		{"resource", std::string{"gold"}}, {"amount", int64_t{100}},
	});
	loop->reach_time(at, state);
	TESTEQUALS(p0->get_resource(RES_GOLD), p0_gold_pre_bank + 100);
	TESTEQUALS(p3->get_resource(RES_GOLD), p3_gold0);
	TESTEQUALS(state->get_tribute_ledger().total_sent(0), static_cast<int64_t>(100));

	// 4. Resign AI Player 1: queued jobs canceled, entities + embarked cargo destroyed, commands rejected.
	auto tc1 = spawn(1, "de2_base.data.game_entity.generic.town_center.town_center.TownCenter", 17.5, 6.5);
	auto vil1 = spawn(1, "de2_base.data.game_entity.generic.villager.villager.Villager", 15.5, 8.5);
	auto trans1 = spawn(1, "de2_base.data.game_entity.generic.transport_ship.transport_ship.TransportShip", 15.5, 10.5);
	loop->create_event("game.transport", commander, state, at, {
		{"action", std::string{"embark"}},
		{"transport_id", trans1->get_id()},
		{"passenger_id", vil1->get_id()},
		{"issuer", player_id_t{1}},
	});
	at += time::time_t::from_double(15.0);
	loop->reach_time(at, state);
	TESTEQUALS(vil1->is_embarked(), true);

	const auto queue_opt = std::ranges::find_if(tc1->action_options, [](const ActionOption &opt) {
		return opt.subject.ends_with(".Villager");
	});
	if (queue_opt != tc1->action_options.end()) {
		p1->add_resource(RES_FOOD, 200);
		loop->create_event("game.economy_action", commander, state, at, {
			{"actor", tc1->get_id()}, {"option", queue_opt->id}, {"issuer", player_id_t{1}},
		});
		loop->reach_time(at, state);
		TESTEQUALS(sim->get_economy_handler()->busy(tc1->get_id()), true);
	}

	loop->create_event("game.resign", commander, state, at, {
		{"player", player_id_t{1}},
		{"reason", std::string{"test_resign"}},
	});
	at += time::time_t::from_double(1.0);
	loop->reach_time(at, state);

	TESTEQUALS(p1->is_resigned(), true);
	TESTEQUALS(p1->is_eliminated(), true);
	TESTEQUALS(state->visibility(1)->explored_tiles, W * H);
	TESTEQUALS(state->visibility(3)->explored_tiles < W * H, true);
	TESTEQUALS(sim->get_economy_handler()->busy(tc1->get_id()), false);
	TESTEQUALS(tc1->is_dead(), true);
	TESTEQUALS(trans1->is_dead(), true);
	TESTEQUALS(vil1->is_dead(), true);
	TESTEQUALS(market1->is_dead(), true);
	TESTEQUALS(dock1->is_dead(), true);

	// Subsequent market exchange from eliminated player must be ignored.
	const int64_t p1_gold_after_resign = p1->get_resource(RES_GOLD);
	loop->create_event("game.market_exchange", commander, state, at, {
		{"player", player_id_t{1}}, {"commodity", std::string{"food"}}, {"buy", true},
	});
	loop->reach_time(at, state);
	TESTEQUALS(p1->get_resource(RES_GOLD), p1_gold_after_resign);
	// Save after one player resigns, while another has a passenger aboard.
	auto transport = spawn(0, "de2_base.data.game_entity.generic.transport_ship.transport_ship.TransportShip", 10.5, 10.5);
	auto passenger = spawn(0, "de2_base.data.game_entity.generic.villager.villager.Villager", 10.5, 9.5);
	loop->create_event("game.transport", commander, state, at, {
		{"action", std::string{"embark"}},
		{"transport_id", transport->get_id()},
		{"passenger_id", passenger->get_id()},
		{"issuer", player_id_t{0}},
	});
	at += time::time_t{1};
	loop->reach_time(at, state);
	TESTEQUALS(passenger->is_embarked(), true);
	loop->create_event("game.diplomacy", commander, state, at, {
		{"source", player_id_t{0}}, {"target", player_id_t{3}}, {"stance", DiplomaticStance::Neutral},
	});
	loop->reach_time(at, state);
	TESTEQUALS(state->get_stance(0, 3) == DiplomaticStance::Neutral, true);
	TESTEQUALS(state->get_stance(3, 0) == DiplomaticStance::Enemy, true);
	spawn(0, "de2_base.data.game_entity.generic.house.house.House", 9.5, 6.5);
	const auto trainer = spawn(0, tc1->definition, 13.5, 6.5);
	const auto train = std::ranges::find_if(trainer->action_options, [](const ActionOption &option) {
		return option.kind == ActionKind::Train and option.subject.ends_with(".Villager");
	});
	TESTEQUALS(train != trainer->action_options.end(), true);
	const auto training_duration = time::time_t::from_double(train->seconds);
	TESTEQUALS(training_duration > time::time_t{2}, true);
	p0->add_resource(RES_FOOD, 200);
	for (int i = 0; i < 2; ++i) {
		loop->create_event("game.economy_action", commander, state, at,
		                   {{"actor", trainer->get_id()}, {"option", train->id}, {"issuer", player_id_t{0}}});
	}
	at += time::time_t{1};
	loop->reach_time(at, state);
	const auto economy = sim->get_economy_handler();
	const auto saved_queue = economy->queue_snapshot(trainer->get_id(), at);
	if (saved_queue.size() != 2) {
		TESTFAILMSG("Could not queue two villagers: " << state->action_feedback(0));
	}
	const auto pose = trainer->try_get_component_as<component::Position>(component::component_t::POSITION);
	const auto origin = pose->get_positions().get(at);
	const auto destination = origin + coord::phys3_delta{0.125, 0, 0};
	pose->set_position(at, origin);
	pose->set_position(at + time::time_t{4}, destination);
	pose->set_angle(at + time::time_t{2}, coord::phys_angle_t{90});
	const auto saved_at = at;
	const auto saved_food = p0->get_resource(RES_FOOD);
	const auto saved_prices = state->get_market_state();
	const auto saved_tributes = state->get_tribute_ledger().history.size();
	const auto saved_trade_profit = p0->trade_profit;
	std::string error;
	if (not GameSaveManager::save_to_file(*sim, save_path, &error)) {
		TESTFAILMSG(error);
	}
	state->set_stance(0, 3, DiplomaticStance::Enemy);
	state->set_stance(3, 0, DiplomaticStance::Ally);
	state->set_market_state(MarketPriceState{});
	state->set_tribute_ledger(TributeLedger{});
	p1->status = PlayerStatus::Active;
	p0->trade_profit = 0;
	at += time::time_t{1};
	loop->reach_time(at, state);
	if (not GameSaveManager::load_from_file(*sim, save_path, &error)) {
		TESTFAILMSG(error);
	}
	TESTEQUALS(state->get_stance(0, 3) == DiplomaticStance::Neutral, true);
	TESTEQUALS(state->get_stance(3, 0) == DiplomaticStance::Enemy, true);
	TESTEQUALS(state->get_market_state().stone_price, saved_prices.stone_price);
	TESTEQUALS(state->get_tribute_ledger().history.size(), saved_tributes);
	TESTEQUALS(p1->is_resigned(), true);
	TESTEQUALS(p0->trade_profit, saved_trade_profit);
	const auto &restored = state->get_game_entities();
	const auto carrier = std::ranges::find_if(restored, [](const auto &entry) {
		return entry.second->is_transport_ship() and not entry.second->embarked_units.empty();
	});
	TESTEQUALS(carrier != restored.end(), true);
	TESTEQUALS(carrier->second->embarked_units.size(), size_t{1});
	const auto loaded_passenger = state->get_game_entity(carrier->second->embarked_units.front());
	TESTEQUALS(loaded_passenger->embarked_in.value(), carrier->first);
	const auto resumed = std::ranges::find_if(restored, [&](const auto &entry) { return economy->busy(entry.first); });
	TESTEQUALS(resumed != restored.end(), true);
	const auto resumed_actor = resumed->first;
	const auto resumed_pose = resumed->second->try_get_component_as<component::Position>(component::component_t::POSITION);
	for (const auto offset : {time::time_t{0}, time::time_t::from_raw_value(1), time::time_t{2}, time::time_t{4}}) {
		TESTEQUALS(resumed_pose->get_positions().get(at + offset), pose->get_positions().get(saved_at + offset));
		TESTEQUALS(resumed_pose->get_angles().get(at + offset), pose->get_angles().get(saved_at + offset));
	}
	const auto resumed_queue = economy->queue_snapshot(resumed_actor, at);
	TESTEQUALS(resumed_queue.size(), size_t{2});
	TESTEQUALS(resumed_queue.front().progress, saved_queue.front().progress);
	TESTEQUALS(p0->get_resource(RES_FOOD), saved_food);
	const auto count_villagers = [&] {
		return std::ranges::count_if(state->get_game_entities(), [&](const auto &entry) {
			return entry.second->definition == train->subject;
		});
	};
	const auto before_training = count_villagers();
	const auto finishes_at = at + training_duration - time::time_t{1};
	loop->reach_time(finishes_at - time::time_t::from_raw_value(1), state);
	TESTEQUALS(count_villagers(), before_training);
	TESTEQUALS(economy->queue_snapshot(resumed_actor, finishes_at).size(), size_t{2});
	loop->reach_time(finishes_at, state);
	TESTEQUALS(count_villagers(), before_training + 1);
	TESTEQUALS(economy->queue_snapshot(resumed_actor, finishes_at).size(), size_t{1});
	loop->reach_time(finishes_at + training_duration, state);
	TESTEQUALS(count_villagers(), before_training + 2);
	TESTEQUALS(economy->busy(resumed_actor), false);
	TESTEQUALS(p0->get_resource(RES_FOOD), saved_food);

	const std::string legacy = "OPENAGE_SAVE_V1|0|1|1|0|0|0\n";
	if (not GameSaveManager::deserialize(*sim, legacy, &error)) {
		TESTFAILMSG(error);
	}
	TESTEQUALS(state->get_market_state().stone_price, MarketPriceState{}.stone_price);
	TESTEQUALS(state->get_tribute_ledger().history.empty(), true);
	TESTEQUALS(p1->is_resigned(), false);

	// An enabled strategy establishes the same routes through the registered trade handler.
	at = time::time_t::zero();
	state->set_fog_enabled(false);
	state->set_stance(0, 1, DiplomaticStance::Ally, true);
	spawn(0, MARKET_FQON, 3.5, 4.5);
	spawn(1, MARKET_FQON, 19.5, 4.5);
	spawn(0, naval::DOCK_FQON, 3.5, 11.5);
	spawn(1, naval::DOCK_FQON, 19.5, 11.5);
	spawn(0, "de2_base.data.game_entity.generic.town_center.town_center.TownCenter", 5.5, 7.5);
	const auto ai_cart = spawn(0, TRADE_CART_FQON, 6.5, 4.5);
	const auto ai_cog = spawn(0, TRADE_COG_FQON, 5.5, 11.5);
	p0->record_research("de2_base.data.tech.generic.feudal_age.feudal_age.FeudalAge");
	p0->record_research("de2_base.data.tech.generic.castle_age.castle_age.CastleAge");
	p0->set_resource(RES_FOOD, 250);
	p0->set_resource(RES_WOOD, 400);
	p0->set_resource(RES_GOLD, 60);
	sim->configure_ai(R"({"players":[{"player":0,"strategy":"hd_reference","workers":0,"construction":false,"research":false,"scouting":false,"defense":false,"attacks":false,"tribute":false}]})");
	loop->reach_time(time::time_t{80}, state);
	TESTEQUALS(ai_cart->trade_state.active and ai_cog->trade_state.active, true);
	TESTEQUALS(p0->trade_profit > 0, true);
	TESTEQUALS(sim->ai_trace().contains("TRADE actor="), true);
	TESTEQUALS(sim->ai_trace().contains("TradeCartCreatable"), true);
	TESTEQUALS(std::ranges::count_if(state->get_game_entities(), [](const auto &entry) {
		return not entry.second->is_dead() and entry.second->definition == TRADE_CART_FQON;
	}) > 1, true);
	state->set_stance(0, 1, DiplomaticStance::Enemy, true);
	loop->reach_time(time::time_t{140}, state);
	TESTEQUALS(ai_cart->trade_state.active or ai_cog->trade_state.active, false);

	(void)market3;
}

} // namespace tests

} // namespace openage::gamestate::commerce
