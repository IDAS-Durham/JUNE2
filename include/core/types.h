#pragma once

#include <bitset>
#include <cmath>
#include <cstdint>
#include <deque>
#include <memory>
#include <string>
#include <variant>
#include <vector>

#include "core/applicable_policy_state.h"
#include "epidemiology/drug_course.h"
#include "epidemiology/emission/emission_record.h"
#include "epidemiology/transmission/transmission_record.h"
#include "epidemiology/vaccine.h"

namespace june {

// Variant type for dynamic properties
using PropertyValue =
    std::variant<std::monostate,        // None/null
                 bool,                  // Boolean
                 int32_t,               // Integer
                 double,                // Double
                 std::string,           // String
                 std::vector<int32_t>,  // List of ints (e.g. social_contacts)
                 std::vector<std::string>  // List of strings (e.g. unit names)
                 >;

// Forward declarations
struct Person;
struct Venue;
struct GeographicalUnit;
struct Subset;
struct ScheduleType;
class Infection;

// Type aliases for IDs
using PersonId = int32_t;
using VenueId = int32_t;

// Bitmask type for activity and venue-type index sets. __uint128_t supports up
// to 128 distinct names, which is well above the 32-name limit of uint32_t.
using ActivityMask = __uint128_t;
using GeoUnitId = int32_t;
using SubsetIndex = int32_t;

// Sentinel constants shared across core types and event logging.
constexpr PersonId kInvalidPersonId = -1;
constexpr VenueId kInvalidVenueId = -1;
constexpr uint8_t kDefaultEncounterTypeId =
    255;  // default (non-coordinated) encounter, not an error
constexpr uint8_t kUnknownVenueTypeId =
    255;  // venue type unresolvable (e.g. cross-rank lookup miss)
constexpr uint8_t kNoSymptomId =
    255;  // absent infector symptom — registries stay well under 255 entries
constexpr uint8_t kNoModeIndex =
    255;  // absent Transmission Mode — the disease loader caps modes below 255
constexpr int64_t kNoAllotment =
    -1;  // a vaccination campaign with no dose budget (unlimited)

// =============================================================================
// PendingInfection - Tracks infections that should be created later
// =============================================================================
struct PendingInfection {
  PersonId person_id;
  PersonId infector_id = kInvalidPersonId;
  double infection_time;
  uint8_t venue_type_id;
  uint8_t encounter_type_id = kDefaultEncounterTypeId;
  VenueId venue_id;
  int32_t home_array_index = -1;  // For lookup on home rank
  uint8_t infector_symptom_id =
      kNoSymptomId;  // Symptom ID of the infector at time of transmission
  uint8_t transmission_mode_index = kNoModeIndex;    // Transmission mode index
  InfectionSource source = InfectionSource::Person;  // What infected them
};

// =============================================================================
// VisitorInfo - Lightweight visitor data for transmission calculations
// =============================================================================
enum class Sex : uint8_t { MALE = 0, FEMALE = 1, UNKNOWN = 2 };

struct VisitorInfo {
  PersonId person_id;
  bool is_infected;
  // Susceptibility of the person on their home rank, in double so a visitor
  // reads exactly what a local person would
  double susceptibility;
  int32_t home_array_index = -1;  // For lookup on home rank
  float age = 0.0f;               // Contact-matrix binning, as for a Person
  Sex sex = Sex::UNKNOWN;
  uint16_t symptom_id = 0;
  double time_in_stage = 0.0;  // Compartmental deposition writeback only

  // What this Visitor emits this slot, computed on the sending rank, source
  // modifier applied.
  Emission emission;

  // Per mode, target modifier applied (from sending rank). Empty: none.
  std::vector<double> target_susceptibility;
  // Per mode; fomite entries unused (fomite deposits arrive pre-multiplied).
  // Empty: none.
  std::vector<double> deposition_source_multiplier;
};

// Special venue ID for infection seed events
constexpr VenueId INFECTION_SEED_VENUE_ID = -999;

// -----------------------------------------------------------------------------
// The virtual-venue id range
// -----------------------------------------------------------------------------
// A Virtual Encounter is held at no Venue, but still needs an identity for
// interaction grouping, MPI venue ownership and infection seeding. It borrows a
// reserved negative range of VenueId that encodes its host:
//
//     id = kVirtualVenueIdBase - host_id     (host_id >= 0)
//
// The range is the identity, not a sentinel — each host's virtual venue is
// distinct, which keeps two hosts' encounters in separate interaction groups,
// lets each rank claim only the virtual venues it hosts, and gives every
// encounter its own RNG stream. This is the only place the encoding is spelled
// out; no call site writes -1000 or a bare sign test.
constexpr VenueId kVirtualVenueIdBase = -1000;

constexpr VenueId makeVirtualVenueId(PersonId host_id) {
  return kVirtualVenueIdBase - host_id;
}

// True for the reserved virtual-encounter range only. Deliberately excludes the
// other negative VenueIds — kInvalidVenueId (-1) and INFECTION_SEED_VENUE_ID
// (-999) are not virtual venues.
constexpr bool isVirtualVenue(VenueId id) { return id <= kVirtualVenueIdBase; }

constexpr PersonId virtualVenueHost(VenueId id) {
  return static_cast<PersonId>(kVirtualVenueIdBase - id);
}

// "Has no parent Venue" — every negative VenueId, virtual or otherwise. A
// separate predicate from isVirtualVenue because some readers mean this
// weaker question.
constexpr bool occupiesNoVenue(VenueId id) { return id < 0; }

// =============================================================================
// GeographicalUnit - Represents a geographical region (SGU, MGU, LGU, etc.)
// =============================================================================
struct GeographicalUnit {
  GeoUnitId id;
  std::string name;
  uint8_t level_id;     // ID into geo_level_names
  GeoUnitId parent_id;  // -1 if root
  float latitude;
  float longitude;
};

// =============================================================================
// Immunity - Tracks immunity from past infections or vaccination
// =============================================================================

class VaccineTrajectory;  // Forward declaration

struct Immunity {
  // Natural immunity level (from infection, 0.0 to 1.0)
  double natural_level = 0.0;
  double natural_acquisition_time = -1.0;
  double natural_waning_rate = 0.0;

  // The infection that last ended in recovery: the day it began and the
  // position of its Trajectory in the disease. kNoTrajectory until then.
  static constexpr uint8_t kNoTrajectory = 255;
  float last_start_day = 0.0f;
  uint8_t last_trajectory = kNoTrajectory;
  // Whole days from the day last_start_day falls in to the day the symptom
  // onset of that infection falls in
  static constexpr uint16_t kNoOnset = 0xFFFF;
  uint16_t last_onset_offset = kNoOnset;

  // Get natural immunity level at given time
  double getNaturalLevel(double current_time) const {
    if (natural_acquisition_time < 0) return 0.0;
    double time_since = current_time - natural_acquisition_time;
    double waned_level =
        natural_level * std::exp(-natural_waning_rate * time_since);
    return waned_level > 0.0 ? waned_level : 0.0;
  }
};

// =============================================================================
// Schedule Entry - Represents a pre-computed or runtime activity
// =============================================================================
struct ScheduleEntry {
  int16_t activity_index;  // Index into Person::activity_names
  VenueId venue_id;  // Pre-computed venue (-1 if runtime selection needed)
  SubsetIndex
      subset_index;  // Pre-computed subset (-1 if runtime selection needed)
  bool is_deterministic;  // true = pre-computed, false = select at runtime

  ScheduleEntry()
      : activity_index(-1),
        venue_id(-1),
        subset_index(-1),
        is_deterministic(false) {}

  ScheduleEntry(int16_t act_idx, VenueId vid, SubsetIndex sid,
                bool deterministic)
      : activity_index(act_idx),
        venue_id(vid),
        subset_index(sid),
        is_deterministic(deterministic) {}
};

// =============================================================================
// Schedule Hop - Temporary or permanent departure from a Person's schedule
// =============================================================================
struct ScheduleHop {
  int16_t hopped_schedule_id =
      -1;  // index into ScheduleConfig::schedule_types; -1 = no hop
  int16_t return_schedule_id =
      -1;  // schedule to restore; -1 = person's original
  int16_t temp_slot_progress =
      0;  // monotonic absolute flat_slots index (not reset on day wrap)
  int16_t repeats_remaining =
      0;  // full-cycle repeats left (0 = final/only repeat)

  bool isActive() const { return hopped_schedule_id != -1; }
  // NB: no isTemporary() — temporariness is a ScheduleType property
  // (hopped.is_temporary), not derivable from these fields.

  // Begin a TEMPORARY auto-returning hop. Always starts at progress = 0.
  static ScheduleHop begin(int16_t hop_idx, int16_t return_idx,
                           int16_t repeats = 0) {
    return {hop_idx, return_idx, /*temp_slot_progress=*/0, repeats};
  }

  // Hop-start day from an explicit flat-slot index k. n = flat_slots.size().
  // Both advanceHoppedSchedule and findLastNonNullVenueOnHop pass
  // temp_slot_progress as it stood before the slot's increment.
  static int hopStartDay(int current_sim_day, int16_t n, int16_t k) {
    return current_sim_day - k / n;
  }

  // Effective return schedule: explicit return_schedule_id, else the person's
  // permanent schedule.
  int16_t effectiveReturnSchedule(int16_t permanent_schedule_id) const {
    return (return_schedule_id != -1) ? return_schedule_id
                                      : permanent_schedule_id;
  }

  // Advance by one slot. Returns true when the hop cycle completes (caller
  // auto-returns the person).
  bool advanceAndCheckComplete(int16_t n) {
    ++temp_slot_progress;
    if (temp_slot_progress % n != 0) return false;
    if (repeats_remaining > 0) {
      --repeats_remaining;
      return false;
    }
    return true;
  }

  // How many more advances until advanceAndCheckComplete(n) returns true, over
  // every repeat left. At least 1.
  int slotsLeft(int16_t n) const {
    return (repeats_remaining + 1) * n - temp_slot_progress % n;
  }

  // Immediate-onset only: record that slot 0 has been consumed without
  // evaluating completion (first auto-return check is on the next advance).
  void consumeSlot0() { ++temp_slot_progress; }

  // Begin a PERMANENT (non-auto-returning) hop: sets target, return = original.
  // Leaves progress/repeats untouched (caller sets
  // Person::cached_schedule_type_).
  void setPermanent(int16_t hop_idx) {
    hopped_schedule_id = hop_idx;
    return_schedule_id = -1;
  }

  // Overwrite only the hop target; leave return_schedule_id and all progress
  // fields intact. Freeze-in-place callers first save both targets into
  // FrozenPersonState so thaw can restore them; a temporal policy cutting a
  // hop short saves nothing, so the swap is final.
  void swapTarget(int16_t hop_idx) { hopped_schedule_id = hop_idx; }

  // Restore both target fields from a saved snapshot (thaw path).
  void restoreTargets(int16_t hopped_idx, int16_t return_idx) {
    hopped_schedule_id = hopped_idx;
    return_schedule_id = return_idx;
  }

  // Reset to the inactive default state.
  void clear() { *this = ScheduleHop{}; }
};

// =============================================================================
// Person - Represents an individual in the simulation
// =============================================================================
// Policies of one kind (symptom or temporal) a run may hold. Bit i of a
// PolicyMask is policy i of that kind.
inline constexpr size_t kMaxPoliciesPerKind = 128;
using PolicyMask = std::bitset<kMaxPoliciesPerKind>;

// A PolicyMask as 64-bit words, least significant first (checkpoint layout).
inline constexpr size_t kPolicyMaskWords = kMaxPoliciesPerKind / 64;
static_assert(kMaxPoliciesPerKind % 64 == 0);

inline uint64_t policyMaskWord(const PolicyMask& mask, size_t word_index) {
  return ((mask >> (64 * word_index)) & PolicyMask(~0ULL)).to_ullong();
}

inline void setPolicyMaskWord(PolicyMask& mask, size_t word_index,
                              uint64_t word) {
  mask &= ~(PolicyMask(~0ULL) << (64 * word_index));
  mask |= PolicyMask(word) << (64 * word_index);
}

struct Person {
  PersonId id;
  float age;
  Sex sex;                // Enum
  GeoUnitId geo_unit_id;  // Where they live (SGU level)
  uint32_t transmission_modifier_set_id = 0;

  // Schedule type - determines daily routine pattern
  uint16_t schedule_type_id = 0xFFFF;  // ID into schedule_type_names

  // +Cache schedule type pointer
  const ScheduleType* cached_schedule_type_ = nullptr;

  // Which policies can apply to this person (based on selection criteria) and
  // their Sticky Compliance on them. Opaque: read and write through
  // PolicyManager::applicablePolicies().
  ApplicablePolicyState applicable_policy_state;

  // Dynamic properties (ethnicity, comorbidities, work_mode, etc.)
  // Index into WorldState::person_properties flat table
  uint32_t properties_start = 0;
  uint8_t properties_count = 0;

  // Activity list: sparse flat storage to save memory
  // Only stores activities the person actually participates in
  struct ActivityMeta {
    int16_t activity_index;
    uint32_t venue_start;
    uint16_t venue_count;
  };
  uint32_t activity_meta_start = 0;
  uint16_t activity_meta_count = 0;

  // Pre-computed schedule flag (indices live in
  // WorldState::schedule_starts/counts)
  bool schedule_computed = false;

  // Schedule hop state. Inactive (no hop) when schedule_hop.isActive() false.
  ScheduleHop schedule_hop;

  // Per-day cached decision for activities listed in this person's
  // ScheduleType.linked_activities. All listed activities share one outcome
  // per (person, sim_day), e.g. an outbound route, a primary activity at
  // the destination, and a return route all agree on whether the person is
  // "in" today. Generic: the activities are named in YAML, no hardcoded
  // identifiers here.
  int32_t linked_activities_day = -1;  // sim day of cached decision; -1 = unset
  bool linked_activities_pass = false;  // cached outcome

  // Disease/infection tracking
  std::unique_ptr<Infection> infection;  // nullptr if not infected
  Immunity immunity;                     // Natural immunity tracking
  std::unique_ptr<VaccineTrajectory>
      vaccine_trajectory;  // Vaccine-induced immunity tracking
  // Drug courses the person is on or has just finished; null for most people
  std::unique_ptr<DrugCourses> drug_courses;

  // Figure out how susceptible someone is from natural immunity, vaccine and
  // drug courses
  double getSusceptibility(double current_time,
                           const std::string& disease_name) const {
    double natural_suscep = 1.0 - immunity.getNaturalLevel(current_time);
    double vaccine_efficacy = 0.0;
    if (vaccine_trajectory) {
      vaccine_efficacy =
          vaccine_trajectory->getEfficacy(current_time, disease_name, age);
    }
    double drug_efficacy = 0.0;
    if (drug_courses) {
      drug_efficacy =
          drug_courses->getEfficacy(current_time, disease_name, age);
    }
    return natural_suscep * (1.0 - vaccine_efficacy) * (1.0 - drug_efficacy);
  }

  // Death tracking
  bool is_dead = false;
  double death_time = -1.0;  // Simulation time when person died

  // Networks
  // Flat storage ranges: index into WorldState::network_partners and
  // network_meta
  struct NetworkMeta {
    uint16_t network_type_id;
    uint32_t partner_start;
    uint32_t partner_count;
  };
  uint32_t network_meta_start = 0;
  uint16_t network_meta_count = 0;

  uint32_t encounter_meta_start = 0;
  uint16_t encounter_meta_count = 0;
};

// Person is held per head of population; guard its size against regressions.
// 160 before the drug course pointer, 168 with it, 176 with the last infection
// record on Immunity (10.56 GB at 60 million).
static_assert(sizeof(Person) == 176, "Person size changed");

// =============================================================================
// Subset - A group of people/roles within a venue (e.g., kids or teachers in a
// classroom)
// =============================================================================
struct Subset {
  VenueId venue_id;
  SubsetIndex subset_index;
  uint16_t subset_type_id;  // ID into Subset::type_names

  // Flattened member storage: index into WorldState::subset_members
  uint32_t member_start = 0;
  uint32_t member_count = 0;
};

// =============================================================================
// Venue - A location where people gather (household, classroom, office, etc.)
// =============================================================================
struct Venue {
  VenueId id;
  uint8_t type_id;        // ID into type_names
  GeoUnitId geo_unit_id;  // Where venue is located
  uint32_t transmission_modifier_set_id = 0;
  VenueId parent_id =
      -1;  // -1 if no parent (e.g., school has classrooms as children)
  float latitude;
  float longitude;
  bool is_residence;

  // Dynamic properties: start index into WorldState::venue_properties
  uint32_t properties_start = 0;
  uint16_t properties_count = 0;

  // Subsets: start index into WorldState::subsets
  uint32_t subset_start = 0;
  uint16_t subset_count = 0;

  // Fomite transmission state: deposition history per fomite mode.
  // Outer index = local fomite mode index (0, 1, ... matching order of
  //   TransmissionModeType::Fomite entries in TransmissionParams::modes).
  // Each entry records when a batch of material was deposited and how much.
  // Entries older than FomiteConfig::max_age are pruned by
  // updateVenueFomites().
  struct DepositEvent {
    double time;
    double amount;
  };
  std::vector<std::deque<DepositEvent>> fomite_history;
};

// =============================================================================
// ActivityEntry - Raw activity map entry (person -> venue/subset mapping)
// =============================================================================
struct ActivityEntry {
  PersonId person_id;
  int32_t activity_index;  // Index into activity_names
  VenueId venue_id;
  SubsetIndex subset_index;
};

// =============================================================================
// PersonLocation - Tracks where a person is at current simulation time
// =============================================================================
struct PersonLocation {
  PersonId person_id = kInvalidPersonId;
  VenueId venue_id = kInvalidVenueId;
  SubsetIndex subset_index = -1;
  int16_t activity_index = -1;  // activity_names index
  uint8_t encounter_type_id =
      kDefaultEncounterTypeId;  // encounter_type_names index
  size_t person_array_index =
      static_cast<size_t>(-1);  // Direct access to world.people[idx]
};

}  // namespace june
