// MPI tests that every record of the encounter exchanges arrives intact: every
// field, every record once, in order, on the right rank. Real runs do not check
// the records they receive, so this is what guards the wire.
//
// Each record is a function of (sender, round, index), so a receiver computes
// for itself exactly what it should have been sent.
//
// Run with 2 or more ranks:
//   mpirun -np 4 ./test_mpi_encounter_wire

#define DOCTEST_CONFIG_IMPLEMENT  // custom main so we can wrap MPI
                                  // init/finalize
#include "doctest.h"

#ifdef USE_MPI
#include <mpi.h>

#include <algorithm>
#include <cstdint>
#include <exception>
#include <iostream>
#include <memory>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "epidemiology/emission/emission.h"
#include "mpi_test_helpers.h"
#include "parallel/visitor_payload.h"
#include "simulation/encounters/encounter_exchange.h"

using namespace june;

namespace {

constexpr int kPeoplePerRank = 256;
constexpr int kNumRounds = 36;
constexpr int kSlotsPerRound = 2;
constexpr double kSlotStart = 10.0;
constexpr double kDeltaHours = 6.0;
// Infected a day before the slot, so time_in_stage is exactly 1.0.
constexpr double kInfectionTime = kSlotStart - 1.0;

// ---------------------------------------------------------------------------
// People: ids need all four bytes and are sparse, with each rank's ids
// scattered among the others'.
// ---------------------------------------------------------------------------
constexpr PersonId kHighestPersonId = 0x01020304;
constexpr PersonId kPersonIdStride = 4099;

PersonId personIdOf(int rank, int person_index, int num_ranks) {
  return kHighestPersonId - kPersonIdStride * (person_index * num_ranks + rank);
}

// Inverse of personIdOf; -1 for an id no rank holds.
int ownerOf(PersonId id, int num_ranks) {
  const int64_t offset = int64_t{kHighestPersonId} - id;
  if (offset < 0 || offset % kPersonIdStride != 0) return -1;
  const int64_t position = offset / kPersonIdStride;
  return position < int64_t{kPeoplePerRank} * num_ranks
             ? static_cast<int>(position % num_ranks)
             : -1;
}

// ---------------------------------------------------------------------------
// Field values: full-width bits from a record's origin and a stream number
// that sets apart its record kind and field.
// ---------------------------------------------------------------------------
enum class Kind { Eligibility, Proposal, Reply, Finalised, Visitor, Pending };

struct Origin {
  Kind kind;
  int sender, round, index;

  uint32_t bits(int field) const {
    uint64_t seed =
        mix_seed(static_cast<uint64_t>(kind), static_cast<uint64_t>(sender),
                 static_cast<uint64_t>(round));
    return static_cast<uint32_t>(mix_seed(seed, static_cast<uint64_t>(index),
                                          static_cast<uint64_t>(field)) >>
                                 32);
  }
  int32_t word(int field) const { return static_cast<int32_t>(bits(field)); }
  uint8_t byte(int field) const { return static_cast<uint8_t>(bits(field)); }
  int below(int field, int limit) const {
    return static_cast<int>(bits(field) % static_cast<uint32_t>(limit));
  }
  PersonId personOn(int field, int rank, int num_ranks) const {
    return personIdOf(rank, below(field, kPeoplePerRank), num_ranks);
  }
};

// ---------------------------------------------------------------------------
// Traffic: how many records each rank sends to each rank, itself included.
// ---------------------------------------------------------------------------
enum class Traffic {
  Nothing,
  Thousands,
  SomeRanksSilent,
  OneWay,
  OneRankSendsNearlyAll,
  Ragged,
};
constexpr int kNumTrafficShapes = 6;

// Consecutive rounds take consecutive shapes, so buffers shrink and grow.
Traffic trafficOf(int round) {
  return static_cast<Traffic>(round % kNumTrafficShapes);
}

int recordCount(const Origin& stream, int target, int num_ranks) {
  switch (trafficOf(stream.round)) {
    case Traffic::Nothing:
      return 0;
    case Traffic::Thousands:
      return 2000 + stream.below(target, 1000);
    case Traffic::SomeRanksSilent:
      return stream.sender % 2 == 1 ? 25 : 0;
    case Traffic::OneWay:
      return stream.sender == 0 && target == num_ranks - 1 ? 50 : 0;
    case Traffic::OneRankSendsNearlyAll:
      return stream.sender == num_ranks - 1 ? 700 : 1;
    case Traffic::Ragged:
      return stream.below(target, 40);
  }
  return 0;
}

// The target rank of each record `sender` sends, in sending order, with the
// targets interleaved.
std::vector<int> targetsOf(Kind kind, int sender, int round, int num_ranks) {
  const Origin stream{kind, sender, round, /*index=*/-1};
  std::vector<int> remaining(num_ranks);
  for (int target = 0; target < num_ranks; ++target)
    remaining[target] = recordCount(stream, target, num_ranks);
  std::vector<int> targets;
  for (bool sent = true; sent;) {
    sent = false;
    for (int target = 0; target < num_ranks; ++target) {
      if (remaining[target] == 0) continue;
      --remaining[target];
      targets.push_back(target);
      sent = true;
    }
  }
  return targets;
}

// ---------------------------------------------------------------------------
// The records.
// ---------------------------------------------------------------------------
std::vector<EligibilityShare> eligibilityFrom(int sender, int round,
                                              int num_ranks) {
  std::vector<EligibilityShare> shares;
  const auto targets = targetsOf(Kind::Eligibility, sender, round, num_ranks);
  for (int i = 0; i < static_cast<int>(targets.size()); ++i) {
    const Origin origin{Kind::Eligibility, sender, round, i};
    shares.push_back(
        {origin.word(0), origin.word(1), origin.word(2), origin.word(3)});
  }
  return shares;
}

std::vector<EncounterProposal> proposalsFrom(int sender, int round,
                                             int num_ranks) {
  std::vector<EncounterProposal> proposals;
  for (int target : targetsOf(Kind::Proposal, sender, round, num_ranks)) {
    const Origin origin{Kind::Proposal, sender, round,
                        static_cast<int>(proposals.size())};
    EncounterProposal proposal;
    proposal.host_id = origin.personOn(0, sender, num_ranks);
    proposal.invitee_id = origin.personOn(1, target, num_ranks);
    proposal.venue_id = origin.word(2);
    proposal.venue_type_id = origin.word(3);
    proposal.slot = origin.word(4);
    proposal.encounter_type_id = origin.byte(5);
    proposals.push_back(proposal);
  }
  return proposals;
}

std::vector<EncounterReply> repliesFrom(int sender, int round, int num_ranks) {
  std::vector<EncounterReply> replies;
  for (int target : targetsOf(Kind::Reply, sender, round, num_ranks)) {
    const Origin origin{Kind::Reply, sender, round,
                        static_cast<int>(replies.size())};
    EncounterReply reply;
    reply.host_id = origin.personOn(0, target, num_ranks);
    reply.invitee_id = origin.personOn(1, sender, num_ranks);
    reply.venue_id = origin.word(2);
    reply.venue_type_id = origin.word(3);
    reply.slot = origin.word(4);
    reply.encounter_type_id = origin.byte(5);
    reply.status = static_cast<ReplyStatus>(
        origin.below(6, static_cast<int>(ReplyStatus::REJECTED_DECLINED) + 1));
    replies.push_back(reply);
  }
  return replies;
}

// Each encounter has participants on its target rank, and a third of them also
// on one other rank. Counts run from none to a few, with the odd crowd.
std::vector<CoordinatedEncounter> finalisedFrom(int sender, int round,
                                                int num_ranks) {
  std::vector<CoordinatedEncounter> encounters;
  for (int target : targetsOf(Kind::Finalised, sender, round, num_ranks)) {
    const Origin origin{Kind::Finalised, sender, round,
                        static_cast<int>(encounters.size())};
    CoordinatedEncounter encounter;
    encounter.host_id = origin.personOn(0, sender, num_ranks);
    encounter.venue_id = origin.word(1);
    encounter.venue_type_id = origin.word(2);
    encounter.slot = origin.word(3);
    encounter.encounter_type_id = origin.byte(4);
    encounter.host_subset_index = origin.word(5);
    const int num_participants =
        origin.below(6, 50) == 0 ? 200 : origin.below(7, 7);
    const int other_rank =
        origin.below(8, 3) == 0 ? origin.below(9, num_ranks) : target;
    for (int p = 0; p < num_participants; ++p)
      encounter.participants.push_back(
          origin.personOn(10 + p, p % 2 == 0 ? target : other_rank, num_ranks));
    auto& participants = encounter.participants;
    std::sort(participants.begin(), participants.end());
    participants.erase(std::unique(participants.begin(), participants.end()),
                       participants.end());
    encounters.push_back(std::move(encounter));
  }
  return encounters;
}

// ---------------------------------------------------------------------------
// Every field of a record, for exact comparison. A structured binding must
// name every field, so adding or removing one stops this compiling until the
// field is covered here.
// ---------------------------------------------------------------------------
auto fieldsOf(const EligibilityShare& share) {
  const auto& [host, slot, type, value] = share;
  return std::make_tuple(host, slot, type, value);
}

auto fieldsOf(const EncounterProposal& proposal) {
  const auto& [host_id, invitee_id, venue_id, venue_type_id, slot,
               encounter_type_id] = proposal;
  return std::make_tuple(host_id, invitee_id, venue_id, venue_type_id, slot,
                         encounter_type_id);
}

// A reply is its proposal plus status. Bindings cannot decompose a derived
// struct, so its own field is named here; the sizeof tripwire beside
// packReply catches another.
auto fieldsOf(const EncounterReply& reply) {
  return std::tuple_cat(fieldsOf(static_cast<const EncounterProposal&>(reply)),
                        std::make_tuple(reply.status));
}

auto fieldsOf(const CoordinatedEncounter& encounter) {
  const auto& [host_id, venue_id, venue_type_id, slot, encounter_type_id,
               host_subset_index, participants] = encounter;
  return std::make_tuple(host_id, venue_id, venue_type_id, slot,
                         encounter_type_id, host_subset_index, participants);
}

auto fieldsOf(const PendingInfection& pending) {
  const auto& [person_id, infector_id, infection_time, venue_type_id,
               encounter_type_id, venue_id, home_array_index,
               infector_symptom_id, transmission_mode_index, source] = pending;
  return std::make_tuple(person_id, infector_id, infection_time, venue_type_id,
                         encounter_type_id, venue_id, home_array_index,
                         infector_symptom_id, transmission_mode_index, source);
}

auto fieldsOf(const Domain::VisitorData& visitor) {
  // The last two are return data, never sent.
  [[maybe_unused]] const auto& [person_id, home_rank, venue_id, subset_idx,
                                is_infected, susceptibility, encounter_type_id,
                                age, sex_code, symptom_id, time_in_stage,
                                emission, target_susceptibility,
                                deposition_source_multiplier, newly_infected,
                                new_infection_time] = visitor;
  return std::make_tuple(
      person_id, home_rank, venue_id, subset_idx, is_infected, susceptibility,
      encounter_type_id, age, sex_code, symptom_id, time_in_stage,
      emission.infectiousness_by_mode, emission.fomite_deposits,
      target_susceptibility, deposition_source_multiplier);
}

template <typename Fields, size_t... I>
std::string differingFields(const Fields& expected, const Fields& received,
                            std::index_sequence<I...>) {
  std::string differing;
  ((std::get<I>(expected) == std::get<I>(received)
        ? void()
        : void(differing += " " + std::to_string(I))),
   ...);
  return differing;
}

// Exact count, order and contents. Reports the first wrong record only.
template <typename Record>
bool checkIntact(const std::vector<Record>& expected,
                 const std::vector<Record>& received, const char* what,
                 int round) {
  int rank;
  MPI_Comm_rank(MPI_COMM_WORLD, &rank);
  INFO(what, ", round ", round, ", rank ", rank);
  CHECK(received.size() == expected.size());
  const size_t common = std::min(expected.size(), received.size());
  for (size_t i = 0; i < common; ++i) {
    const auto want = fieldsOf(expected[i]);
    const auto got = fieldsOf(received[i]);
    if (want == got) continue;
    const std::string differing = differingFields(
        want, got,
        std::make_index_sequence<std::tuple_size_v<decltype(want)>>{});
    FAIL_CHECK("record ", i, " of ", expected.size(),
               " differs in fields (from 0):", differing);
    return false;
  }
  return received.size() == expected.size();
}

// What `rank` should hold after a routed exchange: its own records first, then
// each other rank's in rank order, each in the order it was sent.
template <typename Generate, typename Keep>
auto expectedFrom(Generate generate, Keep keep, int rank, int round,
                  int num_ranks, bool with_own) {
  decltype(generate(0, round, num_ranks)) expected;
  auto append = [&](int sender) {
    for (auto& record : generate(sender, round, num_ranks))
      if (keep(record)) expected.push_back(std::move(record));
  };
  if (with_own) append(rank);
  for (int sender = 0; sender < num_ranks; ++sender)
    if (sender != rank) append(sender);
  return expected;
}

// ---------------------------------------------------------------------------
// A world where each rank holds kPeoplePerRank people, the odd-indexed ones
// infected, and two venues: a physical one and a virtual one it hosts.
// ---------------------------------------------------------------------------
VenueId physicalVenueOf(int rank) { return 0x0A0B0C0D + rank; }
VenueId virtualVenueOf(int rank, int num_ranks) {
  return kVirtualVenueIdBase - personIdOf(rank, 0, num_ranks);
}

struct WireFixture : RankPerPersonFixture {
  Disease disease = makeFomiteDisease(/*sub_bin_time=*/2.0);
  std::unique_ptr<EncounterExchange> exchange;
  // Every rank's people, so a receiver can work out any visitor's record.
  std::vector<std::vector<Person>> everyone;

  WireFixture() {
    exchange = makeEncounterExchange(dm.get());
    // Highest id first: the rank table is sized once.
    for (int k = 0; k < kPeoplePerRank; ++k)
      for (int owner = 0; owner < size; ++owner)
        dm->setPersonRank(personIdOf(owner, k, size), owner);

    everyone.resize(size);
    for (int owner = 0; owner < size; ++owner)
      for (int k = 0; k < kPeoplePerRank; ++k)
        fillPerson(everyone[owner].emplace_back(), owner, k);

    Domain& domain = dm->getDomain();
    for (int k = 0; k < kPeoplePerRank; ++k) {
      fillPerson(world.people.emplace_back(), rank, k);
      domain.resident_ids.push_back(world.people.back().id);
      domain.resident_set.insert(world.people.back().id);
    }
    world.buildIndices();

    for (int owner = 0; owner < size; ++owner) {
      dm->setVenueRank(physicalVenueOf(owner), owner);
      exchange->hostVirtualVenue(virtualVenueOf(owner, size),
                                 personIdOf(owner, 0, size));
    }
    domain.local_venue_ids.push_back(physicalVenueOf(rank));
    domain.local_venue_set.insert(physicalVenueOf(rank));
  }

  static bool startsInfected(int person_index) { return person_index % 2 == 1; }

  void fillPerson(Person& person, int owner, int person_index) const {
    person.id = personIdOf(owner, person_index, size);
    person.age = 0.1f * static_cast<float>(person_index * size + owner);
    person.sex = static_cast<Sex>(person_index % 3);
    person.geo_unit_id = owner;
    if (!startsInfected(person_index)) return;
    InfectionTrajectory trajectory;
    trajectory.infection_time = kInfectionTime;
    trajectory.transitions = {{kInfectionTime, fomite_flu::kMild}};
    person.infection = Infection::fromCheckpoint(
        &disease, kInfectionTime, trajectory, 1.0, 1.0, 1.0, 0.0,
        /*last_checked_time=*/-1.0, fomite_flu::kMild, kInfectionTime);
  }

  // One location per person at most, so traffic is capped at the population.
  // Person k of `sender` makes location k.
  std::vector<PersonLocation> locationsFrom(int sender, int slot_round) const {
    std::vector<PersonLocation> locations;
    for (int target : targetsOf(Kind::Visitor, sender, slot_round, size)) {
      const int k = static_cast<int>(locations.size());
      if (k == kPeoplePerRank) break;
      const Origin origin{Kind::Visitor, sender, slot_round, k};
      PersonLocation location;
      location.person_id = personIdOf(sender, k, size);
      location.venue_id = origin.below(0, 2) == 0
                              ? physicalVenueOf(target)
                              : virtualVenueOf(target, size);
      location.subset_index = origin.word(1);
      location.activity_index = 1;
      location.encounter_type_id = origin.byte(2);
      locations.push_back(location);
    }
    return locations;
  }

  // The visitors `venue_rank` should receive, in order. Built by the sender's
  // own payload code: the wire is under test here, not what goes on it.
  std::vector<Domain::VisitorData> visitorsAt(int venue_rank,
                                              int slot_round) const {
    const EmissionCalculator calculator(disease, kDeltaHours);
    std::vector<Domain::VisitorData> visitors;
    for (int sender = 0; sender < size; ++sender) {
      if (sender == venue_rank) continue;
      const auto locations = locationsFrom(sender, slot_round);
      for (size_t k = 0; k < locations.size(); ++k) {
        if (locations[k].venue_id != physicalVenueOf(venue_rank) &&
            locations[k].venue_id != virtualVenueOf(venue_rank, size))
          continue;
        visitors.push_back(buildVisitorPayload(
            locations[k], everyone[sender][k], sender, kSlotStart, disease,
            /*policy_manager=*/nullptr, calculator));
      }
    }
    return visitors;
  }

  // Every susceptible visitor at `venue_rank` is infected there.
  std::vector<PendingInfection> pendingAt(int venue_rank,
                                          int slot_round) const {
    std::vector<PendingInfection> infections;
    for (const auto& visitor : visitorsAt(venue_rank, slot_round)) {
      if (visitor.is_infected) continue;
      const Origin origin{Kind::Pending, venue_rank, slot_round,
                          static_cast<int>(infections.size())};
      PendingInfection pending;
      pending.person_id = visitor.person_id;
      pending.infector_id = origin.word(0);
      pending.infection_time =
          origin.index % 2 == 0 ? 1.0 : 1.0 + origin.below(1, 1000) / 7.0;
      pending.venue_type_id = origin.byte(2);
      pending.encounter_type_id = origin.byte(3);
      pending.venue_id = visitor.venue_id;
      pending.infector_symptom_id = origin.byte(4);
      pending.transmission_mode_index = origin.byte(5);
      pending.source = static_cast<InfectionSource>(origin.below(6, 4));
      infections.push_back(pending);
    }
    return infections;
  }

  bool ownedHere(PersonId id) const { return ownerOf(id, size) == rank; }

  bool checkNegotiation(int round) {
    std::vector<EligibilityShare> all_shares;  // in rank order, own included
    for (int sender = 0; sender < size; ++sender)
      for (const auto& share : eligibilityFrom(sender, round, size))
        all_shares.push_back(share);
    bool intact = checkIntact(
        all_shares, exchange->eligibility(eligibilityFrom(rank, round, size)),
        "eligibility", round);

    intact &= checkIntact(
        expectedFrom(
            proposalsFrom,
            [&](const auto& record) { return ownedHere(record.invitee_id); },
            rank, round, size, /*with_own=*/true),
        exchange->proposals(proposalsFrom(rank, round, size)), "proposals",
        round);

    intact &= checkIntact(
        expectedFrom(
            repliesFrom,
            [&](const auto& record) { return ownedHere(record.host_id); }, rank,
            round, size, /*with_own=*/true),
        exchange->replies(repliesFrom(rank, round, size)), "replies", round);

    intact &= checkIntact(
        expectedFrom(
            finalisedFrom,
            [&](const auto& record) {
              return std::any_of(record.participants.begin(),
                                 record.participants.end(),
                                 [&](PersonId id) { return ownedHere(id); });
            },
            rank, round, size, /*with_own=*/false),
        exchange->remoteFinalised(finalisedFrom(rank, round, size)),
        "finalised encounters", round);
    return intact;
  }

  bool checkTransmission(int slot_round) {
    const auto expected_visitors = visitorsAt(rank, slot_round);
    dm->exchangeVisitors(locationsFrom(rank, slot_round), disease, kSlotStart,
                         kDeltaHours);
    bool intact =
        checkIntact(expected_visitors, dm->getDomain().incoming_visitors,
                    "visitors", slot_round);

    std::vector<PendingInfection> expected_infections;
    for (int venue_rank = 0; venue_rank < size; ++venue_rank) {
      if (venue_rank == rank) continue;
      for (const auto& pending : pendingAt(venue_rank, slot_round))
        if (ownedHere(pending.person_id))
          expected_infections.push_back(pending);
    }
    intact &= checkIntact(
        expected_infections,
        dm->receivePendingInfections(pendingAt(rank, slot_round), disease),
        "pending infections", slot_round);
    // Susceptible again for the next slot.
    for (const auto& pending : expected_infections)
      world.getPerson(pending.person_id)->infection.reset();
    return intact;
  }
};

// Ranks stop together, so a failure on one leaves none waiting on it.
bool intactOnAllRanks(bool intact) {
  int mine = intact ? 1 : 0;
  int all = 0;
  MPI_Allreduce(&mine, &all, 1, MPI_INT, MPI_MIN, MPI_COMM_WORLD);
  return all == 1;
}

// A damaged record can make the exchange itself throw on one rank, which would
// leave the others waiting. Ends the job instead, as main does.
template <typename Body>
void abortingOnThrow(Body body) {
  try {
    body();
  } catch (const std::exception& error) {
    std::cerr << "exchange threw: " << error.what() << std::endl;
    MPI_Abort(MPI_COMM_WORLD, 1);
  }
}

}  // namespace

TEST_CASE("Encounter records arrive intact under every traffic shape") {
  abortingOnThrow([] {
    WireFixture fixture;
    for (int round = 0; round < kNumRounds; ++round)
      if (!intactOnAllRanks(fixture.checkNegotiation(round))) return;
  });
}

// The simulator's order: a day's negotiation, then each slot's visitors and
// the infections they take home. Those two carry doubles, many exactly 1.0.
TEST_CASE("Encounter records arrive intact between visitor exchanges") {
  abortingOnThrow([] {
    WireFixture fixture;
    const Person& susceptible = fixture.everyone[0][0];
    CHECK(susceptible.getSusceptibility(kSlotStart,
                                        fixture.disease.getName()) == 1.0);
    for (int round = 0; round < kNumRounds; ++round) {
      bool intact = fixture.checkNegotiation(round);
      for (int slot = 0; slot < kSlotsPerRound; ++slot)
        intact &= fixture.checkTransmission(round * kSlotsPerRound + slot);
      if (!intactOnAllRanks(intact)) return;
    }
  });
}

// The sender keeps it and, finding nobody, rejects it as it would on one rank.
TEST_CASE("A proposal to a person no rank holds stays with its sender") {
  abortingOnThrow([] {
    WireFixture fixture;
    const int size = fixture.size;
    // In a gap between ids, and past the end of the rank table.
    const std::vector<PersonId> missing = {kHighestPersonId - 1,
                                           kHighestPersonId + 12345};
    for (PersonId id : missing) REQUIRE(fixture.dm->getPersonRank(id) == -1);

    auto proposals_with_missing = [&](int sender, int round, int num_ranks) {
      auto proposals = proposalsFrom(sender, round, num_ranks);
      for (size_t i = 0; i < proposals.size(); i += 5)
        proposals[i].invitee_id = missing[(i / 5) % missing.size()];
      return proposals;
    };
    for (int round = 0; round < kNumTrafficShapes; ++round) {
      std::vector<EncounterProposal> expected;
      for (const auto& own :
           proposals_with_missing(fixture.rank, round, size)) {
        const int owner = ownerOf(own.invitee_id, size);
        if (owner == fixture.rank || owner == -1) expected.push_back(own);
      }
      for (int sender = 0; sender < size; ++sender) {
        if (sender == fixture.rank) continue;
        for (const auto& sent : proposals_with_missing(sender, round, size))
          if (fixture.ownedHere(sent.invitee_id)) expected.push_back(sent);
      }
      const bool intact =
          checkIntact(expected,
                      fixture.exchange->proposals(
                          proposals_with_missing(fixture.rank, round, size)),
                      "proposals with missing invitees", round);
      if (!intactOnAllRanks(intact)) return;
    }
  });
}

#endif  // USE_MPI

// ---------------------------------------------------------------------------
// Custom main: wrap MPI init/finalize around doctest
// ---------------------------------------------------------------------------
int main(int argc, char** argv) {
#ifdef USE_MPI
  MPI_Init(&argc, &argv);
#endif

  doctest::Context ctx;
  ctx.applyCommandLine(argc, argv);
  int result = ctx.run();

#ifdef USE_MPI
  MPI_Finalize();
#endif
  return result;
}
