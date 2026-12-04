// A treated path replaces the rest of an infected person's path from the stage
// they are in. The past is never touched, the current stage keeps its end, and
// every random choice is a pure function of a key.

#include <yaml-cpp/yaml.h>

#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "core/world_state.h"
#include "doctest.h"
#include "epidemiology/disease.h"
#include "epidemiology/epidemiology.h"
#include "loaders/disease_loader.h"
#include "simulator_fixtures.h"
#include "test_utils.h"
#include "transmission_fixtures.h"
#include "utils/event_logging/event_logger.h"
#ifdef USE_MPI
#include "epidemiology/emission/emission.h"
#include "parallel/visitor_payload.h"
#endif

using namespace june;

namespace {

using Transitions = std::vector<std::pair<double, uint16_t>>;

const char* kTransmissionTrajectoryDriven = R"(
  transmission:
    mode: Trajectory-Driven
    type: gamma
    max_infectiousness: {type: constant, value: 1.0}
    shape: {type: constant, value: 2.0}
    rate: {type: constant, value: 0.5}
    shift: {type: constant, value: -1.0}
    modes:
    - {name: respiratory, mode_transmissibility_multiplier: 1.0}
)";

const char* kTransmissionStageDriven = R"(
  transmission:
    mode: Stage-Driven
    modes:
    - {name: respiratory, mode_transmissibility_multiplier: 1.0}
    stage_curves:
      respiratory:
        exposed: {type: constant, value: 0.1}
        asymptomatic: {type: constant, value: 0.2}
        mild: {type: constant, value: 0.3}
        hospitalised: {type: constant, value: 0.4}
        recovered: {type: constant, value: 0.0}
        dead_home: {type: constant, value: 0.0}
)";

// exposed 2 days, then: plain = mild 5 then recovered; hospital = mild 2,
// hospitalised 3, mild 4 (the second mild), recovered; dying = mild 3,
// hospitalised 3, dead_home; quiet = asymptomatic 5, recovered. `severe` is a
// tag no Trajectory uses.
std::string diseaseYaml(const char* transmission) {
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
  name: treated_test
  settings:
    fatality_stage: [{name: dead_home}]
    recovered_stage: [{name: recovered}]
    hospitalised_stage: [{name: hospitalised}]
  symptom_tags:
    - {name: recovered, value: -2}
    - {name: healthy, value: -1}
    - {name: exposed, value: 0}
    - {name: asymptomatic, value: 1}
    - {name: mild, value: 2}
    - {name: hospitalised, value: 3}
    - {name: dead_home, value: 4}
    - {name: severe, value: 5}
  trajectories:
)") +
         trajectory("plain", 0.25,
                    stage("exposed", 2) + stage("mild", 5) +
                        stage("recovered", 0)) +
         trajectory("hospital", 0.25,
                    stage("exposed", 2) + stage("mild", 2) +
                        stage("hospitalised", 3) + stage("mild", 4) +
                        stage("recovered", 0)) +
         trajectory("dying", 0.25,
                    stage("exposed", 2) + stage("mild", 3) +
                        stage("hospitalised", 3) + stage("dead_home", 0)) +
         trajectory("quiet", 0.25,
                    stage("exposed", 2) + stage("asymptomatic", 5) +
                        stage("recovered", 0)) +
         transmission + "  immunity: {level: 0.0, waning_rate: 0.001}\n";
}

// A rule set for the test disease, as an author would write it
const char* kRules = R"(
- if_in: exposed
  probability: 0.5
  then: [{stage: recovered}]
- if_in: mild
  then: [{stage: recovered}]
- if_in: hospitalised
  then:
    - {stage: mild, completion_time: {type: constant, value: 8}}
    - {stage: recovered}
)";

struct Fixture {
  ScopedTestFiles files{"june_treated_path"};
  Disease disease;
  WorldState world;

  explicit Fixture(const char* transmission = kTransmissionStageDriven)
      : disease(DiseaseLoader::loadFromYAML(
            files.write("disease.yaml", diseaseYaml(transmission)).string())) {
    simulator_fixture::buildSmallWorld(world);
  }

  std::vector<TreatedRule> rules(const std::string& yaml = kRules) {
    return DiseaseLoader::parseTreatedPaths(YAML::Load(yaml), disease,
                                            "regimen 'test'");
  }
  uint16_t id(const char* tag) { return disease.getSymptomId(tag); }

  std::unique_ptr<Infection> infect(Person& person, const char* key,
                                    double time = 0.0) {
    return std::make_unique<Infection>(&disease, time, &person, 5,
                                       kNoTransmissionContext, &world, "", -1,
                                       key);
  }
};

// Rules with the exposed rule always on
std::string certainRules() {
  std::string text = kRules;
  const auto at = text.find("  probability: 0.5\n");
  return text.erase(at, std::string("  probability: 0.5\n").size());
}

}  // namespace

TEST_CASE("Treated path - what happens in each stage") {
  Fixture f;
  auto rules = f.rules(certainRules());
  Person& person = f.world.people[0];
  int rule = -1;

  SUBCASE("first stage: the end it drew stays, the rest is replaced") {
    person.infection = f.infect(person, "hospital");
    const Transitions before = person.infection->getTrajectory().transitions;
    REQUIRE(before.size() == 5);
    CHECK(person.infection->applyTreatedPath(rules, 1.0, 77, rule) ==
          TreatedPathResult::Applied);
    CHECK(rule == 0);
    const Transitions after = person.infection->getTrajectory().transitions;
    CHECK(after == Transitions{{0.0, f.id("exposed")},
                               {2.0, f.id("recovered")}});
    CHECK(after[1].first == before[1].first);
  }

  SUBCASE("a middle stage") {
    person.infection = f.infect(person, "hospital");
    CHECK(person.infection->applyTreatedPath(rules, 3.0, 77, rule) ==
          TreatedPathResult::Applied);
    CHECK(rule == 1);
    CHECK(person.infection->getTrajectory().transitions ==
          Transitions{{0.0, f.id("exposed")},
                      {2.0, f.id("mild")},
                      {4.0, f.id("recovered")}});
  }

  SUBCASE("a repeated stage matches by tag, whichever occurrence it is") {
    person.infection = f.infect(person, "hospital");
    const Transitions before = person.infection->getTrajectory().transitions;
    // The second mild runs from day 7 to day 11
    CHECK(person.infection->applyTreatedPath(rules, 8.0, 77, rule) ==
          TreatedPathResult::Applied);
    CHECK(rule == 1);
    const Transitions after = person.infection->getTrajectory().transitions;
    REQUIRE(after.size() == 5);
    CHECK(after[3] == before[3]);
    CHECK(after[4] == Transitions::value_type{11.0, f.id("recovered")});
  }

  SUBCASE("a hospital stage with a rule gets the author's steps") {
    person.infection = f.infect(person, "hospital");
    CHECK(person.infection->applyTreatedPath(rules, 5.0, 77, rule) ==
          TreatedPathResult::Applied);
    CHECK(rule == 2);
    // hospitalised from day 4 to day 7 keeps its end; then mild for 8 days
    CHECK(person.infection->getTrajectory().transitions ==
          Transitions{{0.0, f.id("exposed")},
                      {2.0, f.id("mild")},
                      {4.0, f.id("hospitalised")},
                      {7.0, f.id("mild")},
                      {15.0, f.id("recovered")}});
  }

  SUBCASE("a stage with no rule leaves the path as it was") {
    person.infection = f.infect(person, "quiet");
    const Transitions before = person.infection->getTrajectory().transitions;
    CHECK(person.infection->applyTreatedPath(rules, 3.0, 77, rule) ==
          TreatedPathResult::NoRule);
    CHECK(rule == -1);
    CHECK(person.infection->getTrajectory().transitions == before);
  }

  SUBCASE("the last stage has nothing left to replace") {
    person.infection = f.infect(person, "plain");
    const Transitions before = person.infection->getTrajectory().transitions;
    CHECK(person.infection->applyTreatedPath(rules, 7.0, 77, rule) ==
          TreatedPathResult::NoFuture);
    CHECK(person.infection->getTrajectory().transitions == before);
  }

  SUBCASE("a path can end in death as written") {
    const auto fatal = f.rules(R"(
- if_in: mild
  then:
    - {stage: hospitalised, completion_time: {type: constant, value: 2}}
    - {stage: dead_home}
)");
    person.infection = f.infect(person, "plain");
    CHECK(person.infection->applyTreatedPath(fatal, 3.0, 77, rule) ==
          TreatedPathResult::Applied);
    const Transitions after = person.infection->getTrajectory().transitions;
    // mild keeps its end on day 7, hospitalised runs 2 days, death on day 9
    CHECK(after.back() == Transitions::value_type{9.0, f.id("dead_home")});
    CHECK_FALSE(person.infection->isDead(8.5));
    CHECK(person.infection->isDead(9.5));
  }
}

TEST_CASE("Treated path - the past is byte for byte what it was") {
  Fixture f;
  auto rules = f.rules(certainRules());
  Person& person = f.world.people[0];
  for (double boundary : {0.0, 1.0, 2.0, 3.0, 4.0, 5.0, 7.0, 9.0, 12.0}) {
    person.infection = f.infect(person, "hospital");
    const Transitions before = person.infection->getTrajectory().transitions;
    int rule = -1;
    person.infection->applyTreatedPath(rules, boundary, 3, rule);
    const Transitions after = person.infection->getTrajectory().transitions;
    // Everything at or before the boundary, and the end of the current stage
    size_t lived = 0;
    while (lived < before.size() && before[lived].first <= boundary) ++lived;
    REQUIRE(lived >= 1);
    for (size_t i = 0; i < lived; ++i) {
      REQUIRE(i < after.size());
      CHECK(std::memcmp(&before[i], &after[i], sizeof(before[i])) == 0);
    }
    if (lived < before.size()) {
      REQUIRE(lived < after.size());
      CHECK(after[lived].first == before[lived].first);
    }
    CHECK(person.infection->getTrajectory().infection_time == 0.0);
    // "hospital" is the second Trajectory of the test disease
    CHECK(person.infection->getTrajectory().trajectory_index == 1);
  }
}

TEST_CASE("Treated path - probability is a keyed draw") {
  Fixture f;
  const auto rules = f.rules(R"(
- if_in: mild
  probability: 0.3
  then: [{stage: recovered}]
)");
  Person& person = f.world.people[0];
  const auto drawn = [&](uint64_t key) {
    person.infection = f.infect(person, "hospital");
    int rule = -1;
    return person.infection->applyTreatedPath(rules, 3.0, key, rule) ==
           TreatedPathResult::Applied;
  };

  int applied = 0;
  std::vector<bool> forward;
  for (uint64_t key = 0; key < 20000; ++key) {
    forward.push_back(drawn(key));
    applied += forward.back();
  }
  CHECK(applied / 20000.0 == doctest::Approx(0.3).epsilon(0.03));

  // Asked in another order, every key still gives its own answer
  for (uint64_t key = 20000; key-- > 0;) CHECK(drawn(key) == forward[key]);
}

TEST_CASE("Treated path - outcomes split people by one keyed draw") {
  Fixture f;
  // 70% recover, 20% die, 10% are left as they were
  const auto rules = f.rules(R"(
- if_in: mild
  outcomes:
    - {probability: 0.7, then: [{stage: recovered}]}
    - {probability: 0.2, then: [{stage: dead_home}]}
)");
  Person& person = f.world.people[0];
  const auto branch = [&](uint64_t key) {
    person.infection = f.infect(person, "plain");
    int rule = -1, outcome = -2;
    const auto result =
        person.infection->applyTreatedPath(rules, 3.0, key, rule, 0, &outcome);
    if (result == TreatedPathResult::NotDrawn) {
      CHECK(outcome == -1);
      return -1;
    }
    REQUIRE(result == TreatedPathResult::Applied);
    const uint16_t last =
        person.infection->getTrajectory().transitions.back().second;
    CHECK(last == f.id(outcome == 0 ? "recovered" : "dead_home"));
    return outcome;
  };
  std::map<int, int> counts;
  std::vector<int> forward;
  for (uint64_t key = 0; key < 20000; ++key) {
    forward.push_back(branch(key));
    ++counts[forward.back()];
  }
  CHECK(counts[0] / 20000.0 == doctest::Approx(0.7).epsilon(0.03));
  CHECK(counts[1] / 20000.0 == doctest::Approx(0.2).epsilon(0.05));
  CHECK(counts[-1] / 20000.0 == doctest::Approx(0.1).epsilon(0.08));
  for (uint64_t key = 20000; key-- > 0;) CHECK(branch(key) == forward[key]);
}

TEST_CASE("Treated path - one then is the same draw as one outcome") {
  Fixture f;
  const auto single = f.rules(R"(
- {if_in: mild, probability: 0.3, then: [{stage: recovered}]}
)");
  const auto listed = f.rules(R"(
- if_in: mild
  outcomes: [{probability: 0.3, then: [{stage: recovered}]}]
)");
  Person& person = f.world.people[0];
  for (uint64_t key = 0; key < 2000; ++key) {
    int rule = -1;
    person.infection = f.infect(person, "plain");
    const auto a = person.infection->applyTreatedPath(single, 3.0, key, rule);
    person.infection = f.infect(person, "plain");
    const auto b = person.infection->applyTreatedPath(listed, 3.0, key, rule);
    CHECK(a == b);
  }
}

TEST_CASE("Treated path - at picks the moment, and on_path still wins") {
  Fixture f;
  const auto rules = f.rules(R"(
- {if_in: exposed, then: [{stage: dead_home}]}
- {if_in: exposed, at: onset, then: [{stage: recovered}]}
- if_in: exposed
  at: infection
  then:
    - {stage: severe, completion_time: {type: constant, value: 1}}
    - {stage: recovered}
- {on_path: quiet, if_in: exposed, then: [{stage: dead_home}]}
)");
  Person& person = f.world.people[0];
  int rule = -1;
  const auto apply = [&](const char* key, uint8_t moment) {
    person.infection = f.infect(person, key);
    REQUIRE(person.infection->applyTreatedPath(rules, 1.0, 77, rule, moment) ==
            TreatedPathResult::Applied);
    return rule;
  };
  CHECK(apply("plain", 0) == 1);  // at: onset beats the rule for either moment
  CHECK(apply("plain", 1) == 2);  // at: infection
  CHECK(apply("quiet", 0) == 3);  // a rule for the path beats a rule for the moment
  // With no rule for this moment, the rule for either moment applies
  const auto onset_only = f.rules(R"(
- {if_in: exposed, at: onset, then: [{stage: recovered}]}
- {if_in: exposed, then: [{stage: dead_home}]}
)");
  person.infection = f.infect(person, "plain");
  REQUIRE(person.infection->applyTreatedPath(onset_only, 1.0, 77, rule, 1) ==
          TreatedPathResult::Applied);
  CHECK(rule == 1);
  // and with only an onset rule, someone infected on the course is left alone
  const auto only = f.rules("- {if_in: exposed, at: onset, then: [{stage: recovered}]}");
  person.infection = f.infect(person, "plain");
  CHECK(person.infection->applyTreatedPath(only, 1.0, 77, rule, 1) ==
        TreatedPathResult::NoRule);
}

TEST_CASE("Treated path - step durations are a keyed draw too") {
  Fixture f;
  const auto rules = f.rules(R"(
- if_in: mild
  then:
    - {stage: hospitalised, completion_time: {type: normal, loc: 5, scale: 2}}
    - {stage: recovered}
)");
  Person& person = f.world.people[0];
  const auto end = [&](uint64_t key) {
    person.infection = f.infect(person, "plain");
    int rule = -1;
    person.infection->applyTreatedPath(rules, 3.0, key, rule);
    return person.infection->getTrajectory().transitions.back().first;
  };
  CHECK(end(9) == end(9));
  CHECK(end(9) != end(10));
}

TEST_CASE("Treated path - infectiousness follows the new stage") {
  SUBCASE("Stage-Driven: the new stage's curve, factor unchanged") {
    Fixture f(kTransmissionStageDriven);
    auto rules = f.rules(certainRules());
    Person& person = f.world.people[0];
    person.infection = f.infect(person, "hospital");
    const double factor =
        person.infection->getTrajectory().infectiousness_factor;
    // Before treatment day 12.5 is after recovery (day 11)
    CHECK(person.infection->getInfectiousness(0, 12.5) == 0.0);
    int rule = -1;
    person.infection->applyTreatedPath(rules, 5.0, 1, rule);
    // The hospitalised stage now ends on day 7 and a mild stage runs to day 15
    CHECK(person.infection->getInfectiousness(0, 5.0) ==
          doctest::Approx(0.4 * factor));
    CHECK(person.infection->getInfectiousness(0, 12.5) ==
          doctest::Approx(0.3 * factor));
    CHECK(person.infection->getTrajectory().infectiousness_factor == factor);
  }

  SUBCASE("Trajectory-Driven: the baked profile does not move") {
    Fixture f(kTransmissionTrajectoryDriven);
    auto rules = f.rules(certainRules());
    Person& person = f.world.people[0];
    person.infection = f.infect(person, "hospital");
    std::vector<double> before;
    for (double t : {0.5, 2.0, 4.0, 6.0, 9.0, 14.0})
      before.push_back(person.infection->getInfectiousness(t));
    int rule = -1;
    person.infection->applyTreatedPath(rules, 5.0, 1, rule);
    size_t i = 0;
    for (double t : {0.5, 2.0, 4.0, 6.0, 9.0, 14.0})
      CHECK(person.infection->getInfectiousness(t) == before[i++]);
  }
}

TEST_CASE("Treated path - the stage cache is dropped") {
  Fixture f;
  auto rules = f.rules(certainRules());
  Person& person = f.world.people[0];
  person.infection = f.infect(person, "hospital");
  // Day 12.5 is after the old path ended (day 11), and now it is the cached
  // time
  CHECK(person.infection->getInfectiousness(0, 12.5) == 0.0);
  CHECK(person.infection->isRecovered(12.5));
  int rule = -1;
  person.infection->applyTreatedPath(rules, 5.0, 1, rule);
  // Asked again at the same time, the person is in the new mild stage
  CHECK(person.infection->getInfectiousness(0, 12.5) == doctest::Approx(0.3));
  CHECK_FALSE(person.infection->isRecovered(12.5));
}

TEST_CASE("Treated path - the stage curve integral follows the new path") {
  Fixture f;
  auto rules = f.rules(certainRules());
  Person& person = f.world.people[0];
  person.infection = f.infect(person, "hospital");
  // Old path from day 5 to 12.5: hospitalised to 7, mild to 11, then recovered
  CHECK(person.infection->getIntegratedInfectiousness(0, 5.0, 12.5) ==
        doctest::Approx(24.0 * (0.4 * 2 + 0.3 * 4)));
  int rule = -1;
  person.infection->applyTreatedPath(rules, 5.0, 1, rule);
  // New path: hospitalised to 7, mild all the way to 12.5
  CHECK(person.infection->getIntegratedInfectiousness(0, 5.0, 12.5) ==
        doctest::Approx(24.0 * (0.4 * 2 + 0.3 * 5.5)));
}

TEST_CASE("Treated path - loader checks") {
  Fixture f;
  const auto fails = [&](const std::string& yaml, const std::string& text) {
    CHECK_THROWS_WITH(f.rules(yaml), doctest::Contains(text.c_str()));
  };

  fails("- {if_in: nonsense, then: [{stage: recovered}]}", "nonsense");
  fails("- {if_in: mild, then: [{stage: nonsense}]}", "nonsense");
  fails("- {if_in: mild, then: [{stage: asymptomatic}]}",
        "not a recovered or fatality stage");
  fails("- {if_in: mild, then: [{stage: recovered}, {stage: recovered}]}",
        "ends the infection but is not the last step");
  fails(
      "- {if_in: mild, then: [{stage: recovered}]}\n"
      "- {if_in: mild, then: [{stage: dead_home}]}",
      "listed more than once");
  fails("- {if_in: severe, then: [{stage: recovered}]}", "in no Trajectory");
  fails("- {if_in: mild, probability: 1.5, then: [{stage: recovered}]}",
        "probability");
  fails("- {if_in: mild, probability: -0.1, then: [{stage: recovered}]}",
        "probability");
  fails("- {if_in: mild, then: [{stage: hospitalised}, {stage: recovered}]}",
        "needs a completion_time");
  fails(
      "- {if_in: mild, then: [{stage: recovered, completion_time: "
      "{type: constant, value: 1}}]}",
      "takes no completion_time");
  fails("- {if_in: mild, then: []}", "at least one step");
  fails("- {if_in: mild, then: [{stage: recovered}], extra: 1}", "extra");
  fails("{if_in: mild}", "list of rules");
  fails("- {on_path: nonsense, if_in: mild, then: [{stage: recovered}]}",
        "names no Trajectory");
  fails("- {on_path: plain, if_in: hospitalised, then: [{stage: recovered}]}",
        "not a stage of Trajectory 'plain'");
  fails("- {on_path: hospital, if_in: mild, then: [{stage: recovered}]}",
        "needs occurrence");
  fails(
      "- {on_path: hospital, if_in: mild, occurrence: 3, then: [{stage: "
      "recovered}]}",
      "outside 1 to 2");
  fails("- {if_in: mild, occurrence: 1, then: [{stage: recovered}]}",
        "no on_path");
  fails(
      "- {on_path: plain, if_in: mild, then: [{stage: recovered}]}\n"
      "- {on_path: plain, if_in: mild, then: [{stage: dead_home}]}",
      "listed more than once for this path");

  fails("- {if_in: mild, at: later, then: [{stage: recovered}]}",
        "not onset or infection");
  fails(
      "- {if_in: mild, at: onset, then: [{stage: recovered}]}\n"
      "- {if_in: mild, at: onset, then: [{stage: dead_home}]}",
      "at this moment");
  fails(
      "- {if_in: mild, then: [{stage: recovered}], outcomes: [{probability: "
      "1, then: [{stage: recovered}]}]}",
      "takes no then or probability");
  fails(
      "- {if_in: mild, outcomes: [{probability: 0.7, then: [{stage: "
      "recovered}]}, {probability: 0.4, then: [{stage: dead_home}]}]}",
      "more than 1");
  fails("- {if_in: mild, outcomes: [{then: [{stage: recovered}]}]}",
        "needs a probability");
  fails("- {if_in: mild, outcomes: []}", "at least one");
  fails("- {if_in: mild, outcomes: [{probability: 0.5, then: [{stage: asymptomatic}]}]}",
        "never ends");

  CHECK_NOTHROW(f.rules());
  // The same stage may have a rule for each moment and one for either
  CHECK_NOTHROW(f.rules(
      "- {if_in: mild, then: [{stage: recovered}]}\n"
      "- {if_in: mild, at: onset, then: [{stage: recovered}]}\n"
      "- {if_in: mild, at: infection, then: [{stage: dead_home}]}"));
  // A rule for the stage alone and one for a path can share a stage
  CHECK_NOTHROW(f.rules(
      "- {if_in: mild, then: [{stage: recovered}]}\n"
      "- {on_path: plain, if_in: mild, then: [{stage: dead_home}]}"));
}

TEST_CASE("Treated path - on_path matches the drawn path and its occurrence") {
  Fixture f;
  // The stage only rule is listed first: the path rule still wins
  const auto rules = f.rules(R"(
- if_in: mild
  then: [{stage: recovered}]
- on_path: hospital
  if_in: mild
  occurrence: 1
  then:
    - {stage: severe, completion_time: {type: constant, value: 4}}
    - {stage: recovered}
)");
  Person& person = f.world.people[0];
  int rule = -1;

  SUBCASE("the first mild of the hospital path takes the path rule") {
    person.infection = f.infect(person, "hospital");
    CHECK(person.infection->applyTreatedPath(rules, 3.0, 77, rule) ==
          TreatedPathResult::Applied);
    CHECK(rule == 1);
    // mild keeps its end on day 4, severe for 4 days, recovered on day 8
    CHECK(person.infection->getTrajectory().transitions ==
          Transitions{{0.0, f.id("exposed")},
                      {2.0, f.id("mild")},
                      {4.0, f.id("severe")},
                      {8.0, f.id("recovered")}});
  }

  SUBCASE("the second mild of the same path falls back to the stage rule") {
    person.infection = f.infect(person, "hospital");
    CHECK(person.infection->applyTreatedPath(rules, 8.0, 77, rule) ==
          TreatedPathResult::Applied);
    CHECK(rule == 0);
  }

  SUBCASE("mild on another path falls back to the stage rule") {
    person.infection = f.infect(person, "plain");
    CHECK(person.infection->applyTreatedPath(rules, 3.0, 77, rule) ==
          TreatedPathResult::Applied);
    CHECK(rule == 0);
  }

  SUBCASE("a path a treated path has changed is no longer the drawn one") {
    const auto second = f.rules(R"(
- if_in: hospitalised
  then:
    - {stage: mild, completion_time: {type: constant, value: 8}}
    - {stage: severe, completion_time: {type: constant, value: 2}}
    - {stage: recovered}
- on_path: hospital
  if_in: mild
  occurrence: 2
  then: [{stage: dead_home}]
)");
    person.infection = f.infect(person, "hospital");
    REQUIRE(person.infection->applyTreatedPath(second, 5.0, 77, rule) ==
            TreatedPathResult::Applied);
    // Now in the second mild, but not on the hospital path as drawn
    CHECK(person.infection->applyTreatedPath(second, 8.0, 78, rule) ==
          TreatedPathResult::NoRule);
  }

  SUBCASE("a seed that starts late counts occurrences on the whole path") {
    const auto late = f.rules(R"(
- on_path: hospital
  if_in: mild
  occurrence: 2
  then: [{stage: dead_home}]
)");
    // Starts in hospitalised (days 0 to 3), so its only mild is the second
    person.infection = std::make_unique<Infection>(
        &f.disease, 0.0, &person, 5, kNoTransmissionContext, &f.world, "", -1,
        "hospital", "hospitalised");
    REQUIRE(person.infection->getTrajectory().transitions.size() == 3);
    CHECK(person.infection->applyTreatedPath(late, 4.0, 77, rule) ==
          TreatedPathResult::Applied);
    CHECK(rule == 0);
    CHECK(person.infection->getTrajectory().transitions.back() ==
          Transitions::value_type{7.0, f.id("dead_home")});
  }
}

TEST_CASE("Treated path - Epidemiology applies at the last processed time") {
  Fixture f;
  EventLogger logger;
  Epidemiology epi(f.world, &f.disease, &logger);
  const auto rules = f.rules(certainRules());

  Person& treated = f.world.people[0];
  Person& untouched = f.world.people[1];
  Person& quiet = f.world.people[2];
  treated.infection = f.infect(treated, "hospital");
  untouched.infection = f.infect(untouched, "hospital");
  quiet.infection = f.infect(quiet, "quiet");
  for (Person* p : {&treated, &untouched, &quiet}) epi.trackInfection(p->id);

  // Replay up to day 5: both hospital paths have been through mild and are in
  // hospitalised (2 changes each, 2 admissions), the quiet one is asymptomatic
  epi.updateInfectionStates(5.0, {});
  CHECK(logger.getSymptomChangeCount() == 5);
  CHECK(logger.getHospitalAdmissionCount() == 2);

  CHECK(epi.applyTreatedPath(treated.id, rules, 4, 0, 3, 1) ==
        TreatedPathResult::Applied);
  CHECK(epi.applyTreatedPath(quiet.id, rules, 4, 0, 3, 1) ==
        TreatedPathResult::NoRule);
  CHECK(epi.treatedPathNoRuleByStage().at(f.id("asymptomatic")) == 1);
  CHECK(logger.getTreatedPathCount() == 1);
  // The row says which drug and regimen it came from
  CHECK(logger.getTreatedPathEvents().front().drug_id == 3);
  CHECK(logger.getTreatedPathEvents().front().regimen_id == 1);

  // The rest of the replay follows the new path. The treated person is mild
  // from day 7 and recovers on day 15; the other one recovers on day 11; the
  // quiet one recovers on day 7. Each stay in hospital ends once.
  epi.updateInfectionStates(20.0, {});
  CHECK(logger.getSymptomChangeCount() == 10);
  CHECK(logger.getHospitalAdmissionCount() == 2);
  CHECK(logger.getHospitalDischargeCount() == 2);
  CHECK_FALSE(treated.infection);
  CHECK_FALSE(untouched.infection);
  CHECK(treated.immunity.natural_acquisition_time == 20.0);
}

#ifdef USE_MPI
TEST_CASE("Treated path - a visitor carries the new stage and its clock") {
  Fixture f;
  auto rules = f.rules(certainRules());
  Person& person = f.world.people[0];
  person.infection = f.infect(person, "hospital");
  EmissionCalculator calculator(f.disease, 6.0);
  PersonLocation location;
  location.person_id = person.id;
  const auto pack = [&](double slot_start) {
    return buildVisitorPayload(location, person, 0, slot_start, f.disease,
                               nullptr, calculator);
  };
  // After the old path ended on day 11 the visitor is recovered
  CHECK(pack(12.0).symptom_id == f.id("recovered"));
  int rule = -1;
  person.infection->applyTreatedPath(rules, 5.0, 1, rule);
  // Now it is in the mild stage that began on day 7
  const auto visitor = pack(12.0);
  CHECK(visitor.symptom_id == f.id("mild"));
  CHECK(visitor.time_in_stage == doctest::Approx(5.0));
}
#endif
