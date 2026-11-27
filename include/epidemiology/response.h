#pragma once

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

#include "core/config.h"

namespace june {

// One way two people count as in contact: they are registered to the same
// venue for a named activity. Names are resolved against the world when the
// runner starts. With `venue_types` only venues of those types count, and no
// counted venue may hold more than `max_group_size` people.
struct ContactLink {
  std::string activity;
  int16_t activity_index = -1;
  int max_group_size = 0;
  std::vector<std::string> venue_types;  // empty: every type
  std::vector<uint8_t> venue_type_ids;   // venue_types in the world
  bool countsVenueType(uint8_t type) const {
    return venue_type_ids.empty() ||
           std::find(venue_type_ids.begin(), venue_type_ids.end(), type) !=
               venue_type_ids.end();
  }
};

// A named list of links. A person's contacts are everyone any link reaches.
struct ContactCategory {
  std::string name;
  std::vector<ContactLink> links;
};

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
  // Who is offered: -1 is the person who triggered, otherwise the index of a
  // contact category and the household-style lookup of their contacts
  int contact_category = -1;
  // Contacts must match all of these when their first gate is decided
  std::vector<SelectionCriterion> selection;
  // ...and must not match all of these (so "not recently recovered" can be
  // written, which a filter that must match cannot say)
  std::vector<SelectionCriterion> exclude;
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
