#include "core/coordinated_encounter_config.h"

#include <algorithm>
#include <stdexcept>
#include <string>
#include <unordered_set>

#include "core/config.h"
#include "core/world_state.h"
#include "utils/deterministic_rng.h"

namespace june {

DistributionType parseDistributionType(const std::string& s) {
  if (s == "poisson") return DistributionType::POISSON;
  if (s == "binomial") return DistributionType::BINOMIAL;
  if (s == "fixed") return DistributionType::FIXED;
  throw std::runtime_error("Unknown distribution type: '" + s +
                           "'. Must be 'poisson', 'binomial', or 'fixed'.");
}

namespace {

std::string listNames(const std::vector<std::string>& names) {
  std::string listing;
  for (const auto& name : names) {
    if (!listing.empty()) listing += ", ";
    listing += name;
  }
  return listing;
}

// The parameter a distribution's type reads must be in range. The ones it does
// not read are ignored, as the sampler ignores them.
void checkDistribution(const InviteDistribution& dist,
                       const std::string& enc_name) {
  const char* parameter = dist.type == DistributionType::POISSON    ? "mean"
                          : dist.type == DistributionType::BINOMIAL ? "p"
                                                                    : "count";
  const std::string where =
      "Coordinated encounter '" + enc_name + "' " + parameter + " must be ";
  if (dist.type == DistributionType::POISSON) {
    if (!(dist.mean >= 0.0 && dist.mean <= kPoissonMaxMean))
      throw std::runtime_error(where + "in [0, " +
                               std::to_string(kPoissonMaxMean) + "], got " +
                               std::to_string(dist.mean));
  } else if (dist.type == DistributionType::BINOMIAL) {
    if (!(dist.p >= 0.0 && dist.p <= 1.0))
      throw std::runtime_error(where + "in [0, 1], got " +
                               std::to_string(dist.p));
  } else if (dist.count < 0) {
    throw std::runtime_error(where + "0 or more, got " +
                             std::to_string(dist.count));
  }
}

// Written so that NaN fails too.
void checkProbability(double probability, const std::string& enc_name,
                      const std::string& parameter) {
  if (!(probability >= 0.0 && probability <= 1.0))
    throw std::runtime_error("Coordinated encounter '" + enc_name + "' " +
                             parameter + " must be in [0, 1], got " +
                             std::to_string(probability));
}

}  // namespace

// Exactly one rate source: proposal_probability, a rate-bearing (csv)
// frequency_group, or rate_source: participation. A budget-only group is not a
// rate source: it only adds the shared daily budget. Throws unless there is
// exactly one.
ProposalRateSource rateSourceOf(
    const CoordinatedEncounterDef& enc,
    const std::unordered_map<std::string, FrequencyGroup>& frequency_groups) {
  const std::string where = "Coordinated encounter '" + enc.name + "' ";
  bool group_has_rate = false;
  if (enc.frequency_group.has_value()) {
    auto group = frequency_groups.find(*enc.frequency_group);
    if (group == frequency_groups.end())
      throw std::runtime_error(where + "references unknown frequency_group '" +
                               *enc.frequency_group +
                               "' (not declared in frequency_groups block)");
    group_has_rate = !group->second.budget_only;
  }

  if (enc.rate_from_participation && enc.trigger_slots.size() != 1)
    throw std::runtime_error(
        where +
        "uses rate_source: participation, so it needs exactly one "
        "trigger_slots entry (the activity whose participation rate is "
        "read); got " +
        std::to_string(enc.trigger_slots.size()));

  if (enc.rate_from_participation && group_has_rate)
    throw std::runtime_error(
        where + "uses rate_source: participation but joins frequency_group '" +
        *enc.frequency_group +
        "', which has a csv rate. Such an encounter may only join a "
        "budget-only group (no csv).");

  const int rate_sources =
      static_cast<int>(enc.proposal_probability.has_value()) +
      static_cast<int>(group_has_rate) +
      static_cast<int>(enc.rate_from_participation);
  if (rate_sources > 1)
    throw std::runtime_error(
        where +
        "declares more than one rate source; specify exactly one of "
        "'proposal_probability', a csv 'frequency_group' or "
        "'rate_source: participation'.");
  if (rate_sources == 0)
    throw std::runtime_error(
        where +
        "missing rate source: specify one of 'proposal_probability', a "
        "csv 'frequency_group' or 'rate_source: participation' (a "
        "budget-only frequency_group is not a rate source).");
  if (enc.rate_from_participation) return ProposalRateSource::Participation;
  if (group_has_rate) return ProposalRateSource::FrequencyGroup;
  return ProposalRateSource::Probability;
}

namespace {

// The defs in the order the plan takes them: lowest priority number first,
// equal priorities as listed.
std::vector<const CoordinatedEncounterDef*> inPriorityOrder(
    const std::vector<CoordinatedEncounterDef>& defs) {
  std::vector<const CoordinatedEncounterDef*> ordered;
  ordered.reserve(defs.size());
  for (const CoordinatedEncounterDef& def : defs) ordered.push_back(&def);
  std::stable_sort(ordered.begin(), ordered.end(),
                   [](const CoordinatedEncounterDef* first,
                      const CoordinatedEncounterDef* second) {
                     return first->priority < second->priority;
                   });
  return ordered;
}

// The loader checks the cells it reads; this holds groups built in code to the
// same range. Sorted, so the first error reported is the same on every build.
void checkGroupRates(
    const std::unordered_map<std::string, FrequencyGroup>& frequency_groups) {
  std::vector<std::string> names;
  for (const auto& [name, group] : frequency_groups) names.push_back(name);
  std::sort(names.begin(), names.end());
  for (const std::string& name : names) {
    int row_num = 0;
    for (const FrequencyRow& row : frequency_groups.at(name).rows) {
      ++row_num;
      // Written so that NaN fails too.
      if (!(row.daily_probability >= 0.0 && row.daily_probability <= 1.0))
        throw std::runtime_error("frequency_group '" + name + "' row " +
                                 std::to_string(row_num) +
                                 " daily probability must be in [0, 1], got " +
                                 std::to_string(row.daily_probability));
    }
  }
}

// Checks that need nothing but the defs and groups, so they hold whether or not
// the feature is switched on.
void checkDefs(
    const std::vector<const CoordinatedEncounterDef*>& ordered_defs,
    const std::unordered_map<std::string, FrequencyGroup>& frequency_groups) {
  checkGroupRates(frequency_groups);
  // The name keys the encounter type id an invitee uses to find the def a
  // proposal came from, so two defs sharing a name would be indistinguishable.
  std::unordered_set<std::string> seen_names;
  for (const CoordinatedEncounterDef* def : ordered_defs) {
    const CoordinatedEncounterDef& enc = *def;
    checkDistribution(enc.invite_distribution, enc.name);
    rateSourceOf(enc, frequency_groups);
    if (enc.proposal_probability.has_value())
      checkProbability(*enc.proposal_probability, enc.name,
                       "proposal_probability");
    checkProbability(enc.acceptance_probability, enc.name,
                     "acceptance_probability");
    checkDistribution(enc.daily_max_distribution, enc.name);
    if (enc.min_attendees < 1)
      throw std::runtime_error(
          "coordinated encounter '" + enc.name + "': min_attendees " +
          std::to_string(enc.min_attendees) + " is below 1");
    if (!seen_names.insert(enc.name).second)
      throw std::runtime_error("duplicate coordinated encounter name '" +
                               enc.name + "'");
  }
}

// An encounter with rate_source: participation reads its host's
// participation rate for the trigger activity. A day type whose slots offer
// the trigger (allowed or coordinated-only) but which has no participation
// row for it would silently read 0, so fail loud. An explicit 0.0 is fine.
// Temporary schedules have no day types and are skipped, as are encounters
// that are switched off.
void checkParticipationRows(const CoordinatedEncounterDef& enc,
                            const EncounterType& type,
                            const ScheduleConfig& schedule) {
  if (!enc.enabled || type.rate_source != ProposalRateSource::Participation)
    return;
  const std::string& trigger = enc.trigger_slots.front();
  auto lists = [&](const std::vector<std::string>& names) {
    return std::find(names.begin(), names.end(), trigger) != names.end();
  };
  auto offers = [&](const TimeSlot& slot) {
    return lists(slot.allowed_activities) ||
           lists(slot.coordinated_only_activities);
  };
  for (const auto& sched_type : schedule.schedule_types) {
    if (sched_type.is_temporary) continue;
    for (const auto& [day_type, slots] : sched_type.slots_by_day_type) {
      if (std::none_of(slots.begin(), slots.end(), offers)) continue;
      auto row = sched_type.participation_by_day_type.find(day_type);
      if (row == sched_type.participation_by_day_type.end() ||
          row->second.count(trigger) == 0) {
        throw std::runtime_error(
            "coordinated encounter '" + enc.name +
            "' uses rate_source: participation, but schedule '" +
            sched_type.name + "' offers '" + trigger + "' on day type '" +
            day_type + "' with no participation rate for it. Add '" + trigger +
            "' to that day type's participation (0.0 is allowed).");
      }
    }
  }
}

// The trip a def's invitees take: its hop_schedule resolved to a temporary
// schedule. A hop_schedule that cannot be hopped onto would leave invitees at
// home after the visit, silently, so it stops the load. (A temporary schedule
// with no flat_slots is already rejected when schedules resolve.)
std::optional<VisitHop> visitHopOf(
    const CoordinatedEncounterDef& enc,
    const std::vector<int16_t>& trigger_activity_indices,
    const ScheduleConfig& schedule) {
  if (enc.hop_schedule.empty()) return std::nullopt;
  const std::string where = "coordinated_encounters.yaml: encounter '" +
                            enc.name + "' hop_schedule '" + enc.hop_schedule +
                            "'";
  const auto found = std::find_if(
      schedule.schedule_types.begin(), schedule.schedule_types.end(),
      [&](const ScheduleType& t) { return t.name == enc.hop_schedule; });
  if (found == schedule.schedule_types.end())
    throw std::runtime_error(where + " is not a schedule type");
  if (!found->is_temporary)
    throw std::runtime_error(where + " is not a temporary schedule");
  VisitHop hop;
  hop.schedule_idx =
      static_cast<int16_t>(found - schedule.schedule_types.begin());
  hop.return_schedule_idx = found->return_schedule_idx;
  hop.trigger_activity_idx = trigger_activity_indices.empty()
                                 ? int16_t{-1}
                                 : trigger_activity_indices.front();
  hop.trip_length = schedule.tripLength(hop.schedule_idx);
  return hop;
}

// A day's slots must fit one 64-bit SlotMask. Only an encounter that runs needs
// it.
void checkSlotsPerDay(const CoordinatedEncounterConfig& config,
                      const ScheduleConfig& schedule) {
  if (std::none_of(config.encounters.begin(), config.encounters.end(),
                   [](const auto& enc) { return enc.enabled; }))
    return;
  for (const auto& sched : schedule.schedule_types) {
    for (const auto& [day_type, slots] : sched.slots_by_day_type) {
      if (slots.size() > static_cast<size_t>(kMaxSlotsPerDay))
        throw std::runtime_error(
            "coordinated encounters: schedule '" + sched.name + "' has " +
            std::to_string(slots.size()) + " slots on day type '" + day_type +
            "'; at most " + std::to_string(kMaxSlotsPerDay) + " are supported");
    }
  }
}

// Every def's name joins the registry, even with encounters off: a follow
// rule's encounter_type may name one, and follows run either way. In
// priority order, as a new name's position is its type id in the output.
void registerTypeNames(
    WorldState& world,
    const std::vector<const CoordinatedEncounterDef*>& ordered_defs) {
  for (const CoordinatedEncounterDef* def : ordered_defs) {
    if (std::find(world.encounter_type_names.begin(),
                  world.encounter_type_names.end(),
                  def->name) == world.encounter_type_names.end()) {
      world.encounter_type_names.push_back(def->name);
    }
  }
}

// Frequency-group CSVs are read before the world exists, so their filter
// rows are checked here. Sorted, so the first error reported is the same
// on every build; the plan numbers groups in this order. A person's
// matching row is worked out once and kept (ProposalGenerator),
// so a filter whose answer changes with the day is refused.
std::vector<PlannedGroup> planGroups(
    const std::unordered_map<std::string, FrequencyGroup>& frequency_groups,
    const WorldState& world) {
  std::vector<PlannedGroup> groups;
  for (const auto& [name, group] : frequency_groups)
    groups.push_back({name, group.budget_only, hash_name(name)});
  std::sort(groups.begin(), groups.end(),
            [](const PlannedGroup& a, const PlannedGroup& b) {
              return a.name < b.name;
            });
  for (PlannedGroup& planned : groups) {
    planned.rows = frequency_groups.at(planned.name).rows;
    int row_num = 0;
    for (FrequencyRow& row : planned.rows) {
      ++row_num;
      for (SelectionCriterion& c : row.criteria) {
        c.resolveFixedOrThrow(world, "frequency_group '" + planned.name +
                                         "' row " + std::to_string(row_num));
      }
    }
  }
  return groups;
}

// registerTypeNames put the name in the registry, so the only way this
// lookup can fail is the registry outgrowing the uint8_t id: 255 is
// kDefaultEncounterTypeId and kUnknownVenueTypeId, so an index at or past
// it would alias onto "no encounter type" and silently lose the def its
// trigger activities, its min_attendees and its contact matrix.
uint8_t typeIdOf(const CoordinatedEncounterDef& enc, const WorldState& world) {
  const int encounter_type_index = world.getEncounterTypeIndex(enc.name);
  if (encounter_type_index < 0 || encounter_type_index >= 255) {
    throw std::runtime_error("coordinated encounters: encounter type '" +
                             enc.name + "' resolved to index " +
                             std::to_string(encounter_type_index) +
                             "; the encounter type registry holds " +
                             std::to_string(world.encounter_type_names.size()) +
                             " names and is capped at 255");
  }
  return static_cast<uint8_t>(encounter_type_index);
}

std::string whereIn(const CoordinatedEncounterDef& enc) {
  return "coordinated_encounters.yaml: encounter '" + enc.name + "' ";
}

// trigger_slots as activity indices, in order, and as a mask.
void resolveTriggers(const CoordinatedEncounterDef& enc,
                     const WorldState& world, EncounterType& type) {
  for (const auto& slot_name : enc.trigger_slots) {
    const int activity = world.getActivityIndex(slot_name);
    if (activity < 0) {
      throw std::runtime_error(
          whereIn(enc) + "trigger_slots names '" + slot_name +
          "', which is not an activity in this world. Activities: " +
          listNames(world.activity_names));
    }
    type.trigger_mask |= ActivityMask(1) << activity;
    type.trigger_activity_indices.push_back(static_cast<int16_t>(activity));
  }
}

// allowed_venues as venue type ids, in config order. Every name must exist;
// a virtual encounter keeps none, as it meets at no venue.
std::vector<int> venueTypeIds(const CoordinatedEncounterDef& enc,
                              const WorldState& world) {
  std::vector<int> venue_type_ids;
  for (const auto& vname : enc.allowed_venues) {
    const int venue_type = world.getVenueTypeIndex(vname);
    if (venue_type < 0) {
      throw std::runtime_error(
          whereIn(enc) + "allowed_venues names '" + vname +
          "', which is not a venue type in this world. Venue types: " +
          listNames(world.venue_type_names));
    }
    if (!enc.is_virtual) venue_type_ids.push_back(venue_type);
  }
  return venue_type_ids;
}

// Looked up from the static network registry.
int networkIndexOf(const CoordinatedEncounterDef& enc,
                   const WorldState& world) {
  const int network_idx = world.getNetworkTypeIndex(enc.network);
  if (network_idx < 0) {
    throw std::runtime_error(whereIn(enc) + "network '" + enc.network +
                             "' is not a network in this world. Networks: " +
                             listNames(world.network_names));
  }
  return network_idx;
}

// The matrix a virtual encounter mixes under: its virtual_contact_matrix,
// else its own name. One that names no matrix is a config error. Empty for a
// physical encounter.
std::string virtualMatrixOf(const CoordinatedEncounterDef& enc,
                            const ContactMatrixConfig& contact_matrices) {
  if (!enc.is_virtual) return "";
  if (enc.virtual_contact_matrix.empty()) return enc.name;
  if (!contact_matrices.hasMatrixNamed(enc.virtual_contact_matrix)) {
    throw std::runtime_error(
        "coordinated encounter '" + enc.name + "': virtual_contact_matrix '" +
        enc.virtual_contact_matrix + "' names no contact matrix");
  }
  return enc.virtual_contact_matrix;
}

// One def, every name it uses turned into an index. rng_stream is left to
// the caller, which numbers the switched-on types.
EncounterType resolveType(
    const CoordinatedEncounterDef& enc, const WorldState& world,
    const std::vector<PlannedGroup>& groups,
    const std::unordered_map<std::string, FrequencyGroup>& frequency_groups,
    const ContactMatrixConfig& contact_matrices,
    const ScheduleConfig& schedule) {
  EncounterType type;
  type.name = enc.name;
  type.type_id = typeIdOf(enc, world);
  resolveTriggers(enc, world, type);

  type.rate_source = rateSourceOf(enc, frequency_groups);
  type.proposal_probability = enc.proposal_probability.value_or(0.0);
  if (type.rate_source == ProposalRateSource::Participation)
    type.participation_rng_key = hash_name("participation:" + enc.name);
  type.acceptance_probability = enc.acceptance_probability;
  type.min_attendees = enc.min_attendees;
  type.priority = enc.priority;
  type.invite_distribution = enc.invite_distribution;
  type.invites_exactly_one =
      enc.invite_distribution.type == DistributionType::FIXED &&
      enc.invite_distribution.count <= 1;
  type.daily_max_distribution = enc.daily_max_distribution;
  if (enc.frequency_group.has_value()) {
    for (size_t g = 0; g < groups.size(); ++g)
      if (groups[g].name == *enc.frequency_group)
        type.group = static_cast<int>(g);
  }

  type.visit_hop = visitHopOf(enc, type.trigger_activity_indices, schedule);
  checkParticipationRows(enc, type, schedule);
  type.venue_type_ids = venueTypeIds(enc, world);
  type.network_idx = networkIndexOf(enc, world);
  type.is_virtual = enc.is_virtual;
  type.virtual_matrix_name = virtualMatrixOf(enc, contact_matrices);
  return type;
}

}  // namespace

void CoordinatedEncounterConfig::resolve(
    WorldState& world, const ContactMatrixConfig& contact_matrices,
    const ScheduleConfig& schedule) {
  plan_ = EncounterPlan();
  const std::vector<const CoordinatedEncounterDef*> ordered_defs =
      inPriorityOrder(encounters);
  checkDefs(ordered_defs, frequency_groups);
  registerTypeNames(world, ordered_defs);
  if (!enabled) return;
  checkSlotsPerDay(*this, schedule);
  std::vector<PlannedGroup> groups = planGroups(frequency_groups, world);

  std::vector<EncounterType> types;
  std::vector<int16_t> switched_off_visit_schedules;
  std::vector<VirtualEncounterMatrix> switched_off_virtual_matrices;
  uint64_t rng_stream = 0;
  for (const CoordinatedEncounterDef* def : ordered_defs) {
    EncounterType type = resolveType(*def, world, groups, frequency_groups,
                                     contact_matrices, schedule);
    // A switched-off def is checked like any other but stays out of the
    // plan, so nothing downstream filters on it. Its hop schedule still
    // counts as a visit: a resumed checkpoint may hold someone mid-trip.
    if (def->enabled) {
      type.rng_stream = rng_stream++;
      types.push_back(std::move(type));
    } else {
      if (type.visit_hop)
        switched_off_visit_schedules.push_back(type.visit_hop->schedule_idx);
      // A follow rule may still tag followers with this id at a virtual
      // venue, so its matrix must resolve.
      if (type.is_virtual)
        switched_off_virtual_matrices.push_back(
            {type.type_id, type.virtual_matrix_name});
    }
  }

  // One type per id, so every reader keyed on the id agrees on its type. The
  // id comes from the name, and checkDefs refused repeated names.
  plan_ = EncounterPlan(std::move(types), std::move(groups),
                        switched_off_visit_schedules,
                        std::move(switched_off_virtual_matrices));
}

}  // namespace june
