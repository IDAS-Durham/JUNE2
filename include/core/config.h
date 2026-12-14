#pragma once

#include <array>
#include <map>
#include <optional>
#include <ranges>
#include <string>
#include <unordered_map>
#include <vector>

#include "types.h"
#include "utils/deterministic_rng.h"
#include "utils/event_logging/event_type_names.h"

namespace june {

// Forward declarations
struct Person;
struct WorldState;

/// Context passed to SelectionCriterion::evaluate (via matchesCriteria) for
/// infection-specific filter columns.
///
/// Carries per-infection metadata that cannot be derived from the Person struct
/// alone, specifically information about the transmission event that created
/// the infection. Used when evaluating `filter.infector_symptom`,
/// `filter.transmission_mode` and `filter.infection_source` CSV columns.
struct InfectionContext {
  std::string
      infector_symptom;  ///< Symptom-tag name of the infector at the moment of
                         ///< transmission (e.g. "primary_pneumonic"). Empty
                         ///< when there is no explicit infector (e.g. seeded
                         ///< infections).
  std::string transmission_mode;  ///< Name of the transmission mode that caused
                                  ///< the infection (e.g. "animal_bite",
                                  ///< "respiratory"). Empty for seeds.
  std::string infection_source;   ///< What infected the Person: "person",
                                  ///< "fomite", "compartmental" or "seed".
                                  ///< Empty only in a default-built context.
};

// =============================================================================
// Schedule Selection Criteria
// =============================================================================

struct SelectionCriterion {
  std::string
      property_path;  // e.g., "age", "activities.primary_activity.length"
  std::string
      operator_type;    // ">", "<", "==", "!=", ">=", "<=", "in", "contains"
  PropertyValue value;  // Can be int, double, string, or vector

  // Evaluate this criterion against a person. `infection_context` answers
  // infector_symptom, transmission_mode and infection_source; without one,
  // those match nobody.
  bool evaluate(const Person& person, const WorldState* world = nullptr,
                const Person* partner = nullptr,
                const InfectionContext* infection_context = nullptr) const;
  bool evaluate(const Venue& venue, const WorldState* world) const;

  // Resolve string values to codes for early interning
  void resolve(const WorldState& world);

  // Resolve, and refuse anything this world cannot answer: a property path the
  // engine does not recognise, a properties.* name the world does not carry, or
  // an operator that is not implemented. Any of those would otherwise evaluate
  // false for every person, so a misspelt filter reads as "nobody qualifies"
  // instead of as the config error it is. `context` names the offending config
  // block in the error message.
  void resolveOrThrow(const WorldState& world, const std::string& context);
  // The same, for a filter that is worked out once, at startup or at a few
  // moments of the run, and not each time something is decided. A property
  // whose answer changes with the day is refused, since the filter would stay
  // as it was when it was worked out.
  void resolveFixedOrThrow(const WorldState& world, const std::string& context);
  void resolveVenueOrThrow(const WorldState& world, const std::string& context);

  // True for the property paths whose `value` is a geographical unit name (or
  // a list of them) rather than a number: `geo_unit.<LEVEL>` and nothing else.
  // Lexical, so config loaders can ask before a world exists. Kept beside the
  // path dispatch in resolve() so the two cannot drift.
  static bool comparesAgainstUnitNames(const std::string& property_path);

  // Reference tables can name geographical units a given world does not have,
  // e.g. a national table run on a regional world. With this set, a
  // geo_unit.<LEVEL> name found at no level at all is recorded instead of being
  // a resolve error, and matches nobody. A name that exists at a different
  // level is still an error: that is a misspelt level, not a missing place.
  bool allow_absent_geo_units = false;
  const std::vector<std::string>& absentGeoUnitNames() const {
    return absent_geo_unit_names;
  }

 private:
  mutable std::vector<std::string> absent_geo_unit_names;

  enum class PropertyType {
    UNKNOWN,
    AGE,
    SEX,
    GEO_ID,
    PERSON_ID,
    ACTIVITY_LENGTH,
    ACTIVITY_VENUE_TYPE,
    CUSTOM_PROPERTY,
    NETWORK_SIZE,
    PARTNER_IN_NETWORK,
    // is_alive: convenience for `!person.is_dead`. Path: "is_alive".
    IS_ALIVE,
    // geo_unit.<LEVEL>: the person's ancestor geographical unit at a named
    // level, compared by unit name. Path: "geo_unit.XLGU".
    GEO_ANCESTOR,
    // Infection context, not the person: compared by string against
    // InfectionContext. Paths: "infector_symptom", "transmission_mode".
    INFECTOR_SYMPTOM,
    TRANSMISSION_MODE,
    // Days from the end of the person's last infection to the world's clock.
    // A person who never recovered has no value and matches nothing.
    // Path: "days_since_recovery".
    DAYS_SINCE_RECOVERY,
  };

  // Ancestor-geography membership, one entry per geographical unit, built
  // once at resolve time so evaluate is a single array read: 0 = under some
  // other unit, 1 = under a target unit, 2 = no ancestor at this level
  // (absent — false whichever way the criterion is written).
  mutable std::vector<uint8_t> geo_ancestor_mask;
  // Empty when the mask is keyed by geo_unit_id directly (ids dense enough to
  // make that cheap). Otherwise holds the world's unit ids in sorted order and
  // the mask is keyed by position in it, found by binary search. Both forms are
  // self-contained: evaluate answers from the criterion alone, never from a
  // WorldState it may not have been handed.
  mutable std::vector<GeoUnitId> geo_mask_unit_ids;
  // Recorded rather than thrown: evaluate resolves lazily and must not throw
  // during criterion evaluation, so resolveOrThrow converts this state into an
  // error.
  mutable std::string geo_resolve_error;

  void buildGeoAncestorMask(const WorldState& world) const;
  // Position of `id` in geo_ancestor_mask, or geo_ancestor_mask.size() when the
  // mask has no entry for it.
  size_t geoMaskSlot(GeoUnitId id) const;
  // Classify property_path into cached_type and its name parts. Needs no
  // world, so evaluate can use it when handed none.
  void resolveSyntax() const;
  mutable bool syntax_resolved = false;

  enum class Operator : uint8_t {
    UNSUPPORTED,
    EQUAL,
    NOT_EQUAL,
    GREATER,
    LESS,
    GREATER_EQUAL,
    LESS_EQUAL,
    IN,
    CONTAINS,
  };
  static Operator parseOperator(const std::string& operator_type);
  mutable Operator cached_operator = Operator::UNSUPPORTED;
  // operator_type as it was when cached_operator was parsed, so evaluate can
  // assert the public field has not been changed since. Kept in release builds
  // too, so the struct layout does not depend on NDEBUG.
  mutable std::string resolved_operator_type;
  mutable bool world_resolved = false;
  mutable PropertyType cached_type = PropertyType::UNKNOWN;
  mutable std::string cached_activity_name;  // (also reused for facet name)
  mutable std::string cached_sub_property;   // (also reused for facet field)
  mutable int cached_prop_idx = -1;
  mutable int cached_venue_prop_idx = -1;
  mutable int32_t target_code = -1;  // Interned code for comparison
};

inline bool matchesAllCriteria(const Person& person,
                               const std::vector<SelectionCriterion>& criteria,
                               const WorldState* world = nullptr,
                               const Person* partner = nullptr) {
  return std::ranges::all_of(
      criteria, [&](const SelectionCriterion& criterion) {
        return criterion.evaluate(person, world, partner);
      });
}

// =============================================================================
// CSV-based schedule assignment
// =============================================================================

/// One row from the schedule assignment CSV.
/// Rows are evaluated top-to-bottom; the first matching row wins.
struct ScheduleAssignmentRow {
  /// Criteria from filter.* columns. Empty = catch-all (matches everyone).
  std::vector<SelectionCriterion> criteria;

  /// (schedule_type_index, cumulative_upper_bound) sorted ascending.
  /// Built from the schedule.* column values after normalization.
  /// tryCSVAssignment draws a random value and finds the first entry whose
  /// cumulative bound exceeds the draw. Values not covered → YAML fallback.
  std::vector<std::pair<int, double>> schedule_probs;

  /// Probability mass reserved for YAML fallback (1.0 - sum of probs).
  /// 0.0 when probabilities were normalised to sum exactly to 1.0.
  double fallback_prob = 0.0;
};

// =============================================================================
// Time and Schedule Configuration
// =============================================================================

// Specifies a particular activity and which index to use (for people with
// multiple venues)
struct SpecifiedActivity {
  std::string type;  // e.g., "primary_activity", "leisure", etc.
  std::optional<std::string>
      venue_type;  // Optional: filter by venue type (e.g., "pub", "gym")
  int index =
      0;  // Which index from person's activity list to use (after filtering)
  // Pre-resolved
  int16_t cached_activity_idx =
      -1;  // Resolved index of 'type' in activity_names
  int cached_venue_type_idx =
      -1;  // Resolved index of venue_type in venue_type_names
};

struct TimeSlot {
  std::string name;
  std::string start;  // "HH:MM" format
  std::string end;    // "HH:MM" format
  std::vector<std::string>
      allowed_activities;  // List of valid activities for this slot

  // Activities available ONLY through coordinated encounters, not regular
  // activity assignment. E.g., "sex" can only happen via the coordinated
  // encounter pipeline during this slot, never through normal scheduling.
  // Lets the person both propose and accept.
  std::vector<std::string> coordinated_only_activities;

  // Like coordinated_only_activities, but for accepting only: the person can
  // be invited away from this slot (on shift, say) but proposes nothing in
  // it.
  std::vector<std::string> coordinated_invitee_only_activities;

  // Pre-resolved: bitmask of allowed activity indices (bit i =
  // activity_names[i] is allowed)
  ActivityMask allowed_activity_mask = 0;
  // Pre-resolved: vector of allowed activity indices
  std::vector<int16_t> allowed_activity_indices;

  // Pre-resolved: bitmask of coordinated-only activity indices.
  // Encounter trigger checks use (allowed_activity_mask |
  // coordinated_only_activity_mask); the invitee's check also ORs in
  // coordinated_invitee_only_activity_mask. Regular ActivityManager uses only
  // allowed_activity_mask.
  ActivityMask coordinated_only_activity_mask = 0;
  ActivityMask coordinated_invitee_only_activity_mask = 0;

  // Optional: Specifies which index from person's activity list to use for a
  // specific activity type This allows control over activity selection (e.g.,
  // first job vs second job)
  std::optional<SpecifiedActivity> specified_activity;

  // Optional: per-activity schedule hop. YAML key: hop_on_activity: {act:
  // sched} If a person is assigned 'act' in this slot, they hop to 'sched'.
  std::unordered_map<std::string, std::string> hop_on_activity;
  // Pre-resolved: indexed by activity_idx; value = schedule_type index, or -1
  std::vector<int16_t> hop_schedule_by_activity_idx;

  // Optional: per-activity property-dispatched hop.
  // YAML key: hop_on_activity: {act: {property: <name>, schedule_template:
  // "<prefix>{value}<suffix>"}}. At runtime the person property named
  // 'property' is read as an integer; '{value}' in schedule_template is
  // replaced with it to form the target schedule name.
  struct PropertyDispatchHop {
    std::string property_name;           // person property to read
    std::string schedule_name_template;  // "{value}" replaced by property int
  };
  std::unordered_map<std::string, PropertyDispatchHop> property_hop_dispatch;
  // Pre-resolved: activity_idx → dispatch rule
  std::unordered_map<int16_t, PropertyDispatchHop>
      property_hop_dispatch_by_activity_idx;
};

struct ScheduleType {
  std::string name;
  int priority = 0;  // Higher priority checked first

  // If true, person auto-returns after executing all flat_slots
  bool is_temporary = false;
  // Ordered sequence of slots for temporary schedules (executed slot-by-slot)
  std::vector<TimeSlot> flat_slots;
  // Optional schedule to return to after a temporary sequence completes.
  // Empty = return to person's original schedule_type_id.
  std::string return_schedule;
  int16_t return_schedule_idx = -1;  // pre-resolved; -1 = use original

  // Selection criteria - ALL must match for this schedule type to apply
  std::vector<SelectionCriterion> selection_criteria;

  // Time slots per day type: day_type_name -> slot list
  std::unordered_map<std::string, std::vector<TimeSlot>> slots_by_day_type;

  // Participation rates: day_type_name -> activity_name -> rate
  std::unordered_map<std::string, std::unordered_map<std::string, double>>
      participation_by_day_type;

  // Pre-resolved: participation_by_day_type_id[day_type_idx][activity_idx]
  std::vector<std::vector<double>> participation_by_day_type_id;

  // Pre-resolved: slots_by_day_type_idx[day_type_idx] (nullptr if not defined)
  std::vector<const std::vector<TimeSlot>*> slots_by_day_type_idx;

  // Per-schedule override: activities listed here are demoted from
  // DETERMINISTIC to HYBRID at precompute time. Venue is still pre-cached
  // (no perf loss on venue lookup) but participation is re-rolled each tick
  // via the existing hybrid-entry runtime path.
  std::vector<std::string> force_hybrid_activities;
  ActivityMask force_hybrid_mask = 0;  // resolved in resolveSlots()

  // Linked activities: activities listed here share ONE dice roll per
  // (person, sim_day). All listed activities pass or fail together. The
  // engine caches the first roll on Person.linked_activities_pass and reuses
  // it for the rest of the day. Implies force_hybrid (these activities must
  // be re-rolled at runtime, not frozen at precompute), so listing an
  // activity here automatically adds it to force_hybrid_mask too.
  // The participation rate used is the rate of the first listed activity in
  // the schedule's `participation` table. For the coupling to make semantic
  // sense all listed activities should have the same rate.
  std::vector<std::string> linked_activities;
  ActivityMask linked_activities_mask = 0;  // resolved in resolveSlots()

  // Check if this schedule type applies to a person
  bool appliesTo(const Person& person,
                 const WorldState* world = nullptr) const {
    return matchesAllCriteria(person, selection_criteria, world);
  }

  void resolve(const WorldState& world) {
    for (auto& criterion : selection_criteria) {
      criterion.resolveOrThrow(world, "schedule type '" + name + "' selection");
    }
    // force_hybrid_mask is resolved in ScheduleConfig::resolveSlots (defined
    // in config.cpp where WorldState is complete).
  }
};

struct ScheduleConfig {
  // Ordered cycle of day type names. sim_day maps to cycle[sim_day % len].
  // For a standard Mon-Sun week starting Monday:
  //   [workday, workday, workday, workday, workday, rest_day, rest_day]
  std::vector<std::string> day_type_cycle;

  // Deduplicated unique day type names (order of first appearance in cycle)
  std::vector<std::string> day_type_names;

  // Pre-resolved: cycle_to_type_idx[cycle_pos] = index into day_type_names
  std::vector<int> cycle_to_type_idx;

  // Schedule types (sorted by priority, highest first)
  std::vector<ScheduleType> schedule_types;
  std::string default_schedule_type = "standard_worker";

  // Get day type index for a given simulation day
  int getDayTypeIndex(int sim_day) const {
    if (day_type_cycle.empty() || cycle_to_type_idx.empty()) return 0;
    int cycle_pos = sim_day % static_cast<int>(day_type_cycle.size());
    return cycle_to_type_idx[cycle_pos];
  }

  // Get schedule type for a person (checks criteria in priority order)
  const ScheduleType* getScheduleTypeForPerson(
      const Person& person, const WorldState* world = nullptr) const {
    // Check each schedule type in priority order; skip temporary schedules
    // (day_trip, long_trip, etc.), they are only used for schedule hopping,
    // never as a person's base schedule.
    for (const auto& sched_type : schedule_types) {
      if (sched_type.is_temporary) continue;
      if (sched_type.appliesTo(person, world)) {
        return &sched_type;
      }
    }

    // Fallback: use default schedule type if specified
    for (const auto& sched_type : schedule_types) {
      if (sched_type.name == default_schedule_type) {
        return &sched_type;
      }
    }

    // Ultimate fallback: return first non-temporary schedule type
    for (const auto& sched_type : schedule_types) {
      if (!sched_type.is_temporary) return &sched_type;
    }

    return nullptr;  // No schedule types defined
  }

  // Optional path to a CSV file that assigns schedules probabilistically.
  // Set from schedules.yaml "schedule_csv:" key. Empty = no CSV assignment.
  std::string csv_path;

  // Parsed CSV rows, populated by resolveCSV(world). Empty until resolved.
  std::vector<ScheduleAssignmentRow> csv_rows;

  /// Try to assign a schedule from CSV rows. Returns the chosen ScheduleType*
  /// on a match, or nullptr if no row matched or the random draw fell in the
  /// fallback range (caller should then use YAML selection_criteria).
  const ScheduleType* tryCSVAssignment(const Person& person,
                                       const WorldState& world,
                                       SplitMix64& rng) const;

  /// Parse csv_path (if set) and populate csv_rows. Resolves geo_unit names
  /// to sets of geo_unit_ids. Throws on unknown schedule names or bad probs.
  /// Called from Config::resolve(world) after the world is loaded.
  void resolveCSV(const WorldState& world);

  // How many slots a schedule runs for (a trip's length); 0 if there is no
  // such schedule.
  int tripLength(int16_t schedule_idx) const {
    if (schedule_idx < 0 ||
        static_cast<size_t>(schedule_idx) >= schedule_types.size())
      return 0;
    return static_cast<int>(
        schedule_types[static_cast<size_t>(schedule_idx)].flat_slots.size());
  }

  void resolve(const WorldState& world) {
    for (auto& sched_type : schedule_types) {
      sched_type.resolve(world);
    }
    resolveSlots(world);
  }

  // Resolve all TimeSlot caches (allowed_activity_mask, indices, etc.)
  void resolveSlots(const WorldState& world);
};

// =============================================================================
// Vaccination Configuration
// =============================================================================

struct DoseConfig {
  int number = 0;
  double days_to_effective = 0.0;
  double days_to_waning = 0.0;
  double days_to_finished = 0.0;
  double waning_factor = 1.0;
  // Days after the dose with no protection, before the rise to the peak
  double days_to_onset = 0.0;

  // Disease Name -> list of age-stratified efficacies
  std::unordered_map<std::string, std::vector<AgeEfficacy>> infection_efficacy;
  std::unordered_map<std::string, std::vector<AgeEfficacy>> symptom_efficacy;
};

struct VaccineConfig {
  std::string name;
  std::vector<DoseConfig> doses;
};

// How the deciders' probabilities of a shared unit become one probability
enum class DeciderCombine { Min, Mean, Max };

// What a shared unit inside the scope does when none of its members decides
enum class NoDecider { Error, Individual };

// Who shares one decision. A person decides alone, or everyone registered to
// the same venue for a named activity decides together.
struct DecisionUnit {
  std::string shared_activity;  // empty: the person decides alone
  int16_t activity_index = -1;  // shared_activity in the world, set on resolve

  bool shared() const { return !shared_activity.empty(); }
};

// How a vaccination tier's shared unit decides: who is inside the unit (people
// outside decide alone), which members decide for it, how their probabilities
// combine and what a unit with no decider does. An empty list matches
// everyone. Read only when the tier's decision unit is shared.
struct DecisionRules {
  std::vector<SelectionCriterion> scope;
  std::vector<SelectionCriterion> deciders;
  DeciderCombine combine = DeciderCombine::Mean;
  NoDecider if_no_decider = NoDecider::Error;
};

// A delivery rate: `doses` every `per_days` days.
struct DoseBudget {
  int64_t doses = 0;
  int64_t per_days = 0;
};

// One row of an uptake table. An empty criteria list matches everyone.
struct UptakeRow {
  std::vector<SelectionCriterion> criteria;
  double probability = 1.0;
};

// The probability that a person accepts a dose. Rows are tried in order and the
// first match wins. A table read from a file keeps only the path until
// resolve(world), because its criteria need the world.
struct UptakeTable {
  std::vector<UptakeRow> rows;
  std::string csv_path;

  // The first matching row, nullopt when no row matches, and 1.0 when there is
  // no table at all.
  std::optional<double> probability(const Person& person,
                                    const WorldState& world) const;

  // Read the file (if any), then resolve every row's criteria. `label` names
  // the campaign and tier for error messages.
  void resolve(const WorldState& world, const std::string& label);
};

// One step of a campaign's strict priority order: who it covers, which dose it
// gives them, and how they decide to accept.
struct VaccinationTier {
  std::string name;
  int dose = 0;  // same numbering as DoseConfig::number
  std::vector<SelectionCriterion> selection_criteria;
  UptakeTable uptake;
  DecisionUnit decision_unit;
  DecisionRules decision_rules;

  void resolve(const WorldState& world, const std::string& campaign);
};

struct VaccinationCampaignConfig {
  std::string name;
  std::string start_date;
  std::string end_date;

  std::string vaccine_type;
  std::vector<double> days_to_next_dose;  // Time between doses in sequence

  // Optional: the vaccines a person's course may have begun with, for a
  // campaign that goes on with other vaccines' courses (a booster). Empty
  // means only the campaign's own vaccine.
  std::vector<std::string> courses_begun_with;

  // Absent budget means unlimited doses; absent target means no cap on first
  // doses.
  std::optional<DoseBudget> dose_budget;
  std::optional<double> coverage_target;
  // Served strictly in this order
  std::vector<VaccinationTier> tiers;

  void resolve(const WorldState& world) {
    for (auto& tier : tiers) tier.resolve(world, name);
  }
};

struct VaccinationConfig {
  bool enabled = false;
  std::unordered_map<std::string, VaccineConfig> vaccines;
  std::vector<VaccinationCampaignConfig> campaigns;

  void resolve(const WorldState& world) {
    if (!enabled) return;
    for (auto& campaign : campaigns) {
      campaign.resolve(world);
    }
  }
};

// =============================================================================
// Contact Matrix Configuration
// =============================================================================

struct ContactMatrix {
  // Contact matrix: from_bin -> to_bin -> number_of_contacts
  std::vector<std::vector<double>> contacts;

  // Bin names (e.g., ["residents", "workers"])
  std::vector<std::string> bins;

  // Find a bin index by name for setup and diagnostic code.
  int findBinIndex(const std::string& bin_name) const {
    for (size_t i = 0; i < bins.size(); ++i) {
      if (bins[i] == bin_name) {
        return static_cast<int>(i);
      }
    }
    return -1;
  }

  // Pre-resolved: subset_type_id -> bin index (populated by
  // ContactMatrixConfig::resolve)
  std::vector<int> bin_by_subset_type;
  // Pre-resolved sex bins
  int male_bin = -1;
  int female_bin = -1;

  // Pre-computed age -> bin index lookup table (ages 0-99, -1 = no mapping)
  int age_to_bin[100] = {};
};

struct ContactMatrixConfig {
  // Contact matrices per venue type
  std::unordered_map<std::string, ContactMatrix> matrices;

  // Mapping from encounter_type_id -> virtual_contact_matrix name
  // Populated during CoordinatedEncounterConfig::resolve()
  std::unordered_map<uint8_t, std::string> virtual_matrix_names;

  // Encounter type ids that take place at a virtual venue, sorted. Only these
  // ever consult a virtual matrix: an encounter held at a physical venue mixes
  // its participants with everyone else there, under that venue's own matrix,
  // so it needs no matrix of its own. Populated during
  // CoordinatedEncounterConfig::resolve() for every is_virtual encounter,
  // including ones that named no matrix, since that omission is exactly what
  // load-time resolution should catch.
  std::vector<uint8_t> virtual_encounter_type_ids;

  // Deterministic name→id mapping (sorted map ensures consistent IDs across
  // ranks)
  std::map<std::string, int> matrix_name_to_id;

  // Ordered mode names. Single-mode configs use {"default"}.
  std::vector<std::string> mode_names;

  // default_matrix: stands in for (venue, mode) pairs with no entry of their
  // own, when default_contacts_matrix has no `modes:` block. Reaching it is
  // refused at load unless allow_default_matrix is set.
  std::optional<ContactMatrix> default_matrix;

  // default_mode_matrices[mode_name] → ContactMatrix: the per-mode form of
  // the above, used when default_contacts_matrix has a `modes:` block.
  std::optional<std::unordered_map<std::string, ContactMatrix>>
      default_mode_matrices;

  // mode_matrices[venue_type][mode_name] → ContactMatrix
  std::unordered_map<std::string,
                     std::unordered_map<std::string, ContactMatrix>>
      mode_matrices;

  /// The bin structure of a venue type: which strata its occupants are divided
  /// into for contact counting. Bins are a property of the venue type and are
  /// identical across transmission modes (finalizeResolvedMatrices refuses to
  /// load a scenario where they are not), so this is a mode-free question and
  /// callers that only need bin counts or bin assignment ask it here rather
  /// than picking an arbitrary mode's matrix.
  const ContactMatrix& getBinStructure(uint8_t venue_type_id) const {
    if (venue_type_id >= bin_structure_by_id.size() ||
        bin_structure_by_id[venue_type_id] == nullptr) {
      throwUnresolved("venue type id", venue_type_id);
    }
    return *bin_structure_by_id[venue_type_id];
  }

  /// The contact matrix for (venue type, transmission mode). Every pair the
  /// world can present was resolved at load, so this is a direct read that
  /// cannot come back empty; an out-of-range id or mode means the caller
  /// built one that no world registry produced.
  const ContactMatrix& getMatrix(uint8_t venue_type_id, int mode_index) const {
    if (venue_type_id >= resolved_by_id.size() || mode_index < 0 ||
        mode_index >= (int)resolved_by_id[venue_type_id].size() ||
        resolved_by_id[venue_type_id][mode_index] == nullptr) {
      throwUnresolved("venue type id", venue_type_id, mode_index);
    }
    return *resolved_by_id[venue_type_id][mode_index];
  }

  /// The bin structure of a virtual encounter type, the encounter-keyed
  /// counterpart of getBinStructure.
  ///
  /// Virtual encounters (group_sex, romantic_encounter, etc.) live under
  /// string keys in `matrices`/`mode_matrices` and are NOT venue types, so
  /// they are resolved into their own encounter-keyed table. Encounter ids
  /// and venue type ids are disjoint integer spaces: reading one with the
  /// other's id silently pulls whatever matrix happens to sit at that slot.
  const ContactMatrix& getVirtualBinStructure(uint8_t encounter_type_id) const {
    if (encounter_type_id >= virtual_bin_structure_by_id.size() ||
        virtual_bin_structure_by_id[encounter_type_id] == nullptr) {
      throwUnresolved("encounter type id", encounter_type_id);
    }
    return *virtual_bin_structure_by_id[encounter_type_id];
  }

  /// The contact matrix for (virtual encounter type, transmission mode).
  /// Resolved at load like the venue-keyed table, so this is a direct read.
  /// Only encounters held at a virtual venue appear here; one held at a
  /// physical venue mixes under that venue's matrix instead.
  const ContactMatrix& getVirtualMatrix(uint8_t encounter_type_id,
                                        int mode_index) const {
    if (encounter_type_id >= resolved_virtual_by_id.size() || mode_index < 0 ||
        mode_index >= (int)resolved_virtual_by_id[encounter_type_id].size() ||
        resolved_virtual_by_id[encounter_type_id][mode_index] == nullptr) {
      throwUnresolved("encounter type id", encounter_type_id, mode_index);
    }
    return *resolved_virtual_by_id[encounter_type_id][mode_index];
  }

  void resolve(const WorldState& world);

  /// Rebuilds default_mode_matrices_by_id keyed to the disease's own mode
  /// order, so the per-mode default is reachable regardless of what (or
  /// whether) contact_matrices.mode_names declared. Throws if a disease mode
  /// has neither a default_mode_matrices entry nor a flat default_matrix.
  void finalizeDefaultModeMatrices(
      const WorldState& world,
      const std::vector<std::string>& disease_mode_names);

  /// Resolves every (venue type, mode) and (encounter type, mode) pair the
  /// world can present into a concrete matrix, once, so runtime lookups read a
  /// resolved entry directly without walking a fallback chain.
  ///
  /// Two things are enforced here rather than discovered at run time:
  /// a venue type's bins must agree across every mode (bins describe who the
  /// occupants are, which no transmission route can change), and any pair
  /// that could only be filled by borrowing the scenario default is reported
  /// by name and refused unless `allow_default_matrix` is set. Borrowing the
  /// default is not an error in itself; doing so unnoticed is, because the
  /// resulting physics is not what the scenario says about that venue type.
  ///
  /// Keyed to the world's global registries, never to which venues happen to
  /// live on this rank, so a scenario loads everywhere or fails everywhere.
  void finalizeResolvedMatrices(
      const WorldState& world,
      const std::vector<std::string>& disease_mode_names);

  /// Validates the disease's mode list against this config's own: duplicate
  /// disease mode names throw, and a contact_matrices.yaml mode that no
  /// disease mode claims is orphaned and warns via stderr. Matrices are
  /// matched to modes by name in finalizeResolvedMatrices, so nothing here
  /// depends on the two files' independently-derived list orders.
  void finalizeDiseaseModeAlignment(
      const std::vector<std::string>& disease_mode_names);

  /// Set by a scenario that deliberately wants venue types with no matrix of
  /// their own to borrow the scenario-wide default. Off by default, so
  /// defaulting is something a scenario states rather than something that
  /// happens to it.
  bool allow_default_matrix = false;

  /// Whether finalizeResolvedMatrices has run. Anything that computes
  /// transmission checks this up front: an unresolved lookup would otherwise
  /// throw partway through a slot, and under MPI a single rank throwing
  /// inside a collective hangs the whole job instead of failing it.
  bool isResolved() const { return resolved_finalized_; }

 private:
  bool resolved_finalized_ = false;
  [[noreturn]] void throwUnresolved(const char* what, int id,
                                    int mode_index = -1) const;

  // Built by finalizeResolvedMatrices and read by runtime lookups.
  // [venue_type_id][disease_mode_index] and [encounter_type_id][mode]; both
  // are fully populated for every id the world registered, so a null entry
  // means the id came from somewhere other than a world registry.
  std::vector<std::vector<const ContactMatrix*>> resolved_by_id;
  std::vector<std::vector<const ContactMatrix*>> resolved_virtual_by_id;
  // [id] → the matrix whose bins define that type's stratification. Points at
  // one of the resolved matrices; separate because bins are a mode-free
  // property and callers asking for them should not have to name a mode.
  std::vector<const ContactMatrix*> bin_structure_by_id;
  std::vector<const ContactMatrix*> virtual_bin_structure_by_id;

  // [disease_mode_index] → the default matrix for that mode, or nullptr.
  // Rebuilt against the disease's own mode list by finalizeDefaultModeMatrices
  // and read while resolving pairs that have no matrix of their own.
  std::vector<const ContactMatrix*> default_mode_matrices_by_id;
};

// =============================================================================
// Simulation Configuration
// =============================================================================

struct SimulationConfig {
  // Time settings
  std::string start_date;  // "YYYY-MM-DD"
  std::string end_date;
  std::string disease_file;
  std::string contact_matrices_file;
  std::string schedules_file;
  std::string vaccines_file;
  std::string activity_preferences_file;
  std::string coordinated_encounters_file;
  std::string performance_file;
  std::string parallel_file;
  std::string policies_file;
  std::string infection_seeds_file;
  // Optional. Drugs, and later tests and responses, read once the disease is
  // known.
  std::string case_response_file;

  // Paths discovered while authoritative loaders read nested data files.
  // Run-directory snapshotting consumes this list after configuration and
  // loader construction, so it never needs to parse those files again.
  std::vector<std::string> referenced_paths;
  // Optional path to a compartmental model plugin sidecar YAML.
  // Empty = no plugin; simulation runs with zero overhead.
  std::string compartmental_model_sidecar;

  // Optional calendar event CSVs. Empty = no calendar events (no-op).
  std::string calendar_events_file;
  std::string calendar_event_catchment_rules_file;

  // Optional on-the-fly venue allocator config. Empty = allocator not created.
  std::string on_the_fly_venues_file;

  // Seed for global simulation (transmissions, participation)
  unsigned int random_seed = 0;

  // Verbose output (debug-level diagnostics at load time)
  bool verbose = false;

  // Output settings
  int stats_interval_days = 1;  // Output statistics every N days
  // Event types to log and write; see recordableEventTypeNames(). Defaults to
  // all of them.
  std::vector<std::string> recorded_event_types = recordableEventTypeNames();
  // Whom to save /lookups/people and /lookups/person_activities rows for:
  // "none", "all" or "event_people": the subject (person_id) of at least one
  // recorded event; pair columns such as infector_id do not count.
  std::string save_full_person_details_for = "event_people";
  std::string save_person_activities_for = "none";
  bool save_venue_lookup = true;
  // MPI runs: keep the per-rank event files after they are merged. By default
  // they are deleted once the merged file is checked to hold all their rows.
  bool keep_rank_event_files = false;
  int compression_level = 6;
  int flush_interval_days = 0;  // 0 = only at the end
  int max_event_buffer_size = 100000;
  bool save_population_summary = true;
  bool save_coordinated_encounters = false;  // largest H5 dataset; opt-in
  // When the config names no summary_properties, the three defaults below are
  // used and any a world does not carry are left out. Names the config writes
  // itself must all exist (see checkSummaryProperties).
  std::vector<std::string> summary_properties = {
      "ethnicity", "has_comorbidities", "work_mode"};
  bool summary_properties_explicit = false;

  // Checkpoint / restart. Cadence is MUTUALLY EXCLUSIVE: if on_dates is
  // present (non-null, non-empty) it takes precedence and every_n_days is
  // ignored. A null YAML value leaves the corresponding optional empty.
  struct CheckpointConfig {
    bool enabled = false;
    std::string output_dir = "checkpoints/";  // resolved under run dir
    std::optional<int> every_n_days;          // null => absent
    std::optional<std::vector<std::string>>
        on_dates;       // ISO YYYY-MM-DD; null => absent
    int keep_last = 0;  // 0 => keep all

    // True when date-based cadence is the active mode.
    bool usesDates() const {
      return on_dates.has_value() && !on_dates->empty();
    }

    // Decide whether to checkpoint at the end of a completed day.
    //   completed_day_index : 0-based index of the day just finished
    //   current_date_iso    : that day's date, "YYYY-MM-DD"
    bool triggersOnDay(int completed_day_index,
                       const std::string& current_date_iso) const {
      if (!enabled) return false;
      if (usesDates()) {
        for (const auto& d : *on_dates)
          if (d == current_date_iso) return true;
        return false;
      }
      if (every_n_days.has_value() && *every_n_days > 0)
        return ((completed_day_index + 1) % *every_n_days) == 0;
      return false;
    }
  } checkpoint;

  // Partial-presence venues: at each slot, the RuntimeGroupAllocator buckets
  // riders of these venue types into ephemeral runtime groups (e.g. carriages
  // of a train_line) and the FOI loop drives sub-interval transmission from
  // each rider's per-membership (t_board_min, t_alight_min).
  //
  // Number of bins is emergent, derived at slot time from the global rider
  // count and the per-venue-type `target_group_size`. There is no hard
  // capacity; groups differ in size by at most 1 (round-robin deal). Empty
  // map (default) = feature inactive, with no runtime allocation work.
  struct PartialPresenceConfig {
    // YAML-declared: type name → target group size.
    // Example: {"train_line": 100, "tube_line": 100, "bus_line": 50}.
    std::unordered_map<std::string, int> target_group_size_by_name;

    // Resolved at world-load time. Bit i set iff venue type id i is a
    // partial-presence type present in this world. uint64_t fits 64 venue
    // types; promote to bitset if a world ever exceeds that.
    uint64_t enabled_venue_type_mask = 0;

    // Resolved at world-load time. Indexed by venue type id; entries for
    // non-partial-presence types are 0. Runtime allocation uses this vector by
    // venue type id.
    std::vector<int> target_group_size_by_type_id;

    int getTargetGroupSize(uint8_t type_id) const {
      return type_id < target_group_size_by_type_id.size()
                 ? target_group_size_by_type_id[type_id]
                 : 0;
    }
  } partial_presence;

  void resolve(const WorldState& world);

  // The properties the population summary stores: the configured names after
  // checkSummaryProperties, or the defaults the world carries.
  std::vector<std::string> summaryPropertiesFor(const WorldState& world) const;

  // Throws unless every name is a person property of the world and there are
  // at most 4 of them.
  static void checkSummaryProperties(const WorldState& world,
                                     const std::vector<std::string>& names);
};

// =============================================================================
// Coordinated Encounters Configuration
// =============================================================================

// Distribution type for invite counts and daily budgets (uint8_t for fast
// comparison)
enum class DistributionType : uint8_t { POISSON = 0, BINOMIAL, FIXED };

DistributionType parseDistributionType(const std::string& s);
struct InviteDistribution {
  DistributionType type = DistributionType::FIXED;
  double mean = 1.0;  // For poisson: λ (expected number of invites)
  double p = 0.5;     // For binomial: per-friend invite probability
  int count = 1;      // For fixed: exact number of invites
};

// An encounter needs at least this many attendees unless its def says
// otherwise: an encounter with yourself is not an encounter.
inline constexpr int kDefaultMinAttendees = 2;

struct CoordinatedEncounterDef {
  std::string name;
  std::string network;
  std::vector<std::string> trigger_slots;   // e.g., ["leisure", "social"]
  std::vector<std::string> allowed_venues;  // e.g., ["pub", "restaurant"]

  // General Settings
  bool enabled = true;
  int priority = 0;  // Lower = higher precedence (processed first)

  // Per-type daily budget: max encounters of this type per person per day
  // Sampled from distribution, clamped to [0, available_trigger_slots]
  InviteDistribution daily_max_distribution;  // defaults: type="fixed", count=1

  // Probabilities
  double proposal_probability = 0.0;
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

  // Pre-resolved caches (populated by CoordinatedEncounterConfig::resolve)
  ActivityMask trigger_mask = 0;  // Bitmask of trigger activity indices
  int cached_network_idx = -1;    // Resolved network type index
  uint8_t cached_encounter_type_id =
      kDefaultEncounterTypeId;  // Resolved encounter type ID
  int cached_virtual_venue_type_id =
      kUnknownVenueTypeId;  // Resolved virtual venue type ID
  int16_t cached_hop_schedule_idx = -1;         // hop_schedule; -1 = no hop
  int16_t cached_hop_return_schedule_idx = -1;  // its return_schedule
  int16_t cached_trigger_activity_idx = -1;     // trigger_slots[0]
  std::vector<int16_t> cached_trigger_activity_indices;  // all trigger_slots
  // Resolved when rate_from_participation: the name-keyed stream of the
  // daily participation roll.
  uint64_t cached_participation_rng_key = 0;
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

// A follower is placed wherever a host ends up, every slot they are bound. The
// subsystem has three independent settings: which pool a host's followers come
// from, how the binding forms (establishment), and how long it lasts (span).

// Where a host's followers come from: the co-members of its venues of the named
// types, or its partners in a network. Exactly one of the two is set. A person
// can be assigned to several venues of a type (a child with two homes), and
// venue_choice says which of them feed the pool.
struct FollowPool {
  std::vector<std::string> venue_types;
  std::string network;
  // All: the co-members of every such venue together, with no per-venue quota.
  // LowestId: only the venue with the lowest id. Random: one venue, drawn once
  // and then held (for the run on a standing rule, for the trip on a hop rule).
  enum class VenueChoice { All, LowestId, Random };
  std::optional<VenueChoice> venue_choice;  // unset means All
};

struct FollowConfig {
  bool enabled = false;

  // A short label for this rule, unique within the follows list. It defaults to
  // the rule's position and names its checkpoint shard, so it must be a valid
  // HDF5 group token (non-empty, no '/').
  std::string name;

  // Pool: who a host can draw followers from. See FollowPool.
  FollowPool pool;

  // Establishment: how a follower binds to a host. Stochastic rolls a per-host
  // probability, keyed so the outcome is the same at any rank count. Criteria
  // uses the two predicates below instead, with no randomness, so the binding
  // can be recomputed from scratch and never needs to be saved in a checkpoint.
  enum class Establishment { Stochastic, Criteria };
  Establishment establishment = Establishment::Stochastic;
  double probability = 1.0;  // stochastic only: per-host chance to enrol

  // Optional limit on followers per host, for any establishment. A host with
  // more eligible followers than this keeps the ones with the lowest hash of
  // (seed, host, person); the rest stay unbound under this rule. Unset means
  // everyone eligible follows.
  std::optional<int> max_followers;

  // Who becomes a follower, and who may host them, under either establishment
  // mode. Each list is
  // a conjunction, so every criterion must hold and an empty list matches
  // everyone. These are the same person criteria policies and seeds take, which
  // is why the engine knows nothing about age here: whether a follower is a
  // toddler, a nurse or anyone at all is a sentence the scenario writes.
  std::vector<SelectionCriterion> follower;
  std::vector<SelectionCriterion> host;

  // Span: how long a binding survives. Hop lasts one of the host's trips and
  // ends when the host returns. Standing is re-checked each day and lasts until
  // the follower or host stops qualifying (a death, say).
  enum class Span { Hop, Standing };
  Span span = Span::Hop;

  // Three ways to stop mirroring for a slot, combined with OR, each meaning
  // "the follower keeps its own schedule this slot".
  //
  // Two of them ask where the HOST is going. activity_exceptions lists host
  // activities: an infant does not trail a parent to work (primary_activity) or
  // onto a ward when the parent is a patient (medical_facility), while a parent
  // sent home sick (residence) is still followed. venue_exceptions lists host
  // venue types, the cut activity cannot make since one activity reaches many
  // venues: leisure reaches a cinema, a gym and a grocery, so "follow to the
  // cinema but not the gym" can only be said as a venue type.
  //
  // The third asks what the FOLLOWER would otherwise be doing.
  // follower_activity_exceptions lists the follower's own activities, and it is
  // how a follower with somewhere of its own to be keeps that appointment: a
  // school-age child follows a parent around, but when the child's own day says
  // school, school wins, whether the parent is at work, at home or out. Without
  // it the host's location always overwrites the follower's, so a child bound
  // to a parent who has no primary activity would overwrite the child's
  // location and prevent the child from reaching school.
  std::vector<std::string> activity_exceptions;
  std::vector<std::string> venue_exceptions;
  std::vector<std::string> follower_activity_exceptions;

  std::string encounter_type;  // tag stamped on a follower's mirrored location
  bool log = false;            // log each follow when it forms (can be many)

  // Filled in by CoordinatedEncounterConfig::resolve against the world:
  std::vector<int> pool_venue_type_ids;
  int network_idx = -1;
  uint8_t encounter_type_id = kDefaultEncounterTypeId;
  std::vector<int16_t> activity_exception_ids;
  std::vector<uint8_t> venue_exception_type_ids;
  std::vector<int16_t> follower_activity_exception_ids;

  bool usesNetwork() const { return !pool.network.empty(); }
  bool usesCriteria() const { return establishment == Establishment::Criteria; }
};

struct CoordinatedEncounterConfig {
  bool enabled = false;
  std::vector<CoordinatedEncounterDef> encounters;
  std::unordered_map<std::string, FrequencyGroup> frequency_groups;
  // Follow rules, resolved in list order. A scenario writes either a single
  // `follow:` block (sugar for a one-element list) or a `follows:` sequence.
  std::vector<FollowConfig> follows;

  // `schedule` resolves hop_schedule; a config with none may leave it out.
  void resolve(WorldState& world, ContactMatrixConfig& contact_matrices,
               const ScheduleConfig& schedule = ScheduleConfig{});

  // The def that owns an encounter type id, enabled or not; nullptr if none.
  // Every reader keyed on a type id asks here, so all of them get their
  // answers from the same def.
  const CoordinatedEncounterDef* defFor(uint8_t encounter_type_id) const {
    const int16_t index = def_index_by_type_id[encounter_type_id];
    return index < 0 ? nullptr : &encounters[static_cast<size_t>(index)];
  }

  // Whether a schedule is some def's hop_schedule (enabled or not).
  bool isVisitSchedule(int16_t schedule_idx) const {
    return schedule_idx >= 0 &&
           static_cast<size_t>(schedule_idx) < is_visit_schedule.size() &&
           is_visit_schedule[static_cast<size_t>(schedule_idx)];
  }

  // Filled by resolve. An index into encounters, not a pointer, so a copied
  // config stays valid.
  std::array<int16_t, 256> def_index_by_type_id = makeEmptyDefIndex();
  std::vector<bool> is_visit_schedule;  // indexed by schedule type

 private:
  static std::array<int16_t, 256> makeEmptyDefIndex() {
    std::array<int16_t, 256> index;
    index.fill(-1);
    return index;
  }
};

// =============================================================================
// Social Preference Configuration
// =============================================================================

struct PreferenceProfile {
  std::string name;
  std::string
      activity;  // The activity name this profile applies to (e.g., "leisure")
  int priority = 0;

  // Selection criteria to match people
  std::vector<SelectionCriterion> selection_criteria;

  // Map of venue_type -> weight
  std::unordered_map<std::string, double> preference_weights;

  // Selection only. The activity is compared by id in getWeight, once
  // resolve has turned the name into activity_id.
  bool appliesTo(const Person& person,
                 const WorldState* world = nullptr) const {
    return matchesAllCriteria(person, selection_criteria, world);
  }

  void resolve(const WorldState& world);

  // ID-based lookup buffers
  int activity_id = -1;
  std::vector<double> weights_by_id;
};

struct ActivityPreferenceConfig {
  std::vector<PreferenceProfile> profiles;

  double getWeight(const Person& person, int activity_id, uint8_t venue_type_id,
                   const WorldState* world = nullptr) const {
    for (const auto& profile : profiles) {
      if (profile.activity_id != -1 && profile.activity_id != activity_id)
        continue;

      if (profile.appliesTo(person, world)) {
        if (venue_type_id < profile.weights_by_id.size()) {
          return profile.weights_by_id[venue_type_id];
        }
      }
    }
    return 1.0;
  }

  void resolve(const WorldState& world) {
    for (auto& profile : profiles) {
      profile.resolve(world);
    }
  }
};

// =============================================================================
// Performance Configuration
// =============================================================================

struct PerformanceConfig {
  // Activities to pre-compute (deterministic)
  // These will be computed once and cached (e.g., "residence", "work",
  // "school")
  std::vector<std::string> deterministic_activities;

  // Hybrid activities: Precompute venue, re-evaluate participation
  // Venue is cached, but participation is rolled fresh each time (e.g.,
  // "primary_activity")
  std::vector<std::string> hybrid_activities;

  // Activities to compute at runtime (stochastic)
  // These will be randomly selected each time slot (e.g., "leisure", "social")
  // If empty, all activities not in deterministic_activities are stochastic
  std::vector<std::string> stochastic_activities;

  // Pre-resolved bitmasks (populated by resolve())
  ActivityMask deterministic_mask = 0;
  ActivityMask hybrid_mask = 0;
  ActivityMask stochastic_mask = 0;
  bool masks_resolved = false;

  // Helper: Check if activity is hybrid by index (fast path)
  bool isHybridIdx(int16_t activity_idx) const {
    if (masks_resolved && activity_idx >= 0 && activity_idx < 128) {
      return (hybrid_mask >> activity_idx) & 1;
    }
    return false;
  }

  // Helper: Check if activity should be pre-computed by index (fast path)
  bool isDeterministicIdx(int16_t activity_idx,
                          const TimeSlot* slot = nullptr) const {
    if (masks_resolved && activity_idx >= 0 && activity_idx < 128) {
      if ((hybrid_mask >> activity_idx) & 1) return false;
      if (slot && slot->specified_activity.has_value()) {
        const auto& spec_act = slot->specified_activity.value();
        if (spec_act.cached_activity_idx == activity_idx &&
            spec_act.venue_type.has_value()) {
          return true;
        }
      }
      if (deterministic_mask != 0)
        return (deterministic_mask >> activity_idx) & 1;
      if (stochastic_mask != 0) return !((stochastic_mask >> activity_idx) & 1);
      return true;
    }
    return true;
  }

  void resolve(const WorldState& world);
};

// =============================================================================
// Parallel Execution Configuration
// =============================================================================

struct ParallelConfig {
  bool enabled = false;
  // Partitioning settings
  std::string partition_level = "MGU";  // Geographic level to partition on
  std::string centroids_file = "data/domain_decomposition/mgu_centroids.csv";
  std::string adjacency_file =
      "data/domain_decomposition/mgu_adjacency_graph.json";

  // METIS options
  double metis_imbalance_tolerance = 0.05;  // 5% imbalance allowed

  // Chunked loading settings (memory efficiency)
  size_t person_metadata_chunk_size =
      100000;  // Process person metadata in chunks of N people
  size_t geo_unit_chunk_size =
      500;  // Process domain loading in chunks of N geo_units (parallel)
};

// =============================================================================
// Complete Configuration
// =============================================================================

struct Config {
  SimulationConfig simulation;
  ScheduleConfig schedule;
  ContactMatrixConfig contact_matrices;
  ActivityPreferenceConfig activity_preferences;
  PerformanceConfig performance;
  ParallelConfig parallel;
  VaccinationConfig vaccination;
  CoordinatedEncounterConfig coordinated_encounters;

  void resolve(WorldState& world);
};

}  // namespace june
