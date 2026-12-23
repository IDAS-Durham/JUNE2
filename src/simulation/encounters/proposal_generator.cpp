#include "simulation/encounters/proposal_generator.h"

#include <algorithm>
#include <array>
#include <utility>

#include "simulation/encounters/visit_hop.h"
#include "utils/filtering.h"

namespace june {

namespace {

// Draws a count from dist. For BINOMIAL the number of trials is
// n_for_binomial (the caller's upper bound).
int sampleCount(const InviteDistribution& dist, int n_for_binomial,
                SplitMix64& gen) {
  switch (dist.type) {
    case DistributionType::POISSON:
      return poisson(gen, dist.mean);
    case DistributionType::BINOMIAL:
      return binomial(gen, n_for_binomial, dist.p);
    case DistributionType::FIXED:
      return dist.count;
  }
  __builtin_unreachable();  // every DistributionType is handled above
}

// Evaluate a person against a frequency group's rows (first-match wins).
// Returns the row's position, or `no_row` if none matches (person not
// eligible for this group).
uint32_t firstMatchingRow(const Person& person, const WorldState& world,
                          const PlannedGroup& group, uint32_t no_row) {
  for (size_t r = 0; r < group.rows.size(); ++r) {
    if (filtering::matchesCriteria(person, &world, group.rows[r].criteria))
      return static_cast<uint32_t>(r);
  }
  return no_row;
}

}  // namespace

// Everything generate knows about the host it is on: written by
// one helper, read by the next, and reset in one place, begin. Built once
// per day and reused across hosts, so the buffers keep their capacity and
// no attempt allocates.
struct ProposalGenerator::HostDay {
  explicit HostDay(size_t num_groups)
      : group_today(num_groups, GroupToday::Unrolled) {}

  // Moves on to host: forgets all about the previous one.
  void begin(const Person& host) {
    host_ = &host;
    std::fill(group_today.begin(), group_today.end(), GroupToday::Unrolled);
    slots = 0;
    venues_ready_ = false;
  }

  // The host's linked venues as (venue, venue type), in (activity, venue)
  // order. Walked on the first ask, so a host that never gets as far as
  // choosing a venue never walks them; later slots and types reuse the walk.
  // getVenueTypeId (global map), not getVenue (local only), so a venue on
  // another rank is typed too.
  const std::vector<std::pair<VenueId, int>>& venues(const WorldState& world) {
    if (!venues_ready_) {
      venues_.clear();
      for (const auto& meta : world.getActivityMetas(*host_)) {
        for (const auto& v : world.getActivityVenues(meta))
          venues_.push_back({v.first, world.getVenueTypeId(v.first)});
      }
      venues_ready_ = true;
    }
    return venues_;
  }

  std::vector<GroupToday> group_today;  // indexed like groups_
  SlotMask slots = 0;                   // slots the host has proposed in
  std::vector<PersonId> partners;       // the current attempt's partners

 private:
  const Person* host_ = nullptr;
  std::vector<std::pair<VenueId, int>> venues_;
  bool venues_ready_ = false;
};

ProposalGenerator::ProposalGenerator(const WorldState& world,
                                     const EncounterPlan& plan,
                                     const ScheduleConfig& schedule,
                                     uint64_t random_seed)
    : world_(world),
      plan_(plan),
      schedule_(schedule),
      random_seed_(random_seed) {
  groups_.resize(plan_.groups().size());
  std::vector<bool> used(groups_.size(), false);
  for (const EncounterType& type : plan_.types())
    if (type.group >= 0) used[type.group] = true;
  // The rows read only what stays fixed over a run, and the population is
  // fixed once loaded (a restore maps onto it by id), so each person's
  // match is worked out once, here.
  for (size_t g = 0; g < groups_.size(); ++g) {
    const PlannedGroup& planned = plan_.groups()[g];
    GroupRows& rows = groups_[g];
    if (!used[g] || planned.rows.empty()) continue;
    rows.row_by_person.reserve(world_.people.size());
    for (const Person& person : world_.people)
      rows.row_by_person.push_back(
          firstMatchingRow(person, world_, planned, kNoRow));
  }
}

// =============================================================================
// generate helpers
// =============================================================================

bool ProposalGenerator::tryEmitForOneSlot(const Person& person,
                                          const EncounterType& type,
                                          int slot_idx, SplitMix64& gen,
                                          HostDay& host_day,
                                          GeneratedDay& generated) const {
  // Rate gate: only a proposal_probability encounter rolls per slot. A
  // rate-bearing group's hit and the participation roll were resolved once
  // per day before the slot loop.
  if (type.rate_source == ProposalRateSource::Probability &&
      uniform01(gen) > type.proposal_probability)
    return false;

  const std::optional<VenueChoice> venue =
      selectVenue(person, type, host_day, gen);
  if (!venue) return false;

  // emitProposals sorts and shuffles its own copy of the partner list.
  const auto partners = world_.getNetworkPartners(person, type.network_idx);
  if (partners.empty()) return false;
  host_day.partners.assign(partners.begin(), partners.end());

  emitProposals(person, type, slot_idx, *venue, host_day.partners, gen,
                generated.proposals);

  host_day.slots |= SlotMask(1) << slot_idx;
  if (type.group >= 0) {
    host_day.group_today[type.group] = GroupToday::Spent;
    generated.group_counts[type.group].encounters_emitted++;
  }
  return true;
}

bool ProposalGenerator::isFrequencyGroupBudgetAvailable(
    const Person& person, size_t person_idx, int group, int current_day,
    HostDay& host_day, GroupCounts& group_counts) const {
  GroupToday& today = host_day.group_today[group];
  if (today == GroupToday::Unrolled) {
    const GroupRows& g = groups_[group];
    const PlannedGroup& planned = plan_.groups()[group];
    double daily_p = 0.0;
    if (!planned.rows.empty()) {
      const uint32_t row = g.row_by_person[person_idx];
      if (row != kNoRow) daily_p = planned.rows[row].daily_probability;
    }
    // Budget-only: nothing to roll; only the spent check below applies.
    bool hit = planned.budget_only;
    if (!planned.budget_only) {
      SplitMix64 fg_gen(
          mix_seed(random_seed_, person.id, current_day, planned.rng_key));
      hit = (daily_p > 0.0) && (uniform01(fg_gen) < daily_p);
    }
    today = hit ? GroupToday::Available : GroupToday::Miss;

    // Daily-summary accounting (per frequency group). Counted once
    // per (person, group, day), not per encounter type.
    EncounterDailyStats::GroupCounts& counts = group_counts[group];
    counts.persons_evaluated++;
    counts.sum_daily_p += daily_p;
    if (hit) counts.budget_hits++;
  }
  return today == GroupToday::Available;
}

bool ProposalGenerator::rollParticipationRate(const Person& person,
                                              const EncounterType& type,
                                              int current_day,
                                              int day_type_idx) const {
  const auto& rates =
      person.cached_schedule_type_->participation_by_day_type_id;
  const int act_idx = type.trigger_activity_indices.front();
  const double rate = rates[day_type_idx][act_idx];
  // Own name-keyed stream: independent of def order and of the
  // per-encounter stream the slot loop draws from.
  SplitMix64 participation_gen(mix_seed(random_seed_, person.id, current_day,
                                        type.participation_rng_key));
  return rate > 0.0 && uniform01(participation_gen) < rate;
}

int ProposalGenerator::sampleTypeBudget(const EncounterType& type,
                                        int num_valid_slots,
                                        SplitMix64& gen) const {
  int budget = sampleCount(type.daily_max_distribution, num_valid_slots, gen);
  return std::max(0, std::min(budget, num_valid_slots));
}

std::optional<ProposalGenerator::VenueChoice> ProposalGenerator::selectVenue(
    const Person& person, const EncounterType& type, HostDay& host_day,
    SplitMix64& gen) const {
  if (type.is_virtual) {
    // The reserved virtual range encodes the host, so collisions are
    // impossible by construction: a person hosts at most one encounter per
    // slot per type.
    return VenueChoice{makeVirtualVenueId(person.id), kUnknownVenueTypeId};
  }

  // Physical: host must have a linked venue of one of the allowed types.
  // No fallback: if a person has no venue of the required type, they
  // can't host this encounter.
  const auto& host_venues = host_day.venues(world_);

  // Candidates in (allowed type, activity, venue) order, as the draw expects.
  size_t candidates = 0;
  for (int vt : type.venue_type_ids) {
    for (const auto& [id, venue_type] : host_venues)
      candidates += (venue_type == vt);
  }
  if (candidates == 0) return std::nullopt;

  auto pick = bounded(gen, candidates);
  for (int vt : type.venue_type_ids) {
    for (const auto& [id, venue_type] : host_venues) {
      if (venue_type != vt) continue;
      if (pick == 0) return VenueChoice{id, vt};
      --pick;
    }
  }
  return std::nullopt;  // unreachable: pick < candidates
}

void ProposalGenerator::emitProposals(
    const Person& person, const EncounterType& type, int slot_idx,
    const VenueChoice& venue, std::vector<PersonId>& eligible_partners,
    SplitMix64& gen, std::vector<EncounterProposal>& out_proposals) const {
  int num_partners = static_cast<int>(eligible_partners.size());

  // Sample invite count from distribution, clamped to [1, num_partners]
  int to_invite = sampleCount(type.invite_distribution, num_partners, gen);
  to_invite = std::max(1, std::min(to_invite, num_partners));

  // Canonicalize partner order before shuffling. Network partner lists can
  // arrive in rank-dependent order; sorting by partner_id makes the shuffle
  // MPI-independent.
  std::sort(eligible_partners.begin(), eligible_partners.end());

  // Shuffle and pick
  shuffle_det(eligible_partners.begin(), eligible_partners.end(), gen);
  int invited = 0;

  for (PersonId partner_id : eligible_partners) {
    if (invited >= to_invite) break;

    EncounterProposal prop;
    prop.host_id = person.id;
    prop.invitee_id = partner_id;
    prop.venue_id = venue.id;
    prop.venue_type_id = venue.type_id;
    prop.slot = slot_idx;
    prop.encounter_type_id = type.type_id;

    out_proposals.push_back(prop);
    invited++;
  }
}

// =============================================================================
// A day's generation
// =============================================================================

ProposalGenerator::GeneratedDay ProposalGenerator::generate(
    int current_day, int day_type_idx) const {
  // Person by person, each person's encounter types in priority order. A
  // host's proposals depend only on its own state and on the (read-only)
  // world: every stream is keyed on the host, and the only state written is
  // the host's. So the decisions and draws are those of a type-by-type pass;
  // only the order of the proposals differs, and the answers do not depend on
  // it.
  GeneratedDay generated;
  generated.group_counts.resize(groups_.size());
  HostDay host_day(groups_.size());
  for (size_t person_idx = 0; person_idx < world_.people.size(); ++person_idx) {
    const Person& person = world_.people[person_idx];
    if (person.is_dead) continue;
    host_day.begin(person);
    for (const EncounterType& type : plan_.types()) {
      proposeForOnePersonOneEncounter(person, person_idx, type, current_day,
                                      day_type_idx, host_day, generated);
    }
  }
  return generated;
}

void ProposalGenerator::proposeForOnePersonOneEncounter(
    const Person& person, size_t person_idx, const EncounterType& type,
    int current_day, int day_type_idx, HostDay& host_day,
    GeneratedDay& generated) const {
  // Per-person deterministic RNG for MPI reproducibility
  SplitMix64 gen(
      mix_seed(random_seed_, person.id, current_day, type.rng_stream));

  // If this encounter is part of a frequency_group, resolve today's
  // per-person budget-hit once per (person, group). The roll uses a
  // group-specific RNG so it is independent of rng_stream (which varies
  // across the types sharing the group, and across runs where encounter
  // ordering may differ).
  if (type.group >= 0 && !isFrequencyGroupBudgetAvailable(
                             person, person_idx, type.group, current_day,
                             host_day, generated.group_counts)) {
    return;
  }

  // Valid slots: today's slots the host has not committed yet, in slot
  // order, whose activities include a trigger.
  // resolve has checked that no day has more than kMaxSlotsPerDay slots.
  const std::vector<TimeSlot>& slots = todaysSlots(person, day_type_idx);
  std::array<int, kMaxSlotsPerDay> valid_slots;
  int num_valid = 0;
  // A host still on a visit is away for the slots it covers.
  for (int s = visitSlotsLeft(person, plan_, schedule_);
       s < static_cast<int>(slots.size()); ++s) {
    if (host_day.slots & (SlotMask(1) << s)) continue;
    if (activitiesToPropose(slots[s]) & type.trigger_mask)
      valid_slots[num_valid++] = s;
  }
  if (num_valid == 0) return;

  if (type.rate_source == ProposalRateSource::Participation &&
      !rollParticipationRate(person, type, current_day, day_type_idx)) {
    return;
  }

  int type_budget = sampleTypeBudget(type, num_valid, gen);
  if (type_budget == 0) return;

  shuffle_det(valid_slots.begin(), valid_slots.begin() + num_valid, gen);

  int proposals_made = 0;
  for (int i = 0; i < num_valid; ++i) {
    if (proposals_made >= type_budget) break;
    if (tryEmitForOneSlot(person, type, valid_slots[i], gen, host_day,
                          generated)) {
      proposals_made++;
    }
  }
}

}  // namespace june
