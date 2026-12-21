#include "core/encounter_plan.h"

#include <stdexcept>

namespace june {

EncounterPlan::EncounterPlan(std::vector<EncounterType> types,
                             std::vector<PlannedGroup> groups,
                             const std::vector<int16_t>& extra_visit_schedules,
                             std::vector<VirtualEncounterMatrix>
                                 extra_virtual_matrices)
    : types_(std::move(types)),
      groups_(std::move(groups)),
      switched_off_virtual_matrices_(std::move(extra_virtual_matrices)) {
  auto markVisit = [this](int16_t schedule_idx) {
    if (schedule_idx < 0) return;
    const auto hop = static_cast<size_t>(schedule_idx);
    if (is_visit_schedule_.size() <= hop) is_visit_schedule_.resize(hop + 1);
    is_visit_schedule_[hop] = true;
  };
  for (int16_t schedule_idx : extra_visit_schedules) markVisit(schedule_idx);
  for (size_t index = 0; index < types_.size(); ++index) {
    const EncounterType& type = types_[index];
    int16_t& slot = index_by_type_id_[type.type_id];
    if (slot >= 0)
      throw std::runtime_error("encounter plan: types '" +
                               types_[static_cast<size_t>(slot)].name +
                               "' and '" + type.name + "' share type id " +
                               std::to_string(type.type_id));
    slot = static_cast<int16_t>(index);

    if (type.visit_hop) markVisit(type.visit_hop->schedule_idx);
  }
}

std::vector<VirtualEncounterMatrix> EncounterPlan::virtualMatrices() const {
  std::vector<VirtualEncounterMatrix> matrices =
      switched_off_virtual_matrices_;
  for (const EncounterType& type : types_) {
    if (type.is_virtual)
      matrices.push_back({type.type_id, type.virtual_matrix_name});
  }
  return matrices;
}

}  // namespace june
