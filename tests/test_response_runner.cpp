// The response runner: gates, delays, cooldowns, requests served in an order
// the data fixes, the `enters` trigger, treated paths on the onset day and at
// infection, and the file that declares responses.

#include <yaml-cpp/yaml.h>

#include <algorithm>
#include <cmath>
#include <functional>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "core/world_state.h"
#include "doctest.h"
#include "epidemiology/disease.h"
#include "epidemiology/drug_manager.h"
#include "epidemiology/epidemiology.h"
#include "epidemiology/response_runner.h"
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
  const auto stage = [](const char* tag, double days) {
    return std::string("        - symptom_tag: ") + tag +
           "\n          completion_time: {type: constant, value: " +
           std::to_string(days) + "}\n";
  };
  const auto trajectory = [&](const char* key, double probability,
                              const std::string& stages) {
    return std::string("    - selection_key: ") + key +
           "\n      probability: " + std::to_string(probability) +
           "\n      severity: 0.0\n      stages:\n" + stages;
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
         trajectory(
             "plain", 0.5,
             stage("exposed", 2) + stage("mild", 5) + stage("recovered", 0)) +
         trajectory("hospital", 0.5,
                    stage("exposed", 2) + stage("mild", 2) +
                        stage("hospitalised", 3) + stage("mild", 4) +
                        stage("recovered", 0)) +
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
    config.drugs.push_back(std::move(drug));
    config.responses = std::move(responses);
    config.contact_categories = categories;
    drugs = std::make_unique<DrugManager>(std::move(config));
    epi = std::make_unique<Epidemiology>(world, &disease, &logger);
    runner =
        std::make_unique<ResponseRunner>(*drugs, *epi, world, disease, seed);
    epi->setResponseRunner(runner.get());
  }

  std::unique_ptr<Infection> infect(Person& person, const char* key,
                                    double time, const char* start = "") {
    return std::make_unique<Infection>(&disease, time, &person, 5,
                                       kNoTransmissionContext, &world, "", -1,
                                       key, start);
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
  // A person whose venue is in another geographical unit: the venue is split
  const auto split =
      message([](Setup& s) { s.world.people[9].geo_unit_id = 7; });
  CHECK(has(split, "person 9"));
  CHECK(has(split, "held whole"));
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
  CHECK(has(
      loadError(contactFile("contact_categories:\n  household:\n    links:\n"
                            "      - {network: friends}\n",
                            contacts)),
      "network"));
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
  CHECK(runner->sortedPending().front().due == 5);
  CHECK(runner->sortedPending().front().person == 3);
  CHECK(world.people[5].drug_courses);
  REQUIRE(runner->sortedCooldowns().size() == cooldowns.size());
  for (size_t i = 0; i < cooldowns.size(); ++i) {
    CHECK(runner->sortedCooldowns()[i].person == cooldowns[i].person);
    CHECK(runner->sortedCooldowns()[i].day == cooldowns[i].day);
  }
}
