// Simulator coordinated-encounter helpers: daily negotiation + slot injection
// + local-rank logging. Split from simulator.cpp (declared in
// simulation/simulator.h). The follow rules are in simulator_follows.cpp.
#include <iterator>
#include <utility>
#include <vector>

#include "simulation/encounters/eligibility.h"
#include "simulation/encounters/injection.h"
#include "simulation/simulator.h"

namespace june {

using encounters::computeLocalEligibility;
using encounters::EncounterEligibility;

void Simulator::negotiateAndLogDailyEncounters(int day) {
  if (!coordinated_encounter_manager_) return;
  CoordinatedEncounterManager::NegotiatedDay negotiated =
      coordinated_encounter_manager_->negotiateDay(
          day, config_.schedule.getDayTypeIndex(day), *encounter_exchange_);

  // Only this rank's hosted encounters, so none is logged twice.
  logFinalizedEncountersLocally(negotiated.hosted, day);

  std::vector<CoordinatedEncounter> finalized = std::move(negotiated.hosted);
  finalized.insert(finalized.end(),
                   std::make_move_iterator(negotiated.remote.begin()),
                   std::make_move_iterator(negotiated.remote.end()));
  encounter_agenda_ = encounters::DailyAgenda::build(
      std::move(finalized), config_.simulation.random_seed);
}

void Simulator::logFinalizedEncountersLocally(
    const std::vector<CoordinatedEncounter>& finalized, int day) {
  // Skip before anything enters the EventLogger buffer, so disabling this
  // avoids the RAM cost too, not just the HDF5 write. Encounters still
  // happen and still drive transmission (see
  // injectCoordinatedEncountersIntoSlot); this only gates whether they're
  // recorded to simulation_events.h5.
  if (!config_.simulation.save_coordinated_encounters) return;

  // One group_id per finalised encounter, shared by its pair-rows. It is
  // (day, encounter key), so it is the same at any rank count.
  for (const auto& enc : finalized) {
    const uint64_t group_id = encounterGroupId(day, encounterKey(enc));
    for (PersonId pid : enc.participants) {
      if (pid != enc.host_id) {
        event_logger_.logCoordinatedEncounter(
            enc.host_id, pid, current_simulation_time_, enc.encounter_type_id,
            enc.slot, group_id);
      }
    }
  }
}

void Simulator::injectCoordinatedEncountersIntoSlot(int time_slot_index) {
  if (!coordinated_encounter_manager_) return;

  const std::vector<CoordinatedEncounter>& slot_agenda =
      encounter_agenda_.slot(time_slot_index);

  // Pass 1: compute each encounter's local eligible-participant set under
  // the alive + policy-block checks.
  std::vector<EncounterEligibility> slot_encounters =
      computeLocalEligibility(slot_agenda, current_simulation_time_,
                              config_.coordinated_encounters.plan(), world_,
                              locations_, policy_manager_.get());

  // Pass 1.5: in MPI mode, sum local eligible counts across ranks for encounters
  // that span ranks so every rank sees the true global count. Collective, so
  // every rank calls it even with no encounters in the slot.
  // The ids are only needed by the Contact window, so without it only the
  // counts travel. Every rank reads the same config, so all take one branch.
  const bool want_ids = response_runner_ && response_runner_->windowActive();
  const encounters::GlobalEligibility global =
      encounters::exchangeGlobalEligibility(slot_encounters, world_, want_ids,
                                            *encounter_exchange_);

  // The one decision which encounters go ahead.
  const std::vector<encounters::GoingAheadEncounter> going_ahead =
      encounters::goingAhead(std::move(slot_encounters), global, world_);

  // Pass 2: put the people of the going-ahead encounters at them.
  encounters::injectGoingAhead(going_ahead, world_, locations_,
                               *encounter_exchange_);

  // Who the going-ahead encounters asked, for the Contact window. The follow
  // step comes next and may still move some of them.
  slot_injected_.clear();
  if (!want_ids) return;
  for (const auto& going : going_ahead) {
    const auto& enc = *going.encounter;
    slot_injected_.push_back({enc.host_id, enc.encounter_type_id,
                              static_cast<uint8_t>(enc.slot),
                              going.eligible_on_every_rank});
  }
}

}  // namespace june
