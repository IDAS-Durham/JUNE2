// Encounter config: what resolve accepts and what it refuses, so a bad config
// stops the run at start-up rather than misbehaving mid-run.

#include <algorithm>
#include <iostream>
#include <limits>
#include <sstream>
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

// Four people and one def per rate source, listed out of priority order:
//   alpha  proposal_probability, every scalar off its default
//   beta   csv group "G"
//   gamma  participation, budget-only group "B", hop schedule "sleepover"
//   delta  switched off
// Resolved against a schedule config of "regular" (index 0) and the
// temporary "sleepover" (index 1, three slots, returning to "regular").
EncounterTestWorld mixedPlanWorld() {
  auto tw = fourPersonWorld();
  auto& ce = tw.config.coordinated_encounters;
  installFrequencyGroup(tw, "G", 0.5);
  FrequencyGroup budget;
  budget.name = "B";
  budget.budget_only = true;
  ce.frequency_groups["B"] = budget;

  const CoordinatedEncounterDef base = ce.encounters[0];
  CoordinatedEncounterDef alpha = base;
  alpha.name = "alpha";
  alpha.priority = 1;
  alpha.proposal_probability = 0.25;
  alpha.acceptance_probability = 0.5;
  alpha.min_attendees = 3;
  alpha.invite_distribution = {DistributionType::POISSON, 2.0, 0.5, 1};
  alpha.daily_max_distribution = {DistributionType::FIXED, 1.0, 0.5, 2};
  CoordinatedEncounterDef beta = base;
  beta.name = "beta";
  beta.priority = 2;
  beta.proposal_probability.reset();
  beta.frequency_group = "G";
  CoordinatedEncounterDef gamma = base;
  gamma.name = "gamma";
  gamma.priority = 3;
  gamma.proposal_probability.reset();
  gamma.rate_from_participation = true;
  gamma.frequency_group = "B";
  gamma.hop_schedule = "sleepover";
  CoordinatedEncounterDef delta = base;
  delta.name = "delta";
  delta.priority = 4;
  delta.enabled = false;
  ce.encounters = {delta, gamma, alpha, beta};

  ScheduleType regular;
  regular.name = "regular";
  ScheduleType sleepover;
  sleepover.name = "sleepover";
  sleepover.is_temporary = true;
  sleepover.flat_slots = {TimeSlot{}, TimeSlot{}, TimeSlot{}};
  sleepover.return_schedule_idx = 0;
  tw.config.schedule.schedule_types = {regular, sleepover};
  ce.resolve(tw.world, tw.config.contact_matrices, tw.config.schedule);
  return tw;
}

// What the manager prints on construction at this rank, with std::cout at
// its default format so earlier tests cannot leak a precision in.
std::string constructionLog(const EncounterTestWorld& tw, int mpi_rank) {
  std::ostringstream captured;
  std::ios saved_format(nullptr);
  saved_format.copyfmt(std::cout);
  std::cout.copyfmt(std::ios(nullptr));
  std::streambuf* original = std::cout.rdbuf(captured.rdbuf());
  {
    CoordinatedEncounterManager cem(tw.world, tw.config, mpi_rank);
  }
  std::cout.rdbuf(original);
  std::cout.copyfmt(saved_format);
  return captured.str();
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

TEST_CASE("config: min_attendees below 1 is refused, switched on or off") {
  auto tw = fourPersonWorld();
  auto& ce = tw.config.coordinated_encounters;
  auto& def = ce.encounters[0];

  for (int below_one : {0, -1}) {
    for (bool enabled : {true, false}) {
      INFO("min_attendees=" << below_one << " enabled=" << enabled);
      ce.enabled = enabled;
      def.min_attendees = below_one;
      CHECK_THROWS_WITH_AS(
          tw.config.resolve(tw.world),
          ("coordinated encounter 'social': min_attendees " +
           std::to_string(below_one) + " is below 1")
              .c_str(),
          std::runtime_error);
    }
  }
  for (int allowed : {1, 2}) {
    INFO("min_attendees=" << allowed);
    def.min_attendees = allowed;
    CHECK_NOTHROW(tw.config.resolve(tw.world));
  }
}

TEST_CASE("config: a probability outside [0, 1] is refused, on or off") {
  auto tw = fourPersonWorld();
  auto& ce = tw.config.coordinated_encounters;
  auto& def = ce.encounters[0];
  REQUIRE(def.proposal_probability.has_value());
  const CoordinatedEncounterDef valid_def = def;
  const double not_a_number = std::numeric_limits<double>::quiet_NaN();

  for (double impossible : {20.0, 1.001, -0.3, not_a_number}) {
    for (bool enabled : {true, false}) {
      INFO("probability=" << impossible << " enabled=" << enabled);
      ce.enabled = enabled;
      def = valid_def;
      def.proposal_probability = impossible;
      CHECK_THROWS_WITH_AS(
          tw.config.resolve(tw.world),
          doctest::Contains("'social' proposal_probability must be in [0, 1]"),
          std::runtime_error);
      def = valid_def;
      def.acceptance_probability = impossible;
      CHECK_THROWS_WITH_AS(
          tw.config.resolve(tw.world),
          doctest::Contains(
              "'social' acceptance_probability must be in [0, 1]"),
          std::runtime_error);
    }
  }
  for (double allowed : {0.0, 1.0}) {
    INFO("probability=" << allowed);
    def.proposal_probability = allowed;
    def.acceptance_probability = allowed;
    CHECK_NOTHROW(tw.config.resolve(tw.world));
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

// ---- What the plan holds ----

TEST_CASE("config: the plan holds each type and group resolved") {
  auto tw = mixedPlanWorld();
  const EncounterPlan& plan = tw.config.coordinated_encounters.plan();

  REQUIRE(plan.groups().size() == 2);
  CHECK(plan.groups()[0].name == "B");
  CHECK(plan.groups()[0].budget_only);
  CHECK(plan.groups()[0].rng_key == hash_name("B"));
  CHECK(plan.groups()[0].rows.empty());
  CHECK(plan.groups()[1].name == "G");
  CHECK_FALSE(plan.groups()[1].budget_only);
  CHECK(plan.groups()[1].rng_key == hash_name("G"));
  REQUIRE(plan.groups()[1].rows.size() == 1);
  CHECK(plan.groups()[1].rows[0].daily_probability == 0.5);
  CHECK(plan.groups()[1].rows[0].criteria.empty());

  REQUIRE(plan.types().size() == 3);
  const EncounterType& alpha = plan.types()[0];
  const EncounterType& beta = plan.types()[1];
  const EncounterType& gamma = plan.types()[2];

  CHECK(alpha.name == "alpha");
  CHECK(alpha.type_id == tw.world.getEncounterTypeIndex("alpha"));
  CHECK(alpha.network_idx == tw.world.getNetworkTypeIndex("friendships"));
  CHECK_FALSE(alpha.is_virtual);
  CHECK(alpha.virtual_matrix_name.empty());
  CHECK(alpha.venue_type_ids == std::vector<int>{kEncounterVenueTypeId});
  CHECK(alpha.trigger_mask == (ActivityMask(1) << 2));
  CHECK(alpha.trigger_activity_indices == std::vector<int16_t>{2});
  CHECK_FALSE(alpha.visit_hop.has_value());
  CHECK(alpha.min_attendees == 3);
  CHECK(alpha.priority == 1);
  CHECK(alpha.acceptance_probability == 0.5);
  CHECK(alpha.rate_source == ProposalRateSource::Probability);
  CHECK(alpha.proposal_probability == 0.25);
  CHECK(alpha.invite_distribution.type == DistributionType::POISSON);
  CHECK(alpha.invite_distribution.mean == 2.0);
  CHECK(alpha.daily_max_distribution.type == DistributionType::FIXED);
  CHECK(alpha.daily_max_distribution.count == 2);
  CHECK(alpha.group == -1);
  CHECK(alpha.rng_stream == 0);
  CHECK(alpha.participation_rng_key == 0);

  CHECK(beta.name == "beta");
  CHECK(beta.rate_source == ProposalRateSource::FrequencyGroup);
  CHECK(beta.proposal_probability == 0.0);
  CHECK(beta.min_attendees == kDefaultMinAttendees);
  CHECK(beta.priority == 2);
  CHECK(beta.group == 1);
  CHECK(beta.rng_stream == 1);
  CHECK(beta.participation_rng_key == 0);
  CHECK_FALSE(beta.visit_hop.has_value());

  CHECK(gamma.name == "gamma");
  CHECK(gamma.rate_source == ProposalRateSource::Participation);
  CHECK(gamma.priority == 3);
  CHECK(gamma.group == 0);
  CHECK(gamma.rng_stream == 2);
  CHECK(gamma.participation_rng_key == hash_name("participation:gamma"));
  REQUIRE(gamma.visit_hop.has_value());
  CHECK(gamma.visit_hop->schedule_idx == 1);
  CHECK(gamma.visit_hop->return_schedule_idx == 0);
  CHECK(gamma.visit_hop->trigger_activity_idx == 2);
  CHECK(gamma.visit_hop->trip_length == 3);

  const int delta_id = tw.world.getEncounterTypeIndex("delta");
  REQUIRE(delta_id >= 0);
  CHECK(plan.find(static_cast<uint8_t>(delta_id)) == nullptr);
  CHECK(plan.isVisitSchedule(1));
  CHECK_FALSE(plan.isVisitSchedule(0));
}

TEST_CASE("config: only a fixed count of 1 or less invites exactly one") {
  auto invites_exactly_one = [](const InviteDistribution& invites) {
    EncounterWorldOptions options;
    options.invites = invites;
    auto tw = buildEncounterWorld(options);
    return tw.config.coordinated_encounters.plan()
        .types()
        .at(0)
        .invites_exactly_one;
  };
  CHECK(invites_exactly_one({DistributionType::FIXED, 1.0, 0.5, 1}));
  CHECK(invites_exactly_one({DistributionType::FIXED, 1.0, 0.5, 0}));
  CHECK_FALSE(invites_exactly_one({DistributionType::FIXED, 1.0, 0.5, 2}));
  // The unread count is 1 here: it must not make a random type qualify.
  CHECK_FALSE(invites_exactly_one({DistributionType::POISSON, 1.0, 0.5, 1}));
  CHECK_FALSE(invites_exactly_one({DistributionType::BINOMIAL, 1.0, 0.5, 1}));
}

// ---- Startup log ----

TEST_CASE("config: the manager logs each running type once, on rank 0") {
  auto tw = mixedPlanWorld();

  SUBCASE("rank 0: one line per type in priority order, none for delta") {
    CHECK(constructionLog(tw, 0) ==
          "[CoordEnc] 'alpha' rate=proposal_probability=0.25  accept=0.5  "
          "priority=1  network='friendships'\n"
          "[CoordEnc] 'beta' rate=frequency_group('G')  accept=1  "
          "priority=2  network='friendships'\n"
          "[CoordEnc] 'gamma' rate=participation('leisure')  "
          "budget=frequency_group('B')  accept=1  priority=3  "
          "network='friendships'\n");
  }
  SUBCASE("any other rank prints nothing") {
    CHECK(constructionLog(tw, 1).empty());
  }
}
