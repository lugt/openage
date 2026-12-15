// Copyright 2026 the openage authors. See copying.md for legal info.
#pragma once

#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "coord/scene.h"
#include "gamestate/types.h"
#include "scenario/mission_pack.h"
#include "scenario/trigger/trigger_definition.h"

namespace openage::gamestate { class EntityFactory; class GameState; class GameEntity; }
namespace openage::event { class EventLoop; }
namespace openage::scenario::trigger {
class TriggerRuntime;
class TriggerCondition;
class TriggerEffect;

/** Original AoE2 records executed through the existing trigger/event runtime. */
class OriginalScenario : public std::enable_shared_from_this<OriginalScenario> {
public:
    OriginalScenario(TriggerRuntime &runtime, std::shared_ptr<gamestate::GameState> state,
                     std::shared_ptr<gamestate::EntityFactory> factory, util::json::Value config);
    void initialize();
    std::shared_ptr<TriggerCondition> condition(const gamestate::MissionTriggerCondition &ir);
    std::shared_ptr<TriggerEffect> effect(const gamestate::MissionTriggerEffect &ir);
    bool evaluate(const util::json::Value &condition, time::time_t at) const;
    void execute(const util::json::Value &effect, time::time_t at);
    void changed(time::time_t at);
    void select(const std::vector<gamestate::entity_id_t> &ids, time::time_t at);
    std::optional<coord::scene3> take_camera();
    void complete_objective(TriggerId id);
    void set_research_queued_fn(std::function<bool(gamestate::player_id_t, const std::string &)> fn) {
        this->research_queued_fn_ = std::move(fn);
    }
    const util::json::Value &config() const { return this->config_; }

	/** Transfer original trigger variables, activation times, and script progress. */
	template <typename Archive>
	void checkpoint(Archive &ar, const std::map<gamestate::entity_id_t, gamestate::entity_id_t> &ids = {}) {
		std::map<gamestate::player_id_t, std::set<int64_t>> technology{
			this->researched_techs_.begin(), this->researched_techs_.end()};
		std::set<TriggerId> scheduled{this->scheduled_at_time_.begin(), this->scheduled_at_time_.end()};
		const std::lock_guard lock{this->input_mutex_};
		ar(this->activated_, this->variables_, technology, this->ai_signals_, this->difficulty_,
		   this->last_scheduled_at_, scheduled, this->selected_, this->created_, this->objective_text_, this->current_instruction_);
		if constexpr (Archive::reading) {
			this->researched_techs_ = {technology.begin(), technology.end()};
			this->scheduled_at_time_ = {scheduled.begin(), scheduled.end()};
			std::set<gamestate::entity_id_t> selected;
			for (const auto old : this->selected_) {
				if (const auto found = ids.find(old); found != ids.end()) {
					selected.insert(found->second);
				}
			}
			this->selected_ = std::move(selected);
			this->camera_.reset();
			this->capturable_indexed_ = false;
			this->invalidate_owner_cache();
		}
	}

private:
    struct DefinitionMeta {
        int64_t object_type{-1};
        int64_t object_class{-1};
        bool capturable{false};
        double radius_x{0.0};
        std::string fqon;
    };

    void activate(int64_t index, bool enabled, time::time_t at);
    void schedule(int64_t index, time::time_t at);
    gamestate::player_id_t player(int64_t original) const;
    const DefinitionMeta *definition(const gamestate::GameEntity &entity) const;
    void invalidate_owner_cache() const;
    const std::unordered_map<gamestate::player_id_t, std::vector<std::shared_ptr<gamestate::GameEntity>>> &
    entities_by_owner(time::time_t at) const;
    template <typename Fn>
    void for_each_matching(const util::json::Value &record, time::time_t at, bool effects, Fn &&fn) const;
    size_t count_matching(const util::json::Value &record, time::time_t at) const;
    std::vector<std::shared_ptr<gamestate::GameEntity>> matching(const util::json::Value &record, time::time_t at, bool effects) const;
    void capture_gaia(time::time_t at);
    std::string substitute_variables(const std::string &tmpl) const;
    TriggerRuntime &runtime_;
    std::shared_ptr<gamestate::GameState> state_;
    std::shared_ptr<gamestate::EntityFactory> factory_;
    util::json::Value config_;
    std::unordered_map<int64_t, gamestate::player_id_t> player_map_;
    std::unordered_map<int64_t, DefinitionMeta> defs_by_genie_id_;
    std::unordered_map<std::string, const DefinitionMeta *> defs_by_fqon_;
    std::vector<TriggerId> trigger_ids_;
    bool has_visibility_condition_{false};
    std::vector<TriggerId> reactive_trigger_ids_;
    std::optional<time::time_t> last_scheduled_at_;
    std::unordered_set<TriggerId> scheduled_at_time_;
    mutable std::optional<time::time_t> owner_cache_time_;
    mutable size_t owner_cache_entity_count_{0};
    mutable std::unordered_map<gamestate::player_id_t, std::vector<std::shared_ptr<gamestate::GameEntity>>> entities_by_owner_;
    mutable std::vector<gamestate::entity_id_t> capturable_entities_;
    mutable bool capturable_indexed_{false};
    std::map<TriggerId, time::time_t> activated_;
    std::map<int64_t, int64_t> variables_;
    std::map<std::string, int64_t> variable_ids_;
    std::unordered_map<gamestate::player_id_t, std::set<int64_t>> researched_techs_;
    std::set<int64_t> ai_signals_;
    int64_t difficulty_{2};
    mutable std::mutex input_mutex_;
    std::set<gamestate::entity_id_t> selected_;
    std::optional<coord::scene3> camera_;
    uint64_t created_{0};
    std::string objective_text_;
    std::string current_instruction_;
    std::function<bool(gamestate::player_id_t, const std::string &)> research_queued_fn_;
};
}
