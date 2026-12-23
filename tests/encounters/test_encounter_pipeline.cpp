// finaliseEncounters, and the three steps run together over a day.

#include <algorithm>
#include <map>
#include <random>
#include <set>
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
  return finaliseEncounters(replies, tw.config.coordinated_encounters.plan(),
                            tw.world);
}

void checkSameEncounters(const std::vector<CoordinatedEncounter>& actual,
                         const std::vector<CoordinatedEncounter>& expected) {
  REQUIRE(actual.size() == expected.size());
  for (size_t index = 0; index < expected.size(); ++index) {
    CHECK(actual[index].encounter_type_id == expected[index].encounter_type_id);
    CHECK(actual[index].host_id == expected[index].host_id);
    CHECK(actual[index].venue_id == expected[index].venue_id);
    CHECK(actual[index].slot == expected[index].slot);
    CHECK(actual[index].participants == expected[index].participants);
  }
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
  SUBCASE("min_attendees 1 does not hold a withdrawn encounter") {
    auto withdrawn = acceptedReply(0, 1);
    withdrawn.status = ReplyStatus::WITHDRAWN;
    CHECK(finalise_needing(1, {withdrawn}).empty());
  }
  SUBCASE("min_attendees 2 holds a pair") {
    CHECK(finalise_needing(2, pair).size() == 1);
  }
  SUBCASE("min_attendees 3 drops a pair before it is logged") {
    CHECK(finalise_needing(3, pair).empty());
  }
}

TEST_CASE(
    "pipeline: encounters come out in key order whatever order replies arrive "
    "in") {
  EncounterWorldOptions options;
  options.people = 6;
  auto tw = buildEncounterWorld(options);
  std::vector<EncounterReply> replies;
  for (PersonId host : {0, 1, 2})
    for (int slot : {0, 1})
      for (PersonId invitee : {3, 4, 5})
        replies.push_back(acceptedReply(host, invitee, makeVirtualVenueId(host),
                                        kUnknownVenueTypeId, slot));
  const auto expected = finalise(tw, replies);
  REQUIRE(expected.size() == 6);
  CHECK(std::is_sorted(expected.begin(), expected.end(),
                       [](const auto& a, const auto& b) {
                         return encounterKey(a) < encounterKey(b);
                       }));

  std::mt19937 shuffler(1);
  for (int round = 0; round < 20; ++round) {
    CAPTURE(round);
    std::shuffle(replies.begin(), replies.end(), shuffler);
    checkSameEncounters(finalise(tw, replies), expected);
  }
}

TEST_CASE("pipeline: a remote acceptor joins the local acceptors' meeting") {
  EncounterWorldOptions options;
  options.people = 4;
  auto tw = buildEncounterWorld(options);
  scheduleAll(tw, "open", {{"all_day", {"leisure", "residence"}}});
  resolveEncounters(tw);

  const std::vector<EncounterProposal> proposals = {proposal(0, 1)};
  auto replies = makeAnswers(tw).answer(proposals, proposals, 0);
  replies.push_back(acceptedReply(0, 8888));
  const auto finalised = finalise(tw, replies);

  REQUIRE(finalised.size() == 1);
  CHECK(finalised[0].participants == std::vector<PersonId>{0, 1, 8888});
}

TEST_CASE("pipeline: one invite per host makes meetings of exactly two") {
  auto check_pairs = [](EncounterWorldOptions options) {
    options.people = 30;
    auto tw = buildEncounterWorld(options);
    scheduleAll(tw, "open", kTwoOpenSlots);
    resolveEncounters(tw);

    const auto day = runDay(tw);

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

  const auto day = runDay(tw);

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

    const auto day = runDay(tw);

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

TEST_CASE(
    "pipeline: nobody is committed twice in a slot, and every accepted "
    "invitation is kept") {
  // Half the people host in each slot, so there are both mutual hosts and free
  // guests.
  auto check_promise = [](EncounterWorldOptions options, int invites,
                          int min_attendees, double acceptance_probability) {
    CAPTURE(options.is_virtual);
    CAPTURE(invites);
    CAPTURE(min_attendees);
    CAPTURE(acceptance_probability);
    options.people = 4;
    options.invites =
        InviteDistribution{DistributionType::FIXED, 1.0, 0.5, invites};
    options.proposal_probability = 0.5;
    options.acceptance_probability = acceptance_probability;
    auto tw = buildEncounterWorld(options);
    tw.config.coordinated_encounters.encounters[0].min_attendees =
        min_attendees;
    scheduleAll(tw, "open", kTwoOpenSlots);

    using PersonSlot = std::pair<PersonId, int>;
    int accepted_invitations = 0;
    int withdrawn = 0;
    int committed_twice = 0;
    int invitations_lost = 0;
    int attendees_elsewhere = 0;
    for (int seed = 0; seed < 300; ++seed) {
      tw.config.simulation.random_seed = seed;
      const auto day = runDay(tw);
      withdrawn += statusOf(day.replies).withdrawn;

      // A host is committed to their own encounter unless it was withdrawn,
      // whether or not it is finalised.
      std::set<PersonSlot> hosting;
      std::set<PersonSlot> hosting_withdrawn;
      for (const auto& reply : day.replies)
        (reply.status == ReplyStatus::WITHDRAWN ? hosting_withdrawn : hosting)
            .insert({reply.host_id, reply.slot});
      std::map<PersonSlot, int> commitments;
      for (const auto& host : hosting)
        if (!hosting_withdrawn.count(host)) ++commitments[host];

      std::map<PersonSlot, const CoordinatedEncounter*> finalised_by_host;
      for (const auto& encounter : day.finalised)
        finalised_by_host[{encounter.host_id, encounter.slot}] = &encounter;

      // An accepted invitation makes a meeting of at least two, which is
      // enough for every min_attendees here.
      for (const auto& reply : day.replies) {
        if (reply.status != ReplyStatus::ACCEPTED) continue;
        ++accepted_invitations;
        ++commitments[{reply.invitee_id, reply.slot}];
        const auto held = finalised_by_host.find({reply.host_id, reply.slot});
        if (held == finalised_by_host.end() ||
            !std::binary_search(held->second->participants.begin(),
                                held->second->participants.end(),
                                reply.invitee_id))
          ++invitations_lost;
      }
      for (const auto& [person_slot, count] : commitments)
        if (count > 1) ++committed_twice;

      for (int slot = 0; slot < 2; ++slot) {
        auto locations = initLocations(tw.world);
        simulateEncounterInjection(day.finalised, slot, locations, tw.world,
                                   tw.config, nullptr, 5.0);
        for (const auto& encounter : day.finalised) {
          if (encounter.slot != slot) continue;
          // People 0..N-1 sit at their own index.
          for (PersonId person_id : encounter.participants)
            if (locations[person_id].venue_id != encounter.venue_id)
              ++attendees_elsewhere;
        }
      }
    }
    CHECK(accepted_invitations > 0);
    // Only one-invite virtual types settle mutual hosts as a pair.
    CHECK((withdrawn > 0) == (options.is_virtual && invites == 1));
    CHECK(committed_twice == 0);
    CHECK(invitations_lost == 0);
    CHECK(attendees_elsewhere == 0);
  };

  for (const auto& options : {EncounterWorldOptions{}, virtualOptions()})
    for (int invites : {1, 2})
      for (int min_attendees : {1, 2})
        for (double acceptance_probability : {0.5, 1.0})
          check_promise(options, invites, min_attendees,
                        acceptance_probability);
}

TEST_CASE(
    "pipeline: two hosts who invite each other meet at most once, and "
    "together if either is willing") {
  // Both always host, so every day is one mutual pair.
  auto options = virtualOptions();
  options.acceptance_probability = 0.5;
  auto tw = buildEncounterWorld(options);
  scheduleAll(tw, "open", {{"all_day", {"leisure", "residence"}}});
  int min_attendees = 0;
  SUBCASE("min_attendees 1") { min_attendees = 1; }
  SUBCASE("min_attendees 2") { min_attendees = 2; }
  tw.config.coordinated_encounters.encounters[0].min_attendees = min_attendees;
  resolveEncounters(tw);

  const std::vector<PersonId> both = {0, 1};
  int together = 0;
  int apart = 0;
  for (int seed = 0; seed < 200; ++seed) {
    CAPTURE(seed);
    tw.config.simulation.random_seed = seed;
    const auto day = runDay(tw);
    REQUIRE(day.proposals.size() == 2);

    if (statusOf(day.replies).accepted == 0) {
      // Both declined: each host is alone, if that is enough to meet.
      ++apart;
      CHECK(day.finalised.size() == (min_attendees == 1 ? 2 : 0));
      for (const auto& encounter : day.finalised)
        CHECK(encounter.participants ==
              std::vector<PersonId>{encounter.host_id});
      continue;
    }
    ++together;
    REQUIRE(day.finalised.size() == 1);
    CHECK(day.finalised[0].participants == both);
    auto locations = initLocations(tw.world);
    simulateEncounterInjection(day.finalised, 0, locations, tw.world,
                               tw.config, nullptr, 5.0);
    for (PersonId person_id : both)
      CHECK(locations[person_id].venue_id == day.finalised[0].venue_id);
  }
  CHECK(together > 0);
  CHECK(apart > 0);
}

TEST_CASE("pipeline: negotiateDay on one rank matches the steps run by hand") {
  EncounterWorldOptions options;
  options.people = 50;
  options.proposal_probability = 0.3;
  auto tw = buildEncounterWorld(options);
  scheduleAll(tw, "open", {{"all_day", {"leisure", "residence"}}});
  resolveEncounters(tw);

  CoordinatedEncounterManager negotiated(tw.world, tw.config, 0);
  SerialEncounterExchange exchange;

  for (int day = 0; day < 2; ++day) {
    INFO("day " << day);
    const auto expected = runDay(tw, day).finalised;
    REQUIRE_FALSE(expected.empty());

    const auto result = negotiated.negotiateDay(day, 0, exchange);
    CHECK(result.remote.empty());
    checkSameEncounters(result.hosted, expected);
  }
}

TEST_CASE("pipeline: a new day frees every slot") {
  EncounterWorldOptions options;
  options.people = 50;
  options.proposal_probability = 0.3;
  auto tw = buildEncounterWorld(options);
  scheduleAll(tw, "open", {{"all_day", {"leisure", "residence"}}});
  resolveEncounters(tw);
  SerialEncounterExchange exchange;

  CoordinatedEncounterManager second_day(tw.world, tw.config, 0);
  REQUIRE_FALSE(second_day.negotiateDay(0, 0, exchange).hosted.empty());
  CoordinatedEncounterManager fresh(tw.world, tw.config, 0);
  const auto expected = fresh.negotiateDay(1, 0, exchange).hosted;
  REQUIRE_FALSE(expected.empty());

  checkSameEncounters(second_day.negotiateDay(1, 0, exchange).hosted, expected);
}
