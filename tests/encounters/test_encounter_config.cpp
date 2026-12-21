// Encounter config: what resolve accepts and what it refuses, so a bad config
// stops the run at start-up rather than misbehaving mid-run.

#include <algorithm>
#include <string>
#include <vector>

#include "doctest.h"
#include "encounters/encounter_fixtures.h"

using namespace june;
using namespace june::encounter_fixtures;

namespace {

// Two people, a virtual encounter, one everyone-matching group "G".
EncounterTestWorld groupedVirtualWorld() {
  auto tw = buildEncounterWorld(virtualOptions());
  installFrequencyGroup(tw, "G", 1.0);
  return tw;
}

EncounterTestWorld fourPersonWorld() {
  EncounterWorldOptions options;
  options.people = 4;
  return buildEncounterWorld(options);
}

}  // namespace

// ---- Virtual contact matrix ----

TEST_CASE("config: a virtual matrix that exists only per mode resolves") {
  auto tw = buildEncounterWorld(virtualOptions());
  scheduleAll(tw, "open", {{"all_day", {"leisure", "residence"}}});

  auto& matrices = tw.config.contact_matrices;
  matrices.matrices.erase("romantic_encounter");
  matrices.mode_matrices["romantic_encounter"]["respiratory"] = ContactMatrix();
  matrices.mode_matrices["romantic_encounter"]["physical_contact"] =
      ContactMatrix();
  // The world builder resolved against a flat matrix of this name; resolving
  // again can only find the per-mode one.
  REQUIRE_NOTHROW(tw.config.resolve(tw.world));

  const auto& type = tw.config.coordinated_encounters.plan().types().front();
  CHECK(type.virtual_matrix_name == "romantic_encounter");

  resolveEncounters(tw);
  CoordinatedEncounterManager cem(tw.world, tw.config, 0);
  const auto day = runDay(cem);
  REQUIRE_FALSE(day.proposals.empty());
  CHECK(statusOf(day.replies).accepted > 0);
}

TEST_CASE("config: a virtual encounter with no contact matrix is refused") {
  auto tw = buildEncounterWorld(virtualOptions());
  tw.config.contact_matrices.matrices.erase("romantic_encounter");
  tw.config.contact_matrices.mode_matrices.erase("romantic_encounter");

  CHECK_THROWS_WITH_AS(tw.config.resolve(tw.world),
                       doctest::Contains("virtual_contact_matrix"),
                       std::runtime_error);
  CHECK_THROWS_WITH_AS(tw.config.resolve(tw.world),
                       doctest::Contains("romantic_encounter"),
                       std::runtime_error);
}

// ---- Frequency groups ----

TEST_CASE("config: a group row filter the world cannot answer is refused") {
  auto tw = groupedVirtualWorld();
  SelectionCriterion unknown;
  unknown.property_path = "properties.no_such_property";
  unknown.operator_type = "==";
  unknown.value = std::string("x");
  tw.config.coordinated_encounters.frequency_groups["G"].rows[0].criteria = {
      unknown};

  CHECK_THROWS_AS(tw.config.resolve(tw.world), std::runtime_error);
}

TEST_CASE("config: a group row filter that changes with the day is refused") {
  // A person's row is matched once and kept, so a days_since_recovery filter
  // would stay as it was on the first day.
  auto tw = groupedVirtualWorld();
  SelectionCriterion recovered;
  recovered.property_path = "days_since_recovery";
  recovered.operator_type = "<";
  recovered.value = 30;
  tw.config.coordinated_encounters.frequency_groups["G"].rows[0].criteria = {
      recovered};

  CHECK_THROWS_AS(tw.config.resolve(tw.world), std::runtime_error);
}

TEST_CASE("config: naming an undeclared group is refused") {
  // Undeclared, the group would roll no budget and the encounter would
  // silently never propose.
  auto tw = fourPersonWorld();
  tw.config.coordinated_encounters.encounters[0].frequency_group = "missing";
  CHECK_THROWS_AS(tw.config.resolve(tw.world), std::runtime_error);
}

// ---- Defs and type ids ----

TEST_CASE("config: a def built in code meets the same rules as a loaded one") {
  // It skips the loader, so resolve checks it, switched on or off.
  auto tw = fourPersonWorld();
  auto& ce = tw.config.coordinated_encounters;
  auto& def = ce.encounters[0];
  auto refuses = [&](const char* fragment) {
    for (bool enabled : {true, false}) {
      INFO("enabled=" << enabled);
      ce.enabled = enabled;
      CHECK_THROWS_WITH_AS(tw.config.resolve(tw.world),
                           doctest::Contains(fragment), std::runtime_error);
    }
  };

  SUBCASE("no rate source") {
    def.proposal_probability.reset();
    refuses("missing rate source");
  }
  SUBCASE("two rate sources") {
    def.rate_from_participation = true;
    refuses("more than one rate source");
  }
  SUBCASE("participation with two triggers") {
    def.proposal_probability.reset();
    def.rate_from_participation = true;
    def.trigger_slots = {"leisure", "residence"};
    refuses("exactly one trigger_slots entry");
  }
  SUBCASE("an out-of-range daily_max_distribution") {
    def.daily_max_distribution.count = -1;
    refuses("count must be 0 or more");
  }
  SUBCASE("an out-of-range invite_distribution") {
    def.invite_distribution = {DistributionType::BINOMIAL, 1.0, 1.5, 1};
    refuses("p must be in [0, 1]");
  }
}

TEST_CASE("config: one def owns each type id, enabled or not") {
  auto tw = fourPersonWorld();
  auto& ce = tw.config.coordinated_encounters;

  SUBCASE("two defs with one name: refused, naming it") {
    ce.encounters.push_back(ce.encounters[0]);
    CHECK_THROWS_WITH_AS(tw.config.resolve(tw.world),
                         doctest::Contains("'social'"), std::runtime_error);
    CHECK_THROWS_WITH_AS(
        tw.config.resolve(tw.world),
        doctest::Contains("duplicate coordinated encounter name"),
        std::runtime_error);
  }
  SUBCASE("a disabled def keeps its type id but stays out of the plan") {
    CoordinatedEncounterDef off = ce.encounters[0];
    off.name = "social_off";
    off.enabled = false;
    ce.encounters.push_back(off);
    tw.config.resolve(tw.world);
    const int off_id = tw.world.getEncounterTypeIndex("social_off");
    REQUIRE(off_id >= 0);
    CHECK(off_id != ce.plan().types()[0].type_id);
    REQUIRE(ce.plan().types().size() == 1);
    CHECK(ce.plan().find(static_cast<uint8_t>(off_id)) == nullptr);
  }
  SUBCASE("a disabled def's hop schedule still counts as a visit") {
    // A resumed checkpoint may hold someone mid-trip on it.
    ScheduleType hop;
    hop.name = "sleepover";
    hop.is_temporary = true;
    hop.flat_slots = {TimeSlot{}};
    ScheduleConfig schedule;
    schedule.schedule_types = {hop};
    CoordinatedEncounterDef off = ce.encounters[0];
    off.name = "social_off";
    off.enabled = false;
    off.hop_schedule = "sleepover";
    ce.encounters.push_back(off);
    ce.resolve(tw.world, tw.config.contact_matrices, schedule);
    CHECK(ce.plan().find(static_cast<uint8_t>(
              tw.world.getEncounterTypeIndex("social_off"))) == nullptr);
    CHECK(ce.plan().isVisitSchedule(0));
  }
  SUBCASE("resolving again gives the same table") {
    const uint8_t type_id = ce.plan().types()[0].type_id;
    tw.config.resolve(tw.world);
    REQUIRE(ce.plan().find(type_id) != nullptr);
    CHECK(ce.plan().find(type_id)->name == "social");
    CHECK(ce.plan().types()[0].trigger_activity_indices.size() == 1);
  }
  SUBCASE("an id no def has gives nothing") {
    CHECK(ce.plan().find(200) == nullptr);
  }
}

// ---- Priority order ----

TEST_CASE("config: the plan is in priority order however defs are listed") {
  auto tw = fourPersonWorld();
  auto& ce = tw.config.coordinated_encounters;
  const CoordinatedEncounterDef base = ce.encounters[0];
  auto def = [&](const std::string& name, int priority, bool enabled = true) {
    CoordinatedEncounterDef made = base;
    made.name = name;
    made.priority = priority;
    made.enabled = enabled;
    return made;
  };
  auto names = [](const auto& items) {
    std::vector<std::string> listed;
    for (const auto& item : items) listed.push_back(item.name);
    return listed;
  };
  using Names = std::vector<std::string>;

  // Out of order, with a tie each side of the switched-off def.
  ce.encounters = {def("last", 20), def("off", 10, false), def("tie_b", 10),
                   def("first", -5), def("tie_a", 10)};
  const Names listed = names(ce.encounters);
  const Names plan_order = {"first", "tie_b", "tie_a", "last"};
  const Names registry_order = {"first", "off", "tie_b", "tie_a", "last"};
  tw.world.encounter_type_names.clear();

  auto checkPlan = [&] {
    const auto& types = ce.plan().types();
    CHECK(names(types) == plan_order);
    for (size_t position = 0; position < types.size(); ++position) {
      CAPTURE(position);
      // The switched-off def takes no stream number.
      CHECK(types[position].rng_stream == position);
      CHECK(types[position].type_id ==
            tw.world.getEncounterTypeIndex(types[position].name));
      CHECK(ce.plan().find(types[position].type_id) == &types[position]);
    }
  };

  SUBCASE("ties keep list order, and new ids follow priority") {
    tw.config.resolve(tw.world);
    checkPlan();
    CHECK(tw.world.encounter_type_names == registry_order);
  }
  SUBCASE("ids are the same with encounters switched off") {
    ce.enabled = false;
    tw.config.resolve(tw.world);
    CHECK(ce.plan().types().empty());
    CHECK(tw.world.encounter_type_names == registry_order);
  }
  SUBCASE("a name the world already has keeps its id") {
    tw.world.encounter_type_names = {"last", "tie_a"};
    tw.config.resolve(tw.world);
    checkPlan();
    CHECK(tw.world.encounter_type_names ==
          Names{"last", "tie_a", "first", "off", "tie_b"});
  }
  SUBCASE("resolving twice gives the same plan and ids") {
    tw.config.resolve(tw.world);
    tw.config.resolve(tw.world);
    checkPlan();
    CHECK(tw.world.encounter_type_names == registry_order);
    CHECK(names(ce.encounters) == listed);
  }
  SUBCASE("a tie made after a resolve still follows the list") {
    tw.config.resolve(tw.world);
    for (auto& enc : ce.encounters) enc.priority = 0;
    tw.config.resolve(tw.world);
    CHECK(names(ce.plan().types()) ==
          Names{"last", "tie_b", "first", "tie_a"});
    CHECK(tw.world.encounter_type_names == registry_order);
  }
}

// ---- Schedules ----

TEST_CASE("config: a day longer than 64 slots is refused") {
  // A host's slots are a 64-bit mask; refuse at resolve on every rank, not
  // when some host first proposes.
  EncounterWorldOptions options;
  options.name = "social_encounters";
  auto tw = buildEncounterWorld(options);
  ScheduleType sched = makeLeisureSchedule("long_day", 64, 1.0, 1.0);
  auto& ce = tw.config.coordinated_encounters;
  ScheduleConfig schedule;
  schedule.schedule_types = {sched};
  CHECK_NOTHROW(ce.resolve(tw.world, tw.config.contact_matrices, schedule));

  sched.slots_by_day_type["rest_day"].push_back(
      sched.slots_by_day_type["rest_day"].front());
  schedule.schedule_types = {sched};
  CHECK_THROWS_WITH_AS(
      ce.resolve(tw.world, tw.config.contact_matrices, schedule),
      doctest::Contains("65 slots on day type 'rest_day'"),
      std::runtime_error);

  SUBCASE("no encounter runs, so the long day is fine") {
    ce.encounters[0].enabled = false;
    CHECK_NOTHROW(ce.resolve(tw.world, tw.config.contact_matrices, schedule));
  }
}

TEST_CASE("config: a day type offering the trigger needs a participation row") {
  auto tw = buildParticipationWorld(2);
  ScheduleType sched = makeLeisureSchedule("merchant", 1, 0.1, 0.0);
  sched.participation_by_day_type["workday"]["leisure"] = 0.1;
  tw.config.schedule.day_type_cycle = {"workday", "rest_day"};
  tw.config.schedule.day_type_names = {"workday", "rest_day"};
  tw.config.schedule.default_schedule_type = "merchant";

  SUBCASE("missing row for rest_day is refused") {
    tw.config.schedule.schedule_types = {sched};
    CHECK_THROWS_WITH_AS(tw.config.resolve(tw.world),
                         doctest::Contains("'merchant' offers 'leisure' on "
                                           "day type 'rest_day'"),
                         std::runtime_error);
  }
  SUBCASE("an explicit 0.0 is fine") {
    sched.participation_by_day_type["rest_day"]["leisure"] = 0.0;
    tw.config.schedule.schedule_types = {sched};
    CHECK_NOTHROW(tw.config.resolve(tw.world));
  }
  SUBCASE("a missing row is ignored when the feature is off") {
    tw.config.schedule.schedule_types = {sched};
    tw.config.coordinated_encounters.enabled = false;
    CHECK_NOTHROW(tw.config.resolve(tw.world));
  }
  SUBCASE("a missing row is ignored for a disabled encounter") {
    tw.config.schedule.schedule_types = {sched};
    tw.config.coordinated_encounters.encounters[0].enabled = false;
    CHECK_NOTHROW(tw.config.resolve(tw.world));
  }
  SUBCASE("a coordinated-only offer counts too") {
    for (auto& slot : sched.slots_by_day_type["rest_day"]) {
      slot.allowed_activities = {"residence"};
      slot.coordinated_only_activities = {"leisure"};
    }
    tw.config.schedule.schedule_types = {sched};
    CHECK_THROWS_AS(tw.config.resolve(tw.world), std::runtime_error);
  }
  SUBCASE("encounters without the opt-in are not checked") {
    auto& def = tw.config.coordinated_encounters.encounters[0];
    def.rate_from_participation = false;
    def.proposal_probability = 0.5;
    tw.config.schedule.schedule_types = {sched};
    CHECK_NOTHROW(tw.config.resolve(tw.world));
  }
}
