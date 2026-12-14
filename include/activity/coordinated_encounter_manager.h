#pragma once

#include <array>
#include <map>
#include <optional>
#include <random>
#include <set>
#include <unordered_set>
#include <vector>

#include "coordinated_encounter_types.h"
#include "core/config.h"
#include "core/world_state.h"
#include "simulation/encounters/visit_hop.h"
#include "utils/deterministic_rng.h"

namespace june {

class CoordinatedEncounterManager {
 public:
  CoordinatedEncounterManager(const WorldState& world, const Config& config,
                              int mpi_rank);

  // Main entry point for deciding if individuals want to propose encounters
  void generateProposals(int current_day,
                         std::vector<EncounterProposal>& out_proposals,
                         int day_type_idx);

  // Process incoming proposals and decide whether to accept.
  // host_proposals: proposals generated locally (where local people are hosts),
  //   needed for detecting mutual proposals across MPI ranks.
  void processProposals(const std::vector<EncounterProposal>& in_proposals,
                        const std::vector<EncounterProposal>& host_proposals,
                        std::vector<EncounterReply>& out_replies,
                        int day_type_idx);

  // Finalize encounters based on replies and distribute them
  void finalizeEncounters(const std::vector<EncounterReply>& replies,
                          std::vector<CoordinatedEncounter>& out_finalized);

  // Reset daily state
  void resetDaily();

  const std::vector<CoordinatedEncounter>& getDailyEncounters() const {
    return daily_encounters_;
  }

  // Add a remotely-finalized encounter to the daily list (for MPI)
  void addDailyEncounter(const CoordinatedEncounter& enc) {
    daily_encounters_.push_back(enc);
  }

  // Key for mutual-proposal lookup. A proposal (host=A, invitee=B, slot=S,
  // type=T) is "mutual" iff the reverse (B→A, S, T) is also in the set.
  // Public so file-local helpers in coordinated_encounter_manager.cpp can
  // name the type.
  struct ProposalKey {
    PersonId host;
    PersonId invitee;
    int slot;
    uint8_t encounter_type_id;

    bool operator==(const ProposalKey& o) const {
      return host == o.host && invitee == o.invitee && slot == o.slot &&
             encounter_type_id == o.encounter_type_id;
    }
  };
  struct ProposalKeyHash {
    size_t operator()(const ProposalKey& k) const;
  };
  using ProposalSet = std::unordered_set<ProposalKey, ProposalKeyHash>;

  // Daily aggregate frequency-group budget stats for debug reporting.
  // Public so file-local helpers can name the type.
  struct FreqGroupStats {
    int persons_evaluated = 0;
    int budget_hits = 0;
    int encounters_emitted = 0;
    double sum_daily_p = 0.0;
  };

 private:
  // Bit s set = slot s of today's day type. Generation refuses a schedule
  // with more than kMaxSlotsPerDay slots in a day.
  using SlotMask = uint64_t;
  static constexpr int kMaxSlotsPerDay = 64;

  // One frequency group, resolved once. Index = position of the name in
  // sorted order, the order the daily summary prints them in.
  struct CompiledGroup {
    const FrequencyGroup* group = nullptr;
    bool budget_only = false;
    uint64_t rng_key = 0;  // hash_name(name): keys the daily budget roll
    bool used = false;     // some proposing def belongs to it
    // First CSV row each person (by person_idx) matches: kNoRow if none,
    // kUnmatched until the person is first evaluated. The rows may only read
    // what stays fixed over a run (resolve refuses days_since_recovery), so
    // the match is kept; the roll against its rate stays daily. Empty for a
    // group without rows.
    std::vector<uint16_t> row_by_person;
  };
  static constexpr uint16_t kNoRow = 0xFFFE;
  static constexpr uint16_t kUnmatched = 0xFFFF;

  // One enabled encounter def that can propose (its network resolved), in
  // priority order, with every name it uses turned into an index.
  struct CompiledEncounter {
    const CoordinatedEncounterDef* def = nullptr;
    // Keys the per-(host, day) stream: the def's position among proposing
    // defs, as the type-major loop numbered them.
    uint64_t rng_stream = 0;
    int group = -1;  // index into groups_, or -1
    // The rate is the scalar proposal_probability, rolled per valid slot:
    // no participation source and no rate-bearing group.
    bool rolls_per_slot = false;
    // allowed_venues as venue type indices, in config order (a name the
    // world lacks is left out). The order feeds the venue draw.
    std::vector<int> venue_type_ids;
  };

  // Where an encounter is held.
  struct VenueChoice {
    VenueId id;
    int type_id;
  };

  // Today's state of one frequency group for the person being generated.
  enum class GroupToday : uint8_t { Unrolled, Miss, Available, Spent };

  const WorldState& world_;
  const Config& config_;
  int mpi_rank_;

  // --- compiled once, in the constructor ---
  std::vector<std::string> group_names_;  // sorted; index = group index
  std::vector<CompiledGroup> groups_;
  std::vector<CompiledEncounter> plan_;
  // The enabled def that owns each encounter type id (first in config
  // order), or nullptr. Judges incoming proposals.
  std::array<const CoordinatedEncounterDef*, 256> def_by_type_id_{};

  // --- daily state, cleared by resetDaily ---
  std::vector<CoordinatedEncounter> daily_encounters_;
  // Per person_idx: slots committed today, as host (set while generating)
  // or as invitee (set on accepting). Replies read it to reject an invitee
  // already committed in the slot.
  std::vector<SlotMask> committed_slots_;
  // Per group index: today's budget-roll counters.
  std::vector<FreqGroupStats> freq_group_stats_;
  // Which schedules are visits. Rebuilt with the rest of the daily state.
  encounters::VisitHops visit_hops_;

  // --- scratch, reused across people to avoid per-attempt allocation ---
  std::vector<GroupToday> group_today_;  // per group, for the current host
  std::vector<std::pair<VenueId, int>> host_venues_;  // (venue, type)
  bool host_venues_ready_ = false;
  std::vector<PersonId> partners_;

  // Builds groups_, def_by_type_id_ and plan_ from the config. Throws if an
  // enabled def names a frequency group the config does not declare.
  void compilePlan();
  // Index of the named group in groups_, or -1.
  int groupIndex(const std::string& name) const;
  // Sizes each used group's row_by_person to the world, all unmatched.
  void prepareGroupRows();

  // Logs encounter definition config on Day 0, Rank 0 only
  void logEncounterConfig(const CoordinatedEncounterDef& enc_def) const;

  // The (person, group) daily gate. Rolls the budget on the person's first
  // encounter in the group today (a group-keyed stream, independent of def
  // order) and counts it in the summary. False if the roll missed or a
  // higher-priority encounter in the group already spent the budget.
  bool isFrequencyGroupBudgetAvailable(const Person& person, size_t person_idx,
                                       int group, int current_day);

  // How many of today's slots, from the first, the person's current visit
  // covers. 0 when not on a visit.
  int visitSlotsLeft(const Person& person) const;

  // rate_source: participation. One roll per (host, day, encounter) against
  // the host schedule's participation rate for the trigger activity on
  // today's day type. Call only once valid slots exist.
  bool rollParticipationRate(const Person& person,
                             const CoordinatedEncounterDef& enc_def,
                             int current_day, int day_type_idx) const;

  // Samples the per-type daily budget, clamped to available slot count
  int sampleTypeBudget(const CoordinatedEncounterDef& enc_def,
                       int num_valid_slots, SplitMix64& gen) const;

  // The venue the host holds the encounter at: its own virtual venue, or
  // one of its linked venues of an allowed type, drawn from gen. Nothing if
  // the host has no venue of an allowed type.
  std::optional<VenueChoice> selectVenue(const Person& person,
                                         const CompiledEncounter& enc,
                                         SplitMix64& gen);

  // Samples invite count, shuffles partners_, and emits proposals into
  // out_proposals
  void emitProposals(const Person& person,
                     const CoordinatedEncounterDef& enc_def, int slot_idx,
                     const VenueChoice& venue, SplitMix64& gen,
                     std::vector<EncounterProposal>& out_proposals);

  // Per-slot body of generateProposals. Runs the rate gate (the
  // proposal_probability roll, if that is the rate source), venue selection,
  // partner gather, and emitProposals. On success, marks the slot in
  // host_slots and, for a grouped encounter, spends the group's budget.
  // Returns true iff a proposal block was emitted.
  bool tryEmitForOneSlot(const Person& person, const CompiledEncounter& enc,
                         int slot_idx, SplitMix64& gen, SlotMask& host_slots,
                         std::vector<EncounterProposal>& out_proposals);

  // Per-(person, encounter) body of generateProposals. Builds the per-person
  // RNG, runs the frequency-group gate, finds the valid slots among those
  // the host has not yet committed, computes the per-type budget, and
  // iterates the per-slot emit loop.
  void proposeForOnePersonOneEncounter(
      const Person& person, size_t person_idx, const CompiledEncounter& enc,
      int current_day, int day_type_idx, SlotMask& host_slots,
      std::vector<EncounterProposal>& out_proposals);

  // --- processProposals helpers ---

  // Per-proposal decision: produces the reply (status filled in), and
  // side-effects committed_slots_ on accept. Caller appends the result to
  // out_replies.
  EncounterReply replyForOneProposal(const EncounterProposal& prop,
                                     int day_type_idx,
                                     const ProposalSet& proposal_set);

  // Checks if the invitee's schedule is compatible with the encounter at the
  // given slot
  bool isScheduleCompatible(const Person& invitee, int slot,
                            const CoordinatedEncounterDef& def,
                            int day_type_idx) const;

 public:
  // Daily aggregate debug summary for encounter pipeline
  struct DailyEncounterStats {
    // Per encounter type (by name)
    struct TypeStats {
      int proposals_generated = 0;
      int accepted = 0;
      int rejected_not_found = 0;
      int rejected_dead = 0;
      int rejected_committed = 0;
      int rejected_no_def = 0;
      int rejected_schedule = 0;
      int rejected_declined = 0;
      int finalized_encounters = 0;
      int total_participants = 0;
    };
    std::map<std::string, TypeStats> by_type;
    int total_proposals = 0;
    int total_finalized = 0;
  };

  // Call after each phase to accumulate stats
  void accumulateProposalStats(const std::vector<EncounterProposal>& proposals);
  void accumulateReplyStats(const std::vector<EncounterReply>& replies);
  void accumulateFinalizeStats(
      const std::vector<CoordinatedEncounter>& finalized);
  void printDailyEncounterSummary(int day) const;

 private:
  DailyEncounterStats daily_stats_;
};

}  // namespace june
