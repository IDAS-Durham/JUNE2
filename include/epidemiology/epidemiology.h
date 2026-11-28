#pragma once

#include <map>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "core/types.h"
#include "core/world_state.h"
#include "disease.h"
#include "utils/event_logging/event_logger.h"

namespace june {

class PolicyManager;
class ObservedMetrics;

struct EpiSlotStats {
  int transitions = 0;
  int recoveries = 0;
  int deaths = 0;
  int active_remaining = 0;
};

class ResponseRunner;

class Epidemiology {
 public:
  Epidemiology(WorldState& world, const Disease* disease,
               EventLogger* event_logger = nullptr);

  // Update infection states (symptom changes, recoveries, deaths) for all
  // actively infected people. Every transition up to current_simulation_time
  // is applied, so the caller passes the end of the slot it has just run.
  EpiSlotStats updateInfectionStates(
      double current_simulation_time,
      const std::vector<PersonLocation>& locations);

  // Drop deposits that are past max_age by the start of the next slot.
  // current_simulation_time is the start of the slot just run and delta_hours
  // its length.
  void updateVenueFomites(double current_simulation_time, double delta_hours);

  // Recovery and death end any policy freeze the person is under, so
  // Epidemiology needs the manager holding it. Absent (tests that run no
  // policies), nothing is released.
  void setPolicyManager(PolicyManager* policy_manager) {
    policy_manager_ = policy_manager;
  }

  // Observed metrics. Left null unless some Policy trigger reads a metric, so
  // a run with none only tests a null pointer where the counting hooks sit.
  void setObservedMetrics(ObservedMetrics* metrics) {
    observed_metrics_ = metrics;
  }

  // Case responses. Left null when the run has none, so the hooks in the
  // infection replay only test a pointer.
  void setResponseRunner(ResponseRunner* runner) { responses_ = runner; }
  EventLogger* eventLogger() const { return event_logger_; }

  // End of day: scan present state for current metrics, then reduce all
  // active metrics across ranks. No-op when no metric is active.
  void reduceObservedMetrics();

  // Apply a regimen's treated paths to an infected person at their last
  // processed time and log it. `moment` is 0 for a course reaching its onset,
  // 1 for an infection that began while a course was in effect. `drug_id` and
  // `regimen_id` are only written into the log. A person with
  // no rule for their stage is counted by stage. Returns what happened.
  TreatedPathResult applyTreatedPath(PersonId pid,
                                     const std::vector<TreatedRule>& rules,
                                     uint64_t key, uint8_t moment,
                                     uint16_t drug_id, uint16_t regimen_id);

  // A checkpoint restore: add to the count for a stage
  void addTreatedPathNoRule(uint16_t stage, uint64_t n) {
    no_rule_by_stage_[stage] += n;
  }

  // People left unchanged for want of a rule, by the stage they were in
  const std::map<uint16_t, uint64_t>& treatedPathNoRuleByStage() const {
    return no_rule_by_stage_;
  }

  // Track a newly infected person
  void trackInfection(PersonId pid);

  // Remove a person from active infection tracking
  void untrackInfection(PersonId pid);

  // Get the set of actively infected person IDs
  const std::unordered_set<PersonId>& getActiveInfections() const {
    return active_infections_;
  }

  // Get mutable reference to active infections (e.g. for interaction manager)
  std::unordered_set<PersonId>& getActiveInfectionsMutable() {
    return active_infections_;
  }

  // --- Checkpoint serialization ---
  // last_processed_transition_time_ is NOT derivable from per-person state:
  // the baseline processes some transitions lazily after their scheduled
  // time, so it must be saved and restored verbatim or those transitions are
  // lost across a resume.
  const std::unordered_map<PersonId, double>& getLastProcessedTransitionTimes()
      const {
    return last_processed_transition_time_;
  }

  // Rebuild derived caches after a checkpoint restore. active_infections_ is
  // reconstructed by scanning who currently carries an Infection;
  // last_processed_transition_time_ is restored verbatim from the checkpoint.
  void restoreAfterCheckpoint(
      const std::unordered_map<PersonId, double>& last_processed) {
    active_infections_.clear();
    for (const auto& p : world_.people)
      if (p.infection) active_infections_.insert(p.id);
    last_processed_transition_time_ = last_processed;
  }

 private:
  WorldState& world_;
  const Disease* disease_;
  EventLogger* event_logger_;
  PolicyManager* policy_manager_ = nullptr;
  ObservedMetrics* observed_metrics_ = nullptr;
  ResponseRunner* responses_ = nullptr;
  // Time of the last updateInfectionStates, so the daily scan reads the same
  // present state the engine itself last acted on. Only kept while observed
  // metrics are attached.
  double last_update_time_ = 0.0;

  // Only track people who are currently infected
  std::unordered_set<PersonId> active_infections_;

  // Track last processed transition time from trajectory for each infected
  // person This allows us to replay only new transitions from the trajectory
  std::unordered_map<PersonId, double> last_processed_transition_time_;

  std::map<uint16_t, uint64_t> no_rule_by_stage_;
};

}  // namespace june
