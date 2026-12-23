#pragma once

#include <cstdint>
#include <optional>
#include <vector>

#include "core/config.h"
#include "core/encounter_plan.h"
#include "core/world_state.h"
#include "simulation/encounters/coordinated_encounter_types.h"
#include "simulation/encounters/day_slots.h"
#include "simulation/encounters/encounter_daily_stats.h"
#include "utils/deterministic_rng.h"

namespace june {

// Decides who hosts today, whom they invite, where and in which slot. Every
// draw is keyed on the host, so a host's proposals are the same at any rank
// count.
class ProposalGenerator {
 public:
  // Keeps references: world, plan and schedule must outlive this. The
  // population must be loaded: each person's group rows are matched here.
  ProposalGenerator(const WorldState& world, const EncounterPlan& plan,
                    const ScheduleConfig& schedule, uint64_t random_seed);

  using GroupCounts = std::vector<EncounterDailyStats::GroupCounts>;

  struct GeneratedDay {
    std::vector<EncounterProposal> proposals;
    GroupCounts group_counts;  // indexed like the plan's groups
  };

  // The proposals of this rank's hosts for the day. Nothing carries over from
  // one day to the next.
  GeneratedDay generate(int current_day, int day_type_idx) const;

 private:
  // Per-run state of one plan group (same index as EncounterPlan::groups()).
  struct GroupRows {
    // First CSV row each person (by person_idx) matches, kNoRow if none,
    // worked out at construction. The rows may only read what stays fixed
    // over a run (resolve refuses days_since_recovery), so the match is kept;
    // the roll against its rate stays daily. Empty for a group without rows
    // or that no type belongs to.
    std::vector<uint32_t> row_by_person;
  };
  static constexpr uint32_t kNoRow = 0xFFFFFFFE;

  // Where an encounter is held.
  struct VenueChoice {
    VenueId id;
    int type_id;
  };

  // Today's state of one frequency group for the person being generated.
  enum class GroupToday : uint8_t { Unrolled, Miss, Available, Spent };

  // What generate knows about the host it is on, passed to each
  // helper and reset per host. Defined in the .cpp.
  struct HostDay;

  const WorldState& world_;
  const EncounterPlan& plan_;
  const ScheduleConfig& schedule_;  // trip lengths of hop schedules
  uint64_t random_seed_;
  std::vector<GroupRows> groups_;  // indexed like plan_.groups()

  // The (person, group) daily gate. Rolls the budget on the person's first
  // encounter in the group today (a group-keyed stream, independent of def
  // order) and counts it in group_counts. False if the roll missed or a
  // higher-priority encounter in the group already spent the budget.
  bool isFrequencyGroupBudgetAvailable(const Person& person, size_t person_idx,
                                       int group, int current_day,
                                       HostDay& host_day,
                                       GroupCounts& group_counts) const;

  // rate_source: participation. One roll per (host, day, encounter) against
  // the host schedule's participation rate for the trigger activity on
  // today's day type. Call only once valid slots exist.
  bool rollParticipationRate(const Person& person, const EncounterType& type,
                             int current_day, int day_type_idx) const;

  // Samples the per-type daily budget, clamped to available slot count
  int sampleTypeBudget(const EncounterType& type, int num_valid_slots,
                       SplitMix64& gen) const;

  // The venue the host holds the encounter at: its own virtual venue, or
  // one of its linked venues of an allowed type, drawn from gen. Nothing if
  // the host has no venue of an allowed type.
  std::optional<VenueChoice> selectVenue(const Person& person,
                                         const EncounterType& type,
                                         HostDay& host_day,
                                         SplitMix64& gen) const;

  // Samples invite count, sorts and shuffles partners in place, and emits
  // proposals into out_proposals
  void emitProposals(const Person& person, const EncounterType& type,
                     int slot_idx, const VenueChoice& venue,
                     std::vector<PersonId>& partners, SplitMix64& gen,
                     std::vector<EncounterProposal>& out_proposals) const;

  // Per-slot body of generate. Runs the rate gate (the
  // proposal_probability roll, if that is the rate source), venue selection,
  // partner gather, and emitProposals. On success, marks the slot in
  // host_day.slots and, for a grouped encounter, spends the group's budget.
  // Returns true iff a proposal block was emitted.
  bool tryEmitForOneSlot(const Person& person, const EncounterType& type,
                         int slot_idx, SplitMix64& gen, HostDay& host_day,
                         GeneratedDay& generated) const;

  // Per-(person, encounter) body of generate. Builds the per-person
  // RNG, runs the frequency-group gate, finds the valid slots among those
  // the host has not yet committed, computes the per-type budget, and
  // iterates the per-slot emit loop.
  void proposeForOnePersonOneEncounter(const Person& person, size_t person_idx,
                                       const EncounterType& type,
                                       int current_day, int day_type_idx,
                                       HostDay& host_day,
                                       GeneratedDay& generated) const;
};

}  // namespace june
