#pragma once

// Shared world, schedule, step-driving and policy helpers for the coordinated
// encounter tests. Header-only and inline: every test file links into the one
// june_tests binary.

#include <deque>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "core/config.h"
#include "core/world_state.h"
#include "epidemiology/disease.h"
#include "epidemiology/policy.h"
#include "simulation/encounters/coordinated_encounter_manager.h"
#include "simulation/encounters/eligibility.h"
#include "test_utils.h"

// The manager's negotiation steps, one at a time; the simulator only ever
// calls negotiateDay.
namespace june {
struct CoordinatedEncounterManagerTestAccess {
  static void resetDaily(CoordinatedEncounterManager& cem) { cem.resetDaily(); }
  static void generateProposals(CoordinatedEncounterManager& cem, int day,
                                std::vector<EncounterProposal>& out,
                                int day_type_idx) {
    cem.generateProposals(day, out, day_type_idx);
  }
  static void processProposals(
      CoordinatedEncounterManager& cem,
      const std::vector<EncounterProposal>& in_proposals,
      const std::vector<EncounterProposal>& host_proposals,
      std::vector<EncounterReply>& out, int day_type_idx) {
    cem.processProposals(in_proposals, host_proposals, out, day_type_idx);
  }
  static void finalizeEncounters(CoordinatedEncounterManager& cem,
                                 const std::vector<EncounterReply>& replies,
                                 std::vector<CoordinatedEncounter>& out) {
    cem.finalizeEncounters(replies, out);
  }
};
}  // namespace june

namespace june::encounter_fixtures {

using Steps = CoordinatedEncounterManagerTestAccess;

// Activities: residence 0, work 1, leisure 2. Venue types: home 0, office 1,
// the encounter's venue type 2. Day types: workday 0, rest_day 1.
inline constexpr int kEncounterVenueTypeId = 2;
inline constexpr VenueId kFirstEncounterVenueId = 100;

using SlotList =
    std::vector<std::pair<std::string, std::vector<std::string>>>;

struct EncounterTestWorld {
  WorldState world;
  Config config;
  // People point into this: a deque, so appending moves no schedule.
  std::deque<ScheduleType> schedule_storage;
};

struct EncounterWorldOptions {
  int people = 2;
  int venues = 1;  // ids 100.., of venue_type
  std::string venue_type = "pub";
  std::string network = "friendships";  // empty: no network
  std::string name = "social";
  bool is_virtual = false;
  std::string virtual_matrix;
  std::vector<std::string> trigger = {"leisure"};
  InviteDistribution invites{DistributionType::FIXED, 1.0, 0.5, 1};
  double proposal_probability = 1.0;
  double acceptance_probability = 1.0;
};

// A virtual romantic encounter on the romantic_encounter matrix, no venues.
inline EncounterWorldOptions virtualOptions() {
  EncounterWorldOptions options;
  options.venues = 0;
  options.name = "romantic_encounters";
  options.is_virtual = true;
  options.virtual_matrix = "romantic_encounter";
  return options;
}

// Resolves config caches and the TimeSlot masks of schedule_storage. Call
// after any config/schedule change and before creating the manager.
inline void resolveTestWorld(EncounterTestWorld& tw) {
  tw.config.resolve(tw.world);

  static const std::vector<std::string> test_day_type_names = {"workday",
                                                               "rest_day"};
  for (auto& schedule : tw.schedule_storage) {
    auto resolveSlots = [&](std::vector<TimeSlot>& slots) {
      for (auto& slot : slots) {
        slot.allowed_activity_mask = 0;
        slot.allowed_activity_indices.clear();
        for (const auto& activity : slot.allowed_activities) {
          int activity_index = tw.world.getActivityIndex(activity);
          if (activity_index >= 0 && activity_index < 32) {
            slot.allowed_activity_mask |= (1u << activity_index);
            slot.allowed_activity_indices.push_back(
                static_cast<int16_t>(activity_index));
          }
        }
      }
    };
    for (auto& [day_type_name, slots] : schedule.slots_by_day_type) {
      resolveSlots(slots);
    }
    schedule.slots_by_day_type_idx.clear();
    for (const auto& name : test_day_type_names) {
      auto it = schedule.slots_by_day_type.find(name);
      schedule.slots_by_day_type_idx.push_back(
          it != schedule.slots_by_day_type.end() ? &it->second : nullptr);
    }
  }
}

// People 0..N-1, each with a home (venue id = person id) and, if there are
// venues, the first encounter venue. The network is a full mesh up to 10
// people, a chain beyond.
inline EncounterTestWorld buildEncounterWorld(
    const EncounterWorldOptions& options = {}) {
  EncounterTestWorld tw;

  tw.world.activity_names = {"residence", "work", "leisure"};
  tw.world.venue_type_names = {"home", "office", options.venue_type};
  tw.world.geo_level_names = {"city"};
  tw.world.person_property_names = {"age", "sex"};
  tw.world.encounter_type_names = {options.name};

  GeographicalUnit city;
  city.id = 0;
  city.name = "TestCity";
  city.level_id = 0;
  city.parent_id = -1;
  tw.world.geo_units.push_back(city);

  for (int venue_index = 0; venue_index < options.venues; ++venue_index) {
    Venue venue;
    venue.id = kFirstEncounterVenueId + venue_index;
    venue.type_id = kEncounterVenueTypeId;
    venue.geo_unit_id = 0;
    tw.world.venues.push_back(venue);
  }

  for (int person_index = 0; person_index < options.people; ++person_index) {
    Person& person = tw.world.people.emplace_back();
    person.id = person_index;
    person.age = 25.0f + person_index;
    person.sex = (person_index % 2 == 0) ? Sex::MALE : Sex::FEMALE;
    person.geo_unit_id = 0;
  }

  if (!options.network.empty()) {
    std::vector<std::pair<PersonId, PersonId>> pairs;
    if (options.people < 2) {
      // A registered network nobody belongs to.
    } else if (options.people <= 10) {
      for (int first = 0; first < options.people; ++first)
        for (int second = first + 1; second < options.people; ++second)
          pairs.push_back({first, second});
    } else {
      for (int first = 0; first < options.people - 1; ++first)
        pairs.push_back({first, first + 1});
    }
    TestWorldFactory::addNetwork(tw.world, options.network, pairs);
  }

  const int residence_activity_index = 0;
  const int home_type_id = 0;
  for (int person_index = 0; person_index < options.people; ++person_index) {
    Venue home;
    home.id = person_index;
    home.type_id = home_type_id;
    home.geo_unit_id = 0;
    home.is_residence = true;
    tw.world.venues.push_back(home);
  }

  for (auto& person : tw.world.people) {
    person.activity_meta_start =
        static_cast<uint32_t>(tw.world.activity_meta.size());
    person.activity_meta_count = options.venues > 0 ? 2 : 1;

    Person::ActivityMeta residence_meta;
    residence_meta.activity_index =
        static_cast<int16_t>(residence_activity_index);
    residence_meta.venue_start =
        static_cast<uint32_t>(tw.world.activity_venues.size());
    residence_meta.venue_count = 1;
    tw.world.activity_meta.push_back(residence_meta);
    tw.world.activity_venues.push_back({person.id, 0});

    if (options.venues > 0) {
      Person::ActivityMeta venue_meta;
      venue_meta.activity_index = static_cast<int16_t>(kEncounterVenueTypeId);
      venue_meta.venue_start =
          static_cast<uint32_t>(tw.world.activity_venues.size());
      venue_meta.venue_count = 1;
      tw.world.activity_meta.push_back(venue_meta);
      tw.world.activity_venues.push_back({kFirstEncounterVenueId, 0});
    }
  }

  tw.world.buildIndices();

  tw.config.coordinated_encounters.enabled = true;
  tw.config.simulation.random_seed = 42;

  CoordinatedEncounterDef def;
  def.name = options.name;
  def.enabled = true;
  def.network = options.network;
  def.trigger_slots = options.trigger;
  def.is_virtual = options.is_virtual;
  def.virtual_contact_matrix = options.virtual_matrix;
  def.proposal_probability = options.proposal_probability;
  def.invite_distribution = options.invites;
  def.acceptance_probability = options.acceptance_probability;
  if (!options.is_virtual) def.allowed_venues = {options.venue_type};
  tw.config.coordinated_encounters.encounters = {def};

  tw.config.contact_matrices.matrices["home"] = ContactMatrix();
  tw.config.contact_matrices.matrices["office"] = ContactMatrix();
  tw.config.contact_matrices.matrices[options.venue_type] = ContactMatrix();
  if (!options.virtual_matrix.empty())
    tw.config.contact_matrices.matrices[options.virtual_matrix] =
        ContactMatrix();

  tw.config.resolve(tw.world);
  return tw;
}

// The plan is a snapshot taken at resolve: re-resolve after editing a def.
inline void resolveEncounters(EncounterTestWorld& tw) {
  tw.config.coordinated_encounters.resolve(tw.world, tw.config.contact_matrices,
                                           tw.config.schedule);
}

inline TimeSlot allDaySlot(const std::string& name,
                           const std::vector<std::string>& activities) {
  TimeSlot slot;
  slot.name = name;
  slot.start = "00:00";
  slot.end = "23:59";
  slot.allowed_activities = activities;
  return slot;
}

// Gives one person a workday-only schedule.
inline ScheduleType& scheduleOne(EncounterTestWorld& tw, PersonId person_id,
                                 const std::string& schedule_name,
                                 const SlotList& workday_slots) {
  ScheduleType schedule;
  schedule.name = schedule_name;
  for (const auto& [slot_name, activities] : workday_slots)
    schedule.slots_by_day_type["workday"].push_back(
        allDaySlot(slot_name, activities));
  tw.schedule_storage.push_back(schedule);

  auto it = tw.world.person_index.find(person_id);
  if (it != tw.world.person_index.end())
    tw.world.people[it->second].cached_schedule_type_ =
        &tw.schedule_storage.back();

  resolveTestWorld(tw);
  return tw.schedule_storage.back();
}

// Gives everyone one schedule; rest days copy the workday unless given.
inline void scheduleAll(EncounterTestWorld& tw,
                        const std::string& schedule_name,
                        const SlotList& workday_slots,
                        const SlotList& rest_day_slots = {}) {
  ScheduleType schedule;
  schedule.name = schedule_name;
  for (const auto& [slot_name, activities] : workday_slots)
    schedule.slots_by_day_type["workday"].push_back(
        allDaySlot(slot_name, activities));
  const auto& rest_day = rest_day_slots.empty() ? workday_slots : rest_day_slots;
  for (const auto& [slot_name, activities] : rest_day)
    schedule.slots_by_day_type["rest_day"].push_back(
        allDaySlot(slot_name, activities));
  tw.schedule_storage.push_back(schedule);

  for (auto& person : tw.world.people)
    person.cached_schedule_type_ = &tw.schedule_storage.back();

  resolveTestWorld(tw);
}

// ---- rate_source: participation ----
// Test world activities: residence 0, work 1, leisure 2.
// Test day types: workday 0, rest_day 1.

// slots_per_day leisure slots on both day types, with these leisure rates.
inline ScheduleType makeLeisureSchedule(const std::string& name,
                                        int slots_per_day, double workday_rate,
                                        double rest_day_rate) {
  ScheduleType sched;
  sched.name = name;
  for (const char* day_type : {"workday", "rest_day"}) {
    for (int slot_idx = 0; slot_idx < slots_per_day; ++slot_idx) {
      sched.slots_by_day_type[day_type].push_back(allDaySlot(
          "slot_" + std::to_string(slot_idx), {"leisure", "residence"}));
    }
  }
  sched.participation_by_day_type_id = {{0.0, 0.0, workday_rate},
                                        {0.0, 0.0, rest_day_rate}};
  return sched;
}

// Encounter "social" with its rate read from participation.
inline EncounterTestWorld buildParticipationWorld(int num_people) {
  EncounterWorldOptions options;
  options.people = num_people;
  auto tw = buildEncounterWorld(options);
  auto& def = tw.config.coordinated_encounters.encounters[0];
  def.proposal_probability.reset();
  def.rate_from_participation = true;
  tw.config.resolve(tw.world);
  return tw;
}

// A single-row frequency group whose row matches everyone.
inline void installFrequencyGroup(EncounterTestWorld& tw,
                                  const std::string& group_name,
                                  double daily_probability) {
  FrequencyGroup group;
  group.name = group_name;
  group.csv_path = "";
  group.rate_column = "";
  group.rate_unit = "per_day";
  FrequencyRow row;
  row.criteria = {};
  row.daily_probability = daily_probability;
  group.rows.push_back(row);
  tw.config.coordinated_encounters.frequency_groups[group_name] = group;
}

// ---- Hand-built messages ----

inline EncounterProposal proposal(PersonId host, PersonId invitee,
                                  VenueId venue = kFirstEncounterVenueId,
                                  int venue_type_id = kEncounterVenueTypeId,
                                  int slot = 0, uint8_t encounter_type_id = 0) {
  EncounterProposal message;
  message.host_id = host;
  message.invitee_id = invitee;
  message.venue_id = venue;
  message.venue_type_id = venue_type_id;
  message.slot = slot;
  message.encounter_type_id = encounter_type_id;
  return message;
}

inline EncounterReply acceptedReply(PersonId host, PersonId invitee,
                                    VenueId venue = kFirstEncounterVenueId,
                                    int venue_type_id = kEncounterVenueTypeId,
                                    int slot = 0,
                                    uint8_t encounter_type_id = 0) {
  EncounterReply message;
  message.host_id = host;
  message.invitee_id = invitee;
  message.venue_id = venue;
  message.venue_type_id = venue_type_id;
  message.slot = slot;
  message.encounter_type_id = encounter_type_id;
  message.status = ReplyStatus::ACCEPTED;
  return message;
}

// ---- Driving a single-rank day ----

struct DayResult {
  std::vector<EncounterProposal> proposals;
  std::vector<EncounterReply> replies;
  std::vector<CoordinatedEncounter> finalised;
};

// One rank: every proposal is both incoming and the host's own.
inline DayResult runDay(CoordinatedEncounterManager& cem, int day = 0,
                        int day_type_idx = 0) {
  DayResult result;
  Steps::generateProposals(cem, day, result.proposals, day_type_idx);
  Steps::processProposals(cem, result.proposals, result.proposals,
                          result.replies, day_type_idx);
  Steps::finalizeEncounters(cem, result.replies, result.finalised);
  return result;
}

struct ReplyCounts {
  int accepted = 0;
  int not_found = 0;
  int dead = 0;
  int already_committed = 0;
  int schedule_conflict = 0;
  int declined = 0;
};

inline ReplyCounts statusOf(const std::vector<EncounterReply>& replies) {
  ReplyCounts counts;
  for (const auto& reply : replies) {
    switch (reply.status) {
      case ReplyStatus::ACCEPTED: ++counts.accepted; break;
      case ReplyStatus::REJECTED_NOT_FOUND: ++counts.not_found; break;
      case ReplyStatus::REJECTED_DEAD: ++counts.dead; break;
      case ReplyStatus::REJECTED_ALREADY_COMMITTED:
        ++counts.already_committed;
        break;
      case ReplyStatus::REJECTED_SCHEDULE_CONFLICT:
        ++counts.schedule_conflict;
        break;
      case ReplyStatus::REJECTED_DECLINED: ++counts.declined; break;
    }
  }
  return counts;
}

// ---- Injection and policies ----

// Everyone at home, no encounter.
inline std::vector<PersonLocation> initLocations(WorldState& world) {
  std::vector<PersonLocation> locations(world.people.size());
  int residence_index = world.getActivityIndex("residence");
  for (size_t person_index = 0; person_index < world.people.size();
       ++person_index) {
    locations[person_index].person_id = world.people[person_index].id;
    locations[person_index].venue_id = 0;
    locations[person_index].subset_index = 0;
    locations[person_index].activity_index =
        static_cast<int16_t>(residence_index);
    locations[person_index].encounter_type_id = 255;
  }
  return locations;
}

// An encounter type needing min_attendees, for tests that build an
// EncounterEligibility by hand. It must outlive every eligibility pointing at
// it.
inline EncounterType encounterTypeNeeding(int min_attendees) {
  EncounterType type;
  type.min_attendees = min_attendees;
  return type;
}

// Simulator::injectCoordinatedEncountersIntoSlot without a Simulator: pass 1
// is the production eligibility seam, then the production goingAhead decision
// with nothing exchanged, then the local injection stamp (no virtual-venue
// registration). Returns who was injected.
inline std::set<PersonId> simulateEncounterInjection(
    const std::vector<CoordinatedEncounter>& encounters, int time_slot,
    std::vector<PersonLocation>& locations, WorldState& world,
    const Config& config, PolicyManager* policy_manager, double current_time) {
  std::set<PersonId> injected;

  std::vector<CoordinatedEncounter> slot_agenda;
  for (const auto& encounter : encounters)
    if (encounter.slot == time_slot) slot_agenda.push_back(encounter);

  auto slot_encounters = june::encounters::computeLocalEligibility(
      slot_agenda, current_time, config.coordinated_encounters.plan(), world,
      locations, policy_manager);

  for (const auto& going : june::encounters::goingAhead(
           std::move(slot_encounters), {}, world)) {
    const auto& encounter = *going.encounter;
    for (size_t array_index : going.local_attendees) {
      locations[array_index].venue_id = encounter.venue_id;
      locations[array_index].encounter_type_id = encounter.encounter_type_id;
      injected.insert(world.people[array_index].id);
    }
  }
  return injected;
}

// A disease with the given symptom tags and one long-staged trajectory
// through them all, so a person can start in any stage.
inline std::unique_ptr<Disease> createMinimalDisease(
    const std::vector<std::string>& symptom_names) {
  std::vector<SymptomTag> tags;
  for (size_t tag_index = 0; tag_index < symptom_names.size(); ++tag_index) {
    SymptomTag tag;
    tag.name = symptom_names[tag_index];
    tag.value = static_cast<int>(tag_index);
    tag.id = static_cast<uint16_t>(tag_index);
    tags.push_back(tag);
  }

  DiseaseStageSettings settings;
  settings.fatality_stages = {};
  settings.recovered_stages = {};

  TransmissionParams transmission;
  OutcomeRates rates;

  TrajectoryDefinition all;
  all.selection_key = "all";
  for (const auto& name : symptom_names)
    all.stages.push_back({name, {"constant", {{"value", 1000.0}}}});

  return std::make_unique<Disease>("test_disease", tags, settings,
                                   std::vector<TrajectoryDefinition>{all},
                                   rates, transmission);
}

// Sends override_activity home for anyone showing trigger_symptom.
inline void addSymptomIsolationPolicy(PolicyManager& pm, WorldState& world,
                                      Disease& disease,
                                      const std::string& trigger_symptom,
                                      const std::string& override_activity,
                                      double compliance_rate = 1.0) {
  (void)world;
  SymptomPolicy policy;
  policy.name = "test_isolation";
  policy.trigger_symptoms = {trigger_symptom};
  policy.action.override_activities = {override_activity};
  policy.action.replacement_activity = "residence";
  policy.action.compliance_rate = compliance_rate;
  pm.addSymptomPolicy(policy);
  pm.resolveAll(disease);
}

// Sends every activity home during [start_time, end_time).
inline void addLockdownPolicy(
    PolicyManager& pm, WorldState& world, double start_time, double end_time,
    double compliance_rate = 1.0,
    const std::vector<ActivityExemption>& exemptions = {}) {
  TemporalPolicy policy;
  policy.name = "test_lockdown";
  policy.window.start_time = start_time;
  policy.window.end_time = end_time;
  policy.action.override_all = true;
  policy.action.replacement_activity = "residence";
  policy.action.replacement_activity_index =
      static_cast<int16_t>(world.getActivityIndex("residence"));
  policy.action.compliance_rate = compliance_rate;
  policy.action.exemptions = exemptions;
  pm.addTemporalPolicy(policy);
}

// Sends the named activities home, only at venue_types if non-empty.
// Resolving needs a Disease: the caller keeps the returned one alive.
inline std::unique_ptr<Disease> addVenueGatedPolicy(
    PolicyManager& pm, WorldState& world,
    const std::vector<std::string>& activities,
    const std::vector<std::string>& venue_types, double start_time,
    double end_time) {
  TemporalPolicy policy;
  policy.name = "close_pubs";
  policy.window.start_time = start_time;
  policy.window.end_time = end_time;
  policy.action.override_activities.insert(activities.begin(),
                                           activities.end());
  policy.action.override_venue_types.insert(venue_types.begin(),
                                            venue_types.end());
  policy.action.replacement_activity = "residence";
  policy.action.replacement_activity_index =
      static_cast<int16_t>(world.getActivityIndex("residence"));
  policy.action.compliance_rate = 1.0;
  pm.addTemporalPolicy(policy);
  auto disease = createMinimalDisease({"healthy"});
  pm.resolveAll(*disease);
  return disease;
}

}  // namespace june::encounter_fixtures
