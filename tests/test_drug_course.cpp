// Drug courses: when they act, what they cut, how courses combine, how the file
// that declares them is read, and that a course survives a checkpoint.

#include <cmath>
#include <memory>
#include <string>
#include <vector>

#include "core/types.h"
#include "core/world_state.h"
#include "doctest.h"
#include "epidemiology/disease.h"
#include "epidemiology/drug_manager.h"
#include "epidemiology/interaction_manager.h"
#include "epidemiology/policy.h"
#include "loaders/case_response_loader.h"
#include "loaders/disease_loader.h"
#include "simulation/simulator.h"
#include "simulator_fixtures.h"
#include "test_utils.h"
#include "transmission_fixtures.h"

#ifdef USE_MPI
#include "parallel/visitor_payload.h"
#endif

using namespace june;

namespace {

// Disease with two modes: a direct one and a fomite one, constant curves.
Disease makeTwoModeDisease(
    InfectiousnessMode shape = InfectiousnessMode::STAGE_DRIVEN) {
  TransmissionParams trans;
  trans.mode = shape;
  auto curve = std::make_shared<ConstantCurve>(1.0);
  trans.symptom_id_curves = {nullptr, curve};

  TransmissionMode direct;
  direct.name = "direct";
  direct.symptom_curves = {nullptr, curve};
  TransmissionMode fomite;
  fomite.name = "surface";
  fomite.type = TransmissionModeType::Fomite;
  fomite.symptom_curves = {nullptr, nullptr};
  FomiteConfig fcfg;
  fcfg.mode_index = 1;
  fcfg.max_age = 2.0;
  fcfg.infectiousness_curve = std::make_shared<ConstantCurve>(1.0);
  fcfg.deposition_by_symptom = {nullptr, std::make_shared<ConstantCurve>(2.0)};
  fomite.config = std::move(fcfg);
  trans.modes.push_back(std::move(direct));
  trans.modes.push_back(std::move(fomite));

  if (shape == InfectiousnessMode::TRAJECTORY_DRIVEN) {
    trans.type = "gamma";
    trans.max_infectiousness = {"constant", {{"value", 25.0}}};
    trans.shape = {"constant", {{"value", 2.0}}};
    trans.rate = {"constant", {{"value", 1.0}}};
    trans.shift = {"constant", {{"value", 0.0}}};
  }

  TrajectoryDefinition td;
  td.selection_key = "general";
  td.severity = 1.0;
  td.stages.push_back({"sick", {"constant", {{"value", 100.0}}}});
  return Disease("flu", {{"healthy", -1, 0}, {"sick", 1, 1}}, {}, {td}, {},
                 trans);
}

// One drug "av" with one regimen: nothing for a day, full from day 2, falling
// from day 5 and gone at day 8.
Regimen shapedRegimen(const std::string& name, int drug) {
  Regimen r;
  r.name = name;
  r.drug_index = drug;
  r.days_to_onset = 1;
  r.days_to_effective = 2;
  r.days_to_waning = 5;
  r.days_to_finished = 8;
  return r;
}

// A regimen that is at full strength from the day it starts
Regimen stepRegimen(const std::string& name, int drug, double length = 20) {
  Regimen r;
  r.name = name;
  r.drug_index = drug;
  r.days_to_waning = length;
  r.days_to_finished = length;
  return r;
}

std::unique_ptr<DrugManager> managerOf(
    std::vector<std::vector<Regimen>> drugs) {
  CaseResponseConfig config;
  for (size_t d = 0; d < drugs.size(); ++d) {
    DrugSpec spec;
    spec.name = "drug" + std::to_string(d);
    spec.treated_paths.resize(drugs[d].size());
    spec.regimens = std::move(drugs[d]);
    config.drugs.push_back(std::move(spec));
  }
  return std::make_unique<DrugManager>(std::move(config));
}

Person makePerson(PersonId id, float age = 30.0f) {
  Person p;
  p.id = id;
  p.age = age;
  p.sex = Sex::MALE;
  p.geo_unit_id = -1;
  return p;
}

// Two people in one venue, person 0 susceptible and person 1 infectious
struct Pair {
  WorldState world;
  Pair() {
    world.venue_type_names = {"office"};
    world.geo_level_names = {"city"};
    Venue venue;
    venue.id = 0;
    venue.type_id = 0;
    venue.geo_unit_id = -1;
    world.venues.push_back(venue);
    world.people.push_back(makePerson(0));
    world.people.push_back(makePerson(1));
    world.buildIndices();
  }
};

// How many of `trials` one-hour meetings infect person 0. `policy` may carry
// the drug cuts. Every trial has its own seed, and the same seeds are used
// for every call, so two calls differ only by what the call changes.
int infectedOf(Pair& pair, Disease& disease, int trials,
               PolicyManager* policy = nullptr) {
  ContactMatrixConfig cm;
  ContactMatrix matrix;
  matrix.bins = {"all"};
  matrix.contacts = {{0.3}};
  cm.default_matrix = matrix;
  cm.allow_default_matrix = true;
  finalizeContactMatrices(cm, pair.world, disease);
  ParallelConfig parallel;
  int infected = 0;
  for (int trial = 0; trial < trials; ++trial) {
    pair.world.people[0].infection.reset();
    if (!pair.world.people[1].infection)
      pair.world.people[1].infection = std::make_unique<Infection>(
          &disease, 0.0, &pair.world.people[1], trial, kNoTransmissionContext,
          nullptr, "office", 0);
    SimulationConfig sim;
    sim.random_seed = static_cast<uint64_t>(trial);
    InteractionManager im(pair.world, cm, sim, parallel, &disease, nullptr);
    if (policy) im.setPolicyManager(policy);
    std::vector<PersonLocation> locations;
    locations.push_back({0, 0, -1, 0, 255, 0});
    locations.push_back({1, 0, -1, 0, 255, 1});
    im.processTransmissions(locations, 5.0, 1.0, nullptr);
    if (pair.world.people[0].infection) ++infected;
  }
  return infected;
}

}  // namespace

TEST_CASE(
    "Drug course - a course has no effect before onset and none from the "
    "finish") {
  Person p = makePerson(0);
  p.immunity.natural_level = 0.0;
  Regimen with_cut = shapedRegimen("full", 0);
  with_cut.infection_efficacy["flu"] = {{0, 100, 0.6}};
  auto copy = managerOf({{with_cut}});
  const Regimen& r = copy->config().drugs[0].regimens[0];
  REQUIRE(copy->startCourse(p, r, 10.0));

  const auto susceptibility = [&](double day) {
    return p.getSusceptibility(day, "flu");
  };
  CHECK(susceptibility(9.0) == doctest::Approx(1.0));   // before the start
  CHECK(susceptibility(10.5) == doctest::Approx(1.0));  // before onset
  CHECK(susceptibility(11.5) == doctest::Approx(1.0 - 0.3));  // half way up
  CHECK(susceptibility(12.0) == doctest::Approx(0.4));        // at peak
  CHECK(susceptibility(14.9) == doctest::Approx(0.4));        // still at peak
  CHECK(susceptibility(16.5) == doctest::Approx(1.0 - 0.3));  // half way down
  // Gone exactly at days_to_finished, and not before
  CHECK(susceptibility(17.999) < 1.0);
  CHECK(susceptibility(18.0) == 1.0);
  CHECK(susceptibility(40.0) == 1.0);
}

TEST_CASE("Drug course - the cut depends on the age band") {
  Regimen r = stepRegimen("full", 0);
  r.infection_efficacy["flu"] = {{0, 17, 0.2}, {18, 100, 0.8}};
  auto drugs = managerOf({{r}});
  Person child = makePerson(0, 10.0f);
  Person adult = makePerson(1, 40.0f);
  const Regimen& reg = drugs->config().drugs[0].regimens[0];
  drugs->startCourse(child, reg, 0.0);
  drugs->startCourse(adult, reg, 0.0);
  CHECK(child.getSusceptibility(1.0, "flu") == doctest::Approx(0.8));
  CHECK(adult.getSusceptibility(1.0, "flu") == doctest::Approx(0.2));
  // A disease the regimen does not name is not cut
  CHECK(adult.getSusceptibility(1.0, "other") == doctest::Approx(1.0));
}

TEST_CASE("Drug course - natural immunity, a vaccine and a drug multiply") {
  Regimen r = stepRegimen("full", 0);
  r.infection_efficacy["flu"] = {{0, 100, 0.5}};
  auto drugs = managerOf({{r}});
  Person p = makePerson(0);
  p.immunity.natural_level = 0.4;
  p.immunity.natural_acquisition_time = 0.0;
  p.immunity.natural_waning_rate = 0.0;

  const double natural_only = p.getSusceptibility(3.0, "flu");
  REQUIRE(natural_only == doctest::Approx(0.6));

  p.vaccine_trajectory = std::make_unique<VaccineTrajectory>();
  Dose dose;
  dose.number = 0;
  dose.day_administered = 0.0;
  dose.days_to_effective = 0.0;
  dose.days_to_waning = 100.0;
  dose.days_to_finished = 100.0;
  dose.infection_efficacy["flu"] = {{0, 100, 0.25}};
  p.vaccine_trajectory->addDose(dose);
  const double with_vaccine = p.getSusceptibility(3.0, "flu");
  CHECK(with_vaccine == doctest::Approx(natural_only * 0.75));

  REQUIRE(drugs->startCourse(p, drugs->config().drugs[0].regimens[0], 0.0));
  CHECK(p.getSusceptibility(3.0, "flu") ==
        doctest::Approx(natural_only * 0.75 * 0.5));
}

TEST_CASE("Drug course - a susceptibility cut gives the expected attack rate") {
  Disease disease = makeTwoModeDisease();
  Regimen r = stepRegimen("full", 0);
  r.infection_efficacy["flu"] = {{0, 100, 0.6}};
  auto drugs = managerOf({{r}});

  Pair pair;
  const int trials = 4000;
  const double lambda = 0.3;  // contacts times one hour of constant curve
  const int plain = infectedOf(pair, disease, trials);
  REQUIRE(drugs->startCourse(pair.world.people[0],
                             drugs->config().drugs[0].regimens[0], 0.0));
  const int cut = infectedOf(pair, disease, trials);

  CHECK(plain / double(trials) ==
        doctest::Approx(1.0 - std::exp(-lambda)).epsilon(0.05));
  CHECK(cut / double(trials) ==
        doctest::Approx(1.0 - std::exp(-lambda * 0.4)).epsilon(0.07));
  CHECK(cut < plain);
}

namespace {

// Attack rate with an infectiousness cut on the source, for any infectiousness
// shape. The cut is a policy modifier, so the same seeds give a subset of the
// uncut infections and the rate follows 1 - (1 - p)^(1 - cut).
void checkSourceCut(InfectiousnessMode shape) {
  Disease disease = makeTwoModeDisease(shape);
  Regimen r = stepRegimen("full", 0);
  r.infectiousness_cut = {0.6, 0.6};
  auto drugs = managerOf({{r}});

  Pair pair;
  const int trials = 4000;
  const int plain = infectedOf(pair, disease, trials);
  REQUIRE(plain > 400);

  PolicyManager policy(pair.world);
  policy.setDrugManager(drugs.get());
  REQUIRE(drugs->startCourse(pair.world.people[1],
                             drugs->config().drugs[0].regimens[0], 0.0));
  policy.initializeTransmissionModifiers(disease, 5.0);
  const int cut = infectedOf(pair, disease, trials, &policy);

  const double p0 = plain / double(trials);
  const double expected = 1.0 - std::pow(1.0 - p0, 0.4);
  CHECK(cut / double(trials) == doctest::Approx(expected).epsilon(0.08));
  CHECK(cut < plain);
}

}  // namespace

TEST_CASE(
    "Drug course - an infectiousness cut lowers secondary cases, stage "
    "driven") {
  checkSourceCut(InfectiousnessMode::STAGE_DRIVEN);
}

TEST_CASE(
    "Drug course - an infectiousness cut lowers secondary cases, trajectory "
    "driven") {
  checkSourceCut(InfectiousnessMode::TRAJECTORY_DRIVEN);
}

TEST_CASE("Drug course - a cut written per mode reaches only that mode") {
  Disease disease = makeTwoModeDisease();
  Regimen r = stepRegimen("full", 0);
  r.infectiousness_cut = {0.0, 0.75};  // the surface mode only
  auto drugs = managerOf({{r}});
  Pair pair;
  PolicyManager policy(pair.world);
  policy.setDrugManager(drugs.get());
  drugs->startCourse(pair.world.people[1], drugs->config().drugs[0].regimens[0],
                     0.0);
  policy.initializeTransmissionModifiers(disease, 5.0);
  const auto source = TransmissionEffectChannel::SourceInfectiousness;
  CHECK(policy.personModifier(pair.world.people[1], 0, source) == 1.0);
  CHECK(policy.personModifier(pair.world.people[1], 1, source) ==
        doctest::Approx(0.25));
  CHECK(policy.personModifier(pair.world.people[0], 1, source) == 1.0);
}

TEST_CASE("Drug course - a cut on the fomite mode scales the deposit") {
  Disease disease = makeTwoModeDisease();
  const auto deposit = [&](double cut) {
    Pair pair;
    pair.world.venues[0].fomite_history.assign(1, {});
    pair.world.people[1].infection = std::make_unique<Infection>(
        &disease, 0.0, &pair.world.people[1], 3, kNoTransmissionContext,
        nullptr, "office", 0);
    Regimen r = stepRegimen("full", 0);
    r.infectiousness_cut = {0.0, cut};
    auto drugs = managerOf({{r}});
    PolicyManager policy(pair.world);
    policy.setDrugManager(drugs.get());
    drugs->startCourse(pair.world.people[1],
                       drugs->config().drugs[0].regimens[0], 0.0);
    policy.initializeTransmissionModifiers(disease, 5.0);

    ContactMatrixConfig cm;
    cm.allow_default_matrix = true;
    finalizeContactMatrices(cm, pair.world, disease);
    SimulationConfig sim;
    ParallelConfig parallel;
    InteractionManager im(pair.world, cm, sim, parallel, &disease, nullptr);
    im.setPolicyManager(&policy);
    std::vector<PersonLocation> locations;
    locations.push_back({1, 0, -1, 0, 255, 1});
    im.processTransmissions(locations, 5.0, 1.0, nullptr);
    REQUIRE(!pair.world.venues[0].fomite_history[0].empty());
    return pair.world.venues[0].fomite_history[0].back().amount;
  };
  const double none = deposit(0.0);
  REQUIRE(none > 0.0);
  CHECK(deposit(0.6) == doctest::Approx(none * 0.4));
}

TEST_CASE(
    "Drug course - the infectiousness cut changes at whole days and only for "
    "people on a course") {
  Disease disease = makeTwoModeDisease();
  Regimen r = shapedRegimen("full", 0);
  r.days_to_onset = 0;
  r.infectiousness_cut = {0.8, 0.8};
  auto drugs = managerOf({{r}});
  WorldState world;
  for (int i = 0; i < 4; ++i) world.people.push_back(makePerson(i));
  world.buildIndices();
  PolicyManager policy(world);
  policy.setDrugManager(drugs.get());
  const auto source = TransmissionEffectChannel::SourceInfectiousness;
  const auto modifier = [&](int id) {
    return policy.personModifier(world.people[id], 0, source);
  };
  policy.initializeTransmissionModifiers(disease, 10.0);
  const size_t table_before = policy.transmissionModifierTable().size();
  REQUIRE(drugs->startCourse(world.people[2],
                             drugs->config().drugs[0].regimens[0], 10.0));
  const auto refresh = [&](double time) {
    policy.refreshTransmissionModifiers(time, {});
  };

  refresh(10.0);
  CHECK(modifier(2) == doctest::Approx(1.0));  // the day it starts
  refresh(11.0);
  CHECK(modifier(2) == doctest::Approx(1.0 - 0.4));  // half way up
  refresh(11.9);                                     // same day, same value
  CHECK(modifier(2) == doctest::Approx(1.0 - 0.4));
  refresh(12.0);
  CHECK(modifier(2) == doctest::Approx(0.2));
  refresh(16.0);
  CHECK(modifier(2) == doctest::Approx(1.0 - 0.8 * 2.0 / 3.0));
  // Nobody else was touched
  CHECK(modifier(0) == 1.0);
  CHECK(modifier(3) == 1.0);
  CHECK(world.people[0].transmission_modifier_set_id == 0);
  CHECK(table_before >= 1);
  // Past the finish the person is back to the identity set and has no courses
  refresh(18.0);
  CHECK(modifier(2) == 1.0);
  CHECK(world.people[2].transmission_modifier_set_id == 0);
  CHECK(world.people[2].drug_courses == nullptr);
  CHECK(drugs->onCourse().empty());
}

TEST_CASE(
    "Drug course - a policy effect and a drug cut on the same person "
    "multiply") {
  Disease disease = makeTwoModeDisease();
  Regimen r = stepRegimen("full", 0);
  r.infectiousness_cut = {0.6, 0.6};
  auto drugs = managerOf({{r}});
  WorldState world;
  for (int i = 0; i < 2; ++i) world.people.push_back(makePerson(i));
  world.buildIndices();
  PolicyManager policy(world);
  TemporalPolicy mask;
  mask.name = "masks";
  mask.action.compliance_rate = 1.0;
  policy.addTemporalPolicy(mask);
  PolicyTransmissionEffect effect;
  effect.policy_index = 0;
  effect.scope = TransmissionEffectScope::Person;
  effect.mode_name = "direct";
  effect.channel = TransmissionEffectChannel::SourceInfectiousness;
  effect.multiplier = 0.5;
  policy.addTransmissionEffect(effect);
  policy.setDrugManager(drugs.get());
  policy.precomputePolicyApplicability(world.people);
  drugs->startCourse(world.people[0], drugs->config().drugs[0].regimens[0],
                     0.0);
  policy.initializeTransmissionModifiers(disease, 5.0);

  const auto source = TransmissionEffectChannel::SourceInfectiousness;
  // The policy halves the direct mode for both, the drug cuts both modes of
  // the person on a course
  CHECK(policy.personModifier(world.people[0], 0, source) ==
        doctest::Approx(0.5 * 0.4));
  CHECK(policy.personModifier(world.people[1], 0, source) ==
        doctest::Approx(0.5));
  CHECK(policy.personModifier(world.people[0], 1, source) ==
        doctest::Approx(0.4));
  CHECK(policy.personModifier(world.people[1], 1, source) == 1.0);
}

TEST_CASE(
    "Drug course - a person on the same drug is not given it again, whatever "
    "the regimen") {
  auto drugs = managerOf({{stepRegimen("a", 0, 5), stepRegimen("b", 0, 5)}});
  const Regimen& a = drugs->config().drugs[0].regimens[0];
  const Regimen& b = drugs->config().drugs[0].regimens[1];
  Person p = makePerson(0);
  REQUIRE(drugs->startCourse(p, a, 0.0));
  CHECK_FALSE(drugs->startCourse(p, a, 3.0));
  CHECK_FALSE(drugs->startCourse(p, b, 3.0));
  // Once the course has finished it can be offered again
  CHECK(drugs->startCourse(p, b, 5.0));
  CHECK(p.drug_courses->courses.size() == 1);
}

TEST_CASE(
    "Drug course - two drugs overlap only when each regimen lists the other") {
  Regimen a = stepRegimen("a", 0), b = stepRegimen("b", 1);
  Regimen c = stepRegimen("c", 2), d = stepRegimen("d", 2);
  a.compatible_with = {1};  // a lists drug 1
  b.compatible_with = {0};  // and b lists drug 0 back
  c.compatible_with = {0};  // c lists drug 0 but drug 0 does not list c
  auto drugs = managerOf({{a}, {b}, {c, d}});
  const Regimen& ra = drugs->config().drugs[0].regimens[0];
  const Regimen& rb = drugs->config().drugs[1].regimens[0];
  const Regimen& rc = drugs->config().drugs[2].regimens[0];

  SUBCASE("compatible drugs run together and their cuts multiply") {
    Regimen x = stepRegimen("x", 0), y = stepRegimen("y", 1);
    x.infection_efficacy["flu"] = {{0, 100, 0.5}};
    y.infection_efficacy["flu"] = {{0, 100, 0.5}};
    x.infectiousness_cut = {0.5};
    y.infectiousness_cut = {0.5};
    x.compatible_with = {1};
    y.compatible_with = {0};
    auto both = managerOf({{x}, {y}});
    Person p = makePerson(0);
    REQUIRE(both->startCourse(p, both->config().drugs[0].regimens[0], 0.0));
    REQUIRE(both->startCourse(p, both->config().drugs[1].regimens[0], 0.0));
    CHECK(p.getSusceptibility(1.0, "flu") == doctest::Approx(0.25));
    CHECK(p.drug_courses->sourceMultiplier(1.0, 0) == doctest::Approx(0.25));
  }
  SUBCASE("a one sided listing never overlaps, in either order") {
    Person first = makePerson(0), second = makePerson(1);
    REQUIRE(drugs->startCourse(first, ra, 0.0));
    CHECK_FALSE(drugs->startCourse(first, rc, 0.0));
    REQUIRE(drugs->startCourse(second, rc, 0.0));
    CHECK_FALSE(drugs->startCourse(second, ra, 0.0));
  }
  SUBCASE("two drugs with no listing do not overlap") {
    Person p = makePerson(0);
    Regimen plain_a = stepRegimen("pa", 0), plain_b = stepRegimen("pb", 1);
    auto two = managerOf({{plain_a}, {plain_b}});
    REQUIRE(two->startCourse(p, two->config().drugs[0].regimens[0], 0.0));
    CHECK_FALSE(two->startCourse(p, two->config().drugs[1].regimens[0], 1.0));
    CHECK(two->startCourse(p, two->config().drugs[1].regimens[0], 20.0));
  }
}

// =============================================================================
// The file
// =============================================================================

namespace {

constexpr const char* kDiseaseFile = "tests/configs/simulator_disease.yaml";

std::string loadError(const std::string& body) {
  ScopedTestFiles files("june_case_response_loader");
  const auto file = files.write("case_response.yaml", body);
  Disease disease = DiseaseLoader::loadFromYAML(kDiseaseFile);
  try {
    CaseResponseLoader::load(file.string(), disease);
  } catch (const std::exception& e) {
    return e.what();
  }
  return "";
}

const char* kGoodDrug =
    "drugs:\n"
    "  av:\n"
    "    regimens:\n"
    "      post_exposure:\n"
    "        days_to_onset: 1\n"
    "        days_to_effective: 1\n"
    "        days_to_waning: 5\n"
    "        days_to_finished: 5\n"
    "        infection_efficacy: {test_disease: {0-17: 0.3, 18-100: 0.7}}\n"
    "        infectiousness_efficacy: 0.6\n"
    "        compatible_with: [other]\n"
    "        treated_paths:\n"
    "          test_disease:\n"
    "            - {if_in: mild, then: [{stage: recovered}]}\n"
    "  other:\n"
    "    regimens:\n"
    "      course:\n"
    "        days_to_effective: 0\n"
    "        days_to_waning: 3\n"
    "        days_to_finished: 3\n"
    "        compatible_with: [av]\n";

}  // namespace

TEST_CASE("Case response file - a good file loads with every field") {
  ScopedTestFiles files("june_case_response_loader");
  const auto file = files.write("case_response.yaml", kGoodDrug);
  Disease disease = DiseaseLoader::loadFromYAML(kDiseaseFile);
  const CaseResponseConfig config =
      CaseResponseLoader::load(file.string(), disease);
  REQUIRE(config.drugs.size() == 2);
  const Regimen& r = config.drugs[0].regimens[0];
  CHECK(r.name == "post_exposure");
  CHECK(r.days_to_finished == 5.0);
  CHECK(r.infectiousness_cut.size() == static_cast<size_t>(disease.numModes()));
  CHECK(r.infectiousness_cut[0] == 0.6);
  CHECK(r.compatible_with == std::vector<int>{1});
  CHECK(r.infection_efficacy.at("test_disease").size() == 2);
  CHECK(config.drugs[0].treated_paths[0].size() == 1);
}

TEST_CASE("Case response file - every bad drug is refused with a reason") {
  const auto swap = [&](const std::string& from, const std::string& to) {
    std::string body = kGoodDrug;
    const size_t at = body.find(from);
    REQUIRE(at != std::string::npos);
    body.replace(at, from.size(), to);
    return loadError(body);
  };
  const auto has = [](const std::string& message, const std::string& text) {
    return message.find(text) != std::string::npos;
  };

  CHECK(has(swap("days_to_waning: 5", "days_to_waning: 0.5"),
            "days_to_effective"));  // effective after waning
  CHECK(has(swap("        days_to_finished: 5\n", ""), "days_to_finished"));
  CHECK(has(swap("compatible_with: [other]", "compatible_with: [nobody]"),
            "nobody"));
  CHECK(
      has(swap("infectiousness_efficacy: 0.6", "infectiousness_efficacy: 1.5"),
          "infectiousness_efficacy"));
  CHECK(has(swap("infectiousness_efficacy: 0.6",
                 "infectiousness_efficacy: {nonesuch: 0.5}"),
            "nonesuch"));
  CHECK(has(swap("{test_disease: {0-17", "{covid19: {0-17"), "covid19"));
  CHECK(has(swap("          test_disease:\n", "          covid19:\n"),
            "covid19"));
  CHECK(has(swap("if_in: mild", "if_in: nonesuch"), "nonesuch"));
  CHECK(has(swap("regimens:\n      post_exposure",
                 "stock: {initial: 5}\n    regimens:\n      post_exposure"),
            "stock"));
  CHECK(has(swap("days_to_onset: 1\n        days_to_effective: 1",
                 "days_to_onset: 3\n        days_to_effective: 1"),
            "days_to_onset"));
  // Parts of the file that are not built yet are refused, not ignored
  CHECK(has(loadError(std::string(kGoodDrug) + "routine_testing: {}\n"),
            "routine_testing"));
  CHECK(has(loadError("drugs:\n  av: {}\n"), "regimens"));
}

TEST_CASE("Case response file - a drug named with no file is refused") {
  Disease disease = DiseaseLoader::loadFromYAML(kDiseaseFile);
  CHECK_THROWS_WITH_AS(CaseResponseLoader::load("no/such/file.yaml", disease),
                       doctest::Contains("case_response_file"),
                       std::runtime_error);
}

TEST_CASE("Drug manager - names it does not have throw") {
  auto drugs = managerOf({{stepRegimen("a", 0)}});
  CHECK_THROWS_WITH_AS(drugs->findRegimen("drug0", "b"),
                       doctest::Contains("no regimen 'b'"), std::runtime_error);
  CHECK_THROWS_WITH_AS(drugs->findRegimen("nope", "a"),
                       doctest::Contains("no drug named 'nope'"),
                       std::runtime_error);
}

// =============================================================================
// A visitor from another rank carries the cuts
// =============================================================================

#ifdef USE_MPI
TEST_CASE("Drug course - the cuts reach a visitor payload") {
  Disease disease = makeTwoModeDisease();
  Regimen r = stepRegimen("full", 0);
  r.infection_efficacy["flu"] = {{0, 100, 0.3}};
  r.infectiousness_cut = {0.5, 0.5};
  auto drugs = managerOf({{r}});

  WorldState world;
  world.people.push_back(makePerson(0));
  world.buildIndices();
  PolicyManager policy(world);
  policy.setDrugManager(drugs.get());
  EmissionCalculator calculator(disease, 6.0);

  PersonLocation location;
  location.person_id = 0;
  location.venue_id = 0;
  const auto pack = [&] {
    return buildVisitorPayload(location, world.people[0], 1, 5.0, disease,
                               &policy, calculator);
  };
  policy.initializeTransmissionModifiers(disease, 5.0);
  const Domain::VisitorData before = pack();
  REQUIRE(drugs->startCourse(world.people[0],
                             drugs->config().drugs[0].regimens[0], 5.0));
  policy.refreshTransmissionModifiers(5.0, {});
  const Domain::VisitorData after = pack();

  CHECK(before.target_susceptibility[0] == doctest::Approx(1.0));
  CHECK(after.target_susceptibility[0] == doctest::Approx(0.7));
  // The visitor carries exactly what a local person would read
  CHECK(after.susceptibility == world.people[0].getSusceptibility(5.0, "flu"));
  CHECK(after.target_susceptibility[0] ==
        doctest::Approx(world.people[0].getSusceptibility(5.0, "flu")));
  // The home rank scales the emission by the cut before it is sent
  CHECK(after.emission.infectiousness_by_mode.size() ==
        before.emission.infectiousness_by_mode.size());
}
#endif

// =============================================================================
// Checkpoint
// =============================================================================

TEST_CASE("Checkpoint - drug courses survive a restore") {
  using namespace june::simulator_fixture;
  ScopedTestFiles files{"june_test_drug_checkpoint"};
  const auto drug_file = files.write("case_response.yaml", kGoodDrug);

  const auto makeConfig = [&](WorldState& world) {
    Config config = makeSmallWorldConfig(world, "2020-01-10");
    config.simulation.case_response_file = drug_file.string();
    return config;
  };

  std::vector<std::pair<std::string, double>> expected;
  {
    WorldState world;
    buildSmallWorld(world);
    Config config = makeConfig(world);
    Simulator simulator(world, config, nullptr,
                        "tests/configs/simulator_infection_seeds.yaml",
                        (files.directory() / "written.h5").string());
    // Two drugs on person 0 (they list each other), one on person 1
    world.people[0].drug_courses = nullptr;
    REQUIRE(simulator.getDrugManager());
    DrugManager& drugs = *simulator.getDrugManager();
    const Regimen& pe = drugs.findRegimen("av", "post_exposure");
    const Regimen& other = drugs.findRegimen("other", "course");
    REQUIRE(drugs.startCourse(world.people[0], pe, 1.0));
    REQUIRE(drugs.startCourse(world.people[0], other, 2.0));
    REQUIRE(drugs.startCourse(world.people[1], pe, 2.0));
    simulator.writeCheckpoint(2, "2020-01-03");
  }
  WorldState world;
  buildSmallWorld(world);
  Config config = makeConfig(world);
  Simulator simulator(world, config, nullptr,
                      "tests/configs/simulator_infection_seeds.yaml",
                      (files.directory() / "restored.h5").string());
  simulator.restoreFromCheckpoint(
      (files.directory() / "checkpoints" / "checkpoint_20200103_day002")
          .string());

  REQUIRE(world.people[0].drug_courses);
  REQUIRE(world.people[1].drug_courses);
  const auto& c0 = world.people[0].drug_courses->courses;
  REQUIRE(c0.size() == 2);
  CHECK(c0[0].regimen->name == "post_exposure");
  CHECK(c0[0].start_day == 1.0);
  CHECK(c0[1].regimen->name == "course");
  CHECK(c0[1].start_day == 2.0);
  CHECK(world.people[1].drug_courses->courses.size() == 1);
  CHECK(simulator.getDrugManager()->onCourse().size() == 2);
  CHECK(world.people[2].drug_courses == nullptr);
}
