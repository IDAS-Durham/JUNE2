#pragma once

#include <vector>

#include "core/encounter_plan.h"
#include "core/world_state.h"
#include "simulation/encounters/coordinated_encounter_types.h"

namespace june {

// Turns the replies to this rank's hosts into encounters: one per encounter
// key whose host plus acceptances reach its type's min_attendees, in key
// order. An encounter with a withdrawn reply is dropped.
std::vector<CoordinatedEncounter> finaliseEncounters(
    const std::vector<EncounterReply>& replies, const EncounterPlan& plan,
    const WorldState& world);

}  // namespace june
