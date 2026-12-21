#ifdef USE_MPI

#include <cstddef>
#include <cstdint>
#include <iostream>
#include <limits>
#include <string>
#include <vector>

#include "parallel/domain_communicator.h"
#include "parallel/domain_communicator_detail.h"
#include "parallel/domain_manager.h"
#include "parallel/mpi_utils.h"
#include "utils/deterministic_rng.h"
#include "utils/random.h"

namespace {

using june::domain_comm_detail::makeWireRecord;
using june::domain_comm_detail::packField;
using june::domain_comm_detail::unpackField;

// Single field list per record type; wire size, pack, and unpack are all
// derived from it (see WireRecord in domain_communicator_detail.h) instead
// of being hand-listed separately in each of those three places.
constexpr auto kProposalWire = makeWireRecord(
    &june::EncounterProposal::host_id, &june::EncounterProposal::invitee_id,
    &june::EncounterProposal::venue_id, &june::EncounterProposal::venue_type_id,
    &june::EncounterProposal::slot,
    &june::EncounterProposal::encounter_type_id);
constexpr int PROPOSAL_WIRE_SIZE = kProposalWire.size();
// Tripwire: EncounterProposal is all-scalar fields, all listed above, so its
// sizeof is a proxy for "did a field get added/removed/resized". Not exact
// (a same-or-smaller field could land in trailing padding unnoticed), but
// catches the common case. If this fires, update kProposalWire and the
// literal below together.
static_assert(sizeof(june::EncounterProposal) == 24,
              "EncounterProposal size changed - check kProposalWire covers "
              "every field, then update this literal");

char* packProposal(char* ptr, const june::EncounterProposal& p) {
  return kProposalWire.pack(ptr, p);
}

const char* unpackProposal(const char* ptr, june::EncounterProposal& p) {
  return kProposalWire.unpack(ptr, p);
}

// kReplyWire covers the plain fields only; status is a ReplyStatus enum,
// deliberately narrowed to a fixed uint8_t rather than memcpy'd directly, so
// it stays outside WireRecord and is transcoded manually below.
constexpr auto kReplyWire = makeWireRecord(
    &june::EncounterReply::host_id, &june::EncounterReply::invitee_id,
    &june::EncounterReply::venue_id, &june::EncounterReply::venue_type_id,
    &june::EncounterReply::slot, &june::EncounterReply::encounter_type_id);
constexpr int REPLY_WIRE_SIZE = kReplyWire.size() + sizeof(uint8_t);
// Tripwire: EncounterReply is all-scalar (kReplyWire's fields plus the
// status enum packed manually below), so sizeof is a proxy for drift. Same
// caveat as PROPOSAL_WIRE_SIZE's tripwire above.
static_assert(sizeof(june::EncounterReply) == 24,
              "EncounterReply size changed - check kReplyWire (+ status_byte) "
              "covers every field, then update this literal");

// home_array_index is never on the wire (local-only; defaults to -1 and
// stays there after unpack), so it's skipped in this field list.
constexpr auto kInfectionWire = makeWireRecord(
    &june::PendingInfection::person_id, &june::PendingInfection::infector_id,
    &june::PendingInfection::infection_time,
    &june::PendingInfection::venue_type_id,
    &june::PendingInfection::encounter_type_id,
    &june::PendingInfection::venue_id,
    &june::PendingInfection::infector_symptom_id,
    &june::PendingInfection::transmission_mode_index,
    &june::PendingInfection::source);
// Tripwire: PendingInfection is all-scalar (kInfectionWire's fields plus
// the excluded local-only home_array_index), so sizeof is a proxy for
// drift. Same caveat as PROPOSAL_WIRE_SIZE's tripwire above.
static_assert(sizeof(june::PendingInfection) == 32,
              "PendingInfection size changed - check kInfectionWire (+ "
              "home_array_index) covers every field, then update this literal");
// sizeof alone misses a u8 that lands in tail padding (source took byte 30;
// byte 31 is the last free one), so pin the wire bytes too:
// 4 + 4 + 8 + 1 + 1 + 4 + 1 + 1 + 1.
static_assert(kInfectionWire.size() == 25,
              "kInfectionWire changed - check PendingInfection's fields, then "
              "update this literal");

// Fixed header of a finalized encounter; participant_count + the
// variable-length participants tail are appended manually around this (see
// packFinalizedLocal / unpackFinalizedFromRank).
constexpr auto kFinalizedWire = makeWireRecord(
    &june::CoordinatedEncounter::host_id, &june::CoordinatedEncounter::venue_id,
    &june::CoordinatedEncounter::venue_type_id,
    &june::CoordinatedEncounter::slot,
    &june::CoordinatedEncounter::encounter_type_id,
    &june::CoordinatedEncounter::host_subset_index);
// Tripwire: unlike the scalar-only structs above, CoordinatedEncounter ends
// in a std::vector<PersonId> participants (packed manually as a count-prefixed
// tail, not via WireRecord), so its sizeof is dominated by the vector's own
// object layout and says nothing about the header. The header/tail boundary
// is instead checked in tests/test_domain_communicator_detail.cpp - not here
// as a static_assert(offsetof(...)), because the standard does not promise
// that a std::vector member leaves CoordinatedEncounter standard-layout, and
// offsetof on a non-standard-layout type is only conditionally-supported
// (GCC/Clang accept it with a -Winvalid-offsetof warning, but the computed
// value isn't a portable guarantee across standard libraries). The test uses
// well-defined pointer subtraction on a real object instead.

char* packReply(char* ptr, const june::EncounterReply& r) {
  ptr = kReplyWire.pack(ptr, r);
  uint8_t status_byte = static_cast<uint8_t>(r.status);
  ptr = packField(ptr, status_byte);
  return ptr;
}

const char* unpackReply(const char* ptr, june::EncounterReply& r) {
  ptr = kReplyWire.unpack(ptr, r);
  uint8_t status_byte;
  ptr = unpackField(ptr, status_byte);
  r.status = static_cast<june::ReplyStatus>(status_byte);
  return ptr;
}

// Checks that per-rank byte counts fit in int (MPI_Alltoallv uses int counts).
// Returns true on success; on failure prints context and calls MPI_Abort.
bool checkByteOverflow(const std::vector<int>& counts, int wire_size, int rank,
                       const char* tag) {
  const int64_t int_max = std::numeric_limits<int>::max();
  int64_t running = 0;
  for (size_t r = 0; r < counts.size(); ++r) {
    int64_t bytes = static_cast<int64_t>(counts[r]) * wire_size;
    if (counts[r] < 0 || bytes > int_max) {
      std::cerr << "[Rank " << rank << "] FATAL: " << tag
                << " byte-count overflow: counts[" << r << "]=" << counts[r]
                << " * wire_size=" << wire_size << " = " << bytes
                << " (int max " << int_max << ")" << std::endl;
      MPI_Abort(MPI_COMM_WORLD, 101);
      return false;
    }
    running += bytes;
    if (running > int_max) {
      std::cerr << "[Rank " << rank << "] FATAL: " << tag
                << " cumulative byte total overflows int at rank " << r
                << " (running=" << running << ")" << std::endl;
      MPI_Abort(MPI_COMM_WORLD, 102);
      return false;
    }
  }
  return true;
}

// =============================================================================
// Templated route-and-Alltoallv exchange shared by encounter proposals and
// replies. The call sites differ only in the record type, wire size, pack and
// unpack functions, routing field, abort code, and the name used in error
// messages ("proposal" / "reply"). All of those are passed in; the byte-level
// wire format is the caller's responsibility (delegated to pack_fn /
// unpack_fn). Received records are not checked here: test_mpi_encounter_wire
// guards the wire.
//
// Template parameters are deduced; pack_fn / unpack_fn / etc. are passed as
// free functions or lambdas: no std::function, no heap, no vtable dispatch.
// =============================================================================
template <typename T, typename Pack, typename Unpack, typename Route>
void exchangeRoutedRecords(const std::vector<T>& local_records,
                           std::vector<T>& records_for_this_rank, int rank,
                           int num_ranks, int wire_size, const char* kind,
                           int total_neg_abort, Pack pack_fn, Unpack unpack_fn,
                           Route route_fn) {
  // Route each record to its target rank. A record for a person no rank holds
  // stays here, where it is rejected as not found and counted, as at 1 rank.
  std::vector<std::vector<T>> per_rank(num_ranks);
  for (const auto& rec : local_records) {
    int target = route_fn(rec);
    if (target < 0 || target >= num_ranks) {
      per_rank[rank].push_back(rec);
    } else {
      per_rank[target].push_back(rec);
    }
  }

  records_for_this_rank = std::move(per_rank[rank]);

  std::vector<int> send_counts(num_ranks, 0);
  for (int r = 0; r < num_ranks; ++r) {
    send_counts[r] = static_cast<int>(per_rank[r].size());
  }
  send_counts[rank] = 0;  // Don't send to self

  std::string send_tag = std::string(kind) + " send";
  if (!checkByteOverflow(send_counts, wire_size, rank, send_tag.c_str())) {
    return;
  }

  std::vector<int> recv_counts(num_ranks, 0);
  MPI_Alltoall(send_counts.data(), 1, MPI_INT, recv_counts.data(), 1, MPI_INT,
               MPI_COMM_WORLD);

  std::string recv_tag = std::string(kind) + " recv";
  if (!checkByteOverflow(recv_counts, wire_size, rank, recv_tag.c_str())) {
    return;
  }

  std::vector<int> sd, rd;
  int total_send, total_recv;
  june::mpi_utils::computeDisplacements(send_counts, sd, total_send, wire_size);
  june::mpi_utils::computeDisplacements(recv_counts, rd, total_recv, wire_size);

  if (total_send < 0 || total_recv < 0) {
    std::cerr << "[Rank " << rank << "] FATAL: " << kind
              << " byte totals negative after "
                 "scaled displacement calculation: total_send="
              << total_send << " total_recv=" << total_recv << std::endl;
    MPI_Abort(MPI_COMM_WORLD, total_neg_abort);
  }

  std::vector<char> sbuf(total_send);
  std::vector<char> rbuf(total_recv);

  for (int r = 0; r < num_ranks; ++r) {
    if (r == rank) continue;
    char* ptr = sbuf.data() + sd[r];
    for (const auto& rec : per_rank[r]) ptr = pack_fn(ptr, rec);
  }

  std::vector<int> sc(num_ranks), rc(num_ranks);
  for (int i = 0; i < num_ranks; ++i) {
    sc[i] = send_counts[i] * wire_size;
    rc[i] = recv_counts[i] * wire_size;
  }
  MPI_Alltoallv(sbuf.data(), sc.data(), sd.data(), MPI_BYTE, rbuf.data(),
                rc.data(), rd.data(), MPI_BYTE, MPI_COMM_WORLD);

  for (int r = 0; r < num_ranks; ++r) {
    if (r == rank) continue;
    const char* ptr = rbuf.data() + rd[r];
    for (int i = 0; i < recv_counts[r]; ++i) {
      T rec;
      ptr = unpack_fn(ptr, rec);
      records_for_this_rank.push_back(rec);
    }
  }
}

// Walks one remote rank's slice of the Allgatherv receive buffer,
// unpacks each finalized encounter, and keeps the ones with at least one
// local participant. Mirrors packFinalizedLocal's layout.
void unpackFinalizedFromRank(
    const char* ptr, const char* end, const june::DomainManager& dm,
    int local_rank,
    std::vector<june::CoordinatedEncounter>& finalized_for_this_rank) {
  while (ptr < end) {
    june::CoordinatedEncounter enc;
    ptr = kFinalizedWire.unpack(ptr, enc);
    int participant_count;
    ptr = unpackField(ptr, participant_count);
    bool has_local = false;
    // The sender packed them sorted, so appending keeps them sorted.
    enc.participants.reserve(static_cast<size_t>(participant_count));
    for (int i = 0; i < participant_count; ++i) {
      june::PersonId pid;
      ptr = unpackField(ptr, pid);
      enc.participants.push_back(pid);
      if (dm.getPersonRank(pid) == local_rank) has_local = true;
    }
    if (has_local) {
      finalized_for_this_rank.push_back(std::move(enc));
    }
  }
}

// Serializes one rank's finalized encounters into the variable-length
// Allgatherv send buffer. Layout per encounter: kFinalizedWire's fixed
// header + participant_count (4 bytes) + participant_count * PersonId
// (4 bytes each). All sizes are computed up-front per record so the buffer
// is resized once per record (no slot left to grow on participant_count
// drift).
std::vector<char> packFinalizedLocal(
    const std::vector<june::CoordinatedEncounter>& local_finalized) {
  std::vector<char> local_buf;
  for (const auto& enc : local_finalized) {
    int participant_count = static_cast<int>(enc.participants.size());
    size_t entry_size = kFinalizedWire.size() + sizeof(int) +
                        participant_count * sizeof(june::PersonId);
    size_t offset = local_buf.size();
    local_buf.resize(offset + entry_size);
    char* ptr = local_buf.data() + offset;

    ptr = kFinalizedWire.pack(ptr, enc);
    ptr = packField(ptr, participant_count);
    for (june::PersonId pid : enc.participants) {
      ptr = packField(ptr, pid);
    }
  }
  return local_buf;
}

}  // anonymous namespace

namespace june {

std::vector<PendingInfection> DomainCommunicator::receivePendingInfections(
    const std::vector<PendingInfection>& pending, const Disease& disease) {
  std::vector<std::vector<PendingInfection>> updates;
  std::vector<int> send_counts;
  routePendingByHomeRank(pending, updates, send_counts);

  std::vector<int> recv_counts(num_ranks_, 0);
  MPI_Alltoall(send_counts.data(), 1, MPI_INT, recv_counts.data(), 1, MPI_INT,
               MPI_COMM_WORLD);

  const int INFECTION_SIZE = kInfectionWire.size();
  std::vector<int> sd, rd;
  int stotal, rtotal;
  mpi_utils::computeDisplacements(send_counts, sd, stotal, INFECTION_SIZE);
  mpi_utils::computeDisplacements(recv_counts, rd, rtotal, INFECTION_SIZE);

  std::vector<char> sbuf(stotal);
  std::vector<char> rbuf(rtotal);

  for (int r = 0; r < num_ranks_; ++r) {
    char* ptr = sbuf.data() + sd[r];
    for (const auto& u : updates[r]) {
      ptr = kInfectionWire.pack(ptr, u);
    }
  }

  std::vector<int> sc(num_ranks_), rc(num_ranks_);
  for (int i = 0; i < num_ranks_; ++i) {
    sc[i] = send_counts[i] * INFECTION_SIZE;
    rc[i] = recv_counts[i] * INFECTION_SIZE;
  }
  MPI_Alltoallv(sbuf.data(), sc.data(), sd.data(), MPI_BYTE, rbuf.data(),
                rc.data(), rd.data(), MPI_BYTE, MPI_COMM_WORLD);

  return unpackAndApplyIncoming(rbuf, rd, recv_counts, disease);
}

std::vector<PendingInfection> DomainCommunicator::unpackAndApplyIncoming(
    const std::vector<char>& rbuf, const std::vector<int>& rd,
    const std::vector<int>& recv_counts, const Disease& disease) {
  std::vector<PendingInfection> newly_infected;
  for (int r = 0; r < num_ranks_; ++r) {
    if (r == rank_) continue;
    const char* ptr = rbuf.data() + rd[r];
    for (int i = 0; i < recv_counts[r]; ++i) {
      PendingInfection record;
      ptr = kInfectionWire.unpack(ptr, record);

      if (auto applied = applyOnePendingInfection(record, disease)) {
        newly_infected.push_back(*applied);
      }
    }
  }
  return newly_infected;
}

void DomainCommunicator::routePendingByHomeRank(
    const std::vector<PendingInfection>& pending,
    std::vector<std::vector<PendingInfection>>& updates,
    std::vector<int>& send_counts) {
  updates.assign(num_ranks_, {});
  send_counts.assign(num_ranks_, 0);

  for (const auto& p : pending) {
    for (const auto& v : domain_.incoming_visitors) {
      if (v.person_id == p.person_id) {
        updates[v.home_rank].push_back(p);
        send_counts[v.home_rank]++;
        break;
      }
    }
  }
}

std::optional<PendingInfection> DomainCommunicator::applyOnePendingInfection(
    const PendingInfection& pending, const Disease& disease) {
  Person* person = world_.getPerson(pending.person_id);
  if (!person || person->infection || !domain_.ownsPerson(pending.person_id)) {
    return std::nullopt;
  }

  std::string venue_type_name = "";
  if (pending.venue_type_id < world_.venue_type_names.size()) {
    venue_type_name = world_.venue_type_names[pending.venue_type_id];
  }

  // venue_key consistent with the local infection path
  // (interaction_manager.cpp): for a virtual venue, key on the host's
  // person_id so the infection seed is the same regardless of which rank
  // creates it.
  uint64_t venue_key = static_cast<uint64_t>(pending.venue_id);
  if (isVirtualVenue(pending.venue_id)) {
    venue_key = static_cast<uint64_t>(virtualVenueHost(pending.venue_id));
  }
  uint64_t infection_seed =
      mix_seed(config_.simulation.random_seed, pending.person_id,
               static_cast<uint64_t>(pending.infection_time * 1000), venue_key);
  const TransmissionRecord transmission{pending.source,
                                        pending.infector_symptom_id,
                                        pending.transmission_mode_index};
  person->infection = std::make_unique<Infection>(
      &disease, pending.infection_time, person, infection_seed, transmission,
      &world_, venue_type_name, pending.venue_id);

  return pending;
}

// =============================================================================
// Cross-rank coordinated encounter exchange
// =============================================================================

void DomainCommunicator::exchangeEncounterProposals(
    const std::vector<EncounterProposal>& local_proposals,
    const DomainManager& dm,
    std::vector<EncounterProposal>& proposals_for_this_rank) {
  exchangeRoutedRecords<EncounterProposal>(
      local_proposals, proposals_for_this_rank, rank_, num_ranks_,
      PROPOSAL_WIRE_SIZE, "proposal",
      /*total_neg_abort=*/103, packProposal, unpackProposal,
      [&dm](const EncounterProposal& p) {
        return dm.getPersonRank(p.invitee_id);
      });
}

void DomainCommunicator::exchangeEncounterReplies(
    const std::vector<EncounterReply>& local_replies, const DomainManager& dm,
    std::vector<EncounterReply>& replies_for_this_rank) {
  exchangeRoutedRecords<EncounterReply>(
      local_replies, replies_for_this_rank, rank_, num_ranks_, REPLY_WIRE_SIZE,
      "reply",
      /*total_neg_abort=*/104, packReply, unpackReply,
      [&dm](const EncounterReply& r) { return dm.getPersonRank(r.host_id); });
}

void DomainCommunicator::exchangeFinalizedEncounters(
    const std::vector<CoordinatedEncounter>& local_finalized,
    const DomainManager& dm,
    std::vector<CoordinatedEncounter>& finalized_for_this_rank) {
  // Allgatherv: each rank broadcasts its finalized encounters and the
  // others filter for encounters containing their local people. The wire
  // format is variable-length; see packFinalizedLocal for the layout.
  std::vector<char> local_buf = packFinalizedLocal(local_finalized);

  int local_size = static_cast<int>(local_buf.size());
  std::vector<int> all_sizes(num_ranks_);
  MPI_Allgather(&local_size, 1, MPI_INT, all_sizes.data(), 1, MPI_INT,
                MPI_COMM_WORLD);

  std::vector<int> displs(num_ranks_, 0);
  int total_size = 0;
  for (int r = 0; r < num_ranks_; ++r) {
    displs[r] = total_size;
    total_size += all_sizes[r];
  }

  std::vector<char> all_buf(total_size);
  MPI_Allgatherv(local_buf.data(), local_size, MPI_BYTE, all_buf.data(),
                 all_sizes.data(), displs.data(), MPI_BYTE, MPI_COMM_WORLD);

  finalized_for_this_rank.clear();
  for (int r = 0; r < num_ranks_; ++r) {
    if (r == rank_) continue;  // Skip our own (already have them)
    const char* ptr = all_buf.data() + displs[r];
    const char* end = ptr + all_sizes[r];
    unpackFinalizedFromRank(ptr, end, dm, rank_, finalized_for_this_rank);
  }
}

}  // namespace june

#endif  // USE_MPI
