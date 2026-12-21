// The encounter plan: every encounter type resolved once, looked up by id.
#include <stdexcept>

#include "core/encounter_plan.h"
#include "doctest.h"

using namespace june;

namespace {

EncounterType typeOf(const std::string& name, uint8_t type_id) {
  EncounterType type;
  type.name = name;
  type.type_id = type_id;
  return type;
}

}  // namespace

TEST_CASE("encounter plan: one lookup by type id, types kept in order") {
  const EncounterPlan plan(
      {typeOf("first", 7), typeOf("second", 2), typeOf("third", 0)}, {});

  REQUIRE(plan.types().size() == 3);
  CHECK(plan.types()[0].name == "first");
  CHECK(plan.types()[2].name == "third");
  REQUIRE(plan.find(7) != nullptr);
  CHECK(plan.find(7)->name == "first");
  CHECK(plan.find(2)->name == "second");
  CHECK(plan.find(0)->name == "third");
  CHECK(plan.find(1) == nullptr);
  CHECK(plan.find(255) == nullptr);
  CHECK(EncounterPlan().find(0) == nullptr);
}

TEST_CASE("encounter plan: two types sharing an id are refused") {
  CHECK_THROWS_AS(EncounterPlan({typeOf("a", 4), typeOf("b", 4)}, {}),
                  std::runtime_error);
}

TEST_CASE("encounter plan: visit schedules come from the types' hops") {
  EncounterType visit = typeOf("visit", 0);
  visit.visit_hop = VisitHop{3, -1, 1, 2};
  const EncounterPlan plan({visit, typeOf("plain", 1)}, {});
  CHECK(plan.isVisitSchedule(3));
  CHECK_FALSE(plan.isVisitSchedule(2));
  CHECK_FALSE(plan.isVisitSchedule(4));
  CHECK_FALSE(plan.isVisitSchedule(-1));
}

TEST_CASE("encounter plan: a switched-off def's hop is still a visit") {
  const EncounterPlan plan({typeOf("plain", 1)}, {}, {5});
  CHECK(plan.isVisitSchedule(5));
  CHECK_FALSE(plan.isVisitSchedule(3));
}

TEST_CASE("encounter plan: virtual types list the matrix they mix under") {
  EncounterType named = typeOf("named", 5);
  named.is_virtual = true;
  named.virtual_matrix_name = "romance";
  EncounterType unnamed = typeOf("unnamed", 6);
  unnamed.is_virtual = true;
  unnamed.virtual_matrix_name = "unnamed";
  const EncounterPlan plan({named, typeOf("physical", 1), unnamed}, {});

  const auto matrices = plan.virtualMatrices();
  REQUIRE(matrices.size() == 2);
  CHECK(matrices[0].encounter_type_id == 5);
  CHECK(matrices[0].matrix_name == "romance");
  CHECK(matrices[1].encounter_type_id == 6);
  CHECK(matrices[1].matrix_name == "unnamed");
}

TEST_CASE("encounter plan: a switched-off virtual def keeps its matrix") {
  EncounterType on = typeOf("on", 5);
  on.is_virtual = true;
  on.virtual_matrix_name = "on";
  const EncounterPlan plan({on}, {}, {}, {{7, "call"}});
  CHECK(plan.find(7) == nullptr);
  const auto matrices = plan.virtualMatrices();
  REQUIRE(matrices.size() == 2);
  CHECK(matrices[0].encounter_type_id == 7);
  CHECK(matrices[0].matrix_name == "call");
  CHECK(matrices[1].encounter_type_id == 5);
}
