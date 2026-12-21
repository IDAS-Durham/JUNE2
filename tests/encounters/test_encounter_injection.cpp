// Encounter injection (pass 2): who is put at an encounter that goes ahead,
// and which virtual venues are handed to their host's rank.

#include <utility>
#include <vector>

#include "doctest.h"
#include "encounters/encounter_fixtures.h"
#include "simulation/encounters/eligibility.h"
#include "simulation/encounters/encounter_exchange.h"
#include "simulation/encounters/injection.h"

using namespace june;
using namespace june::encounter_fixtures;

namespace {

// Records hostVirtualVenue calls. Pass 2 makes no other exchange call.
class FakeEncounterExchange : public EncounterExchange {
 public:
  std::vector<std::pair<VenueId, PersonId>> hosted;

  std::vector<EncounterProposal> proposals(
      const std::vector<EncounterProposal>&) override {
    return {};
  }
  std::vector<EncounterReply> replies(std::vector<EncounterReply>) override {
    return {};
  }
  std::vector<CoordinatedEncounter> remoteFinalised(
      const std::vector<CoordinatedEncounter>&) override {
    return {};
  }
  std::vector<EligibilityShare> eligibility(
      const std::vector<EligibilityShare>&) override {
    return {};
  }
  void hostVirtualVenue(VenueId venue_id, PersonId host_id) override {
    hosted.push_back({venue_id, host_id});
  }
  void sum(std::span<int>) override {}
  void sum(std::span<long long>) override {}
};

// A virtual encounter of type 0, hosted by the first
// participant on its virtual venue, in slot 0.
CoordinatedEncounter virtualMeeting(
    const std::vector<PersonId>& participants) {
  CoordinatedEncounter encounter;
  encounter.host_id = participants.front();
  encounter.venue_id = makeVirtualVenueId(encounter.host_id);
  encounter.venue_type_id = kUnknownVenueTypeId;
  encounter.slot = 0;
  encounter.encounter_type_id = 0;
  encounter.participants = participants;
  return encounter;
}

struct Injected {
  std::vector<PersonLocation> locations;
  FakeEncounterExchange exchange;
};

// Pass 1, the decision, then pass 2 on one rank: nothing exchanged, no policy.
void inject(EncounterTestWorld& tw, const CoordinatedEncounter& encounter,
            Injected& out,
            const encounters::GlobalEligibility& global = {}) {
  out.locations = initLocations(tw.world);
  const std::vector<CoordinatedEncounter> slot_agenda = {encounter};
  const auto& plan = tw.config.coordinated_encounters.plan();
  auto slot_encounters = encounters::computeLocalEligibility(
      slot_agenda, 0.0, plan, tw.world, out.locations, nullptr);
  encounters::injectGoingAhead(
      encounters::goingAhead(std::move(slot_encounters), global, tw.world),
      tw.world, out.locations, out.exchange);
}

}  // namespace

TEST_CASE("injection: an encounter below its threshold changes nothing") {
  auto tw = buildEncounterWorld(virtualOptions());
  REQUIRE(tw.config.coordinated_encounters.plan().types().front()
              .min_attendees == 2);

  Injected out;
  inject(tw, virtualMeeting({0}), out);

  for (const PersonLocation& location : out.locations) {
    CHECK(location.venue_id == 0);
    CHECK(location.encounter_type_id == 255);
  }
  CHECK(out.exchange.hosted.empty());
}

TEST_CASE("injection: a local virtual encounter that meets its threshold "
          "stamps its people and is hosted once") {
  auto tw = buildEncounterWorld(virtualOptions());
  const CoordinatedEncounter pair = virtualMeeting({0, 1});

  Injected out;
  inject(tw, pair, out);

  for (const PersonLocation& location : out.locations) {
    CHECK(location.venue_id == pair.venue_id);
    CHECK(location.encounter_type_id == pair.encounter_type_id);
  }
  REQUIRE(out.exchange.hosted.size() == 1);
  CHECK(out.exchange.hosted.front().first == pair.venue_id);
  CHECK(out.exchange.hosted.front().second == pair.host_id);
}

TEST_CASE("injection: a virtual encounter that goes ahead is hosted even "
          "when its host's rank has no eligible participant") {
  // One local person, the host, who is dead. The two other participants live
  // on another rank (absent from person_index) and are eligible there.
  EncounterWorldOptions options = virtualOptions();
  options.people = 1;
  auto tw = buildEncounterWorld(options);
  tw.world.people[0].is_dead = true;
  const PersonId host = tw.world.people[0].id;
  const CoordinatedEncounter meeting =
      virtualMeeting({host, host + 1000, host + 1001});

  encounters::GlobalEligibility global;
  global.counts[encounterKey(meeting)] = 2;

  Injected out;
  inject(tw, meeting, out, global);

  for (const PersonLocation& location : out.locations) {
    CHECK(location.venue_id == 0);
    CHECK(location.encounter_type_id == 255);
  }
  REQUIRE(out.exchange.hosted.size() == 1);
  CHECK(out.exchange.hosted.front().first == meeting.venue_id);
  CHECK(out.exchange.hosted.front().second == host);
}
