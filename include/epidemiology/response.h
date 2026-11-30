#pragma once

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "core/config.h"
#include "epidemiology/policy_trigger.h"
#include "epidemiology/vaccine.h"

namespace june {

// One way two people count as in contact. A shared venue link: they are
// registered to the same venue for a named activity (with `venue_types` only
// venues of those types count, and no counted venue may hold more than
// `max_group_size` people). A network link: they are partners in a named
// Network. An encounters link: they attended the same Coordinated encounter of
// one of the listed types, on a day within `lookback_days` of the lookback
// anchor. Names are resolved against the world when the runner starts.
struct ContactLink {
  enum Kind : uint8_t { SharedVenue = 0, Network = 1, Encounters = 2 };
  Kind kind = SharedVenue;
  std::string activity;
  int16_t activity_index = -1;
  int max_group_size = 0;
  std::vector<std::string> venue_types;  // empty: every type
  std::vector<uint8_t> venue_type_ids;   // venue_types in the world
  int table = -1;  // the runner's member table for this link, once resolved
  bool countsVenueType(uint8_t type) const {
    return venue_type_ids.empty() ||
           std::find(venue_type_ids.begin(), venue_type_ids.end(), type) !=
               venue_type_ids.end();
  }
  std::string network;
  int network_index = -1;
  std::vector<std::string> encounter_types;
  std::vector<uint8_t> encounter_type_ids;  // encounter_types in the world
  int lookback_days = 0;
};

// A named list of links. A person's contacts are everyone any link reaches.
struct ContactCategory {
  std::string name;
  std::vector<ContactLink> links;
};

// A named kind of test. A person who is infected tests positive with the
// sensitivity at their days since infection, times the test_height of their
// Trajectory. A person never infected tests positive at 1 - specificity. The
// curve has the shape of a vaccine dose: nothing before onset, a ramp to the
// peak, the peak until waning, a fall to `after_finished` by the finish.
struct TestSpec {
  std::string name;
  double specificity = 1.0;
  int result_days_after = 1;
  double days_to_onset = 0.0;
  double days_to_effective = 0.0;
  double days_to_waning = 0.0;
  double days_to_finished = 0.0;
  double peak = 1.0;
  double after_finished = 0.0;

  // Every step costs at least a day, so 0 and 1 both mean the next day
  int resultDelayDays() const { return std::max(result_days_after, 1); }
  double sensitivity(double days_since_infection) const {
    return milestoneCurve(days_since_infection, days_to_onset,
                          days_to_effective, days_to_waning, days_to_finished,
                          peak, after_finished);
  }
};

// Where a lookback counts back from when a person has no symptom onset
enum class IfNoOnset : uint8_t { SampleDay = 0, ResponseDay = 1 };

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
  // Or it fires when a positive test result comes back, for a test requested
  // by one of `requested_by` (indices of responses) or by any response
  bool on_test_positive = false;
  // Or it fires on a fixed day of every period of `every_days` days. A person's
  // day comes from a hash of their id, or is the first day of the period for
  // everyone with `same_day`. 0 when the response does not fire this way.
  int every_days = 0;
  bool same_day = false;
  // The subjects are the people matching `selection` and `exclude` (self for
  // an enters or test_positive response, which has no group)
  bool group = false;
  bool requested_by_any = false;
  std::vector<int> requested_by;
  // A positive result for someone who has died still traces their contacts
  bool trace_if_dead = false;
  // The lookback counts back from the person's symptom onset
  bool lookback_onset = false;
  IfNoOnset if_no_onset = IfNoOnset::SampleDay;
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
  // The action is a test sample when this is set, and no drug is given
  int test_index = -1;
  // Same day requests for one person are served in this order, lowest first.
  // Unique across responses, so the order never depends on a name.
  int priority = 0;
  // A person this response requested fewer than this many days ago is skipped
  int cooldown_days = 0;
  // The response asks for nothing while this trigger is off. The text is kept
  // until the observed metrics are known, then read into the trigger, which
  // holds the state the way a Policy's does ("closed" means on).
  std::string active_when_yaml;
  std::optional<PolicyTrigger> active_when;
  bool switchedOff() const { return active_when && !active_when->closed; }
  // Days a request for a drug with a stock waits for it, 0 drops it at once.
  // -1 when the drug has no stock.
  int max_wait_days = -1;

  // Days from the trigger to the course starting
  int minDaysToAction() const {
    if (gates.empty()) return 1;
    int days = 0;
    for (const auto& g : gates) days += g.delayDays();
    return days;
  }
};

}  // namespace june
