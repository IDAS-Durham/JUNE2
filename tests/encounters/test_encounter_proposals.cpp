// generateProposals: who hosts, whom they invite, where and in which slot.

#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "doctest.h"
#include "encounters/encounter_fixtures.h"

using namespace june;
using namespace june::encounter_fixtures;

namespace {

const SlotList kOneOpenSlot = {{"all_day", {"leisure", "residence"}}};

std::vector<EncounterProposal> proposalsOf(EncounterTestWorld& tw, int day = 0,
                                           int day_type_idx = 0) {
  resolveEncounters(tw);
  CoordinatedEncounterManager cem(tw.world, tw.config, 0);
  std::vector<EncounterProposal> proposals;
  Steps::generateProposals(cem, day, proposals, day_type_idx);
  return proposals;
}

std::map<PersonId, int> countPerHost(
    const std::vector<EncounterProposal>& proposals) {
  std::map<PersonId, int> count;
  for (const auto& message : proposals) count[message.host_id]++;
  return count;
}

EncounterWorldOptions fourFriends() {
  EncounterWorldOptions options;
  options.people = 4;
  return options;
}

// A second def, copied from the first, under a new name and type id.
CoordinatedEncounterDef& addDef(EncounterTestWorld& tw,
                                const std::string& name) {
  tw.world.encounter_type_names.push_back(name);
  CoordinatedEncounterDef def = tw.config.coordinated_encounters.encounters[0];
  def.name = name;
  tw.config.coordinated_encounters.encounters.push_back(def);
  return tw.config.coordinated_encounters.encounters.back();
}

}  // namespace

TEST_CASE("proposals: every host invites the fixed number of friends") {
  for (int invites : {1, 2}) {
    SUBCASE(("fixed(" + std::to_string(invites) + ")").c_str()) {
      auto options = fourFriends();
      options.invites.count = invites;
      auto tw = buildEncounterWorld(options);
      scheduleAll(tw, "open", kOneOpenSlot);

      auto per_host = countPerHost(proposalsOf(tw));
      CHECK(per_host.size() == 4);
      for (const auto& [host, count] : per_host) {
        INFO("host " << host);
        CHECK(count == invites);
      }
    }
  }
}

TEST_CASE("proposals: proposal probability 0 proposes nothing") {
  auto options = fourFriends();
  options.proposal_probability = 0.0;
  auto tw = buildEncounterWorld(options);
  scheduleAll(tw, "open", kOneOpenSlot);
  CHECK(proposalsOf(tw).empty());
}

TEST_CASE("proposals: the dead never host") {
  auto options = fourFriends();
  options.people = 3;
  auto tw = buildEncounterWorld(options);
  scheduleAll(tw, "open", kOneOpenSlot);
  tw.world.people[0].is_dead = true;

  auto proposals = proposalsOf(tw);
  REQUIRE_FALSE(proposals.empty());
  for (const auto& message : proposals) CHECK(message.host_id != 0);
}

TEST_CASE("proposals: someone with no friends proposes nothing") {
  EncounterWorldOptions options;
  options.people = 1;
  auto tw = buildEncounterWorld(options);
  scheduleAll(tw, "open", kOneOpenSlot);
  CHECK(proposalsOf(tw).empty());
}

TEST_CASE("proposals: a virtual venue is its host's, the same every day") {
  auto options = virtualOptions();
  options.people = 20;
  auto tw = buildEncounterWorld(options);
  scheduleAll(tw, "open", kOneOpenSlot);
  resolveEncounters(tw);
  CoordinatedEncounterManager cem(tw.world, tw.config, 0);

  for (int day : {0, 1}) {
    CAPTURE(day);
    std::vector<EncounterProposal> proposals;
    Steps::generateProposals(cem, day, proposals, 0);
    REQUIRE(proposals.size() == 20);
    std::set<VenueId> venue_ids;
    for (const auto& message : proposals) {
      CHECK(message.venue_id == makeVirtualVenueId(message.host_id));
      venue_ids.insert(message.venue_id);
    }
    CHECK(venue_ids.size() == proposals.size());
    Steps::resetDaily(cem);
  }
}

TEST_CASE("proposals: none without a venue of an allowed type") {
  auto tw = buildEncounterWorld(fourFriends());
  tw.world.venue_type_names.push_back("cinema");
  tw.config.coordinated_encounters.encounters[0].allowed_venues = {"cinema"};
  tw.config.resolve(tw.world);
  scheduleAll(tw, "open", kOneOpenSlot);
  CHECK(proposalsOf(tw).empty());
}

TEST_CASE("proposals: physical carry the venue's type, virtual none") {
  auto tw = buildEncounterWorld(fourFriends());
  auto& romantic = addDef(tw, "romantic_encounters");
  romantic.is_virtual = true;
  romantic.virtual_contact_matrix = "romantic_encounter";
  romantic.allowed_venues.clear();
  tw.config.contact_matrices.matrices["romantic_encounter"] = ContactMatrix();
  scheduleAll(tw, "open",
              {{"early", {"leisure", "residence"}},
               {"late", {"leisure", "residence"}}});

  auto proposals = proposalsOf(tw);
  const auto& plan = tw.config.coordinated_encounters.plan();
  int physical = 0;
  int virtual_count = 0;
  for (const auto& message : proposals) {
    const EncounterType* type = plan.find(message.encounter_type_id);
    REQUIRE(type != nullptr);
    if (type->is_virtual) {
      ++virtual_count;
      CHECK(isVirtualVenue(message.venue_id));
      CHECK(message.venue_type_id == kUnknownVenueTypeId);
    } else {
      ++physical;
      CHECK(message.venue_id == kFirstEncounterVenueId);
      CHECK(message.venue_type_id == kEncounterVenueTypeId);
    }
  }
  CHECK(physical > 0);
  CHECK(virtual_count > 0);
}

TEST_CASE("proposals: the daily budget caps how many slots a host uses") {
  auto tw = buildEncounterWorld(fourFriends());
  scheduleAll(tw, "open",
              {{"slot0", {"leisure", "residence"}},
               {"slot1", {"leisure", "residence"}},
               {"slot2", {"leisure", "residence"}}});
  auto& budget = tw.config.coordinated_encounters.encounters[0]
                     .daily_max_distribution;

  SUBCASE("fixed(1) over three slots: one") {
    budget = InviteDistribution{DistributionType::FIXED, 1.0, 0.5, 1};
    auto per_host = countPerHost(proposalsOf(tw));
    CHECK(per_host.size() == 4);
    for (const auto& [host, count] : per_host) CHECK(count == 1);
  }
  SUBCASE("fixed(0): none") {
    budget = InviteDistribution{DistributionType::FIXED, 1.0, 0.5, 0};
    CHECK(proposalsOf(tw).empty());
  }
}

TEST_CASE("proposals: a budget past the slots available is clamped to them") {
  auto tw = buildEncounterWorld(fourFriends());
  scheduleAll(tw, "tight", {{"evening", {"leisure", "residence"}}});
  tw.config.coordinated_encounters.encounters[0].daily_max_distribution =
      InviteDistribution{DistributionType::FIXED, 1.0, 0.5, 5};

  auto per_host = countPerHost(proposalsOf(tw));
  CHECK(per_host.size() == 4);
  for (const auto& [host, count] : per_host) CHECK(count == 1);
}

TEST_CASE("proposals: the higher-priority type takes the only slot") {
  auto options = virtualOptions();
  options.people = 4;
  options.venues = 1;
  auto tw = buildEncounterWorld(options);
  scheduleAll(tw, "tight", {{"evening", {"leisure", "residence"}}});
  auto& defs = tw.config.coordinated_encounters.encounters;
  defs[0].priority = 1;
  auto& social = addDef(tw, "social_encounters");
  social.is_virtual = false;
  social.virtual_contact_matrix.clear();
  social.allowed_venues = {"pub"};
  social.priority = 10;
  // Listed lowest priority first: resolve puts them in order.
  std::swap(defs[0], defs[1]);

  auto proposals = proposalsOf(tw);
  REQUIRE_FALSE(proposals.empty());
  for (const auto& message : proposals)
    CHECK(isVirtualVenue(message.venue_id));
}

TEST_CASE("proposals: a host never uses one slot for two types") {
  EncounterWorldOptions options;
  options.name = "type_a";
  auto tw = buildEncounterWorld(options);
  scheduleAll(tw, "open",
              {{"slot_0", {"leisure", "residence"}},
               {"slot_1", {"leisure", "residence"}}});
  addDef(tw, "type_b");
  tw.config.resolve(tw.world);

  auto proposals = proposalsOf(tw);
  REQUIRE_FALSE(proposals.empty());
  std::map<PersonId, std::set<int>> slots_by_host;
  for (const auto& message : proposals) {
    INFO("host " << message.host_id << " slot " << message.slot);
    CHECK(slots_by_host[message.host_id].insert(message.slot).second);
  }
}

TEST_CASE("proposals: one key per host and slot, never shared by two hosts") {
  auto options = fourFriends();
  options.people = 6;
  options.invites.count = 3;
  auto tw = buildEncounterWorld(options);
  scheduleAll(tw, "open",
              {{"morning", {"leisure", "residence"}},
               {"evening", {"leisure", "residence"}}});

  auto proposals = proposalsOf(tw);
  REQUIRE_FALSE(proposals.empty());
  std::map<std::pair<PersonId, int>, std::set<uint64_t>> keys_by_host_slot;
  std::map<uint64_t, std::set<PersonId>> hosts_by_key;
  for (const auto& message : proposals) {
    keys_by_host_slot[{message.host_id, message.slot}].insert(
        encounterKey(message));
    hosts_by_key[encounterKey(message)].insert(message.host_id);
  }
  for (const auto& [host_slot, keys] : keys_by_host_slot) CHECK(keys.size() == 1);
  for (const auto& [key, hosts] : hosts_by_key) CHECK(hosts.size() == 1);
}

TEST_CASE("proposals: a trigger only on rest days proposes only on rest days") {
  auto tw = buildEncounterWorld(fourFriends());
  scheduleAll(tw, "worker", {{"day", {"work", "residence"}}},
              {{"day", {"leisure", "residence"}}});

  CHECK(proposalsOf(tw, 0, /*day_type_idx=*/0).empty());
  CHECK(countPerHost(proposalsOf(tw, 0, /*day_type_idx=*/1)).size() == 4);
}
