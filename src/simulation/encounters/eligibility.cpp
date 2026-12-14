#include "simulation/encounters/eligibility.h"

#include <algorithm>
#include <utility>

#ifdef USE_MPI
#include "parallel/mpi_utils.h"
#endif

namespace june {
namespace encounters {

GlobalEligibility exchangeGlobalEligibility(
    const std::vector<EncounterEligibility>& slot_encounters,
    const std::vector<CoordinatedEncounter>& daily_encounters,
    const WorldState& world, bool exchange, bool want_ids) {
  GlobalEligibility out;
#ifdef USE_MPI
  if (!exchange) return out;
  // Flat [host, eid, value, host, eid, value, ...]; value is a person id or a
  // count. The host travels because the eid alone may name two encounters.
  std::vector<int32_t> local;
  for (const auto& ee : slot_encounters) {
    const auto& enc = daily_encounters[ee.encounter_idx];
    bool has_remote = false;
    for (PersonId pid : enc.participants)
      if (world.person_index.find(pid) == world.person_index.end()) {
        has_remote = true;
        break;
      }
    if (!has_remote) continue;
    const int32_t host = enc.host_id;
    const auto eid = static_cast<int32_t>(enc.encounter_id);
    if (!want_ids) {
      local.insert(local.end(),
                   {host, eid, static_cast<int32_t>(ee.local_eligible)});
      continue;
    }
    for (const size_t index : ee.eligible_indices)
      local.insert(local.end(), {host, eid, world.people[index].id});
  }
  const std::vector<int32_t> all = mpi_utils::allgathervInt32(local);
  for (size_t i = 0; i + 2 < all.size(); i += 3) {
    const EncounterKey key{all[i], all[i + 1]};
    if (want_ids)
      out.ids[key].push_back(all[i + 2]);
    else
      out.counts[key] += all[i + 2];
  }
  for (auto& [key, ids] : out.ids) {
    std::sort(ids.begin(), ids.end());
    out.counts[key] = static_cast<int>(ids.size());
  }
#else
  (void)slot_encounters;
  (void)daily_encounters;
  (void)world;
  (void)exchange;
  (void)want_ids;
#endif
  return out;
}

int eligibleCountOnEveryRank(const EncounterEligibility& ee,
                             const CoordinatedEncounter& enc,
                             const GlobalEligibility& global) {
  const auto found = global.counts.find(keyOf(enc));
  return found != global.counts.end() ? found->second : ee.local_eligible;
}

std::vector<PersonId> eligibleOnEveryRank(const EncounterEligibility& ee,
                                          const CoordinatedEncounter& enc,
                                          const WorldState& world,
                                          const GlobalEligibleIds& remote) {
  // An encounter with a participant on another rank was exchanged, and the
  // ids that came back already include this rank's own
  const auto found = remote.find(keyOf(enc));
  if (found != remote.end()) return found->second;
  std::vector<PersonId> ids;
  for (const size_t index : ee.eligible_indices)
    ids.push_back(world.people[index].id);
  std::sort(ids.begin(), ids.end());
  return ids;
}

std::vector<InjectedEncounter> goingAhead(
    const std::vector<EncounterEligibility>& slot_encounters,
    const std::vector<CoordinatedEncounter>& daily_encounters,
    const WorldState& world, const GlobalEligibleIds& remote) {
  std::vector<InjectedEncounter> out;
  for (const auto& ee : slot_encounters) {
    const auto& enc = daily_encounters[ee.encounter_idx];
    std::vector<PersonId> ids = eligibleOnEveryRank(ee, enc, world, remote);
    if (static_cast<int>(ids.size()) < ee.min_required) continue;
    out.push_back({enc.encounter_id, enc.host_id, enc.encounter_type_id,
                   static_cast<uint8_t>(enc.slot), std::move(ids)});
  }
  return out;
}

EncounterLookups buildEncounterLookups(
    const WorldState& world,
    const std::vector<CoordinatedEncounterDef>& encounters) {
  EncounterLookups out;
  for (const auto& def : encounters) {
    int type_id = world.getEncounterTypeIndex(def.name);
    if (type_id < 0) continue;
    std::vector<int16_t> indices;
    for (const auto& slot_name : def.trigger_slots) {
      int idx = world.getActivityIndex(slot_name);
      if (idx >= 0) indices.push_back(static_cast<int16_t>(idx));
    }
    out.trigger_activities[static_cast<uint8_t>(type_id)] = std::move(indices);
    out.min_attendees[static_cast<uint8_t>(type_id)] = def.min_attendees;
  }
  out.visit_hops = buildVisitHops(encounters);
  return out;
}

std::vector<EncounterEligibility> computeLocalEligibility(
    const std::vector<CoordinatedEncounter>& daily_encounters,
    int time_slot_index, double current_simulation_time,
    const EncounterLookups& lookups, const WorldState& world,
    const std::vector<PersonLocation>& locations,
    PolicyManager* policy_manager) {
  std::vector<EncounterEligibility> slot_encounters;
  for (int ei = 0; ei < static_cast<int>(daily_encounters.size()); ++ei) {
    const auto& enc = daily_encounters[ei];
    if (enc.slot != time_slot_index) continue;

    auto trig_it = lookups.trigger_activities.find(enc.encounter_type_id);

    // A virtual encounter occupies no Venue, so it never passes a venue gate.
    // Reading enc.venue_type_id for one would take a contact-matrix id for a
    // world venue-type id and gate on an unrelated real venue type. The
    // discriminator is the instance's own venue id, which cannot miss a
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
      if (lookups.visit_hops.onVisit(person)) continue;

      bool policy_blocked = false;
      if (policy_manager && trig_it != lookups.trigger_activities.end()) {
        for (int16_t trigger_act_idx : trig_it->second) {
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

    int min_required = 2;
    auto min_it = lookups.min_attendees.find(enc.encounter_type_id);
    if (min_it != lookups.min_attendees.end()) {
      min_required = min_it->second;
    }

    EncounterEligibility ee;
    ee.encounter_idx = ei;
    ee.eligible_indices = std::move(eligible_indices);
    ee.local_eligible = static_cast<int>(ee.eligible_indices.size());
    ee.min_required = min_required;
    slot_encounters.push_back(std::move(ee));
  }
  return slot_encounters;
}

}  // namespace encounters
}  // namespace june
