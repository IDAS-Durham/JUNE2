// An infection remembers which Trajectory of the disease it was drawn from,
// however it came to be infected, and keeps it across a checkpoint.

#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include "core/world_state.h"
#include "doctest.h"
#include "epidemiology/disease.h"
#include "loaders/disease_loader.h"
#include "simulation/simulator.h"
#include "simulator_fixtures.h"
#include "test_utils.h"
#include "transmission_fixtures.h"

using namespace june;
using namespace june::simulator_fixture;

namespace {

constexpr const char* kDiseaseFile = "tests/configs/simulator_disease.yaml";

// Position of the Trajectory with this selection key
int positionOf(const Disease& disease, const std::string& key) {
  const auto& trajectories = disease.getTrajectories();
  for (size_t i = 0; i < trajectories.size(); ++i)
    if (trajectories[i].selection_key == key) return static_cast<int>(i);
  FAIL("no trajectory with key " << key);
  return -1;
}

}  // namespace

TEST_CASE("Infection - the Trajectory index is set at infection") {
  WorldState world;
  buildSmallWorld(world);
  Disease disease = DiseaseLoader::loadFromYAML(kDiseaseFile);

  SUBCASE("a forced infection carries the index of the forced Trajectory") {
    for (const char* key : {"asymptomatic", "mild", "hospital"}) {
      Infection infection(&disease, 0.0, &world.people[0], 7,
                          kNoTransmissionContext, &world, "", -1, key);
      CHECK(infection.getTrajectory().trajectory_index ==
            positionOf(disease, key));
    }
  }

  SUBCASE("a drawn infection carries the index of the Trajectory it drew") {
    // The first stage of each Trajectory tells which one was drawn, by the
    // symptom after exposure
    const auto& trajectories = disease.getTrajectories();
    std::vector<int> seen(trajectories.size(), 0);
    for (uint64_t seed = 0; seed < 200; ++seed) {
      Infection infection(&disease, 0.0, &world.people[0], seed,
                          kNoTransmissionContext, &world);
      const int index = infection.getTrajectory().trajectory_index;
      REQUIRE(index >= 0);
      REQUIRE(index < static_cast<int>(trajectories.size()));
      ++seen[index];
      // The recorded Trajectory must be the one whose stages the person lives
      const auto& stages = trajectories[index].stages;
      const auto& transitions = infection.getTrajectory().transitions;
      REQUIRE(transitions.size() == stages.size());
      for (size_t k = 0; k < stages.size(); ++k)
        CHECK(transitions[k].second ==
              disease.getSymptomId(stages[k].symptom_tag));
    }
    CHECK(seen[positionOf(disease, "asymptomatic")] > 0);
    CHECK(seen[positionOf(disease, "mild")] > 0);
  }
}

TEST_CASE("Checkpoint - the Trajectory index survives a restore") {
  ScopedTestFiles files{"june_test_trajectory_index"};
  Disease disease = DiseaseLoader::loadFromYAML(kDiseaseFile);
  const std::vector<std::string> keys = {"mild", "hospital", "asymptomatic"};
  {
    WorldState world;
    buildSmallWorld(world);
    Config config = makeSmallWorldConfig(world, "2020-01-10");
    Simulator simulator(world, config, nullptr,
                        "tests/configs/simulator_infection_seeds.yaml",
                        (files.directory() / "written.h5").string());
    for (size_t i = 0; i < keys.size(); ++i)
      world.people[i].infection = std::make_unique<Infection>(
          &disease, 0.0, &world.people[i], 11 + i, kNoTransmissionContext,
          &world, "", -1, keys[i]);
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
  for (size_t i = 0; i < keys.size(); ++i) {
    REQUIRE(world.people[i].infection);
    CHECK(world.people[i].infection->getTrajectory().trajectory_index ==
          positionOf(disease, keys[i]));
  }
}

TEST_CASE("Checkpoint - a treated path survives a restore") {
  ScopedTestFiles files{"june_test_treated_checkpoint"};
  Disease disease = DiseaseLoader::loadFromYAML(kDiseaseFile);
  std::vector<std::pair<double, uint16_t>> treated;
  {
    WorldState world;
    buildSmallWorld(world);
    Config config = makeSmallWorldConfig(world, "2020-01-10");
    Simulator simulator(world, config, nullptr,
                        "tests/configs/simulator_infection_seeds.yaml",
                        (files.directory() / "written.h5").string());
    world.people[0].infection = std::make_unique<Infection>(
        &disease, 0.0, &world.people[0], 11, kNoTransmissionContext, &world,
        "", -1, "hospital");
    TreatedRule rule;
    rule.if_in = disease.getSymptomId("mild");
    rule.outcomes.push_back(
        {1.0, {{disease.getSymptomId("recovered"), std::nullopt}}});
    int rule_index = -1;
    REQUIRE(world.people[0].infection->applyTreatedPath({rule}, 2.5, 4,
                                                        rule_index) ==
            TreatedPathResult::Applied);
    treated = world.people[0].infection->getTrajectory().transitions;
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
  REQUIRE(world.people[0].infection);
  CHECK(world.people[0].infection->getTrajectory().transitions == treated);
  // The path was cut short: it no longer runs through hospital
  CHECK(treated.size() == 3);
}

TEST_CASE("Infection - a stated start stage is honoured or refused, never dropped") {
  WorldState world;
  buildSmallWorld(world);
  Disease disease = DiseaseLoader::loadFromYAML(kDiseaseFile);
  const auto stagesOf = [&](const char* key) {
    return disease.getTrajectories()[positionOf(disease, key)].stages.size();
  };

  SUBCASE("a forced path starts at the stated stage") {
    Infection infection(&disease, 3.0, &world.people[0], 7,
                        kNoTransmissionContext, &world, "", -1, "mild", "mild");
    const auto& t = infection.getTrajectory().transitions;
    REQUIRE(!t.empty());
    CHECK(t.front() == std::make_pair(3.0, disease.getSymptomId("mild")));
    CHECK(t.size() == stagesOf("mild") - 1);
  }
  SUBCASE("a forced path without that stage is an error") {
    CHECK_THROWS_WITH(
        Infection(&disease, 0.0, &world.people[0], 7, kNoTransmissionContext,
                  &world, "", -1, "asymptomatic", "mild"),
        doctest::Contains("has no stage 'mild'"));
  }
  SUBCASE("a drawn path starts at the stated stage or the draw is an error") {
    int started = 0, refused = 0;
    for (uint64_t seed = 0; seed < 100; ++seed) {
      try {
        Infection infection(&disease, 0.0, &world.people[0], seed,
                            kNoTransmissionContext, &world, "", -1, "",
                            "mild");
        CHECK(infection.getTrajectory().transitions.front().second ==
              disease.getSymptomId("mild"));
        ++started;
      } catch (const std::runtime_error&) {
        ++refused;
      }
    }
    CHECK(started > 0);
    CHECK(refused > 0);
  }
}
