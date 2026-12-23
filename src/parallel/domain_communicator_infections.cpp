#ifdef USE_MPI

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "parallel/domain_communicator.h"
#include "parallel/mpi_utils.h"
#include "parallel/wire_record.h"
#include "utils/deterministic_rng.h"
#include "utils/random.h"

namespace {

using june::wire_record::makeWireRecord;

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
// drift.
static_assert(sizeof(june::PendingInfection) == 32,
              "PendingInfection size changed - check kInfectionWire (+ "
              "home_array_index) covers every field, then update this literal");
// sizeof alone misses a u8 that lands in tail padding (source took byte 30;
// byte 31 is the last free one), so pin the wire bytes too:
// 4 + 4 + 8 + 1 + 1 + 4 + 1 + 1 + 1.
static_assert(kInfectionWire.size() == 25,
              "kInfectionWire changed - check PendingInfection's fields, then "
              "update this literal");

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

}  // namespace june

#endif  // USE_MPI
