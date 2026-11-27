#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <numeric>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

#include "core/config.h"  // For AgeGroup definition
#include "core/types.h"
#include "core/world_state.h"
#include "epidemiology/seeding/seed_shortfall.h"
#include "epidemiology/seeding/seed_window.h"
#include "utils/event_logging/event_logger.h"
#include "utils/filtering.h"

namespace june {

inline void rejectInfectionContextSeedFilter(
    const SelectionCriterion& criterion, const std::string& location) {
  if (filtering::isInfectionContextCriterion(criterion)) {
    throw std::runtime_error(location +
                             " cannot use infection context filter '" +
                             criterion.property_path +
                             "'; context filters are only valid for "
                             "outcome-rate tables");
  }
}

// =============================================================================
// Infection Seed Types and Configuration
// =============================================================================

enum class InfectionSeedType {
  UNIFORM,   // Uniform distribution across population
  EXACT,     // Exact number of cases in specific locations/ages
  CLUSTERED  // Clustered by households in specific locations/ages
};

// Configuration for global infection seeding parameters
struct InfectionSeedGlobalConfig {
  double default_seed_strength = 1.0;
  double base_cases_per_capita = 0.0000001;
};

// Target group defining which people to infect based on any property
struct SeedTargetGroup {
  std::vector<SelectionCriterion> criteria;
  // How the config named this group, kept only so a report can say which group
  // it means — "0-17" rather than "budget 0". Never read by matching. Empty
  // where the config gives no name to keep, as bulk CSV seeds do, and a report
  // then falls back to the budget index.
  std::string label;

  bool matches(const Person& person, const WorldState* world) const {
    return matchesAllCriteria(person, criteria, world);
  }

  void resolve(const WorldState& world) {
    for (auto& c : criteria) {
      rejectInfectionContextSeedFilter(c, "infection seed target group");
      c.resolveOrThrow(world, "infection seed target group");
    }
  }
};

// A number of cases to place, plus the target groups a person may match to be
// drawn against it. An empty eligible_target_groups means no demographic
// restriction. Budget shape is settled once, at config load:
//   per-group list -> one budget per declared group;
//   scalar         -> one budget, eligible across every declared group;
//   no groups      -> one unrestricted budget.
struct SeedBudget {
  int cases = 0;
  std::vector<size_t> eligible_target_groups;

  bool accepts(const Person& person, const WorldState* world,
               const std::vector<SeedTargetGroup>& target_groups) const {
    if (eligible_target_groups.empty()) return true;
    for (size_t group_index : eligible_target_groups) {
      if (target_groups[group_index].matches(person, world)) return true;
    }
    return false;
  }
};

// Cases for a specific geographic area
struct UnitCases {
  std::string unit_id;  // e.g., geographic unit code or name
  std::vector<SeedBudget> budgets;
};

// Configuration for exact/clustered seeding
struct StructuredSeedConfig {
  std::string geo_level;  // e.g., "SGU", "MGU", "LGU"
  std::vector<SeedTargetGroup> target_groups;
  std::vector<UnitCases> unit_cases;
};

// Configuration for uniform seeding
struct UniformSeedConfig {
  double cases_per_capita = 0.0;
};

// Single infection seed event
struct InfectionSeedEvent {
  std::string name;
  InfectionSeedType type;
  std::string date_time;  // ISO format: "2025-08-28 09:00"
  // date_time as minutes since the Julian Day epoch; set by InfectionSeeder.
  long long date_minutes = 0;

  // Type-specific configuration
  StructuredSeedConfig structured_config;  // For EXACT/CLUSTERED
  UniformSeedConfig uniform_config;        // For UNIFORM

  // Parameters
  double seed_strength = 1.0;
  std::vector<SelectionCriterion>
      attribute_filters;  // Global filters for this event

  // Optional trajectory override for seeded infections.
  // trajectory_key names a selection_key directly; empty = sample from
  // probability distribution. start_symptom overrides the trajectory's
  // start_stage field.
  std::string trajectory_key =
      "";  // e.g. "pneumonic_perished"; empty = use rates
  std::string start_symptom =
      "";  // e.g. "pneumonia"; empty = trajectory's own start_stage
  // Days before the seed day the people were infected, for a seed placed in a
  // later stage. Tests count days since infection from there. 0 = the seed day.
  double already_infected_days = 0.0;

  // Declared Infection Context for the seeded infections: the infector's
  // symptom and the transmission mode, by name. Empty = absent.
  std::string infector_symptom = "";   // e.g. "pneumonic"
  std::string transmission_mode = "";  // e.g. "rat_flea_bite"
  // The same facts as ids, set by InfectionSeeder::resolveConfig.
  uint8_t infector_symptom_id = kNoSymptomId;
  uint8_t transmission_mode_index = kNoModeIndex;
};

// Collection of all infection seeds
struct InfectionSeedConfig {
  InfectionSeedGlobalConfig global_params;
  std::vector<InfectionSeedEvent> seeds;
  std::string bulk_csv_path;

  // Throws unless the seed's geo_level is one the world has.
  static void requireWorldGeoLevel(const WorldState& world,
                                   const InfectionSeedEvent& seed);

  void resolve(const WorldState& world) {
    for (auto& seed : seeds) {
      for (auto& filter : seed.attribute_filters) {
        rejectInfectionContextSeedFilter(
            filter, "infection seed '" + seed.name + "' attribute filter");
        filter.resolveOrThrow(
            world, "infection seed '" + seed.name + "' attribute filter");
      }
      for (auto& group : seed.structured_config.target_groups) {
        group.resolve(world);
      }
      if (seed.type != InfectionSeedType::UNIFORM) {
        requireWorldGeoLevel(world, seed);
      }
    }
  }
};

// =============================================================================
// Infection Seeding Implementation
// =============================================================================

// Forward declarations
class Disease;

// Names of the seeds that fall outside a run's span, by which side.
struct SeedsOutsideRun {
  std::vector<std::string> before;
  std::vector<std::string> after;
};

class InfectionSeeder {
 public:
  InfectionSeeder(WorldState& world, const Disease* disease,
                  const InfectionSeedConfig& config,
                  EventLogger* event_logger = nullptr, uint64_t base_seed = 0);

  // Apply every seed whose Seed Date falls in `window`; returns the people
  // infected.
  std::vector<PersonId> seedInfections(const SeedWindow& window,
                                       double simulation_time);

  // Budgets the last seeding step could not fill. Identical on every rank —
  // the offers they are derived from are pooled — so rank 0 can report them
  // without a further collective.
  const std::vector<SeedShortfall>& getSeedShortfalls() const {
    return seed_shortfalls_;
  }

  // Re-resolve all attribute_filter SelectionCriterion against the current
  // WorldState, and each seed's declared Infection Context against the
  // disease; an unknown name throws. Called after the world is fully loaded.
  void resolveConfig(const WorldState& world);

  // The seeds dated before the run's first slot or after its last (see
  // seedRunSpan). They never fire, which is allowed so one seed file serves
  // runs of any length and start; the caller warns about them.
  SeedsOutsideRun seedsOutsideRun(const SeedWindow& span) const;

 private:
  WorldState& world_;
  const Disease* disease_;
  InfectionSeedConfig config_;
  EventLogger* event_logger_;
  double current_simulation_time_;
  uint64_t base_seed_ = 0;
  std::vector<SeedShortfall> seed_shortfalls_;

  // Apply a single seed event, its draws keyed by its Seed Identity
  std::vector<PersonId> applySeed(const InfectionSeedEvent& seed);

  // Type-specific seeding methods; event_base keys every draw of the event
  std::vector<PersonId> applyUniformSeed(const InfectionSeedEvent& seed,
                                         uint64_t event_base);
  std::vector<PersonId> applyExactSeed(const InfectionSeedEvent& seed,
                                       uint64_t event_base);
  std::vector<PersonId> applyClusteredSeed(const InfectionSeedEvent& seed,
                                           uint64_t event_base);

  // Helper methods
  bool matchesAttributes(const Person* person,
                         const std::vector<SelectionCriterion>& filters);

  // Infect `person` as `seed` declares: its trajectory override and its
  // Infection Context.
  void infectPerson(Person* person, const InfectionSeedEvent& seed);
};

// =============================================================================
// Configuration Loader
// =============================================================================

class InfectionSeedConfigLoader {
 public:
  // When supplied, append each data file loaded from this YAML to
  // referenced_paths. Keep the original path because bulk CSV paths are
  // resolved from the current working directory.
  static InfectionSeedConfig loadFromFile(
      const std::string& filename,
      std::vector<std::string>* referenced_paths = nullptr);

  static void loadBulkCsvSeeds(const std::string& csv_path,
                               InfectionSeedConfig& config);

 private:
  static InfectionSeedType parseSeedType(const std::string& type_str);
};

}  // namespace june
