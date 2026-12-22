#pragma once

#include <optional>
#include <random>
#include <set>
#include <vector>

#include "core/config.h"
#include "core/world_state.h"
#include "simulation/encounters/coordinated_encounter_types.h"
#include "simulation/encounters/day_slots.h"
#include "simulation/encounters/encounter_daily_stats.h"
#include "simulation/encounters/encounter_exchange.h"
#include "simulation/encounters/proposal_answers.h"
#include "utils/deterministic_rng.h"

namespace june {

class CoordinatedEncounterManager {
 public:
  // Build only when coordinated encounters are switched on: nothing in here
  // checks. Every rank reads the same config, so all build one or none.
  CoordinatedEncounterManager(const WorldState& world, const Config& config,
                              int mpi_rank);

  // A day's negotiation as this rank sees it. Across ranks the hosted lists
  // hold each encounter once; remote ones are copies of encounters other
  // ranks host that have a participant here.
  struct NegotiatedDay {
    std::vector<CoordinatedEncounter> hosted;
    std::vector<CoordinatedEncounter> remote;
  };

  // Clears yesterday's state, then proposes, replies and finalises, counting
  // each step into the daily summary. Collective under MPI: every rank calls
  // it, and the ranks talk only through exchange.
  NegotiatedDay negotiateDay(int current_day, int day_type_idx,
                             EncounterExchange& exchange);

  // Prints the [ENCOUNTER DAILY SUMMARY] on rank 0. Collective under MPI:
  // every rank calls it.
  void printDailyEncounterSummary(int day, EncounterExchange& exchange) const;

 private:
  // Unit tests drive the steps below one at a time.
  friend struct CoordinatedEncounterManagerTestAccess;

  // --- negotiateDay's steps, in order ---

  // Clears yesterday's commitments and counts.
  void resetDaily();

  // Appends the proposals of this rank's hosts to out_proposals.
  void generateProposals(int current_day,
                         std::vector<EncounterProposal>& out_proposals,
                         int day_type_idx);

  // Turn the replies to this rank's hosts into encounters: one per encounter
  // key whose host plus acceptances reach its type's min_attendees, appended
  // to out_finalized in key order. An encounter with a withdrawn reply is
  // dropped.
  void finalizeEncounters(const std::vector<EncounterReply>& replies,
                          std::vector<CoordinatedEncounter>& out_finalized);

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

  // What generateProposals knows about the host it is on, passed to each
  // helper and reset per host. Defined in the .cpp.
  struct HostDay;

  const WorldState& world_;
  uint64_t random_seed_;
  const ScheduleConfig& schedule_;  // trip lengths of hop schedules
  int mpi_rank_;

  // --- built once, in the constructor ---
  const EncounterPlan& plan_;
  const ProposalAnswers answers_;
  std::vector<GroupRows> groups_;  // indexed like plan_.groups()

  // --- daily state, cleared by resetDaily ---
  // Per person_idx: slots committed today, as host (set while generating)
  // or as invitee (set by answers_ on accepting).
  std::vector<SlotMask> committed_slots_;
  // Today's counts for the daily summary; its group counts are indexed like
  // groups_.
  EncounterDailyStats stats_;

  // Logs every def that runs, one line each; rank 0, at construction.
  void logEncounterConfig() const;
  void logEncounterConfig(const EncounterType& type) const;

  // The (person, group) daily gate. Rolls the budget on the person's first
  // encounter in the group today (a group-keyed stream, independent of def
  // order) and counts it in the summary. False if the roll missed or a
  // higher-priority encounter in the group already spent the budget.
  bool isFrequencyGroupBudgetAvailable(const Person& person, size_t person_idx,
                                       int group, int current_day,
                                       HostDay& host_day);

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

  // Per-slot body of generateProposals. Runs the rate gate (the
  // proposal_probability roll, if that is the rate source), venue selection,
  // partner gather, and emitProposals. On success, marks the slot in
  // host_day.slots and, for a grouped encounter, spends the group's budget.
  // Returns true iff a proposal block was emitted.
  bool tryEmitForOneSlot(const Person& person, const EncounterType& type,
                         int slot_idx, SplitMix64& gen, HostDay& host_day,
                         std::vector<EncounterProposal>& out_proposals);

  // Per-(person, encounter) body of generateProposals. Builds the per-person
  // RNG, runs the frequency-group gate, finds the valid slots among those
  // the host has not yet committed, computes the per-type budget, and
  // iterates the per-slot emit loop.
  void proposeForOnePersonOneEncounter(
      const Person& person, size_t person_idx, const EncounterType& type,
      int current_day, int day_type_idx, HostDay& host_day,
      std::vector<EncounterProposal>& out_proposals);
};

}  // namespace june
