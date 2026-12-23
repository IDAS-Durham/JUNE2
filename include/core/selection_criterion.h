#pragma once

#include <algorithm>
#include <cstdint>
#include <ranges>
#include <string>
#include <vector>

#include "core/types.h"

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

}  // namespace june
