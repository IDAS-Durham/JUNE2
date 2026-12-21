#include "simulation/encounters/coordinated_encounter_manager.h"

#include <algorithm>
#include <array>
#include <iostream>
#include <numeric>
#include <random>
#include <unordered_set>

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

// Sorts proposals by (invitee, slot, clash order) so that an invitee weighs
// one slot's proposals in the same order whichever rank generated them.
// Required for MPI-determinism of the committed_slots_ decisions.
std::vector<EncounterProposal> buildSortedProposals(
    const std::vector<EncounterProposal>& in_proposals, uint64_t random_seed) {
  std::vector<EncounterProposal> sorted(in_proposals.begin(),
                                        in_proposals.end());
  const EncounterClashOrder clash_order{random_seed};
  std::sort(sorted.begin(), sorted.end(),
            [&](const EncounterProposal& a, const EncounterProposal& b) {
              if (a.invitee_id != b.invitee_id)
                return a.invitee_id < b.invitee_id;
              if (a.slot != b.slot) return a.slot < b.slot;
              return clash_order(encounterKey(a), encounterKey(b));
            });
  return sorted;
}

// Slots first .. first+count-1 as a 64-bit slot mask, clipped to 0..63.
uint64_t slotRange(int first, int count) {
  const int begin = std::max(first, 0);
  const int end = std::min(first + count, 64);
  if (begin >= end) return 0;
  const uint64_t upto_end = end == 64 ? ~uint64_t{0} : (uint64_t{1} << end) - 1;
  return upto_end & ~((uint64_t{1} << begin) - 1);
}

// The person's slots on today's day type. Resolve has proved this exists:
// every non-temporary schedule has every day type of the reference schedule,
// with the same slot count (config_checks), cached_schedule_type_ never
// points at a temporary schedule, and day_type_idx comes from
// getDayTypeIndex. No code rechecks that (docs/adr/0015).
const std::vector<TimeSlot>& todaysSlots(const Person& person,
                                         int day_type_idx) {
  return *person.cached_schedule_type_->slots_by_day_type_idx[day_type_idx];
}

// Activities a host may propose an encounter on in the slot: its ordinary
// ones and its Coordinated-only Activities.
ActivityMask activitiesToPropose(const TimeSlot& slot) {
  return slot.allowed_activity_mask | slot.coordinated_only_activity_mask;
}

// Activities an invitee may accept an encounter on in the slot: whatever a
// host could propose on, and the invitee-only ones besides.
ActivityMask activitiesToAccept(const TimeSlot& slot) {
  return activitiesToPropose(slot) |
         slot.coordinated_invitee_only_activity_mask;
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

// A proposal (host=A, invitee=B, slot=S, type=T) is mutual iff the reverse
// (B->A, S, T) is also in the set. Holds incoming and local-host proposals
// alike, so the check works across MPI ranks. Only virtual encounters ever
// ask it (the bypass is for them alone), and a proposal's reverse has the
// same type, so only proposals of a virtual type go in.
struct CoordinatedEncounterManager::ProposalSet {
  struct Key {
    PersonId host;
    PersonId invitee;
    int slot;
    uint8_t encounter_type_id;

    bool operator==(const Key& o) const {
      return host == o.host && invitee == o.invitee && slot == o.slot &&
             encounter_type_id == o.encounter_type_id;
    }
  };
  struct KeyHash {
    size_t operator()(const Key& k) const {
      size_t h = std::hash<int>{}(k.host);
      h ^= std::hash<int>{}(k.invitee) + 0x9e3779b9 + (h << 6) + (h >> 2);
      h ^= std::hash<int>{}(k.slot) + 0x9e3779b9 + (h << 6) + (h >> 2);
      h ^= std::hash<uint8_t>{}(k.encounter_type_id) + 0x9e3779b9 + (h << 6) +
           (h >> 2);
      return h;
    }
  };

  template <typename IsVirtual>
  ProposalSet(const std::vector<EncounterProposal>& incoming,
              const std::vector<EncounterProposal>& host_proposals,
              IsVirtual is_virtual) {
    for (const auto* list : {&incoming, &host_proposals}) {
      for (const auto& p : *list) {
        if (is_virtual(p.encounter_type_id))
          keys.insert({p.host_id, p.invitee_id, p.slot, p.encounter_type_id});
      }
    }
  }

  bool hasMutual(const EncounterProposal& prop) const {
    return keys.count({prop.invitee_id, prop.host_id, prop.slot,
                       prop.encounter_type_id}) > 0;
  }

  std::unordered_set<Key, KeyHash> keys;
};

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
      plan_(config.coordinated_encounters.plan()) {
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

int CoordinatedEncounterManager::visitSlotsLeft(const Person& person) const {
  if (!encounters::onVisit(plan_, person)) return 0;
  const ScheduleHop& hop = person.schedule_hop;
  return hop.slotsLeft(schedule_.tripLength(hop.hopped_schedule_id));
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
  // only the order of out_proposals differs, and processProposals sorts it.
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
  for (int s = visitSlotsLeft(person); s < static_cast<int>(slots.size());
       ++s) {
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

void CoordinatedEncounterManager::processProposals(
    const std::vector<EncounterProposal>& in_proposals,
    const std::vector<EncounterProposal>& host_proposals,
    std::vector<EncounterReply>& out_replies, int day_type_idx) {
  std::vector<EncounterProposal> sorted_proposals =
      buildSortedProposals(in_proposals, random_seed_);
  const ProposalSet proposal_set(
      sorted_proposals, host_proposals,
      [this](uint8_t type_id) { return plan_.find(type_id)->is_virtual; });

  out_replies.reserve(out_replies.size() + sorted_proposals.size());
  for (const auto& prop : sorted_proposals) {
    out_replies.push_back(
        replyForOneProposal(prop, day_type_idx, proposal_set));
  }
}

EncounterReply CoordinatedEncounterManager::replyForOneProposal(
    const EncounterProposal& prop, int day_type_idx,
    const ProposalSet& proposal_set) {
  EncounterReply reply;
  reply.host_id = prop.host_id;
  reply.invitee_id = prop.invitee_id;
  reply.venue_id = prop.venue_id;
  reply.venue_type_id = prop.venue_type_id;
  reply.slot = prop.slot;
  reply.encounter_type_id = prop.encounter_type_id;

  auto it = world_.person_index.find(prop.invitee_id);
  if (it == world_.person_index.end()) {
    reply.status = ReplyStatus::REJECTED_NOT_FOUND;
    return reply;
  }
  const size_t invitee_idx = it->second;
  const Person& invitee = world_.people[invitee_idx];
  if (invitee.is_dead) {
    reply.status = ReplyStatus::REJECTED_DEAD;
    return reply;
  }

  // The type that made the proposal, by its id. Several types may share a
  // venue type, so the venue type cannot identify one. Needed for the
  // mutual-proposal bypass decision below.
  const EncounterType& matched = *plan_.find(prop.encounter_type_id);

  // A visit takes the invitee away for its whole length, so it cannot overlap
  // anything else they have agreed to host or attend. An invitee on some other
  // hop only gets this slot, but that hop may be over by then, so it is blocked
  // the same way. A committed slot rejects, unless the mutual-proposal bypass
  // applies: mutual proposals on 1:1 virtual encounters bypass commitment to
  // avoid the deadlock where both partners commit the slot as hosts and then
  // reject each other as invitees.
  const int slots_taken =
      matched.visit_hop ? matched.visit_hop->trip_length : 1;
  const SlotMask taken = slotRange(prop.slot, slots_taken);
  const bool committed = (committed_slots_[invitee_idx] & taken) != 0;
  if (prop.slot < visitSlotsLeft(invitee) ||
      (committed && !(matched.is_virtual && proposal_set.hasMutual(prop)))) {
    reply.status = ReplyStatus::REJECTED_ALREADY_COMMITTED;
    return reply;
  }

  const TimeSlot& slot = todaysSlots(invitee, day_type_idx)[prop.slot];
  if ((activitiesToAccept(slot) & matched.trigger_mask) == 0) {
    reply.status = ReplyStatus::REJECTED_SCHEDULE_CONFLICT;
    return reply;
  }

  // Per-invitee deterministic RNG (no mpi_rank): each invitee of one
  // encounter gets an independent draw.
  SplitMix64 gen(mix_seed(random_seed_, encounterKey(prop),
                          prop.invitee_id, 0xACCE97ULL));
  if (uniform01(gen) > matched.acceptance_probability) {
    reply.status = ReplyStatus::REJECTED_DECLINED;
  } else {
    reply.status = ReplyStatus::ACCEPTED;
    committed_slots_[invitee_idx] |= taken;
  }
  return reply;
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

    attendees.assign(1, first.host_id);
    for (size_t k = begin; k < end; ++k) {
      const EncounterReply& r = replies[order[k]];
      if (r.status == ReplyStatus::ACCEPTED) attendees.push_back(r.invitee_id);
    }
    begin = end;
    std::sort(attendees.begin(), attendees.end());
    attendees.erase(std::unique(attendees.begin(), attendees.end()),
                    attendees.end());
    if (attendees.size() < 2) continue;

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

  // The local proposals stay, for the mutual-proposal check.
  const std::vector<EncounterProposal> proposals_here =
      exchange.proposals(local_proposals);
  std::vector<EncounterReply> local_replies;
  processProposals(proposals_here, local_proposals, local_replies,
                   day_type_idx);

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
