// Daily agenda: the day's finalised encounters, deduplicated, split by slot
// and ordered for clash resolution.

#include <algorithm>
#include <cstdint>
#include <vector>

#include "doctest.h"
#include "simulation/encounters/daily_agenda.h"

using namespace june;

namespace {
constexpr uint64_t kAgendaSeed = 42;

CoordinatedEncounter agendaEncounter(PersonId host, uint8_t type, int slot,
                                     std::vector<PersonId> participants) {
  CoordinatedEncounter enc{};
  enc.host_id = host;
  enc.encounter_type_id = type;
  enc.slot = slot;
  enc.participants = std::move(participants);
  return enc;
}

std::vector<uint64_t> agendaKeys(
    const std::vector<CoordinatedEncounter>& encounters) {
  std::vector<uint64_t> keys;
  for (const auto& e : encounters) keys.push_back(encounterKey(e));
  return keys;
}

std::vector<uint64_t> inClashOrder(std::vector<uint64_t> keys) {
  std::sort(keys.begin(), keys.end(), EncounterClashOrder{kAgendaSeed});
  return keys;
}
}  // namespace

TEST_CASE("agenda: each slot is in clash order") {
  // Arrival order does not matter: under MPI the remote encounters are
  // appended after the local ones.
  std::vector<CoordinatedEncounter> encounters = {
      agendaEncounter(1, 0, 0, {1, 2}), agendaEncounter(7, 0, 0, {3, 7}),
      agendaEncounter(4, 0, 0, {4, 5}), agendaEncounter(4, 1, 0, {4, 6}),
      agendaEncounter(9, 0, 2, {8, 9}), agendaEncounter(6, 0, 2, {6, 10}),
  };
  const auto agenda =
      june::encounters::DailyAgenda::build(encounters, kAgendaSeed);
  std::reverse(encounters.begin(), encounters.end());
  const auto reversed =
      june::encounters::DailyAgenda::build(encounters, kAgendaSeed);

  const std::vector<uint64_t> slot0 =
      inClashOrder({encounterKey(1, 0, 0), encounterKey(7, 0, 0),
                    encounterKey(4, 0, 0), encounterKey(4, 0, 1)});
  const std::vector<uint64_t> slot2 =
      inClashOrder({encounterKey(9, 2, 0), encounterKey(6, 2, 0)});
  CHECK(agendaKeys(agenda.slot(0)) == slot0);
  CHECK(agendaKeys(reversed.slot(0)) == slot0);
  CHECK(agenda.slot(1).empty());
  CHECK(agendaKeys(agenda.slot(2)) == slot2);
  CHECK(agendaKeys(reversed.slot(2)) == slot2);
  CHECK(agenda.slot(3).empty());
  CHECK(agenda.slot(-1).empty());
  CHECK(agenda.size() == 6);
}

TEST_CASE(
    "agenda: one participant list in one slot keeps the first in clash order") {
  // A mutual pair: A->B and B->A both accepted in slot 1. Only the first in
  // clash order survives; the same pair in another slot, or a different list
  // in the same slot, is a different encounter.
  const auto agenda = june::encounters::DailyAgenda::build(
      {
          agendaEncounter(2, 0, 1, {1, 2}),
          agendaEncounter(1, 0, 1, {1, 2}),
          agendaEncounter(1, 0, 0, {1, 2}),
          agendaEncounter(1, 1, 1, {1, 2, 3}),
      },
      kAgendaSeed);
  const uint64_t mutual_kept =
      inClashOrder({encounterKey(2, 1, 0), encounterKey(1, 1, 0)}).front();
  CHECK(agendaKeys(agenda.slot(0)) == std::vector{encounterKey(1, 0, 0)});
  CHECK(agendaKeys(agenda.slot(1)) ==
        inClashOrder({mutual_kept, encounterKey(1, 1, 1)}));
  CHECK(agenda.size() == 3);
}

TEST_CASE("agenda: an empty agenda has no encounters in any slot") {
  const june::encounters::DailyAgenda agenda;
  CHECK(agenda.slot(0).empty());
  CHECK(agenda.size() == 0);
  CHECK(june::encounters::DailyAgenda::build({}, kAgendaSeed).size() == 0);
}
