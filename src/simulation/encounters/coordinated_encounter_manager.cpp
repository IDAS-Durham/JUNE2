#include "simulation/encounters/coordinated_encounter_manager.h"

#include <algorithm>
#include <array>
#include <iostream>
#include <numeric>
#include <random>
#include <utility>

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

// Everything generateProposals knows about the host it is on: written by
// one helper, read by the next, and reset in one place, begin. Built once
// per day and reused across hosts, so the buffers keep their capacity and
// no attempt allocates.
struct CoordinatedEncounterManager::HostDay {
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

CoordinatedEncounterManager::CoordinatedEncounterManager(
    const WorldState& world, const Config& config, int mpi_rank)
    : world_(world),
      random_seed_(config.simulation.random_seed),
      schedule_(config.schedule),
      mpi_rank_(mpi_rank),
      plan_(config.coordinated_encounters.plan()),
      answers_(world_, plan_, schedule_, random_seed_) {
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
  if (mpi_rank_ == 0) logEncounterConfig();
  resetDaily();
}

// =============================================================================
// generateProposals helpers
// =============================================================================

bool CoordinatedEncounterManager::tryEmitForOneSlot(
    const Person& person, const EncounterType& type, int slot_idx,
    SplitMix64& gen, HostDay& host_day,
    std::vector<EncounterProposal>& out_proposals) {
  // Rate gate: only a proposal_probability encounter rolls per slot. A
  // rate-bearing group's hit and the participation roll were resolved once
  // per day before the slot loop.
  if (type.rate_source == ProposalRateSource::Probability &&
      uniform01(gen) > type.proposal_probability)
    return false;

  const std::optional<VenueChoice> venue = selectVenue(person, type, host_day, gen);
  if (!venue) return false;

  // emitProposals sorts and shuffles its own copy of the partner list.
  const auto partners = world_.getNetworkPartners(person, type.network_idx);
  if (partners.empty()) return false;
  host_day.partners.assign(partners.begin(), partners.end());

  emitProposals(person, type, slot_idx, *venue, host_day.partners, gen,
                out_proposals);

  host_day.slots |= SlotMask(1) << slot_idx;
  if (type.group >= 0) {
    host_day.group_today[type.group] = GroupToday::Spent;
    stats_.countGroupEmit(type.group);
  }
  return true;
}

bool CoordinatedEncounterManager::isFrequencyGroupBudgetAvailable(
    const Person& person, size_t person_idx, int group, int current_day,
    HostDay& host_day) {
  GroupToday& today = host_day.group_today[group];
  if (today == GroupToday::Unrolled) {
    GroupRows& g = groups_[group];
    const PlannedGroup& planned = plan_.groups()[group];
    double daily_p = 0.0;
    if (!planned.rows.empty()) {
      const uint32_t row = g.row_by_person[person_idx];
      if (row != kNoRow) daily_p = planned.rows[row].daily_probability;
    }
    // Budget-only: nothing to roll; only the spent check below applies.
    bool hit = planned.budget_only;
    if (!planned.budget_only) {
      SplitMix64 fg_gen(mix_seed(random_seed_, person.id,
                                 current_day, planned.rng_key));
      hit = (daily_p > 0.0) && (uniform01(fg_gen) < daily_p);
    }
    today = hit ? GroupToday::Available : GroupToday::Miss;

    // Daily-summary accounting (per frequency group). Counted once
    // per (person, group, day), not per encounter type.
    stats_.countGroupRoll(group, daily_p, hit);
  }
  return today == GroupToday::Available;
}

bool CoordinatedEncounterManager::rollParticipationRate(
    const Person& person, const EncounterType& type, int current_day,
    int day_type_idx) const {
  const auto& rates =
      person.cached_schedule_type_->participation_by_day_type_id;
  const int act_idx = type.trigger_activity_indices.front();
  const double rate = rates[day_type_idx][act_idx];
  // Own name-keyed stream: independent of def order and of the
  // per-encounter stream the slot loop draws from.
  SplitMix64 participation_gen(mix_seed(random_seed_,
                                        person.id, current_day,
                                        type.participation_rng_key));
  return rate > 0.0 && uniform01(participation_gen) < rate;
}

void CoordinatedEncounterManager::logEncounterConfig() const {
  // One line per type, in priority order, at construction so a resumed run
  // prints it too.
  for (const EncounterType& type : plan_.types()) logEncounterConfig(type);
}

void CoordinatedEncounterManager::logEncounterConfig(
    const EncounterType& type) const {
  // One-line config dump. Shows the rate source and the resolved acceptance
  // value, so silent defaults (acceptance_probability omitted -> 1.0) are
  // visible in the log rather than invisible.
  // Names come from the registries the plan's indices point into.
  const PlannedGroup* group =
      type.group >= 0 ? &plan_.groups()[type.group] : nullptr;
  std::cout << "[CoordEnc] '" << type.name << "' rate=";
  switch (type.rate_source) {
    case ProposalRateSource::Participation:
      std::cout << "participation('"
                << world_.activity_names[type.trigger_activity_indices.front()]
                << "')";
      break;
    case ProposalRateSource::FrequencyGroup:
      std::cout << "frequency_group('" << group->name << "')";
      break;
    case ProposalRateSource::Probability:
      std::cout << "proposal_probability=" << type.proposal_probability;
      break;
  }
  if (group != nullptr && group->budget_only)
    std::cout << "  budget=frequency_group('" << group->name << "')";
  std::cout << "  accept=" << type.acceptance_probability
            << "  priority=" << type.priority << "  network='"
            << world_.network_names[type.network_idx] << "'";
  std::cout << std::endl;
}

int CoordinatedEncounterManager::sampleTypeBudget(const EncounterType& type,
                                                  int num_valid_slots,
                                                  SplitMix64& gen) const {
  int budget = sampleCount(type.daily_max_distribution, num_valid_slots, gen);
  return std::max(0, std::min(budget, num_valid_slots));
}

std::optional<CoordinatedEncounterManager::VenueChoice>
CoordinatedEncounterManager::selectVenue(const Person& person,
                                         const EncounterType& type,
                                         HostDay& host_day,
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

void CoordinatedEncounterManager::emitProposals(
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
// The day's steps, run in order by negotiateDay
// =============================================================================

void CoordinatedEncounterManager::generateProposals(
    int current_day, std::vector<EncounterProposal>& out_proposals,
    int day_type_idx) {
  // Person by person, each person's encounter types in priority order. A
  // host's proposals depend only on its own state and on the (read-only)
  // world: every stream is keyed on the host, and the only state written is
  // the host's. So the decisions and draws are those of a type-by-type pass;
  // only the order of out_proposals differs, and the answers do not depend on
  // it.
  HostDay host_day(groups_.size());
  for (size_t person_idx = 0; person_idx < world_.people.size(); ++person_idx) {
    const Person& person = world_.people[person_idx];
    if (person.is_dead) continue;
    host_day.begin(person);
    for (const EncounterType& type : plan_.types()) {
      proposeForOnePersonOneEncounter(person, person_idx, type, current_day,
                                      day_type_idx, host_day, out_proposals);
    }
    committed_slots_[person_idx] |= host_day.slots;
  }
}

void CoordinatedEncounterManager::proposeForOnePersonOneEncounter(
    const Person& person, size_t person_idx, const EncounterType& type,
    int current_day, int day_type_idx, HostDay& host_day,
    std::vector<EncounterProposal>& out_proposals) {
  // Per-person deterministic RNG for MPI reproducibility
  SplitMix64 gen(mix_seed(random_seed_, person.id,
                          current_day, type.rng_stream));

  // If this encounter is part of a frequency_group, resolve today's
  // per-person budget-hit once per (person, group). The roll uses a
  // group-specific RNG so it is independent of rng_stream (which varies
  // across the types sharing the group, and across runs where encounter
  // ordering may differ).
  if (type.group >= 0 && !isFrequencyGroupBudgetAvailable(
                             person, person_idx, type.group, current_day,
                             host_day)) {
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
                          out_proposals)) {
      proposals_made++;
    }
  }
}

void CoordinatedEncounterManager::finalizeEncounters(
    const std::vector<EncounterReply>& replies,
    std::vector<CoordinatedEncounter>& out_finalized) {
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
        plan_.find(first.encounter_type_id)->min_attendees)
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
      if (const Person* h = world_.getPerson(final_ev.host_id)) {
        for (const auto& meta : world_.getActivityMetas(*h)) {
          for (const auto& vs : world_.getActivityVenues(meta)) {
            if (vs.first == final_ev.venue_id) {
              final_ev.host_subset_index = vs.second;
              break;
            }
          }
          if (final_ev.host_subset_index >= 0) break;
        }
      }
    }

    out_finalized.push_back(std::move(final_ev));
  }
}

CoordinatedEncounterManager::NegotiatedDay
CoordinatedEncounterManager::negotiateDay(int current_day, int day_type_idx,
                                          EncounterExchange& exchange) {
  resetDaily();

  std::vector<EncounterProposal> local_proposals;
  generateProposals(current_day, local_proposals, day_type_idx);
  stats_.countProposals(local_proposals);

  // The local proposals stay: the answers need them too.
  const std::vector<EncounterProposal> proposals_here =
      exchange.proposals(local_proposals);
  std::vector<EncounterReply> local_replies = answers_.answer(
      proposals_here, local_proposals, committed_slots_, day_type_idx);

  const std::vector<EncounterReply> replies_here =
      exchange.replies(std::move(local_replies));
  stats_.countReplies(replies_here);

  NegotiatedDay negotiated;
  finalizeEncounters(replies_here, negotiated.hosted);
  stats_.countFinalized(negotiated.hosted);
  negotiated.remote = exchange.remoteFinalised(negotiated.hosted);
  return negotiated;
}

void CoordinatedEncounterManager::printDailyEncounterSummary(
    int day, EncounterExchange& exchange) const {
  stats_.reduceAndPrint(day, plan_, mpi_rank_ == 0, std::cout, exchange);
}

void CoordinatedEncounterManager::resetDaily() {
  // Same sizes every day, so these refill in place.
  stats_.reset(groups_.size());
  committed_slots_.assign(world_.people.size(), 0);
}

}  // namespace june
