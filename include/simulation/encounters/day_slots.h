#pragma once

#include <cstdint>
#include <vector>

#include "core/config.h"
#include "core/encounter_plan.h"
#include "core/world_state.h"
#include "simulation/encounters/visit_hop.h"

// A person's slots on one day, read the same way by those who propose
// encounters and those who answer the proposals.
namespace june {

// Bit s set = slot s of today's day type; kMaxSlotsPerDay bits, checked when
// the config resolves.
using SlotMask = uint64_t;
static_assert(kMaxSlotsPerDay == 64, "SlotMask holds one day's slots");

// The person's slots on today's day type. Resolve has proved this exists:
// every non-temporary schedule has every day type of the reference schedule,
// with the same slot count (config_checks), cached_schedule_type_ never
// points at a temporary schedule, and day_type_idx comes from
// getDayTypeIndex. No code rechecks that (docs/adr/0015).
inline const std::vector<TimeSlot>& todaysSlots(const Person& person,
                                                int day_type_idx) {
  return *person.cached_schedule_type_->slots_by_day_type_idx[day_type_idx];
}

// Activities a host may propose an encounter on in the slot: its ordinary
// ones and its Coordinated-only Activities.
inline ActivityMask activitiesToPropose(const TimeSlot& slot) {
  return slot.allowed_activity_mask | slot.coordinated_only_activity_mask;
}

// Activities an invitee may accept an encounter on in the slot: whatever a
// host could propose on, and the invitee-only ones besides.
inline ActivityMask activitiesToAccept(const TimeSlot& slot) {
  return activitiesToPropose(slot) |
         slot.coordinated_invitee_only_activity_mask;
}

// How many of today's slots, from the first, the person's current visit
// covers. 0 when not on a visit.
inline int visitSlotsLeft(const Person& person, const EncounterPlan& plan,
                          const ScheduleConfig& schedule) {
  if (!encounters::onVisit(plan, person)) return 0;
  const ScheduleHop& hop = person.schedule_hop;
  return hop.slotsLeft(schedule.tripLength(hop.hopped_schedule_id));
}

}  // namespace june
