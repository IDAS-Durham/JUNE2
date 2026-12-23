#include "doctest.h"

#include "core/config.h"
#include "core/world_state.h"
#include "utils/config_checks.h"

using namespace june;

TEST_CASE("checkConfigConsistency - activity mask width boundary") {
  Config config;
  WorldState world;

  world.activity_names.assign(128, "activity");
  CHECK_NOTHROW(checkConfigConsistency(config, world));

  world.activity_names.assign(129, "activity");
  CHECK_THROWS_AS(checkConfigConsistency(config, world), std::runtime_error);
}

TEST_CASE("checkConfigConsistency - venue-type mask width boundary") {
  Config config;
  WorldState world;

  world.venue_type_names.assign(128, "venue_type");
  CHECK_NOTHROW(checkConfigConsistency(config, world));

  world.venue_type_names.assign(129, "venue_type");
  CHECK_THROWS_AS(checkConfigConsistency(config, world), std::runtime_error);
}

namespace {

// One ordinary schedule covering the whole cycle, and a trip that returns to
// it.
Config configWithTrip() {
  Config config;
  config.schedule.day_type_cycle = {"weekday", "weekday", "holiday"};
  config.schedule.default_schedule_type = "worker";

  ScheduleType worker;
  worker.name = "worker";
  worker.slots_by_day_type["weekday"] = {TimeSlot{}};
  worker.slots_by_day_type["holiday"] = {TimeSlot{}};

  ScheduleType trip;
  trip.name = "trip";
  trip.is_temporary = true;
  trip.flat_slots = {TimeSlot{}};
  trip.return_schedule = "worker";

  config.schedule.schedule_types = {worker, trip};
  return config;
}

}  // namespace

TEST_CASE("checkConfigConsistency - every day type in the cycle has slots") {
  Config config = configWithTrip();
  CHECK_NOTHROW(checkConfigConsistency(config, WorldState{}));

  auto& worker_slots = config.schedule.schedule_types[0].slots_by_day_type;
  worker_slots["holiday"].clear();
  CHECK_THROWS_WITH_AS(checkConfigConsistency(config, WorldState{}),
                       doctest::Contains("no slots for day type \"holiday\""),
                       std::runtime_error);

  worker_slots.erase("holiday");
  CHECK_THROWS_WITH_AS(checkConfigConsistency(config, WorldState{}),
                       doctest::Contains("no slots for day type \"holiday\""),
                       std::runtime_error);
}

TEST_CASE("checkConfigConsistency - a trip returns to a lasting schedule") {
  Config config = configWithTrip();
  ScheduleType second_trip = config.schedule.schedule_types[1];
  second_trip.name = "second_trip";
  config.schedule.schedule_types.push_back(second_trip);
  CHECK_NOTHROW(checkConfigConsistency(config, WorldState{}));

  config.schedule.schedule_types[1].return_schedule = "second_trip";
  CHECK_THROWS_WITH_AS(
      checkConfigConsistency(config, WorldState{}),
      doctest::Contains("return_schedule \"second_trip\", which is temporary"),
      std::runtime_error);
}

TEST_CASE("checkConfigConsistency - the slot reference is a lasting schedule") {
  // Temporary schedule first, as a top priority would sort it, with ordinary
  // schedules of different slot counts that nothing would then compare.
  Config config = configWithTrip();
  const ScheduleType worker = config.schedule.schedule_types[0];
  const ScheduleType trip = config.schedule.schedule_types[1];
  ScheduleType longer_day = worker;
  longer_day.name = "longer_day";
  longer_day.slots_by_day_type["weekday"].resize(3);

  config.schedule.schedule_types = {trip, worker, longer_day};
  CHECK_THROWS_WITH_AS(
      checkConfigConsistency(config, WorldState{}),
      doctest::Contains("\"trip\" is temporary but has the highest priority"),
      std::runtime_error);

  config.schedule.schedule_types = {worker, trip, longer_day};
  CHECK_THROWS_WITH_AS(checkConfigConsistency(config, WorldState{}),
                       doctest::Contains("must share the same slot structure"),
                       std::runtime_error);
}

TEST_CASE("checkConfigConsistency - the default schedule is a lasting one") {
  Config config = configWithTrip();
  config.schedule.default_schedule_type = "trip";
  CHECK_THROWS_WITH_AS(
      checkConfigConsistency(config, WorldState{}),
      doctest::Contains("default_schedule_type \"trip\" is temporary"),
      std::runtime_error);
}
