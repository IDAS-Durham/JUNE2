// Encounter rates: how often a host proposes. Frequency groups cap a person to
// one proposal per group and day; rate_source participation reads the rate
// from the host's schedule.

#include <cmath>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "doctest.h"
#include "encounters/encounter_fixtures.h"

using namespace june;
using namespace june::encounter_fixtures;

namespace {

std::set<PersonId> hostsOnDay(const EncounterTestWorld& tw, int day,
                              int day_type_idx) {
  const auto generated = makeGenerator(tw).generate(day, day_type_idx);
  std::set<PersonId> hosts;
  for (const auto& p : generated.proposals) hosts.insert(p.host_id);
  return hosts;
}

std::vector<EncounterProposal> proposalsOnDayZero(EncounterTestWorld& tw) {
  resolveEncounters(tw);
  return makeGenerator(tw).generate(0, 0).proposals;
}

// Four people, one all-day leisure slot, encounter "type_a" in group "G".
// Call tw.config.resolve after further changes.
EncounterTestWorld groupedWorld(double daily_probability,
                                const SlotList& slots = {
                                    {"all_day", {"leisure", "residence"}}}) {
  EncounterWorldOptions options;
  options.people = 4;
  options.name = "type_a";
  auto tw = buildEncounterWorld(options);
  scheduleAll(tw, "open", slots);
  auto& def = tw.config.coordinated_encounters.encounters[0];
  def.frequency_group = "G";
  def.proposal_probability.reset();
  installFrequencyGroup(tw, "G", daily_probability);
  return tw;
}

// Adds a copy of the first def under a new name.
CoordinatedEncounterDef& addSecondType(EncounterTestWorld& tw,
                                       const std::string& name) {
  tw.world.encounter_type_names.push_back(name);
  auto& encounters = tw.config.coordinated_encounters.encounters;
  CoordinatedEncounterDef copy = encounters[0];
  copy.name = name;
  encounters.push_back(copy);
  return encounters.back();
}

// Gives person i schedule schedule_of(i).
void assignSchedules(EncounterTestWorld& tw,
                     const std::vector<ScheduleType>& schedules,
                     const std::function<size_t(PersonId)>& schedule_of) {
  tw.schedule_storage.clear();
  for (const auto& sched : schedules) tw.schedule_storage.push_back(sched);
  for (auto& person : tw.world.people) {
    person.cached_schedule_type_ = &tw.schedule_storage[schedule_of(person.id)];
  }
  resolveTestWorld(tw);
}

void addBudgetOnlyGroup(EncounterTestWorld& tw) {
  FrequencyGroup group;
  group.name = "budget";
  group.budget_only = true;
  tw.config.coordinated_encounters.frequency_groups["budget"] = group;
}

}  // namespace

// ---- Frequency groups ----

TEST_CASE("rates: two types sharing a group give one proposal per host") {
  auto tw = groupedWorld(1.0);
  addSecondType(tw, "type_b");
  tw.config.resolve(tw.world);

  std::map<PersonId, int> proposals_per_host;
  for (const auto& p : proposalsOnDayZero(tw)) proposals_per_host[p.host_id]++;

  REQUIRE_FALSE(proposals_per_host.empty());
  for (const auto& [host, count] : proposals_per_host) {
    INFO("host " << host);
    CHECK(count == 1);
  }
}

TEST_CASE("rates: group daily_probability 0 gives no proposals") {
  auto tw = groupedWorld(0.0);
  tw.config.resolve(tw.world);
  CHECK(proposalsOnDayZero(tw).empty());
}

TEST_CASE("rates: group budget resets across days") {
  auto tw = groupedWorld(1.0);
  tw.config.resolve(tw.world);
  resolveEncounters(tw);
  const ProposalGenerator generator = makeGenerator(tw);

  const auto day0 = generator.generate(/*current_day=*/0, 0).proposals;
  const auto day1 = generator.generate(/*current_day=*/1, 0).proposals;

  std::set<PersonId> hosts_day0, hosts_day1;
  for (const auto& p : day0) hosts_day0.insert(p.host_id);
  for (const auto& p : day1) hosts_day1.insert(p.host_id);
  REQUIRE_FALSE(hosts_day0.empty());
  CHECK(hosts_day0 == hosts_day1);
}

TEST_CASE("rates: group counts record each roll, hit and proposal block") {
  // A daily rate of 1 for people 0 and 1; the rest match no row.
  auto tw = groupedWorld(1.0);
  SelectionCriterion under_27;
  under_27.property_path = "age";
  under_27.operator_type = "<";
  under_27.value = 27;
  tw.config.coordinated_encounters.frequency_groups["G"].rows[0].criteria = {
      under_27};
  // Both types share the group's one roll and one budget.
  addSecondType(tw, "type_b");
  tw.config.resolve(tw.world);
  resolveEncounters(tw);

  auto counts_on_day_zero = [&] {
    const auto generated = makeGenerator(tw).generate(0, 0);
    REQUIRE(generated.group_counts.size() == 1);
    return generated.group_counts[0];
  };

  SUBCASE("hits emit, misses are still counted") {
    const auto counts = counts_on_day_zero();
    CHECK(counts.persons_evaluated == 4);
    CHECK(counts.budget_hits == 2);
    CHECK(counts.encounters_emitted == 2);
    CHECK(counts.sum_daily_p == doctest::Approx(2.0));
  }
  SUBCASE("a hit without a free slot emits nothing") {
    scheduleAll(tw, "busy", {{"all_day", {"work"}}});
    resolveEncounters(tw);
    const auto counts = counts_on_day_zero();
    CHECK(counts.persons_evaluated == 4);
    CHECK(counts.budget_hits == 2);
    CHECK(counts.encounters_emitted == 0);
  }
}

TEST_CASE("rates: an ungrouped type does not share the group budget") {
  // Two slots, so slot use does not confound the group cap.
  auto tw = groupedWorld(1.0, {{"slot_a", {"leisure", "residence"}},
                               {"slot_b", {"leisure", "residence"}}});
  auto& type_b = addSecondType(tw, "type_b");
  type_b.frequency_group = std::nullopt;
  type_b.proposal_probability = 1.0;
  tw.config.resolve(tw.world);

  std::map<PersonId, std::set<uint8_t>> types_per_host;
  for (const auto& p : proposalsOnDayZero(tw)) {
    types_per_host[p.host_id].insert(p.encounter_type_id);
  }
  bool any_host_has_both = false;
  for (const auto& [host, types] : types_per_host) {
    if (types.size() == 2) any_host_has_both = true;
  }
  CHECK(any_host_has_both);
}

TEST_CASE("rates: a group row matched past row 65535 still sets the rate") {
  auto tw = groupedWorld(1.0);
  SelectionCriterion nobody;
  nobody.property_path = "age";
  nobody.operator_type = ">=";
  nobody.value = 1000;
  auto& rows = tw.config.coordinated_encounters.frequency_groups["G"].rows;
  const FrequencyRow everyone = rows[0];
  FrequencyRow unmatched;
  unmatched.criteria = {nobody};
  unmatched.daily_probability = 0.0;
  rows.assign(70000, unmatched);
  rows.push_back(everyone);
  tw.config.resolve(tw.world);

  CHECK_FALSE(proposalsOnDayZero(tw).empty());
}

// ---- rate_source: participation ----
// Rolled once per (host, day, encounter) on a stream keyed by the encounter's
// name, at participation[day_type][trigger].

TEST_CASE("rates: participation rate 1 proposes, rate 0 does not") {
  auto tw = buildParticipationWorld(4);
  assignSchedules(tw,
                  {makeLeisureSchedule("on", 1, 1.0, 1.0),
                   makeLeisureSchedule("off", 1, 0.0, 0.0)},
                  [](PersonId id) { return id < 2 ? 0u : 1u; });

  CHECK(hostsOnDay(tw, 0, 0) == std::set<PersonId>{0, 1});
}

TEST_CASE("rates: participation is read from today's day type") {
  auto tw = buildParticipationWorld(4);
  assignSchedules(tw, {makeLeisureSchedule("weekend", 1, 0.0, 1.0)},
                  [](PersonId) { return 0u; });

  CHECK(hostsOnDay(tw, 0, /*workday*/ 0).empty());
  CHECK(hostsOnDay(tw, 0, /*rest_day*/ 1).size() == 4);
}

TEST_CASE("rates: more valid slots do not mean more participation chances") {
  auto one_slot = buildParticipationWorld(10);
  assignSchedules(one_slot, {makeLeisureSchedule("s", 1, 0.5, 0.5)},
                  [](PersonId) { return 0u; });
  auto four_slots = buildParticipationWorld(10);
  assignSchedules(four_slots, {makeLeisureSchedule("s", 4, 0.5, 0.5)},
                  [](PersonId) { return 0u; });

  bool any_host = false, any_idle = false;
  for (int day = 0; day < 5; ++day) {
    const auto hosts = hostsOnDay(one_slot, day, 0);
    CHECK(hosts == hostsOnDay(four_slots, day, 0));
    any_host = any_host || !hosts.empty();
    any_idle = any_idle || hosts.size() < 10;
  }
  CHECK(any_host);
  CHECK(any_idle);
}

TEST_CASE("rates: each schedule and day type sets its own participation rate") {
  // Under 100 people: home venue ids (= person ids) would otherwise collide
  // with the pub's id 100.
  constexpr int kPeople = 90;
  constexpr int kDays = 200;
  auto tw = buildParticipationWorld(kPeople);
  assignSchedules(tw,
                  {makeLeisureSchedule("standard_worker", 2, 0.01, 0.05),
                   makeLeisureSchedule("merchant", 2, 0.107, 0.3)},
                  [](PersonId id) { return id % 2 == 0 ? 0u : 1u; });

  // [schedule][day_type] -> host-days
  long hits[2][2] = {{0, 0}, {0, 0}};
  for (int day = 0; day < kDays; ++day) {
    for (int day_type = 0; day_type < 2; ++day_type) {
      for (PersonId host : hostsOnDay(tw, day, day_type)) {
        hits[host % 2 == 0 ? 0 : 1][day_type]++;
      }
    }
  }
  const double rates[2][2] = {{0.01, 0.05}, {0.107, 0.3}};
  const double trials = (kPeople / 2) * kDays;
  for (int sched = 0; sched < 2; ++sched) {
    for (int day_type = 0; day_type < 2; ++day_type) {
      const double rate = rates[sched][day_type];
      const double sd = std::sqrt(trials * rate * (1 - rate));
      INFO("schedule " << sched << " day type " << day_type);
      CHECK(std::abs(hits[sched][day_type] - trials * rate) < 5 * sd);
    }
  }
}

TEST_CASE("rates: budget-only group shares one budget without a group roll") {
  auto tw = buildParticipationWorld(4);
  tw.config.coordinated_encounters.encounters[0].frequency_group = "budget";
  addSecondType(tw, "social_b");
  addBudgetOnlyGroup(tw);

  SUBCASE("both hit: one proposal per host") {
    assignSchedules(tw, {makeLeisureSchedule("s", 2, 1.0, 1.0)},
                    [](PersonId) { return 0u; });
    std::map<PersonId, int> per_host;
    for (const auto& p : proposalsOnDayZero(tw)) per_host[p.host_id]++;
    CHECK(per_host.size() == 4);
    for (const auto& [host, count] : per_host) CHECK(count == 1);
  }

  SUBCASE("a miss claims no budget") {
    // First member (leisure) has rate 0; second (work) still proposes.
    tw.config.coordinated_encounters.encounters[1].trigger_slots = {"work"};
    ScheduleType sched = makeLeisureSchedule("s", 1, 0.0, 0.0);
    TimeSlot work_slot = sched.slots_by_day_type["workday"].front();
    work_slot.allowed_activities = {"work"};
    sched.slots_by_day_type["workday"].push_back(work_slot);
    sched.participation_by_day_type_id = {{0.0, 1.0, 0.0}, {0.0, 1.0, 0.0}};
    assignSchedules(tw, {sched}, [](PersonId) { return 0u; });
    const auto proposals = proposalsOnDayZero(tw);
    REQUIRE(proposals.size() == 4);
    for (const auto& p : proposals) {
      CHECK(p.encounter_type_id ==
            tw.config.coordinated_encounters.plan().types()[1].type_id);
    }
  }
}

TEST_CASE("rates: proposal_probability in a budget-only group still rolls") {
  EncounterWorldOptions options;
  options.people = 4;
  options.proposal_probability = 0.0;
  auto tw = buildEncounterWorld(options);
  tw.config.coordinated_encounters.encounters[0].frequency_group = "budget";
  addBudgetOnlyGroup(tw);
  scheduleAll(tw, "open", {{"all_day", {"leisure", "residence"}}});

  CHECK(hostsOnDay(tw, 0, 0).empty());
}

TEST_CASE("rates: the participation roll is keyed by name, not def order") {
  auto tw = buildParticipationWorld(10);
  tw.world.encounter_type_names.push_back("other");
  CoordinatedEncounterDef other =
      tw.config.coordinated_encounters.encounters[0];
  other.name = "other";
  other.trigger_slots = {"work"};  // never valid here: proposes nothing
  assignSchedules(tw, {makeLeisureSchedule("s", 1, 0.5, 0.5)},
                  [](PersonId) { return 0u; });
  const auto alone = hostsOnDay(tw, 3, 0);

  auto& encounters = tw.config.coordinated_encounters.encounters;
  encounters.insert(encounters.begin(), other);
  tw.config.resolve(tw.world);
  CHECK(hostsOnDay(tw, 3, 0) == alone);
}
