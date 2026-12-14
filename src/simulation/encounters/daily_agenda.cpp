#include "simulation/encounters/daily_agenda.h"

#include <algorithm>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <tuple>
#include <unordered_set>
#include <utility>

#include "utils/deterministic_rng.h"

namespace june {
namespace encounters {

DailyAgenda DailyAgenda::build(std::vector<CoordinatedEncounter> encounters) {
  std::sort(encounters.begin(), encounters.end(),
            [](const CoordinatedEncounter& a, const CoordinatedEncounter& b) {
              return std::tie(a.encounter_id, a.host_id) <
                     std::tie(b.encounter_id, b.host_id);
            });

  // Walking in that order, the first encounter seen with a given
  // (slot, participants) is the lowest, so it is the one kept. The set holds
  // indices of kept encounters, hashed and compared on (slot, participants).
  auto hash = [&](size_t i) {
    const CoordinatedEncounter& e = encounters[i];
    uint64_t h = mix_seed(static_cast<uint64_t>(e.slot), e.participants.size());
    for (PersonId pid : e.participants)
      h = mix_seed(h, static_cast<uint64_t>(pid));
    return static_cast<size_t>(h);
  };
  auto same = [&](size_t i, size_t j) {
    return encounters[i].slot == encounters[j].slot &&
           encounters[i].participants == encounters[j].participants;
  };
  std::unordered_set<size_t, decltype(hash), decltype(same)> kept(
      encounters.size(), hash, same);

  std::vector<char> keep(encounters.size(), 0);
  for (size_t i = 0; i < encounters.size(); ++i)
    keep[i] = kept.insert(i).second ? 1 : 0;
  kept.clear();  // its keys read encounters, which are moved out below

  DailyAgenda agenda;
  for (size_t i = 0; i < encounters.size(); ++i) {
    if (!keep[i]) continue;
    const int s = encounters[i].slot;
    if (s < 0)
      throw std::runtime_error("coordinated encounter " +
                               std::to_string(encounters[i].encounter_id) +
                               " has negative slot " + std::to_string(s));
    if (static_cast<size_t>(s) >= agenda.by_slot_.size())
      agenda.by_slot_.resize(static_cast<size_t>(s) + 1);
    agenda.by_slot_[static_cast<size_t>(s)].push_back(std::move(encounters[i]));
  }
  return agenda;
}

const std::vector<CoordinatedEncounter>& DailyAgenda::slot(
    int slot_index) const {
  static const std::vector<CoordinatedEncounter> kNone;
  if (slot_index < 0 || static_cast<size_t>(slot_index) >= by_slot_.size())
    return kNone;
  return by_slot_[static_cast<size_t>(slot_index)];
}

size_t DailyAgenda::size() const {
  size_t n = 0;
  for (const auto& s : by_slot_) n += s.size();
  return n;
}

}  // namespace encounters
}  // namespace june
