// The response runner: gates, delays, cooldowns, requests served in an order
// the data fixes, the `enters` trigger, treated paths on the onset day and at
// infection, and the file that declares responses.

#include <yaml-cpp/yaml.h>

#include <algorithm>
#include <cmath>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "core/world_state.h"
#include "doctest.h"
#include "epidemiology/disease.h"
#include "epidemiology/drug_manager.h"
#include "epidemiology/epidemiology.h"
#include "epidemiology/infection_seed.h"
#include "epidemiology/response_runner.h"
#include "epidemiology/vaccination_allocation.h"
#include "loaders/case_response_loader.h"
#include "loaders/disease_loader.h"
#include "simulation/simulator.h"
#include "simulator_fixtures.h"
#include "test_utils.h"
#include "transmission_fixtures.h"
#include "utils/event_logging/event_logger.h"

using namespace june;

namespace {

using Transitions = std::vector<std::pair<double, uint16_t>>;

// exposed 2 days, then: plain = mild 5 then recovered; hospital = mild 2,
// hospitalised 3, mild 4 (the second mild), recovered. Times for "hospital":
// exposed 0, mild 2, hospitalised 4, mild 7, recovered 11.
std::string diseaseYaml() {
  const auto stage = [](const char* tag, double days, bool onset = false) {
    return std::string("        - symptom_tag: ") + tag +
           "\n          completion_time: {type: constant, value: " +
           std::to_string(days) + "}\n" +
           (onset ? "          onset: true\n" : "");
  };
  const auto trajectory = [&](const char* key, double probability,
                              const std::string& stages,
                              const char* height = "1.0") {
    return std::string("    - selection_key: ") + key +
           "\n      probability: " + std::to_string(probability) +
           "\n      severity: 0.0\n      test_height: " + height +
           "\n      stages:\n" + stages;
  };
  return std::string(R"(disease:
  name: response_test
  settings:
    fatality_stage: [{name: dead_home}]
    recovered_stage: [{name: recovered}]
    hospitalised_stage: [{name: hospitalised}]
  symptom_tags:
    - {name: recovered, value: -2}
    - {name: healthy, value: -1}
    - {name: exposed, value: 0}
    - {name: mild, value: 2}
    - {name: hospitalised, value: 3}
    - {name: dead_home, value: 4}
  trajectories:
)") +
         trajectory("plain", 0.5,
                    stage("exposed", 2) + stage("mild", 5, true) +
                        stage("recovered", 0)) +
         trajectory("hospital", 0.5,
                    stage("exposed", 2) + stage("mild", 2, true) +
                        stage("hospitalised", 3) + stage("mild", 4) +
                        stage("recovered", 0),
                    "0.5") +
         R"(  transmission:
    mode: Stage-Driven
    modes:
    - {name: respiratory, mode_transmissibility_multiplier: 1.0}
    stage_curves:
      respiratory:
        exposed: {type: constant, value: 0.1}
        mild: {type: constant, value: 0.3}
        hospitalised: {type: constant, value: 0.4}
        recovered: {type: constant, value: 0.0}
        dead_home: {type: constant, value: 0.0}
  immunity: {level: 0.0, waning_rate: 0.001}
)";
}

Regimen regimen(const std::string& name, int drug, int index, double onset,
                double finished) {
  Regimen r;
  r.name = name;
  r.drug_index = drug;
  r.regimen_index = index;
  r.days_to_onset = onset;
  r.days_to_effective = onset;
  r.days_to_waning = finished;
  r.days_to_finished = finished;
  return r;
}

ResponseGate gate(double probability, int days_after = 0) {
  ResponseGate g;
  g.probability.rows.push_back({{}, probability});
  g.days_after = days_after;
  return g;
}

ResponseSpec response(const std::string& name, std::vector<uint16_t> enters,
                      std::vector<ResponseGate> gates, int priority,
                      int cooldown = 0, int drug = 0, int regimen_index = 0) {
  ResponseSpec r;
  r.name = name;
  r.enters = std::move(enters);
  r.gates = std::move(gates);
  r.priority = priority;
  r.cooldown_days = cooldown;
  r.drug_index = drug;
  r.regimen_index = regimen_index;
  return r;
}

// A world of `n` people who need nothing but an id, an age and a place in the
// index, a disease, an Epidemiology and a runner over a config built by the
// test. The config's drugs are indexed as the test builds them.
struct Setup {
  ScopedTestFiles files{"june_response_runner"};
  Disease disease;
  WorldState world;
  EventLogger logger;
  std::unique_ptr<Epidemiology> epi;
  std::unique_ptr<DrugManager> drugs;
  std::unique_ptr<ResponseRunner> runner;
  std::vector<ContactCategory> categories;
  std::vector<TestSpec> tests;
  int history_days = 0;
  std::optional<DrugStock> stock;
  // A second drug, index 1, for tests of two courses on one person
  std::optional<DrugSpec> second_drug;

  explicit Setup(int people = 20)
      : disease(DiseaseLoader::loadFromYAML(
            files.write("disease.yaml", diseaseYaml()).string())) {
    for (int i = 0; i < people; ++i) {
      auto& p = world.people.emplace_back();
      p.id = i;
      p.age = 30.0f;
      p.sex = Sex::MALE;
      p.geo_unit_id = -1;
    }
    world.buildIndices();
  }

  uint16_t id(const char* tag) { return disease.getSymptomId(tag); }

  std::vector<TreatedRule> rules(const char* yaml) {
    return DiseaseLoader::parseTreatedPaths(YAML::Load(yaml), disease,
                                            "regimen 'test'");
  }

  // One drug whose regimens are `regimens`; `paths` parallels them
  void build(std::vector<Regimen> regimens,
             std::vector<std::vector<TreatedRule>> paths,
             std::vector<ResponseSpec> responses, uint64_t seed = 99) {
    CaseResponseConfig config;
    DrugSpec drug;
    drug.name = "av";
    drug.regimens = std::move(regimens);
    drug.treated_paths = std::move(paths);
    drug.treated_paths.resize(drug.regimens.size());
    drug.stock = stock;
    config.drugs.push_back(std::move(drug));
    if (second_drug) config.drugs.push_back(*second_drug);
    config.responses = std::move(responses);
    config.contact_categories = categories;
    config.tests = tests;
    config.contact_history_days = history_days;
    drugs = std::make_unique<DrugManager>(std::move(config));
    epi = std::make_unique<Epidemiology>(world, &disease, &logger);
    runner =
        std::make_unique<ResponseRunner>(*drugs, *epi, world, disease, seed);
    epi->setResponseRunner(runner.get());
  }

  std::unique_ptr<Infection> infect(Person& person, const char* key,
                                    double time, const char* start = "",
                                    double already_infected_days = 0.0) {
    return std::make_unique<Infection>(&disease, time, &person, 5,
                                       kNoTransmissionContext, &world, "", -1,
                                       key, start, already_infected_days);
  }

  // One day as the engine runs it: the replay up to midnight, then the pass
  void day(int d) {
    runner->beginDay(d);
    epi->updateInfectionStates(d + 1.0, {});
    runner->runDailyPass(d);
  }

  int started() const {
    int n = 0;
    for (const auto& p : world.people) n += p.drug_courses ? 1 : 0;
    return n;
  }
  double startDay(PersonId id) const {
    return world.people[static_cast<size_t>(id)]
        .drug_courses->courses.front()
        .start_day;
  }
  const ResponseRunner::Counters::PerResponse& stats(size_t r = 0) const {
    return runner->counters().responses.at(r);
  }
};

// The entry a person makes into `mild` on day 5, with no infection behind it
void triggerAll(Setup& s, std::vector<PersonId> order, int day = 5) {
  const Transitions t = {{0.0, s.id("exposed")}, {1.0, s.id("mild")}};
  s.runner->beginDay(day);
  for (PersonId p : order) s.runner->onEnter(p, t, 1);
}

bool has(const std::string& message, const std::string& text) {
  return message.find(text) != std::string::npos;
}

// Puts the people of `s` into households of the given sizes, in id order, as
// activity "residence". With `work_sites` > 0 each person is also registered to
// one of that many workplaces (by id) for activity "work". `reverse` lists each
// venue's subset members from the highest id down. Every venue is in
// geographical unit 0 and so is every person.
void addHouseholds(Setup& s, const std::vector<int>& sizes, int work_sites = 0,
                   bool reverse = false,
                   const std::vector<PersonId>& also_listed = {}) {
  WorldState& w = s.world;
  w.activity_names = {"residence", "work"};
  w.venue_type_names = {"home", "work"};
  w.geo_level_names = {"city"};
  GeographicalUnit unit;
  unit.id = 0;
  unit.name = "unit";
  unit.level_id = 0;
  unit.parent_id = -1;
  w.geo_units.push_back(unit);
  const auto addVenue = [&](VenueId id, uint8_t type,
                            const std::vector<PersonId>& members) {
    Venue v;
    v.id = id;
    v.type_id = type;
    v.geo_unit_id = 0;
    v.is_residence = type == 0;
    v.subset_start = static_cast<uint32_t>(w.subsets.size());
    v.subset_count = 1;
    Subset sub;
    sub.venue_id = id;
    sub.subset_index = 0;
    sub.subset_type_id = 0;
    sub.member_start = static_cast<uint32_t>(w.subset_members.size());
    sub.member_count = static_cast<uint32_t>(members.size());
    w.subset_members.insert(w.subset_members.end(), members.begin(),
                            members.end());
    w.subsets.push_back(sub);
    w.venues.push_back(v);
  };
  std::vector<VenueId> home(w.people.size()), work(w.people.size(), -1);
  VenueId next = 0;
  PersonId first = 0;
  for (const int size : sizes) {
    std::vector<PersonId> members;
    for (PersonId i = first; i < first + size; ++i) {
      members.push_back(i);
      home[static_cast<size_t>(i)] = next;
    }
    if (reverse) std::reverse(members.begin(), members.end());
    // Staff who live elsewhere show up in a venue's subsets
    if (next == 0)
      members.insert(members.end(), also_listed.begin(), also_listed.end());
    addVenue(next++, 0, members);
    first += size;
  }
  const VenueId first_work = next;
  for (int k = 0; k < work_sites; ++k) {
    std::vector<PersonId> members;
    for (const Person& p : w.people)
      if (p.id % work_sites == k) {
        members.push_back(p.id);
        work[static_cast<size_t>(p.id)] = next;
      }
    addVenue(next++, 1, members);
  }
  (void)first_work;
  for (Person& p : w.people) {
    p.geo_unit_id = 0;
    p.activity_meta_start = static_cast<uint32_t>(w.activity_meta.size());
    p.activity_meta_count = work_sites > 0 ? 2 : 1;
    const auto add = [&](int16_t activity, VenueId venue) {
      Person::ActivityMeta meta;
      meta.activity_index = activity;
      meta.venue_start = static_cast<uint32_t>(w.activity_venues.size());
      meta.venue_count = 1;
      w.activity_meta.push_back(meta);
      w.activity_venues.push_back({venue, 0});
    };
    add(0, home[static_cast<size_t>(p.id)]);
    if (work_sites > 0) add(1, work[static_cast<size_t>(p.id)]);
  }
  w.buildIndices();
}

SelectionCriterion criterion(const std::string& path, const std::string& op,
                             PropertyValue value) {
  SelectionCriterion c;
  c.property_path = path;
  c.operator_type = op;
  c.value = std::move(value);
  return c;
}

ContactCategory category(const std::string& name,
                         std::vector<std::string> activities) {
  ContactCategory c;
  c.name = name;
  for (auto& a : activities) {
    ContactLink link;
    link.activity = std::move(a);
    link.max_group_size = 1000;
    c.links.push_back(std::move(link));
  }
  return c;
}

ResponseSpec contactResponse(const std::string& name, uint16_t stage,
                             std::vector<ResponseGate> gates, int priority,
                             int cooldown = 0) {
  ResponseSpec r =
      response(name, {stage}, std::move(gates), priority, cooldown);
  r.contact_category = 0;
  return r;
}

}  // namespace

TEST_CASE("Response gates - the share that passes is the probability") {
  Setup s(20000);
  s.build({regimen("course", 0, 0, 0, 5)}, {},
          {response("one_gate", {s.id("mild")}, {gate(0.3)}, 1)});
  std::vector<PersonId> everyone;
  for (const auto& p : s.world.people) everyone.push_back(p.id);
  triggerAll(s, everyone);
  s.runner->runDailyPass(5);
  const double share = s.started() / 20000.0;
  CHECK(share == doctest::Approx(0.3).epsilon(0.05));
  CHECK(s.stats().triggered == 20000);
  CHECK(s.stats().failed_gate[0] == 20000 - s.started());
  CHECK(s.stats().courses_started == s.started());

  SUBCASE("two gates multiply") {
    Setup two(20000);
    two.build(
        {regimen("course", 0, 0, 0, 5)}, {},
        {response("two_gates", {two.id("mild")}, {gate(0.5), gate(0.4)}, 1)});
    triggerAll(two, everyone);
    two.runner->runDailyPass(5);
    // The second gate is decided a day later
    CHECK(two.started() == 0);
    two.runner->runDailyPass(6);
    CHECK(two.started() / 20000.0 == doctest::Approx(0.2).epsilon(0.05));
  }
}

TEST_CASE("Response gates - the same people pass in any order") {
  const auto passers = [](bool reverse) {
    Setup s(3000);
    s.build({regimen("course", 0, 0, 0, 5)}, {},
            {response("draws", {s.id("mild")}, {gate(0.5)}, 1)});
    std::vector<PersonId> order;
    for (const auto& p : s.world.people) order.push_back(p.id);
    if (reverse) std::reverse(order.begin(), order.end());
    triggerAll(s, order);
    s.runner->runDailyPass(5);
    std::set<PersonId> out;
    for (const auto& p : s.world.people)
      if (p.drug_courses) out.insert(p.id);
    return out;
  };
  const auto forward = passers(false);
  CHECK(!forward.empty());
  CHECK(forward == passers(true));
}

TEST_CASE("Response gates - a draw depends on the response name and the seed") {
  const auto passers = [](const char* name, uint64_t seed) {
    Setup s(2000);
    s.build({regimen("course", 0, 0, 0, 5)}, {},
            {response(name, {s.id("mild")}, {gate(0.5)}, 1)}, seed);
    std::vector<PersonId> order;
    for (const auto& p : s.world.people) order.push_back(p.id);
    triggerAll(s, order);
    s.runner->runDailyPass(5);
    std::set<PersonId> out;
    for (const auto& p : s.world.people)
      if (p.drug_courses) out.insert(p.id);
    return out;
  };
  CHECK(passers("alpha", 1) == passers("alpha", 1));
  CHECK(passers("alpha", 1) != passers("beta", 1));
  CHECK(passers("alpha", 1) != passers("alpha", 2));
}

TEST_CASE("Response gates - a table that leaves someone out stops startup") {
  Setup s(10);
  ResponseGate only_old;
  SelectionCriterion old;
  old.property_path = "age";
  old.operator_type = ">";
  old.value = 100;
  UptakeRow row;
  row.criteria.push_back(old);
  row.probability = 1.0;
  only_old.probability.rows.push_back(row);
  s.build({regimen("course", 0, 0, 0, 5)}, {},
          {response("leaves_out", {s.id("mild")}, {only_old}, 1)});
  std::string message;
  try {
    s.runner->resolveGates();
  } catch (const std::exception& e) {
    message = e.what();
  }
  CHECK(message.find("leaves_out") != std::string::npos);
  CHECK(message.find("person 0") != std::string::npos);
  CHECK(message.find("10 of 10") != std::string::npos);

  // A catch-all row at the end settles it
  Setup t(10);
  ResponseGate with_rest = only_old;
  with_rest.probability.rows.push_back({{}, 0.5});
  t.build({regimen("course", 0, 0, 0, 5)}, {},
          {response("covered", {t.id("mild")}, {with_rest}, 1)});
  CHECK_NOTHROW(t.runner->resolveGates());
}

TEST_CASE("Response gates - days_after 0 acts the next day") {
  const auto courseStart = [](std::vector<ResponseGate> gates,
                              int through_day) -> double {
    Setup s(1);
    s.build({regimen("course", 0, 0, 0, 5)}, {},
            {response("timing", {s.id("mild")}, std::move(gates), 1)});
    triggerAll(s, {0}, 5);
    for (int d = 5; d <= through_day; ++d) s.runner->runDailyPass(d);
    return s.world.people[0].drug_courses
               ? s.world.people[0].drug_courses->courses.front().start_day
               : -1.0;
  };
  // Triggered on day 5. The course starts on the first day it can act
  CHECK(courseStart({gate(1.0, 0)}, 5) == 6.0);
  CHECK(courseStart({gate(1.0, 1)}, 5) == 6.0);
  CHECK(courseStart({}, 5) == 6.0);
  // Three days after: nothing at the end of day 5 or 6, the course on day 8
  CHECK(courseStart({gate(1.0, 3)}, 6) == -1.0);
  CHECK(courseStart({gate(1.0, 3)}, 7) == 8.0);
  // Every step costs a day, so two steps of 0 take two days
  CHECK(courseStart({gate(1.0, 0), gate(1.0, 0)}, 5) == -1.0);
  CHECK(courseStart({gate(1.0, 0), gate(1.0, 0)}, 6) == 7.0);
  // And the floor is what the startup line reports
  CHECK(response("x", {}, {gate(1.0, 0), gate(1.0, 4)}, 1).minDaysToAction() ==
        5);
  CHECK(response("x", {}, {}, 1).minDaysToAction() == 1);
}

TEST_CASE("Response - a cooldown skips a person and counts it") {
  const auto run = [](int cooldown, bool* second_started, int64_t* skips) {
    Setup s(1);
    // A one day course, so a second request is not blocked by the first
    s.build({regimen("course", 0, 0, 0, 1)}, {},
            {response("again", {s.id("mild")}, {gate(1.0)}, 1, cooldown)});
    triggerAll(s, {0}, 5);
    s.runner->runDailyPass(5);
    triggerAll(s, {0}, 7);
    s.runner->runDailyPass(7);
    *second_started =
        s.world.people[0].drug_courses->courses.back().start_day == 8.0;
    *skips = s.stats().cooldown_skips;
  };
  bool second = false;
  int64_t skips = 0;
  run(5, &second, &skips);  // 2 days after the first request: skipped
  CHECK_FALSE(second);
  CHECK(skips == 1);
  run(2, &second, &skips);  // exactly 2 days: allowed
  CHECK(second);
  CHECK(skips == 0);
  run(0, &second, &skips);  // no cooldown
  CHECK(second);
  CHECK(skips == 0);
}

TEST_CASE("Response - the lower priority number is served first") {
  const auto winner = [](const char* first_name, const char* second_name,
                         int first_priority, int second_priority,
                         int64_t* blocked) {
    Setup s(1);
    // Two regimens of one drug: the first response gives 0, the second gives 1
    s.build({regimen("by_first", 0, 0, 0, 5), regimen("by_second", 0, 1, 0, 5)},
            {},
            {response(first_name, {s.id("mild")}, {gate(1.0)}, first_priority,
                      0, 0, 0),
             response(second_name, {s.id("mild")}, {gate(1.0)}, second_priority,
                      0, 0, 1)});
    triggerAll(s, {0});
    s.runner->runDailyPass(5);
    *blocked = s.stats(0).blocked_by_course + s.stats(1).blocked_by_course;
    return s.world.people[0].drug_courses->courses.front().regimen->name;
  };
  int64_t blocked = 0;
  CHECK(winner("a", "b", 1, 2, &blocked) == "by_first");
  CHECK(blocked == 1);
  CHECK(winner("a", "b", 2, 1, &blocked) == "by_second");
  // Renaming a response changes nothing about who wins
  CHECK(winner("z", "a", 1, 2, &blocked) == "by_first");
  CHECK(winner("z", "a", 2, 1, &blocked) == "by_second");
}

TEST_CASE("Response - a request is checked when it is served") {
  Setup s(1);
  s.build({regimen("course", 0, 0, 0, 5)}, {},
          {response("early", {s.id("mild")}, {gate(1.0)}, 1),
           response("late", {s.id("mild")}, {gate(1.0, 3)}, 2)});
  triggerAll(s, {0}, 5);
  s.runner->runDailyPass(5);  // "early" starts the course on day 6
  CHECK(s.stats(0).courses_started == 1);
  s.runner->runDailyPass(6);
  s.runner->runDailyPass(7);  // "late" is served now: the course is active
  CHECK(s.stats(1).blocked_by_course == 1);
  CHECK(s.stats(1).courses_started == 0);
  CHECK(s.world.people[0].drug_courses->courses.size() == 1);
}

TEST_CASE("Response - every course started is logged once, a blocked one never") {
  Setup s(2);
  // Two regimens of one drug, both asked for the same people the same day
  s.build({regimen("first", 0, 0, 0, 5), regimen("second", 0, 1, 0, 5)}, {},
          {response("a", {s.id("mild")}, {gate(1.0)}, 1, 0, 0, 0),
           response("b", {s.id("mild")}, {gate(1.0)}, 2, 0, 0, 1)});
  s.world.people[1].infection = s.infect(s.world.people[1], "plain", 3.0);
  triggerAll(s, {0, 1}, 5);
  s.runner->runDailyPass(5);
  const auto& rows = s.logger.getDrugCourseEvents();
  REQUIRE(rows.size() == 2);  // "b" is blocked by the course "a" started
  CHECK(s.stats(0).courses_started + s.stats(1).courses_started == 2);
  CHECK(s.stats(1).blocked_by_course == 2);
  for (const auto& row : rows) {
    CHECK(row.start_time == 6.0);  // the day after the response gave it
    CHECK(row.drug_id == 0);
    CHECK(row.regimen_id == 0);
    CHECK(row.response_id == 0);
    CHECK(row.infected == (row.person_id == 1 ? 1 : 0));
  }
}

TEST_CASE("Response - a dead person's request is dropped and counted") {
  Setup s(1);
  s.build({regimen("course", 0, 0, 0, 5)}, {},
          {response("slow", {s.id("mild")}, {gate(1.0, 3)}, 1)});
  triggerAll(s, {0}, 5);
  s.runner->runDailyPass(5);
  s.world.people[0].is_dead = true;
  s.runner->runDailyPass(6);
  s.runner->runDailyPass(7);
  CHECK(s.stats().dropped_dead == 1);
  CHECK(s.started() == 0);
}

TEST_CASE("Response - enters fires once per infection") {
  Setup s(2);
  // A path that enters mild twice, and hospitalised once
  s.build({regimen("course", 0, 0, 0, 1)}, {},
          {response("on_mild", {s.id("mild")}, {}, 1),
           response("on_either", {s.id("mild"), s.id("hospitalised")}, {}, 2),
           response("on_hospital", {s.id("hospitalised")}, {}, 3),
           response("on_exposed", {s.id("exposed")}, {}, 4)});
  Person& person = s.world.people[0];
  person.infection = s.infect(person, "hospital", 0.0);
  s.epi->trackInfection(person.id);
  for (int d = 0; d <= 12; ++d) s.day(d);
  CHECK_FALSE(person.infection);  // recovered on day 11
  CHECK(s.stats(0).triggered == 1);
  CHECK(s.stats(1).triggered == 1);
  CHECK(s.stats(2).triggered == 1);
  CHECK(s.stats(3).triggered == 1);  // the stage a person is placed in

  SUBCASE("a reinfection fires again") {
    person.infection = s.infect(person, "hospital", 20.0);
    s.epi->trackInfection(person.id);
    for (int d = 19; d <= 32; ++d) s.day(d);
    CHECK(s.stats(0).triggered == 2);
    CHECK(s.stats(1).triggered == 2);
    CHECK(s.stats(2).triggered == 2);
    CHECK(s.stats(3).triggered == 2);
  }
}

TEST_CASE("Response - enters acts on the day the stage is entered") {
  Setup s(1);
  s.build({regimen("course", 0, 0, 0, 20)}, {},
          {response("on_hospital", {s.id("hospitalised")}, {}, 1)});
  Person& person = s.world.people[0];
  person.infection = s.infect(person, "hospital", 0.0);
  s.epi->trackInfection(person.id);
  // Hospitalised from time 4.0: the transition is replayed in day 3, the course
  // starts on day 4
  for (int d = 0; d <= 3; ++d) s.day(d);
  REQUIRE(person.drug_courses);
  CHECK(person.drug_courses->courses.front().start_day == 4.0);
}

TEST_CASE("Response - a seed placed in a later stage fires on its seed day") {
  Setup s(1);
  s.build({regimen("course", 0, 0, 0, 20)}, {},
          {response("on_mild", {s.id("mild")}, {}, 1)});
  Person& person = s.world.people[0];
  // Either path has mild as its second stage, so the seed starts there
  person.infection = s.infect(person, "", 3.0, "mild");
  REQUIRE(person.infection->getTrajectory().transitions.front() ==
          std::make_pair(3.0, s.id("mild")));
  s.epi->trackInfection(person.id);
  s.day(3);
  CHECK(s.stats().triggered == 1);
  REQUIRE(person.drug_courses);
  CHECK(person.drug_courses->courses.front().start_day == 4.0);
}

namespace {

const char* kHospitalRule = R"(
- if_in: hospitalised
  then:
    - {stage: mild, completion_time: {type: constant, value: 8}}
    - {stage: recovered}
)";

// A person in the "hospital" path, who is in hospital from time 4
void expectLongerStay(const Person& person) {
  const auto& t = person.infection->getTrajectory().transitions;
  REQUIRE(t.size() == 5);
  CHECK(t[3].first == 7.0);   // the stage after hospital is still entered then
  CHECK(t[4].first == 15.0);  // and lasts 8 days instead of 4
}

}  // namespace

TEST_CASE("Response - a treated path is applied on the onset day") {
  Setup s(1);
  // Onset 1 day after the course starts: it starts on day 4, acts at time 5
  s.build({regimen("course", 0, 0, 1, 20)}, {{s.rules(kHospitalRule)}},
          {response("on_hospital", {s.id("hospitalised")}, {}, 1)});
  Person& person = s.world.people[0];
  person.infection = s.infect(person, "hospital", 0.0);
  s.epi->trackInfection(person.id);
  for (int d = 0; d <= 3; ++d) s.day(d);
  // The course has started but has not reached its onset
  REQUIRE(person.drug_courses);
  CHECK(person.infection->getTrajectory().transitions.back().first == 11.0);
  CHECK(s.logger.getTreatedPathCount() == 0);
  s.day(4);
  expectLongerStay(person);
  CHECK(s.logger.getTreatedPathCount() == 1);
  CHECK(s.runner->counters().paths_applied_at_onset == 1);
  // It is not applied a second time
  for (int d = 5; d <= 10; ++d) s.day(d);
  CHECK(s.logger.getTreatedPathCount() == 1);
}

TEST_CASE("Response - an onset of zero days applies in the same pass") {
  Setup s(1);
  s.build({regimen("course", 0, 0, 0, 20)}, {{s.rules(kHospitalRule)}},
          {response("on_hospital", {s.id("hospitalised")}, {}, 1)});
  Person& person = s.world.people[0];
  person.infection = s.infect(person, "hospital", 0.0);
  s.epi->trackInfection(person.id);
  for (int d = 0; d <= 3; ++d) s.day(d);
  expectLongerStay(person);
  CHECK(s.runner->counters().paths_applied_at_onset == 1);
}

TEST_CASE("Response - a person who recovers before the onset is not changed") {
  Setup s(1);
  s.build({regimen("course", 0, 0, 20, 30)}, {{s.rules(kHospitalRule)}},
          {response("on_exposed", {s.id("exposed")}, {}, 1)});
  Person& person = s.world.people[0];
  person.infection = s.infect(person, "hospital", 0.0);
  s.epi->trackInfection(person.id);
  for (int d = 0; d <= 22; ++d) s.day(d);  // recovered on day 11
  CHECK(s.logger.getTreatedPathCount() == 0);
  CHECK(s.runner->counters().paths_skipped_not_infected == 1);
  CHECK(s.runner->counters().paths_applied_at_onset == 0);
}

TEST_CASE("Response - a stage with no rule is counted and left alone") {
  Setup s(1);
  // The only rule is for hospitalised; the person is in mild at the onset
  s.build({regimen("course", 0, 0, 1, 20)}, {{s.rules(kHospitalRule)}},
          {response("on_mild", {s.id("mild")}, {}, 1)});
  Person& person = s.world.people[0];
  person.infection = s.infect(person, "plain", 0.0);
  s.epi->trackInfection(person.id);
  const auto before = person.infection->getTrajectory().transitions;
  for (int d = 0; d <= 3; ++d) s.day(d);
  CHECK(person.infection->getTrajectory().transitions == before);
  CHECK(s.epi->treatedPathNoRuleByStage().at(s.id("mild")) == 1);
}

TEST_CASE(
    "Response - a course already past its onset acts on a new infection") {
  Setup s(1);
  s.build({regimen("course", 0, 0, 1, 20)},
          {{s.rules("- {if_in: exposed, then: [{stage: recovered}]}\n")}},
          {response("never", {s.id("mild")}, {gate(0.0)}, 1)});
  Person& person = s.world.people[0];
  // The course began on day 0 and has been in effect since day 1
  REQUIRE(s.drugs->startCourse(person, s.drugs->config().drugs[0].regimens[0],
                               0.0));
  person.infection = s.infect(person, "hospital", 3.0);
  s.epi->trackInfection(person.id);
  s.day(3);
  const auto& t = person.infection->getTrajectory().transitions;
  CHECK(t == Transitions{{3.0, s.id("exposed")}, {5.0, s.id("recovered")}});
  CHECK(s.logger.getTreatedPathCount() == 1);
  CHECK(s.runner->counters().paths_applied_at_infection == 1);
  s.day(4);
  s.day(5);
  CHECK_FALSE(person.infection);
  CHECK(s.logger.getTreatedPathCount() == 1);
}

TEST_CASE("Response - a course before its onset leaves a new infection alone") {
  Setup s(1);
  s.build({regimen("course", 0, 0, 10, 20)},
          {{s.rules("- {if_in: exposed, then: [{stage: recovered}]}\n")}},
          {response("never", {s.id("mild")}, {gate(0.0)}, 1)});
  Person& person = s.world.people[0];
  REQUIRE(s.drugs->startCourse(person, s.drugs->config().drugs[0].regimens[0],
                               0.0));
  person.infection = s.infect(person, "hospital", 3.0);
  s.epi->trackInfection(person.id);
  s.day(3);
  CHECK(person.infection->getTrajectory().transitions.back().first == 14.0);
  CHECK(s.runner->counters().paths_applied_at_infection == 0);
}

namespace {
// Two compatible drugs whose courses both start on day 4 for the person in the
// "hospital" path. Each has a rule for hospitalised, and the one applied last
// decides how it ends: drug 0 recovers the person at time 15, drug 1 at 10.
struct TwoCourses {
  Setup s{1};
  Person* person = nullptr;
  TwoCourses(double onset_a, double onset_b, int priority_a, int priority_b,
             const char* in_stage = "hospitalised") {
    Regimen a = regimen("a", 0, 0, onset_a, 30);
    Regimen b = regimen("b", 1, 0, onset_b, 30);
    a.compatible_with = {1};
    b.compatible_with = {0};
    DrugSpec second;
    second.name = "bv";
    second.regimens = {b};
    second.treated_paths = {s.rules(
        "- if_in: hospitalised\n"
        "  then:\n"
        "    - {stage: mild, completion_time: {type: constant, value: 3}}\n"
        "    - {stage: recovered}\n")};
    s.second_drug = second;
    s.build({a}, {{s.rules(kHospitalRule)}},
            {response("give_a", {s.id(in_stage)}, {}, priority_a, 0, 0, 0),
             response("give_b", {s.id(in_stage)}, {}, priority_b, 0, 1, 0)});
    person = &s.world.people[0];
    person->infection = s.infect(*person, "hospital", 0.0);
    s.epi->trackInfection(person->id);
  }
  double recoveredAt() const {
    return person->infection->getTrajectory().transitions.back().first;
  }
};

}  // namespace

TEST_CASE("Response - courses reaching onset in one pass apply by onset time") {
  // The course of drug 1 takes effect first (1.2 days), drug 0 last (1.7), so
  // drug 0 has the last word whatever the drugs' order in the file
  TwoCourses c(1.7, 1.2, 1, 2);
  for (int d = 0; d <= 6; ++d) c.s.day(d);
  CHECK(c.s.logger.getTreatedPathCount() == 2);
  CHECK(c.recoveredAt() == 15.0);
}

TEST_CASE("Response - courses with one onset time apply by response priority") {
  // Same onset: the response with the lower number applies first, so drug 0,
  // whose response has the higher number, applies last and wins
  TwoCourses c(1.5, 1.5, 2, 1);
  for (int d = 0; d <= 6; ++d) c.s.day(d);
  CHECK(c.s.logger.getTreatedPathCount() == 2);
  CHECK(c.recoveredAt() == 15.0);
  // And the other way round
  TwoCourses other(1.5, 1.5, 1, 2);
  for (int d = 0; d <= 6; ++d) other.s.day(d);
  CHECK(other.recoveredAt() == 10.0);
}

TEST_CASE("Response - courses in effect at infection apply in the same order") {
  const char* kExposed =
      "- {if_in: exposed, then: [{stage: mild, completion_time: {type: "
      "constant, value: 3}}, {stage: recovered}]}\n";
  Setup s(1);
  Regimen a = regimen("a", 0, 0, 1, 30);
  Regimen b = regimen("b", 1, 0, 1, 30);
  a.compatible_with = {1};
  b.compatible_with = {0};
  DrugSpec second;
  second.name = "bv";
  second.regimens = {b};
  second.treated_paths = {
      s.rules("- {if_in: exposed, then: [{stage: recovered}]}\n")};
  s.second_drug = second;
  s.build({a}, {{s.rules(kExposed)}},
          {response("give_a", {s.id("healthy")}, {}, 2, 0, 0, 0),
           response("give_b", {s.id("healthy")}, {}, 1, 0, 1, 0)});
  Person& person = s.world.people[0];
  // Both courses were given on day 0 and are in effect from day 1, drug 0's
  // response having the higher number
  REQUIRE(s.drugs->startCourse(person, s.drugs->config().drugs[0].regimens[0],
                               0.0, 2));
  REQUIRE(s.drugs->startCourse(person, s.drugs->config().drugs[1].regimens[0],
                               0.0, 1));
  person.infection = s.infect(person, "hospital", 3.0);
  s.epi->trackInfection(person.id);
  s.day(3);
  // Drug 1 applied first (recovered at once), then drug 0 over it
  const auto& t = person.infection->getTrajectory().transitions;
  CHECK(t == Transitions{{3.0, s.id("exposed")},
                         {5.0, s.id("mild")},
                         {8.0, s.id("recovered")}});
}


TEST_CASE("Response - the state hash sees pending requests and cooldowns") {
  const auto hashOf = [](std::vector<PersonId> order) {
    Setup s(10);
    s.build({regimen("course", 0, 0, 0, 5)}, {},
            {response("slow", {s.id("mild")}, {gate(1.0, 4)}, 1, 3)});
    triggerAll(s, order);
    s.runner->runDailyPass(5);
    return s.runner->stateHash();
  };
  Setup empty(10);
  empty.build({regimen("course", 0, 0, 0, 5)}, {},
              {response("slow", {empty.id("mild")}, {gate(1.0, 4)}, 1, 3)});
  const uint64_t none = empty.runner->stateHash();
  const uint64_t some = hashOf({0, 1, 2});
  CHECK(some != none);
  CHECK(some == hashOf({2, 0, 1}));
  CHECK(some != hashOf({0, 1, 3}));
}

// =============================================================================
// Contacts through residence
// =============================================================================

TEST_CASE(
    "Contacts - the household and only the household, the index left out") {
  Setup s(12);
  addHouseholds(s, {4, 3, 5}, 2);
  s.categories = {category("household", {"residence"})};
  s.build({regimen("course", 0, 0, 0, 5)}, {},
          {contactResponse("offer", s.id("mild"), {}, 1)});
  s.runner->resolveContacts();
  // Person 5 is in the household of ids 4, 5, 6. Person 1 and 3 share their
  // workplace and must not appear.
  CHECK(s.runner->contactsOf(s.world.people[5], 0) ==
        std::vector<PersonId>{4, 6});
  CHECK(s.runner->contactsOf(s.world.people[0], 0) ==
        std::vector<PersonId>{1, 2, 3});
  // A workplace link reaches the workmates instead
  Setup w(12);
  addHouseholds(w, {4, 3, 5}, 2);
  w.categories = {category("colleagues", {"work"})};
  w.build({regimen("course", 0, 0, 0, 5)}, {},
          {contactResponse("offer", w.id("mild"), {}, 1)});
  w.runner->resolveContacts();
  CHECK(w.runner->contactsOf(w.world.people[5], 0) ==
        std::vector<PersonId>{1, 3, 7, 9, 11});
}

TEST_CASE(
    "Contacts - each once, whatever the order of the venue or the links") {
  Setup s(12);
  addHouseholds(s, {4, 3, 5}, 0, true);
  // The same activity twice must not repeat anybody
  s.categories = {category("household", {"residence", "residence"})};
  s.build({regimen("course", 0, 0, 0, 5)}, {},
          {contactResponse("offer", s.id("mild"), {}, 1)});
  s.runner->resolveContacts();
  CHECK(s.runner->contactsOf(s.world.people[8], 0) ==
        std::vector<PersonId>{7, 9, 10, 11});
}

TEST_CASE("Contacts - a trigger offers the contacts, not the person") {
  Setup s(12);
  addHouseholds(s, {4, 3, 5});
  s.categories = {category("household", {"residence"})};
  s.build({regimen("course", 0, 0, 0, 5)}, {},
          {contactResponse("offer", s.id("mild"), {gate(1.0)}, 1)});
  s.runner->resolveContacts();
  triggerAll(s, {5});
  s.runner->runDailyPass(5);
  CHECK(s.world.people[4].drug_courses);
  CHECK(s.world.people[6].drug_courses);
  CHECK_FALSE(s.world.people[5].drug_courses);
  CHECK_FALSE(s.world.people[7].drug_courses);
  CHECK(s.stats().triggered == 1);
  CHECK(s.stats().contacts_offered == 2);
  CHECK(s.stats().courses_started == 2);
  CHECK(s.startDay(4) == 6.0);
}

TEST_CASE("Contacts - two index cases in one household, one course each") {
  Setup s(12);
  addHouseholds(s, {4, 3, 5});
  s.categories = {category("household", {"residence"})};
  s.build({regimen("course", 0, 0, 0, 5)}, {},
          {contactResponse("offer", s.id("mild"), {}, 1)});
  s.runner->resolveContacts();
  triggerAll(s, {4, 5});
  s.runner->runDailyPass(5);
  // 4 asks for 5 and 6, 5 asks for 4 and 6. Person 6 is asked twice.
  CHECK(s.stats().requested == 4);
  CHECK(s.stats().courses_started == 3);
  CHECK(s.stats().blocked_by_course == 1);
  CHECK(s.started() == 3);
}

TEST_CASE("Contacts - the selection filter runs on the contact when decided") {
  Setup s(12);
  addHouseholds(s, {4, 3, 5});
  s.world.people[4].age = 10.0f;
  s.world.people[6].age = 40.0f;
  s.categories = {category("household", {"residence"})};
  ResponseSpec r = contactResponse("offer", s.id("mild"), {gate(1.0)}, 1);
  r.selection.push_back(criterion("age", ">=", PropertyValue(18)));
  s.build({regimen("course", 0, 0, 0, 5)}, {}, {r});
  s.runner->resolveContacts();
  triggerAll(s, {5});
  s.runner->runDailyPass(5);
  CHECK_FALSE(s.world.people[4].drug_courses);
  CHECK(s.world.people[6].drug_courses);
  CHECK(s.stats().not_selected == 1);
  CHECK(s.stats().requested == 1);
}

TEST_CASE(
    "Contacts - a venue over max_group_size stops startup, one of another type "
    "does not count") {
  const auto message = [](int limit, const std::vector<std::string>& types,
                          bool big_is_work) {
    Setup s(12);
    addHouseholds(s, {4, 3, 5});
    if (big_is_work) s.world.venues[2].type_id = 1;
    ContactCategory c = category("household", {"residence"});
    c.links[0].max_group_size = limit;
    c.links[0].venue_types = types;
    s.categories = {c};
    s.build({regimen("course", 0, 0, 0, 5)}, {},
            {contactResponse("offer", s.id("mild"), {}, 1)});
    try {
      s.runner->resolveContacts();
    } catch (const std::exception& e) {
      return std::string(e.what());
    }
    return std::string();
  };
  CHECK(message(5, {}, false) == "");
  const std::string over = message(4, {}, false);
  CHECK(has(over, "venue 2 holds 5 people"));
  CHECK(has(over, "max_group_size 4"));
  CHECK(has(over, "1 venues are over"));
  // The five person venue is a work venue, which the link does not count
  CHECK(message(4, {"home"}, true) == "");
  CHECK(has(message(4, {"nonesuch"}, false), "nonesuch"));
}

TEST_CASE("Contacts - venue_types limits the link to venues of those types") {
  Setup s(12);
  addHouseholds(s, {4, 3, 5});
  s.world.venues[2].type_id = 1;  // the last household is a work venue
  ContactCategory c = category("household", {"residence"});
  c.links[0].venue_types = {"home"};
  s.categories = {c};
  s.build({regimen("course", 0, 0, 0, 5)}, {},
          {contactResponse("offer", s.id("mild"), {}, 1)});
  s.runner->resolveContacts();
  CHECK(s.runner->contactsOf(s.world.people[0], 0) ==
        std::vector<PersonId>{1, 2, 3});
  CHECK(s.runner->contactsOf(s.world.people[8], 0).empty());
}

TEST_CASE(
    "Contacts - exclude removes people who match, and keeps the never "
    "infected") {
  Setup s(12);
  addHouseholds(s, {4, 3, 5});
  s.world.people[1].immunity.natural_acquisition_time = 5.0;  // 1 day ago
  s.world.people[2].immunity.natural_acquisition_time = 1.0;  // 5 days ago
  // person 3 never recovered
  s.categories = {category("household", {"residence"})};
  ResponseSpec r = contactResponse("offer", s.id("mild"), {gate(1.0)}, 1);
  r.exclude.push_back(criterion("days_since_recovery", "<", PropertyValue(3)));
  s.build({regimen("course", 0, 0, 0, 5)}, {}, {r});
  s.runner->resolveContacts();
  triggerAll(s, {0});
  s.runner->runDailyPass(5);
  CHECK_FALSE(s.world.people[1].drug_courses);
  CHECK(s.world.people[2].drug_courses);
  CHECK(s.world.people[3].drug_courses);
  CHECK(s.stats().not_selected == 1);
}

TEST_CASE("Contacts - the same people pass in any trigger order") {
  const auto passers = [](bool reverse) {
    Setup s(3000);
    addHouseholds(s, std::vector<int>(1000, 3));
    s.categories = {category("household", {"residence"})};
    s.build({regimen("course", 0, 0, 0, 5)}, {},
            {contactResponse("offer", s.id("mild"), {gate(0.5)}, 1)});
    s.runner->resolveContacts();
    std::vector<PersonId> order;
    for (PersonId i = 0; i < 3000; i += 3) order.push_back(i);
    if (reverse) std::reverse(order.begin(), order.end());
    triggerAll(s, order);
    s.runner->runDailyPass(5);
    std::set<PersonId> out;
    for (const auto& p : s.world.people)
      if (p.drug_courses) out.insert(p.id);
    return out;
  };
  const auto forward = passers(false);
  CHECK(forward.size() > 500);
  CHECK(forward == passers(true));
}

TEST_CASE("Contacts - startup refuses a link it cannot answer") {
  const auto message = [](const std::function<void(Setup&)>& change,
                          const std::string& activity = "residence") {
    Setup s(12);
    addHouseholds(s, {4, 3, 5});
    s.categories = {category("household", {activity})};
    change(s);
    s.build({regimen("course", 0, 0, 0, 5)}, {},
            {contactResponse("offer", s.id("mild"), {}, 1)});
    try {
      s.runner->resolveContacts();
    } catch (const std::exception& e) {
      return std::string(e.what());
    }
    return std::string();
  };
  CHECK(message([](Setup&) {}) == "");
  CHECK(has(message([](Setup&) {}, "nonesuch"), "nonesuch"));
  // A person whose venue is in another geographical unit is no longer a
  // problem: the members of a venue are looked up wherever it is held
  CHECK(message([](Setup& s) { s.world.people[9].geo_unit_id = 7; }) == "");
  // An activity that has a rule for venues made on the fly has no fixed members
  const auto onTheFly = [](Setup& s) {
    s.categories = {category("colleagues", {"work"})};
  };
  {
    Setup s(12);
    addHouseholds(s, {4, 3, 5}, 2);
    onTheFly(s);
    s.build({regimen("course", 0, 0, 0, 5)}, {},
            {contactResponse("offer", s.id("mild"), {}, 1)});
    CHECK_THROWS_WITH_AS(s.runner->resolveContacts(
                             [](const std::string& a) { return a == "work"; }),
                         doctest::Contains("work"), std::runtime_error);
    CHECK_NOTHROW(s.runner->resolveContacts(
        [](const std::string& a) { return a == "residence"; }));
  }
  // A transport line: its registrations carry boarding and alighting times
  {
    Setup s(12);
    addHouseholds(s, {4, 3, 5}, 2);
    onTheFly(s);
    s.world.membership_field_names = {"t_board"};
    s.world.membership_field_values.resize(1);
    s.world.membership_field_values[0][3] = 5.0f;  // the fourth registration
    s.build({regimen("course", 0, 0, 0, 5)}, {},
            {contactResponse("offer", s.id("mild"), {}, 1)});
    CHECK_THROWS_WITH_AS(s.runner->resolveContacts(),
                         doctest::Contains("fixed"), std::runtime_error);
  }
  // An activity nobody is registered for, such as one made on the fly
  const auto nobody = message(
      [](Setup& s) { s.world.activity_names.push_back("pop_up"); }, "pop_up");
  CHECK(has(nobody, "pop_up"));
  CHECK(has(nobody, "no one"));
  // A selection property this world cannot answer
  Setup bad(12);
  addHouseholds(bad, {4, 3, 5});
  bad.categories = {category("household", {"residence"})};
  ResponseSpec r = contactResponse("offer", bad.id("mild"), {}, 1);
  r.selection.push_back(criterion("no_such_property", ">", PropertyValue(1)));
  bad.build({regimen("course", 0, 0, 0, 5)}, {}, {r});
  CHECK_THROWS_WITH_AS(bad.runner->resolveContacts(),
                       doctest::Contains("no_such_property"),
                       std::runtime_error);
}

// =============================================================================
// The last infection record and days_since_recovery
// =============================================================================

TEST_CASE(
    "Last infection - set at recovery, absent before and for the never "
    "infected") {
  Setup s(2);
  s.build({regimen("course", 0, 0, 0, 5)}, {}, {});
  Person& person = s.world.people[0];
  CHECK(person.immunity.last_trajectory == Immunity::kNoTrajectory);
  person.infection = s.infect(person, "hospital", 1.0);
  const int expected = person.infection->getTrajectory().trajectory_index;
  REQUIRE(expected >= 0);
  s.epi->trackInfection(person.id);
  s.day(5);  // still infected: nothing recorded yet
  REQUIRE(person.infection);
  CHECK(person.immunity.last_trajectory == Immunity::kNoTrajectory);
  s.day(12);  // hospital path ends at day 12
  REQUIRE_FALSE(person.infection);
  CHECK(person.immunity.last_trajectory == expected);
  CHECK(person.immunity.last_start_day == 1.0f);
  CHECK(s.world.people[1].immunity.last_trajectory == Immunity::kNoTrajectory);
}

TEST_CASE("days_since_recovery - counts from the end of the last infection") {
  Setup s(3);
  s.build({regimen("course", 0, 0, 0, 5)}, {}, {});
  s.world.people[0].immunity.natural_acquisition_time = 3.0;  // recovered
  s.world.people[1].immunity.natural_acquisition_time = 9.5;  // recently
  // person 2 never recovered
  s.world.clock = 10.0;
  const auto matches = [&](const char* op, double days) {
    SelectionCriterion c =
        criterion("days_since_recovery", op, PropertyValue(days));
    c.resolveOrThrow(s.world, "test");
    std::set<PersonId> out;
    for (const auto& p : s.world.people)
      if (c.evaluate(p, &s.world)) out.insert(p.id);
    return out;
  };
  CHECK(matches(">=", 7.0) == std::set<PersonId>{0});
  CHECK(matches("<", 1.0) == std::set<PersonId>{1});
  CHECK(matches("<", 100.0) == std::set<PersonId>{0, 1});
  CHECK(matches("==", 7.0) == std::set<PersonId>{0});
  // Never infected: no value, so no condition matches, not even "!="
  CHECK(matches("!=", 7.0) == std::set<PersonId>{1});
  s.world.clock = 20.0;
  CHECK(matches(">=", 7.0) == std::set<PersonId>{0, 1});
  // A number and a comparison are required
  SelectionCriterion text =
      criterion("days_since_recovery", "==", PropertyValue(std::string("x")));
  CHECK_THROWS_AS(text.resolveOrThrow(s.world, "test"), std::runtime_error);
  SelectionCriterion in =
      criterion("days_since_recovery", "in", PropertyValue(1.0));
  CHECK_THROWS_AS(in.resolveOrThrow(s.world, "test"), std::runtime_error);
}

TEST_CASE("days_since_recovery - a policy refuses it, which is worked out once") {
  Setup s(1);
  const auto message = [](const std::function<void()>& resolve) {
    try {
      resolve();
    } catch (const std::runtime_error& e) {
      return std::string(e.what());
    }
    return std::string();
  };
  SymptomPolicy symptom;
  symptom.name = "isolate";
  symptom.applies_to = {
      criterion("days_since_recovery", ">=", PropertyValue(30.0))};
  const std::string symptom_error =
      message([&] { symptom.resolve(s.world, s.disease); });
  CHECK(has(symptom_error, "symptom policy 'isolate' applies_to"));
  CHECK(has(symptom_error, "days_since_recovery"));
  CHECK(has(symptom_error, "worked out once"));

  TemporalPolicy temporal;
  temporal.name = "closure";
  temporal.applies_to = {
      criterion("days_since_recovery", "<", PropertyValue(30.0))};
  const std::string temporal_error =
      message([&] { temporal.resolve(s.world); });
  CHECK(has(temporal_error, "temporal policy 'closure' applies_to"));
  CHECK(has(temporal_error, "worked out once"));

  // A property that does not change is still accepted
  SelectionCriterion age = criterion("age", ">=", PropertyValue(18));
  CHECK_NOTHROW(age.resolveFixedOrThrow(s.world, "test"));
}

TEST_CASE(
    "Contacts - days_since_recovery in a selection skips the never infected") {
  Setup s(12);
  addHouseholds(s, {4, 3, 5});
  s.world.people[4].immunity.natural_acquisition_time = 1.0;  // 5 days ago
  s.world.people[6].immunity.natural_acquisition_time = 5.0;  // 1 day ago
  s.categories = {category("household", {"residence"})};
  ResponseSpec r = contactResponse("offer", s.id("mild"), {gate(1.0)}, 1);
  r.selection.push_back(
      criterion("days_since_recovery", ">=", PropertyValue(3)));
  s.build({regimen("course", 0, 0, 0, 5)}, {}, {r});
  s.runner->resolveContacts();
  triggerAll(s, {5});  // the household's third member never recovered
  s.runner->runDailyPass(5);
  CHECK(s.world.people[4].drug_courses);
  CHECK_FALSE(s.world.people[6].drug_courses);
  CHECK(s.stats().not_selected == 1);
}

TEST_CASE("Checkpoint - the last infection record survives a restore") {
  using namespace june::simulator_fixture;
  ScopedTestFiles files{"june_last_infection_checkpoint"};
  {
    WorldState world;
    buildSmallWorld(world);
    Config config = makeSmallWorldConfig(world, "2020-01-10");
    Simulator simulator(world, config, nullptr,
                        "tests/configs/simulator_infection_seeds.yaml",
                        (files.directory() / "written.h5").string());
    world.people[3].immunity.last_start_day = 2.5f;
    world.people[3].immunity.last_trajectory = 1;
    world.people[3].immunity.natural_acquisition_time = 7.0;
    simulator.writeCheckpoint(2, "2020-01-03");
  }
  WorldState world;
  buildSmallWorld(world);
  Config config = makeSmallWorldConfig(world, "2020-01-10");
  Simulator simulator(world, config, nullptr,
                      "tests/configs/simulator_infection_seeds.yaml",
                      (files.directory() / "restored.h5").string());
  simulator.restoreFromCheckpoint(
      (files.directory() / "checkpoints" / "checkpoint_20200103_day002")
          .string());
  CHECK(world.people[3].immunity.last_start_day == 2.5f);
  CHECK(world.people[3].immunity.last_trajectory == 1);
  CHECK(world.people[4].immunity.last_trajectory == Immunity::kNoTrajectory);
}

// =============================================================================
// The file
// =============================================================================

namespace {

constexpr const char* kDiseaseFile = "tests/configs/simulator_disease.yaml";

const char* kGoodFile =
    "drugs:\n"
    "  av:\n"
    "    regimens:\n"
    "      treatment:\n"
    "        days_to_onset: 1\n"
    "        days_to_effective: 1\n"
    "        days_to_waning: 5\n"
    "        days_to_finished: 5\n"
    "        treated_paths:\n"
    "          test_disease:\n"
    "            - {if_in: mild, then: [{stage: recovered}]}\n"
    "responses:\n"
    "  treat_cases:\n"
    "    when: {enters: [mild, hospitalised]}\n"
    "    subjects: self\n"
    "    gates:\n"
    "      - {probability: 0.5, days_after: 2}\n"
    "      - {days_after: 0}\n"
    "    action: {give_drug: {drug: av, regimen: treatment}}\n"
    "    priority: 1\n"
    "    cooldown_days: 7\n"
    "  treat_asymptomatic:\n"
    "    when: {enters: [asymptomatic]}\n"
    "    subjects: self\n"
    "    action: {give_drug: {drug: av, regimen: treatment}}\n"
    "    priority: 2\n"
    "    cooldown_days: 3\n";

const char* kTestFile =
    "drugs:\n"
    "  av:\n"
    "    regimens:\n"
    "      treatment: {days_to_effective: 1, days_to_waning: 5, "
    "days_to_finished: 5}\n"
    "tests:\n"
    "  assay:\n"
    "    specificity: 0.98\n"
    "    result_days_after: 2\n"
    "    sensitivity: {peak: 0.9, days_to_onset: 1, days_to_effective: 3, "
    "days_to_waning: 8, days_to_finished: 14, after_finished: 0.1}\n"
    "contact_categories:\n"
    "  household:\n"
    "    links: [{shared_venue: residence, max_group_size: 10}]\n"
    "responses:\n"
    "  test_cases:\n"
    "    when: {enters: [mild]}\n"
    "    subjects: self\n"
    "    action: {request_test: {test: assay}}\n"
    "    priority: 1\n"
    "    cooldown_days: 7\n"
    "  trace_cases:\n"
    "    when: {test_positive: {requested_by: [test_cases]}}\n"
    "    subjects: {contacts: household, lookback_from: onset, if_no_onset: "
    "sample_day}\n"
    "    action: {request_test: {test: assay}}\n"
    "    trace_if_dead: true\n"
    "    priority: 2\n"
    "    cooldown_days: 7\n"
    "  treat_confirmed:\n"
    "    when: {test_positive: {requested_by: [test_cases]}}\n"
    "    subjects: self\n"
    "    action: {give_drug: {drug: av, regimen: treatment}}\n"
    "    priority: 3\n"
    "    cooldown_days: 7\n";

// Only what a simulator needs to take samples
const char* kSampleFile =
    "tests:\n"
    "  assay:\n"
    "    specificity: 0.98\n"
    "    result_days_after: 2\n"
    "    sensitivity: {peak: 0.9, days_to_effective: 3, days_to_waning: 8, "
    "days_to_finished: 14}\n"
    "responses:\n"
    "  test_cases:\n"
    "    when: {enters: [mild]}\n"
    "    subjects: self\n"
    "    action: {request_test: {test: assay}}\n"
    "    priority: 1\n"
    "    cooldown_days: 7\n";

std::string loadError(const std::string& body) {
  ScopedTestFiles files("june_response_loader");
  const auto file = files.write("case_response.yaml", body);
  Disease disease = DiseaseLoader::loadFromYAML(kDiseaseFile);
  try {
    CaseResponseLoader::load(file.string(), disease);
  } catch (const std::exception& e) {
    return e.what();
  }
  return "";
}

std::string swapped(const std::string& from, const std::string& to) {
  std::string body = kGoodFile;
  const size_t at = body.find(from);
  REQUIRE(at != std::string::npos);
  body.replace(at, from.size(), to);
  return loadError(body);
}

}  // namespace

TEST_CASE("Response file - a good file loads with every field") {
  ScopedTestFiles files("june_response_loader");
  const auto file = files.write("case_response.yaml", kGoodFile);
  Disease disease = DiseaseLoader::loadFromYAML(kDiseaseFile);
  const CaseResponseConfig config =
      CaseResponseLoader::load(file.string(), disease);
  REQUIRE(config.responses.size() == 2);
  const ResponseSpec& r = config.responses[0];
  CHECK(r.name == "treat_cases");
  CHECK(r.enters ==
        std::vector<uint16_t>{disease.getSymptomId("mild"),
                              disease.getSymptomId("hospitalised")});
  REQUIRE(r.gates.size() == 2);
  CHECK(r.gates[0].days_after == 2);
  CHECK(r.gates[0].probability.rows.at(0).probability == 0.5);
  CHECK(r.gates[1].probability.rows.empty());
  CHECK(r.drug_index == 0);
  CHECK(r.regimen_index == 0);
  CHECK(r.priority == 1);
  CHECK(r.cooldown_days == 7);
  CHECK(r.minDaysToAction() == 3);
  CHECK(config.responses[1].gates.empty());
  CHECK(config.responses[1].minDaysToAction() == 1);
}

TEST_CASE("Response file - every bad response is refused with a reason") {
  CHECK(has(swapped("enters: [mild, hospitalised]", "enters: [mild, severe]"),
            "severe"));
  CHECK(has(swapped("enters: [asymptomatic]", "enters: []"), "enters"));
  CHECK(has(swapped("    priority: 1\n", ""), "priority"));
  CHECK(has(swapped("priority: 2", "priority: 1"), "priority"));
  CHECK(has(swapped("    cooldown_days: 7\n", ""), "cooldown_days"));
  CHECK(has(swapped("cooldown_days: 7", "cooldown_days: -1"), "cooldown_days"));
  CHECK(has(swapped("drug: av", "drug: nobody"), "nobody"));
  CHECK(has(swapped("regimen: treatment}}\n    priority: 1",
                    "regimen: nonesuch}}\n    priority: 1"),
            "nonesuch"));
  CHECK(has(swapped("probability: 0.5", "probability: 1.5"), "probability"));
  CHECK(has(swapped("days_after: 2", "days_after: -1"), "days_after"));
  CHECK(has(swapped("{probability: 0.5, days_after: 2}",
                    "{probabilty: 0.5, days_after: 2}"),
            "probabilty"));
  CHECK(
      has(swapped("subjects: self\n    gates", "subjects: contacts\n    gates"),
          "contacts"));
  CHECK(has(
      swapped("when: {enters: [asymptomatic]}", "when: {test_positive: any}"),
      "test_positive"));
  CHECK(has(swapped("action: {give_drug: {drug: av, regimen: treatment}}\n"
                    "    priority: 2",
                    "action: {request_test: pcr}\n    priority: 2"),
            "request_test"));
  CHECK(
      has(swapped("    subjects: self\n    action", "    action"), "subjects"));
  CHECK(has(
      swapped("    priority: 2\n    cooldown_days: 3\n",
              "    priority: 2\n    cooldown_days: 3\n    active_when: x\n"),
      "active_when"));
}

TEST_CASE("Response file - a name used twice or holding a slash is refused") {
  // yaml-cpp reads both entries of a repeated key, so the loader has to look
  const std::string drugs =
      "drugs:\n"
      "  av:\n"
      "    regimens:\n"
      "      treatment: {days_to_effective: 1, days_to_waning: 5, "
      "days_to_finished: 5}\n";
  const auto refused = [&](const std::string& body) { return loadError(body); };
  CHECK(has(refused(drugs + "  av:\n    regimens:\n      other: "
                            "{days_to_effective: 1, days_to_waning: 5, "
                            "days_to_finished: 5}\n"),
            "drug 'av' is defined twice"));
  CHECK(has(refused(drugs +
                    "      treatment: {days_to_effective: 1, days_to_waning: "
                    "5, days_to_finished: 5}\n"),
            "regimen 'treatment' is defined twice"));
  CHECK(has(refused(std::string(kGoodFile) +
                    "  treat_cases:\n    when: {enters: [mild]}\n    "
                    "subjects: self\n    action: {give_drug: {drug: av, "
                    "regimen: treatment}}\n    priority: 9\n    "
                    "cooldown_days: 1\n"),
            "response 'treat_cases' is defined twice"));
  const auto slashed = [&](const std::string& from, const std::string& to) {
    std::string body = kGoodFile;
    body.replace(body.find(from), from.size(), to);
    return loadError(body);
  };
  CHECK(has(slashed("  av:\n", "  a/v:\n"), "'/'"));
  CHECK(has(slashed("      treatment:\n", "      treat/ment:\n"), "'/'"));
}

namespace {

std::string contactFile(const std::string& categories,
                        const std::string& subjects) {
  std::string body = kGoodFile;
  const std::string head = "responses:\n";
  body.replace(body.find(head), head.size(), categories + head);
  const size_t at = body.find("    subjects: self\n    action");
  REQUIRE(at != std::string::npos);
  body.replace(at, std::string("    subjects: self\n").size(), subjects);
  return body;
}

const char* kCategories =
    "contact_categories:\n"
    "  household:\n"
    "    links:\n"
    "      - {shared_venue: residence, max_group_size: 50, venue_types: "
    "[household]}\n";

}  // namespace

TEST_CASE("Response file - contact categories and contact subjects") {
  ScopedTestFiles files("june_response_loader");
  const auto file = files.write(
      "case_response.yaml",
      contactFile(kCategories,
                  "    subjects:\n      contacts: household\n      selection:\n"
                  "        - {property: age, operator: '>=', value: 18}\n"
                  "      exclude:\n"
                  "        - {property: days_since_recovery, operator: '<', "
                  "value: 30}\n"));
  Disease disease = DiseaseLoader::loadFromYAML(kDiseaseFile);
  const CaseResponseConfig config =
      CaseResponseLoader::load(file.string(), disease);
  REQUIRE(config.contact_categories.size() == 1);
  CHECK(config.contact_categories[0].name == "household");
  REQUIRE(config.contact_categories[0].links.size() == 1);
  CHECK(config.contact_categories[0].links[0].activity == "residence");
  CHECK(config.contact_categories[0].links[0].max_group_size == 50);
  CHECK(config.contact_categories[0].links[0].venue_types ==
        std::vector<std::string>{"household"});
  CHECK(config.responses[0].contact_category == -1);
  CHECK(config.responses[1].contact_category == 0);
  REQUIRE(config.responses[1].selection.size() == 1);
  CHECK(config.responses[1].selection[0].property_path == "age");
  REQUIRE(config.responses[1].exclude.size() == 1);
  CHECK(config.responses[1].exclude[0].property_path == "days_since_recovery");
}

TEST_CASE("Response file - every bad contact category or subject is refused") {
  const std::string contacts = "    subjects: {contacts: household}\n";
  CHECK(loadError(contactFile(kCategories, contacts)) == "");
  CHECK(has(
      loadError(contactFile(kCategories, "    subjects: {contacts: nobody}\n")),
      "nobody"));
  CHECK(has(loadError(contactFile(kCategories,
                                  "    subjects: {contacts: household, "
                                  "lookback_from: onset}\n")),
            "lookback_from"));
  CHECK(has(
      loadError(contactFile(kCategories, "    subjects: {selection: []}\n")),
      "contacts"));
  // A network link takes no venue key, an encounters link no max_group_size
  CHECK(has(
      loadError(contactFile("contact_categories:\n  household:\n    links:\n"
                            "      - {network: friends, max_group_size: 5}\n",
                            contacts)),
      "max_group_size"));
  CHECK(has(
      loadError(contactFile("contact_categories:\n  household:\n    links:\n"
                            "      - {shared_venue: residence, max_group_size: "
                            "5, lookback_days: 2}\n",
                            contacts)),
      "lookback_days"));
  CHECK(has(
      loadError(contactFile("contact_categories:\n  household:\n    links:\n"
                            "      - {network: friends, shared_venue: work}\n",
                            contacts)),
      "exactly one"));
  CHECK(has(
      loadError(contactFile("contact_categories:\n  household:\n    links:\n"
                            "      - {coordinated_encounters: [pub]}\n",
                            contacts)),
      "lookback_days"));
  CHECK(has(
      loadError(contactFile("contact_categories:\n  household:\n    links:\n"
                            "      - {coordinated_encounters: [], "
                            "lookback_days: 3}\n",
                            contacts)),
      "at least one encounter name"));
  CHECK(has(
      loadError(contactFile("contact_categories:\n  household:\n    links:\n"
                            "      - {coordinated_encounters: [pub], "
                            "lookback_days: 0}\n",
                            contacts)),
      "at least 1"));
  CHECK(has(loadError(std::string("contact_history_days: 0\n") +
                      contactFile(kCategories, contacts)),
            "contact_history_days"));
  CHECK(has(
      loadError(contactFile("contact_categories:\n  household:\n    links:\n"
                            "      - {shared_venue: residence, max_group_size: "
                            "5, same_subset: true}\n",
                            contacts)),
      "same_subset"));
  CHECK(
      has(loadError(contactFile(
              "contact_categories:\n  household:\n    links: []\n", contacts)),
          "links"));
  CHECK(has(loadError(contactFile(std::string(kCategories) +
                                      "  household:\n    links:\n"
                                      "      - {shared_venue: work}\n",
                                  contacts)),
            "household"));
}

// =============================================================================
// Checkpoint
// =============================================================================

TEST_CASE("Checkpoint - pending requests and cooldowns survive a restore") {
  using namespace june::simulator_fixture;
  ScopedTestFiles files{"june_response_checkpoint"};
  const auto file = files.write("case_response.yaml", kGoodFile);

  const auto makeConfig = [&](WorldState& world) {
    Config config = makeSmallWorldConfig(world, "2020-01-10");
    config.simulation.case_response_file = file.string();
    return config;
  };

  std::vector<ResponseRunner::Pending> pending;
  std::vector<ResponseRunner::Cooldown> cooldowns;
  std::vector<int64_t> counters;
  {
    WorldState world;
    buildSmallWorld(world);
    Config config = makeConfig(world);
    Simulator simulator(world, config, nullptr,
                        "tests/configs/simulator_infection_seeds.yaml",
                        (files.directory() / "written.h5").string());
    ResponseRunner* runner = simulator.getResponseRunner();
    REQUIRE(runner);
    const Disease disease = DiseaseLoader::loadFromYAML(kDiseaseFile);
    const Transitions mild = {{0.0, disease.getSymptomId("exposed")},
                              {1.0, disease.getSymptomId("mild")}};
    const Transitions quiet = {{0.0, disease.getSymptomId("exposed")},
                               {1.0, disease.getSymptomId("asymptomatic")}};
    runner->beginDay(4);
    for (PersonId id : {3, 7, 12}) runner->onEnter(id, mild, 1);
    runner->onEnter(5, quiet, 1);
    // The first gate of the first response waits two days, so those requests
    // are still pending. The second response has no gates and acts at once.
    runner->runDailyPass(4);
    pending = runner->sortedPending();
    cooldowns = runner->sortedCooldowns();
    // Three requests wait at their first gate. The fourth person's course has a
    // treated path, which waits for the course's onset.
    REQUIRE(pending.size() == 4);
    CHECK(std::count_if(pending.begin(), pending.end(), [](const auto& p) {
            return p.kind == ResponseRunner::Pending::TreatedPath;
          }) == 1);
    REQUIRE(cooldowns.size() == 1);
    counters = runner->savedCounters();
    REQUIRE(std::any_of(counters.begin(), counters.end(),
                        [](int64_t n) { return n > 0; }));
    simulator.writeCheckpoint(4, "2020-01-05");
  }
  WorldState world;
  buildSmallWorld(world);
  Config config = makeConfig(world);
  Simulator simulator(world, config, nullptr,
                      "tests/configs/simulator_infection_seeds.yaml",
                      (files.directory() / "restored.h5").string());
  simulator.restoreFromCheckpoint(
      (files.directory() / "checkpoints" / "checkpoint_20200105_day004")
          .string());
  ResponseRunner* runner = simulator.getResponseRunner();
  REQUIRE(runner);
  CHECK(runner->sortedPending() == pending);
  // The totals of the run so far come back, so the summary is for the whole run
  CHECK(runner->savedCounters() == counters);
  CHECK(runner->sortedPending().front().due == 5);
  CHECK(runner->sortedPending().front().person == 3);
  CHECK(world.people[5].drug_courses);
  REQUIRE(runner->sortedCooldowns().size() == cooldowns.size());
  for (size_t i = 0; i < cooldowns.size(); ++i) {
    CHECK(runner->sortedCooldowns()[i].person == cooldowns[i].person);
    CHECK(runner->sortedCooldowns()[i].day == cooldowns[i].day);
  }
}

// =============================================================================
// Tests, confirmed cases and the onset stage
// =============================================================================

namespace {

// A curve that is 0 before day 1, rises to `peak` at day 3, holds to day 8 and
// falls to `tail` by day 14
TestSpec testSpec(const std::string& name, double specificity, double peak,
                  double tail = 0.0, int result_days = 1) {
  TestSpec t;
  t.name = name;
  t.specificity = specificity;
  t.result_days_after = result_days;
  t.days_to_onset = 1;
  t.days_to_effective = 3;
  t.days_to_waning = 8;
  t.days_to_finished = 14;
  t.peak = peak;
  t.after_finished = tail;
  return t;
}

ResponseSpec testRequest(const std::string& name, uint16_t stage, int priority,
                         int cooldown = 100) {
  ResponseSpec r = response(name, {stage}, {}, priority, cooldown, -1, -1);
  r.test_index = 0;
  return r;
}

ResponseSpec onPositive(const std::string& name, std::vector<int> requested_by,
                        int priority, bool contacts, int cooldown = 100) {
  ResponseSpec r = response(name, {}, {}, priority, cooldown);
  r.on_test_positive = true;
  r.requested_by = std::move(requested_by);
  if (contacts) r.contact_category = 0;
  return r;
}

// The share of `n` people with the given state who test positive when sampled
// on day `day`. `prepare` puts each person in the state under test.
double positiveShare(const char* key, int day, const TestSpec& spec,
                     const std::function<void(Setup&, Person&)>& prepare,
                     int n = 4000) {
  Setup s(n);
  s.tests = {spec};
  s.build({regimen("course", 0, 0, 0, 5)}, {},
          {testRequest("sample", s.id("mild"), 1)});
  std::vector<PersonId> everyone;
  for (Person& p : s.world.people) {
    prepare(s, p);
    everyone.push_back(p.id);
  }
  (void)key;
  triggerAll(s, everyone, day);
  s.runner->runDailyPass(day);
  const auto& c = s.runner->counters().tests.at(0);
  REQUIRE(c.samples == n);
  return static_cast<double>(c.true_positive + c.false_positive) / n;
}

// Is `got` within four standard errors of the share `want` over n people?
bool near(double got, double want, int n = 4000) {
  return std::abs(got - want) <
         4.0 * std::sqrt(std::max(want * (1.0 - want), 0.01) / n);
}

}  // namespace

TEST_CASE("Tests - the positive share follows the sensitivity curve") {
  const TestSpec spec = testSpec("assay", 0.95, 0.9, 0.1);
  const auto infected = [](Setup& s, Person& p) {
    p.infection = s.infect(p, "plain", 0.0);
  };
  // Sampled on day 1 the sample time is 2: halfway up the ramp
  CHECK(near(positiveShare("plain", 1, spec, infected), 0.45));
  // Day 5, time 6: on the plateau
  CHECK(near(positiveShare("plain", 5, spec, infected), 0.9));
  // Day 0, time 1: before the onset of the curve nobody tests positive
  CHECK(positiveShare("plain", 0, spec, infected) == 0.0);
  // Day 20, time 21: the tail
  CHECK(near(positiveShare("plain", 20, spec, infected), 0.1));
}

TEST_CASE("Tests - test_height of the Trajectory scales the sensitivity") {
  const TestSpec spec = testSpec("assay", 0.95, 0.9);
  const auto hospital = [](Setup& s, Person& p) {
    p.infection = s.infect(p, "hospital", 0.0);
  };
  // The hospital Trajectory has a height of 0.5
  CHECK(near(positiveShare("hospital", 5, spec, hospital), 0.45));
}

TEST_CASE("Tests - someone never infected tests positive at 1 - specificity") {
  const TestSpec spec = testSpec("assay", 0.95, 0.9);
  const auto nothing = [](Setup&, Person&) {};
  CHECK(near(positiveShare("", 5, spec, nothing), 0.05));
  // Perfect specificity: nobody
  CHECK(positiveShare("", 5, testSpec("exact", 1.0, 0.9), nothing) == 0.0);
}

TEST_CASE("Tests - a recovered person tests by their last infection record") {
  const TestSpec spec = testSpec("assay", 1.0, 0.9);
  const auto recovered = [](Setup& s, Person& p) {
    p.immunity.last_start_day = 0.0f;
    p.immunity.last_trajectory = static_cast<uint8_t>(1);  // hospital: 0.5
    (void)s;
  };
  CHECK(near(positiveShare("", 5, spec, recovered), 0.45));
  // After a long time the curve is down to its tail, here nothing
  CHECK(positiveShare("", 30, spec, recovered) == 0.0);
}

TEST_CASE("Tests - a reinfection is read from the infection they have now") {
  const TestSpec spec = testSpec("assay", 1.0, 0.9);
  const auto again = [](Setup& s, Person& p) {
    // An old infection that would give 0.9 on day 5 ...
    p.immunity.last_start_day = 0.0f;
    p.immunity.last_trajectory = 0;
    // ... and a new one from day 3, three days old at time 6, half height
    p.infection = s.infect(p, "hospital", 3.0);
  };
  CHECK(near(positiveShare("", 5, spec, again), 0.45));
}

TEST_CASE("Tests - days since infection count from already_infected_days") {
  const TestSpec spec = testSpec("assay", 1.0, 0.9);
  // Placed on day 4 but infected 2 days earlier: at time 6 the infection is 4
  // days old (the plateau), not 2 (halfway up)
  const auto seeded = [](Setup& s, Person& p) {
    p.infection = s.infect(p, "plain", 4.0, "", 2.0);
  };
  CHECK(near(positiveShare("", 5, spec, seeded), 0.9));
  const auto unstated = [](Setup& s, Person& p) {
    p.infection = s.infect(p, "plain", 4.0);
  };
  CHECK(near(positiveShare("", 5, spec, unstated), 0.45));
}

TEST_CASE("Tests - the same people test positive in any trigger order") {
  const TestSpec spec = testSpec("assay", 0.9, 0.7);
  const auto outcome = [&](bool reverse) {
    Setup s(600);
    s.tests = {spec};
    s.build({regimen("course", 0, 0, 0, 5)}, {},
            {testRequest("sample", s.id("mild"), 1)});
    std::vector<PersonId> order;
    for (Person& p : s.world.people) {
      if (p.id % 2) p.infection = s.infect(p, "plain", 0.0);
      order.push_back(p.id);
    }
    if (reverse) std::reverse(order.begin(), order.end());
    triggerAll(s, order, 5);
    s.runner->runDailyPass(5);
    std::vector<uint8_t> flags;
    for (const auto& p : s.runner->sortedPending()) flags.push_back(p.flags);
    return flags;
  };
  CHECK(outcome(false) == outcome(true));
}

TEST_CASE("Tests - a result comes back on the result day and not before") {
  Setup s(3);
  s.tests = {testSpec("assay", 0.0, 1.0, 0.0, 3)};  // positive for everyone
  s.build({regimen("course", 0, 0, 0, 5)}, {},
          {testRequest("sample", s.id("mild"), 1),
           onPositive("confirmed", {0}, 2, false)});
  triggerAll(s, {1}, 5);
  s.runner->runDailyPass(5);
  const auto pending = s.runner->sortedPending();
  REQUIRE(pending.size() == 1);
  CHECK(pending[0].kind == ResponseRunner::Pending::Result);
  CHECK(pending[0].trigger_day == 5);  // the sample day
  CHECK(pending[0].due == 8);
  s.runner->runDailyPass(6);
  s.runner->runDailyPass(7);
  CHECK(s.stats(1).triggered == 0);
  s.runner->runDailyPass(8);
  CHECK(s.stats(1).triggered == 1);
  // and it is logged once, with its sample and result times
  REQUIRE(s.logger.getTestEvents().size() == 1);
  CHECK(s.logger.getTestEvents()[0].sample_time == 6.0);
  CHECK(s.logger.getTestEvents()[0].result_time == 9.0);
  CHECK(s.logger.getTestEvents()[0].positive == 1);
  CHECK(s.logger.getTestEvents()[0].delivered == 1);
}

TEST_CASE("Tests - two positives for one person on one day start a response once") {
  Setup s(2);
  s.tests = {testSpec("assay", 0.0, 1.0)};  // positive whoever they are
  // Two responses sample the person on the same day, and one response counts
  // both of their results
  s.build({regimen("course", 0, 0, 0, 5)}, {},
          {testRequest("sample_a", s.id("mild"), 1),
           testRequest("sample_b", s.id("mild"), 2),
           onPositive("on_positive", {0, 1}, 3, false, 0)});
  triggerAll(s, {0}, 5);
  s.runner->runDailyPass(5);
  s.runner->runDailyPass(6);  // both results come back
  s.runner->runDailyPass(7);
  CHECK(s.stats(2).triggered == 1);
  CHECK(s.stats(2).requested == 1);
}

TEST_CASE("Tests - only the requested_by responses' tests start a response") {
  Setup s(4);
  s.tests = {testSpec("assay", 0.0, 1.0)};
  ResponseSpec other = testRequest("other_sample", s.id("hospitalised"), 2);
  s.build({regimen("course", 0, 0, 0, 5)}, {},
          {testRequest("sample", s.id("mild"), 1), other,
           onPositive("by_first", {0}, 3, false),
           onPositive("by_any", {}, 4, false)});
  s.drugs->config().responses[3].requested_by_any = true;
  // A result of the second response's test
  const Transitions t = {{0.0, s.id("exposed")}, {1.0, s.id("hospitalised")}};
  s.runner->beginDay(5);
  s.runner->onEnter(2, t, 1);
  s.runner->runDailyPass(5);
  s.runner->runDailyPass(6);
  CHECK(s.stats(2).triggered == 0);
  CHECK(s.stats(3).triggered == 1);
}

TEST_CASE("Tests - a dead person's result is dropped and counted") {
  const auto run = [](bool trace_if_dead,
                      const std::function<void(Setup&)>& check) {
    Setup s(6);
    addHouseholds(s, {3, 3});
    s.categories = {category("household", {"residence"})};
    s.tests = {testSpec("assay", 0.0, 1.0)};
    ResponseSpec trace = onPositive("trace", {0}, 2, true);
    trace.gates = {gate(1.0)};
    trace.trace_if_dead = trace_if_dead;
    ResponseSpec own = onPositive("own", {0}, 3, false);
    own.gates = {gate(1.0)};
    s.build({regimen("course", 0, 0, 0, 5)}, {},
            {testRequest("sample", s.id("mild"), 1), trace, own});
    s.runner->resolveContacts();
    triggerAll(s, {0}, 5);
    s.runner->runDailyPass(5);
    s.world.people[0].is_dead = true;  // before the result day
    s.runner->runDailyPass(6);
    s.runner->runDailyPass(7);
    check(s);
  };
  run(false, [](Setup& s) {
    CHECK(s.runner->counters().tests.at(0).dropped_dead == 1);
    CHECK(s.stats(1).triggered == 0);
    CHECK(s.stats(2).triggered == 0);
    CHECK(s.started() == 0);
    REQUIRE(s.logger.getTestEvents().size() == 1);
    CHECK(s.logger.getTestEvents()[0].delivered == 0);
  });
  // The contacts are still traced, the dead person is not offered anything
  run(true, [](Setup& s) {
    CHECK(s.runner->counters().tests.at(0).dropped_dead == 1);
    CHECK(s.stats(1).triggered == 1);
    CHECK(s.stats(1).contacts_offered == 2);
    CHECK(s.stats(2).triggered == 0);
    CHECK(s.started() == 2);
    CHECK_FALSE(s.world.people[0].drug_courses);
  });
}

TEST_CASE("Tests - a negative result for a dead person drops nothing") {
  Setup s(2);
  s.tests = {testSpec("assay", 1.0, 1.0)};  // never positive for the uninfected
  s.build({regimen("course", 0, 0, 0, 5)}, {},
          {testRequest("sample", s.id("mild"), 1)});
  triggerAll(s, {0}, 5);
  s.runner->runDailyPass(5);
  s.world.people[0].is_dead = true;
  s.runner->runDailyPass(6);
  REQUIRE(s.logger.getTestEvents().size() == 1);
  CHECK_FALSE(s.logger.getTestEvents()[0].positive);
  // Nothing was lost: only a positive result starts anything to drop
  CHECK(s.runner->counters().tests.at(0).dropped_dead == 0);
}

TEST_CASE("Tests - a cascade with a cooldown stops") {
  Setup s(3);
  addHouseholds(s, {3});
  s.categories = {category("household", {"residence"})};
  s.tests = {testSpec("assay", 1.0, 1.0)};
  // everyone is infected and every test is positive
  for (Person& p : s.world.people) p.infection = s.infect(p, "plain", 0.0);
  ResponseSpec sample = testRequest("sample", s.id("mild"), 1);
  ResponseSpec spread = onPositive("spread", {0, 1}, 2, true);
  spread.test_index = 0;
  spread.gates = {gate(1.0)};
  s.build({regimen("course", 0, 0, 0, 5)}, {}, {sample, spread});
  s.runner->resolveContacts();
  triggerAll(s, {0}, 5);
  int last = 0;
  for (int d = 5; d < 40; ++d) {
    s.runner->runDailyPass(d);
    if (d == 20)
      last = static_cast<int>(s.runner->counters().tests.at(0).samples);
  }
  const int total = static_cast<int>(s.runner->counters().tests.at(0).samples);
  // One sample by the first response, then each of the other two housemates
  // by the second, then the first person again by the second
  CHECK(total == 4);
  CHECK(last == total);
  CHECK(s.stats(1).cooldown_skips > 0);
  CHECK(s.runner->sortedPending().empty());
}

TEST_CASE("Tests - the lookback counts from onset, or from the stated day") {
  const auto anchorOf = [](const std::function<void(Setup&)>& prepare,
                           IfNoOnset fallback) {
    Setup s(3);
    addHouseholds(s, {3});
    s.categories = {category("household", {"residence"})};
    s.tests = {testSpec("assay", 0.0, 1.0)};  // positive whoever they are
    ResponseSpec trace = onPositive("trace", {0}, 2, true);
    trace.gates = {gate(1.0)};
    trace.lookback_onset = true;
    trace.if_no_onset = fallback;
    s.build({regimen("course", 0, 0, 0, 5)}, {},
            {testRequest("sample", s.id("mild"), 1), trace});
    s.runner->resolveContacts();
    prepare(s);
    triggerAll(s, {0}, 5);
    s.runner->runDailyPass(5);
    s.runner->runDailyPass(6);  // the result comes back, contacts are asked
    const auto pending = s.runner->sortedPending();
    REQUIRE(pending.size() == 2);
    CHECK(pending[0].anchor_day == pending[1].anchor_day);
    return pending[0].anchor_day;
  };
  // Infected on day 1, onset is the first mild stage, 2 days later
  const auto live = [](Setup& s) {
    s.world.people[0].infection = s.infect(s.world.people[0], "plain", 1.0);
  };
  CHECK(anchorOf(live, IfNoOnset::SampleDay) == 3);
  // Recovered: the record keeps the onset (start 1, onset 3 days after)
  const auto recovered = [](Setup& s) {
    s.world.people[0].immunity.last_start_day = 1.0f;
    s.world.people[0].immunity.last_trajectory = 0;
    s.world.people[0].immunity.last_onset_offset = 3;
  };
  CHECK(anchorOf(recovered, IfNoOnset::SampleDay) == 4);
  // Nothing to count from: the sample day (5) or the day the response fired (6)
  const auto never = [](Setup&) {};
  CHECK(anchorOf(never, IfNoOnset::SampleDay) == 5);
  CHECK(anchorOf(never, IfNoOnset::ResponseDay) == 6);
  // An infection that has not reached its onset has none yet
  const auto early = [](Setup& s) {
    s.drugs->config().tests[0].days_to_onset = 0;  // positive from day 0
    s.drugs->config().tests[0].days_to_effective = 0;
    s.world.people[0].infection = s.infect(s.world.people[0], "plain", 5.5);
  };
  CHECK(anchorOf(early, IfNoOnset::SampleDay) == 5);
}

TEST_CASE(
    "Tests - a positive result starts the same offers as entering a stage") {
  Setup s(8);
  addHouseholds(s, {4, 4});
  s.categories = {category("household", {"residence"})};
  s.tests = {testSpec("assay", 0.0, 1.0)};
  ResponseSpec offer = onPositive("offer", {0}, 2, true);
  offer.gates = {gate(1.0)};
  offer.drug_index = 0;
  offer.regimen_index = 0;
  s.build({regimen("course", 0, 0, 0, 5)}, {},
          {testRequest("sample", s.id("mild"), 1), offer});
  s.runner->resolveContacts();
  triggerAll(s, {1}, 5);
  s.runner->runDailyPass(5);  // sample
  s.runner->runDailyPass(6);  // result: contacts of person 1 are asked
  CHECK(s.stats(1).triggered == 1);
  CHECK(s.stats(1).contacts_offered == 3);
  s.runner->runDailyPass(7);  // the gate is decided, courses start
  CHECK(s.started() == 3);
  for (PersonId id : {0, 2, 3}) CHECK(s.world.people[id].drug_courses);
  CHECK_FALSE(s.world.people[1].drug_courses);
  CHECK_FALSE(s.world.people[5].drug_courses);
}

TEST_CASE("Onset - the first marked stage gives the onset once it is reached") {
  Setup s(2);
  s.build({regimen("course", 0, 0, 0, 5)}, {}, {});
  Person& p = s.world.people[0];
  auto plain =
      s.infect(p, "plain", 1.0);  // exposed to day 3, mild (onset) to day 8
  const auto& t = plain->getTrajectory();
  CHECK(t.onset_index == 1);
  CHECK_FALSE(t.onsetTime(2.9).has_value());
  REQUIRE(t.onsetTime(3.0).has_value());
  CHECK(*t.onsetTime(30.0) == 3.0);
  // Starting after the marked stage means no onset
  auto late = s.infect(p, "hospital", 0.0, "hospitalised");
  CHECK(late->getTrajectory().onset_index == -1);
  // Starting in the marked stage means the onset is the start
  auto at_once = s.infect(p, "hospital", 2.0, "mild");
  REQUIRE(at_once->getTrajectory().onsetTime(2.0).has_value());
  CHECK(*at_once->getTrajectory().onsetTime(2.0) == 2.0);
}

TEST_CASE("Onset - a treated path that replaces the marked stage drops it") {
  Setup s(2);
  s.build({regimen("course", 0, 0, 0, 5)}, {}, {});
  Person& p = s.world.people[0];
  const auto rules = s.rules(
      "[{if_in: exposed, then: [{stage: recovered}]},"
      " {if_in: mild, then: [{stage: recovered}]}]");
  int rule = -1;
  // In the stage before the onset: the marked stage is replaced
  auto before = s.infect(p, "hospital", 0.0);
  REQUIRE(before->applyTreatedPath(rules, 1.0, 1, rule) ==
          TreatedPathResult::Applied);
  CHECK(before->getTrajectory().onset_index == -1);
  // In the marked stage itself: it was lived and stays
  auto during = s.infect(p, "hospital", 0.0);
  REQUIRE(during->applyTreatedPath(rules, 3.0, 1, rule) ==
          TreatedPathResult::Applied);
  CHECK(during->getTrajectory().onset_index == 1);
  CHECK(*during->getTrajectory().onsetTime(3.0) == 2.0);
}

TEST_CASE("Onset - recovery keeps the onset and the start in the last record") {
  Setup s(2);
  s.build({regimen("course", 0, 0, 0, 5)}, {}, {});
  Person& p = s.world.people[0];
  p.infection = s.infect(p, "plain", 1.0, "", 1.0);  // really infected on day 0
  s.epi->trackInfection(p.id);
  for (int d = 0; d < 12; ++d) s.day(d);
  REQUIRE_FALSE(p.infection);
  CHECK(p.immunity.last_start_day == 0.0f);
  // Onset on day 3, three days after the start of the infection
  CHECK(p.immunity.last_onset_offset == 3);
  // Never infected: no record at all
  CHECK(s.world.people[1].immunity.last_onset_offset == Immunity::kNoOnset);
}

TEST_CASE("Onset - a recovered person's anchor is the day the live one had") {
  // Infected at 1.2 but really 0.5 days before that, so at 0.7. Onset is the
  // first mild stage, at 3.2: day 3 for anyone counting from it
  const auto anchorAfter = [](int result_days, int last_day) {
    Setup s(3);
    addHouseholds(s, {3});
    s.categories = {category("household", {"residence"})};
    s.tests = {testSpec("assay", 0.0, 1.0, 0.0, result_days)};
    ResponseSpec trace = onPositive("trace", {0}, 2, true);
    trace.gates = {gate(1.0)};
    trace.lookback_onset = true;
    trace.if_no_onset = IfNoOnset::SampleDay;
    s.build({regimen("course", 0, 0, 0, 5)}, {},
            {testRequest("sample", s.id("mild"), 1), trace});
    s.runner->resolveContacts();
    Person& p = s.world.people[0];
    p.infection = s.infect(p, "plain", 1.2, "", 0.5);
    s.epi->trackInfection(p.id);
    for (int d = 0; d <= last_day; ++d) s.day(d);
    const auto pending = s.runner->sortedPending();
    REQUIRE(pending.size() == 2);  // the two housemates, at their gate
    CHECK(pending[0].anchor_day == pending[1].anchor_day);
    return std::make_pair(pending[0].anchor_day, p.infection != nullptr);
  };
  // Sampled on day 3, result a day later, the person still infected
  const auto live = anchorAfter(1, 4);
  CHECK(live.second);
  CHECK(live.first == 3);
  // The result comes back on day 15, long after recovery on day 8
  const auto recovered = anchorAfter(12, 15);
  CHECK_FALSE(recovered.second);
  CHECK(recovered.first == 3);
}

TEST_CASE("Onset - a lookback from onset needs a Trajectory that marks one") {
  Setup s(2);
  ResponseSpec r = testRequest("sample", s.id("mild"), 1);
  s.tests = {testSpec("assay", 1.0, 1.0)};
  r.lookback_onset = true;
  // The fixture marks onset stages, so this loads; then the same file against
  // a disease with none is refused
  s.build({regimen("course", 0, 0, 0, 5)}, {}, {r});
  CHECK_NOTHROW(s.runner->resolveContacts());
  ScopedTestFiles files{"june_no_onset"};
  std::string text = diseaseYaml();
  for (size_t at;
       (at = text.find("          onset: true\n")) != std::string::npos;)
    text.erase(at, std::string("          onset: true\n").size());
  Disease bare =
      DiseaseLoader::loadFromYAML(files.write("bare.yaml", text).string());
  CaseResponseConfig config;
  config.tests = s.tests;
  config.responses = {r};
  DrugManager drugs(std::move(config));
  Epidemiology epi(s.world, &bare, &s.logger);
  ResponseRunner runner(drugs, epi, s.world, bare, 1);
  try {
    runner.resolveContacts();
    FAIL("a lookback from onset with no onset stage must stop startup");
  } catch (const std::exception& e) {
    CHECK(has(e.what(), "no Trajectory"));
    CHECK(has(e.what(), "onset: true"));
  }
}

TEST_CASE("Onset - the disease file marks onset stages and test_height") {
  ScopedTestFiles files{"june_onset_loader"};
  const std::string good = diseaseYaml();
  Disease disease =
      DiseaseLoader::loadFromYAML(files.write("good.yaml", good).string());
  const auto& plain = disease.getTrajectories().at(0);
  CHECK(plain.stages.at(1).onset);
  CHECK_FALSE(plain.stages.at(0).onset);
  CHECK(plain.test_height == 1.0);
  CHECK(disease.getTrajectories().at(1).test_height == 0.5);
  const auto refused = [&](const std::string& from, const std::string& to) {
    std::string text = good;
    const size_t at = text.find(from);
    REQUIRE(at != std::string::npos);
    text.replace(at, from.size(), to);
    try {
      DiseaseLoader::loadFromYAML(files.write("bad.yaml", text).string());
    } catch (const std::exception& e) {
      return std::string(e.what());
    }
    return std::string();
  };
  CHECK(has(refused("onset: true", "onset: maybe"), "onset must be true"));
  CHECK(has(refused("test_height: 0.5", "test_height: 1.5"), "test_height"));
  CHECK(has(refused("test_height: 0.5", "test_height: -0.1"), "test_height"));

  // The last infection record holds a Trajectory in one byte, 255 meaning none
  const auto withTrajectories = [&](int count) {
    std::string many;
    for (int i = 0; i < count; ++i)
      many += "    - selection_key: path" + std::to_string(i) +
              "\n      probability: 0.5\n      severity: 0.0\n      stages:\n"
              "        - symptom_tag: exposed\n          completion_time: "
              "{type: constant, value: 2}\n        - symptom_tag: recovered\n";
    std::string text = good;
    const std::string head = "  trajectories:\n";
    const size_t from = text.find(head) + head.size();
    const size_t to = text.find("  transmission:");
    text.replace(from, to - from, many);
    try {
      DiseaseLoader::loadFromYAML(files.write("many.yaml", text).string());
    } catch (const std::exception& e) {
      return std::string(e.what());
    }
    return std::string();
  };
  CHECK(withTrajectories(255).empty());
  CHECK(has(withTrajectories(256), "at most 255 are supported"));
}

TEST_CASE(
    "Checkpoint - onset, prior infection days and pending samples survive") {
  using namespace june::simulator_fixture;
  ScopedTestFiles files{"june_test_checkpoint_samples"};
  const auto file = files.write("case_response.yaml", kSampleFile);
  Disease disease = DiseaseLoader::loadFromYAML(kDiseaseFile);
  const auto makeConfig = [&](WorldState& world) {
    Config config = makeSmallWorldConfig(world, "2020-01-10");
    config.simulation.case_response_file = file.string();
    return config;
  };
  std::vector<ResponseRunner::Pending> pending;
  {
    WorldState world;
    buildSmallWorld(world);
    Config config = makeConfig(world);
    Simulator simulator(world, config, nullptr,
                        "tests/configs/simulator_infection_seeds.yaml",
                        (files.directory() / "written.h5").string());
    world.people[2].infection = std::make_unique<Infection>(
        &disease, 3.0, &world.people[2], 11, kNoTransmissionContext, &world, "",
        -1, "mild", "", 2.0);
    world.people[4].immunity.last_start_day = 1.0f;
    world.people[4].immunity.last_trajectory = 1;
    world.people[4].immunity.last_onset_offset = 7;
    ResponseRunner* runner = simulator.getResponseRunner();
    REQUIRE(runner);
    const Transitions mild = {{0.0, disease.getSymptomId("exposed")},
                              {1.0, disease.getSymptomId("mild")}};
    runner->beginDay(4);
    for (PersonId id : {2, 4, 6}) runner->onEnter(id, mild, 1);
    runner->runDailyPass(4);  // three samples, results come back on day 6
    pending = runner->sortedPending();
    REQUIRE(pending.size() == 3);
    for (const auto& p : pending) {
      CHECK(p.kind == ResponseRunner::Pending::Result);
      CHECK(p.due == 6);
    }
    simulator.writeCheckpoint(4, "2020-01-05");
  }
  WorldState world;
  buildSmallWorld(world);
  Config config = makeConfig(world);
  Simulator simulator(world, config, nullptr,
                      "tests/configs/simulator_infection_seeds.yaml",
                      (files.directory() / "restored.h5").string());
  simulator.restoreFromCheckpoint(
      (files.directory() / "checkpoints" / "checkpoint_20200105_day004")
          .string());
  REQUIRE(simulator.getResponseRunner());
  CHECK(simulator.getResponseRunner()->sortedPending() == pending);
  REQUIRE(world.people[2].infection);
  const auto& restored = world.people[2].infection->getTrajectory();
  CHECK(restored.already_infected_days == 2.0);
  CHECK(restored.onset_index == 1);
  CHECK(world.people[4].immunity.last_onset_offset == 7);
  CHECK(world.people[3].immunity.last_onset_offset == Immunity::kNoOnset);
}

// =============================================================================
// The file: tests
// =============================================================================

TEST_CASE("Response file - a good file with tests and test responses loads") {
  ScopedTestFiles files("june_response_loader");
  const auto file = files.write("case_response.yaml", kTestFile);
  Disease disease = DiseaseLoader::loadFromYAML(kDiseaseFile);
  const CaseResponseConfig config =
      CaseResponseLoader::load(file.string(), disease);
  REQUIRE(config.tests.size() == 1);
  const TestSpec& t = config.tests[0];
  CHECK(t.name == "assay");
  CHECK(t.specificity == 0.98);
  CHECK(t.result_days_after == 2);
  CHECK(t.sensitivity(0.5) == 0.0);
  CHECK(t.sensitivity(2.0) == doctest::Approx(0.45));
  CHECK(t.sensitivity(5.0) == 0.9);
  CHECK(t.sensitivity(20.0) == 0.1);
  REQUIRE(config.responses.size() == 3);
  const ResponseSpec& first = config.responses[0];
  CHECK(first.test_index == 0);
  CHECK(first.drug_index == -1);
  const ResponseSpec& second = config.responses[1];
  CHECK(second.on_test_positive);
  CHECK(second.enters.empty());
  CHECK(second.requested_by == std::vector<int>{0});
  CHECK(second.trace_if_dead);
  CHECK(second.lookback_onset);
  CHECK(second.if_no_onset == IfNoOnset::SampleDay);
  CHECK(second.contact_category == 0);
}

TEST_CASE("Response file - every bad test or test response is refused") {
  const auto swappedTest = [](const std::string& from, const std::string& to) {
    std::string body = kTestFile;
    const size_t at = body.find(from);
    REQUIRE(at != std::string::npos);
    body.replace(at, from.size(), to);
    return loadError(body);
  };
  // the test
  CHECK(has(swappedTest("    specificity: 0.98\n", ""), "specificity"));
  CHECK(
      has(swappedTest("specificity: 0.98", "specificity: 1.2"), "specificity"));
  CHECK(
      has(swappedTest("    result_days_after: 2\n", ""), "result_days_after"));
  CHECK(has(swappedTest("days_to_waning: 8, days_to_finished: 14",
                        "days_to_waning: 2, days_to_finished: 14"),
            "days_to_waning"));
  CHECK(has(swappedTest("peak: 0.9", "peak: 1.5"), "peak"));
  CHECK(has(swappedTest("peak: 0.9,", "pek: 0.9,"), "pek"));
  // requested_by
  CHECK(has(swappedTest("test_positive: {requested_by: [test_cases]}",
                        "test_positive: {}"),
            "requested_by"));
  CHECK(has(swappedTest("requested_by: [test_cases]", "requested_by: [nobody]"),
            "nobody"));
  CHECK(has(swappedTest("requested_by: [test_cases]",
                        "requested_by: [treat_confirmed]"),
            "does not request a test"));
  CHECK(has(swappedTest("when: {enters: [mild]}",
                        "when: {enters: [mild], test_positive: "
                        "{requested_by: any}}"),
            "exactly one"));
  // the action
  CHECK(has(swappedTest("{test: assay}}\n    priority: 1",
                        "{test: other}}\n    priority: 1"),
            "other"));
  CHECK(has(swappedTest("action: {request_test: {test: assay}}\n    "
                        "priority: 1",
                        "action: {}\n    priority: 1"),
            "exactly one"));
  // trace_if_dead and the lookback
  CHECK(has(swappedTest("    trace_if_dead: true\n", "    trace_if_dead: 7\n"),
            "trace_if_dead"));
  CHECK(has(swappedTest("subjects: {contacts: household, lookback_from: onset, "
                        "if_no_onset: sample_day}",
                        "subjects: self"),
            "nothing to trace"));
  CHECK(has(swappedTest("lookback_from: onset, if_no_onset: sample_day",
                        "lookback_from: onset"),
            "if_no_onset"));
  CHECK(has(swappedTest("lookback_from: onset", "lookback_from: symptoms"),
            "symptoms"));
  CHECK(has(swappedTest("if_no_onset: sample_day", "if_no_onset: never"),
            "never"));
  CHECK(has(swappedTest(", lookback_from: onset, if_no_onset: sample_day",
                        ", if_no_onset: sample_day"),
            "without"));
  // an enters trigger has no sample to fall back to
  const std::string enters_with_sample = kTestFile;
  CHECK(has(loadError(enters_with_sample.substr(
                          0, enters_with_sample.find("  trace_cases:")) +
                      "  lookback_cases:\n"
                      "    when: {enters: [hospitalised]}\n"
                      "    subjects: {contacts: household, lookback_from: "
                      "onset, if_no_onset: sample_day}\n"
                      "    action: {request_test: {test: assay}}\n"
                      "    priority: 5\n"
                      "    cooldown_days: 3\n"),
            "has no sample"));
}

TEST_CASE("Seeds - already_infected_days is read, and refused where unread") {
  using june::InfectionSeedConfigLoader;
  ScopedTestFiles files{"june_seed_already"};
  const auto load = [&](const std::string& extra) {
    return InfectionSeedConfigLoader::loadFromFile(files.write(
        "seeds.yaml",
        "infection_seeds:\n  - name: late\n    type: exact\n"
        "    date: \"2020-02-01 08:00\"\n    geo_level: MGU\n" +
            extra + "    parameters:\n      units:\n        \"E1\": 2\n"));
  };
  CHECK(load("    already_infected_days: 3.5\n")
            .seeds.at(0)
            .already_infected_days == 3.5);
  CHECK(load("").seeds.at(0).already_infected_days == 0.0);
  const auto refused = [&](const std::string& extra) {
    try {
      load(extra);
    } catch (const std::exception& e) {
      return std::string(e.what());
    }
    return std::string();
  };
  CHECK(
      has(refused("    already_infected_days: -1\n"), "already_infected_days"));
  // A bulk CSV row cannot carry it, and a column for it is an error
  const auto csv = files.write(
      "seeds.csv",
      "name,date,type,geo_level,geo_unit,cases,already_infected_days\n"
      "b,2020-02-01 08:00,exact,MGU,E1,5,2\n");
  InfectionSeedConfig config;
  try {
    InfectionSeedConfigLoader::loadBulkCsvSeeds(csv.string(), config);
    FAIL("a column nothing reads must be refused");
  } catch (const std::exception& e) {
    CHECK(has(e.what(), "already_infected_days"));
  }
}

// =============================================================================
// The Contact window and links through networks and encounters
// =============================================================================

namespace {

ContactCategory encounterCategory(const std::string& name,
                                  std::vector<std::string> types,
                                  int lookback_days) {
  ContactCategory c;
  c.name = name;
  ContactLink link;
  link.kind = ContactLink::Encounters;
  link.encounter_types = std::move(types);
  link.lookback_days = lookback_days;
  c.links.push_back(std::move(link));
  return c;
}

ContactCategory networkCategory(const std::string& name,
                                const std::string& network) {
  ContactCategory c;
  c.name = name;
  ContactLink link;
  link.kind = ContactLink::Network;
  link.network = network;
  c.links.push_back(std::move(link));
  return c;
}

EncounterRecord attended(int32_t day, uint8_t slot, uint8_t type,
                         std::vector<PersonId> who) {
  EncounterRecord r;
  r.day = day;
  r.slot = slot;
  r.type = type;
  r.attendees = std::move(who);
  return r;
}

// Every person gets the partners listed for them, in a network called "friends"
void addFriends(
    Setup& s,
    const std::vector<std::pair<PersonId, std::vector<PersonId>>>& partners) {
  WorldState& w = s.world;
  w.network_names = {"friends"};
  for (Person& p : w.people) {
    p.network_meta_start = static_cast<uint32_t>(w.network_meta.size());
    p.network_meta_count = 0;
    for (const auto& [id, list] : partners)
      if (id == p.id) {
        w.network_meta.push_back(
            {0, static_cast<uint32_t>(w.network_partners.size()),
             static_cast<uint32_t>(list.size())});
        w.network_partners.insert(w.network_partners.end(), list.begin(),
                                  list.end());
        p.network_meta_count = 1;
      }
  }
  w.buildIndices();
}

}  // namespace

TEST_CASE("Response file - network and encounter links and the history floor") {
  ScopedTestFiles files("june_response_loader");
  const auto file = files.write(
      "case_response.yaml",
      contactFile("contact_history_days: 20\ncontact_categories:\n  close:\n"
                  "    links:\n"
                  "      - {network: friends}\n"
                  "      - {coordinated_encounters: [pub, gym], "
                  "lookback_days: 5}\n",
                  "    subjects: {contacts: close}\n"));
  Disease disease = DiseaseLoader::loadFromYAML(kDiseaseFile);
  const CaseResponseConfig config =
      CaseResponseLoader::load(file.string(), disease);
  CHECK(config.contact_history_days == 20);
  REQUIRE(config.contact_categories.size() == 1);
  REQUIRE(config.contact_categories[0].links.size() == 2);
  const ContactLink& net = config.contact_categories[0].links[0];
  CHECK(net.kind == ContactLink::Network);
  CHECK(net.network == "friends");
  const ContactLink& enc = config.contact_categories[0].links[1];
  CHECK(enc.kind == ContactLink::Encounters);
  CHECK(enc.encounter_types == std::vector<std::string>{"pub", "gym"});
  CHECK(enc.lookback_days == 5);
}

TEST_CASE(
    "Window - an encounters link offers who attended with the index case") {
  Setup s(12);
  s.world.encounter_type_names = {"pub", "gym"};
  s.categories = {encounterCategory("close", {"pub"}, 3)};
  s.build({regimen("course", 0, 0, 0, 5)}, {},
          {contactResponse("offer", s.id("mild"), {gate(1.0)}, 1)});
  s.runner->resolveContacts();
  REQUIRE(s.runner->windowActive());
  auto& window = s.runner->window();
  window.add(attended(5, 0, 0, {4, 5, 6}), s.world);  // today
  window.add(attended(4, 1, 0, {5, 7}), s.world);     // yesterday
  window.add(attended(2, 0, 0, {5, 8}), s.world);     // reaches day 2
  window.add(attended(1, 0, 0, {5, 9}), s.world);     // before the lookback
  window.add(attended(5, 1, 1, {5, 10}), s.world);    // another type
  window.add(attended(5, 2, 0, {1, 2}), s.world);     // without the index case
  triggerAll(s, {5}, 5);
  s.runner->runDailyPass(5);
  CHECK(s.stats().contacts_offered == 4);
  for (PersonId id : {4, 6, 7, 8}) CHECK(s.world.people[id].drug_courses);
  for (PersonId id : {1, 2, 9, 10, 11})
    CHECK_FALSE(s.world.people[id].drug_courses);
  CHECK_FALSE(s.world.people[5].drug_courses);
}

TEST_CASE(
    "Window - a lookback counts back from the response day when nothing else "
    "is said") {
  Setup s(12);
  s.world.encounter_type_names = {"pub"};
  s.categories = {encounterCategory("close", {"pub"}, 2)};
  s.build({regimen("course", 0, 0, 0, 5)}, {},
          {contactResponse("offer", s.id("mild"), {}, 1)});
  s.runner->resolveContacts();
  s.runner->window().add(attended(3, 0, 0, {5, 6}), s.world);  // day 3 reaches
  s.runner->window().add(attended(2, 0, 0, {5, 7}),
                         s.world);  // one day too old
  triggerAll(s, {5}, 5);
  CHECK(s.stats().contacts_offered == 1);
}

TEST_CASE(
    "Window - a lookback from onset reaches back N days and on to the day it "
    "is asked") {
  Setup s(12);
  s.world.encounter_type_names = {"pub"};
  s.categories = {encounterCategory("close", {"pub"}, 1)};
  s.tests = {testSpec("assay", 0.0, 1.0)};
  s.history_days = 10;  // nothing is forgotten in this test
  ResponseSpec trace = onPositive("trace", {0}, 2, true);
  trace.gates = {gate(1.0)};
  trace.lookback_onset = true;
  trace.if_no_onset = IfNoOnset::SampleDay;
  s.build({regimen("course", 0, 0, 0, 5)}, {},
          {testRequest("sample", s.id("mild"), 1), trace});
  s.runner->resolveContacts();
  // Infected on day 0, so the onset (the first mild stage) is day 2. The
  // lookback is one day, so it starts on day 1 and that day is included.
  Person& index = s.world.people[5];
  index.infection = s.infect(index, "plain", 0.0);
  auto& window = s.runner->window();
  window.add(attended(0, 0, 0, {5, 7}), s.world);  // two days before the onset
  window.add(attended(1, 0, 0, {5, 6}), s.world);  // the first day reached
  window.add(attended(2, 0, 0, {5, 8}), s.world);  // the onset day
  window.add(attended(3, 0, 0, {5, 9}), s.world);  // after the onset
  window.add(attended(4, 0, 0, {5, 10}), s.world);  // the day of the sample
  triggerAll(s, {5}, 4);
  s.runner->runDailyPass(4);  // the sample is taken
  s.runner->beginDay(5);
  s.runner->runDailyPass(5);  // the result comes back, the contacts are asked
  std::set<PersonId> asked;
  for (const auto& p : s.runner->sortedPending())
    if (p.response == 1) asked.insert(p.person);
  CHECK(asked == std::set<PersonId>{6, 8, 9, 10});
}

TEST_CASE(
    "Window - the least days kept are the longest lookback plus the longest "
    "wait") {
  const auto make = [](Setup& s, int lookback, int gate_days, int result_days) {
    s.world.encounter_type_names = {"pub"};
    s.categories = {encounterCategory("close", {"pub"}, lookback)};
    s.tests = {testSpec("assay", 0.0, 1.0, 0.0, result_days)};
    ResponseSpec ask = testRequest("sample", s.id("mild"), 1);
    ask.gates = {gate(1.0, gate_days)};
    ResponseSpec trace = onPositive("trace", {0}, 2, true);
    s.build({regimen("course", 0, 0, 0, 5)}, {}, {ask, trace});
  };
  Setup a(4);
  make(a, 7, 2, 3);
  a.runner->resolveContacts();
  CHECK(a.runner->retentionFloor() == 7 + 2 + 3);
  CHECK(a.runner->window().retention() == 12);
  // A longer wait or result delay raises it, a different lookback too
  Setup b(4);
  make(b, 4, 5, 1);
  b.runner->resolveContacts();
  CHECK(b.runner->retentionFloor() == 4 + 5 + 1);
  // A response that starts on entering a stage has no wait before it
  Setup c(4);
  c.world.encounter_type_names = {"pub"};
  c.categories = {encounterCategory("close", {"pub"}, 6)};
  c.build({regimen("course", 0, 0, 0, 5)}, {},
          {contactResponse("offer", c.id("mild"), {gate(1.0, 4)}, 1)});
  c.runner->resolveContacts();
  CHECK(c.runner->retentionFloor() == 6);
}

TEST_CASE("Window - contact_history_days may only raise the floor") {
  const auto build = [](Setup& s, int history) {
    s.world.encounter_type_names = {"pub"};
    s.categories = {encounterCategory("close", {"pub"}, 6)};
    s.history_days = history;
    s.build({regimen("course", 0, 0, 0, 5)}, {},
            {contactResponse("offer", s.id("mild"), {}, 1)});
  };
  Setup more(4);
  build(more, 15);
  more.runner->resolveContacts();
  CHECK(more.runner->retentionFloor() == 6);
  CHECK(more.runner->window().retention() == 15);
  Setup less(4);
  build(less, 5);
  try {
    less.runner->resolveContacts();
    FAIL("a history shorter than the floor must stop startup");
  } catch (const std::runtime_error& e) {
    CHECK(has(e.what(), "contact_history_days"));
    CHECK(has(e.what(), "6"));
  }
  // Nothing reads the window, so a history is a mistake
  Setup none(4);
  none.history_days = 9;
  none.build({regimen("course", 0, 0, 0, 5)}, {},
             {response("treat", {none.id("mild")}, {}, 1)});
  try {
    none.runner->resolveContacts();
    FAIL("a history with no encounter link must stop startup");
  } catch (const std::runtime_error& e) {
    CHECK(has(e.what(), "no response reads encounter attendance"));
  }
}

TEST_CASE(
    "Window - a lookback past the retention is counted and does not stop the "
    "run") {
  Setup s(12);
  s.world.encounter_type_names = {"pub"};
  s.categories = {encounterCategory("close", {"pub"}, 4)};
  s.tests = {testSpec("assay", 0.0, 1.0, 1.0)};  // still positive on day 20
  ResponseSpec trace = onPositive("trace", {0}, 2, true);
  trace.lookback_onset = true;
  trace.if_no_onset = IfNoOnset::SampleDay;
  s.build({regimen("course", 0, 0, 0, 5)}, {},
          {testRequest("sample", s.id("mild"), 1), trace});
  s.runner->resolveContacts();
  CHECK(s.runner->window().retention() == 4 + 1 + 1);
  // Infected on day 1: the onset is day 3. The window keeps days 14 on at
  // day 20, so a lookback from day 3 reaches days already forgotten.
  s.world.people[0].infection = s.infect(s.world.people[0], "plain", 1.0);
  s.runner->window().add(attended(20, 0, 0, {0, 1}), s.world);
  triggerAll(s, {0}, 20);
  s.runner->runDailyPass(20);  // sample
  s.runner->runDailyPass(21);  // result, contacts looked up
  CHECK(s.stats(1).lookbacks_past_retention == 1);
  CHECK(s.stats(1).triggered == 1);
}

TEST_CASE(
    "Network - a link reaches the partners, once each, the index left out") {
  Setup s(10);
  addFriends(s, {{3, {7, 2, 7, 3}}, {5, {1}}});
  s.categories = {networkCategory("friends", "friends")};
  s.build({regimen("course", 0, 0, 0, 5)}, {},
          {contactResponse("offer", s.id("mild"), {gate(1.0)}, 1)});
  s.runner->resolveContacts();
  CHECK(s.runner->contactsOf(s.world.people[3], 0) ==
        std::vector<PersonId>{2, 7});
  CHECK(s.runner->contactsOf(s.world.people[4], 0).empty());
  triggerAll(s, {3}, 5);
  s.runner->runDailyPass(5);
  CHECK(s.stats().contacts_offered == 2);
  CHECK(s.world.people[2].drug_courses);
  CHECK(s.world.people[7].drug_courses);
}

TEST_CASE("Network - a link names a network the world has") {
  Setup s(4);
  addFriends(s, {});
  s.categories = {networkCategory("kin", "relatives")};
  s.build({regimen("course", 0, 0, 0, 5)}, {},
          {contactResponse("offer", s.id("mild"), {}, 1)});
  try {
    s.runner->resolveContacts();
    FAIL("an unknown network must stop startup");
  } catch (const std::runtime_error& e) {
    CHECK(has(e.what(), "relatives"));
  }
}

TEST_CASE("Window - an unknown encounter type stops startup naming it") {
  Setup s(4);
  s.world.encounter_type_names = {"pub"};
  s.categories = {encounterCategory("close", {"pub", "karaoke"}, 3)};
  s.build({regimen("course", 0, 0, 0, 5)}, {},
          {contactResponse("offer", s.id("mild"), {}, 1)});
  try {
    s.runner->resolveContacts();
    FAIL("an unknown encounter type must stop startup");
  } catch (const std::runtime_error& e) {
    CHECK(has(e.what(), "karaoke"));
  }
}

TEST_CASE(
    "Contacts - a request for someone no rank holds is an error, not dropped") {
  // Friends 40 and 41 are on no rank of this one rank world
  Setup s(10);
  addFriends(s, {{3, {2, 40}}});
  s.categories = {networkCategory("friends", "friends")};
  s.build({regimen("course", 0, 0, 0, 5)}, {},
          {contactResponse("offer", s.id("mild"), {gate(1.0)}, 1)});
  s.runner->resolveContacts();
  triggerAll(s, {3}, 5);
  CHECK(s.runner->outboxSize() == 1);
  try {
    s.runner->runDailyPass(5);
    FAIL("a contact on no rank must stop the run");
  } catch (const std::runtime_error& e) {
    CHECK(has(e.what(), "no rank holds"));
  }
}

TEST_CASE("Window - the window hash sees the window") {
  Setup s(6);
  s.world.encounter_type_names = {"pub"};
  s.categories = {encounterCategory("close", {"pub"}, 3)};
  s.build({regimen("course", 0, 0, 0, 5)}, {},
          {contactResponse("offer", s.id("mild"), {}, 1)});
  s.runner->resolveContacts();
  const uint64_t before = s.runner->windowHash();
  s.runner->window().add(attended(0, 0, 0, {1, 2}), s.world);
  CHECK(s.runner->windowHash() != before);
}

TEST_CASE("Checkpoint - the Contact window survives a restore") {
  using namespace june::simulator_fixture;
  ScopedTestFiles files{"june_window_checkpoint"};
  const auto file = files.write(
      "case_response.yaml",
      "drugs:\n"
      "  av:\n"
      "    regimens:\n"
      "      treatment: {days_to_effective: 1, days_to_waning: 5, "
      "days_to_finished: 5}\n"
      "contact_categories:\n"
      "  close:\n"
      "    links: [{coordinated_encounters: [pub], lookback_days: 3}]\n"
      "responses:\n"
      "  trace:\n"
      "    when: {enters: [mild]}\n"
      "    subjects: {contacts: close}\n"
      "    action: {give_drug: {drug: av, regimen: treatment}}\n"
      "    priority: 1\n"
      "    cooldown_days: 7\n");
  const auto makeConfig = [&](WorldState& world) {
    world.encounter_type_names = {"pub"};
    Config config = makeSmallWorldConfig(world, "2020-01-10");
    config.simulation.case_response_file = file.string();
    return config;
  };
  std::vector<EncounterRecord> records;
  uint64_t hash = 0;
  {
    WorldState world;
    buildSmallWorld(world);
    Config config = makeConfig(world);
    Simulator simulator(world, config, nullptr,
                        "tests/configs/simulator_infection_seeds.yaml",
                        (files.directory() / "written.h5").string());
    ResponseRunner* runner = simulator.getResponseRunner();
    REQUIRE(runner);
    REQUIRE(runner->windowActive());
    runner->window().add(attended(3, 0, 0, {1, 2, 5}), world);
    runner->window().add(attended(4, 2, 0, {5, 7}), world);
    runner->window().add(attended(4, 1, 0, {8, 9}), world);
    runner->beginDay(4);
    records = runner->window().sortedRecords();
    REQUIRE(records.size() == 3);
    hash = runner->windowHash();
    CHECK(hash != 0);
    simulator.writeCheckpoint(4, "2020-01-05");
  }
  WorldState world;
  buildSmallWorld(world);
  Config config = makeConfig(world);
  Simulator simulator(world, config, nullptr,
                      "tests/configs/simulator_infection_seeds.yaml",
                      (files.directory() / "restored.h5").string());
  simulator.restoreFromCheckpoint(
      (files.directory() / "checkpoints" / "checkpoint_20200105_day004")
          .string());
  ResponseRunner* runner = simulator.getResponseRunner();
  REQUIRE(runner);
  runner->beginDay(4);
  const auto restored = runner->window().sortedRecords();
  REQUIRE(restored.size() == records.size());
  for (size_t i = 0; i < records.size(); ++i) {
    CHECK(restored[i].day == records[i].day);
    CHECK(restored[i].slot == records[i].slot);
    CHECK(restored[i].type == records[i].type);
    CHECK(restored[i].attendees == records[i].attendees);
  }
  CHECK(runner->windowHash() == hash);
  CHECK(runner->window().contactsOf(5, 0, 4, {0}) ==
        std::vector<PersonId>{1, 2, 7});
}

// =============================================================================
// Stock
// =============================================================================

namespace {

// A response that gives regimen `regimen_index` of drug 0 and, when the drug
// has a stock, waits up to `wait` days for it
ResponseSpec stocked(const std::string& name, uint16_t stage, int priority,
                     int wait, int regimen_index = 0) {
  ResponseSpec r =
      response(name, {stage}, {gate(1.0)}, priority, 0, 0, regimen_index);
  r.max_wait_days = wait;
  return r;
}

DrugStock stockOf(int64_t initial, std::vector<int> priority,
                  int64_t resupply = 0, int every = 0) {
  DrugStock st;
  st.initial = initial;
  st.priority = std::move(priority);
  st.resupply_courses = resupply;
  st.resupply_every_days = every;
  return st;
}

std::set<PersonId> withCourse(const Setup& s) {
  std::set<PersonId> out;
  for (const Person& p : s.world.people)
    if (p.drug_courses) out.insert(p.id);
  return out;
}

// The `n` people of `ids` with the lowest keys in the cell (tier, day)
std::set<PersonId> lowestKeys(const std::vector<PersonId>& ids, size_t n,
                              int tier, int day, uint64_t seed = 99) {
  std::vector<std::pair<uint64_t, PersonId>> keyed;
  for (const PersonId id : ids)
    keyed.push_back({ResponseRunner::stockKey(seed, id, 0, tier, day), id});
  std::sort(keyed.begin(), keyed.end());
  std::set<PersonId> out;
  for (size_t i = 0; i < n; ++i) out.insert(keyed[i].second);
  return out;
}

std::vector<PersonId> range(PersonId from, PersonId to) {
  std::vector<PersonId> out;
  for (PersonId i = from; i < to; ++i) out.push_back(i);
  return out;
}

void enter(Setup& s, PersonId id, const char* stage, int day) {
  const Transitions t = {{0.0, s.id("exposed")}, {1.0, s.id(stage)}};
  s.runner->beginDay(day);
  s.runner->onEnter(id, t, 1);
}

}  // namespace

TEST_CASE("Stock - a pile that runs out serves the lowest keys in the cell") {
  const auto served = [](std::vector<PersonId> order) {
    Setup s(20);
    s.stock = stockOf(6, {0});
    s.build({regimen("course", 0, 0, 0, 5)}, {},
            {stocked("a", s.id("mild"), 1, 0)});
    triggerAll(s, std::move(order), 5);
    s.runner->runDailyPass(5);
    CHECK(s.stats().requested == 20);
    CHECK(s.stats().courses_started == 6);
    CHECK(s.stats().expired_no_stock == 14);
    CHECK(s.runner->stockLevel(0) == 0);
    return withCourse(s);
  };
  const auto forward = served(range(0, 20));
  auto backward = range(0, 20);
  std::reverse(backward.begin(), backward.end());
  CHECK(forward.size() == 6);
  CHECK(forward == served(backward));
  CHECK(forward == lowestKeys(range(0, 20), 6, 0, 5));
}

TEST_CASE("Stock - the earliest request goes first inside a response") {
  Setup s(6);
  // Nothing at first, then two courses on days 4 and 8
  s.stock = stockOf(0, {0}, 2, 4);
  s.build({regimen("course", 0, 0, 0, 5)}, {},
          {stocked("a", s.id("mild"), 1, 6)});
  for (int d = 1; d <= 8; ++d) {
    if (d == 2)
      for (PersonId id : {0, 1, 2}) enter(s, id, "mild", d);
    if (d == 4)
      for (PersonId id : {3, 4, 5}) enter(s, id, "mild", d);
    s.runner->runDailyPass(d);
    if (d == 3) CHECK(s.started() == 0);
    if (d == 4) {
      // Two courses for the three who asked on day 2, none for the later ones
      CHECK(withCourse(s) == lowestKeys({0, 1, 2}, 2, 0, 2));
      CHECK(s.runner->stockLevel(0) == 0);
    }
  }
  // Day 8: the one still waiting from day 2 (its last day) goes first, then
  // one of the three from day 4
  const auto got = withCourse(s);
  CHECK(got.size() == 4);
  for (PersonId id : {0, 1, 2}) CHECK(got.count(id) == 1);
  CHECK(s.stats().expired_no_stock == 0);
  CHECK(s.stats().courses_started == 4);
}

TEST_CASE("Stock - a response is served fully before the next gets any") {
  const auto run = [](int64_t initial) {
    Setup s(12);
    // The response that came first in the file is last in the stock's order
    s.stock = stockOf(initial, {1, 0});
    s.build({regimen("course", 0, 0, 0, 5)}, {},
            {stocked("a", s.id("mild"), 1, 0),
             stocked("b", s.id("hospitalised"), 2, 0)});
    for (PersonId id : range(0, 6)) enter(s, id, "mild", 5);
    for (PersonId id : range(6, 12)) enter(s, id, "hospitalised", 5);
    s.runner->runDailyPass(5);
    return std::make_pair(s.stats(0).courses_started,
                          s.stats(1).courses_started);
  };
  CHECK(run(4) == std::make_pair<int64_t, int64_t>(0, 4));
  CHECK(run(6) == std::make_pair<int64_t, int64_t>(0, 6));
  CHECK(run(8) == std::make_pair<int64_t, int64_t>(2, 6));
}

TEST_CASE("Stock - a resupply arrives on its day and the rest carries over") {
  Setup s(10);
  s.stock = stockOf(0, {0}, 3, 3);
  s.build({regimen("course", 0, 0, 0, 5)}, {},
          {stocked("a", s.id("mild"), 1, 20)});
  for (PersonId id : range(0, 10)) enter(s, id, "mild", 1);
  for (int d = 1; d <= 10; ++d) {
    s.runner->runDailyPass(d);
    const int expected = d < 3 ? 0 : d < 6 ? 3 : d < 9 ? 6 : 9;
    CHECK(s.started() == expected);
  }
  CHECK(s.runner->stockLevel(0) == 0);
  // A pile nobody asks for carries over
  Setup t(2);
  t.stock = stockOf(5, {0}, 1, 2);
  t.build({regimen("course", 0, 0, 0, 5)}, {},
          {stocked("a", t.id("mild"), 1, 0)});
  for (int d = 1; d <= 4; ++d) t.runner->runDailyPass(d);
  CHECK(t.runner->stockLevel(0) == 7);
}

TEST_CASE("Stock - a request waits its days and then expires, counted") {
  Setup s(4);
  s.stock = stockOf(0, {0, 1}, 3, 6);
  s.build({regimen("course", 0, 0, 0, 5)}, {},
          {stocked("wait2", s.id("mild"), 1, 2),
           stocked("now", s.id("hospitalised"), 2, 0)});
  for (PersonId id : {0, 1}) enter(s, id, "mild", 1);
  for (PersonId id : {2, 3}) enter(s, id, "hospitalised", 1);
  s.runner->runDailyPass(1);
  // Wait 0 is dropped the day it is made, wait 2 is still waiting
  CHECK(s.stats(1).expired_no_stock == 2);
  CHECK(s.stats(0).expired_no_stock == 0);
  s.runner->runDailyPass(2);
  CHECK(s.stats(0).expired_no_stock == 0);
  s.runner->runDailyPass(3);  // its last day: day 1 and 2 more
  CHECK(s.stats(0).expired_no_stock == 2);
  CHECK(s.runner->sortedPending().empty());
}

TEST_CASE("Stock - a person already on a course does not use the pile") {
  Setup s(4);
  s.stock = stockOf(2, {0, 1});
  s.build({regimen("course", 0, 0, 0, 5)}, {},
          {stocked("a", s.id("mild"), 1, 3),
           stocked("b", s.id("hospitalised"), 2, 3)});
  // Person 0 is on a course already
  REQUIRE(s.drugs->startCourse(s.world.people[0],
                               s.drugs->config().drugs[0].regimens[0], 5.0));
  enter(s, 0, "mild", 5);
  enter(s, 1, "mild", 5);
  // Person 2 asks twice, through both responses
  enter(s, 2, "mild", 5);
  enter(s, 2, "hospitalised", 5);
  s.runner->runDailyPass(5);
  CHECK(s.stats(0).blocked_by_course == 1);
  // The pile of two went to persons 1 and 2, one each
  CHECK(s.runner->stockLevel(0) == 0);
  CHECK(withCourse(s) == std::set<PersonId>{0, 1, 2});
  // The second request of person 2 stays waiting until its turn comes, and is
  // then found blocked, without using anything
  s.runner->runDailyPass(6);
  CHECK(s.stats(1).blocked_by_course == 1);
  CHECK(s.runner->stockLevel(0) == 0);
}

TEST_CASE("Stock - a dead person in the queue is dropped and counted") {
  Setup s(2);
  s.stock = stockOf(0, {0}, 1, 3);
  s.build({regimen("course", 0, 0, 0, 5)}, {},
          {stocked("a", s.id("mild"), 1, 9)});
  enter(s, 0, "mild", 1);
  s.runner->runDailyPass(1);
  s.world.people[0].is_dead = true;
  s.runner->runDailyPass(2);
  CHECK(s.stats().dropped_dead == 1);
  s.runner->runDailyPass(3);  // the delivery: nobody is left to take it
  CHECK(s.started() == 0);
  CHECK(s.runner->stockLevel(0) == 1);
}

TEST_CASE("Stock - the state hash sees the level and the waiting queue") {
  const auto hashes = [](int64_t initial, bool request) {
    Setup s(3);
    s.stock = stockOf(initial, {0});
    s.build({regimen("course", 0, 0, 0, 5)}, {},
            {stocked("a", s.id("mild"), 1, 5)});
    if (request) enter(s, 1, "mild", 1);
    s.runner->runDailyPass(1);
    return std::make_pair(s.runner->stockHash(), s.runner->stateHash());
  };
  CHECK(hashes(3, false).first != hashes(0, false).first);
  CHECK(hashes(0, true).second != hashes(0, false).second);
  CHECK(hashes(0, true) == hashes(0, true));
}

namespace {

// A drug with a stock and two responses that give it
const char* kStockFile =
    "drugs:\n"
    "  av:\n"
    "    stock: {initial: 50, resupply: {courses: 5, per_days: 7}, priority: "
    "[second, first]}\n"
    "    regimens:\n"
    "      treatment: {days_to_effective: 1, days_to_waning: 5, "
    "days_to_finished: 5}\n"
    "responses:\n"
    "  first:\n"
    "    when: {enters: [mild]}\n"
    "    subjects: self\n"
    "    action: {give_drug: {drug: av, regimen: treatment, max_wait_days: "
    "3}}\n"
    "    priority: 1\n"
    "    cooldown_days: 7\n"
    "  second:\n"
    "    when: {enters: [hospitalised]}\n"
    "    subjects: self\n"
    "    action: {give_drug: {drug: av, regimen: treatment, max_wait_days: "
    "0}}\n"
    "    priority: 2\n"
    "    cooldown_days: 7\n";

std::string stockError(const std::string& from, const std::string& to) {
  std::string body = kStockFile;
  const size_t at = body.find(from);
  REQUIRE(at != std::string::npos);
  body.replace(at, from.size(), to);
  return loadError(body);
}

}  // namespace

TEST_CASE("Response file - a stock loads with its order and its waits") {
  ScopedTestFiles files("june_response_loader");
  const auto file = files.write("case_response.yaml", kStockFile);
  Disease disease = DiseaseLoader::loadFromYAML(kDiseaseFile);
  const CaseResponseConfig config =
      CaseResponseLoader::load(file.string(), disease);
  REQUIRE(config.drugs[0].stock);
  const DrugStock& stock = *config.drugs[0].stock;
  CHECK(stock.initial == 50);
  CHECK(stock.resupply_courses == 5);
  CHECK(stock.resupply_every_days == 7);
  CHECK(stock.priority == std::vector<int>{1, 0});
  CHECK(config.responses[0].max_wait_days == 3);
  CHECK(config.responses[1].max_wait_days == 0);
}

TEST_CASE("Response file - every bad stock is refused with a reason") {
  CHECK(stockError("priority: [second, first]}", "priority: [first]}")
            .find("leaves out response 'second'") != std::string::npos);
  CHECK(has(stockError("priority: [second, first]}", "priority: [second, "
                                                       "first, first]}"),
            "'first' twice"));
  CHECK(has(stockError("priority: [second, first]}", "priority: [second, "
                                                       "first, ghost]}"),
            "ghost"));
  CHECK(has(stockError(", priority: [second, first]}", "}"), "priority"));
  CHECK(has(stockError("initial: 50, ", ""), "initial"));
  CHECK(has(stockError("initial: 50", "initial: -1"), "initial"));
  CHECK(has(stockError("per_days: 7", "per_days: 0"), "per_days"));
  CHECK(has(stockError("courses: 5", "courses: 0"), "courses"));
  CHECK(has(stockError("per_days: 7}", "per_dayz: 7}"), "per_dayz"));
  CHECK(has(stockError("regimen: treatment, max_wait_days: 3", "regimen: "
                                                               "treatment"),
            "max_wait_days"));
  CHECK(has(stockError("max_wait_days: 3", "max_wait_days: -1"),
            "max_wait_days"));
  // A wait for a drug that has no stock
  CHECK(has(stockError("    stock: {initial: 50, resupply: {courses: 5, "
                       "per_days: 7}, priority: [second, first]}\n",
                       ""),
            "no stock to wait for"));
}

TEST_CASE("Response file - a response outside the priority list is refused") {
  // The list names the other drug's response
  std::string body = kStockFile;
  body.replace(body.find("    regimens:"), 0,
               "");  // keep the file as it is
  body +=
      "  third:\n"
      "    when: {enters: [asymptomatic]}\n"
      "    subjects: self\n"
      "    action: {give_drug: {drug: av, regimen: treatment, "
      "max_wait_days: 1}}\n"
      "    priority: 3\n"
      "    cooldown_days: 7\n";
  CHECK(has(loadError(body), "leaves out response 'third'"));
}

TEST_CASE("Checkpoint - waiting requests and the stock level survive a restore") {
  using namespace june::simulator_fixture;
  ScopedTestFiles files{"june_stock_checkpoint"};
  std::string body = kStockFile;
  body.replace(body.find("initial: 50, resupply: {courses: 5, per_days: 7}"),
               std::string("initial: 50, resupply: {courses: 5, per_days: 7}")
                   .size(),
               "initial: 1");
  body.replace(body.find("max_wait_days: 3"), 16, "max_wait_days: 9");
  const auto file = files.write("case_response.yaml", body);
  const auto makeConfig = [&](WorldState& world, const std::string& path) {
    Config config = makeSmallWorldConfig(world, "2020-01-10");
    config.simulation.case_response_file = path;
    return config;
  };

  std::vector<ResponseRunner::Pending> pending;
  {
    WorldState world;
    buildSmallWorld(world);
    Config config = makeConfig(world, file.string());
    Simulator simulator(world, config, nullptr,
                        "tests/configs/simulator_infection_seeds.yaml",
                        (files.directory() / "written.h5").string());
    ResponseRunner* runner = simulator.getResponseRunner();
    REQUIRE(runner);
    const Disease disease = DiseaseLoader::loadFromYAML(kDiseaseFile);
    const Transitions mild = {{0.0, disease.getSymptomId("exposed")},
                              {1.0, disease.getSymptomId("mild")}};
    runner->beginDay(4);
    for (PersonId id : {3, 7, 12}) runner->onEnter(id, mild, 1);
    runner->runDailyPass(4);
    pending = runner->sortedPending();
    // One course went out, two requests wait for the next delivery
    REQUIRE(std::count_if(pending.begin(), pending.end(), [](const auto& p) {
              return p.kind == ResponseRunner::Pending::Waiting;
            }) == 2);
    CHECK(runner->stockLevel(0) == 0);
    simulator.writeCheckpoint(4, "2020-01-05");
  }
  const auto cp =
      (files.directory() / "checkpoints" / "checkpoint_20200105_day004")
          .string();
  {
    WorldState world;
    buildSmallWorld(world);
    Config config = makeConfig(world, file.string());
    Simulator simulator(world, config, nullptr,
                        "tests/configs/simulator_infection_seeds.yaml",
                        (files.directory() / "restored.h5").string());
    simulator.restoreFromCheckpoint(cp);
    ResponseRunner* runner = simulator.getResponseRunner();
    CHECK(runner->sortedPending() == pending);
    CHECK(runner->stockLevel(0) == 0);
  }
  // The same checkpoint read by a run whose drug has no stock is refused
  std::string unlimited = kGoodFile;
  const auto other = files.write("other.yaml", unlimited);
  WorldState world;
  buildSmallWorld(world);
  Config config = makeConfig(world, other.string());
  Simulator simulator(world, config, nullptr,
                      "tests/configs/simulator_infection_seeds.yaml",
                      (files.directory() / "refused.h5").string());
  try {
    simulator.restoreFromCheckpoint(cp);
    FAIL("a checkpoint with a stock was read by a run with none");
  } catch (const std::exception& e) {
    CHECK(has(e.what(), "stock of drugs [av]"));
  }
}

// =============================================================================
// Routine testing, group subjects and active_when
// =============================================================================

namespace {

// Every person of the group, once in each period of `period` days
ResponseSpec routine(const std::string& name, int period, bool same_day,
                     int priority, int cooldown = 0) {
  ResponseSpec r = response(name, {}, {gate(1.0)}, priority, cooldown);
  r.every_days = period;
  r.same_day = same_day;
  r.group = true;
  return r;
}

void passes(Setup& s, int from, int to) {
  for (int d = from; d < to; ++d) {
    s.runner->beginDay(d);
    s.runner->runDailyPass(d);
  }
}

// A world metric of the people who are infected now, set to `n` by hand
struct Gauge {
  ObservedMetrics m;
  explicit Gauge(Setup& s) {
    m.declare("sick", {"infection", "world", "", ""});
    m.resolve(s.world, s.disease);
    m.require("sick");
  }
  void set(Setup& s, int n) {
    // A world metric counts observations, so a small world is observed again
    const size_t people = s.world.people.size();
    for (int i = 0; i < n; ++i)
      m.onPresent(s.world.people[static_cast<size_t>(i) % people],
                  s.id("mild"));
    m.reduce();
  }
};

PolicyTrigger onAt(int64_t activate, int64_t deactivate) {
  PolicyTrigger t;
  t.metric = "sick";
  t.activate_at = activate;
  t.deactivate_at = deactivate;
  return t;
}

}  // namespace

TEST_CASE("Routine - each person is reached once a period, spread over it") {
  Setup s(7000);
  s.build({regimen("course", 0, 0, 0, 1)}, {},
          {routine("weekly", 7, false, 1)});
  s.runner->resolveContacts();
  // A course asked for on day d starts on d + 1. A finished course of the
  // drug is replaced by the next one, so the start day is read each period.
  passes(s, 0, 7);
  std::vector<int> per_day(7, 0);
  std::vector<double> first;
  for (const Person& p : s.world.people) {
    REQUIRE(p.drug_courses);
    first.push_back(p.drug_courses->courses.front().start_day);
    REQUIRE(first.back() >= 1.0);
    REQUIRE(first.back() <= 7.0);
    ++per_day[static_cast<size_t>(first.back()) - 1];
  }
  for (int n : per_day) CHECK(n == doctest::Approx(1000).epsilon(0.12));
  CHECK(s.stats().triggered == 7000);
  passes(s, 7, 14);
  for (const Person& p : s.world.people)
    CHECK(p.drug_courses->courses.front().start_day ==
          first[static_cast<size_t>(p.id)] + 7.0);
  CHECK(s.stats().triggered == 14000);
}

TEST_CASE("Routine - a person's day is the one the hash gives") {
  Setup s(300);
  s.build({regimen("course", 0, 0, 0, 1)}, {}, {routine("weekly", 7, false, 1)});
  s.runner->resolveContacts();
  passes(s, 0, 7);
  for (const Person& p : s.world.people) {
    REQUIRE(p.drug_courses);
    CHECK(p.drug_courses->courses.front().start_day ==
          ResponseRunner::routineDay(99, "weekly", p.id, 7) + 1.0);
  }
  // The day depends on the response name and the seed
  int same_name = 0, same_seed = 0;
  for (PersonId id = 0; id < 300; ++id) {
    same_name += ResponseRunner::routineDay(99, "weekly", id, 7) ==
                 ResponseRunner::routineDay(99, "other", id, 7);
    same_seed += ResponseRunner::routineDay(99, "weekly", id, 7) ==
                 ResponseRunner::routineDay(98, "weekly", id, 7);
  }
  CHECK(same_name < 100);
  CHECK(same_seed < 100);
}

TEST_CASE("Routine - same_day puts everyone on the first day of each period") {
  Setup s(50);
  s.build({regimen("course", 0, 0, 0, 1)}, {}, {routine("weekly", 7, true, 1)});
  s.runner->resolveContacts();
  for (const double expected : {1.0, 8.0, 15.0}) {
    passes(s, static_cast<int>(expected) - 1, static_cast<int>(expected) + 6);
    for (const Person& p : s.world.people) {
      REQUIRE(p.drug_courses);
      CHECK(p.drug_courses->courses.front().start_day == expected);
    }
  }
  CHECK(s.stats().triggered == 150);
}

TEST_CASE("Routine - only the group is reached, and the dead are not") {
  Setup s(40);
  for (auto& p : s.world.people) p.age = (p.id % 2) ? 70.0f : 30.0f;
  s.world.people[39].age = 95.0f;  // old, but excluded below
  s.world.people[5].is_dead = true;
  ResponseSpec r = routine("weekly", 3, true, 1);
  r.selection.push_back(criterion("age", ">=", PropertyValue(65)));
  r.exclude.push_back(criterion("age", ">=", PropertyValue(90)));
  s.build({regimen("course", 0, 0, 0, 1)}, {}, {r});
  s.runner->resolveContacts();
  passes(s, 0, 1);
  for (const Person& p : s.world.people)
    CHECK((p.drug_courses != nullptr) ==
          (p.id % 2 == 1 && p.id != 5 && p.id != 39));
  // 18 odd people below 90 and alive: 20 odd, less the dead one and person 39
  CHECK(s.stats().triggered == 18);
  CHECK(s.stats().not_selected == 0);
}

TEST_CASE("Routine - a response with no filter reaches everyone alive") {
  Setup s(10);
  s.world.people[2].is_dead = true;
  s.build({regimen("course", 0, 0, 0, 1)}, {}, {routine("all", 1, true, 1)});
  s.runner->resolveContacts();
  passes(s, 0, 1);
  CHECK(s.stats().triggered == 9);
}

TEST_CASE("Active - a response asks for nothing while its trigger is off") {
  Setup s(10);
  ResponseSpec r = routine("daily", 1, true, 1);
  r.active_when = onAt(3, 1);
  s.build({regimen("course", 0, 0, 0, 1)}, {}, {r});
  s.runner->resolveContacts();
  Gauge gauge(s);
  s.runner->setObservedMetrics(&gauge.m);

  passes(s, 0, 1);  // off, metric 0
  CHECK(s.stats().triggered == 0);
  CHECK(s.stats().skipped_inactive == 10);
  gauge.set(s, 5);
  passes(s, 1, 2);  // the day the metric rises is still off
  CHECK(s.stats().triggered == 0);
  CHECK(s.stats().skipped_inactive == 20);
  passes(s, 2, 3);  // on from the next day
  CHECK(s.stats().triggered == 10);
  CHECK(s.stats().skipped_inactive == 20);
  CHECK(s.started() == 10);
  gauge.set(s, 0);
  passes(s, 3, 4);  // on for the day the metric falls
  CHECK(s.stats().triggered == 20);
  passes(s, 4, 5);
  CHECK(s.stats().triggered == 20);
  CHECK(s.stats().skipped_inactive == 30);
  // Between the thresholds nothing changes either way
  gauge.set(s, 2);
  passes(s, 5, 6);
  CHECK(s.stats().skipped_inactive == 40);
  gauge.set(s, 5);
  passes(s, 6, 8);
  gauge.set(s, 2);
  passes(s, 8, 9);
  CHECK(s.stats().triggered == 40);
  CHECK(s.stats().skipped_inactive == 50);
}

TEST_CASE("Active - an enters response is gated the same way") {
  Setup s(6);
  ResponseSpec r = response("treat", {s.id("mild")}, {gate(1.0)}, 1);
  r.active_when = onAt(3, 1);
  s.build({regimen("course", 0, 0, 0, 5)}, {}, {r});
  Gauge gauge(s);
  s.runner->setObservedMetrics(&gauge.m);
  triggerAll(s, {0, 1}, 5);
  s.runner->runDailyPass(5);  // off
  CHECK(s.started() == 0);
  CHECK(s.stats().skipped_inactive == 2);
  CHECK(s.stats().triggered == 0);
  gauge.set(s, 4);
  s.runner->runDailyPass(5);  // steps on
  triggerAll(s, {2, 3}, 6);
  s.runner->runDailyPass(6);
  CHECK(s.started() == 2);
  CHECK(s.stats().triggered == 2);
  CHECK(s.stats().skipped_inactive == 2);
}

TEST_CASE("Active - a skipped trigger leaves no cooldown behind") {
  Setup s(1);
  ResponseSpec r = routine("daily", 1, true, 1, 30);
  r.active_when = onAt(3, 1);
  s.build({regimen("course", 0, 0, 0, 1)}, {}, {r});
  s.runner->resolveContacts();
  Gauge gauge(s);
  s.runner->setObservedMetrics(&gauge.m);
  passes(s, 0, 1);
  gauge.set(s, 5);
  passes(s, 1, 3);
  CHECK(s.stats().skipped_inactive == 2);
  CHECK(s.stats().cooldown_skips == 0);
  CHECK(s.started() == 1);
}

TEST_CASE("Active - the state is by response name, and the hash sees it") {
  Setup s(4);
  ResponseSpec a = routine("first", 1, true, 1);
  ResponseSpec plain = routine("plain", 1, true, 2);
  ResponseSpec b = routine("second", 1, true, 3);
  a.active_when = onAt(3, 1);
  b.active_when = onAt(3, 1);
  s.build({regimen("course", 0, 0, 0, 1)}, {}, {a, plain, b});
  const uint64_t off = s.runner->activeHash();
  auto states = s.runner->activeStates();
  REQUIRE(states.size() == 2);
  CHECK(states[0].response == "first");
  CHECK(states[1].response == "second");
  CHECK_FALSE(states[0].cell.closed);
  states[1].cell = {true, 4, 9};
  s.runner->restoreActiveStates(states);
  CHECK(s.runner->activeStates()[1].cell == TriggerCell{true, 4, 9});
  CHECK(s.runner->activeHash() != off);
  CHECK(s.drugs->config().responses[2].switchedOff() == false);
  CHECK(s.drugs->config().responses[0].switchedOff() == true);

  // A checkpoint that holds other responses is refused
  auto wrong = s.runner->activeStates();
  wrong[0].response = "third";
  std::string message;
  try {
    s.runner->restoreActiveStates(wrong);
  } catch (const std::exception& e) {
    message = e.what();
  }
  CHECK(has(message, "third"));
  CHECK(has(message, "first"));
  wrong.pop_back();
  message.clear();
  try {
    s.runner->restoreActiveStates(wrong);
  } catch (const std::exception& e) {
    message = e.what();
  }
  CHECK_FALSE(message.empty());
}

namespace {

const char* kRoutineFile =
    "drugs:\n"
    "  av:\n"
    "    regimens:\n"
    "      treatment: {days_to_effective: 1, days_to_waning: 5, "
    "days_to_finished: 5}\n"
    "tests:\n"
    "  assay:\n"
    "    specificity: 0.98\n"
    "    result_days_after: 2\n"
    "    sensitivity: {peak: 0.9, days_to_effective: 3, days_to_waning: 8, "
    "days_to_finished: 14}\n"
    "responses:\n"
    "  routine:\n"
    "    when: {every_days: {period: 7, same_day: false}}\n"
    "    subjects:\n"
    "      group:\n"
    "        selection:\n"
    "          - {property: age, operator: \">=\", value: 65}\n"
    "        exclude:\n"
    "          - {property: age, operator: \">=\", value: 90}\n"
    "    gates:\n"
    "      - {probability: 0.5}\n"
    "    action: {request_test: {test: assay}}\n"
    "    priority: 1\n"
    "    cooldown_days: 3\n"
    "    active_when: {metric: sick, activate_at: 5, deactivate_at: 2}\n";

std::string routineError(const std::string& from, const std::string& to) {
  std::string body = kRoutineFile;
  const size_t at = body.find(from);
  REQUIRE(at != std::string::npos);
  body.replace(at, from.size(), to);
  return loadError(body);
}

}  // namespace

TEST_CASE("Response file - a routine group response loads with its trigger") {
  ScopedTestFiles files("june_routine_loader");
  const auto file = files.write("case_response.yaml", kRoutineFile);
  Disease disease = DiseaseLoader::loadFromYAML(kDiseaseFile);
  const CaseResponseConfig config =
      CaseResponseLoader::load(file.string(), disease);
  const ResponseSpec& r = config.responses.at(0);
  CHECK(r.every_days == 7);
  CHECK_FALSE(r.same_day);
  CHECK(r.group);
  CHECK(r.enters.empty());
  CHECK_FALSE(r.on_test_positive);
  CHECK(r.contact_category < 0);
  CHECK(r.selection.size() == 1);
  CHECK(r.exclude.size() == 1);
  CHECK(has(r.active_when_yaml, "sick"));
  CHECK(r.minDaysToAction() == 1);
  std::string same = kRoutineFile;
  same.replace(same.find("same_day: false"), 15, "same_day: true");
  const auto other = files.write("same.yaml", same);
  CHECK(CaseResponseLoader::load(other.string(), disease)
            .responses.at(0)
            .same_day);
}

TEST_CASE("Response file - every bad routine response is refused") {
  CHECK(has(routineError("when: {every_days: {period: 7, same_day: false}}",
                         "when: {every_days: {period: 7}, enters: [mild]}"),
            "exactly one"));
  CHECK(has(routineError("period: 7", "period: 0"), "period"));
  CHECK(has(routineError("period: 7, ", ""), "period"));
  CHECK(has(routineError("period: 7", "period: weekly"), "period"));
  CHECK(has(routineError("same_day: false", "same_day: maybe"), "same_day"));
  CHECK(has(routineError("same_day: false", "samday: true"), "samday"));
  CHECK(has(routineError("every_days: {period: 7, same_day: false}",
                         "every_days: 7"),
            "every_days"));
  CHECK(has(routineError("subjects:\n      group:\n        selection:\n"
                         "          - {property: age, operator: \">=\", "
                         "value: 65}\n        exclude:\n          - "
                         "{property: age, operator: \">=\", value: 90}\n",
                         "subjects: self\n"),
            "group"));
  CHECK(has(routineError("subjects:\n      group:\n        selection:\n"
                         "          - {property: age, operator: \">=\", "
                         "value: 65}\n        exclude:\n          - "
                         "{property: age, operator: \">=\", value: 90}\n",
                         "subjects: {group: everyone}\n"),
            "group"));
  CHECK(has(routineError("group:\n", "lookback_from: onset\n      group:\n"),
            "lookback_from"));
  CHECK(has(routineError("when: {every_days: {period: 7, same_day: false}}",
                         "when: {enters: [mild]}"),
            "group"));
  CHECK(has(routineError("active_when: {metric: sick, activate_at: 5, "
                         "deactivate_at: 2}",
                         "active_when: sick"),
            "active_when"));
}

TEST_CASE("Active - the trigger is read against the declared metrics") {
  ScopedTestFiles files("june_active_loader");
  Disease disease = DiseaseLoader::loadFromYAML(kDiseaseFile);
  const auto load = [&](const std::string& body) {
    const auto file = files.write("case_response.yaml", body);
    return CaseResponseLoader::load(file.string(), disease);
  };
  const auto metricsWith = [&](const char* metric, const char* source,
                               const char* scope, const char* activity) {
    auto metrics = std::make_unique<ObservedMetrics>();
    WorldState world;
    world.activity_names = {"work"};
    metrics->declare(metric, {source, scope, activity, ""});
    metrics->resolve(world, disease);
    return metrics;
  };
  const auto refusal = [&](const std::string& body, ObservedMetrics& metrics) {
    CaseResponseConfig config = load(body);
    try {
      CaseResponseLoader::resolveActiveWhen(config, metrics);
    } catch (const std::exception& e) {
      return std::string(e.what());
    }
    return std::string();
  };

  auto good = metricsWith("sick", "infection", "world", "");
  CaseResponseConfig config = load(kRoutineFile);
  CaseResponseLoader::resolveActiveWhen(config, *good);
  const ResponseSpec& r = config.responses.at(0);
  REQUIRE(r.active_when);
  CHECK(r.active_when->metric == "sick");
  CHECK(r.active_when->activate_at == 5);
  CHECK(r.active_when->deactivate_at == 2);
  CHECK_FALSE(r.active_when->closed);
  CHECK(good->anyActive());

  // A metric nobody declared is named, with the ones that are declared
  auto other = metricsWith("deaths", "death", "world", "");
  const std::string unknown = refusal(kRoutineFile, *other);
  CHECK(has(unknown, "routine"));
  CHECK(has(unknown, "sick"));
  CHECK(has(unknown, "deaths"));
  CHECK_FALSE(other->anyActive());

  // A metric counted per venue, a response form and a missing threshold
  auto per_venue = metricsWith("sick", "infection", "venue", "work");
  CHECK(has(refusal(kRoutineFile, *per_venue), "world"));
  std::string form = kRoutineFile;
  form.replace(form.find("{metric: sick, activate_at: 5, deactivate_at: 2}"),
               48,
               "{response: {base: 0.1, terms: [{metric: sick, weight: 0.1}]}, "
               "decision_unit: person}");
  auto world_metric = metricsWith("sick", "infection", "world", "");
  CHECK(has(refusal(form, *world_metric), "threshold"));
  std::string partial = kRoutineFile;
  partial.replace(partial.find(", deactivate_at: 2"), 18, "");
  auto again = metricsWith("sick", "infection", "world", "");
  CHECK(has(refusal(partial, *again), "deactivate_at"));
}

TEST_CASE("Checkpoint - the state of an active_when survives a restore") {
  using namespace june::simulator_fixture;
  ScopedTestFiles files{"june_active_checkpoint"};
  const auto policies = files.write(
      "policies.yaml",
      "observed_metrics:\n  sick: {source: infection, scope: world}\n"
      "policies:\n  temporal_policies: []\n");
  const auto file = files.write("case_response.yaml", kRoutineFile);
  const auto makeConfig = [&](WorldState& world, const std::string& path) {
    Config config = makeSmallWorldConfig(world, "2020-01-10");
    config.simulation.case_response_file = path;
    config.simulation.policies_file = policies.string();
    return config;
  };
  const auto cp =
      (files.directory() / "checkpoints" / "checkpoint_20200105_day004")
          .string();
  {
    WorldState world;
    buildSmallWorld(world);
    Config config = makeConfig(world, file.string());
    Simulator simulator(world, config, nullptr,
                        "tests/configs/simulator_infection_seeds.yaml",
                        (files.directory() / "written.h5").string());
    ResponseRunner* runner = simulator.getResponseRunner();
    REQUIRE(runner);
    auto states = runner->activeStates();
    REQUIRE(states.size() == 1);
    CHECK(states[0].response == "routine");
    states[0].cell = {true, 3, 8};
    runner->restoreActiveStates(states);
    simulator.writeCheckpoint(4, "2020-01-05");
  }
  {
    WorldState world;
    buildSmallWorld(world);
    Config config = makeConfig(world, file.string());
    Simulator simulator(world, config, nullptr,
                        "tests/configs/simulator_infection_seeds.yaml",
                        (files.directory() / "restored.h5").string());
    REQUIRE_FALSE(simulator.getResponseRunner()->activeStates()[0].cell.closed);
    simulator.restoreFromCheckpoint(cp);
    CHECK(simulator.getResponseRunner()->activeStates()[0].cell ==
          TriggerCell{true, 3, 8});
  }
  // A run whose responses have no active_when cannot take the checkpoint
  std::string without = kRoutineFile;
  without.erase(without.find("    active_when:"));
  const auto plain = files.write("plain.yaml", without);
  WorldState world;
  buildSmallWorld(world);
  Config config = makeConfig(world, plain.string());
  Simulator simulator(world, config, nullptr,
                      "tests/configs/simulator_infection_seeds.yaml",
                      (files.directory() / "refused.h5").string());
  try {
    simulator.restoreFromCheckpoint(cp);
    FAIL("a checkpoint with a trigger was read by a run with none");
  } catch (const std::exception& e) {
    CHECK(has(e.what(), "active_when"));
    CHECK(has(e.what(), "routine"));
  }
}
