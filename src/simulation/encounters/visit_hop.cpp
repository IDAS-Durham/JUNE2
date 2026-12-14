#include "simulation/encounters/visit_hop.h"

namespace june {
namespace encounters {

std::optional<VisitHop> visitHopFor(
    const CoordinatedEncounterConfig& encounter_config,
    uint8_t encounter_type_id) {
  const CoordinatedEncounterDef* def =
      encounter_config.defFor(encounter_type_id);
  if (!def || def->cached_hop_schedule_idx < 0) return std::nullopt;
  VisitHop hop;
  hop.schedule_idx = def->cached_hop_schedule_idx;
  hop.return_schedule_idx = def->cached_hop_return_schedule_idx;
  hop.trigger_activity_idx = def->cached_trigger_activity_idx;
  return hop;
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
