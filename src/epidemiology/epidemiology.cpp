#include "epidemiology/epidemiology.h"

#include <cmath>

#include "epidemiology/fomite/fomite_sub_bins.h"
#include "epidemiology/observed_metrics.h"
#include "epidemiology/policy.h"
#include "epidemiology/response_runner.h"

namespace june {

Epidemiology::Epidemiology(WorldState& world, const Disease* disease,
                           EventLogger* event_logger)
    : world_(world), disease_(disease), event_logger_(event_logger) {}

EpiSlotStats Epidemiology::updateInfectionStates(
    double current_simulation_time,
    const std::vector<PersonLocation>& locations) {
  int recoveries = 0;
  int deaths = 0;
  int total_transitions_processed = 0;

  std::vector<PersonId> to_remove;  // Track people to remove from active set

  // Null in every run that has no active metric.
  ObservedMetrics* const metrics = observed_metrics_;
  if (metrics) last_update_time_ = current_simulation_time;

  for (PersonId pid : active_infections_) {
    Person* person = world_.getPerson(pid);
    if (!person || person->is_dead) {
      to_remove.push_back(pid);
      continue;
    }

    if (person->infection != nullptr) {
      // Get the full trajectory
      const auto& trajectory = person->infection->getTrajectory();

      // Get current venue for logging (if locations vector is provided and
      // index is valid)
      VenueId current_venue_id = -1;
      auto it_idx = world_.person_index.find(pid);
      if (it_idx != world_.person_index.end() &&
          it_idx->second < locations.size()) {
        current_venue_id = locations[it_idx->second].venue_id;
      }

      // Get last processed time (or infection time if first check)
      double last_processed_time = trajectory.infection_time;
      auto it = last_processed_transition_time_.find(pid);
      const bool first_check = it == last_processed_transition_time_.end();
      if (!first_check) {
        last_processed_time = it->second;
      }

      // A course already past its onset acts on a new infection at once, before
      // anything of its path is replayed
      if (responses_ && first_check) responses_->onInfection(*person);

      // Replay all transitions that occurred since last check
      uint16_t previous_symptom_id =
          trajectory.getCurrentSymptomId(last_processed_time);
      // The replay below skips the stage a person is placed in at infection,
      // so count it here, once.
      if (metrics && first_check)
        metrics->onInfection(*person, previous_symptom_id);
      if (responses_ && first_check)
        responses_->onEnter(pid, trajectory.transitions,
                            ResponseRunner::stageIndexAt(trajectory.transitions,
                                                         last_processed_time));
      // A stay can begin in an earlier slot than the one being replayed.
      const std::string& start_symptom =
          disease_->getSymptomName(previous_symptom_id);
      bool was_in_icu = disease_->isICUStage(start_symptom);
      bool was_in_hospital =
          was_in_icu || disease_->isHospitalisedStage(start_symptom);

      for (const auto& entry : trajectory.transitions) {
        const auto& [transition_time, symptom_id] = entry;
        // Only process transitions in the window (last_processed_time,
        // current_simulation_time]
        if (transition_time <= last_processed_time ||
            transition_time > current_simulation_time) {
          continue;
        }

        const std::string& symptom = disease_->getSymptomName(symptom_id);

        if (event_logger_) {
          event_logger_->logSymptomChange(
              pid, current_venue_id, transition_time,
              static_cast<uint8_t>(previous_symptom_id),
              static_cast<uint8_t>(symptom_id));
        }
        total_transitions_processed++;
        if (metrics)
          metrics->onTransition(*person, previous_symptom_id, symptom_id);
        if (responses_)
          responses_->onEnter(
              pid, trajectory.transitions,
              static_cast<size_t>(&entry - trajectory.transitions.data()));

        // Check for hospital admission (entering hospital system)
        bool now_in_hospital = disease_->isHospitalisedStage(symptom) ||
                               disease_->isICUStage(symptom);
        if (now_in_hospital && !was_in_hospital) {
          if (event_logger_) {
            std::string reason = disease_->isICUStage(symptom)
                                     ? "intensive_care"
                                     : "hospitalised";
            event_logger_->logHospitalAdmission(pid, current_venue_id,
                                                transition_time, reason);
          }
          was_in_hospital = true;
        }

        // Check for ICU admission
        bool now_in_icu = disease_->isICUStage(symptom);
        if (now_in_icu && !was_in_icu) {
          if (event_logger_) {
            event_logger_->logICUAdmission(pid, current_venue_id,
                                           transition_time);
          }
          was_in_icu = true;
        }

        // Check for hospital discharge (leaving hospital/ICU)
        if (was_in_hospital && !now_in_hospital) {
          if (event_logger_) {
            std::string outcome;
            if (disease_->isRecoveredStage(symptom)) {
              outcome = "recovered";
            } else if (!disease_->isFatalStage(symptom)) {
              outcome = "discharged_to_home";
            } else {
              outcome = "other";
            }
            event_logger_->logHospitalDischarge(pid, current_venue_id,
                                                transition_time, outcome);
          }
          was_in_hospital = false;
          was_in_icu = false;
        }

        // Update previous symptom for next iteration
        previous_symptom_id = symptom_id;
      }

      // Update last processed time to current simulation time
      last_processed_transition_time_[pid] = current_simulation_time;

      // Check if person has recovered or died
      bool recovered = person->infection->isRecovered(current_simulation_time);
      bool dead = person->infection->isDead(current_simulation_time);

      if (recovered) {
        // Set natural immunity if recovered
        const auto& immunity_params =
            disease_->getTransmissionParams().natural_immunity;
        person->immunity.natural_level = immunity_params.level;
        person->immunity.natural_acquisition_time = current_simulation_time;
        person->immunity.natural_waning_rate = immunity_params.waning_rate;
        // Remember which infection this was
        const InfectionTrajectory& ended = person->infection->getTrajectory();
        if (ended.trajectory_index >= Immunity::kNoTrajectory)
          throw std::runtime_error(
              "Trajectory " + std::to_string(ended.trajectory_index) +
              " does not fit the one byte last infection record");
        const double start_day = ended.testStartDay();
        // The stored start must not round up past the real one, or the onset
        // day counted from it could come out a day short
        float stored_start = static_cast<float>(start_day);
        if (static_cast<double>(stored_start) > start_day)
          stored_start = std::nextafter(stored_start, -INFINITY);
        person->immunity.last_start_day = stored_start;
        person->immunity.last_onset_offset = Immunity::kNoOnset;
        if (const auto onset = ended.onsetTime(current_simulation_time)) {
          // Whole days from the day the stored start falls in to the day the
          // onset falls in, so that adding it back gives the onset day itself
          const double offset = std::floor(*onset) -
                                std::floor(static_cast<double>(stored_start));
          if (offset >= Immunity::kNoOnset)
            throw std::runtime_error(
                "the onset of an infection is " + std::to_string(offset) +
                " days after it began, too long for the last infection record");
          person->immunity.last_onset_offset = static_cast<uint16_t>(offset);
        }
        person->immunity.last_trajectory =
            ended.trajectory_index < 0
                ? Immunity::kNoTrajectory
                : static_cast<uint8_t>(ended.trajectory_index);

        // Clear infection
        person->infection.reset();
        if (policy_manager_) {
          policy_manager_->applicablePolicies().clear(*person,
                                                      PolicyKind::Symptom);
          policy_manager_->releaseAnyFreeze(*person);
        }
        last_processed_transition_time_.erase(pid);
        to_remove.push_back(pid);
        recoveries++;
      } else if (dead) {
        // Find the exact death time from trajectory
        double death_time = current_simulation_time;
        for (const auto& [transition_time, symptom_id] :
             trajectory.transitions) {
          if (disease_->isFatalStage(disease_->getSymptomName(symptom_id)) &&
              transition_time <= current_simulation_time) {
            death_time = transition_time;
            break;  // Take the first (earliest) death transition
          }
        }

        if (event_logger_) {
          event_logger_->logDeath(pid, current_venue_id, death_time);
        }

        // Mark person as dead
        person->is_dead = true;
        person->death_time = death_time;

        // Clear infection
        person->infection.reset();
        if (policy_manager_) {
          policy_manager_->applicablePolicies().clear(*person,
                                                      PolicyKind::Symptom);
          policy_manager_->releaseAnyFreeze(*person);
        }
        last_processed_transition_time_.erase(pid);
        to_remove.push_back(pid);
        deaths++;
        if (metrics) metrics->onDeath(*person);
      }
    } else {
      // Person has no infection but is in active set (shouldn't happen, but
      // clean up)
      last_processed_transition_time_.erase(pid);
      to_remove.push_back(pid);
    }
  }

  // Remove resolved infections from active set
  for (PersonId pid : to_remove) {
    active_infections_.erase(pid);
  }

  return {total_transitions_processed, recoveries, deaths,
          static_cast<int>(active_infections_.size())};
}

void Epidemiology::reduceObservedMetrics() {
  if (!observed_metrics_ || !observed_metrics_->anyActive()) return;
  if (observed_metrics_->tracksPresent()) {
    for (PersonId pid : active_infections_) {
      const Person* person = world_.getPerson(pid);
      if (!person || person->is_dead || !person->infection) continue;
      observed_metrics_->onPresent(
          *person, person->infection->getTrajectory().getCurrentSymptomId(
                       last_update_time_));
    }
  }
  observed_metrics_->reduce();
}

void Epidemiology::updateVenueFomites(double current_simulation_time,
                                      double delta_hours) {
  if (!disease_) return;
  // Same fomite-mode order as the deposition side, so history slots line up.
  const FomiteSubBinSchedule fomite_schedule(disease_->getTransmissionParams(),
                                             delta_hours);
  const auto& fomite_modes = fomite_schedule.modes();
  if (fomite_modes.empty()) return;

  for (auto& venue : world_.venues) {
    auto& history = venue.fomite_history;
    // Ensure history has enough slots for all fomite modes
    if ((int)history.size() < (int)fomite_modes.size()) {
      history.resize(fomite_modes.size());
    }
    // Drop entries that will be past max_age when the next slot starts, so
    // history never holds a deposit the exposure sum would skip anyway.
    const double next_slot_start = current_simulation_time + delta_hours / 24.0;
    for (int local_fm = 0; local_fm < (int)fomite_modes.size(); ++local_fm) {
      double max_age = fomite_modes[local_fm].config->max_age;
      auto& deque = history[local_fm];
      while (!deque.empty() &&
             (next_slot_start - deque.front().time) >= max_age) {
        deque.pop_front();
      }
    }
  }
}

TreatedPathResult Epidemiology::applyTreatedPath(
    PersonId pid, const std::vector<TreatedRule>& rules, uint64_t key,
    uint8_t moment, uint16_t drug_id, uint16_t regimen_id) {
  Person* person = world_.getPerson(pid);
  if (!person || !person->infection)
    throw std::runtime_error("applyTreatedPath: person " + std::to_string(pid) +
                             " has no infection");
  Infection& infection = *person->infection;
  const auto seen = last_processed_transition_time_.find(pid);
  const double boundary = seen != last_processed_transition_time_.end()
                              ? seen->second
                              : infection.getTrajectory().infection_time;
  const uint16_t stage =
      infection.getTrajectory().getCurrentSymptomId(boundary);
  int rule_index = -1;
  int outcome = -1;
  const TreatedPathResult result = infection.applyTreatedPath(
      rules, boundary, key, rule_index, moment, &outcome);
  if (result == TreatedPathResult::NoRule) ++no_rule_by_stage_[stage];
  if (result == TreatedPathResult::Applied && event_logger_)
    event_logger_->logTreatedPath(pid, stage, static_cast<uint16_t>(rule_index),
                                  boundary, drug_id, regimen_id, moment,
                                  static_cast<uint8_t>(outcome));
  return result;
}

void Epidemiology::trackInfection(PersonId pid) {
  active_infections_.insert(pid);
}

void Epidemiology::untrackInfection(PersonId pid) {
  active_infections_.erase(pid);
  last_processed_transition_time_.erase(pid);
}

}  // namespace june
