#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "core/encounter_plan.h"
#include "core/selection_criterion.h"
#include "core/types.h"

namespace june {

struct ContactMatrixConfig;
struct ScheduleConfig;
struct WorldState;

// =============================================================================
// Coordinated Encounters Configuration
// =============================================================================

// A host's slots for one day are tracked in a 64-bit mask, so a day with more
// slots than this is refused when encounters resolve.
inline constexpr int kMaxSlotsPerDay = 64;

struct CoordinatedEncounterDef {
  std::string name;
  std::string network;
  std::vector<std::string> trigger_slots;   // e.g., ["leisure", "social"]
  std::vector<std::string> allowed_venues;  // e.g., ["pub", "restaurant"]

  // General Settings
  bool enabled = true;
  // Lower goes first; equal priorities go in the order the defs are listed.
  int priority = 0;

  // Per-type daily budget: max encounters of this type per person per day
  // Sampled from distribution, clamped to [0, available_trigger_slots]
  InviteDistribution daily_max_distribution;  // defaults: type="fixed", count=1

  // Probabilities. proposal_probability is one of the three rate sources;
  // unset when another source supplies the rate. The three rate-source
  // fields are input only: the plan carries the resolved rate source.
  std::optional<double> proposal_probability;
  InviteDistribution invite_distribution;
  double acceptance_probability = 1.0;

  // Optional: name of a frequency group. A csv group supplies this
  // encounter's per-person daily proposal rate (in place of
  // proposal_probability); encounters sharing it share ONE roll per person
  // per day, so their total realised rate sums to the CSV value. A
  // budget-only group (no csv) only caps its members at one encounter per
  // person per day; the rate comes from elsewhere.
  std::optional<std::string> frequency_group;

  // `rate_source: participation`: the host's proposal rate is its current
  // schedule's participation rate for the (single) trigger activity on
  // today's day type, rolled once per host per day. Excludes
  // proposal_probability and a rate-bearing frequency_group; a budget-only
  // group is allowed.
  bool rate_from_participation = false;

  // Minimum attendees required at injection time (after policy filtering).
  // If fewer than this many participants survive policy checks, the encounter
  // is cancelled and all participants keep their original activity assignments.
  int min_attendees = kDefaultMinAttendees;

  // Virtual Settings
  bool is_virtual = false;
  std::string virtual_contact_matrix = "";

  // Optional temporary schedule an invitee hops onto on going to the
  // encounter (e.g. an overnight stay). Empty = no hop. The host never hops.
  std::string hop_schedule = "";
};

// Raw row from a frequency-group CSV, resolved for fast per-person lookup.
struct FrequencyRow {
  std::vector<SelectionCriterion> criteria;  // matched against Person
  double daily_probability = 0.0;            // rate normalized to per-day
};

// One named frequency domain (e.g. "sexual", "social"). Encounters reference
// this by name via CoordinatedEncounterDef::frequency_group.
struct FrequencyGroup {
  std::string name;
  std::string csv_path;
  std::string rate_column;
  std::string rate_unit;  // "per_day" | "per_week" | "per_month" | "per_year"
  std::vector<FrequencyRow> rows;
  // No csv: the group rolls nothing and only enforces the shared
  // once-a-day budget. Its members take their rate from participation.
  bool budget_only = false;
};

// A def's one Proposal Rate source. Throws unless it declares exactly one.
ProposalRateSource rateSourceOf(
    const CoordinatedEncounterDef& enc,
    const std::unordered_map<std::string, FrequencyGroup>& frequency_groups);

struct CoordinatedEncounterConfig {
  bool enabled = false;
  // In any order: resolve puts the plan in priority order.
  std::vector<CoordinatedEncounterDef> encounters;
  std::unordered_map<std::string, FrequencyGroup> frequency_groups;

  // Checks every def, however it was built (loader or code), then builds
  // the plan. Every encounter config error is raised here. Appends each
  // def's name, in priority order, to world.encounter_type_names unless it is
  // already there.
  void resolve(WorldState& world, const ContactMatrixConfig& contact_matrices,
               const ScheduleConfig& schedule);

  // Every encounter type, resolved; empty when switched off.
  const EncounterPlan& plan() const { return plan_; }

 private:
  EncounterPlan plan_;
};

}  // namespace june
