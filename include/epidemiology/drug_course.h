#pragma once

#include <algorithm>
#include <cmath>
#include <string>
#include <unordered_map>
#include <vector>

#include "epidemiology/vaccine.h"

namespace june {

// One way of giving a drug. The shape is the dose shape: nothing before onset,
// a ramp to the peak, the peak until waning, a fall to zero at the finish, and
// no effect after that. Drug and regimen names are the author's.
struct Regimen {
  std::string name;
  int drug_index = -1;
  int regimen_index = -1;

  double days_to_onset = 0.0;
  double days_to_effective = 0.0;
  double days_to_waning = 0.0;
  double days_to_finished = 0.0;

  // Susceptibility cut per disease and age band
  std::unordered_map<std::string, std::vector<AgeEfficacy>> infection_efficacy;
  // Cut on onward transmission, one value per transmission mode of the
  // disease. Empty means no cut.
  std::vector<double> infectiousness_cut;
  // Drugs this regimen may run beside, as indices into the drug list
  std::vector<int> compatible_with;

  double curve(double days_since_start, double peak) const {
    return milestoneCurve(days_since_start, days_to_onset, days_to_effective,
                          days_to_waning, days_to_finished, peak, 0.0);
  }
  double susceptibilityCut(double days_since_start,
                           const std::string& disease_name, float age) const {
    const auto it = infection_efficacy.find(disease_name);
    double peak = 0.0;
    if (it == infection_efficacy.end() || !peakForAge(it->second, age, peak))
      return 0.0;
    return curve(days_since_start, peak);
  }
  double sourceCut(double days_since_start, size_t mode) const {
    if (mode >= infectiousness_cut.size()) return 0.0;
    return curve(days_since_start, infectiousness_cut[mode]);
  }
};

struct DrugCourse {
  const Regimen* regimen = nullptr;
  double start_day = 0.0;
  // The priority of the response that gave the course. It breaks a tie between
  // two courses that take effect at the same moment.
  int priority = 0;

  bool finishedAt(double day) const {
    return day - start_day >= regimen->days_to_finished;
  }
};

// A person's courses. Courses of different drugs that run together multiply.
struct DrugCourses {
  std::vector<DrugCourse> courses;

  // Combined susceptibility cut at `time`
  double getEfficacy(double time, const std::string& disease_name,
                     float age) const {
    double left = 1.0;
    for (const auto& c : courses)
      left *= 1.0 - c.regimen->susceptibilityCut(time - c.start_day,
                                                 disease_name, age);
    return 1.0 - left;
  }

  // Factor on onward transmission for one mode. A cut changes at whole days
  // only, so it is worked out at the start of the day `time` falls in.
  double sourceMultiplier(double time, size_t mode) const {
    const double day = std::floor(time);
    double left = 1.0;
    for (const auto& c : courses)
      left *= 1.0 - c.regimen->sourceCut(day - c.start_day, mode);
    return left;
  }

  bool anyUnfinishedAt(double day) const {
    return std::any_of(courses.begin(), courses.end(),
                       [&](const DrugCourse& c) { return !c.finishedAt(day); });
  }
};

}  // namespace june
