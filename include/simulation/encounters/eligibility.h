#pragma once

#include <cstdint>
#include <unordered_map>
#include <vector>

#include "core/config.h"
#include "core/types.h"
#include "core/world_state.h"
#include "epidemiology/policy.h"
#include "simulation/encounters/coordinated_encounter_types.h"
#include "simulation/encounters/encounter_exchange.h"
#include "simulation/encounters/visit_hop.h"

// Pass 1 of coordinated-encounter injection: which local participants of each
// encounter survive the alive + policy checks. Exposed here (rather than kept
// private to simulator_encounters.cpp) so the encounter tests drive the real
// production logic instead of a replica.
namespace june {
namespace encounters {

// Pass-1 result for one encounter: which local participants pass the
// eligibility checks (alive + not policy-blocked at this slot). Both pointers
// borrow: encounter points into the agenda and type into the plan that
// computeLocalEligibility was given, so neither may die before this does.
struct EncounterEligibility {
  const CoordinatedEncounter* encounter = nullptr;
  const EncounterType* type = nullptr;  // owns min_attendees and visit_hop
  std::vector<size_t> eligible_indices;  // local people passing policy
};

// Everyone eligible for an encounter on every rank, sorted, for each encounter
// that has a participant on another rank.
// Keyed by encounterKey.
using GlobalEligibleIds = std::unordered_map<uint64_t, std::vector<PersonId>>;

// What the exchange across ranks returns, for each encounter that has a
// participant on another rank. counts always holds how many are eligible on
// every rank; ids holds who, and is filled only when carries_ids is set.
struct GlobalEligibility {
  std::unordered_map<uint64_t, int> counts;
  GlobalEligibleIds ids;
  bool carries_ids = false;
};

// Share eligibility across ranks. One (host, slot, type, value) quadruple goes
// out per encounter with a remote participant: the local count, or with
// want_ids one quadruple per eligible person. want_ids must be the same on
// every rank, and becomes the result's carries_ids. Collective: every rank
// calls it, even with nothing to send. With every participant local, as on
// one rank, nothing goes out and the result holds no encounter.
GlobalEligibility exchangeGlobalEligibility(
    const std::vector<EncounterEligibility>& slot_encounters,
    const WorldState& world, bool want_ids, EncounterExchange& exchange);

// An encounter that goes ahead. Its pointers borrow as EncounterEligibility's
// do.
struct GoingAheadEncounter {
  const CoordinatedEncounter* encounter = nullptr;
  const EncounterType* type = nullptr;
  std::vector<size_t> local_attendees;  // this rank's eligible people
  // Everyone eligible on every rank, sorted; filled only when the exchange
  // carried ids
  std::vector<PersonId> eligible_on_every_rank;
};

// The one decision whether each encounter of the slot goes ahead: its count
// of eligible people on every rank meets its type's min_attendees. The count
// is the exchanged one for an encounter with a participant on another rank,
// otherwise the local one, since then every participant is local. An
// encounter goes ahead even with no eligible person on this rank. One below
// its threshold is cancelled and appears nowhere. Results keep the slot's
// (agenda) order.
std::vector<GoingAheadEncounter> goingAhead(
    std::vector<EncounterEligibility> slot_encounters,
    const GlobalEligibility& global, const WorldState& world);

// Per-encounter, compute the local participants who survive the alive +
// policy-block checks. daily_encounters is one slot's agenda.
// Someone on a visit hop is away visiting, so is never eligible.
// Each returned entry points at its source encounter in daily_encounters and
// at its owning type in plan, so both must outlive the result.
//
// The policy question asked is "would a policy remove this person from this
// trigger activity, at the encounter's venue type" — a Policy Suppression
// query, carrying no consequence. Pass 1 is speculative: the encounter may
// still be cancelled below min_attendees, so nothing here may commit a freeze,
// a hop swap or a compliance latch on the strength of it. No venue is handed
// to the policy, only the type, because nothing is pinned.
//
// Trigger activities and min_attendees come from the plan's type owning the
// encounter's type id (EncounterPlan::find). Every encounter must have an
// owner; that is not checked, and one without is undefined behaviour
// (docs/adr/0015).
//
// A virtual encounter is at no Venue at all, so its Slot Venue Type is absent
// and enc.venue_type_id is not read. Whether it is virtual is answered by
// isVirtualVenue(enc.venue_id): a property of the instance, not a config flag
// reached through a lookup that can miss.
std::vector<EncounterEligibility> computeLocalEligibility(
    const std::vector<CoordinatedEncounter>& daily_encounters,
    double current_simulation_time, const EncounterPlan& plan,
    const WorldState& world, PolicyManager* policy_manager);

}  // namespace encounters
}  // namespace june
