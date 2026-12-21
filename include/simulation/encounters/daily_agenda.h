#pragma once

#include <cstdint>
#include <vector>

#include "simulation/encounters/coordinated_encounter_types.h"

// The day's coordinated encounters as injection reads them, built once a day
// after negotiation and not changed until the next day's replaces it.
namespace june {
namespace encounters {

class DailyAgenda {
 public:
  // No encounters in any slot.
  DailyAgenda() = default;

  // From every finalised encounter this rank takes part in today: those its
  // own hosts finalised and, under MPI, those from other ranks that have a
  // participant here. The order they come in does not matter.
  //
  // - Dedup: of the encounters with the same participants in the same slot
  //   (both halves of a mutual A->B, B->A pair), only the first in clash
  //   order (EncounterClashOrder for random_seed) is kept.
  // - Order: each slot's encounters are in clash order, a total order on the
  //   encounter key, so it is the same at any rank count. Injection order is
  //   behaviour: a person in two encounters of one slot ends up at the later
  //   one.
  static DailyAgenda build(std::vector<CoordinatedEncounter> encounters,
                           uint64_t random_seed);

  // The encounters of one slot, in injection order. Empty for a slot with
  // none.
  const std::vector<CoordinatedEncounter>& slot(int slot_index) const;

  // How many encounters, over all slots.
  size_t size() const;

 private:
  std::vector<std::vector<CoordinatedEncounter>> by_slot_;
};

}  // namespace encounters
}  // namespace june
