#pragma once

#include <cstdint>
#include <map>
#include <unordered_map>
#include <vector>

#include "core/types.h"
#include "core/world_state.h"

namespace june {

// Who was at one Coordinated encounter, as it really happened: the people the
// encounter put there, minus anyone a follow rule moved away, plus the
// followers who went along with an attendee. Sorted by id, no repeats.
struct EncounterRecord {
  int32_t day = 0;
  uint8_t slot = 0;
  uint8_t type = 0;
  std::vector<PersonId> attendees;
  // How many of the attendees are followers. Used to decide which records the
  // ranks must share, and not stored.
  uint32_t followers = 0;
  // A number from the content, set when the record is stored
  uint64_t content_hash = 0;
};

// An encounter that met its threshold this slot, with everyone who was
// eligible for it on every rank, sorted. It is its host, type and slot.
struct InjectedEncounter {
  PersonId host = -1;
  uint8_t type = 0;
  uint8_t slot = 0;
  std::vector<PersonId> eligible;
};

// A follower a follow rule placed this slot, and the root host of its chain
struct FollowerPlacement {
  PersonId follower = -1;
  PersonId root = -1;
};

// The records of one slot, from where people finally are. A person an
// encounter stamped who a follow rule then moved is not an attendee. A follower
// whose root host is an attendee is one, of that encounter only. injected must
// be in the order the injection stamped in: a person who two encounters of the
// slot both asked belongs to the later one. Records with fewer than two people
// are left out. Sorted by the first attendee.
//
// Known limitation: a rank applies "the later one" only among the encounters
// it knows. If the later encounter has nobody on this rank, this rank never
// hears of it and keeps the person at the earlier one, so its people gain a
// false contact. Only extra contacts, never lost ones, and only with several
// ranks; rare (about 1 in 10^4 person-days with virtual encounters). Fixing it
// needs one more exchange per slot, judged not worth it for now.
std::vector<EncounterRecord> attendanceRecords(
    int32_t day, const std::vector<InjectedEncounter>& injected,
    const std::vector<FollowerPlacement>& placed);

// Puts records in a fixed order and drops repeats. Ranks that held the same
// encounter produce equal records, so this is how copies are merged.
void sortUniqueRecords(std::vector<EncounterRecord>& records);

// The people a person met at Coordinated encounters in the last days, kept as
// one record per encounter and a small reference per person on this rank.
// Only encounters with at least one person on this rank are stored. A record
// and a reference older than the retention are dropped when something is next
// added, never by a scan of the people.
class ContactWindow {
 public:
  void setRetention(int days) { retention_ = days; }
  int retention() const { return retention_; }

  // Stores the record if one of its attendees is on this rank
  void add(EncounterRecord record, const WorldState& world);

  // Everyone who attended an encounter of one of `types` with `person` on a day
  // from `from_day` on, as it stands on day `now`. Sorted, without `person`.
  std::vector<PersonId> contactsOf(PersonId person, int32_t from_day,
                                   int32_t now,
                                   const std::vector<uint8_t>& types) const;

  // Does a lookback from `from_day` reach days already forgotten on `now`?
  // Days before the run began were never lost.
  bool reachesPastRetention(int32_t from_day, int32_t now) const {
    const int32_t oldest = now - retention_;
    return oldest > 0 && from_day < oldest;
  }

  // Records kept, in a fixed order, for the checkpoint
  std::vector<EncounterRecord> sortedRecords() const;
  // A shard's records are collected, and finishRestore stores each distinct one
  // that has someone on this rank
  void restore(EncounterRecord record) {
    restoring_.push_back(std::move(record));
  }
  void finishRestore(const WorldState& world, int32_t now);

  // XOR over (person, record) pairs of the days still kept on `now`, so it is
  // the same at any rank count, unless someone was asked by two encounters in
  // one slot (see attendanceRecords)
  uint64_t stateHash(int32_t now) const;

  size_t recordCount() const;

 private:
  struct Ref {
    int32_t day;
    uint32_t index;
  };
  int retention_ = 0;
  std::map<int32_t, std::vector<EncounterRecord>> days_;
  std::unordered_map<PersonId, std::vector<Ref>> refs_;
  std::vector<EncounterRecord> restoring_;
};

}  // namespace june
