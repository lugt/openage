// Copyright 2026 the openage authors. See copying.md for legal info.

#pragma once

#include <deque>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>
#include "coord/phys.h"
#include "event/eventhandler.h"
#include "gamestate/action_option.h"
#include "gamestate/types.h"

namespace openage::gamestate {
class EntityFactory;
class GameState;
class Player;

namespace event {

struct BuildingPlacementGraphic {
	nyan::fqon_t subject;
	std::string animation;
};

/** Resolve the completed building's appearance through the issuing player's game data. */
std::optional<BuildingPlacementGraphic> building_placement_graphic(
	const GameState &game, entity_id_t builder, player_id_t owner, const nyan::fqon_t &option,
	const time::time_t &at);

/** Snap previews and construction orders to the same tile anchor. */
coord::phys3 building_placement_center(const nyan::fqon_t &building, const coord::phys3 &position);


/** Query the same prerequisites used when executing a production order. */
bool action_available(const ActionOption &option, const GameState &game, const Player &player, const time::time_t &at);

bool force_scenario_research(GameState &game, player_id_t player, const nyan::fqon_t &technology, const time::time_t &at);

class EconomyActionHandler final : public openage::event::OnceEventHandler {
public:
	explicit EconomyActionHandler(std::shared_ptr<EntityFactory> factory);

	void setup_event(const std::shared_ptr<openage::event::Event> &,
	                 const std::shared_ptr<openage::event::State> &) override;
	void invoke(openage::event::EventLoop &, const std::shared_ptr<openage::event::EventEntity> &,
	            const std::shared_ptr<openage::event::State> &, const time::time_t &, const param_map &) override;
	time::time_t predict_invoke_time(const std::shared_ptr<openage::event::EventEntity> &,
	                                const std::shared_ptr<openage::event::State> &,
	                                const time::time_t &) override;

	/** Snapshot of one queued production/research/transform item on a building. */
	struct QueueEntry {
		ActionOption option;
		bool active = false;
		double progress = 0.0;
	};

	/** Committed production, including jobs in all producers owned by this player. */
	int64_t queued_population(player_id_t player) const;
	bool busy(entity_id_t actor) const;
	/** Thread-safe snapshot of an entity's production/research queue in FIFO order. */
	std::vector<QueueEntry> queue_snapshot(entity_id_t actor, const time::time_t &at) const;
	/** True if this research technology is currently queued or in progress for \p player. */
	bool is_research_queued(player_id_t player, const nyan::fqon_t &subject) const;
	/** Cancel all queued and active jobs owned by \p player (e.g. upon resignation). */
	void cancel_player_jobs(player_id_t player);
	void set_on_change(std::function<void(time::time_t)> callback) { this->on_change = std::move(callback); }

	/** Production job as submitted, including its paid costs and completion token. */
	struct Job {
		player_id_t owner;
		ActionOption option;
		int64_t population = 0;
		time::time_t started_at{0};
		double duration = 0.0;
		uint64_t token = 0;
	};

	/** Production state keyed by actor ID, with each actor's jobs in FIFO order. */
	struct Checkpoint {
		std::map<entity_id_t, std::deque<Job>> jobs;
		uint64_t next_token = 1;
	};

	/** Capture queue state after the event loop has reached the checkpoint time. */
	Checkpoint checkpoint() const;

	/** Restore queue state before restoring completion events with the same actor IDs and tokens. */
	void restore_checkpoint(Checkpoint checkpoint);

private:
	int64_t queued_population_locked(player_id_t player) const;
	std::shared_ptr<EntityFactory> factory;
	mutable std::mutex jobs_mutex;
	std::unordered_map<entity_id_t, std::deque<Job>> jobs;
	uint64_t next_token = 1;
	std::function<void(time::time_t)> on_change;
};

} // namespace event
} // namespace openage::gamestate
