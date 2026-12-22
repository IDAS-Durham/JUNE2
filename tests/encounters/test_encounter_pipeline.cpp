// finalizeEncounters, and the three steps run together over a day.

#include <algorithm>
#include <map>
#include <utility>
#include <vector>

#include "doctest.h"
#include "encounters/encounter_fixtures.h"

using namespace june;
using namespace june::encounter_fixtures;

namespace {

const SlotList kTwoOpenSlots = {{"morning", {"leisure", "residence"}},
                                {"evening", {"leisure", "residence"}}};

std::vector<CoordinatedEncounter> finalise(
    EncounterTestWorld& tw, const std::vector<EncounterReply>& replies) {
  resolveEncounters(tw);
  CoordinatedEncounterManager cem(tw.world, tw.config, 0);
  std::vector<CoordinatedEncounter> finalised;
  Steps::finalizeEncounters(cem, replies, finalised);
  return finalised;
}

}  // namespace

TEST_CASE(
    "pipeline: accepted replies make one meeting of the host and every "
    "acceptor, carrying the venue") {
  EncounterWorldOptions options;
  options.people = 4;
  auto tw = buildEncounterWorld(options);
  const VenueId venue = -9999;
  const int venue_type_id = 7;
  std::vector<EncounterReply> replies;
  for (PersonId invitee : {3, 1, 2})
    replies.push_back(acceptedReply(0, invitee, venue, venue_type_id));

  auto finalised = finalise(tw, replies);

  REQUIRE(finalised.size() == 1);
  CHECK(finalised[0].participants == std::vector<PersonId>{0, 1, 2, 3});
  CHECK(finalised[0].host_id == 0);
  CHECK(finalised[0].slot == 0);
  CHECK(finalised[0].venue_id == venue);
  CHECK(finalised[0].venue_type_id == venue_type_id);
}

TEST_CASE("pipeline: a meeting nobody accepted is not held") {
  auto tw = buildEncounterWorld();
  auto reply = acceptedReply(0, 1);
  reply.status = ReplyStatus::REJECTED_SCHEDULE_CONFLICT;

  CHECK(finalise(tw, {reply}).empty());
}

TEST_CASE("pipeline: finalise applies the type's min_attendees") {
  auto rejected = acceptedReply(0, 1);
  rejected.status = ReplyStatus::REJECTED_SCHEDULE_CONFLICT;
  const std::vector<EncounterReply> pair = {acceptedReply(0, 1)};

  auto finalise_needing = [](int min_attendees,
                             const std::vector<EncounterReply>& replies) {
    auto tw = buildEncounterWorld();
    tw.config.coordinated_encounters.encounters[0].min_attendees =
        min_attendees;
    return finalise(tw, replies);
  };

  SUBCASE("min_attendees 1 holds the host alone") {
    auto finalised = finalise_needing(1, {rejected});
    REQUIRE(finalised.size() == 1);
    CHECK(finalised[0].participants == std::vector<PersonId>{0});
  }
  SUBCASE("min_attendees 2 holds a pair") {
    CHECK(finalise_needing(2, pair).size() == 1);
  }
  SUBCASE("min_attendees 3 drops a pair before it is logged") {
    CHECK(finalise_needing(3, pair).empty());
  }
}

TEST_CASE("pipeline: a remote acceptor joins the local acceptors' meeting") {
  EncounterWorldOptions options;
  options.people = 4;
  auto tw = buildEncounterWorld(options);
  scheduleAll(tw, "open", {{"all_day", {"leisure", "residence"}}});
  resolveEncounters(tw);
  CoordinatedEncounterManager cem(tw.world, tw.config, 0);

  const std::vector<EncounterProposal> proposals = {proposal(0, 1)};
  std::vector<EncounterReply> replies;
  Steps::processProposals(cem, proposals, proposals, replies, 0);
  replies.push_back(acceptedReply(0, 8888));
  std::vector<CoordinatedEncounter> finalised;
  Steps::finalizeEncounters(cem, replies, finalised);

  REQUIRE(finalised.size() == 1);
  CHECK(finalised[0].participants == std::vector<PersonId>{0, 1, 8888});
}

TEST_CASE("pipeline: one invite per host makes meetings of exactly two") {
  auto check_pairs = [](EncounterWorldOptions options) {
    options.people = 30;
    auto tw = buildEncounterWorld(options);
    scheduleAll(tw, "open", kTwoOpenSlots);
    resolveEncounters(tw);
    CoordinatedEncounterManager cem(tw.world, tw.config, 0);

    const auto day = runDay(cem);

    REQUIRE(!day.finalised.empty());
    for (const auto& encounter : day.finalised) {
      INFO("host " << encounter.host_id << " slot " << encounter.slot);
      CHECK(encounter.participants.size() == 2);
      CHECK((encounter.venue_id < 0) == options.is_virtual);
    }
  };

  SUBCASE("physical") { check_pairs({}); }
  SUBCASE("virtual") { check_pairs(virtualOptions()); }
}

TEST_CASE("pipeline: a meeting holds the host and exactly its acceptors") {
  EncounterWorldOptions options;
  options.people = 6;
  options.invites = InviteDistribution{DistributionType::FIXED, 1.0, 0.5, 3};
  auto tw = buildEncounterWorld(options);
  scheduleAll(tw, "open", kTwoOpenSlots);
  resolveEncounters(tw);
  CoordinatedEncounterManager cem(tw.world, tw.config, 0);

  const auto day = runDay(cem);

  std::map<std::pair<PersonId, int>, size_t> accepted;
  for (const auto& reply : day.replies)
    if (reply.status == ReplyStatus::ACCEPTED)
      ++accepted[{reply.host_id, reply.slot}];
  REQUIRE(!day.finalised.empty());
  size_t largest = 0;
  for (const auto& encounter : day.finalised) {
    CHECK(encounter.participants.size() ==
          accepted[{encounter.host_id, encounter.slot}] + 1);
    largest = std::max(largest, encounter.participants.size());
  }
  CHECK(largest >= 3);
}

TEST_CASE(
    "pipeline: min_attendees counts the whole meeting, host included") {
  // Returns {people injected, largest meeting} over both slots.
  auto run = [](int min_attendees, int invites) {
    EncounterWorldOptions options;
    options.people = 6;
    options.invites =
        InviteDistribution{DistributionType::FIXED, 1.0, 0.5, invites};
    auto tw = buildEncounterWorld(options);
    scheduleAll(tw, "open", kTwoOpenSlots);
    tw.config.coordinated_encounters.encounters[0].min_attendees =
        min_attendees;
    resolveEncounters(tw);
    CoordinatedEncounterManager cem(tw.world, tw.config, 0);

    const auto day = runDay(cem);

    size_t injected = 0;
    size_t largest = 0;
    for (int slot = 0; slot < 2; ++slot) {
      auto locations = initLocations(tw.world);
      injected += simulateEncounterInjection(day.finalised, slot, locations,
                                             tw.world, tw.config, nullptr, 5.0)
                      .size();
    }
    for (const auto& encounter : day.finalised)
      largest = std::max(largest, encounter.participants.size());
    return std::make_pair(injected, largest);
  };

  auto [group_injected, group_largest] = run(3, 2);
  CHECK(group_largest >= 3);
  CHECK(group_injected >= 3);

  // Pairs never reach min_attendees 3, so none is finalised.
  auto [pair_injected, pair_largest] = run(3, 1);
  CHECK(pair_largest == 0);
  CHECK(pair_injected == 0);
}

TEST_CASE("pipeline: negotiateDay on one rank matches the steps run by hand") {
  EncounterWorldOptions options;
  options.people = 50;
  options.proposal_probability = 0.3;
  auto tw = buildEncounterWorld(options);
  scheduleAll(tw, "open", {{"all_day", {"leisure", "residence"}}});
  resolveEncounters(tw);

  CoordinatedEncounterManager by_hand(tw.world, tw.config, 0);
  CoordinatedEncounterManager negotiated(tw.world, tw.config, 0);
  SerialEncounterExchange exchange;

  for (int day = 0; day < 2; ++day) {
    INFO("day " << day);
    Steps::resetDaily(by_hand);
    const auto expected = runDay(by_hand, day).finalised;
    REQUIRE_FALSE(expected.empty());

    const auto result = negotiated.negotiateDay(day, 0, exchange);
    CHECK(result.remote.empty());
    REQUIRE(result.hosted.size() == expected.size());
    for (size_t index = 0; index < expected.size(); ++index) {
      CHECK(result.hosted[index].encounter_type_id ==
            expected[index].encounter_type_id);
      CHECK(result.hosted[index].host_id == expected[index].host_id);
      CHECK(result.hosted[index].venue_id == expected[index].venue_id);
      CHECK(result.hosted[index].slot == expected[index].slot);
      CHECK(result.hosted[index].participants ==
            expected[index].participants);
    }
  }
}
