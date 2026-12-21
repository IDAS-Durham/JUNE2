// The Contact window: who attended an encounter with whom, as it really
// happened. Synthetic worlds only. The records are a function of global data,
// so the tests that split a world over two "ranks" give both halves the same
// input and check that together they hold exactly what one rank holds.

#include <algorithm>
#include <set>
#include <utility>
#include <vector>

#include "core/world_state.h"
#include "doctest.h"
#include "encounters/encounter_fixtures.h"
#include "epidemiology/contact_window.h"
#include "simulation/encounters/daily_agenda.h"
#include "simulation/encounters/eligibility.h"
#include "simulation/encounters/encounter_exchange.h"
#include "simulation/encounters/injection.h"

using namespace june;

namespace {

WorldState worldOf(PersonId first, PersonId last) {
  WorldState w;
  for (PersonId i = first; i <= last; ++i) {
    auto& p = w.people.emplace_back();
    p.id = i;
  }
  w.buildIndices();
  return w;
}

InjectedEncounter encounter(PersonId host, uint8_t type, uint8_t slot,
                            std::vector<PersonId> eligible) {
  std::sort(eligible.begin(), eligible.end());
  return {host, type, slot, std::move(eligible)};
}

using Ids = std::vector<PersonId>;

EncounterRecord record(int32_t day, uint8_t slot, uint8_t type, Ids who) {
  EncounterRecord r;
  r.day = day;
  r.slot = slot;
  r.type = type;
  r.attendees = std::move(who);
  return r;
}

}  // namespace

// ---------------------------------------------------------------------------
// Attendance after the follow step
// ---------------------------------------------------------------------------

TEST_CASE("Attendance - the people the encounter put there are the attendees") {
  const auto records =
      attendanceRecords(7, {encounter(1, 3, 2, {5, 2, 9})}, {});
  REQUIRE(records.size() == 1);
  CHECK(records[0].day == 7);
  CHECK(records[0].slot == 2);
  CHECK(records[0].type == 3);
  CHECK(records[0].attendees == Ids{2, 5, 9});
  CHECK(records[0].followers == 0);
}

TEST_CASE("Attendance - a person a follow rule moved away is not recorded") {
  // Person 5 was stamped for the encounter and then placed with their host 40
  const auto records =
      attendanceRecords(0, {encounter(1, 0, 0, {2, 5, 9})}, {{5, 40}});
  REQUIRE(records.size() == 1);
  CHECK(records[0].attendees == Ids{2, 9});
}

TEST_CASE("Attendance - a follower who goes with an attendee is recorded") {
  const auto records =
      attendanceRecords(0, {encounter(1, 0, 0, {2, 5, 9})}, {{70, 5}});
  REQUIRE(records.size() == 1);
  CHECK(records[0].attendees == Ids{2, 5, 9, 70});
  CHECK(records[0].followers == 1);
}

TEST_CASE("Attendance - a follower of a follower counts through the root") {
  // 70 follows 71 who follows 5. The placements name the root host of the
  // chain.
  const auto records =
      attendanceRecords(0, {encounter(1, 0, 0, {2, 5, 9})}, {{70, 5}, {71, 5}});
  REQUIRE(records.size() == 1);
  CHECK(records[0].attendees == Ids{2, 5, 9, 70, 71});
  CHECK(records[0].followers == 2);
}

TEST_CASE(
    "Attendance - a follower is a contact of one encounter's group only") {
  const auto records = attendanceRecords(
      0, {encounter(1, 0, 0, {1, 2}), encounter(2, 0, 0, {3, 4})}, {{70, 1}});
  REQUIRE(records.size() == 2);
  CHECK(records[0].attendees == Ids{1, 2, 70});
  CHECK(records[1].attendees == Ids{3, 4});
}

TEST_CASE("Attendance - a follower whose host is elsewhere is not recorded") {
  // The host 60 is not at any encounter, so the follower is not a contact
  const auto records =
      attendanceRecords(0, {encounter(1, 0, 0, {1, 2, 3})}, {{70, 60}});
  REQUIRE(records.size() == 1);
  CHECK(records[0].attendees == Ids{1, 2, 3});
}

TEST_CASE("Attendance - a follower placed under a moved attendee is not in") {
  // 5 was moved away to 40, so 5's own follower 70 goes to 40's place, and 40
  // is not at the encounter
  const auto records = attendanceRecords(0, {encounter(1, 0, 0, {2, 5, 9})},
                                         {{5, 40}, {70, 40}});
  REQUIRE(records.size() == 1);
  CHECK(records[0].attendees == Ids{2, 9});
}

TEST_CASE("Attendance - someone asked by two encounters is in the later one") {
  const InjectedEncounter one = encounter(1, 0, 0, {1, 2, 3});
  const InjectedEncounter other = encounter(2, 1, 0, {3, 4, 5});
  const auto other_later = attendanceRecords(0, {one, other}, {});
  REQUIRE(other_later.size() == 2);
  CHECK(other_later[0].attendees == Ids{1, 2});
  CHECK(other_later[1].attendees == Ids{3, 4, 5});
  const auto one_later = attendanceRecords(0, {other, one}, {});
  REQUIRE(one_later.size() == 2);
  CHECK(one_later[0].attendees == Ids{1, 2, 3});
  CHECK(one_later[1].attendees == Ids{4, 5});
}

TEST_CASE("Attendance - the order the placements arrive in changes nothing") {
  const std::vector<InjectedEncounter> injected = {
      encounter(1, 0, 0, {1, 2, 3}), encounter(2, 1, 1, {6, 7})};
  const std::vector<FollowerPlacement> p = {{70, 1}, {71, 6}, {3, 40}};
  const std::vector<FollowerPlacement> q = {p[2], p[0], p[1]};
  const auto x = attendanceRecords(4, injected, p);
  const auto y = attendanceRecords(4, injected, q);
  REQUIRE(x.size() == 2);
  REQUIRE(y.size() == 2);
  for (size_t i = 0; i < x.size(); ++i) {
    CHECK(x[i].attendees == y[i].attendees);
    CHECK(x[i].slot == y[i].slot);
  }
}

// ---------------------------------------------------------------------------
// Which encounters go ahead
// ---------------------------------------------------------------------------

namespace {

// An encounter of the given people, of which `local` are on this rank and
// eligible, held by a rank whose world is `w`. ee points at enc and type, so
// a Held is never copied.
struct Held {
  Held(const WorldState& w, Ids participants, Ids eligible_local,
       int min_attendees)
      : type(encounter_fixtures::encounterTypeNeeding(min_attendees)) {
    enc.participants.assign(participants.begin(), participants.end());
    std::sort(enc.participants.begin(), enc.participants.end());
    ee.encounter = &enc;
    ee.type = &type;
    for (PersonId id : eligible_local)
      ee.eligible_indices.push_back(w.person_index.at(id));
  }
  Held(const Held&) = delete;
  Held& operator=(const Held&) = delete;

  CoordinatedEncounter enc{};
  EncounterType type;
  encounters::EncounterEligibility ee;
};

// The exchange's answer for an encounter, as exchangeGlobalEligibility gives
// it when it carries ids
encounters::GlobalEligibility idsFor(const Held& h, Ids ids) {
  encounters::GlobalEligibility global;
  global.carries_ids = true;
  global.counts[encounterKey(h.enc)] = static_cast<int>(ids.size());
  global.ids[encounterKey(h.enc)] = std::move(ids);
  return global;
}

encounters::GlobalEligibility idsCarried() {
  encounters::GlobalEligibility global;
  global.carries_ids = true;
  return global;
}

// What the simulator hands the Contact window
std::vector<InjectedEncounter> injected(
    const std::vector<encounters::GoingAheadEncounter>& going) {
  std::vector<InjectedEncounter> out;
  for (const auto& g : going)
    out.push_back({g.encounter->host_id, g.encounter->encounter_type_id,
                   static_cast<uint8_t>(g.encounter->slot),
                   g.eligible_on_every_rank});
  return out;
}

}  // namespace

TEST_CASE(
    "Encounters - one below its threshold is cancelled and recorded nowhere") {
  const WorldState w = worldOf(0, 9);
  const Held h(w, {1, 2, 3}, {1, 2}, 3);
  const auto out = encounters::goingAhead({h.ee}, idsCarried(), w);
  CHECK(out.empty());
}

TEST_CASE("Encounters - one that meets its threshold lists who was eligible") {
  const WorldState w = worldOf(0, 9);
  const Held h(w, {1, 2, 3}, {1, 2, 3}, 3);
  const auto out = encounters::goingAhead({h.ee}, idsCarried(), w);
  REQUIRE(out.size() == 1);
  CHECK(out[0].encounter == &h.enc);
  CHECK(out[0].type == &h.type);
  CHECK(out[0].eligible_on_every_rank == Ids{1, 2, 3});
  CHECK(out[0].local_attendees == h.ee.eligible_indices);
}

TEST_CASE("Encounters - the threshold counts the people on every rank") {
  // This rank holds 1 and 2. Person 5 is on another rank, and the ids that rank
  // reported come with the exchange. Two local people alone would fall short.
  const WorldState w = worldOf(0, 3);
  const Held h(w, {1, 2, 5}, {1, 2}, 3);
  const auto out = encounters::goingAhead({h.ee}, idsFor(h, {1, 2, 5}), w);
  REQUIRE(out.size() == 1);
  CHECK(out[0].eligible_on_every_rank == Ids{1, 2, 5});
  // And the same encounter when the other rank's person is not eligible
  CHECK(encounters::goingAhead({h.ee}, idsFor(h, {1, 2}), w).empty());
}

TEST_CASE("Encounters - one exchanged goes ahead with no one eligible here") {
  // Every eligible person is on another rank. This rank still learns the
  // encounter goes ahead, with no local attendee, so it can host it.
  const WorldState w = worldOf(0, 3);
  const Held h(w, {1, 5, 6}, {}, 2);
  encounters::GlobalEligibility global;
  global.counts[encounterKey(h.enc)] = 2;
  const auto out = encounters::goingAhead({h.ee}, global, w);
  REQUIRE(out.size() == 1);
  CHECK(out[0].encounter == &h.enc);
  CHECK(out[0].local_attendees.empty());
}

TEST_CASE("Encounters - without ids carried, who was eligible is left empty") {
  const WorldState w = worldOf(0, 9);
  const Held h(w, {1, 2, 3}, {1, 2, 3}, 3);
  const auto out = encounters::goingAhead({h.ee}, {}, w);
  REQUIRE(out.size() == 1);
  CHECK(out[0].local_attendees.size() == 3);
  CHECK(out[0].eligible_on_every_rank.empty());
}

TEST_CASE("Encounters - a person who stayed home is not an attendee") {
  // Person 2 is dead, so computeLocalEligibility leaves them out
  WorldState w = worldOf(0, 9);
  w.people[2].is_dead = true;
  CoordinatedEncounter enc{};
  enc.slot = 0;
  enc.participants = {1, 2, 3};
  std::vector<PersonLocation> locations(w.people.size());
  EncounterType type;
  type.type_id = enc.encounter_type_id;
  // The eligibility points into the agenda and plan, so both are named
  const std::vector<CoordinatedEncounter> agenda = {enc};
  const EncounterPlan plan({type}, {});
  auto slot = encounters::computeLocalEligibility(agenda, 0.0, plan, w,
                                                  locations, nullptr);
  const auto out = encounters::goingAhead(std::move(slot), idsCarried(), w);
  REQUIRE(out.size() == 1);
  CHECK(out[0].eligible_on_every_rank == Ids{1, 3});
  const auto records = attendanceRecords(0, injected(out), {});
  REQUIRE(records.size() == 1);
  CHECK(records[0].attendees == Ids{1, 3});
}

TEST_CASE(
    "Encounters - someone asked by two is recorded where the injection left "
    "them") {
  // Person 3 is asked by both. Which encounter is later depends on the seed.
  WorldState w = worldOf(0, 9);
  EncounterType type;
  type.min_attendees = 2;
  const EncounterPlan plan({type}, {});
  CoordinatedEncounter low{}, high{};
  low.host_id = 1;
  low.venue_id = 11;
  low.encounter_type_id = type.type_id;
  low.participants = {1, 2, 3};
  high = low;
  high.host_id = 4;
  high.venue_id = 12;
  high.participants = {3, 4, 5};
  SerialEncounterExchange exchange;
  std::set<VenueId> left_at;
  for (uint64_t seed = 0; seed < 16; ++seed) {
    const auto agenda = encounters::DailyAgenda::build({low, high}, seed);
    std::vector<PersonLocation> locations(w.people.size());
    const auto going = encounters::goingAhead(
        encounters::computeLocalEligibility(agenda.slot(0), 0.0, plan, w,
                                            locations, nullptr),
        idsCarried(), w);
    encounters::injectGoingAhead(going, w, locations, exchange);
    const VenueId venue = locations[w.person_index.at(3)].venue_id;
    left_at.insert(venue);
    const auto records = attendanceRecords(0, injected(going), {});
    REQUIRE(records.size() == 2);
    CHECK(records[0].attendees == (venue == 11 ? Ids{1, 2, 3} : Ids{1, 2}));
    CHECK(records[1].attendees == (venue == 11 ? Ids{4, 5} : Ids{3, 4, 5}));
  }
  CHECK(left_at == std::set<VenueId>{11, 12});  // both orders came up
}

// ---------------------------------------------------------------------------
// The window
// ---------------------------------------------------------------------------

TEST_CASE(
    "Window - contacts are the others of the encounters a person attended") {
  const WorldState w = worldOf(0, 9);
  ContactWindow window;
  window.setRetention(10);
  window.add(record(5, 0, 1, {1, 2, 3}), w);
  window.add(record(6, 1, 1, {3, 4}), w);
  window.add(record(6, 2, 2, {3, 8}), w);
  CHECK(window.contactsOf(3, 0, 6, {1}) == Ids{1, 2, 4});
  CHECK(window.contactsOf(3, 0, 6, {1, 2}) == Ids{1, 2, 4, 8});
  CHECK(window.contactsOf(3, 0, 6, {2}) == Ids{8});
  CHECK(window.contactsOf(2, 0, 6, {1}) == Ids{1, 3});
  CHECK(window.contactsOf(9, 0, 6, {1, 2}).empty());
}

TEST_CASE("Window - a lookback keeps only the days it reaches") {
  const WorldState w = worldOf(0, 9);
  ContactWindow window;
  window.setRetention(10);
  window.add(record(2, 0, 1, {1, 2}), w);
  window.add(record(5, 0, 1, {1, 3}), w);
  window.add(record(8, 0, 1, {1, 4}), w);
  CHECK(window.contactsOf(1, 5, 8, {1}) == Ids{3, 4});
  CHECK(window.contactsOf(1, 6, 8, {1}) == Ids{4});
  CHECK(window.contactsOf(1, 0, 8, {1}) == Ids{2, 3, 4});
}

TEST_CASE("Window - only encounters with someone on this rank are stored") {
  const WorldState rank0 = worldOf(0, 4);
  ContactWindow window;
  window.setRetention(10);
  window.add(record(1, 0, 0, {6, 7}), rank0);
  CHECK(window.recordCount() == 0);
  window.add(record(1, 0, 0, {3, 7}), rank0);
  CHECK(window.recordCount() == 1);
  CHECK(window.contactsOf(3, 0, 1, {0}) == Ids{7});
  // A remote person has no reference here
  CHECK(window.contactsOf(7, 0, 1, {0}).empty());
}

TEST_CASE(
    "Window - records and references older than the retention are dropped on "
    "append") {
  const WorldState w = worldOf(0, 9);
  ContactWindow window;
  window.setRetention(3);
  window.add(record(1, 0, 0, {1, 2}), w);
  window.add(record(2, 0, 0, {1, 3}), w);
  CHECK(window.recordCount() == 2);
  // Day 8 forgets everything before day 5
  window.add(record(8, 0, 0, {1, 4}), w);
  CHECK(window.recordCount() == 1);
  CHECK(window.contactsOf(1, 0, 8, {0}) == Ids{4});
  // Between appends a lookup still refuses what is too old
  window.add(record(8, 1, 0, {5, 6}), w);
  CHECK(window.contactsOf(1, 0, 12, {0}).empty());
}

TEST_CASE(
    "Window - a lookback past the retention is told, but not before the run "
    "began") {
  ContactWindow window;
  window.setRetention(5);
  CHECK_FALSE(window.reachesPastRetention(0, 4));
  CHECK_FALSE(window.reachesPastRetention(-3, 4));  // nothing was lost
  CHECK_FALSE(window.reachesPastRetention(5, 10));
  CHECK(window.reachesPastRetention(4, 10));
  CHECK(window.reachesPastRetention(-1, 10));
}

TEST_CASE("Window - two ranks together hold what one rank holds") {
  const WorldState all = worldOf(0, 9);
  const WorldState a = worldOf(0, 4);
  const WorldState b = worldOf(5, 9);
  const std::vector<EncounterRecord> records = {
      record(3, 0, 1, {1, 6, 7}), record(3, 1, 1, {2, 3}),
      record(4, 0, 2, {4, 5, 9}), record(4, 2, 1, {0, 8})};
  ContactWindow one, ra, rb;
  for (auto* w : {&one, &ra, &rb}) w->setRetention(10);
  for (const auto& r : records) {
    one.add(r, all);
    ra.add(r, a);
    rb.add(r, b);
  }
  CHECK(one.stateHash(4) == (ra.stateHash(4) ^ rb.stateHash(4)));
  CHECK(one.stateHash(4) != 0);
  for (PersonId p = 0; p <= 9; ++p) {
    ContactWindow& owner = p <= 4 ? ra : rb;
    CHECK(owner.contactsOf(p, 0, 4, {1, 2}) == one.contactsOf(p, 0, 4, {1, 2}));
  }
  // Days past the retention leave the hash
  CHECK(one.stateHash(40) == 0);
}

TEST_CASE("Window - a checkpoint restores on a different split of the people") {
  const WorldState all = worldOf(0, 9);
  const WorldState a = worldOf(0, 4);
  const WorldState b = worldOf(5, 9);
  const WorldState c = worldOf(0, 2);  // a third split, three ranks
  const WorldState d = worldOf(3, 9);
  ContactWindow ra, rb;
  ra.setRetention(10);
  rb.setRetention(10);
  for (const auto& r : {record(3, 0, 1, {1, 6, 7}), record(4, 2, 1, {0, 8}),
                        record(4, 0, 2, {4, 5, 9})}) {
    ra.add(r, a);
    rb.add(r, b);
  }
  // Each shard holds its own records, and the one that spans both is in both
  std::vector<EncounterRecord> shards = ra.sortedRecords();
  const auto more = rb.sortedRecords();
  shards.insert(shards.end(), more.begin(), more.end());
  CHECK(shards.size() == 6);
  ContactWindow ref;
  ref.setRetention(10);
  for (const auto& r : {record(3, 0, 1, {1, 6, 7}), record(4, 2, 1, {0, 8}),
                        record(4, 0, 2, {4, 5, 9})})
    ref.add(r, all);
  ContactWindow rc, rd;
  rc.setRetention(10);
  rd.setRetention(10);
  for (const auto& r : shards) {
    rc.restore(r);
    rd.restore(r);
  }
  rc.finishRestore(c, 4);
  rd.finishRestore(d, 4);
  CHECK(rc.stateHash(4) != 0);
  CHECK(ref.stateHash(4) == (rc.stateHash(4) ^ rd.stateHash(4)));
  CHECK(rc.contactsOf(1, 0, 4, {1}) == ref.contactsOf(1, 0, 4, {1}));
  CHECK(rd.contactsOf(9, 0, 4, {2}) == ref.contactsOf(9, 0, 4, {2}));
}
