#include "simulation/encounters/finalise_encounters.h"

#include <algorithm>
#include <cstdint>
#include <numeric>
#include <utility>

namespace june {

std::vector<CoordinatedEncounter> finaliseEncounters(
    const std::vector<EncounterReply>& replies, const EncounterPlan& plan,
    const WorldState& world) {
  // One encounter per key, in key order: the order the log rows are written
  // in. Stable, so a group's first reply is its first to arrive, which
  // supplies the venue.
  std::vector<uint64_t> keys(replies.size());
  for (size_t i = 0; i < replies.size(); ++i)
    keys[i] = encounterKey(replies[i]);
  std::vector<uint32_t> order(replies.size());
  std::iota(order.begin(), order.end(), uint32_t{0});
  std::stable_sort(order.begin(), order.end(),
                   [&](uint32_t a, uint32_t b) { return keys[a] < keys[b]; });

  std::vector<CoordinatedEncounter> finalised;
  std::vector<PersonId> attendees;
  for (size_t begin = 0; begin < order.size();) {
    const EncounterReply& first = replies[order[begin]];
    size_t end = begin + 1;
    while (end < order.size() && keys[order[end]] == keys[order[begin]]) ++end;

    bool withdrawn = false;
    attendees.assign(1, first.host_id);
    for (size_t k = begin; k < end; ++k) {
      const EncounterReply& r = replies[order[k]];
      if (r.status == ReplyStatus::ACCEPTED) attendees.push_back(r.invitee_id);
      if (r.status == ReplyStatus::WITHDRAWN) withdrawn = true;
    }
    begin = end;
    // Not even the host alone: they are elsewhere.
    if (withdrawn) continue;
    std::sort(attendees.begin(), attendees.end());
    attendees.erase(std::unique(attendees.begin(), attendees.end()),
                    attendees.end());
    // Same bar as going ahead, so nothing is finalised (and logged) that
    // could never go ahead at its slot.
    if (static_cast<int>(attendees.size()) <
        plan.find(first.encounter_type_id)->min_attendees)
      continue;

    CoordinatedEncounter final_ev;
    final_ev.host_id = first.host_id;
    final_ev.venue_id = first.venue_id;
    final_ev.venue_type_id = first.venue_type_id;
    final_ev.slot = first.slot;
    final_ev.encounter_type_id = first.encounter_type_id;
    final_ev.participants = attendees;  // copies to an exact-size vector

    // Resolve the host's subset at the venue while the host is local (this
    // rank hosts the encounter). Every participant adopts it at injection.
    // Virtual venues (negative id) have no subsets, so leave it at -1.
    if (final_ev.venue_id >= 0) {
      if (const Person* h = world.getPerson(final_ev.host_id)) {
        for (const auto& meta : world.getActivityMetas(*h)) {
          for (const auto& vs : world.getActivityVenues(meta)) {
            if (vs.first == final_ev.venue_id) {
              final_ev.host_subset_index = vs.second;
              break;
            }
          }
          if (final_ev.host_subset_index >= 0) break;
        }
      }
    }

    finalised.push_back(std::move(final_ev));
  }
  return finalised;
}

}  // namespace june
