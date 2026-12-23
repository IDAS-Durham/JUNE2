#include "simulation/encounters/proposal_answers.h"

#include <algorithm>
#include <utility>

#include "utils/deterministic_rng.h"

namespace june {

namespace {

// Sorts proposals by (invitee, slot, clash order) so that an invitee weighs
// one slot's proposals in the same order whichever rank generated them.
// Required for MPI-determinism of the committed_slots decisions.
std::vector<EncounterProposal> buildSortedProposals(
    const std::vector<EncounterProposal>& received, uint64_t random_seed) {
  std::vector<EncounterProposal> sorted(received.begin(), received.end());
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

// Slots first .. first+count-1 as a slot mask, clipped to 0..kMaxSlotsPerDay-1.
SlotMask slotRange(int first, int count) {
  const int begin = std::max(first, 0);
  const int end = std::min(first + count, kMaxSlotsPerDay);
  if (begin >= end) return 0;
  const uint64_t upto_end =
      end == kMaxSlotsPerDay ? ~uint64_t{0} : (uint64_t{1} << end) - 1;
  return upto_end & ~((uint64_t{1} << begin) - 1);
}

// Whether two hosts of this type who invite each other form a mutual pair.
// With one invite each, neither has another guest to let down. A hop schedule
// rules it out: the trip's later slots must be checked for clashes.
bool canFormMutualPair(const EncounterType& type) {
  return type.is_virtual && type.invites_exactly_one && !type.visit_hop;
}

// The invitee's acceptance draw for one encounter. Keyed on the encounter and
// the invitee (no mpi_rank), so each invitee draws independently and any rank
// can work it out.
bool drawsAcceptance(uint64_t encounter_key, PersonId invitee_id,
                     const EncounterType& type, uint64_t random_seed) {
  SplitMix64 gen(mix_seed(random_seed, encounter_key, invitee_id, 0xACCE97ULL));
  return uniform01(gen) <= type.acceptance_probability;
}

// The answer to one proposal of a mutual pair. Both directions are settled
// together, so at most one encounter is held: the accepted one, or the first
// in clash order if both accept. The other is withdrawn. Only the draws
// matter: each partner proposed in this slot, so is alive, here and free by
// schedule. Both partners' ranks hold both proposals, so reach one verdict.
ReplyStatus mutualPairVerdict(const EncounterProposal& proposal,
                              const EncounterType& type, uint64_t random_seed) {
  const uint64_t key = encounterKey(proposal);
  const uint64_t reverse_key = encounterKey(proposal.invitee_id, proposal.slot,
                                            proposal.encounter_type_id);
  const bool accepted =
      drawsAcceptance(key, proposal.invitee_id, type, random_seed);
  const bool reverse_accepted =
      drawsAcceptance(reverse_key, proposal.host_id, type, random_seed);
  if (!accepted && !reverse_accepted) return ReplyStatus::REJECTED_DECLINED;
  const bool held =
      accepted &&
      (!reverse_accepted || EncounterClashOrder{random_seed}(key, reverse_key));
  return held ? ReplyStatus::ACCEPTED : ReplyStatus::WITHDRAWN;
}

}  // namespace

// A proposal (host=A, invitee=B, slot=S, type=T) is mutual iff T can form
// mutual pairs and the reverse (B->A, S, T) is also in the set. Holds received
// and local-host proposals alike, so the check works across MPI ranks. A
// proposal's reverse has the same type, so only proposals of a type that can
// form pairs go in.
struct ProposalAnswers::ProposalSet {
  template <typename CanFormPair>
  ProposalSet(const std::vector<EncounterProposal>& received,
              const std::vector<EncounterProposal>& made_here,
              CanFormPair can_form_pair) {
    for (const auto* list : {&received, &made_here}) {
      for (const auto& p : *list) {
        if (can_form_pair(p.encounter_type_id))
          keys.emplace_back(encounterKey(p), p.invitee_id);
      }
    }
    std::sort(keys.begin(), keys.end());
  }

  bool hasMutual(const EncounterProposal& prop) const {
    const std::pair<uint64_t, PersonId> reverse{
        encounterKey(prop.invitee_id, prop.slot, prop.encounter_type_id),
        prop.host_id};
    return std::binary_search(keys.begin(), keys.end(), reverse);
  }

  // A proposal is exactly its encounter's key plus its invitee; sorted for
  // binary_search.
  std::vector<std::pair<uint64_t, PersonId>> keys;
};

std::vector<EncounterReply> ProposalAnswers::answer(
    const std::vector<EncounterProposal>& received,
    const std::vector<EncounterProposal>& made_here, int day_type_idx) const {
  std::vector<SlotMask> committed_slots(world_.people.size(), 0);
  for (const auto& proposal : made_here)
    committed_slots[world_.person_index.at(proposal.host_id)] |=
        SlotMask(1) << proposal.slot;

  std::vector<EncounterProposal> sorted_proposals =
      buildSortedProposals(received, random_seed_);
  const ProposalSet proposal_set(
      sorted_proposals, made_here, [this](uint8_t type_id) {
        return canFormMutualPair(*plan_.find(type_id));
      });

  std::vector<EncounterReply> replies;
  replies.reserve(sorted_proposals.size());
  for (const auto& proposal : sorted_proposals) {
    replies.push_back(
        answerOne(proposal, proposal_set, committed_slots, day_type_idx));
  }
  return replies;
}

EncounterReply ProposalAnswers::answerOne(
    const EncounterProposal& proposal, const ProposalSet& proposal_set,
    std::vector<SlotMask>& committed_slots, int day_type_idx) const {
  EncounterReply reply{proposal, {}};

  auto it = world_.person_index.find(proposal.invitee_id);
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
  // venue type, so the venue type cannot identify one.
  const EncounterType& matched = *plan_.find(proposal.encounter_type_id);

  // Both partners have committed the slot as hosts, so the checks below would
  // always have them reject each other.
  if (proposal_set.hasMutual(proposal)) {
    reply.status = mutualPairVerdict(proposal, matched, random_seed_);
    return reply;
  }

  // A visit takes the invitee away for its whole length, so it cannot overlap
  // anything else they have agreed to host or attend. An invitee on some other
  // hop only gets this slot, but that hop may be over by then, so it is blocked
  // the same way.
  const int slots_taken =
      matched.visit_hop ? matched.visit_hop->trip_length : 1;
  const SlotMask taken = slotRange(proposal.slot, slots_taken);
  const bool committed = (committed_slots[invitee_idx] & taken) != 0;
  if (proposal.slot < visitSlotsLeft(invitee, plan_, schedule_) || committed) {
    reply.status = ReplyStatus::REJECTED_ALREADY_COMMITTED;
    return reply;
  }

  const TimeSlot& slot = todaysSlots(invitee, day_type_idx)[proposal.slot];
  if ((activitiesToAccept(slot) & matched.trigger_mask) == 0) {
    reply.status = ReplyStatus::REJECTED_SCHEDULE_CONFLICT;
    return reply;
  }

  if (!drawsAcceptance(encounterKey(proposal), proposal.invitee_id, matched,
                       random_seed_)) {
    reply.status = ReplyStatus::REJECTED_DECLINED;
    return reply;
  }
  reply.status = ReplyStatus::ACCEPTED;
  committed_slots[invitee_idx] |= taken;
  return reply;
}

}  // namespace june
