#pragma once

#include <array>
#include <cstddef>
#include <iosfwd>
#include <string>
#include <vector>

#include "activity/coordinated_encounter_types.h"
#include "core/config.h"

namespace june {

// The counts behind the [ENCOUNTER DAILY SUMMARY]: one day's proposals,
// replies, finalised encounters and frequency-group budget rolls. Counts are
// kept in flat arrays indexed by encounter type id and by group index, so
// counting a record is an array increment, and the sum over ranks is one
// all-reduce per array.
class EncounterDailyStats {
 public:
  // Per encounter type id. ReplyStatus order, from kAccepted on.
  enum TypeField : int {
    kProposals,
    kAccepted,
    kRejectedNotFound,
    kRejectedDead,
    kRejectedCommitted,
    kRejectedNoDef,
    kRejectedSchedule,
    kRejectedDeclined,
    kFinalized,
    kParticipants,
    kNumTypeFields
  };
  using TypeCounts = std::array<int, kNumTypeFields>;
  // Every value an encounter_type_id (uint8_t) can take, so no record is
  // ever out of range.
  using ByType = std::array<TypeCounts, 256>;

  // Per frequency group: counted once per (person, group, day) when the
  // budget is rolled, and once per proposal block the group lets through.
  struct GroupCounts {
    int persons_evaluated = 0;
    int budget_hits = 0;
    int encounters_emitted = 0;
    double sum_daily_p = 0.0;
  };

  // Zeroes every count and sizes the group counts to num_groups.
  void reset(size_t num_groups);

  void countProposals(const std::vector<EncounterProposal>& proposals);
  void countReplies(const std::vector<EncounterReply>& replies);
  void countFinalized(const std::vector<CoordinatedEncounter>& finalized);
  void countGroupRoll(int group, double daily_p, bool hit) {
    GroupCounts& g = groups_[group];
    g.persons_evaluated++;
    g.sum_daily_p += daily_p;
    if (hit) g.budget_hits++;
  }
  void countGroupEmit(int group) { groups_[group].encounters_emitted++; }

  const TypeCounts& byType(uint8_t type_id) const { return by_type_[type_id]; }
  const GroupCounts& group(int g) const { return groups_[g]; }

  // Sums the counts over all ranks and, if `print`, writes the summary for
  // `day` to `out`: one block per def in `defs` (config order, counted under
  // its encounter type id) and one line per group in `group_names` (indexed
  // like the group counts). Collective under MPI: every rank calls it.
  void reduceAndPrint(int day, const std::vector<CoordinatedEncounterDef>& defs,
                      const std::vector<std::string>& group_names, bool print,
                      std::ostream& out) const;

 private:
  ByType by_type_{};
  std::vector<GroupCounts> groups_;
};

}  // namespace june
