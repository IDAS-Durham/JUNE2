#include "simulation/encounters/daily_agenda.h"

#include <algorithm>
#include <cstdint>
#include <utility>

namespace june {
namespace encounters {

DailyAgenda DailyAgenda::build(std::vector<CoordinatedEncounter> encounters,
                               uint64_t random_seed) {
  const EncounterClashOrder clash_order{random_seed};
  std::sort(encounters.begin(), encounters.end(),
            [&](const CoordinatedEncounter& a, const CoordinatedEncounter& b) {
              return clash_order(encounterKey(a), encounterKey(b));
            });

  DailyAgenda agenda;
  for (auto& encounter : encounters) {
    const auto slot_index = static_cast<size_t>(encounter.slot);
    if (slot_index >= agenda.by_slot_.size())
      agenda.by_slot_.resize(slot_index + 1);
    agenda.by_slot_[slot_index].push_back(std::move(encounter));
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
