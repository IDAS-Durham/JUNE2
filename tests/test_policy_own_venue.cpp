#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "core/world_state.h"
#include "doctest.h"
#include "epidemiology/disease.h"
#include "epidemiology/policy.h"
#include "policy_test_helpers.h"
#include "test_utils.h"
#include "transmission_fixtures.h"

// A trigger asked about each person's own venue, holding it for a fixed time.

using namespace june;
using namespace june::policy_test;

namespace {

constexpr int16_t kResidence = 0;
constexpr int16_t kPrimary = 1;
constexpr uint8_t kHouseholdType = 0;
constexpr uint8_t kDormType = 1;
constexpr uint8_t kWorkType = 2;
constexpr int kSize = 3;

// `homes` households of three, then one dorm of three, all working at one
// office, which is the last venue.
struct Homes {
  int households = 2;
  VenueId dorm() const { return households; }
  VenueId office() const { return households + 1; }
  PersonId member(VenueId home, int j) const { return home * kSize + j; }
};

WorldState makeWorld(const Homes& shape) {
  WorldState world;
  world.activity_names = {"residence", "primary_activity"};
  world.venue_type_names = {"household", "dorm", "office"};
  for (VenueId v = 0; v <= shape.office(); ++v) {
    Venue venue{};
    venue.id = v;
    venue.type_id = v < shape.dorm()    ? kHouseholdType
                    : v == shape.dorm() ? kDormType
                                        : kWorkType;
    venue.geo_unit_id = 0;
    venue.parent_id = -1;
    world.venues.push_back(venue);
  }
  for (VenueId home = 0; home <= shape.dorm(); ++home) {
    for (int j = 0; j < kSize; ++j) {
      Person& p = world.people.emplace_back();
      p.id = shape.member(home, j);
      p.age = 40.0f;
      p.geo_unit_id = -1;
      p.activity_meta_start = static_cast<uint32_t>(world.activity_meta.size());
      const auto add = [&](int16_t activity, VenueId venue) {
        world.activity_meta.push_back(
            {activity, static_cast<uint32_t>(world.activity_venues.size()), 1});
        world.activity_venues.push_back({venue, 0});
        ++p.activity_meta_count;
      };
      add(kResidence, home);
      add(kPrimary, shape.office());
    }
  }
  world.buildIndices();
  return world;
}

const std::string kTrigger =
    "{metric: onsets, activate_at: 1, hold_days: 3, "
    "own_venue_types: [household]}";

std::string file(const std::string& trigger = kTrigger,
                 const std::string& extra =
                     "      decision_unit: {shared_venue: residence}\n",
                 const std::string& metric =
                     "{source: stage_admission_today, stage: mild, scope: "
                     "venue, activity: residence}",
                 const std::string& kind = "temporal_policies") {
  return "observed_metrics:\n  onsets: " + metric + "\npolicies:\n  " + kind +
         ":\n    - name: stay_in\n" +
         (kind == "symptom_policies" ? "      symptoms: [mild]\n" : "") +
         "      override_activities: [primary_activity]\n"
         "      replacement: residence\n" +
         extra + "      trigger: " + trigger + "\n";
}

struct Held {
  Homes shape;
  WorldState world;
  Disease disease = makeMildDeadDisease("HoldDisease", 100.0, 1000.0);
  PolicyManager pm{world};

  explicit Held(const std::string& text, int households = 2)
      : shape{households}, world(makeWorld(shape)) {
    REQUIRE(loadPolicyText(pm, text) == "");
    pm.setBaseSeed(2024);
    pm.observedMetrics().resolve(world, disease);
    pm.requireTriggerMetrics();
    applyTemporalPolicyZero(pm, world);
    pm.resolveAll(disease);
    pm.checkDecisionUnits();
  }

  // The day ends with these people having become ill during it.
  void endDay(int day, std::vector<PersonId> onsets = {}) {
    for (PersonId id : onsets)
      pm.observedMetrics().onInfection(world.people[id],
                                       disease.getSymptomId("mild"));
    pm.observedMetrics().reduce();
    pm.advanceTriggers(day);
  }

  // Is this person kept from work in a slot of this day?
  bool home(PersonId who, int day, VenueId at = -2) {
    if (at == -2) at = shape.office();
    return pm
        .getOverride(world.people[who], kPrimary, at, 0,
                     SlotVenueType::fromVenue(at), day + 0.25, 0)
        .has_value();
  }
};

}  // namespace

TEST_CASE("OwnVenueHold - one case keeps the whole home in for hold_days") {
  Held run(file());
  const PersonId ill = run.shape.member(0, 0);
  CHECK_FALSE(run.home(ill, 0));
  run.endDay(0, {ill});
  for (int day = 1; day <= 3; ++day) {
    for (int j = 0; j < kSize; ++j)
      CHECK(run.home(run.shape.member(0, j), day));
    CHECK_FALSE(run.home(run.shape.member(1, 0), day));
    run.endDay(day);
  }
  CHECK_FALSE(run.home(ill, 4));
}

TEST_CASE(
    "OwnVenueHold - later cases do not extend; a case after does restart") {
  Held run(file());
  run.endDay(0, {0});
  run.endDay(1, {1});
  run.endDay(2);
  CHECK(run.home(2, 3));
  run.endDay(3, {2});  // ill on the last held day
  CHECK_FALSE(run.home(2, 4));
  run.endDay(4, {1});
  CHECK(run.home(2, 5));
}

TEST_CASE("OwnVenueHold - the slot venue is irrelevant") {
  Held run(file());
  run.endDay(0, {0});
  CHECK(run.home(1, 1, -1));  // no venue at all, such as in transit
  CHECK(run.pm.suppressesParticipation(
      run.world.people[1], kPrimary,
      SlotVenueType::known(kWorkType, run.shape.office()), 1.25));
  CHECK_FALSE(run.pm.suppressesParticipation(
      run.world.people[1], kResidence, SlotVenueType::known(kHouseholdType, 0),
      1.25));
}

TEST_CASE("OwnVenueHold - only the listed home types are held") {
  Held run(file());
  const PersonId boarder = run.shape.member(run.shape.dorm(), 0);
  run.endDay(0, {boarder});
  CHECK_FALSE(run.home(boarder, 1));
  const auto counts = run.pm.holdCounts(0);
  REQUIRE(counts.size() == 1);
  CHECK(counts[0].held == 0);
}

TEST_CASE("OwnVenueHold - counts of homes held and newly held") {
  Held run(file());
  run.endDay(0, {0, 1});
  CHECK(run.pm.holdCounts(0)[0].held == 1);
  CHECK(run.pm.holdCounts(0)[0].started == 1);
  run.endDay(1, {run.shape.member(1, 0)});
  const auto counts = run.pm.holdCounts(1);
  CHECK(counts[0].policy == "stay_in");
  CHECK(counts[0].held == 2);
  CHECK(counts[0].started == 1);
}

TEST_CASE("OwnVenueHold - a home answers together and the same every time") {
  const int homes = 400;
  const std::string shared =
      "      compliance_rate: 0.5\n"
      "      decision_unit: {shared_venue: residence}\n";
  Held run(file(kTrigger, shared), homes);
  std::vector<PersonId> everyone_first;
  for (VenueId h = 0; h < homes; ++h)
    everyone_first.push_back(run.shape.member(h, 0));
  run.endDay(0, everyone_first);

  std::vector<bool> first;
  int complying = 0;
  for (VenueId h = 0; h < homes; ++h) {
    first.push_back(run.home(run.shape.member(h, 0), 1));
    complying += first.back();
    for (int j = 1; j < kSize; ++j)
      CHECK(run.home(run.shape.member(h, j), 1) == first.back());
  }
  CHECK(complying > 160);
  CHECK(complying < 240);
  // The count of homes held includes those that refuse.
  CHECK(run.pm.holdCounts(0)[0].held == homes);

  for (int day = 1; day <= 4; ++day) run.endDay(day);
  run.endDay(5, everyone_first);
  for (VenueId h = 0; h < homes; ++h)
    CHECK(run.home(run.shape.member(h, 0), 6) == first[h]);
}

TEST_CASE("OwnVenueHold - decision_unit person lets members differ") {
  const int homes = 50;
  Held run(file(kTrigger,
                "      compliance_rate: 0.5\n      decision_unit: person\n"),
           homes);
  std::vector<PersonId> onsets;
  for (VenueId h = 0; h < homes; ++h) onsets.push_back(run.shape.member(h, 0));
  run.endDay(0, onsets);
  int split = 0;
  for (VenueId h = 0; h < homes; ++h)
    split += run.home(run.shape.member(h, 0), 1) !=
             run.home(run.shape.member(h, 1), 1);
  CHECK(split > 0);
}

TEST_CASE("OwnVenueHold - a hold survives a checkpoint round trip") {
  Held before(file());
  before.endDay(0, {0});
  before.endDay(1);
  const auto states = before.pm.triggerStates();

  Held after(file());
  after.pm.observedMetrics().restoreSnapshot(
      before.pm.observedMetrics().snapshot());
  after.pm.restoreTriggerStates(states);
  CHECK(after.home(1, 2));
  after.endDay(2);
  after.endDay(3);
  CHECK_FALSE(after.home(1, 4));

  auto other_form = states;
  other_form[0].form = PolicyManager::TriggerForm::Threshold;
  CHECK(has(thrown([&] { after.pm.restoreTriggerStates(other_form); }),
            "temporal/stay_in"));
}

TEST_CASE("OwnVenueHold - unsupported config is refused by name") {
  const auto refused = [](const std::string& text, const std::string& part) {
    WorldState world = makeWorld({});
    PolicyManager pm{world};
    const std::string message = loadPolicyText(pm, text);
    INFO(message);
    CHECK(has(message, "stay_in"));
    CHECK(has(message, part));
  };
  const auto trigger = [](const std::string& fields) {
    return "{metric: onsets, " + fields + "}";
  };
  const std::string both = "activate_at: 1, hold_days: 3, ";
  const std::string types = "own_venue_types: [household]";
  const std::string unit = "      decision_unit: person\n";

  refused(file(trigger("activate_at: 1, hold_days: 3")), "own_venue_types");
  refused(file(trigger("activate_at: 1, " + types)), "hold_days");
  refused(file(trigger("activate_at: 1, hold_days: 0, " + types)), "hold_days");
  refused(file(trigger(both + "own_venue_types: []")), "own_venue_types");
  for (const std::string extra :
       {"deactivate_at: 0", "calm_days: 2", "tolerance: 1", "tolerance_pct: 1"})
    refused(file(trigger(both + types + ", " + extra)), "hold_days");
  refused(file(kTrigger, ""), "decision_unit");
  refused(file(kTrigger, unit,
               "{source: stage, stage: mild, scope: venue, activity: "
               "residence}"),
          "stage_admission_today");
  refused(file(kTrigger, unit,
               "{source: stage_admission_today, stage: mild, scope: "
               "parent_venue, activity: residence}"),
          "scope: venue");
  refused(file(kTrigger, unit,
               "{source: stage_admission_today, stage: mild, scope: venue, "
               "activity: residence}",
               "symptom_policies"),
          "symptom");
  refused(file(kTrigger, unit + "      replacement_schedule: x\n"),
          "replacement_schedule");
  refused(file(kTrigger, unit + "      transmission_effects_file: x.csv\n"),
          "transmission");
  // decision_unit means nothing on any other policy.
  refused(file("{metric: onsets, activate_at: 1, deactivate_at: 0}", unit),
          "decision_unit");
}

TEST_CASE("OwnVenueHold - an unknown home type is refused") {
  WorldState world = makeWorld({});
  Disease disease = makeMildDeadDisease("HoldDisease", 100.0, 1000.0);
  PolicyManager pm{world};
  REQUIRE(
      loadPolicyText(pm, file("{metric: onsets, activate_at: 1, hold_days: 3, "
                              "own_venue_types: [houseboat]}")) == "");
  pm.observedMetrics().resolve(world, disease);
  pm.requireTriggerMetrics();
  CHECK(has(thrown([&] { pm.resolveAll(disease); }), "houseboat"));
}
