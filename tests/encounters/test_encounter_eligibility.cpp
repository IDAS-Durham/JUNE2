// Encounter eligibility: which finalised participants a policy keeps away from
// the meeting, and whether the meeting still reaches min_attendees.

#include <memory>
#include <set>
#include <vector>

#include "doctest.h"
#include "encounters/encounter_fixtures.h"
#include "simulation/encounters/eligibility.h"
#include "simulation/encounters/encounter_exchange.h"
#include "policy_test_helpers.h"
#include "transmission_fixtures.h"

using namespace june;
using namespace june::encounter_fixtures;

namespace {

// Policies run over [0, 10); every slot here is evaluated inside that.
constexpr double kPolicyStart = 0.0;
constexpr double kPolicyEnd = 10.0;
constexpr double kDuringPolicy = 5.0;

// Hosted by the first participant, in slot 0, of encounter type 0.
CoordinatedEncounter meeting(VenueId venue_id, int venue_type_id,
                             const std::vector<PersonId>& participants) {
  CoordinatedEncounter encounter;
  encounter.host_id = participants.front();
  encounter.venue_id = venue_id;
  encounter.venue_type_id = static_cast<uint8_t>(venue_type_id);
  encounter.slot = 0;
  encounter.encounter_type_id = 0;
  encounter.participants = participants;
  return encounter;
}

// The virtual pair of virtualOptions(), on its host's virtual venue.
CoordinatedEncounter virtualPair() {
  return meeting(makeVirtualVenueId(0), kUnknownVenueTypeId, {0, 1});
}

// Temporal policy 0 applies to exactly these people.
void underTemporalPolicy(PolicyManager& pm, EncounterTestWorld& tw,
                         const std::set<PersonId>& people) {
  for (Person& person : tw.world.people)
    policy_test::importApplicable(pm, person, PolicyMask{},
                                  people.count(person.id) ? 1 : 0);
}

struct SlotOutcome {
  std::set<PersonId> injected;
  std::vector<PersonLocation> locations;  // everyone starts at home, venue 0
};

SlotOutcome runSlot(EncounterTestWorld& tw, PolicyManager& pm,
                    const CoordinatedEncounter& encounter) {
  SlotOutcome outcome;
  outcome.locations = initLocations(tw.world);
  outcome.injected =
      simulateEncounterInjection({encounter}, 0, outcome.locations, tw.world,
                                 tw.config, &pm, kDuringPolicy);
  return outcome;
}

// A hand-built plan whose one type owns encounter_type_id: the world's
// registry has never heard of it. min_attendees 2.
EncounterPlan planOwningTypeId(uint8_t encounter_type_id,
                               int16_t trigger_activity_idx) {
  EncounterType type;
  type.name = "hand_built";
  type.min_attendees = 2;
  type.type_id = encounter_type_id;
  type.trigger_activity_indices = {trigger_activity_idx};
  return EncounterPlan({type}, {});
}

}  // namespace

TEST_CASE("eligibility: a sick participant under symptom isolation cancels "
          "the pair") {
  PersonId sick_person_id = 0;
  SUBCASE("sick invitee") { sick_person_id = 1; }
  SUBCASE("sick host") { sick_person_id = 0; }

  auto tw = buildEncounterWorld(virtualOptions());
  Disease disease = makeAlwaysSickDisease();
  PolicyManager pm(tw.world);
  addSymptomIsolationPolicy(pm, tw.world, disease, "sick", "leisure");

  Person& sick_person = tw.world.people[sick_person_id];
  sick_person.infection = std::make_unique<Infection>(
      &disease, 0.0, &sick_person, 42, kNoTransmissionContext, nullptr,
      "household", 0);
  policy_test::importApplicable(pm, sick_person, 1, PolicyMask{});

  // Below min_attendees 2, so the healthy partner stays home too.
  const auto outcome = runSlot(tw, pm, virtualPair());
  CHECK(outcome.injected.empty());
  CHECK(outcome.locations[0].venue_id == 0);
  CHECK(outcome.locations[1].venue_id == 0);
}

TEST_CASE("eligibility: lockdown") {
  SUBCASE("blocks every participant") {
    auto tw = buildEncounterWorld(virtualOptions());
    PolicyManager pm(tw.world);
    addLockdownPolicy(pm, tw.world, kPolicyStart, kPolicyEnd, 1.0);
    underTemporalPolicy(pm, tw, {0, 1});

    const auto outcome = runSlot(tw, pm, virtualPair());
    CHECK(outcome.injected.empty());
    CHECK(outcome.locations[0].venue_id == 0);
    CHECK(outcome.locations[1].venue_id == 0);
  }

  SUBCASE("an exemption for the trigger activity lets everyone through") {
    auto tw = buildEncounterWorld(virtualOptions());
    ActivityExemption leisure_exemption;  // no criteria: applies to everyone
    leisure_exemption.activity_name = "leisure";
    leisure_exemption.activity_index =
        static_cast<int16_t>(tw.world.getActivityIndex("leisure"));
    PolicyManager pm(tw.world);
    addLockdownPolicy(pm, tw.world, kPolicyStart, kPolicyEnd, 1.0,
                      {leisure_exemption});
    underTemporalPolicy(pm, tw, {0, 1});

    const auto encounter = virtualPair();
    const auto outcome = runSlot(tw, pm, encounter);
    CHECK(outcome.injected == std::set<PersonId>{0, 1});
    CHECK(outcome.locations[0].venue_id == encounter.venue_id);
    CHECK(outcome.locations[1].venue_id == encounter.venue_id);
  }

  SUBCASE("compliance 0 blocks nobody") {
    auto tw = buildEncounterWorld(virtualOptions());
    PolicyManager pm(tw.world);
    addLockdownPolicy(pm, tw.world, kPolicyStart, kPolicyEnd, 0.0);
    underTemporalPolicy(pm, tw, {0, 1});

    CHECK(runSlot(tw, pm, virtualPair()).injected ==
          std::set<PersonId>{0, 1});
  }

  SUBCASE("one locked-down partner cancels the pair") {
    auto tw = buildEncounterWorld(virtualOptions());
    PolicyManager pm(tw.world);
    addLockdownPolicy(pm, tw.world, kPolicyStart, kPolicyEnd, 1.0);
    underTemporalPolicy(pm, tw, {0});

    // The free partner is not stranded alone at the virtual venue.
    const auto outcome = runSlot(tw, pm, virtualPair());
    CHECK(outcome.injected.empty());
    CHECK(outcome.locations[0].venue_id == 0);
    CHECK(outcome.locations[1].venue_id == 0);
  }

  SUBCASE("a meeting of 3 with one blocked goes ahead as 2") {
    EncounterWorldOptions options;
    options.people = 3;
    options.invites = InviteDistribution{DistributionType::FIXED, 1.0, 0.5, 2};
    auto tw = buildEncounterWorld(options);
    PolicyManager pm(tw.world);
    addLockdownPolicy(pm, tw.world, kPolicyStart, kPolicyEnd, 1.0);
    underTemporalPolicy(pm, tw, {2});

    const auto outcome = runSlot(
        tw, pm,
        meeting(kFirstEncounterVenueId, kEncounterVenueTypeId, {0, 1, 2}));
    CHECK(outcome.injected == std::set<PersonId>{0, 1});
    CHECK(outcome.locations[0].venue_id == kFirstEncounterVenueId);
    CHECK(outcome.locations[1].venue_id == kFirstEncounterVenueId);
    CHECK(outcome.locations[2].venue_id == 0);
  }

  SUBCASE("min_attendees 1 lets the free partner go alone") {
    auto tw = buildEncounterWorld(virtualOptions());
    tw.config.coordinated_encounters.encounters[0].min_attendees = 1;
    resolveEncounters(tw);
    PolicyManager pm(tw.world);
    addLockdownPolicy(pm, tw.world, kPolicyStart, kPolicyEnd, 1.0);
    underTemporalPolicy(pm, tw, {0});

    const auto encounter = virtualPair();
    const auto outcome = runSlot(tw, pm, encounter);
    CHECK(outcome.injected == std::set<PersonId>{1});
    CHECK(outcome.locations[0].venue_id == 0);
    CHECK(outcome.locations[1].venue_id == encounter.venue_id);
  }
}

// The gate is asked about the venue the encounter would put the person in,
// not the one they are scheduled to: everyone starts at home.
TEST_CASE("eligibility: venue-gated policy") {
  const int home_venue_type_id = 0;

  SUBCASE("a meeting at a gated pub is cancelled") {
    auto tw = buildEncounterWorld(EncounterWorldOptions{});
    PolicyManager pm(tw.world);
    auto disease = addVenueGatedPolicy(pm, tw.world, {"leisure"}, {"pub"},
                                       kPolicyStart, kPolicyEnd);
    policy_test::applyTemporalPolicyZero(pm, tw.world);

    const auto outcome = runSlot(
        tw, pm, meeting(kFirstEncounterVenueId, kEncounterVenueTypeId, {0, 1}));
    CHECK(outcome.injected.empty());
    CHECK(outcome.locations[0].venue_id == 0);
    CHECK(outcome.locations[1].venue_id == 0);
    CHECK(outcome.locations[0].encounter_type_id == 255);
    CHECK(outcome.locations[1].encounter_type_id == 255);
  }

  SUBCASE("the same policy lets a meeting at home go ahead") {
    auto tw = buildEncounterWorld(EncounterWorldOptions{});
    PolicyManager pm(tw.world);
    auto disease = addVenueGatedPolicy(pm, tw.world, {"leisure"}, {"pub"},
                                       kPolicyStart, kPolicyEnd);
    policy_test::applyTemporalPolicyZero(pm, tw.world);

    const auto outcome =
        runSlot(tw, pm, meeting(0, home_venue_type_id, {0, 1}));
    CHECK(outcome.injected == std::set<PersonId>{0, 1});
    CHECK(outcome.locations[0].encounter_type_id == 0);
    CHECK(outcome.locations[1].encounter_type_id == 0);
  }

  SUBCASE("a policy with no venue types blocks on the activity alone") {
    auto tw = buildEncounterWorld(EncounterWorldOptions{});
    PolicyManager pm(tw.world);
    auto disease = addVenueGatedPolicy(pm, tw.world, {"leisure"}, {},
                                       kPolicyStart, kPolicyEnd);
    policy_test::applyTemporalPolicyZero(pm, tw.world);

    CHECK(runSlot(tw, pm, meeting(0, home_venue_type_id, {0, 1}))
              .injected.empty());
  }

  SUBCASE("a virtual meeting is at no venue, so is never gated") {
    // Given the gated type on purpose: its venue type must not be read.
    auto tw = buildEncounterWorld(virtualOptions());

    PolicyManager pm(tw.world);
    auto disease = addVenueGatedPolicy(pm, tw.world, {"leisure"}, {"pub"},
                                       kPolicyStart, kPolicyEnd);
    policy_test::applyTemporalPolicyZero(pm, tw.world);

    CHECK(runSlot(tw, pm,
                  meeting(makeVirtualVenueId(0),
                          tw.world.getVenueTypeIndex("pub"), {0, 1}))
              .injected == std::set<PersonId>{0, 1});
  }

  SUBCASE("a meeting at a venue this rank cannot type gates on its carried "
          "type") {
    auto tw = buildEncounterWorld(EncounterWorldOptions{});
    PolicyManager pm(tw.world);
    auto disease = addVenueGatedPolicy(pm, tw.world, {"leisure"}, {"pub"},
                                       kPolicyStart, kPolicyEnd);
    policy_test::applyTemporalPolicyZero(pm, tw.world);

    const VenueId remote_venue_id = 999;
    CHECK(runSlot(tw, pm,
                  meeting(remote_venue_id, tw.world.getVenueTypeIndex("pub"),
                          {0, 1}))
              .injected.empty());
  }
}

TEST_CASE("eligibility: answers the policy question and pins nobody") {
  // Pinning a freeze is ActivityManager's job: eligibility sees the
  // encounter's venue, not where the person is, and may yet be cancelled.
  auto tw = buildEncounterWorld(EncounterWorldOptions{});
  Disease disease = makeAlwaysSickDisease();

  PolicyManager pm(tw.world);
  SymptomPolicy freeze_when_sick;
  freeze_when_sick.name = "freeze_traveller_when_sick";
  freeze_when_sick.trigger_symptoms = {"sick"};
  freeze_when_sick.action.override_activities = {"leisure"};
  freeze_when_sick.action.replacement_activity = "residence";
  freeze_when_sick.action.compliance_rate = 1.0;
  // Set before adding: resolve() only fills this in from a named schedule.
  freeze_when_sick.action.replacement_schedule_idx = 0;
  pm.addSymptomPolicy(freeze_when_sick);
  pm.resolveAll(disease);

  Person& traveller = tw.world.people[1];
  traveller.infection = std::make_unique<Infection>(&disease, 0.0, &traveller,
                                                    42, kNoTransmissionContext,
                                                    nullptr, "household", 0);
  policy_test::importApplicable(pm, traveller, 1, PolicyMask{});
  constexpr int16_t kHoppedSchedule = 3;
  constexpr int16_t kReturnSchedule = 1;
  traveller.schedule_hop = ScheduleHop::begin(kHoppedSchedule, kReturnSchedule);

  const auto outcome =
      runSlot(tw, pm,
              meeting(kFirstEncounterVenueId,
                      tw.world.getVenueTypeIndex("pub"), {0, 1}));
  CHECK(outcome.injected.empty());

  CHECK(pm.getFrozenStates().empty());
  CHECK(traveller.schedule_hop.hopped_schedule_id == kHoppedSchedule);
  CHECK(traveller.schedule_hop.return_schedule_id == kReturnSchedule);
}

TEST_CASE("eligibility: latches no compliance decision") {
  // Reads the compliance coin without tossing it, so its verdict matches the
  // override ActivityManager goes on to latch.
  auto tw = buildEncounterWorld(EncounterWorldOptions{});
  PolicyManager pm(tw.world);
  addLockdownPolicy(pm, tw.world, kPolicyStart, kPolicyEnd, 0.5);
  policy_test::applyTemporalPolicyZero(pm, tw.world);

  const auto encounter = meeting(
      kFirstEncounterVenueId, tw.world.getVenueTypeIndex("pub"), {0, 1});
  auto locations = initLocations(tw.world);
  auto slot_encounters = june::encounters::computeLocalEligibility(
      {encounter}, kDuringPolicy, tw.config.coordinated_encounters.plan(),
      tw.world, locations, &pm);

  REQUIRE(slot_encounters.size() == 1);
  std::set<size_t> eligible(slot_encounters[0].eligible_indices.begin(),
                            slot_encounters[0].eligible_indices.end());

  const int16_t leisure =
      static_cast<int16_t>(tw.world.getActivityIndex("leisure"));
  for (size_t person_index = 0; person_index < tw.world.people.size();
       ++person_index) {
    Person& person = tw.world.people[person_index];
    CHECK(policy_test::exportedState(pm, person).temporal.decided.none());

    const bool overridden =
        pm.getOverride(person, leisure, encounter.venue_id, 0,
                       SlotVenueType::known(encounter.venue_type_id),
                       kDuringPolicy, 0)
            .has_value();
    CHECK(overridden == (eligible.count(person_index) == 0));
  }
}

TEST_CASE("eligibility: a virtual meeting is judged by its instance, not its "
          "def") {
  // The type id is owned by a def the world has never heard of, so nothing
  // in the def says the meeting is virtual: its negative venue id must.
  auto tw = buildEncounterWorld(EncounterWorldOptions{});
  PolicyManager pm(tw.world);
  auto disease = addVenueGatedPolicy(pm, tw.world, {"leisure"}, {"pub"},
                                     kPolicyStart, kPolicyEnd);
  policy_test::applyTemporalPolicyZero(pm, tw.world);

  const uint8_t unregistered_type_id = 7;
  const auto plan = planOwningTypeId(
      unregistered_type_id,
      static_cast<int16_t>(tw.world.getActivityIndex("leisure")));

  CoordinatedEncounter encounter =
      meeting(makeVirtualVenueId(0), kEncounterVenueTypeId, {0, 1});
  encounter.encounter_type_id = unregistered_type_id;
  SUBCASE("a venue type aliasing a gated one is not read") {}
  SUBCASE("an unresolvable venue type is not read") {
    encounter.venue_type_id = kUnknownVenueTypeId;
  }

  auto locations = initLocations(tw.world);
  std::vector<june::encounters::EncounterEligibility> slot_encounters;
  REQUIRE_NOTHROW(slot_encounters = june::encounters::computeLocalEligibility(
                      {encounter}, kDuringPolicy, plan, tw.world, locations,
                      &pm));
  REQUIRE(slot_encounters.size() == 1);
  CHECK(slot_encounters[0].eligible_indices.size() == 2);
  CHECK(slot_encounters[0].type->min_attendees == 2);
}

TEST_CASE("eligibility: virtual venue ids round-trip through their host") {
  for (PersonId host_id : {0, 1, 42, 630205, 2147482647}) {
    const VenueId virtual_venue_id = makeVirtualVenueId(host_id);
    CHECK(isVirtualVenue(virtual_venue_id));
    CHECK(occupiesNoVenue(virtual_venue_id));
    CHECK(virtualVenueHost(virtual_venue_id) == host_id);
  }
  CHECK(makeVirtualVenueId(0) != makeVirtualVenueId(1));
}

TEST_CASE("eligibility: the other negative venue ids are not virtual venues") {
  // Negative, so they occupy no Venue, but outside the reserved range.
  CHECK(isVirtualVenue(kInvalidVenueId) == false);
  CHECK(isVirtualVenue(INFECTION_SEED_VENUE_ID) == false);
  CHECK(occupiesNoVenue(kInvalidVenueId));
  CHECK(occupiesNoVenue(INFECTION_SEED_VENUE_ID));

  CHECK(isVirtualVenue(0) == false);
  CHECK(occupiesNoVenue(0) == false);

  // The boundary belongs to host 0.
  CHECK(isVirtualVenue(kVirtualVenueIdBase));
  CHECK(isVirtualVenue(kVirtualVenueIdBase + 1) == false);
}

TEST_CASE("eligibility: on one rank nothing is shared, so local counts stand") {
  auto tw = buildEncounterWorld(virtualOptions());
  const CoordinatedEncounter pair = virtualPair();
  const EncounterType type = encounterTypeNeeding(2);
  encounters::EncounterEligibility ee{&pair, &type, {0, 1}};

  SerialEncounterExchange exchange;
  for (const bool want_ids : {false, true}) {
    const auto global = encounters::exchangeGlobalEligibility(
        {ee}, tw.world, want_ids, exchange);
    CHECK(global.counts.empty());
    CHECK(global.ids.empty());
    const auto going = encounters::goingAhead({ee}, global, tw.world);
    REQUIRE(going.size() == 1);
    CHECK(going[0].local_attendees == std::vector<size_t>{0, 1});
  }
}
