#include "activity/coordinated_encounter_manager.h"

#include <algorithm>
#include <array>
#include <iostream>
#include <numeric>
#include <random>
#include <stdexcept>
#include <tuple>
#include <unordered_set>

#include "loaders/config_loader.h"
#include "utils/filtering.h"

#ifdef USE_MPI
#include <mpi.h>
#endif

namespace june {

namespace {

// Draws an integer count from a Distribution. For BINOMIAL the
// number-of-trials is taken from `n_for_binomial` (the per-call upper bound).
// Returns `default_val` when the distribution type is unset/unrecognised.
template <typename Dist>
int sampleCountFromDistribution(const Dist& dist, int n_for_binomial,
                                int default_val, SplitMix64& gen) {
  if (dist.type == DistributionType::POISSON) return poisson(gen, dist.mean);
  if (dist.type == DistributionType::BINOMIAL)
    return binomial(gen, n_for_binomial, dist.p);
  if (dist.type == DistributionType::FIXED) {
    return dist.count;
  }
  return default_val;
}

using ProposalKey = CoordinatedEncounterManager::ProposalKey;
using ProposalSet = CoordinatedEncounterManager::ProposalSet;

// Sorts proposals by (invitee, slot, encounter_id, host) so that the same
// invitee processes proposals for the same slot in the same order regardless
// of which rank generated them. Required for MPI-determinism of the
// committed_slots_ decisions.
std::vector<EncounterProposal> buildSortedProposals(
    const std::vector<EncounterProposal>& in_proposals) {
  std::vector<EncounterProposal> sorted(in_proposals.begin(),
                                        in_proposals.end());
  std::sort(sorted.begin(), sorted.end(),
            [](const EncounterProposal& a, const EncounterProposal& b) {
              if (a.invitee_id != b.invitee_id)
                return a.invitee_id < b.invitee_id;
              if (a.slot != b.slot) return a.slot < b.slot;
              if (a.encounter_id != b.encounter_id)
                return a.encounter_id < b.encounter_id;
              return a.host_id < b.host_id;
            });
  return sorted;
}

// Builds the (host, invitee, slot, encounter_type) lookup set from BOTH
// incoming and local-host proposals, so the mutual-proposal check works
// across MPI ranks. Only virtual encounters ever ask it (the bypass is for
// them alone), and a proposal's reverse has the same type, so only proposals
// of a virtual type go in.
template <typename IsVirtual>
ProposalSet buildProposalKeySet(
    const std::vector<EncounterProposal>& incoming,
    const std::vector<EncounterProposal>& host_proposals,
    IsVirtual is_virtual) {
  ProposalSet s;
  for (const auto* list : {&incoming, &host_proposals}) {
    for (const auto& p : *list) {
      if (is_virtual(p.encounter_type_id))
        s.insert({p.host_id, p.invitee_id, p.slot, p.encounter_type_id});
    }
  }
  return s;
}

bool hasMutualProposal(const ProposalSet& s, const EncounterProposal& prop) {
  return s.count({prop.invitee_id, prop.host_id, prop.slot,
                  prop.encounter_type_id}) > 0;
}

// Slots first .. first+count-1 as a 64-bit slot mask, clipped to 0..63.
uint64_t slotRange(int first, int count) {
  const int begin = std::max(first, 0);
  const int end = std::min(first + count, 64);
  if (begin >= end) return 0;
  const uint64_t upto_end = end == 64 ? ~uint64_t{0} : (uint64_t{1} << end) - 1;
  return upto_end & ~((uint64_t{1} << begin) - 1);
}

// Evaluate a person against a frequency group's rows (first-match wins).
// Returns the row's position, or `no_row` if none matches (person not
// eligible for this group).
uint16_t firstMatchingRow(const Person& person, const WorldState& world,
                          const FrequencyGroup& fg, uint16_t no_row) {
  for (size_t r = 0; r < fg.rows.size(); ++r) {
    if (filtering::matchesCriteria(person, &world, fg.rows[r].criteria))
      return static_cast<uint16_t>(r);
  }
  return no_row;
}

}  // namespace

size_t CoordinatedEncounterManager::ProposalKeyHash::operator()(
    const ProposalKey& k) const {
  size_t h = std::hash<int>{}(k.host);
  h ^= std::hash<int>{}(k.invitee) + 0x9e3779b9 + (h << 6) + (h >> 2);
  h ^= std::hash<int>{}(k.slot) + 0x9e3779b9 + (h << 6) + (h >> 2);
  h ^= std::hash<uint8_t>{}(k.encounter_type_id) + 0x9e3779b9 + (h << 6) +
       (h >> 2);
  return h;
}

CoordinatedEncounterManager::CoordinatedEncounterManager(
    const WorldState& world, const Config& config, int mpi_rank)
    : world_(world), config_(config), mpi_rank_(mpi_rank) {
  compilePlan();
  resetDaily();
}

// =============================================================================
// The compiled plan
// =============================================================================

int CoordinatedEncounterManager::groupIndex(const std::string& name) const {
  auto it = std::lower_bound(group_names_.begin(), group_names_.end(), name);
  if (it == group_names_.end() || *it != name) return -1;
  return static_cast<int>(it - group_names_.begin());
}

void CoordinatedEncounterManager::compilePlan() {
  const auto& ce = config_.coordinated_encounters;

  for (const auto& [name, _] : ce.frequency_groups)
    group_names_.push_back(name);
  std::sort(group_names_.begin(), group_names_.end());
  groups_.resize(group_names_.size());
  for (size_t g = 0; g < groups_.size(); ++g) {
    const FrequencyGroup& group = ce.frequency_groups.at(group_names_[g]);
    if (group.rows.size() >= kNoRow)
      throw std::runtime_error(
          "coordinated encounters: frequency_group '" + group_names_[g] +
          "' has " + std::to_string(group.rows.size()) + " rows; at most " +
          std::to_string(kNoRow - 1) + " are supported");
    groups_[g].group = &group;
    groups_[g].budget_only = group.budget_only;
    groups_[g].rng_key = hash_name(group_names_[g]);
  }
  group_today_.assign(groups_.size(), GroupToday::Unrolled);

  // The first enabled def with a type id judges that type's proposals.
  for (const auto& def : ce.encounters) {
    if (def.enabled && def_by_type_id_[def.cached_encounter_type_id] == nullptr)
      def_by_type_id_[def.cached_encounter_type_id] = &def;
  }

  // Defs are already sorted by priority (done in config_loader).
  uint64_t rng_stream = 0;
  for (const auto& def : ce.encounters) {
    if (!def.enabled) continue;
    int group = -1;
    if (def.frequency_group.has_value()) {
      group = groupIndex(*def.frequency_group);
      if (group < 0)
        throw std::runtime_error(
            "coordinated encounter '" + def.name + "' names frequency_group '" +
            *def.frequency_group +
            "', which is not declared in frequency_groups");
    }
    // Unresolved (negative) network_idx means the encounter is effectively
    // disabled: it proposes nothing and takes no stream number.
    if (def.cached_network_idx < 0) continue;

    CompiledEncounter enc;
    enc.def = &def;
    enc.rng_stream = rng_stream++;
    enc.group = group;
    enc.rolls_per_slot = !def.rate_from_participation &&
                         (group < 0 || groups_[group].budget_only);
    if (!def.is_virtual) {
      for (const auto& venue_type_name : def.allowed_venues) {
        auto vt_it = std::find(world_.venue_type_names.begin(),
                               world_.venue_type_names.end(), venue_type_name);
        if (vt_it == world_.venue_type_names.end()) continue;
        enc.venue_type_ids.push_back(
            static_cast<int>(vt_it - world_.venue_type_names.begin()));
      }
    }
    if (enc.group >= 0) groups_[enc.group].used = true;
    plan_.push_back(std::move(enc));
  }

  // A host's slots for the day are tracked in one SlotMask. Check every
  // schedule's days here, at startup, so every rank refuses the config
  // together; a throw in the middle of a day would leave the other ranks
  // waiting in the proposal exchange.
  if (plan_.empty()) return;
  for (const auto& sched : config_.schedule.schedule_types) {
    for (const auto& [day_type, slots] : sched.slots_by_day_type) {
      if (slots.size() > static_cast<size_t>(kMaxSlotsPerDay))
        throw std::runtime_error(
            "coordinated encounters: schedule '" + sched.name + "' has " +
            std::to_string(slots.size()) + " slots on day type '" + day_type +
            "'; at most " + std::to_string(kMaxSlotsPerDay) + " are supported");
    }
  }
}

void CoordinatedEncounterManager::prepareGroupRows() {
  for (auto& g : groups_) {
    if (!g.used || g.group->rows.empty()) continue;
    if (g.row_by_person.size() != world_.people.size())
      g.row_by_person.assign(world_.people.size(), kUnmatched);
  }
}

// =============================================================================
// generateProposals helpers
// =============================================================================

bool CoordinatedEncounterManager::tryEmitForOneSlot(
    const Person& person, const CompiledEncounter& enc, int slot_idx,
    SplitMix64& gen, SlotMask& host_slots,
    std::vector<EncounterProposal>& out_proposals) {
  const CoordinatedEncounterDef& enc_def = *enc.def;
  // Rate gate: only a proposal_probability encounter rolls per slot. A
  // rate-bearing group's hit and the participation roll were resolved once
  // per day before the slot loop.
  if (enc.rolls_per_slot) {
    if (uniform01(gen) > enc_def.proposal_probability) return false;
  }

  const std::optional<VenueChoice> venue = selectVenue(person, enc, gen);
  if (!venue) return false;

  // emitProposals sorts and shuffles its own copy of the partner list.
  const auto partners =
      world_.getNetworkPartners(person, enc_def.cached_network_idx);
  if (partners.empty()) return false;
  partners_.assign(partners.begin(), partners.end());

  emitProposals(person, enc_def, slot_idx, *venue, gen, out_proposals);

  host_slots |= SlotMask(1) << slot_idx;
  if (enc.group >= 0) {
    group_today_[enc.group] = GroupToday::Spent;
    stats_.countGroupEmit(enc.group);
  }
  return true;
}

bool CoordinatedEncounterManager::isFrequencyGroupBudgetAvailable(
    const Person& person, size_t person_idx, int group, int current_day) {
  GroupToday& today = group_today_[group];
  if (today == GroupToday::Unrolled) {
    CompiledGroup& g = groups_[group];
    double daily_p = 0.0;
    if (!g.group->rows.empty()) {
      uint16_t& row = g.row_by_person[person_idx];
      if (row == kUnmatched)
        row = firstMatchingRow(person, world_, *g.group, kNoRow);
      if (row != kNoRow) daily_p = g.group->rows[row].daily_probability;
    }
    // Budget-only: nothing to roll; only the spent check below applies.
    bool hit = g.budget_only;
    if (!g.budget_only) {
      SplitMix64 fg_gen(mix_seed(config_.simulation.random_seed, person.id,
                                 current_day, g.rng_key));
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
  if (!visit_hops_.onVisit(person)) return 0;
  const auto& trip = config_.schedule.schedule_types[static_cast<size_t>(
      person.schedule_hop.hopped_schedule_id)];
  return static_cast<int>(trip.flat_slots.size()) -
         person.schedule_hop.temp_slot_progress;
}

bool CoordinatedEncounterManager::rollParticipationRate(
    const Person& person, const CoordinatedEncounterDef& enc_def,
    int current_day, int day_type_idx) const {
  // Valid slots were found, so the schedule and its day type exist.
  const auto& rates =
      person.cached_schedule_type_->participation_by_day_type_id;
  double rate = 0.0;
  if (day_type_idx >= 0 && day_type_idx < static_cast<int>(rates.size())) {
    const auto& by_activity = rates[day_type_idx];
    const int act_idx = enc_def.cached_trigger_activity_idx;
    if (act_idx >= 0 && act_idx < static_cast<int>(by_activity.size()))
      rate = by_activity[act_idx];
  }
  // Own name-keyed stream: independent of def order and of the
  // per-encounter stream the slot loop draws from.
  SplitMix64 participation_gen(mix_seed(config_.simulation.random_seed,
                                        person.id, current_day,
                                        enc_def.cached_participation_rng_key));
  return rate > 0.0 && uniform01(participation_gen) < rate;
}

void CoordinatedEncounterManager::logEncounterConfig(
    const CoordinatedEncounterDef& enc_def) const {
  // One-line config dump (rank 0, day 0). Shows the rate source and the
  // resolved acceptance value, so silent defaults (acceptance_probability
  // omitted -> 1.0) are visible in the log rather than invisible.
  const int group = enc_def.frequency_group.has_value()
                        ? groupIndex(*enc_def.frequency_group)
                        : -1;
  const bool budget_only = group >= 0 && groups_[group].budget_only;
  std::cout << "[CoordEnc] '" << enc_def.name << "' rate=";
  if (enc_def.rate_from_participation) {
    std::cout << "participation('" << enc_def.trigger_slots.front() << "')";
  } else if (enc_def.frequency_group.has_value() && !budget_only) {
    std::cout << "frequency_group('" << *enc_def.frequency_group << "')";
  } else {
    std::cout << "proposal_probability=" << enc_def.proposal_probability;
  }
  if (budget_only) {
    std::cout << "  budget=frequency_group('" << *enc_def.frequency_group
              << "')";
  }
  std::cout << "  accept=" << enc_def.acceptance_probability
            << "  priority=" << enc_def.priority << "  network='"
            << enc_def.network << "'";
  std::cout << std::endl;
}

int CoordinatedEncounterManager::sampleTypeBudget(
    const CoordinatedEncounterDef& enc_def, int num_valid_slots,
    SplitMix64& gen) const {
  int budget = sampleCountFromDistribution(enc_def.daily_max_distribution,
                                           num_valid_slots, 1, gen);
  return std::max(0, std::min(budget, num_valid_slots));
}

std::optional<CoordinatedEncounterManager::VenueChoice>
CoordinatedEncounterManager::selectVenue(const Person& person,
                                         const CompiledEncounter& enc,
                                         SplitMix64& gen) {
  const CoordinatedEncounterDef& enc_def = *enc.def;
  if (enc_def.is_virtual) {
    // The reserved virtual range encodes the host, so collisions are
    // impossible by construction: a person hosts at most one encounter per
    // slot per type.
    return VenueChoice{makeVirtualVenueId(person.id),
                       enc_def.cached_virtual_venue_type_id};
  }

  // Physical: host must have a linked venue of one of the allowed types.
  // Use getVenueTypeId() (global map) instead of getVenue() (local only)
  // to resolve venue types for cross-rank venues in MPI mode.
  // No fallback: if a person has no venue of the required type, they
  // can't host this encounter. The host's linked venues are typed once per
  // host per day and reused by every slot and encounter type.
  if (!host_venues_ready_) {
    host_venues_.clear();
    for (const auto& meta : world_.getActivityMetas(person)) {
      for (const auto& v : world_.getActivityVenues(meta))
        host_venues_.push_back({v.first, world_.getVenueTypeId(v.first)});
    }
    host_venues_ready_ = true;
  }

  // Candidates in (allowed type, activity, venue) order, as the draw expects.
  size_t candidates = 0;
  for (int vt : enc.venue_type_ids) {
    for (const auto& [id, type] : host_venues_) candidates += (type == vt);
  }
  if (candidates == 0) return std::nullopt;

  auto pick = bounded(gen, candidates);
  for (int vt : enc.venue_type_ids) {
    for (const auto& [id, type] : host_venues_) {
      if (type != vt) continue;
      if (pick == 0) return VenueChoice{id, vt};
      --pick;
    }
  }
  return std::nullopt;  // unreachable: pick < candidates
}

void CoordinatedEncounterManager::emitProposals(
    const Person& person, const CoordinatedEncounterDef& enc_def, int slot_idx,
    const VenueChoice& venue, SplitMix64& gen,
    std::vector<EncounterProposal>& out_proposals) {
  // The proposal is the single manufacture point for the venue type every
  // downstream participant reads: the reply copies it, and so does the
  // finalised encounter. An unresolvable type here would travel on to the
  // people placed by that encounter, so refuse it where the defect is. A venue
  // type sitting at registry index 255 aliases kUnknownVenueTypeId, so this is
  // reachable, not defensive. Checked once per encounter — the venue does not
  // vary across the invitees.
  if (!occupiesNoVenue(venue.id) && venue.type_id == kUnknownVenueTypeId)
    throw std::runtime_error("coordinated encounters: physical venue " +
                             std::to_string(venue.id) + " for encounter '" +
                             enc_def.name + "' has an unresolvable venue type");

  std::vector<PersonId>& eligible_partners = partners_;
  int num_partners = static_cast<int>(eligible_partners.size());

  // Sample invite count from distribution, clamped to [1, num_partners]
  int to_invite = sampleCountFromDistribution(enc_def.invite_distribution,
                                              num_partners, 1, gen);
  to_invite = std::max(1, std::min(to_invite, num_partners));

  // Canonicalize partner order before shuffling. Network partner lists can
  // arrive in rank-dependent order; sorting by partner_id makes the shuffle
  // MPI-independent.
  std::sort(eligible_partners.begin(), eligible_partners.end());

  // Shuffle and pick
  shuffle_det(eligible_partners.begin(), eligible_partners.end(), gen);
  int invited = 0;

  // One host, one slot and one encounter type make one meeting, so every
  // invitee carries the same id and finalizing gathers them into one group.
  const int encounter_id = static_cast<int>(
      mix_seed(config_.simulation.random_seed, person.id,
               static_cast<uint64_t>(slot_idx),
               static_cast<uint64_t>(enc_def.cached_encounter_type_id)) &
      0x7FFFFFFF);

  for (PersonId partner_id : eligible_partners) {
    if (invited >= to_invite) break;

    EncounterProposal prop;
    prop.encounter_id = encounter_id;
    prop.host_id = person.id;
    prop.host_rank = mpi_rank_;
    prop.invitee_id = partner_id;
    prop.venue_id = venue.id;
    prop.venue_owner_rank = mpi_rank_;
    prop.venue_type_id = venue.type_id;
    prop.slot = slot_idx;
    prop.encounter_type_id = enc_def.cached_encounter_type_id;

    out_proposals.push_back(prop);
    invited++;
  }
}

// =============================================================================
// processProposals helpers
// =============================================================================

bool CoordinatedEncounterManager::isScheduleCompatible(
    const Person& invitee, int slot, const CoordinatedEncounterDef& def,
    int day_type_idx) const {
  if (invitee.cached_schedule_type_ == nullptr) {
    return true;  // No schedule cached → assume free as fallback
  }

  const auto* sched = invitee.cached_schedule_type_;
  if (day_type_idx < 0 ||
      day_type_idx >= static_cast<int>(sched->slots_by_day_type_idx.size()) ||
      sched->slots_by_day_type_idx[day_type_idx] == nullptr) {
    return false;
  }
  const auto& schedule_slots = *sched->slots_by_day_type_idx[day_type_idx];

  if (slot < 0 || slot >= static_cast<int>(schedule_slots.size())) {
    return false;
  }

  // Use pre-cached masks (no string comparisons)
  // OR in coordinated_only_activity_mask so encounters can trigger on
  // activities that are only available via coordinated encounters, and the
  // invitee-only mask, which counts here and not when proposing.
  const TimeSlot& invitee_slot = schedule_slots[slot];
  ActivityMask slot_mask = invitee_slot.allowed_activity_mask |
                           invitee_slot.coordinated_only_activity_mask |
                           invitee_slot.coordinated_invitee_only_activity_mask;
  ActivityMask trigger_mask = def.trigger_mask;
  return (slot_mask & trigger_mask) != 0;
}

// =============================================================================
// Main public methods (now thin orchestrators)
// =============================================================================

void CoordinatedEncounterManager::generateProposals(
    int current_day, std::vector<EncounterProposal>& out_proposals,
    int day_type_idx) {
  if (!config_.coordinated_encounters.enabled) return;
  if (current_day == 0 && mpi_rank_ == 0) {
    for (const auto& enc_def : config_.coordinated_encounters.encounters)
      if (enc_def.enabled) logEncounterConfig(enc_def);
  }
  if (plan_.empty()) return;
  prepareGroupRows();

  // Person by person, each person's encounter types in priority order. A
  // host's proposals depend only on its own state and on the (read-only)
  // world: every stream is keyed on the host, and the only state written is
  // the host's. So the decisions and draws are those of a type-by-type pass;
  // only the order of out_proposals differs, and processProposals sorts it.
  for (size_t person_idx = 0; person_idx < world_.people.size(); ++person_idx) {
    const Person& person = world_.people[person_idx];
    if (person.is_dead) continue;
    std::fill(group_today_.begin(), group_today_.end(), GroupToday::Unrolled);
    host_venues_ready_ = false;
    SlotMask host_slots = 0;
    for (const auto& enc : plan_) {
      proposeForOnePersonOneEncounter(person, person_idx, enc, current_day,
                                      day_type_idx, host_slots, out_proposals);
    }
    committed_slots_[person_idx] |= host_slots;
  }
}

void CoordinatedEncounterManager::proposeForOnePersonOneEncounter(
    const Person& person, size_t person_idx, const CompiledEncounter& enc,
    int current_day, int day_type_idx, SlotMask& host_slots,
    std::vector<EncounterProposal>& out_proposals) {
  const CoordinatedEncounterDef& enc_def = *enc.def;

  // Per-person deterministic RNG for MPI reproducibility
  SplitMix64 gen(mix_seed(config_.simulation.random_seed, person.id,
                          current_day, enc.rng_stream));

  // If this encounter is part of a frequency_group, resolve today's
  // per-person budget-hit once per (person, group). The roll uses a
  // group-specific RNG so it is independent of rng_stream (which varies
  // across the types sharing the group, and across runs where encounter
  // ordering may differ).
  if (enc.group >= 0 && !isFrequencyGroupBudgetAvailable(
                            person, person_idx, enc.group, current_day)) {
    return;
  }

  // Valid slots: today's slots the host has not committed yet, in slot
  // order, whose activities include a trigger.
  const auto* sched = person.cached_schedule_type_;
  if (sched == nullptr || day_type_idx < 0 ||
      day_type_idx >= static_cast<int>(sched->slots_by_day_type_idx.size()) ||
      sched->slots_by_day_type_idx[day_type_idx] == nullptr)
    return;
  // compilePlan has checked that no day has more than kMaxSlotsPerDay slots.
  const auto& slots = *sched->slots_by_day_type_idx[day_type_idx];
  std::array<int, kMaxSlotsPerDay> valid_slots;
  int num_valid = 0;
  // A host still on a visit is away for the slots it covers.
  for (int s = visitSlotsLeft(person); s < static_cast<int>(slots.size());
       ++s) {
    if (host_slots & (SlotMask(1) << s)) continue;
    const ActivityMask slot_mask = slots[s].allowed_activity_mask |
                                   slots[s].coordinated_only_activity_mask;
    if (slot_mask & enc_def.trigger_mask) valid_slots[num_valid++] = s;
  }
  if (num_valid == 0) return;

  if (enc_def.rate_from_participation &&
      !rollParticipationRate(person, enc_def, current_day, day_type_idx)) {
    return;
  }

  int type_budget = sampleTypeBudget(enc_def, num_valid, gen);
  if (type_budget == 0) return;

  shuffle_det(valid_slots.begin(), valid_slots.begin() + num_valid, gen);

  int proposals_made = 0;
  for (int i = 0; i < num_valid; ++i) {
    if (proposals_made >= type_budget) break;
    if (tryEmitForOneSlot(person, enc, valid_slots[i], gen, host_slots,
                          out_proposals)) {
      proposals_made++;
    }
  }
}

void CoordinatedEncounterManager::processProposals(
    const std::vector<EncounterProposal>& in_proposals,
    const std::vector<EncounterProposal>& host_proposals,
    std::vector<EncounterReply>& out_replies, int day_type_idx) {
  if (!config_.coordinated_encounters.enabled) return;

  std::vector<EncounterProposal> sorted_proposals =
      buildSortedProposals(in_proposals);
  ProposalSet proposal_set = buildProposalKeySet(
      sorted_proposals, host_proposals, [this](uint8_t type_id) {
        const CoordinatedEncounterDef* def = def_by_type_id_[type_id];
        return def != nullptr && def->is_virtual;
      });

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
  reply.encounter_id = prop.encounter_id;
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

  // The def that made the proposal, by its encounter type id. Several defs
  // may share a venue type, so the venue type cannot identify one. Needed
  // for the mutual-proposal bypass decision below.
  const CoordinatedEncounterDef* matched_def =
      def_by_type_id_[prop.encounter_type_id];
  if (!matched_def) {
    reply.status = ReplyStatus::REJECTED_NO_MATCHING_DEF;
    std::cerr << "[Rank " << mpi_rank_ << "] WARNING: Encounter "
              << prop.encounter_id << " has encounter_type_id "
              << static_cast<int>(prop.encounter_type_id)
              << " which matches no enabled encounter definition. Rejecting."
              << std::endl;
    return reply;
  }

  // A visit takes the invitee away for its whole length, so it cannot overlap
  // anything else they have agreed to host or attend. An invitee on some other
  // hop only gets this slot, but that hop may be over by then, so it is blocked
  // the same way. A committed slot rejects, unless the mutual-proposal bypass
  // applies: mutual proposals on 1:1 virtual encounters bypass commitment to
  // avoid the deadlock where both partners commit the slot as hosts and then
  // reject each other as invitees.
  int slots_taken = 1;
  if (matched_def->cached_hop_schedule_idx >= 0) {
    slots_taken = static_cast<int>(
        config_.schedule.schedule_types[matched_def->cached_hop_schedule_idx]
            .flat_slots.size());
  }
  const SlotMask taken = slotRange(prop.slot, slots_taken);
  const bool committed = (committed_slots_[invitee_idx] & taken) != 0;
  if (prop.slot < visitSlotsLeft(invitee) ||
      (committed &&
       !(matched_def->is_virtual && hasMutualProposal(proposal_set, prop)))) {
    reply.status = ReplyStatus::REJECTED_ALREADY_COMMITTED;
    return reply;
  }

  if (!isScheduleCompatible(invitee, prop.slot, *matched_def, day_type_idx)) {
    reply.status = ReplyStatus::REJECTED_SCHEDULE_CONFLICT;
    return reply;
  }

  // Per-invitee deterministic RNG (no mpi_rank). Mix invitee_id so each
  // invitee gets an independent draw even if encounter_id collisions occur
  // (31-bit truncation).
  SplitMix64 gen(mix_seed(config_.simulation.random_seed, prop.encounter_id,
                          prop.invitee_id, 0xACCE97ULL));
  if (uniform01(gen) > matched_def->acceptance_probability) {
    reply.status = ReplyStatus::REJECTED_DECLINED;
  } else {
    if (prop.slot < 0 || prop.slot >= kMaxSlotsPerDay)
      throw std::runtime_error(
          "coordinated encounters: invitee " + std::to_string(invitee.id) +
          " accepted slot " + std::to_string(prop.slot) +
          ", outside the supported 0.." + std::to_string(kMaxSlotsPerDay - 1));
    reply.status = ReplyStatus::ACCEPTED;
    committed_slots_[invitee_idx] |= taken;
  }
  return reply;
}

void CoordinatedEncounterManager::finalizeEncounters(
    const std::vector<EncounterReply>& replies,
    std::vector<CoordinatedEncounter>& out_finalized) {
  // One encounter per (encounter_id, host_id), in that order: the order the
  // log rows are written in. Stable, so a group's first reply is its first
  // to arrive, which supplies the venue, slot and type.
  std::vector<uint32_t> order(replies.size());
  std::iota(order.begin(), order.end(), uint32_t{0});
  std::stable_sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) {
    return std::tie(replies[a].encounter_id, replies[a].host_id) <
           std::tie(replies[b].encounter_id, replies[b].host_id);
  });

  std::vector<PersonId> attendees;
  for (size_t begin = 0; begin < order.size();) {
    const EncounterReply& first = replies[order[begin]];
    size_t end = begin + 1;
    while (end < order.size() &&
           replies[order[end]].encounter_id == first.encounter_id &&
           replies[order[end]].host_id == first.host_id)
      ++end;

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
    final_ev.encounter_id = first.encounter_id;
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

void CoordinatedEncounterManager::printDailyEncounterSummary(int day) const {
  if (!config_.coordinated_encounters.enabled) return;
  stats_.reduceAndPrint(day, config_.coordinated_encounters.encounters,
                        group_names_, mpi_rank_ == 0, std::cout);
}

void CoordinatedEncounterManager::resetDaily() {
  // Same sizes every day, so these refill in place.
  stats_.reset(groups_.size());
  committed_slots_.assign(world_.people.size(), 0);
  visit_hops_ =
      encounters::buildVisitHops(config_.coordinated_encounters.encounters);
}

}  // namespace june
