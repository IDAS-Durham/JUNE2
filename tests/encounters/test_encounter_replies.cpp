// processProposals: how an invitee answers, and the slots an answer takes.

#include <string>
#include <vector>

#include "doctest.h"
#include "encounters/encounter_fixtures.h"

using namespace june;
using namespace june::encounter_fixtures;

namespace {

const SlotList kOneOpenSlot = {{"all_day", {"leisure", "residence"}}};

std::vector<EncounterReply> repliesTo(
    EncounterTestWorld& tw, const std::vector<EncounterProposal>& proposals,
    int day_type_idx = 0) {
  resolveEncounters(tw);
  CoordinatedEncounterManager cem(tw.world, tw.config, 0);
  std::vector<EncounterReply> replies;
  Steps::processProposals(cem, proposals, proposals, replies, day_type_idx);
  return replies;
}

ReplyStatus replyTo(EncounterTestWorld& tw, const EncounterProposal& message,
                    int day_type_idx = 0) {
  auto replies = repliesTo(tw, {message}, day_type_idx);
  REQUIRE(replies.size() == 1);
  return replies[0].status;
}

// Three friends; 0 and 1 free for leisure, 2 only at work.
EncounterTestWorld threeFriends(EncounterWorldOptions options = {}) {
  options.people = 3;
  auto tw = buildEncounterWorld(options);
  scheduleAll(tw, "open", kOneOpenSlot);
  scheduleOne(tw, 2, "worker", {{"work_hours", {"work"}}});
  return tw;
}

}  // namespace

TEST_CASE("replies: each check on the invitee gives its own status") {
  auto tw = threeFriends();

  SUBCASE("accepted, carrying the venue type that was sent") {
    tw.world.venue_type_names.push_back("classroom");
    tw.config.contact_matrices.matrices["classroom"] = ContactMatrix();
    const int classroom = tw.world.getVenueTypeIndex("classroom");
    for (int venue_type_id : {kEncounterVenueTypeId, classroom}) {
      auto replies = repliesTo(tw, {proposal(0, 1, kFirstEncounterVenueId,
                                             venue_type_id)});
      REQUIRE(replies.size() == 1);
      CHECK(replies[0].status == ReplyStatus::ACCEPTED);
      CHECK(replies[0].venue_type_id == venue_type_id);
    }
  }
  SUBCASE("no trigger activity in the slot") {
    CHECK(replyTo(tw, proposal(0, 2)) ==
          ReplyStatus::REJECTED_SCHEDULE_CONFLICT);
  }
  SUBCASE("dead, whether the host is local or remote") {
    tw.world.people[1].is_dead = true;
    CHECK(replyTo(tw, proposal(0, 1)) == ReplyStatus::REJECTED_DEAD);
    auto remote = proposal(5000, 1);
    CHECK(replyTo(tw, remote) == ReplyStatus::REJECTED_DEAD);
  }
  SUBCASE("not on this rank, with the ids echoed for routing") {
    auto replies = repliesTo(tw, {proposal(0, 9999)});
    REQUIRE(replies.size() == 1);
    CHECK(replies[0].status == ReplyStatus::REJECTED_NOT_FOUND);
    CHECK(replies[0].host_id == 0);
    CHECK(replies[0].invitee_id == 9999);
    CHECK(replies[0].slot == 0);
  }
  SUBCASE("declined at acceptance probability 0") {
    tw.config.coordinated_encounters.encounters[0].acceptance_probability =
        0.0;
    CHECK(replyTo(tw, proposal(0, 1)) == ReplyStatus::REJECTED_DECLINED);
  }
  SUBCASE("a host on another rank gets a reply with the same key") {
    auto remote = proposal(0, 1);
    auto replies = repliesTo(tw, {remote});
    REQUIRE(replies.size() == 1);
    CHECK(replies[0].status == ReplyStatus::ACCEPTED);
    CHECK(replies[0].host_id == 0);
    CHECK(replies[0].invitee_id == 1);
    CHECK(encounterKey(replies[0]) == encounterKey(remote));
  }
}

TEST_CASE("replies: a virtual invite checks the schedule too") {
  auto tw = threeFriends(virtualOptions());
  auto invite = [&](PersonId invitee) {
    return proposal(0, invitee, makeVirtualVenueId(0), kUnknownVenueTypeId);
  };

  auto replies = repliesTo(tw, {invite(1)});
  REQUIRE(replies.size() == 1);
  CHECK(replies[0].status == ReplyStatus::ACCEPTED);
  CHECK(replies[0].venue_type_id == kUnknownVenueTypeId);
  CHECK(replyTo(tw, invite(2)) == ReplyStatus::REJECTED_SCHEDULE_CONFLICT);
}

TEST_CASE("replies: a proposal is judged by the def that made it") {
  // Both defs allow the pub; the first never accepts, the second always does.
  EncounterWorldOptions options;
  options.name = "never_accepted";
  options.acceptance_probability = 0.0;
  auto tw = buildEncounterWorld(options);
  auto& defs = tw.config.coordinated_encounters.encounters;
  CoordinatedEncounterDef always_accepted = defs.front();
  always_accepted.name = "always_accepted";
  always_accepted.acceptance_probability = 1.0;
  defs.push_back(always_accepted);
  scheduleAll(tw, "open", kOneOpenSlot);
  const auto& types = tw.config.coordinated_encounters.plan().types();
  REQUIRE(types.size() == 2);
  REQUIRE(types[0].type_id != types[1].type_id);

  auto invite = proposal(0, 1);
  SUBCASE("the second def's proposal is accepted") {
    invite.encounter_type_id = types[1].type_id;
    CHECK(replyTo(tw, invite) == ReplyStatus::ACCEPTED);
  }
  SUBCASE("the first def's proposal is declined") {
    invite.encounter_type_id = types[0].type_id;
    CHECK(replyTo(tw, invite) == ReplyStatus::REJECTED_DECLINED);
  }
}

TEST_CASE("replies: judged by the sending def's trigger, not another's") {
  // Both meet at the pub; only work_meet triggers on work, and only it accepts.
  EncounterWorldOptions options;
  options.name = "leisure_meet";
  options.acceptance_probability = 0.0;
  auto tw = buildEncounterWorld(options);
  tw.world.encounter_type_names.push_back("work_meet");
  auto& defs = tw.config.coordinated_encounters.encounters;
  CoordinatedEncounterDef work_meet = defs[0];
  work_meet.name = "work_meet";
  work_meet.trigger_slots = {"work"};
  work_meet.acceptance_probability = 1.0;
  defs.push_back(work_meet);
  scheduleAll(tw, "open", {{"day", {"work", "residence"}}});

  auto invite = proposal(0, 1);
  invite.encounter_type_id =
      tw.config.coordinated_encounters.plan().types()[1].type_id;
  CHECK(replyTo(tw, invite) == ReplyStatus::ACCEPTED);
}

TEST_CASE("replies: an accepted slot is taken until the day resets") {
  auto tw = buildEncounterWorld(EncounterWorldOptions{.people = 3});
  scheduleAll(tw, "open",
              {{"s0", {"leisure", "residence"}},
               {"s1", {"leisure", "residence"}}});
  resolveEncounters(tw);
  CoordinatedEncounterManager cem(tw.world, tw.config, 0);
  auto answer = [&](const std::vector<EncounterProposal>& proposals) {
    std::vector<EncounterReply> replies;
    Steps::processProposals(cem, proposals, proposals, replies, 0);
    REQUIRE(replies.size() == proposals.size());
    return replies;
  };

  SUBCASE("a second invite to the same slot is refused") {
    auto replies = answer({proposal(0, 1), proposal(2, 1)});
    CHECK(replies[0].status == ReplyStatus::ACCEPTED);
    CHECK(replies[1].status == ReplyStatus::REJECTED_ALREADY_COMMITTED);
  }
  SUBCASE("invites to different slots are both accepted") {
    auto replies =
        answer({proposal(0, 1), proposal(2, 1, kFirstEncounterVenueId,
                                         kEncounterVenueTypeId, /*slot=*/1)});
    CHECK(replies[0].status == ReplyStatus::ACCEPTED);
    CHECK(replies[1].status == ReplyStatus::ACCEPTED);
  }
  SUBCASE("a new day frees the slot") {
    CHECK(answer({proposal(0, 1)})[0].status == ReplyStatus::ACCEPTED);
    Steps::resetDaily(cem);
    CHECK(answer({proposal(0, 1)})[0].status == ReplyStatus::ACCEPTED);
  }
}

TEST_CASE("replies: the invitee's schedule is today's day type") {
  auto tw = buildEncounterWorld();
  scheduleAll(tw, "worker", {{"morning", {"residence"}}},
              {{"morning", {"leisure", "residence"}}});

  CHECK(replyTo(tw, proposal(0, 1), /*day_type_idx=*/1) ==
        ReplyStatus::ACCEPTED);
  CHECK(replyTo(tw, proposal(0, 1), /*day_type_idx=*/0) ==
        ReplyStatus::REJECTED_SCHEDULE_CONFLICT);
}

// ---- Invitee-only activities: accept an encounter, never propose one ----

namespace {

// Everyone's one slot offers work, with leisure (the trigger) invitee-only,
// or with invitee_only false, coordinated-only (which lets them propose).
EncounterTestWorld shiftWorld(int people, bool invitee_only = true) {
  auto tw = buildEncounterWorld(EncounterWorldOptions{.people = people});
  ScheduleType schedule;
  schedule.name = "on_shift";
  TimeSlot slot = allDaySlot("shift", {"work"});
  if (invitee_only)
    slot.coordinated_invitee_only_activities = {"leisure"};
  else
    slot.coordinated_only_activities = {"leisure"};
  schedule.slots_by_day_type["workday"].push_back(slot);
  schedule.slots_by_day_type["rest_day"].push_back(slot);
  tw.config.schedule.schedule_types.push_back(schedule);
  tw.config.schedule.default_schedule_type = "on_shift";
  tw.config.schedule.day_type_names = {"workday", "rest_day"};
  tw.config.schedule.day_type_cycle = {"workday", "rest_day"};
  tw.config.resolve(tw.world);
  for (auto& person : tw.world.people)
    person.cached_schedule_type_ = &tw.config.schedule.schedule_types.back();
  resolveEncounters(tw);
  return tw;
}

bool anyoneProposes(EncounterTestWorld& tw) {
  CoordinatedEncounterManager cem(tw.world, tw.config, 0);
  std::vector<EncounterProposal> proposals;
  Steps::generateProposals(cem, 0, proposals, 0);
  return !proposals.empty();
}

}  // namespace

TEST_CASE("replies: an invitee-only activity lets the invitee accept") {
  auto tw = shiftWorld(2);
  CHECK(replyTo(tw, proposal(0, 1)) == ReplyStatus::ACCEPTED);
}

TEST_CASE("replies: an invitee-only activity lets nobody propose") {
  auto invitee_only = shiftWorld(4);
  CHECK_FALSE(anyoneProposes(invitee_only));
  auto coordinated_only = shiftWorld(4, /*invitee_only=*/false);
  CHECK(anyoneProposes(coordinated_only));
}

// ---- A visit (hop_schedule) takes every slot it covers ----

namespace {

// Two friends free in three slots; the encounter hops invitees onto a
// two-slot trip.
EncounterTestWorld visitWorld() {
  EncounterWorldOptions options;
  options.name = "visit";
  auto tw = buildEncounterWorld(options);
  scheduleAll(tw, "open",
              {{"early", {"leisure"}},
               {"late", {"leisure"}},
               {"night", {"leisure"}}});
  ScheduleType trip;
  trip.name = "trip";
  trip.is_temporary = true;
  trip.flat_slots.resize(2);
  tw.config.schedule.schedule_types = {trip};
  tw.config.coordinated_encounters.encounters[0].hop_schedule = "trip";
  resolveEncounters(tw);
  return tw;
}

EncounterProposal visitInvite(EncounterTestWorld& tw, int slot) {
  return proposal(0, 1, kFirstEncounterVenueId, kEncounterVenueTypeId, slot,
                  tw.config.coordinated_encounters.plan().types()[0].type_id);
}

// Person 1 has one slot of a visit left: today's first.
void endVisitAfterFirstSlot(EncounterTestWorld& tw) {
  tw.world.people[1].schedule_hop = ScheduleHop::begin(0, -1);
  tw.world.people[1].schedule_hop.consumeSlot0();
}

}  // namespace

TEST_CASE("replies: someone still visiting neither proposes nor accepts") {
  auto tw = visitWorld();
  endVisitAfterFirstSlot(tw);
  CoordinatedEncounterManager cem(tw.world, tw.config, 0);

  std::vector<EncounterProposal> proposals;
  Steps::generateProposals(cem, 0, proposals, 0);
  for (const auto& message : proposals)
    if (message.host_id == 1) CHECK(message.slot != 0);

  Steps::resetDaily(cem);
  auto invite = visitInvite(tw, 0);
  std::vector<EncounterReply> replies;
  Steps::processProposals(cem, {invite}, {invite}, replies, 0);
  REQUIRE(replies.size() == 1);
  CHECK(replies[0].status == ReplyStatus::REJECTED_ALREADY_COMMITTED);
}

TEST_CASE("replies: a repeated or swapped visit blocks the slots it has left") {
  const int trip_slots = 2;
  auto tw = visitWorld();
  ScheduleHop hop;
  int slots_left = 0;

  SUBCASE("repeating, one full cycle done") {
    hop = ScheduleHop::begin(0, -1, /*repeats=*/1);
    for (int step = 0; step < 2; ++step) hop.advanceAndCheckComplete(trip_slots);
    slots_left = 2;
  }
  SUBCASE("repeating, part way through the second cycle") {
    hop = ScheduleHop::begin(0, -1, /*repeats=*/1);
    for (int step = 0; step < 3; ++step) hop.advanceAndCheckComplete(trip_slots);
    slots_left = 1;
  }
  SUBCASE("swapped onto the trip from a longer schedule") {
    hop = ScheduleHop::begin(/*hop_idx=*/1, -1);
    for (int step = 0; step < 3; ++step) hop.advanceAndCheckComplete(6);
    hop.swapTarget(0);
    slots_left = 1;
  }
  tw.world.people[1].schedule_hop = hop;
  CoordinatedEncounterManager cem(tw.world, tw.config, 0);

  std::vector<EncounterProposal> proposals;
  Steps::generateProposals(cem, 0, proposals, 0);
  bool visitor_proposed = false;
  for (const auto& message : proposals) {
    if (message.host_id != 1) continue;
    visitor_proposed = true;
    CHECK(message.slot >= slots_left);
  }
  CHECK(visitor_proposed);

  for (int slot = 0; slot <= slots_left; ++slot) {
    CAPTURE(slot);
    CHECK(replyTo(tw, visitInvite(tw, slot)) ==
          (slot < slots_left ? ReplyStatus::REJECTED_ALREADY_COMMITTED
                             : ReplyStatus::ACCEPTED));
  }
}

TEST_CASE("replies: accepting a visit takes the later slots it covers") {
  auto tw = visitWorld();
  auto replies = repliesTo(tw, {visitInvite(tw, 0), visitInvite(tw, 1)});
  REQUIRE(replies.size() == 2);
  CHECK(replies[0].status == ReplyStatus::ACCEPTED);
  CHECK(replies[1].status == ReplyStatus::REJECTED_ALREADY_COMMITTED);
}

TEST_CASE("replies: a visit after the current one ends is blocked in full") {
  auto tw = visitWorld();
  endVisitAfterFirstSlot(tw);
  auto replies = repliesTo(tw, {visitInvite(tw, 1), visitInvite(tw, 2)});
  REQUIRE(replies.size() == 2);
  CHECK(replies[0].status == ReplyStatus::ACCEPTED);
  CHECK(replies[1].status == ReplyStatus::REJECTED_ALREADY_COMMITTED);
}
