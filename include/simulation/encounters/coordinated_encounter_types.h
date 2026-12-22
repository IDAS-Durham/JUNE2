#pragma once

#include <cstdint>
#include <stdexcept>
#include <string>
#include <vector>

#include "core/types.h"
#include "utils/deterministic_rng.h"

namespace june {

// =============================================================================
// MPI Network Exchange Structures for Coordinated Encounters
// =============================================================================

// Status codes for encounter replies (uint8_t for minimal struct size & fast
// comparison)
enum class ReplyStatus : uint8_t {
  ACCEPTED = 0,
  REJECTED_NOT_FOUND,
  REJECTED_DEAD,
  REJECTED_ALREADY_COMMITTED,
  REJECTED_SCHEDULE_CONFLICT,
  REJECTED_DECLINED,
  // The encounter is off, whatever its min_attendees: its host and invitee
  // are not to meet in it. Not a refusal, so not a rejection.
  WITHDRAWN
};

struct EncounterProposal {
  PersonId host_id;
  PersonId invitee_id;

  // Geometry
  VenueId venue_id;
  // World venue type of venue_id, for the policy venue gate. A virtual
  // encounter is at no Venue, so carries kUnknownVenueTypeId.
  int venue_type_id;

  // Temporal Data
  int slot;
  uint8_t encounter_type_id;
};

// A reply is the proposal it answers plus the invitee's answer.
struct EncounterReply : EncounterProposal {
  ReplyStatus status;
};

struct CoordinatedEncounter {
  PersonId host_id;
  VenueId venue_id;
  int venue_type_id;
  int slot;
  uint8_t encounter_type_id;
  // Host's subset at venue_id, resolved on the host's rank at finalize. The
  // host's subset is copied to every injected participant so all participants
  // use the host's subgroup during binning. Virtual venues have no subset, so
  // the sentinel remains -1.
  SubsetIndex host_subset_index = -1;

  // Host and accepted invitees, sorted by id with no repeats. Callers rely on
  // the order: log rows follow it.
  std::vector<PersonId> participants;
};

// An encounter is one host's meeting of one encounter type in one slot, so
// (host, slot, type) is its exact key. The key is computed from those fields,
// never stored, so it cannot disagree with them.
//
//   bits 49..14  host_id  (36 bits)
//   bits 13..8   slot     (6 bits, 0..kMaxSlotsPerDay-1)
//   bits  7..0   type     (8 bits, encounter_type_id)
inline constexpr int kEncounterKeyTypeBits = 8;
inline constexpr int kEncounterKeySlotBits = 6;
inline constexpr int kEncounterKeyHostBits = 36;
inline constexpr int kEncounterKeyBits =
    kEncounterKeyTypeBits + kEncounterKeySlotBits + kEncounterKeyHostBits;

namespace encounter_key_detail {
inline void checkFits(const char* what, const char* name, int64_t value,
                      int bits) {
  if (value < 0 || value >= (int64_t{1} << bits))
    throw std::runtime_error(std::string(what) + ": " + name + " " +
                             std::to_string(value) + " does not fit in " +
                             std::to_string(bits) + " bits (limit " +
                             std::to_string((int64_t{1} << bits) - 1) + ")");
}
}  // namespace encounter_key_detail

// Throws for a field that does not fit; nothing is clamped or wrapped,
// because a wrapped key would name another encounter.
inline uint64_t encounterKey(int64_t host_id, int64_t slot,
                             int64_t encounter_type_id) {
  using encounter_key_detail::checkFits;
  checkFits("coordinated encounter key", "host_id", host_id,
            kEncounterKeyHostBits);
  checkFits("coordinated encounter key", "slot", slot, kEncounterKeySlotBits);
  checkFits("coordinated encounter key", "encounter_type_id", encounter_type_id,
            kEncounterKeyTypeBits);
  return (static_cast<uint64_t>(host_id)
          << (kEncounterKeySlotBits + kEncounterKeyTypeBits)) |
         (static_cast<uint64_t>(slot) << kEncounterKeyTypeBits) |
         static_cast<uint64_t>(encounter_type_id);
}

template <typename Record>
uint64_t encounterKey(const Record& record) {
  return encounterKey(record.host_id, record.slot, record.encounter_type_id);
}

struct EncounterKeyParts {
  uint64_t host_id;
  int slot;
  int encounter_type_id;
};

inline EncounterKeyParts unpackEncounterKey(uint64_t key) {
  const uint64_t slot_mask = (uint64_t{1} << kEncounterKeySlotBits) - 1;
  const uint64_t type_mask = (uint64_t{1} << kEncounterKeyTypeBits) - 1;
  return {key >> (kEncounterKeySlotBits + kEncounterKeyTypeBits),
          static_cast<int>((key >> kEncounterKeyTypeBits) & slot_mask),
          static_cast<int>(key & type_mask)};
}

// Clash order: the order an invitee weighs one slot's proposals in (the first
// accepted takes the slot), which of a mutual pair is held if both accept, and
// the order one slot's encounters are injected in. Ordering by the key alone
// would settle every clash by host id, so this orders by a seeded hash of the
// key, ties broken by the key: a total order, the same at any rank count, and
// different for each random seed.
struct EncounterClashOrder {
  uint64_t random_seed;
  bool operator()(uint64_t a, uint64_t b) const {
    const uint64_t ha = mix_seed(random_seed, a, 0xC1A5'0DE7ULL);
    const uint64_t hb = mix_seed(random_seed, b, 0xC1A5'0DE7ULL);
    return ha != hb ? ha < hb : a < b;
  }
};

// The id stamped on every row of one finalised encounter in the
// coordinated_encounters dataset: the day above the encounter key. It is
// built from what the encounter is, so the same encounter gets the same id at
// any rank count.
//
//   bits 61..50  day  (12 bits, absolute simulation day, up to 4095)
//   bits 49..0   encounter key
//
// 62 bits in all, so the value is always positive when read as a signed
// 64 bit integer.
inline constexpr int kGroupIdDayBits = 12;

inline uint64_t encounterGroupId(int64_t day, uint64_t key) {
  encounter_key_detail::checkFits("coordinated encounter group_id", "day", day,
                                  kGroupIdDayBits);
  if (key >> kEncounterKeyBits)
    throw std::runtime_error("coordinated encounter group_id: key " +
                             std::to_string(key) + " does not fit in " +
                             std::to_string(kEncounterKeyBits) + " bits");
  return (static_cast<uint64_t>(day) << kEncounterKeyBits) | key;
}

struct EncounterGroupIdParts {
  int day;
  uint64_t key;
};

inline EncounterGroupIdParts unpackEncounterGroupId(uint64_t id) {
  return {static_cast<int>(id >> kEncounterKeyBits),
          id & ((uint64_t{1} << kEncounterKeyBits) - 1)};
}

}  // namespace june
