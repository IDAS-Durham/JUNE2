// Pass 2 of coordinated-encounter injection: see injection.h.
#include "simulation/encounters/injection.h"

#include "simulation/encounters/visit_hop.h"

namespace june {
namespace encounters {

void injectGoingAhead(const std::vector<GoingAheadEncounter>& going_ahead,
                      WorldState& world, std::vector<PersonLocation>& locations,
                      EncounterExchange& exchange) {
  for (const auto& going : going_ahead) {
    const auto& enc = *going.encounter;
    for (size_t array_idx : going.local_attendees) {
      locations[array_idx].venue_id = enc.venue_id;
      locations[array_idx].encounter_type_id = enc.encounter_type_id;
      // Copy the host's subset so every participant is binned in the host's
      // subgroup rather than using the scheduled venue's subset. Virtual
      // venues have no subset and retain -1.
      if (enc.host_subset_index >= 0)
        locations[array_idx].subset_index = enc.host_subset_index;
    }
    if (going.type->visit_hop)
      startVisit(*going.type->visit_hop, enc.host_id, going.local_attendees,
                 world, locations);

    // isVirtualVenue, to match the test in Domain::ownsVenue. Hosted even
    // with no local attendee: the host's rank must own a virtual venue that
    // goes ahead, or remote attendees are dropped.
    if (isVirtualVenue(enc.venue_id))
      exchange.hostVirtualVenue(enc.venue_id, enc.host_id);
  }
}

}  // namespace encounters
}  // namespace june
