#pragma once

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

#include "core/config.h"

namespace june {

// One step a person must pass in a response. The probability takes the forms of
// a vaccine uptake (a number, filter rows or a CSV), and with none every person
// passes. `days_after` is the wait before this step is decided, and every step
// costs at least one day, so 0 and 1 both mean the next day.
struct ResponseGate {
  UptakeTable probability;
  int days_after = 0;

  int delayDays() const { return std::max(days_after, 1); }
};

// A rule of the case response file: when something happens to a person, what
// they must pass, and what is then done. Names are resolved at load, so every
// index below is valid for the run's disease and drugs.
struct ResponseSpec {
  std::string name;
  // Symptom tags: the response fires on the first entry into any of them
  std::vector<uint16_t> enters;
  std::vector<ResponseGate> gates;
  int drug_index = -1;
  int regimen_index = -1;
  // Same day requests for one person are served in this order, lowest first.
  // Unique across responses, so the order never depends on a name.
  int priority = 0;
  // A person this response requested fewer than this many days ago is skipped
  int cooldown_days = 0;

  // Days from the trigger to the course starting
  int minDaysToAction() const {
    if (gates.empty()) return 1;
    int days = 0;
    for (const auto& g : gates) days += g.delayDays();
    return days;
  }
};

}  // namespace june
