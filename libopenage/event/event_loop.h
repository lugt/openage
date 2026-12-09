// Copyright 2017-2024 the openage authors. See copying.md for legal info.

#pragma once

#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>

#include "event/eventhandler.h"
#include "event/eventqueue.h"
#include "time/time.h"


namespace openage::event {

// The demo wants to display internal details
namespace demo {
int curvepong();
}

class Event;
class EventEntity;
class State;


/**
 * The core class to manage event handler and targets.
 */
class EventLoop {
	// because the demo function displays internal info.
	friend int demo::curvepong();

public:
	/**
	 * Create a new event loop.
	 */
	EventLoop() = default;
	~EventLoop() = default;

	/**
	 * Register a new event handler.
	 *
	 * Created event can reference the event handler ID to invoke it on
	 * execution.
	 *
	 * @param eventhandler Event handler.
	 */
	void add_event_handler(const std::shared_ptr<EventHandler> eventhandler);

	/** Replace the registered handler for future submissions after restoring a checkpoint. */
	void replace_event_handler(const std::shared_ptr<EventHandler> &eventhandler);

	/** Discard queued invocations for a runtime whose pending work will be restored. */
	void discard_target_events(const std::shared_ptr<EventEntity> &target);

	/** Discard queued invocations of a handler whose work will be restored. */
	void discard_handler_events(const std::string &handler);

	/**
	 * Add a new event to the queue using a registered event handler.
	 *
	 * @param eventhandler Event handler ID. The handler must already be registered on the loop.
	 * @param target Target entity. Can be \p nullptr.
	 * @param state Global state.
	 * @param reference_time Reference time to calculate the event execution time. The actual
	 *                       depends execution time on the type of event and may be changed
	 *                       by other events.
	 * @param params Event parameters map (default = {}). Passed to the event handler on event execution.
	 */
	std::shared_ptr<Event> create_event(const std::string eventhandler,
	                                    const std::shared_ptr<EventEntity> target,
	                                    const std::shared_ptr<State> state,
	                                    const time::time_t reference_time,
	                                    const EventHandler::param_map params = EventHandler::param_map({}));

	/**
	 * Add a new event to the queue using an arbritary event handler. If an event handler
	 * with the same ID is already registered, the registered event handler will be used
	 * instead.
	 *
	 * TODO: Why use this function when one can simply add the event handler and use the other
	 *      create_event function?
	 *
	 * @param eventhandler Event handler.
	 * @param target Target entity. Can be \p nullptr.
	 * @param state Global state.
	 * @param reference_time Reference time to calculate the event execution time. The actual
	 *                       depends execution time on the type of event and may be changed
	 *                       by other events.
	 * @param params Event parameters map (default = {}). Passed to the event handler on event execution.
	 */
	std::shared_ptr<Event> create_event(const std::shared_ptr<EventHandler> eventhandler,
	                                    const std::shared_ptr<EventEntity> target,
	                                    const std::shared_ptr<State> state,
	                                    const time::time_t reference_time,
	                                    const EventHandler::param_map params = EventHandler::param_map({}));

	/**
	 * Execute events in the queue with execution time <= a given point in time.
	 *
	 * @param time_until Maximum time until which events are executed.
	 * @param state Global state.
	 */
	void reach_time(const time::time_t &time_until,
	                const std::shared_ptr<State> &state);

	/** Keep event dispatch and submissions out of a simulation checkpoint operation. */
	[[nodiscard]] std::unique_lock<std::recursive_mutex> lock_for_checkpoint();

	/** Return the time of the latest completed dispatch batch. */
	time::time_t checkpoint_time();

	/**
	 * Initiate a reevaluation of a given event at a given time.
	 *
	 * This usually happens because this event depended on an event entity
	 * that got changed at this time.
	 *
	 * This inserts the event into the changes queue
	 * so it will be evaluated in the next loop iteration.
	 *
	 * @param event Event to reevaluate.
	 * @param changes_at Time at which the event should be reevaluated.
	 */
	void create_change(const std::shared_ptr<Event> event,
	                   const time::time_t changes_at);

	/**
	 * Get the event queue.
	 *
	 * @return Event queue.
	 */
	const EventQueue &get_queue() const {
		return this->queue;
	}

	/**
	 * Read-only peek at the time of the next pending event in the queue.
	 *
	 * Returns the scheduled time of the front element of the queue
	 * (the next event that `reach_time(t)` would dispatch given `t`
	 * is large enough), or std::nullopt if the queue is empty or all
	 * pending events have times that have already been passed by
	 * `reach_time` calls earlier in this loop iteration.
	 *
	 * Phase H0.5 driver uses this to advance simulation time by
	 * scheduled event time (event-time jump) instead of a fixed `+1`
	 * time-unit step. The peek is intentionally a side-effect-free
	 * read: it does not pop, reorder, or schedule anything.
	 *
	 * Rounds to the next pending event time so test drivers do not
	 * have to invent a dt. Same-time events preserve the queue's
	 * stable ordering.
	 *
	 * @return Optional next-event time, std::nullopt if queue empty
	 *         or no event remains with a time > the current simulation
	 *         time.
	 */
	std::optional<time::time_t> peek_next_event_time() const;

private:
	/**
	 *  Execute events in the queue with execution time <= a given point in time.
	 *
	 * @param time_until Maximum time until which events are executed.
	 * @param state Global state.
	 *
	 * @returns number of events processed
	 */
	int execute_events(const time::time_t &time_until,
	                   const std::shared_ptr<State> &state);

	/**
	 * Call all the time change functions. This is constant on the state!
	 *
	 * @param state Global state.
	 */
	void update_changes(const std::shared_ptr<State> &state);

	/**
	 * Here we do the bookkeeping of registered event handleres.
	 */
	std::unordered_map<std::string, std::shared_ptr<EventHandler>> classstore;

	/**
	 * All events are enqueued here.
	 */
	EventQueue queue;

	/**
	 * The currently processed event.
	 * This is useful for event cancelations (so one can't cancel itself).
	 */
	std::shared_ptr<Event> active_event;
	time::time_t last_reached_time{0};

	/**
	 * Mutex for protecting threaded access.
	 */
	std::recursive_mutex mutex;
};

} // namespace openage::event
