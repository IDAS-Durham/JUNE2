#pragma once

#include <cstdint>
#include <functional>
#include <unordered_map>
#include <vector>

#include "activity/coordinated_encounter_types.h"
#include "core/config.h"
#include "core/types.h"
#include "core/world_state.h"
#include "epidemiology/contact_window.h"
#include "epidemiology/policy.h"
#include "simulation/encounters/visit_hop.h"

// Pass 1 of coordinated-encounter injection: which local participants of each
// encounter survive the alive + policy checks. Exposed here (rather than kept
// private to simulator_encounters.cpp) so the encounter tests drive the real
// production logic instead of a replica.
namespace june {
namespace encounters {

// Lookup tables derived once from the coordinated-encounters config:
// encounter_type_id -> trigger activity indices and min_attendees threshold.
//
// Deliberately holds no virtual/physical flag. CoordinatedEncounter::
// venue_type_id is polysemous — a world venue-type id for a physical
// encounter, a contact-matrix registry id for a virtual one — and the two
// registries are independently ordered, so the integers alias. Which one it
// is, is answered by isVirtualVenue(enc.venue_id): a property of the instance,
// not a config flag reached through a world-registry lookup that can miss.
struct EncounterLookups {
  std::unordered_map<uint8_t, std::vector<int16_t>> trigger_activities;
  std::unordered_map<uint8_t, int> min_attendees;
  VisitHops visit_hops;
};

// Pass-1 result for one encounter: which local participants pass the
// eligibility checks (alive + not policy-blocked at this slot), how many of
// them, and the threshold needed before this encounter gets injected.
struct EncounterEligibility {
  int encounter_idx;  // index into the encounter list it was computed from
  std::vector<size_t> eligible_indices;  // local people passing policy
  int local_eligible;
  int min_required;
};

// An Encounter is its host and its encounter id. The id alone is a 31-bit hash
// and two hosts' encounters can share it (dozens of times a day in one slot),
// so whatever is keyed on an encounter is keyed on both.
struct EncounterKey {
  PersonId host = -1;
  int32_t id = 0;
  bool operator==(const EncounterKey& other) const {
    return host == other.host && id == other.id;
  }
};

struct EncounterKeyHash {
  size_t operator()(const EncounterKey& key) const noexcept {
    return std::hash<uint64_t>{}(
        (static_cast<uint64_t>(static_cast<uint32_t>(key.host)) << 32) |
        static_cast<uint32_t>(key.id));
  }
};

inline EncounterKey keyOf(const CoordinatedEncounter& enc) {
  return {enc.host_id, enc.encounter_id};
}

// Everyone eligible for an encounter on every rank, sorted, for each encounter
// that has a participant on another rank.
using GlobalEligibleIds =
    std::unordered_map<EncounterKey, std::vector<PersonId>, EncounterKeyHash>;

// What the exchange across ranks returns, for each encounter that has a
// participant on another rank. counts always holds how many are eligible on
// every rank; ids holds who, and is filled only when asked for.
struct GlobalEligibility {
  std::unordered_map<EncounterKey, int, EncounterKeyHash> counts;
  GlobalEligibleIds ids;
};

// Share eligibility across ranks. One (host, encounter id, value) triple goes
// out per encounter with a remote participant: the local count, or with
// want_ids one triple per eligible person. want_ids must be the same on every
// rank. Without MPI, or with exchange false, nothing is shared and the result
// is empty.
GlobalEligibility exchangeGlobalEligibility(
    const std::vector<EncounterEligibility>& slot_encounters,
    const std::vector<CoordinatedEncounter>& daily_encounters,
    const WorldState& world, bool exchange, bool want_ids);

// The number eligible for the encounter on all ranks, which the threshold is
// judged on. Falls back to the local count for an encounter that was not
// exchanged, since then every participant is local.
int eligibleCountOnEveryRank(const EncounterEligibility& ee,
                             const CoordinatedEncounter& enc,
                             const GlobalEligibility& global);

// The people eligible for the encounter on all ranks, and so the count the
// threshold is judged on.
std::vector<PersonId> eligibleOnEveryRank(const EncounterEligibility& ee,
                                          const CoordinatedEncounter& enc,
                                          const WorldState& world,
                                          const GlobalEligibleIds& remote);

// The encounters of the slot that meet their threshold and so go ahead, with
// everyone eligible for each. An encounter below its threshold is cancelled
// and appears nowhere.
std::vector<InjectedEncounter> goingAhead(
    const std::vector<EncounterEligibility>& slot_encounters,
    const std::vector<CoordinatedEncounter>& daily_encounters,
    const WorldState& world, const GlobalEligibleIds& remote);

EncounterLookups buildEncounterLookups(
    const WorldState& world,
    const std::vector<CoordinatedEncounterDef>& encounters);

// Per-encounter, compute the local participants who survive the alive +
// policy-block checks. Encounters not scheduled for this slot are skipped.
// Someone on a visit hop is away visiting, so is never eligible.
// Each returned entry points back at its source encounter via .encounter_idx.
//
// The policy question asked is "would a policy remove this person from this
// trigger activity, at the encounter's venue type" — a Policy Suppression
// query, carrying no consequence. Pass 1 is speculative: the encounter may
// still be cancelled below min_required, so nothing here may commit a freeze,
// a hop swap or a compliance latch on the strength of it. No venue is handed
// to the policy, only the type, because nothing is pinned.
//
// A virtual encounter is at no Venue at all, so its Slot Venue Type is absent
// rather than enc.venue_type_id.
std::vector<EncounterEligibility> computeLocalEligibility(
    const std::vector<CoordinatedEncounter>& daily_encounters,
    int time_slot_index, double current_simulation_time,
    const EncounterLookups& lookups, const WorldState& world,
    const std::vector<PersonLocation>& locations,
    PolicyManager* policy_manager);

}  // namespace encounters
}  // namespace june
