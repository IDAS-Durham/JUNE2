#include "simulation/encounters/eligibility.h"

#include <algorithm>
#include <utility>

namespace june {
namespace encounters {

GlobalEligibility exchangeGlobalEligibility(
    const std::vector<EncounterEligibility>& slot_encounters,
    const WorldState& world, bool want_ids, EncounterExchange& exchange) {
  std::vector<EligibilityShare> local;
  for (const auto& ee : slot_encounters) {
    const auto& enc = *ee.encounter;
    bool has_remote = false;
    for (PersonId pid : enc.participants)
      if (world.person_index.find(pid) == world.person_index.end()) {
        has_remote = true;
        break;
      }
    if (!has_remote) continue;
    const int32_t host = enc.host_id;
    const int32_t slot = enc.slot;
    const int32_t type = enc.encounter_type_id;
    if (!want_ids) {
      local.push_back(
          {host, slot, type, static_cast<int32_t>(ee.eligible_indices.size())});
      continue;
    }
    for (const size_t index : ee.eligible_indices)
      local.push_back({host, slot, type, world.people[index].id});
  }
  GlobalEligibility out;
  out.carries_ids = want_ids;
  for (const auto& share : exchange.eligibility(local)) {
    const uint64_t key = encounterKey(share.host, share.slot, share.type);
    if (want_ids)
      out.ids[key].push_back(share.value);
    else
      out.counts[key] += share.value;
  }
  for (auto& [key, ids] : out.ids) {
    std::sort(ids.begin(), ids.end());
    out.counts[key] = static_cast<int>(ids.size());
  }
  return out;
}

std::vector<GoingAheadEncounter> goingAhead(
    std::vector<EncounterEligibility> slot_encounters,
    const GlobalEligibility& global, const WorldState& world) {
  std::vector<GoingAheadEncounter> out;
  for (auto& ee : slot_encounters) {
    const uint64_t key = encounterKey(*ee.encounter);
    const auto counted = global.counts.find(key);
    const int eligible = counted != global.counts.end()
                             ? counted->second
                             : static_cast<int>(ee.eligible_indices.size());
    if (eligible < ee.type->min_attendees) continue;

    std::vector<PersonId> ids;
    if (global.carries_ids) {
      // An exchanged encounter's ids already include this rank's own
      const auto exchanged = global.ids.find(key);
      if (exchanged != global.ids.end()) {
        ids = exchanged->second;
      } else {
        for (const size_t index : ee.eligible_indices)
          ids.push_back(world.people[index].id);
        std::sort(ids.begin(), ids.end());
      }
    }
    out.push_back({ee.encounter, ee.type, std::move(ee.eligible_indices),
                   std::move(ids)});
  }
  return out;
}

std::vector<EncounterEligibility> computeLocalEligibility(
    const std::vector<CoordinatedEncounter>& daily_encounters,
    double current_simulation_time, const EncounterPlan& plan,
    const WorldState& world, const std::vector<PersonLocation>& locations,
    PolicyManager* policy_manager) {
  std::vector<EncounterEligibility> slot_encounters;
  for (const auto& enc : daily_encounters) {
    const EncounterType* type = plan.find(enc.encounter_type_id);

    // A virtual encounter occupies no Venue, so it never passes a venue gate.
    // The discriminator is the instance's own venue id, which cannot miss a
    // lookup.
    const SlotVenueType slot_venue_type =
        isVirtualVenue(enc.venue_id)
            ? SlotVenueType::absent()
            : SlotVenueType::known(enc.venue_type_id, enc.venue_id);

    std::vector<size_t> eligible_indices;
    for (PersonId pid : enc.participants) {
      auto it = world.person_index.find(pid);
      if (it == world.person_index.end()) continue;

      size_t array_idx = it->second;
      if (array_idx >= locations.size()) continue;

      const Person& person = world.people[array_idx];
      if (person.is_dead) continue;
      if (onVisit(plan, person)) continue;

      bool policy_blocked = false;
      if (policy_manager) {
        for (int16_t trigger_act_idx : type->trigger_activity_indices) {
          if (policy_manager->suppressesParticipation(
                  person, trigger_act_idx, slot_venue_type,
                  current_simulation_time)) {
            policy_blocked = true;
            break;
          }
        }
      }
      if (!policy_blocked) eligible_indices.push_back(array_idx);
    }

    slot_encounters.push_back({&enc, type, std::move(eligible_indices)});
  }
  return slot_encounters;
}

}  // namespace encounters
}  // namespace june
