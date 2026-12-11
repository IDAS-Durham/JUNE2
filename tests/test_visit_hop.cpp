// Visit hops: an invitee who goes to a coordinated encounter with a
// hop_schedule goes on that trip from the encounter, while the host stays.
#include <stdexcept>

#include "activity/activity_manager.h"
#include "core/config.h"
#include "doctest.h"
#include "simulation/encounters/eligibility.h"
#include "simulation/encounters/visit_hop.h"
#include "test_utils.h"

using namespace june;

namespace {

// Person 0 hosts at their home (venue 0); person 1 lives at venue 1.
// Schedules: 0 "own" (residence), 1 "trip" (temporary: visit, remain,
// residence), 2 "travel" (temporary, not a visit hop), 3 "settled" (not
// temporary). Encounter "visit" hops its invitees onto "trip".
struct VisitRig {
  WorldState world;
  Config config;
  static constexpr int16_t kResidence = 0;
  static constexpr int16_t kRemain = 1;
  static constexpr int16_t kVisit = 2;
  static constexpr int16_t kOwn = 0;
  static constexpr int16_t kTrip = 1;
  static constexpr int16_t kTravel = 2;
  static constexpr int16_t kSettled = 3;

  VisitRig() {
    world = TestWorldFactory::createMinimalWorld(2, 2);
    world.activity_names = {"residence", "remain_at_previous_venue", "visit",
                            "none", "dead"};
    world.venue_type_names = {"home"};
    world.venues[0].type_id = 0;
    world.venues[1].type_id = 0;
    world.network_names = {"friends"};
    world.buildIndices();
    for (int p = 0; p < 2; ++p) {
      auto& person = world.people[p];
      person.activity_meta_start =
          static_cast<uint32_t>(world.activity_meta.size());
      person.activity_meta_count = 1;
      world.activity_meta.push_back(
          {kResidence, static_cast<uint32_t>(world.activity_venues.size()), 1});
      world.activity_venues.push_back({p, 0});
      person.schedule_type_id = kOwn;
    }

    config.schedule.day_type_cycle = {"workday"};
    config.schedule.day_type_names = {"workday"};
    auto slotOf = [](const std::string& name, const std::string& activity) {
      TimeSlot slot;
      slot.name = name;
      slot.allowed_activities = {activity};
      return slot;
    };
    ScheduleType own;
    own.name = "own";
    own.slots_by_day_type["workday"].push_back(slotOf("day", "residence"));
    ScheduleType trip;
    trip.name = "trip";
    trip.is_temporary = true;
    trip.flat_slots = {slotOf("visit", "visit"),
                       slotOf("night", "remain_at_previous_venue"),
                       slotOf("morning", "residence")};
    ScheduleType travel = trip;
    travel.name = "travel";
    ScheduleType settled;
    settled.name = "settled";
    settled.slots_by_day_type["workday"].push_back(slotOf("day", "residence"));
    config.schedule.schedule_types = {own, trip, travel, settled};
    config.schedule.default_schedule_type = "own";
    world.schedule_type_names = {"own", "trip", "travel", "settled"};

    CoordinatedEncounterDef visit;
    visit.name = "visit";
    visit.network = "friends";
    visit.trigger_slots = {"visit"};
    visit.allowed_venues = {"home"};
    visit.hop_schedule = "trip";
    CoordinatedEncounterDef plain = visit;
    plain.name = "plain";
    plain.hop_schedule = "";
    config.coordinated_encounters.enabled = true;
    config.coordinated_encounters.encounters = {visit, plain};
    config.resolve(world);
  }

  uint8_t typeOf(const std::string& name) const {
    return static_cast<uint8_t>(world.getEncounterTypeIndex(name));
  }

  CoordinatedEncounter encounter(const std::string& type) const {
    CoordinatedEncounter enc{};
    enc.encounter_id = 1;
    enc.host_id = 0;
    enc.venue_id = 0;
    enc.venue_type_id = 0;
    enc.slot = 0;
    enc.encounter_type_id = typeOf(type);
    enc.participants = {0, 1};
    return enc;
  }

  encounters::EncounterLookups lookups() const {
    return encounters::buildEncounterLookups(
        world, config.coordinated_encounters.encounters);
  }

  // Both people at their own homes, doing whatever ordinary resolution gave.
  std::vector<PersonLocation> locations() const {
    std::vector<PersonLocation> locs(2);
    for (int p = 0; p < 2; ++p) {
      locs[p].person_id = p;
      locs[p].person_array_index = p;
      locs[p].venue_id = p;
      locs[p].subset_index = 0;
      locs[p].activity_index = kResidence;
    }
    return locs;
  }

  // Stamp the encounter onto both, as injection does, then start the visit.
  std::vector<PersonLocation> attend(const std::string& type) {
    auto locs = locations();
    const auto enc = encounter(type);
    for (auto& loc : locs) {
      loc.venue_id = enc.venue_id;
      loc.encounter_type_id = enc.encounter_type_id;
    }
    const auto look = lookups();
    if (const auto* hop = look.visit_hops.find(enc.encounter_type_id))
      encounters::startVisit(*hop, enc.host_id, {0, 1}, world, locs);
    return locs;
  }
};

}  // namespace

TEST_CASE("Visit hop - the invitee goes on the trip, the host stays") {
  VisitRig rig;
  auto locs = rig.attend("visit");
  const auto& invitee = rig.world.people[1].schedule_hop;
  CHECK(invitee.hopped_schedule_id == VisitRig::kTrip);
  CHECK(invitee.return_schedule_id == VisitRig::kOwn);
  // The encounter stands in for the trip's first slot
  CHECK(invitee.temp_slot_progress == 1);
  CHECK_FALSE(rig.world.people[0].schedule_hop.isActive());
  // Both are recorded doing the trigger activity, at the host's venue
  for (const auto& loc : locs) {
    CHECK(loc.activity_index == VisitRig::kVisit);
    CHECK(loc.venue_id == 0);
  }
}

TEST_CASE("Visit hop - an encounter without hop_schedule starts no trip") {
  VisitRig rig;
  auto locs = rig.attend("plain");
  CHECK_FALSE(rig.world.people[1].schedule_hop.isActive());
  // Nor is the activity restamped
  CHECK(locs[1].activity_index == VisitRig::kResidence);
}

TEST_CASE("Visit hop - an active hop is never replaced") {
  VisitRig rig;
  auto& person = rig.world.people[1];
  person.schedule_hop = ScheduleHop::begin(VisitRig::kTravel, VisitRig::kOwn);
  const ScheduleHop before = person.schedule_hop;
  auto locs = rig.attend("visit");
  CHECK(person.schedule_hop.hopped_schedule_id == before.hopped_schedule_id);
  CHECK(person.schedule_hop.temp_slot_progress == before.temp_slot_progress);
  // Still at the encounter for this one slot
  CHECK(locs[1].venue_id == 0);
  CHECK(locs[1].activity_index == VisitRig::kVisit);
}

TEST_CASE("Visit hop - someone mid-visit is not eligible for encounters") {
  VisitRig rig;
  rig.world.people[1].schedule_hop =
      ScheduleHop::begin(VisitRig::kTrip, VisitRig::kOwn);
  const auto slot = encounters::computeLocalEligibility(
      {rig.encounter("plain")}, 0, 0.0, rig.lookups(), rig.world,
      rig.locations(), nullptr);
  REQUIRE(slot.size() == 1);
  CHECK(slot[0].eligible_indices == std::vector<size_t>{0});

  SUBCASE("other hops still are") {
    rig.world.people[1].schedule_hop =
        ScheduleHop::begin(VisitRig::kTravel, VisitRig::kOwn);
    const auto again = encounters::computeLocalEligibility(
        {rig.encounter("plain")}, 0, 0.0, rig.lookups(), rig.world,
        rig.locations(), nullptr);
    REQUIRE(again.size() == 1);
    CHECK(again[0].eligible_indices == std::vector<size_t>{0, 1});
  }
}

TEST_CASE("Visit hop - stays the night, then returns to their own schedule") {
  VisitRig rig;
  ActivityManager manager(rig.world, rig.config);
  manager.assignScheduleTypes();
  manager.precomputeSchedules();
  auto locs = rig.attend("visit");
  // Night: remain_at_previous_venue keeps them at the host's home
  manager.assignActivitiesFromSchedule(0, 0, locs);
  CHECK(locs[1].activity_index == VisitRig::kRemain);
  CHECK(locs[1].venue_id == 0);
  // Morning: home, and the trip is over
  manager.assignActivitiesFromSchedule(0, 0, locs);
  CHECK(locs[1].activity_index == VisitRig::kResidence);
  CHECK(locs[1].venue_id == 1);
  const auto& person = rig.world.people[1];
  CHECK_FALSE(person.schedule_hop.isActive());
  CHECK(person.cached_schedule_type_ ==
        &rig.config.schedule.schedule_types[VisitRig::kOwn]);
}

TEST_CASE("Visit hop - a bad hop_schedule stops the load") {
  VisitRig rig;
  auto& def = rig.config.coordinated_encounters.encounters[0];
  auto resolveWith = [&](const std::string& name) {
    def.hop_schedule = name;
    rig.config.coordinated_encounters.resolve(
        rig.world, rig.config.contact_matrices, rig.config.schedule);
  };
  CHECK_NOTHROW(resolveWith("trip"));
  CHECK_THROWS_WITH_AS(resolveWith("nowhere"),
                       doctest::Contains("hop_schedule 'nowhere'"),
                       std::runtime_error);
  CHECK_THROWS_WITH_AS(resolveWith("settled"),
                       doctest::Contains("not a temporary schedule"),
                       std::runtime_error);
  rig.config.schedule.schedule_types[VisitRig::kTravel].flat_slots.clear();
  CHECK_THROWS_WITH_AS(resolveWith("travel"),
                       doctest::Contains("no flat_slots"), std::runtime_error);
}
