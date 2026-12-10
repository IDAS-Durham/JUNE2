#pragma once

#include <string>
#include <vector>

namespace june {

// The event types `output.recorded_event_types` may name, each the name of its
// `/events/<name>` table. Coordinated encounters are left out: they have their
// own switch, `output.save_coordinated_encounters`, because they are by far
// the largest table.
inline const std::vector<std::string>& recordableEventTypeNames() {
  static const std::vector<std::string> names = {
      "infections",          "symptom_changes", "deaths",
      "hospital_admissions", "icu_admissions",  "hospital_discharges",
      "vaccinations",        "relationships",   "follows",
      "treated_paths",       "tests",           "drug_courses",
      "campaign_days"};
  return names;
}

inline const std::string kCoordinatedEncountersTableName =
    "coordinated_encounters";

}  // namespace june
