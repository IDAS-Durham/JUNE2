#include <stdexcept>
#include <string>

#include "activity/activity_manager.h"
#include "core/config.h"
#include "doctest.h"
#include "epidemiology/policy.h"
#include "policy_test_helpers.h"
#include "test_utils.h"

using namespace june;

TEST_CASE("ActivityManager - Bug Fixes for Schedule Caching") {
  // 1. Setup minimal world
  WorldState world = TestWorldFactory::createMinimalWorld(1, 1);

  // Add schedule type names to registry
  world.schedule_type_names = {"default_schedule", "worker_schedule"};

  // Setup person with existing schedule_type_id (simulating HDF5 load)
  world.people[0].schedule_type_id = 1;  // "worker_schedule"
  world.people[0].cached_schedule_type_ =
      nullptr;  // Loaded state may have an id without a cached pointer.

  // Setup config
  Config config;
  config.schedule.day_type_cycle = {"workday"};
  config.schedule.day_type_names = {"workday"};

  ScheduleType worker_sched;
  worker_sched.name = "worker_schedule";
  TimeSlot slot1;
  slot1.name = "morning";
  slot1.allowed_activities = {"work"};
  worker_sched.slots_by_day_type["workday"].push_back(slot1);

  config.schedule.schedule_types.push_back(worker_sched);
  config.schedule.default_schedule_type = "worker_schedule";
  config.performance.stochastic_activities = {
      "work"};  // Exercise the stochastic-activity path.

  // Check that we have valid registry string for the activity
  world.activity_names = {
      "residence", "work", "none",
      "dead"};  // Needed for ActivityManager to find indices
  // Resolve config caches (required: selectActivity now uses pre-resolved
  // indices)
  config.resolve(world);

  ActivityManager manager(world, config);

  SUBCASE("assignScheduleTypes correctly restores cached pointer") {
    manager.assignScheduleTypes();

    // Loading a schedule id must restore the cached schedule pointer.
    REQUIRE(world.people[0].cached_schedule_type_ != nullptr);
    CHECK(world.people[0].cached_schedule_type_->name == "worker_schedule");
  }

  SUBCASE("assignActivitiesFromSchedule avoids null pointer crash") {
    // First ensure the schedule type pointer is restored
    manager.assignScheduleTypes();

    // Indicate we want to use the first slot (day_type 0 = workday)
    world.num_day_types = 1;
    world.precomputed_schedules.resize(1);
    world.precomputed_schedules[0].push_back(
        ScheduleEntry(1, -1, -1, false));  // stochastic entry
    world.schedule_starts.assign(world.people.size() * 1, 0);
    world.schedule_counts.assign(world.people.size() * 1, 0);
    world.schedule_starts[0] = 0;  // person 0, day_type 0
    world.schedule_counts[0] = 1;
    world.people[0].schedule_computed = true;  // Act as if computed

    std::vector<PersonLocation> locations;
    locations.resize(world.people.size());

    // The null-safe schedule path must populate the location.
    manager.assignActivitiesFromSchedule(0, 0, locations);

    REQUIRE(locations.size() == 1);
    CHECK(locations[0].person_id == world.people[0].id);
  }
}

TEST_CASE("ActivityManager - Locations Initialization") {
  WorldState world = TestWorldFactory::createMinimalWorld(2, 2);
  world.activity_names = {"residence", "work", "none", "dead"};

  // Setup venues
  world.venues[0].type_id = 0;  // office
  world.venues[1].type_id = 1;  // home
  world.venue_type_names = {"office", "home"};

  // Assign residence to person 0
  world.venues[1].geo_unit_id = 0;

  world.buildIndices();  // rebuilding because we modified venues

  // Manually assign residence activity (index 1 in activity_names usually, but
  // TestWorldFactory doesn't set it up specifically, let's just use the index
  // we gave it: 0=residence) Actually, residence is index 0 in the list above
  world.people[0].activity_meta_start =
      static_cast<uint32_t>(world.activity_meta.size());
  world.people[0].activity_meta_count = 1;
  world.activity_meta.push_back(
      {0, static_cast<uint32_t>(world.activity_venues.size()),
       1});                                 // residence, venue count 1
  world.activity_venues.push_back({1, 0});  // venue 1, subset 0

  // Person 1 has no residence
  world.people[1].activity_meta_start = 0;
  world.people[1].activity_meta_count = 0;

  Config config;
  config.resolve(world);
  ActivityManager manager(world, config);

  SUBCASE("initializeLocations assigns residence or none") {
    std::vector<PersonLocation> locations;
    manager.initializeLocations(locations);

    REQUIRE(locations.size() == 2);

    // Person 0 should be at residence (venue 1)
    CHECK(locations[0].person_id == 0);
    CHECK(locations[0].venue_id == 1);
    CHECK(locations[0].activity_index == 0);  // "residence"

    // Person 1 has no residence, should be "none" (index 2)
    CHECK(locations[1].person_id == 1);
    CHECK(locations[1].venue_id == -1);
    CHECK(locations[1].activity_index == 2);  // "none"
  }

  SUBCASE("initializeLocations handles dead people") {
    world.people[0].is_dead = true;
    std::vector<PersonLocation> locations;
    manager.initializeLocations(locations);

    REQUIRE(locations.size() == 2);

    // Person 0 is dead, should be assigned "dead" activity (index 3) and -1
    // venue
    CHECK(locations[0].person_id == 0);
    CHECK(locations[0].venue_id == -1);
    CHECK(locations[0].activity_index == 3);  // "dead"
  }
}

TEST_CASE("ActivityManager - Precompute Schedules") {
  WorldState world = TestWorldFactory::createMinimalWorld(1, 2);
  world.activity_names = {"residence", "work", "leisure", "none", "dead"};

  // Setup venues for work (type 0) and leisure (type 2)
  world.venue_type_names = {"office", "home", "pub"};
  world.venues[0].type_id = 0;  // office
  world.venues[1].type_id = 2;  // pub
  world.buildIndices();

  // Assign work venue to person 0
  world.people[0].activity_meta_start =
      static_cast<uint32_t>(world.activity_meta.size());
  world.people[0].activity_meta_count = 2;
  world.activity_meta.push_back(
      {1, static_cast<uint32_t>(world.activity_venues.size()), 1});  // work
  world.activity_venues.push_back({0, 0});                           // venue 0
  world.activity_meta.push_back(
      {2, static_cast<uint32_t>(world.activity_venues.size()), 1});  // leisure
  world.activity_venues.push_back({1, 0});                           // venue 1

  // Provide an activity preference config so selectVenue doesn't crash on empty
  // weights (We mock out the weights for the venue types)

  Config config;
  config.performance.stochastic_activities = {
      "leisure"};                             // Leisure is stochastic
  config.performance.hybrid_activities = {};  // No hybrid
  config.schedule.day_type_cycle = {"workday"};
  config.schedule.day_type_names = {"workday"};

  ScheduleType sched;
  sched.name = "mixed_schedule";

  // Slot 0: deterministic (work) -> venue should be precomputed
  TimeSlot slot0;
  slot0.name = "morning";
  slot0.allowed_activities = {"work"};
  sched.slots_by_day_type["workday"].push_back(slot0);

  // Slot 1: stochastic (leisure) -> venue should be -1
  TimeSlot slot1;
  slot1.name = "evening";
  slot1.allowed_activities = {"leisure"};
  sched.slots_by_day_type["workday"].push_back(slot1);

  config.schedule.schedule_types.push_back(sched);
  config.schedule.default_schedule_type = "mixed_schedule";

  // Assign schedule via direct ID matching default
  world.schedule_type_names = {"mixed_schedule"};
  world.people[0].schedule_type_id = 0;

  // Resolve config caches (required: selectActivity now uses pre-resolved
  // indices)
  config.resolve(world);

  ActivityManager manager(world, config);
  manager
      .assignScheduleTypes();  // Ensure cached pointers are set map correctly

  SUBCASE("Deterministic vs Stochastic precomputation") {
    manager.precomputeSchedules();

    REQUIRE(world.people[0].schedule_computed == true);
    // Person 0, day_type 0 (workday): should have 2 schedule entries
    REQUIRE(world.schedule_counts[0 * world.num_day_types + 0] == 2);
    REQUIRE(world.precomputed_schedules[0].size() == 2);

    // Slot 0: Work (Deterministic). Venue 0 should be saved
    uint32_t start = world.schedule_starts[0 * world.num_day_types + 0];
    const auto& entry0 = world.precomputed_schedules[0][start + 0];
    CHECK(entry0.activity_index == 1);  // "work"
    CHECK(entry0.venue_id == 0);        // precomputed!
    CHECK(entry0.is_deterministic == true);

    // Slot 1: Leisure (Stochastic). Venue should be -1
    const auto& entry1 = world.precomputed_schedules[0][start + 1];
    CHECK(entry1.activity_index == 2);  // "leisure"
    CHECK(entry1.venue_id == -1);       // stochastic, venue selected at runtime
    CHECK(entry1.is_deterministic == false);
  }
}

TEST_CASE("ActivityManager - a living person without a schedule is refused") {
  WorldState world = TestWorldFactory::createMinimalWorld(3, 1);
  world.activity_names = {"residence", "none", "dead"};
  world.schedule_type_names = {"missing_schedule"};
  for (Person& person : world.people) person.schedule_type_id = 0;

  // The only schedule is temporary, so the criteria fallback gives nobody one.
  Config config;
  config.schedule.day_type_cycle = {"workday"};
  config.schedule.day_type_names = {"workday"};
  ScheduleType trip;
  trip.name = "day_trip";
  trip.is_temporary = true;
  config.schedule.schedule_types.push_back(trip);

  ActivityManager manager(world, config);
  manager.assignScheduleTypes();
  world.people[0].is_dead = true;

  SUBCASE("names the first living person, their schedule and the count") {
    std::string message;
    try {
      manager.precomputeSchedules();
    } catch (const std::runtime_error& error) {
      message = error.what();
    }
    CAPTURE(message);
    CHECK(message.find("person " + std::to_string(world.people[1].id) + " ") !=
          std::string::npos);
    CHECK(message.find("'missing_schedule'") != std::string::npos);
    CHECK(message.find("on this rank: 2") != std::string::npos);
  }

  SUBCASE("a person the world gave no schedule name") {
    world.people[1].schedule_type_id = 0xFFFF;
    CHECK_THROWS_WITH_AS(manager.precomputeSchedules(),
                         doctest::Contains("schedule in the world: none"),
                         std::runtime_error);
  }

  SUBCASE("the dead need no schedule") {
    for (Person& person : world.people) person.is_dead = true;
    CHECK_NOTHROW(manager.precomputeSchedules());
  }
}

TEST_CASE("ActivityManager - PolicyManager Override") {
  WorldState world = TestWorldFactory::createMinimalWorld(1, 2);
  world.activity_names = {"residence", "work", "none", "dead"};
  world.venue_type_names = {"home", "office"};
  world.venues[0].type_id = 0;  // home
  world.venues[1].type_id = 1;  // office
  world.buildIndices();

  // Person 0 has residence (venue 0) and work (venue 1)
  world.people[0].activity_meta_start =
      static_cast<uint32_t>(world.activity_meta.size());
  world.people[0].activity_meta_count = 2;
  world.activity_meta.push_back(
      {0, static_cast<uint32_t>(world.activity_venues.size()),
       1});  // residence
  world.activity_venues.push_back({0, 0});
  world.activity_meta.push_back(
      {1, static_cast<uint32_t>(world.activity_venues.size()), 1});  // work
  world.activity_venues.push_back({1, 0});

  Config config;
  ActivityManager manager(world, config);
  PolicyManager pm(world);

  TemporalPolicy lockdown;
  lockdown.name = "Lockdown";
  lockdown.window.start_time = 0.0;
  lockdown.window.end_time = 10.0;
  lockdown.action.override_activities.insert("work");
  lockdown.action.replacement_activity = "residence";
  lockdown.action.compliance_rate = 1.0;

  // Resolve string names to indices
  lockdown.resolve(world);
  pm.addTemporalPolicy(lockdown);

  // Give person applicable mask
  policy_test::importApplicable(pm, world.people[0], PolicyMask{}, 1);

  manager.setPolicyManager(&pm);
  manager.setCurrentTime(5.0);  // Lockdown is active

  SUBCASE("assignActivities respects PolicyManager lockdown override") {
    // We will directly call assignActivities on a slot that allows "work"
    TimeSlot work_slot;
    work_slot.name = "morning_work";
    work_slot.allowed_activities = {"work"};

    // Set up the schedule type for the fallback lookup
    config.schedule.day_type_cycle = {"workday"};
    config.schedule.day_type_names = {"workday"};
    ScheduleType worker_sched;
    worker_sched.name = "worker";
    worker_sched.slots_by_day_type["workday"].push_back(work_slot);
    config.schedule.schedule_types.push_back(worker_sched);
    config.schedule.default_schedule_type = "worker";

    // Resolve config caches (required: selectActivity now uses pre-resolved
    // indices)
    config.resolve(world);

    world.people[0].cached_schedule_type_ = &config.schedule.schedule_types[0];

    std::vector<PersonLocation> locations;
    locations.resize(world.people.size());

    manager.assignActivities(work_slot, 0, locations);

    REQUIRE(locations.size() == 1);
    CHECK(locations[0].person_id == world.people[0].id);

    // Instead of work (venue 1), they should be at residence (venue 0) due to
    // lockdown
    CHECK(locations[0].activity_index == 0);  // "residence"
    CHECK(locations[0].venue_id == 0);
  }
}

namespace {
// Everyone shares one residence venue (0) and one venue (1) for the second
// activity. The slot offers [second, residence] at the given rate.
struct ParticipationRig {
  WorldState world;
  Config config;
  std::unique_ptr<ActivityManager> manager;

  ParticipationRig(int people, const std::string& second, double rate,
                   bool second_is_hybrid) {
    world = TestWorldFactory::createMinimalWorld(people, 2);
    world.activity_names = {"residence", second, "none", "dead"};
    world.venue_type_names = {"home", "other"};
    world.venues[0].type_id = 0;
    world.venues[1].type_id = 1;
    world.buildIndices();
    for (auto& p : world.people) {
      p.activity_meta_start = static_cast<uint32_t>(world.activity_meta.size());
      p.activity_meta_count = 2;
      world.activity_meta.push_back(
          {0, static_cast<uint32_t>(world.activity_venues.size()), 1});
      world.activity_venues.push_back({0, 0});
      world.activity_meta.push_back(
          {1, static_cast<uint32_t>(world.activity_venues.size()), 1});
      world.activity_venues.push_back({1, 0});
    }
    config.performance.deterministic_activities = {"residence"};
    if (second_is_hybrid) {
      config.performance.hybrid_activities = {second};
    } else {
      config.performance.stochastic_activities = {second};
    }
    config.schedule.day_type_cycle = {"workday"};
    config.schedule.day_type_names = {"workday"};
    ScheduleType s;
    s.name = "s";
    TimeSlot slot;
    slot.name = "slot";
    slot.allowed_activities = {second, "residence"};
    s.slots_by_day_type["workday"].push_back(slot);
    s.participation_by_day_type["workday"][second] = rate;
    s.participation_by_day_type["workday"]["residence"] = 1.0;
    config.schedule.schedule_types.push_back(s);
    config.schedule.default_schedule_type = "s";
    world.schedule_type_names = {"s"};
    config.resolve(world);
    manager = std::make_unique<ActivityManager>(world, config);
    manager->assignScheduleTypes();
    manager->precomputeSchedules();
  }

  // Per-day fraction at the second activity, and per-person day counts.
  std::vector<int> run(int days, std::vector<VenueId>* venues = nullptr) {
    std::vector<int> days_at(world.people.size(), 0);
    for (int d = 0; d < days; ++d) {
      manager->setCurrentDay(d);
      manager->setCurrentTime(d);
      std::vector<PersonLocation> loc(world.people.size());
      manager->assignActivitiesFromSchedule(0, 0, loc);
      for (size_t i = 0; i < loc.size(); ++i) {
        if (loc[i].activity_index == 1) {
          ++days_at[i];
          if (venues) venues->push_back(loc[i].venue_id);
        }
      }
    }
    return days_at;
  }
};
}  // namespace

TEST_CASE("ActivityManager - participation below one is applied once") {
  const int people = 20000;
  const int days = 10;
  const double rate = 0.4;
  // 5 binomial sd on the mean daily fraction
  const double tol = 5.0 * std::sqrt(rate * (1 - rate) / (people * days));

  SUBCASE("stochastic activity next to a deterministic residence") {
    ParticipationRig rig(people, "leisure", rate, false);
    auto days_at = rig.run(days);
    long total = 0;
    int ever = 0;
    for (int n : days_at) {
      total += n;
      ever += (n > 0);
    }
    CHECK(std::abs(double(total) / (double(people) * days) - rate) < tol);
    // A missed roll on one day must not pin the person to residence: nearly
    // everyone attends on at least one of ten days (1 - 0.6^10 = 0.994).
    CHECK(double(ever) / people > 0.98);
  }

  SUBCASE("hybrid activity next to a deterministic residence") {
    ParticipationRig rig(people, "primary_activity", rate, true);
    std::vector<VenueId> venues;
    auto days_at = rig.run(days, &venues);
    long total = 0;
    int ever = 0;
    for (int n : days_at) {
      total += n;
      ever += (n > 0);
    }
    CHECK(std::abs(double(total) / (double(people) * days) - rate) < tol);
    CHECK(double(ever) / people > 0.98);
    // The cached venue is kept whenever the person attends.
    for (VenueId v : venues) CHECK(v == 1);
  }
}

namespace {
// One person with a residence (venue 0). Venues 1 and 2 are elsewhere, with no
// activity pointing at them: only a carried-over location can put the person
// there. Schedule 0 is the person's own; its one slot offers
// remain_at_previous_venue. Schedule 1 is a temporary trip of [task, remain];
// schedule 2 a permanent schedule offering only remain.
struct RemainRig {
  WorldState world;
  Config config;
  std::unique_ptr<ActivityManager> manager;
  static constexpr int16_t kResidence = 0;
  static constexpr int16_t kRemain = 1;
  static constexpr int16_t kTask = 2;

  RemainRig() {
    world = TestWorldFactory::createMinimalWorld(1, 4);
    world.activity_names = {"residence", "remain_at_previous_venue", "task",
                            "none", "dead"};
    world.venue_type_names = {"home", "pub", "workshop"};
    world.venues[0].type_id = 0;
    world.venues[1].type_id = 1;
    world.venues[2].type_id = 1;
    world.venues[3].type_id = 2;
    world.buildIndices();
    auto& person = world.people[0];
    person.activity_meta_start =
        static_cast<uint32_t>(world.activity_meta.size());
    person.activity_meta_count = 2;
    world.activity_meta.push_back(
        {kResidence, static_cast<uint32_t>(world.activity_venues.size()), 1});
    world.activity_venues.push_back({0, 0});
    world.activity_meta.push_back(
        {kTask, static_cast<uint32_t>(world.activity_venues.size()), 1});
    world.activity_venues.push_back({3, 0});

    // Listed deterministic on purpose: it must still be resolved at runtime.
    config.performance.deterministic_activities = {
        "residence", "remain_at_previous_venue", "task"};
    config.schedule.day_type_cycle = {"workday"};
    config.schedule.day_type_names = {"workday"};

    TimeSlot remain_slot;
    remain_slot.name = "stay";
    remain_slot.allowed_activities = {"remain_at_previous_venue"};
    TimeSlot task_slot;
    task_slot.name = "work";
    task_slot.allowed_activities = {"task"};

    ScheduleType own;
    own.name = "own";
    own.slots_by_day_type["workday"].push_back(remain_slot);
    own.participation_by_day_type["workday"]["remain_at_previous_venue"] = 1.0;

    ScheduleType trip;
    trip.name = "trip";
    trip.is_temporary = true;
    trip.flat_slots = {task_slot, remain_slot};

    ScheduleType settled;
    settled.name = "settled";
    settled.slots_by_day_type["workday"].push_back(remain_slot);

    config.schedule.schedule_types = {own, trip, settled};
    config.schedule.default_schedule_type = "own";
    world.schedule_type_names = {"own", "trip", "settled"};
    person.schedule_type_id = 0;
    config.resolve(world);
    manager = std::make_unique<ActivityManager>(world, config);
    manager->assignScheduleTypes();
  }

  const TimeSlot& ownSlot() const {
    return config.schedule.schedule_types[0].slots_by_day_type.at("workday")[0];
  }

  // Last timestep's location, as the simulator leaves it before a slot runs.
  std::vector<PersonLocation> previousAt(VenueId venue, SubsetIndex subset) {
    std::vector<PersonLocation> locations(1);
    locations[0].person_id = world.people[0].id;
    locations[0].person_array_index = 0;
    locations[0].venue_id = venue;
    locations[0].subset_index = subset;
    return locations;
  }
};
}  // namespace

TEST_CASE("ActivityManager - remain_at_previous_venue") {
  RemainRig rig;

  SUBCASE("keeps the previous venue and subset") {
    auto locations = rig.previousAt(1, 4);
    rig.manager->assignActivities(rig.ownSlot(), 0, locations);
    CHECK(locations[0].activity_index == RemainRig::kRemain);
    CHECK(locations[0].venue_id == 1);
    CHECK(locations[0].subset_index == 4);
  }

  SUBCASE("first slot stays at the initialised residence") {
    std::vector<PersonLocation> locations;
    rig.manager->initializeLocations(locations);
    rig.manager->assignActivities(rig.ownSlot(), 0, locations);
    CHECK(locations[0].venue_id == 0);
    CHECK(locations[0].subset_index == 0);
  }

  SUBCASE("no previous venue falls back to residence") {
    auto locations = rig.previousAt(-1, -1);
    rig.manager->assignActivities(rig.ownSlot(), 0, locations);
    CHECK(locations[0].activity_index == RemainRig::kRemain);
    CHECK(locations[0].venue_id == 0);
    CHECK(locations[0].subset_index == 0);
  }

  SUBCASE("a virtual previous venue falls back to residence") {
    auto locations = rig.previousAt(makeVirtualVenueId(7), 0);
    rig.manager->assignActivities(rig.ownSlot(), 0, locations);
    CHECK(locations[0].venue_id == 0);
    CHECK(locations[0].subset_index == 0);
  }

  SUBCASE("precomputed schedule resolves it at runtime, every day") {
    rig.manager->precomputeSchedules();
    const auto& entry =
        rig.world.precomputed_schedules[0][rig.world.schedule_starts[0]];
    CHECK_FALSE(entry.is_deterministic);
    CHECK(entry.venue_id == -1);

    auto locations = rig.previousAt(1, 2);
    rig.manager->assignActivitiesFromSchedule(0, 0, locations);
    CHECK(locations[0].venue_id == 1);
    CHECK(locations[0].subset_index == 2);

    locations = rig.previousAt(2, 3);
    rig.manager->assignActivitiesFromSchedule(0, 0, locations);
    CHECK(locations[0].venue_id == 2);
    CHECK(locations[0].subset_index == 3);
  }

  SUBCASE("temporary hop: stays where the previous hop slot put them") {
    rig.manager->precomputeSchedules();
    auto& person = rig.world.people[0];
    person.schedule_hop = ScheduleHop::begin(1, 0);
    auto locations = rig.previousAt(-1, -1);
    rig.manager->assignActivitiesFromSchedule(0, 0, locations);
    CHECK(locations[0].activity_index == RemainRig::kTask);
    CHECK(locations[0].venue_id == 3);
    rig.manager->assignActivitiesFromSchedule(0, 0, locations);
    CHECK(locations[0].activity_index == RemainRig::kRemain);
    CHECK(locations[0].venue_id == 3);
  }

  SUBCASE("permanent hop: keeps the previous venue") {
    rig.world.people[0].schedule_hop.setPermanent(2);
    auto locations = rig.previousAt(2, 1);
    rig.manager->assignActivities(rig.ownSlot(), 0, locations);
    CHECK(locations[0].venue_id == 2);
    CHECK(locations[0].subset_index == 1);
  }
}
