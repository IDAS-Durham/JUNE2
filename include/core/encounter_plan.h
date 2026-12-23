#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "core/selection_criterion.h"
#include "core/types.h"

namespace june {

// =============================================================================
// Encounter plan: every encounter type, resolved once against the world
// =============================================================================

// An encounter needs at least this many attendees unless its def says
// otherwise: an encounter with yourself is not an encounter.
inline constexpr int kDefaultMinAttendees = 2;

// Distribution type for invite counts and daily budgets (uint8_t for fast
// comparison)
enum class DistributionType : uint8_t { POISSON = 0, BINOMIAL, FIXED };

DistributionType parseDistributionType(const std::string& s);
struct InviteDistribution {
  DistributionType type = DistributionType::FIXED;
  double mean = 1.0;  // For poisson: λ (expected number of invites)
  double p = 0.5;     // For binomial: per-friend invite probability
  int count = 1;      // For fixed: exact number of invites
};

// Where an encounter's Proposal Rate comes from: exactly one per def, decided
// from the three input fields (proposal_probability, a csv frequency_group,
// rate_source: participation) by rateSourceOf. Membership of a budget-only
// group is separate and combines with any source.
enum class ProposalRateSource : uint8_t {
  Probability,     // proposal_probability, rolled per valid slot
  FrequencyGroup,  // the group's csv rate, rolled once per person and day
  Participation,   // the host's participation rate, rolled once per day
};

// What one encounter type's visit does to its attendees.
struct VisitHop {
  int16_t schedule_idx = -1;  // temporary schedule the invitee hops onto
  // The schedule's own return target; -1 = back to the person's own.
  int16_t return_schedule_idx = -1;
  // Recorded as every attendee's activity: ordinary resolution may have
  // picked something else for the slot.
  int16_t trigger_activity_idx = -1;
  // Slots the trip lasts: how long it keeps an invitee from anything else.
  int trip_length = 1;
};

// The contact matrix a Virtual Encounter mixes under, by encounter type id.
struct VirtualEncounterMatrix {
  uint8_t encounter_type_id = kDefaultEncounterTypeId;
  std::string matrix_name;  // its virtual_contact_matrix, else its own name
};

// One encounter type: a def with every name it uses turned into an index.
// Values, not pointers into the config, so a copied config stays valid.
struct EncounterType {
  std::string name;
  uint8_t type_id = kDefaultEncounterTypeId;

  int network_idx = -1;
  bool is_virtual = false;
  // The matrix a virtual encounter mixes under: its virtual_contact_matrix,
  // else its own name. Empty for a physical encounter.
  std::string virtual_matrix_name;
  // A physical encounter's allowed_venues as venue type ids, in config order.
  // The order feeds the venue draw.
  std::vector<int> venue_type_ids;

  ActivityMask trigger_mask = 0;
  std::vector<int16_t> trigger_activity_indices;  // trigger_slots, in order
  std::optional<VisitHop> visit_hop;

  int min_attendees = kDefaultMinAttendees;
  int priority = 0;  // the def's, for the log; the plan is already ordered
  double acceptance_probability = 1.0;
  ProposalRateSource rate_source = ProposalRateSource::Probability;
  double proposal_probability = 0.0;  // read only for Probability
  InviteDistribution invite_distribution;
  // Every host invites one person, by config: a fixed count of 1, or of 0,
  // which is raised to 1. A random count never qualifies, even when it draws
  // 1, as the invitee's rank cannot see the draw.
  bool invites_exactly_one = false;
  InviteDistribution daily_max_distribution;

  int group = -1;  // index into EncounterPlan::groups(), or -1
  // Keys the per-(host, day) stream: the type's position in the plan.
  uint64_t rng_stream = 0;
  // A Participation type's name-keyed stream for its daily roll.
  uint64_t participation_rng_key = 0;
};

// Raw row from a frequency-group CSV, resolved for fast per-person lookup.
struct FrequencyRow {
  std::vector<SelectionCriterion> criteria;  // matched against Person
  double daily_probability = 0.0;            // rate normalized to per-day
};

// One frequency group. Index = position of the name in sorted order, the
// order the daily summary prints them in.
struct PlannedGroup {
  std::string name;
  // No csv: the group rolls nothing and only enforces the shared budget.
  bool budget_only = false;
  uint64_t rng_key = 0;  // hash_name(name): keys the daily budget roll
  // The csv rows, filters resolved against the world; first match wins.
  // Empty for a budget-only group.
  std::vector<FrequencyRow> rows;
};

// Every switched-on encounter type in priority order, and the one way to look
// one up by its id. Built by CoordinatedEncounterConfig::resolve; empty when
// coordinated encounters are switched off. A switched-off def has no type
// here; only its hop schedule is kept, as a visit schedule.
class EncounterPlan {
 public:
  EncounterPlan() = default;
  // Types in priority order with distinct ids; groups in name order.
  // extra_visit_schedules: hop schedules of switched-off defs, which still
  // count as visits. extra_virtual_matrices: switched-off virtual defs, whose
  // id a follow rule may still tag followers with.
  EncounterPlan(std::vector<EncounterType> types,
                std::vector<PlannedGroup> groups,
                const std::vector<int16_t>& extra_visit_schedules = {},
                std::vector<VirtualEncounterMatrix> extra_virtual_matrices = {});

  const std::vector<EncounterType>& types() const { return types_; }
  const std::vector<PlannedGroup>& groups() const { return groups_; }

  // The type owning an id; nullptr if none or switched off.
  const EncounterType* find(uint8_t type_id) const {
    const int16_t index = index_by_type_id_[type_id];
    return index < 0 ? nullptr : &types_[static_cast<size_t>(index)];
  }

  // Whether a schedule is some def's visit hop, switched on or off.
  bool isVisitSchedule(int16_t schedule_idx) const {
    return schedule_idx >= 0 &&
           static_cast<size_t>(schedule_idx) < is_visit_schedule_.size() &&
           is_visit_schedule_[static_cast<size_t>(schedule_idx)];
  }

  // Every virtual def, switched on or off, with the matrix it mixes under,
  // for the contact matrices to resolve. A switched-off one is kept because a
  // follow rule may name it. Includes defs that named no matrix: load-time
  // resolution reports them rather than letting them quietly pick up the
  // scenario default.
  std::vector<VirtualEncounterMatrix> virtualMatrices() const;

 private:
  std::vector<EncounterType> types_;
  std::vector<PlannedGroup> groups_;
  std::array<int16_t, 256> index_by_type_id_ = emptyIndex();
  std::vector<bool> is_visit_schedule_;  // indexed by schedule type
  std::vector<VirtualEncounterMatrix> switched_off_virtual_matrices_;

  static std::array<int16_t, 256> emptyIndex() {
    std::array<int16_t, 256> index;
    index.fill(-1);
    return index;
  }
};

}  // namespace june
