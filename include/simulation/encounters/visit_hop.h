#pragma once

#include <cstdint>
#include <optional>
#include <vector>

#include "core/config.h"
#include "core/types.h"
#include "core/world_state.h"

// Visit hops: an invitee who goes to a coordinated encounter with a
// hop_schedule goes on that trip from the encounter, so they can stay on at the
// host's venue (for the night, say) through remain_at_previous_venue slots.
// The host never travels: the encounter is at the host's own venue.
namespace june {
namespace encounters {

// What one encounter type's visit does to its attendees.
struct VisitHop {
  int16_t schedule_idx = -1;  // temporary schedule the invitee hops onto
  // The schedule's own return target; -1 = back to the person's own.
  int16_t return_schedule_idx = -1;
  // Recorded as every attendee's activity: ordinary resolution may have
  // picked something else for the slot.
  int16_t trigger_activity_idx = -1;
};

// The visit hop of the def owning an encounter type id, if it has one.
std::optional<VisitHop> visitHopFor(
    const CoordinatedEncounterConfig& encounter_config,
    uint8_t encounter_type_id);

// On a visit hop: away visiting, so not free for another encounter.
inline bool onVisit(const CoordinatedEncounterConfig& encounter_config,
                    const Person& person) {
  return encounter_config.isVisitSchedule(
      person.schedule_hop.hopped_schedule_id);
}

// For an encounter going ahead, already stamped onto `locations`: records the
// trigger activity for every attendee, and starts the trip for each one other
// than the host. The encounter stands in for the trip's first slot. Someone
// already on a hop keeps it: they get this slot's visit only.
void startVisit(const VisitHop& hop, PersonId host_id,
                const std::vector<size_t>& attendee_indices, WorldState& world,
                std::vector<PersonLocation>& locations);

}  // namespace encounters
}  // namespace june
