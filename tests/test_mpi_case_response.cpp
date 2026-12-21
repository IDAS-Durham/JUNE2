// Contact requests across ranks. A person's contacts through a network can be
// held by another rank, so the request must reach that rank, once, and the
// result must not depend on how many ranks there are.
#define DOCTEST_CONFIG_IMPLEMENT
#include "doctest.h"

#ifdef USE_MPI
#include <mpi.h>

#include <algorithm>
#include <memory>
#include <set>
#include <utility>
#include <vector>

#include "core/world_state.h"
#include "encounters/encounter_fixtures.h"
#include "epidemiology/disease.h"
#include "epidemiology/drug_manager.h"
#include "epidemiology/epidemiology.h"
#include "epidemiology/response_runner.h"
#include "loaders/disease_loader.h"
#include "parallel/domain_manager.h"
#include "simulation/encounters/encounter_exchange.h"
#include "simulation/encounters/eligibility.h"
#include "utils/deterministic_rng.h"
#include "utils/event_logging/event_logger.h"
#include "utils/mpi_utils.h"

using namespace june;

int main(int argc, char** argv) {
  MPI_Init(&argc, &argv);
  doctest::Context context;
  context.applyCommandLine(argc, argv);
  const int result = context.run();
  MPI_Finalize();
  return result;
}

namespace {

int rankOf() {
  int rank = 0;
  MPI_Comm_rank(MPI_COMM_WORLD, &rank);
  return rank;
}
int sizeOf() {
  int size = 1;
  MPI_Comm_size(MPI_COMM_WORLD, &size);
  return size;
}

// Ten people, person i on rank i % size. Person 0 has partners 1 to 5 in a
// network called "friends"; nobody else has any.
struct Rank {
  Disease disease =
      DiseaseLoader::loadFromYAML("tests/configs/simulator_disease.yaml");
  WorldState world;
  EventLogger logger;
  std::unique_ptr<Epidemiology> epi;
  std::unique_ptr<DrugManager> drugs;
  std::unique_ptr<ResponseRunner> runner;

  explicit Rank(const std::vector<PersonId>& partners_of_zero) {
    for (PersonId id = 0; id < 10; ++id) {
      if (id % sizeOf() != rankOf()) continue;
      auto& p = world.people.emplace_back();
      p.id = id;
      p.age = 30.0f;
      p.geo_unit_id = -1;
      p.network_meta_start = static_cast<uint32_t>(world.network_meta.size());
      if (id == 0) {
        world.network_meta.push_back(
            {0, 0, static_cast<uint32_t>(partners_of_zero.size())});
        world.network_partners = partners_of_zero;
        p.network_meta_count = 1;
      }
    }
    world.network_names = {"friends"};
    world.buildIndices();

    CaseResponseConfig config;
    DrugSpec drug;
    drug.name = "av";
    Regimen r;
    r.name = "course";
    r.days_to_effective = 1;
    r.days_to_waning = 5;
    r.days_to_finished = 5;
    drug.regimens.push_back(r);
    drug.treated_paths.resize(1);
    config.drugs.push_back(std::move(drug));
    ContactCategory category;
    category.name = "friends";
    ContactLink link;
    link.kind = ContactLink::Network;
    link.network = "friends";
    category.links.push_back(link);
    config.contact_categories.push_back(category);
    ResponseSpec response;
    response.name = "offer";
    response.enters = {disease.getSymptomId("mild")};
    response.contact_category = 0;
    response.drug_index = 0;
    response.regimen_index = 0;
    response.priority = 1;
    config.responses.push_back(response);
    drugs = std::make_unique<DrugManager>(std::move(config));
    epi = std::make_unique<Epidemiology>(world, &disease, &logger);
    runner = std::make_unique<ResponseRunner>(*drugs, *epi, world, disease, 7);
    epi->setResponseRunner(runner.get());
    runner->setRankOf([](PersonId id) { return id % sizeOf(); });
    runner->resolveContacts();
  }

  void enterMild(PersonId id) {
    const std::vector<std::pair<double, uint16_t>> t = {
        {0.0, disease.getSymptomId("exposed")},
        {1.0, disease.getSymptomId("mild")}};
    if (world.getPerson(id)) runner->onEnter(id, t, 1);
  }
};

// Twelve people, person i on rank i % size, registered to workplaces for the
// activity "work". Workplace 100 holds 0 2 4 6 7, 101 holds 1 3 5 8, 102 holds
// 9 and 10, and person 11 has none. Workplace v is owned by rank v % size, so
// most members are on other ranks than their workplace.
struct Work {
  Disease disease =
      DiseaseLoader::loadFromYAML("tests/configs/simulator_disease.yaml");
  WorldState world;
  EventLogger logger;
  std::unique_ptr<Epidemiology> epi;
  std::unique_ptr<DrugManager> drugs;
  std::unique_ptr<ResponseRunner> runner;

  explicit Work(int max_group_size) {
    world.activity_names = {"work"};
    world.venue_type_names = {"office"};
    const std::vector<std::vector<PersonId>> venues = {
        {0, 2, 4, 6, 7}, {1, 3, 5, 8}, {9, 10}};
    std::vector<VenueId> venue_of(12, -1);
    for (size_t v = 0; v < venues.size(); ++v) {
      world.setGlobalVenueType(100 + static_cast<VenueId>(v), 0);
      for (const PersonId id : venues[v]) venue_of[id] = 100 + (VenueId)v;
    }
    for (PersonId id = 0; id < 12; ++id) {
      if (id % sizeOf() != rankOf()) continue;
      auto& p = world.people.emplace_back();
      p.id = id;
      p.age = 30.0f;
      p.geo_unit_id = -1;
      p.activity_meta_start = static_cast<uint32_t>(world.activity_meta.size());
      if (venue_of[id] < 0) continue;
      Person::ActivityMeta meta;
      meta.activity_index = 0;
      meta.venue_start = static_cast<uint32_t>(world.activity_venues.size());
      meta.venue_count = 1;
      world.activity_meta.push_back(meta);
      world.activity_venues.push_back({venue_of[id], 0});
      p.activity_meta_count = 1;
    }
    world.buildIndices();

    CaseResponseConfig config;
    DrugSpec drug;
    drug.name = "av";
    Regimen r;
    r.name = "course";
    r.days_to_effective = 1;
    r.days_to_waning = 5;
    r.days_to_finished = 5;
    drug.regimens.push_back(r);
    drug.treated_paths.resize(1);
    config.drugs.push_back(std::move(drug));
    ContactCategory category;
    category.name = "colleagues";
    ContactLink link;
    link.activity = "work";
    link.max_group_size = max_group_size;
    category.links.push_back(link);
    config.contact_categories.push_back(category);
    ResponseSpec response;
    response.name = "offer";
    response.enters = {disease.getSymptomId("mild")};
    response.contact_category = 0;
    response.drug_index = 0;
    response.regimen_index = 0;
    response.priority = 1;
    config.responses.push_back(response);
    drugs = std::make_unique<DrugManager>(std::move(config));
    epi = std::make_unique<Epidemiology>(world, &disease, &logger);
    runner = std::make_unique<ResponseRunner>(*drugs, *epi, world, disease, 7);
    epi->setResponseRunner(runner.get());
    runner->setRankOf([](PersonId id) { return id % sizeOf(); });
    runner->setVenueRankOf([](VenueId v) { return v % sizeOf(); });
    runner->resolveContacts();
  }

  void enterMild(PersonId id) {
    const std::vector<std::pair<double, uint16_t>> t = {
        {0.0, disease.getSymptomId("exposed")},
        {1.0, disease.getSymptomId("mild")}};
    if (world.getPerson(id)) runner->onEnter(id, t, 1);
  }

  // Everyone who holds a course, wherever they live, in ascending order
  std::vector<PersonId> everyoneOffered() const {
    std::vector<int32_t> mine;
    for (const Person& p : world.people)
      if (p.drug_courses) mine.push_back(p.id);
    std::vector<int32_t> all(12, 0);
    for (const int32_t id : mine) all[id] = 1;
    MPI_Allreduce(MPI_IN_PLACE, all.data(), 12, MPI_INT32_T, MPI_MAX,
                  MPI_COMM_WORLD);
    std::vector<PersonId> out;
    for (PersonId id = 0; id < 12; ++id)
      if (all[id]) out.push_back(id);
    return out;
  }
};

// Thirty people, person i on rank i % size, and a drug with a stock. One
// response gives it to anyone who enters mild, and waits `wait` days.
struct Pile {
  Disease disease =
      DiseaseLoader::loadFromYAML("tests/configs/simulator_disease.yaml");
  WorldState world;
  EventLogger logger;
  std::unique_ptr<Epidemiology> epi;
  std::unique_ptr<DrugManager> drugs;
  std::unique_ptr<ResponseRunner> runner;
  static constexpr int kPeople = 30;

  Pile(int64_t initial, int64_t resupply, int every, int wait) {
    for (PersonId id = 0; id < kPeople; ++id) {
      if (id % sizeOf() != rankOf()) continue;
      auto& p = world.people.emplace_back();
      p.id = id;
      p.age = 30.0f;
      p.geo_unit_id = -1;
    }
    world.buildIndices();
    CaseResponseConfig config;
    DrugSpec drug;
    drug.name = "av";
    Regimen r;
    r.name = "course";
    r.days_to_effective = 1;
    r.days_to_waning = 5;
    r.days_to_finished = 5;
    drug.regimens.push_back(r);
    drug.treated_paths.resize(1);
    drug.stock = DrugStock{initial, resupply, every, {0}};
    config.drugs.push_back(std::move(drug));
    ResponseSpec response;
    response.name = "give";
    response.enters = {disease.getSymptomId("mild")};
    response.drug_index = 0;
    response.regimen_index = 0;
    response.priority = 1;
    response.max_wait_days = wait;
    config.responses.push_back(response);
    drugs = std::make_unique<DrugManager>(std::move(config));
    epi = std::make_unique<Epidemiology>(world, &disease, &logger);
    runner = std::make_unique<ResponseRunner>(*drugs, *epi, world, disease, 7);
    epi->setResponseRunner(runner.get());
  }

  void enterMild(PersonId id) {
    const std::vector<std::pair<double, uint16_t>> t = {
        {0.0, disease.getSymptomId("exposed")},
        {1.0, disease.getSymptomId("mild")}};
    if (world.getPerson(id)) runner->onEnter(id, t, 1);
  }

  std::set<PersonId> served() const {
    std::vector<int32_t> all(kPeople, 0);
    for (const Person& p : world.people)
      if (p.drug_courses) all[p.id] = 1;
    MPI_Allreduce(MPI_IN_PLACE, all.data(), kPeople, MPI_INT32_T, MPI_MAX,
                  MPI_COMM_WORLD);
    std::set<PersonId> out;
    for (PersonId id = 0; id < kPeople; ++id)
      if (all[id]) out.insert(id);
    return out;
  }
};

// The n people of `ids` with the lowest keys in the cell (tier 0, day)
std::set<PersonId> lowest(const std::vector<PersonId>& ids, size_t n, int day) {
  std::vector<std::pair<uint64_t, PersonId>> keyed;
  for (const PersonId id : ids)
    keyed.push_back({ResponseRunner::stockKey(7, id, 0, 0, day), id});
  std::sort(keyed.begin(), keyed.end());
  std::set<PersonId> out;
  for (size_t i = 0; i < n; ++i) out.insert(keyed[i].second);
  return out;
}

}  // namespace

TEST_CASE("A pile that runs out serves the same people at any rank count") {
  Pile pile(11, 0, 0, 0);
  pile.runner->beginDay(5);
  std::vector<PersonId> everyone;
  for (PersonId id = 0; id < Pile::kPeople; ++id) {
    everyone.push_back(id);
    pile.enterMild(id);
  }
  pile.runner->runDailyPass(5);
  CHECK(pile.served() == lowest(everyone, 11, 5));
  CHECK(pile.runner->stockLevel(0) == 0);
  int64_t expired = pile.runner->counters().responses[0].expired_no_stock;
  MPI_Allreduce(MPI_IN_PLACE, &expired, 1, MPI_INT64_T, MPI_SUM,
                MPI_COMM_WORLD);
  CHECK(expired == 19);
}

TEST_CASE("Waiting requests are served oldest first at any rank count") {
  Pile pile(0, 4, 3, 10);
  std::vector<PersonId> first, second;
  for (PersonId id = 0; id < 10; ++id) first.push_back(id);
  for (PersonId id = 10; id < 20; ++id) second.push_back(id);
  for (int d = 1; d <= 6; ++d) {
    pile.runner->beginDay(d);
    if (d == 1)
      for (const PersonId id : first) pile.enterMild(id);
    if (d == 2)
      for (const PersonId id : second) pile.enterMild(id);
    pile.runner->runDailyPass(d);
    if (d == 2) CHECK(pile.served().empty());
    if (d == 3) CHECK(pile.served() == lowest(first, 4, 1));
  }
  CHECK(pile.served() == lowest(first, 8, 1));
}

TEST_CASE("Contact requests reach the rank that holds the contact, once") {
  Rank rank({1, 2, 3, 4, 5});
  rank.runner->beginDay(5);
  rank.enterMild(0);
  rank.runner->runDailyPass(5);
  // Wherever they live, persons 1 to 5 each got one course, and no one else
  for (const Person& p : rank.world.people)
    CHECK((p.drug_courses != nullptr) == (p.id >= 1 && p.id <= 5));
  int64_t courses = 0, offered = 0;
  for (const Person& p : rank.world.people) courses += p.drug_courses ? 1 : 0;
  offered = rank.runner->counters().responses[0].contacts_offered;
  MPI_Allreduce(MPI_IN_PLACE, &courses, 1, MPI_INT64_T, MPI_SUM,
                MPI_COMM_WORLD);
  MPI_Allreduce(MPI_IN_PLACE, &offered, 1, MPI_INT64_T, MPI_SUM,
                MPI_COMM_WORLD);
  CHECK(courses == 5);
  CHECK(offered == 5);
  CHECK(rank.runner->outboxSize() == 0);
}

TEST_CASE("A contact no rank holds stops every rank with the same message") {
  Rank rank({1, 2, 77});
  rank.runner->beginDay(5);
  rank.enterMild(0);
  std::string message;
  try {
    rank.runner->runDailyPass(5);
  } catch (const std::runtime_error& e) {
    message = e.what();
  }
  CHECK(message.find("no rank holds") != std::string::npos);
  // The same text everywhere: compare its hash across ranks
  int64_t h = static_cast<int64_t>(hash_name(message) >> 2);
  int64_t lo = h, hi = h;
  MPI_Allreduce(MPI_IN_PLACE, &lo, 1, MPI_INT64_T, MPI_MIN, MPI_COMM_WORLD);
  MPI_Allreduce(MPI_IN_PLACE, &hi, 1, MPI_INT64_T, MPI_MAX, MPI_COMM_WORLD);
  CHECK(lo == hi);
}

TEST_CASE("A workplace is offered to the same people at any rank count") {
  Work w(10);
  w.runner->beginDay(5);
  w.enterMild(0);
  w.runner->runDailyPass(5);
  CHECK(w.everyoneOffered() == std::vector<PersonId>{2, 4, 6, 7});
  int64_t offered = w.runner->counters().responses[0].contacts_offered;
  MPI_Allreduce(MPI_IN_PLACE, &offered, 1, MPI_INT64_T, MPI_SUM,
                MPI_COMM_WORLD);
  CHECK(offered == 4);
}

TEST_CASE("Two index cases in different workplaces, one in none") {
  Work w(10);
  w.runner->beginDay(5);
  w.enterMild(3);
  w.enterMild(10);
  w.enterMild(11);  // registered nowhere: nobody to offer
  w.runner->runDailyPass(5);
  CHECK(w.everyoneOffered() == std::vector<PersonId>{1, 5, 8, 9});
}

TEST_CASE("A workplace over max_group_size stops every rank with one message") {
  std::string message;
  try {
    Work w(4);  // workplace 100 holds five
  } catch (const std::runtime_error& e) {
    message = e.what();
  }
  CHECK(message.find("venue 100 holds 5 people") != std::string::npos);
  CHECK(message.find("max_group_size 4") != std::string::npos);
  int64_t h = static_cast<int64_t>(hash_name(message) >> 2);
  int64_t lo = h, hi = h;
  MPI_Allreduce(MPI_IN_PLACE, &lo, 1, MPI_INT64_T, MPI_MIN, MPI_COMM_WORLD);
  MPI_Allreduce(MPI_IN_PLACE, &hi, 1, MPI_INT64_T, MPI_MAX, MPI_COMM_WORLD);
  CHECK(lo == hi);
}

// Routine testing: sixty people, person i on rank i % size, all in the group of
// a response that reaches each of them once every five days. Whatever the rank
// count, each person is reached on the day the hash gives, once.
struct Routine {
  Disease disease =
      DiseaseLoader::loadFromYAML("tests/configs/simulator_disease.yaml");
  WorldState world;
  EventLogger logger;
  std::unique_ptr<Epidemiology> epi;
  std::unique_ptr<DrugManager> drugs;
  std::unique_ptr<ResponseRunner> runner;

  explicit Routine(bool same_day) {
    for (PersonId id = 0; id < 60; ++id) {
      if (id % sizeOf() != rankOf()) continue;
      auto& p = world.people.emplace_back();
      p.id = id;
      p.age = 30.0f;
      p.geo_unit_id = -1;
    }
    world.buildIndices();
    CaseResponseConfig config;
    DrugSpec drug;
    drug.name = "av";
    Regimen r;
    r.name = "course";
    r.days_to_effective = 1;
    r.days_to_waning = 1;
    r.days_to_finished = 1;
    drug.regimens.push_back(r);
    drug.treated_paths.resize(1);
    config.drugs.push_back(std::move(drug));
    ResponseSpec response;
    response.name = "routine";
    response.every_days = 5;
    response.same_day = same_day;
    response.group = true;
    response.drug_index = 0;
    response.regimen_index = 0;
    response.priority = 1;
    config.responses.push_back(response);
    drugs = std::make_unique<DrugManager>(std::move(config));
    epi = std::make_unique<Epidemiology>(world, &disease, &logger);
    runner = std::make_unique<ResponseRunner>(*drugs, *epi, world, disease, 7);
    epi->setResponseRunner(runner.get());
    runner->setRankOf([](PersonId id) { return id % sizeOf(); });
    runner->resolveContacts();
    // The second course replaces the first, so each person's first start day
    // is read at the end of the first period
    for (int day = 0; day < 10; ++day) {
      runner->beginDay(day);
      runner->runDailyPass(day);
      if (day == 4)
        for (const Person& p : world.people)
          first.push_back(p.drug_courses->courses.front().start_day);
    }
  }
  std::vector<double> first;  // in world.people order
};

TEST_CASE(
    "Routine testing reaches each person on their day at any rank count") {
  Routine r(false);
  int64_t mine = 0;
  for (size_t i = 0; i < r.world.people.size(); ++i) {
    const Person& p = r.world.people[i];
    REQUIRE(p.drug_courses);
    const int day = ResponseRunner::routineDay(7, "routine", p.id, 5);
    CHECK(r.first[i] == day + 1.0);
    CHECK(p.drug_courses->courses.front().start_day == day + 6.0);
    ++mine;
  }
  MPI_Allreduce(MPI_IN_PLACE, &mine, 1, MPI_INT64_T, MPI_SUM, MPI_COMM_WORLD);
  CHECK(mine == 60);
  int64_t triggered = r.runner->counters().responses[0].triggered;
  MPI_Allreduce(MPI_IN_PLACE, &triggered, 1, MPI_INT64_T, MPI_SUM,
                MPI_COMM_WORLD);
  CHECK(triggered == 120);
  // The people reached each day, added up over the ranks, are the people the
  // hash puts on that day, whatever the rank count
  std::vector<int64_t> reached(5, 0), expected(5, 0);
  for (const double start : r.first) ++reached[static_cast<size_t>(start) - 1];
  MPI_Allreduce(MPI_IN_PLACE, reached.data(), 5, MPI_INT64_T, MPI_SUM,
                MPI_COMM_WORLD);
  for (PersonId id = 0; id < 60; ++id)
    ++expected[static_cast<size_t>(
        ResponseRunner::routineDay(7, "routine", id, 5))];
  CHECK(reached == expected);
}

TEST_CASE("Routine testing with same_day reaches everyone on the first day") {
  Routine r(true);
  for (size_t i = 0; i < r.world.people.size(); ++i) {
    CHECK(r.first[i] == 1.0);
    CHECK(r.world.people[i].drug_courses->courses.front().start_day == 6.0);
  }
}

// Two encounters of one slot and type differ only by host. The exchange must
// never add one encounter's people to another's.
namespace {

// People 0 to 59, each on rank id % size
WorldState spreadWorld() {
  WorldState world;
  for (PersonId id = 0; id < 60; ++id) {
    if (id % sizeOf() != rankOf()) continue;
    world.people.emplace_back().id = id;
  }
  world.buildIndices();
  return world;
}

// The production exchange over a domain manager of this rank
struct RankExchange {
  explicit RankExchange(WorldState& world) : manager(world, config) {
    manager.setMPI(rankOf(), sizeOf());
    exchange = makeEncounterExchange(&manager);
  }
  Config config;
  DomainManager manager;
  std::unique_ptr<EncounterExchange> exchange;
};

CoordinatedEncounter encounterOf(PersonId host,
                                 std::vector<PersonId> participants) {
  CoordinatedEncounter enc{};
  enc.host_id = host;
  enc.participants = std::move(participants);
  return enc;
}

// The encounters this rank holds, those with a participant here, and for each
// the participants here, all eligible. held points into agenda and types, so
// a Slot is never copied.
struct Slot {
  Slot(const WorldState& world,
       const std::vector<std::pair<CoordinatedEncounter, int>>& all) {
    // Reserved up front so the pointers held takes stay valid
    agenda.reserve(all.size());
    types.reserve(all.size());
    for (const auto& [enc, min_attendees] : all) {
      std::vector<size_t> eligible_indices;
      for (PersonId id : enc.participants) {
        const auto it = world.person_index.find(id);
        if (it != world.person_index.end())
          eligible_indices.push_back(it->second);
      }
      if (eligible_indices.empty()) continue;
      agenda.push_back(enc);
      types.push_back(encounter_fixtures::encounterTypeNeeding(min_attendees));
      held.push_back(
          {&agenda.back(), &types.back(), std::move(eligible_indices)});
    }
  }
  Slot(const Slot&) = delete;
  Slot& operator=(const Slot&) = delete;

  std::vector<CoordinatedEncounter> agenda;
  std::vector<EncounterType> types;
  std::vector<encounters::EncounterEligibility> held;
};

// The going-ahead encounters of the slot hosted by host
std::vector<encounters::GoingAheadEncounter> goingAheadOf(
    const Slot& slot, const encounters::GlobalEligibility& global,
    const WorldState& world, PersonId host) {
  std::vector<encounters::GoingAheadEncounter> out;
  for (auto& going : encounters::goingAhead(slot.held, global, world))
    if (going.encounter->host_id == host) out.push_back(std::move(going));
  return out;
}

// Whether this rank holds an encounter of host
bool holds(const Slot& slot, PersonId host) {
  for (const auto& ee : slot.held)
    if (ee.encounter->host_id == host) return true;
  return false;
}

}  // namespace

TEST_CASE("Two cross rank encounters of one slot keep their own people") {
  // Host 0 needs all of 0 to 5. Host 6 needs four of 6, 7 and 8, so it falls
  // short. Merged, nine would be eligible for each and both would go ahead.
  WorldState world = spreadWorld();
  const Slot slot(world, {{encounterOf(0, {0, 1, 2, 3, 4, 5}), 6},
                          {encounterOf(6, {6, 7, 8}), 4}});
  RankExchange ranks(world);

  for (const bool want_ids : {false, true}) {
    const auto global = encounters::exchangeGlobalEligibility(
        slot.held, world, want_ids, *ranks.exchange);
    CHECK(goingAheadOf(slot, global, world, 6).empty());
    const auto going = goingAheadOf(slot, global, world, 0);
    if (!holds(slot, 0)) {
      CHECK(going.empty());
      continue;
    }
    REQUIRE(going.size() == 1);
    if (want_ids)
      CHECK(going[0].eligible_on_every_rank ==
            std::vector<PersonId>{0, 1, 2, 3, 4, 5});
  }
}

TEST_CASE("An encounter on one rank ignores a cross rank one of its slot") {
  // Host 30's people are all on rank 0 at one, two or three ranks, so it is
  // not exchanged. It must still be judged on its own three, not on the six
  // the exchange reports for host 0's encounter of the same slot and type.
  WorldState world = spreadWorld();
  const Slot slot(world, {{encounterOf(0, {0, 1, 2, 3, 4, 5}), 6},
                          {encounterOf(30, {30, 36, 42}), 4}});
  RankExchange ranks(world);

  for (const bool want_ids : {false, true}) {
    const auto global = encounters::exchangeGlobalEligibility(
        slot.held, world, want_ids, *ranks.exchange);
    CHECK(goingAheadOf(slot, global, world, 30).empty());
    CHECK(goingAheadOf(slot, global, world, 0).size() ==
          (holds(slot, 0) ? 1u : 0u));
  }
}

#else
int main() { return 0; }
#endif

// A coordinated encounter of people 0 to 5, spread over the ranks, that needs
// all six. No rank holds six, so it can only go ahead on the global count.
TEST_CASE("A cross rank encounter meets its threshold on the global count") {
  WorldState world;
  for (PersonId id = 0; id < 10; ++id) {
    if (id % sizeOf() != rankOf()) continue;
    world.people.emplace_back().id = id;
  }
  world.buildIndices();
  CoordinatedEncounter enc{};
  enc.participants = {0, 1, 2, 3, 4, 5};
  const EncounterType type = encounter_fixtures::encounterTypeNeeding(6);
  encounters::EncounterEligibility ee{&enc, &type, {}};
  for (PersonId id : enc.participants) {
    const auto it = world.person_index.find(id);
    if (it != world.person_index.end())
      ee.eligible_indices.push_back(it->second);
  }
  const bool spread = sizeOf() > 1;
  if (spread)
    CHECK(static_cast<int>(ee.eligible_indices.size()) < type.min_attendees);

  RankExchange ranks(world);
  const auto off = encounters::exchangeGlobalEligibility({ee}, world, false,
                                                         *ranks.exchange);
  CHECK(off.ids.empty());
  CHECK(encounters::goingAhead({ee}, off, world).size() == 1);

  const auto on = encounters::exchangeGlobalEligibility({ee}, world, true,
                                                        *ranks.exchange);
  if (spread) {
    REQUIRE(on.ids.count(encounterKey(enc)) == 1);
    CHECK(on.ids.at(encounterKey(enc)) ==
          std::vector<PersonId>{0, 1, 2, 3, 4, 5});
  }
  const auto going = encounters::goingAhead({ee}, on, world);
  REQUIRE(going.size() == 1);
  CHECK(going[0].eligible_on_every_rank ==
        std::vector<PersonId>{0, 1, 2, 3, 4, 5});
}
