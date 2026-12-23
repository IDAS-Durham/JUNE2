#pragma once

#include <vector>

#include "core/encounter_plan.h"
#include "core/types.h"
#include "core/world_state.h"

// Visit hops: an invitee who goes to a coordinated encounter with a
// hop_schedule goes on that trip from the encounter, so they can stay on at the
// host's venue (for the night, say) through remain_at_previous_venue slots.
// The host never travels: the encounter is at the host's own venue.
namespace june {
namespace encounters {

// On a visit hop: away visiting, so not free for another encounter.
inline bool onVisit(const EncounterPlan& plan, const Person& person) {
  return plan.isVisitSchedule(person.schedule_hop.hopped_schedule_id);
}

// For an encounter going ahead, already stamped onto `locations`: records the
// trigger activity for every attendee, and starts the trip for each one other
// than the host (the hop is its EncounterType::visit_hop). The encounter stands
// in for the trip's first slot. Someone already on a hop keeps it: they get
// this slot's visit only.
void startVisit(const VisitHop& hop, PersonId host_id,
                const std::vector<size_t>& attendee_indices, WorldState& world,
                std::vector<PersonLocation>& locations);

}  // namespace encounters
}  // namespace june
