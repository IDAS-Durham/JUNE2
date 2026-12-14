#include "simulation/encounters/visit_hop.h"

namespace june {
namespace encounters {

VisitHops buildVisitHops(const std::vector<CoordinatedEncounterDef>& defs) {
  VisitHops out;
  for (const auto& def : defs) {
    if (def.cached_hop_schedule_idx < 0) continue;
    VisitHop hop;
    hop.schedule_idx = def.cached_hop_schedule_idx;
    hop.return_schedule_idx = def.cached_hop_return_schedule_idx;
    hop.trigger_activity_idx = def.cached_trigger_activity_idx;
    out.by_encounter_type[def.cached_encounter_type_id] = hop;
    const auto schedule = static_cast<size_t>(hop.schedule_idx);
    if (out.is_visit_schedule.size() <= schedule)
      out.is_visit_schedule.resize(schedule + 1, false);
    out.is_visit_schedule[schedule] = true;
  }
  return out;
}

void startVisit(const VisitHop& hop, PersonId host_id,
                const std::vector<size_t>& attendee_indices, WorldState& world,
                std::vector<PersonLocation>& locations) {
  for (size_t index : attendee_indices) {
    if (hop.trigger_activity_idx >= 0)
      locations[index].activity_index = hop.trigger_activity_idx;
    Person& person = world.people[index];
    if (person.id == host_id || person.schedule_hop.isActive()) continue;
    const int16_t return_to =
        hop.return_schedule_idx != -1
            ? hop.return_schedule_idx
            : static_cast<int16_t>(person.schedule_type_id);
    person.schedule_hop = ScheduleHop::begin(hop.schedule_idx, return_to);
    person.schedule_hop.consumeSlot0();
  }
}

}  // namespace encounters
}  // namespace june
