#include <algorithm>
#include <cstdint>
#include <set>
#include <stdexcept>
#include <tuple>
#include <vector>

#include "doctest.h"
#include "simulation/encounters/coordinated_encounter_types.h"

using namespace june;

TEST_CASE("encounter key round trips through host, slot and type") {
  for (const auto& [host, slot, type] :
       std::vector<std::tuple<int64_t, int, int>>{
           {0, 0, 0},
           {1, 2, 3},
           {(int64_t{1} << 36) - 1, 63, 255},
           {123456789, 17, 4}}) {
    const uint64_t key = encounterKey(host, slot, type);
    CHECK(key < (uint64_t{1} << kEncounterKeyBits));
    const auto parts = unpackEncounterKey(key);
    CHECK(parts.host_id == static_cast<uint64_t>(host));
    CHECK(parts.slot == slot);
    CHECK(parts.encounter_type_id == type);
  }
}

TEST_CASE("encounter key is exact: distinct encounters never share one") {
  std::set<uint64_t> keys;
  size_t count = 0;
  for (int64_t host : {0, 1, 2, 1000, 1001})
    for (int slot : {0, 1, 63})
      for (int type : {0, 1, 255}) {
        keys.insert(encounterKey(host, slot, type));
        ++count;
      }
  CHECK(keys.size() == count);
}

TEST_CASE("encounter key rejects a field that does not fit") {
  CHECK_THROWS_WITH_AS(
      encounterKey(int64_t{1} << 36, 0, 0),
      doctest::Contains("host_id 68719476736 does not fit in 36"),
      std::runtime_error);
  CHECK_THROWS_WITH_AS(encounterKey(0, 64, 0),
                       doctest::Contains("slot 64 does not fit in 6 bits"),
                       std::runtime_error);
  CHECK_THROWS_WITH_AS(
      encounterKey(0, 0, 256),
      doctest::Contains("encounter_type_id 256 does not fit in 8"),
      std::runtime_error);
  CHECK_THROWS_AS(encounterKey(-1, 0, 0), std::runtime_error);
  CHECK_THROWS_AS(encounterKey(0, -1, 0), std::runtime_error);
}

TEST_CASE("group_id round trips through day and key") {
  for (const auto& [day, key] : std::vector<std::pair<int, uint64_t>>{
           {0, 0},
           {1, encounterKey(3, 2, 1)},
           {4095, (uint64_t{1} << kEncounterKeyBits) - 1}}) {
    const uint64_t id = encounterGroupId(day, key);
    CHECK(id < (uint64_t{1} << 62));
    const auto parts = unpackEncounterGroupId(id);
    CHECK(parts.day == day);
    CHECK(parts.key == key);
  }
}

TEST_CASE("group_id rejects a day or key that does not fit") {
  CHECK_NOTHROW(encounterGroupId(4095, 0));
  CHECK_THROWS_WITH_AS(encounterGroupId(4096, 0),
                       doctest::Contains("day 4096 does not fit in 12 bits"),
                       std::runtime_error);
  CHECK_THROWS_AS(encounterGroupId(-1, 0), std::runtime_error);
  CHECK_THROWS_AS(encounterGroupId(0, uint64_t{1} << kEncounterKeyBits),
                  std::runtime_error);
}

TEST_CASE("clash order is a total order that depends on the seed") {
  std::vector<uint64_t> keys;
  for (int64_t host = 0; host < 200; ++host)
    keys.push_back(encounterKey(host, 5, 0));

  const EncounterClashOrder order{7};
  for (size_t i = 0; i < keys.size(); ++i) {
    CHECK_FALSE(order(keys[i], keys[i]));
    for (size_t j = i + 1; j < keys.size(); ++j)
      CHECK(order(keys[i], keys[j]) != order(keys[j], keys[i]));
  }

  // Not host order, so a clash is not always settled by the higher host id,
  // and a different seed gives a different order
  auto sorted = keys;
  std::sort(sorted.begin(), sorted.end(), order);
  CHECK(sorted != keys);
  auto reseeded = keys;
  std::sort(reseeded.begin(), reseeded.end(), EncounterClashOrder{8});
  CHECK(reseeded != sorted);
}
