#include "epidemiology/response_runner.h"

#include <algorithm>
#include <cmath>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <tuple>

#include "epidemiology/epidemiology.h"
#include "utils/deterministic_rng.h"
#include "utils/mpi_utils.h"

namespace june {

namespace {

// Tags so the stream of a gate and the stream of a treated path are never the
// same number as each other or as any other keyed stream
constexpr uint64_t kGateTag = 0x6A7E5ULL;
constexpr uint64_t kPathTag = 0x9A74ULL;

// Gate failures of one kind, counted over the people of this rank
struct GateCheck {
  int64_t checked = 0;
  int64_t failed = 0;
  int64_t lowest = std::numeric_limits<int64_t>::max();
};

}  // namespace

ResponseRunner::ResponseRunner(DrugManager& drugs, Epidemiology& epidemiology,
                               WorldState& world, const Disease& disease,
                               uint64_t seed)
    : drugs_(drugs),
      epidemiology_(epidemiology),
      world_(world),
      disease_(disease),
      seed_(seed) {
  const auto& responses = drugs_.config().responses;
  last_request_.resize(responses.size());
  counters_.responses.resize(responses.size());
  for (size_t r = 0; r < responses.size(); ++r)
    counters_.responses[r].failed_gate.assign(responses[r].gates.size(), 0);
}

void ResponseRunner::resolveGates() {
  auto& responses = drugs_.config().responses;
  // One check per gate, in file order, so every rank sums the same list
  std::vector<GateCheck> checks;
  for (auto& response : responses)
    for (size_t g = 0; g < response.gates.size(); ++g) {
      response.gates[g].probability.resolve(
          world_,
          "response '" + response.name + "' gate " + std::to_string(g + 1));
      GateCheck check;
      for (const Person& person : world_.people) {
        if (person.is_dead) continue;
        ++check.checked;
        if (response.gates[g].probability.probability(person, world_)) continue;
        ++check.failed;
        check.lowest = std::min<int64_t>(check.lowest, person.id);
      }
      checks.push_back(check);
    }
  // Every rank adds up the same numbers and throws the same text, or the ones
  // that found nothing would wait for the one that threw
  size_t at = 0;
  for (const auto& response : responses)
    for (size_t g = 0; g < response.gates.size(); ++g, ++at) {
      GateCheck& check = checks[at];
      check.checked = mpi_runtime::globalSum(check.checked);
      check.failed = mpi_runtime::globalSum(check.failed);
      check.lowest = mpi_runtime::globalMin(check.lowest);
      if (check.failed > 0)
        throw std::runtime_error(
            "response '" + response.name + "' gate " + std::to_string(g + 1) +
            ": no probability row matches person " +
            std::to_string(check.lowest) + ". " + std::to_string(check.failed) +
            " of " + std::to_string(check.checked) +
            " people checked failed. Add a row with empty filters as a "
            "catch-all.");
    }
}

void ResponseRunner::resolveContacts() {
  auto& config = drugs_.config();
  // One check per link, in file order, so every rank sums the same list
  struct LinkCheck {
    int64_t registered = 0;  // people with a venue for the activity
    int64_t split = 0;       // venue missing or in another geographical unit
    int64_t lowest = std::numeric_limits<int64_t>::max();
    int64_t too_big = 0;  // counted venues over max_group_size
    int64_t big_venue =
        std::numeric_limits<int64_t>::max();  // lowest id of those
    int64_t big_size = 0;                     // its people here
  };
  std::vector<LinkCheck> checks;
  for (auto& category : config.contact_categories)
    for (auto& link : category.links) {
      const std::string where = "contact category '" + category.name +
                                "' link 'shared_venue " + link.activity + "'";
      const int index = world_.getActivityIndex(link.activity);
      if (index < 0)
        throw std::runtime_error(where + ": the world has no activity '" +
                                 link.activity + "'");
      link.activity_index = static_cast<int16_t>(index);
      link.venue_type_ids.clear();
      for (const std::string& type : link.venue_types) {
        const auto& names = world_.venue_type_names;
        const auto at = std::find(names.begin(), names.end(), type);
        if (at == names.end())
          throw std::runtime_error(where + ": the world has no venue type '" +
                                   type + "'");
        link.venue_type_ids.push_back(static_cast<uint8_t>(at - names.begin()));
      }
      LinkCheck check;
      std::vector<VenueId> counted;  // one entry per registration
      for (const Person& person : world_.people) {
        const auto venues =
            world_.getActivityVenues(person, link.activity_index);
        if (!venues.empty()) ++check.registered;
        for (const auto& [venue_id, subset] : venues) {
          const Venue* venue = world_.getVenue(venue_id);
          // Held whole by one rank means the venue and its people share a
          // geographical unit, which fails the same way at any rank count
          if (venue && venue->geo_unit_id == person.geo_unit_id) {
            if (link.countsVenueType(venue->type_id))
              counted.push_back(venue_id);
            continue;
          }
          ++check.split;
          check.lowest = std::min<int64_t>(check.lowest, person.id);
        }
      }
      // A venue is held whole by one rank, so its count here is complete
      std::sort(counted.begin(), counted.end());
      for (size_t lo = 0; lo < counted.size();) {
        size_t hi = lo;
        while (hi < counted.size() && counted[hi] == counted[lo]) ++hi;
        if (static_cast<int>(hi - lo) > link.max_group_size) {
          ++check.too_big;
          if (counted[lo] < check.big_venue) {
            check.big_venue = counted[lo];
            check.big_size = static_cast<int64_t>(hi - lo);
          }
        }
        lo = hi;
      }
      checks.push_back(check);
    }
  for (auto& response : config.responses) {
    for (auto& criterion : response.selection)
      criterion.resolveOrThrow(
          world_, "response '" + response.name + "' subjects selection");
    for (auto& criterion : response.exclude)
      criterion.resolveOrThrow(
          world_, "response '" + response.name + "' subjects exclude");
  }

  size_t at = 0;
  for (const auto& category : config.contact_categories)
    for (const auto& link : category.links) {
      LinkCheck& check = checks[at++];
      check.registered = mpi_runtime::globalSum(check.registered);
      check.split = mpi_runtime::globalSum(check.split);
      check.lowest = mpi_runtime::globalMin(check.lowest);
      check.too_big = mpi_runtime::globalSum(check.too_big);
      // Only the rank that holds the lowest such venue knows how big it is
      const int64_t lowest_big = mpi_runtime::globalMin(check.big_venue);
      check.big_size = mpi_runtime::globalSum(
          check.big_venue == lowest_big ? check.big_size : 0);
      check.big_venue = lowest_big;
      const std::string where = "contact category '" + category.name +
                                "' link 'shared_venue " + link.activity + "'";
      if (check.registered == 0)
        throw std::runtime_error(
            where + ": nobody is registered to a venue for activity '" +
            link.activity +
            "', so it links no one. Venues made on the fly and transport lines "
            "have no fixed members and cannot be a link.");
      if (check.too_big > 0)
        throw std::runtime_error(
            where + ": venue " + std::to_string(check.big_venue) + " holds " +
            std::to_string(check.big_size) +
            " people, more than max_group_size " +
            std::to_string(link.max_group_size) + ". " +
            std::to_string(check.too_big) +
            " venues are over the limit. Raise max_group_size, or limit the "
            "link to the venue types that are real groups with venue_types.");
      if (check.split > 0)
        throw std::runtime_error(
            where + ": person " + std::to_string(check.lowest) +
            " is registered for the activity to a venue that is missing or in "
            "another geographical unit than the person, so the venue is not "
            "held whole by one rank. " +
            std::to_string(check.split) + " registrations checked failed.");
    }
}

std::vector<PersonId> ResponseRunner::contactsOf(const Person& index,
                                                 int category) const {
  std::vector<PersonId> out;
  const ContactCategory& cat =
      drugs_.config().contact_categories.at(static_cast<size_t>(category));
  for (const ContactLink& link : cat.links)
    for (const auto& [venue_id, subset] :
         world_.getActivityVenues(index, link.activity_index)) {
      const Venue* venue = world_.getVenue(venue_id);
      if (!venue)
        throw std::runtime_error("contact category '" + cat.name + "': venue " +
                                 std::to_string(venue_id) + " of person " +
                                 std::to_string(index.id) +
                                 " is not on this rank");
      if (!link.countsVenueType(venue->type_id)) continue;
      for (const Subset& part : world_.getSubsets(*venue))
        for (const PersonId id : world_.getSubsetMembers(part)) {
          if (id == index.id) continue;
          // A subset can list people from other ranks, such as staff who live
          // elsewhere. Everyone registered to this venue for a linked activity
          // is on this rank, which resolveContacts checks, so they are not
          // contacts through it.
          const Person* member = world_.getPerson(id);
          if (!member) continue;
          // A member may be in the venue's subsets for another activity
          for (const auto& [theirs, their_subset] :
               world_.getActivityVenues(*member, link.activity_index))
            if (theirs == venue_id) {
              out.push_back(id);
              break;
            }
        }
    }
  std::sort(out.begin(), out.end());
  out.erase(std::unique(out.begin(), out.end()), out.end());
  return out;
}

void ResponseRunner::printStartup(std::ostream& out) const {
  for (const auto& r : drugs_.config().responses) {
    out << "[response] " << r.name << ": on entering";
    for (const uint16_t id : r.enters)
      out << " " << disease_.getSymptomName(id);
    if (r.contact_category >= 0)
      out << ", to contacts in '"
          << drugs_.config().contact_categories.at(r.contact_category).name
          << "'";
    const DrugSpec& drug = drugs_.config().drugs.at(r.drug_index);
    out << ", give " << drug.name << "/"
        << drug.regimens.at(r.regimen_index).name << ", priority " << r.priority
        << ", cooldown " << r.cooldown_days
        << " days, minimum days from trigger to action " << r.minDaysToAction()
        << "\n";
  }
}

size_t ResponseRunner::stageIndexAt(
    const std::vector<std::pair<double, uint16_t>>& transitions, double time) {
  for (size_t i = transitions.size(); i-- > 0;)
    if (time >= transitions[i].first) return i;
  return 0;
}

void ResponseRunner::onEnter(
    PersonId person,
    const std::vector<std::pair<double, uint16_t>>& transitions, size_t index) {
  const uint16_t stage = transitions.at(index).second;
  const auto& responses = drugs_.config().responses;
  for (size_t r = 0; r < responses.size(); ++r) {
    const auto& listed = responses[r].enters;
    const auto isListed = [&](uint16_t s) {
      return std::find(listed.begin(), listed.end(), s) != listed.end();
    };
    if (!isListed(stage)) continue;
    // Only the first entry into any listed stage of this infection counts
    bool entered_before = false;
    for (size_t j = 0; j < index && !entered_before; ++j)
      entered_before = isListed(transitions[j].second);
    if (entered_before) continue;
    Pending p;
    p.person = person;
    p.trigger_day = day_;
    p.response = static_cast<int32_t>(r);
    const auto& gates = responses[r].gates;
    p.due = day_ + (gates.empty() ? 1 : gates[0].delayDays()) - 1;
    ++counters_.responses[r].triggered;
    if (responses[r].contact_category < 0) {
      pending_.push_back(p);
      continue;
    }
    // One request for each contact of the person who triggered
    const Person* index = world_.getPerson(person);
    if (!index)
      throw std::runtime_error("response '" + responses[r].name + "': person " +
                               std::to_string(person) +
                               " triggered on a rank that does not hold them");
    p.index_case = person;
    for (const PersonId contact :
         contactsOf(*index, responses[r].contact_category)) {
      p.person = contact;
      pending_.push_back(p);
      ++counters_.responses[r].contacts_offered;
    }
  }
}

uint64_t ResponseRunner::gateKey(const ResponseSpec& response, uint8_t gate,
                                 const Pending& p) const {
  return mix_seed(
      mix_seed(seed_, hash_name(response.name), gate ^ (kGateTag << 8)),
      static_cast<uint64_t>(p.person), static_cast<uint64_t>(p.index_case + 1),
      static_cast<uint64_t>(p.trigger_day));
}

uint64_t ResponseRunner::pathKey(int drug, int regimen, PersonId person,
                                 int32_t course_start) const {
  const DrugSpec& spec = drugs_.config().drugs.at(drug);
  return mix_seed(
      mix_seed(seed_, kPathTag,
               hash_name(spec.name + "/" + spec.regimens.at(regimen).name)),
      static_cast<uint64_t>(person), static_cast<uint64_t>(course_start));
}

void ResponseRunner::applyPath(Person& person, int drug, int regimen,
                               int32_t course_start, uint8_t moment) {
  if (!person.infection) {
    ++counters_.paths_skipped_not_infected;
    return;
  }
  const DrugSpec& spec = drugs_.config().drugs.at(drug);
  const Regimen& r = spec.regimens.at(regimen);
  // A person infected once the course was already in effect got their path
  // when the infection began
  if (moment == 0 &&
      person.infection->getInfectionTime() >= course_start + r.days_to_onset)
    return;
  const TreatedPathResult result = epidemiology_.applyTreatedPath(
      person.id, spec.treated_paths.at(regimen),
      pathKey(drug, regimen, person.id, course_start), moment);
  switch (result) {
    case TreatedPathResult::Applied:
      ++(moment == 0 ? counters_.paths_applied_at_onset
                     : counters_.paths_applied_at_infection);
      break;
    case TreatedPathResult::NotDrawn:
      ++counters_.paths_not_drawn;
      break;
    case TreatedPathResult::NoFuture:
      ++counters_.paths_no_future;
      break;
    case TreatedPathResult::NoRule:  // Epidemiology counts these by stage
      break;
  }
}

void ResponseRunner::onInfection(Person& person) {
  if (!person.drug_courses || !person.infection) return;
  const double at = person.infection->getInfectionTime();
  std::vector<const DrugCourse*> acting;
  for (const DrugCourse& c : person.drug_courses->courses) {
    const auto& rules = drugs_.config()
                            .drugs.at(c.regimen->drug_index)
                            .treated_paths.at(c.regimen->regimen_index);
    if (!rules.empty() && c.start_day + c.regimen->days_to_onset <= at &&
        !c.finishedAt(at))
      acting.push_back(&c);
  }
  // One after the other, by each course's onset day
  std::sort(acting.begin(), acting.end(),
            [](const DrugCourse* a, const DrugCourse* b) {
              return std::make_tuple(a->start_day + a->regimen->days_to_onset,
                                     a->regimen->drug_index,
                                     a->regimen->regimen_index) <
                     std::make_tuple(b->start_day + b->regimen->days_to_onset,
                                     b->regimen->drug_index,
                                     b->regimen->regimen_index);
            });
  for (const DrugCourse* c : acting)
    applyPath(person, c->regimen->drug_index, c->regimen->regimen_index,
              static_cast<int32_t>(c->start_day), 1);
}

void ResponseRunner::serveGate(const Pending& p, int day) {
  const ResponseSpec& response =
      drugs_.config().responses.at(static_cast<size_t>(p.response));
  auto& stats = counters_.responses[static_cast<size_t>(p.response)];
  Person* person = world_.getPerson(p.person);
  if (!person)
    throw std::runtime_error(
        "response '" + response.name + "': person " + std::to_string(p.person) +
        " has a request on a rank that does not hold them");
  if (person->is_dead) {
    ++stats.dropped_dead;
    return;
  }
  if (p.gate == 0 &&
      (!matchesAllCriteria(*person, response.selection, &world_) ||
       (!response.exclude.empty() &&
        matchesAllCriteria(*person, response.exclude, &world_)))) {
    ++stats.not_selected;
    return;
  }
  if (p.gate < response.gates.size()) {
    const auto probability =
        response.gates[p.gate].probability.probability(*person, world_);
    if (!probability)
      throw std::runtime_error("response '" + response.name + "' gate " +
                               std::to_string(p.gate + 1) +
                               ": no probability row matches person " +
                               std::to_string(p.person));
    SplitMix64 rng(gateKey(response, p.gate, p));
    if (!(uniform01(rng) < *probability)) {
      ++stats.failed_gate[p.gate];
      return;
    }
    if (p.gate + 1 < response.gates.size()) {
      Pending next = p;
      ++next.gate;
      next.due = day + response.gates[next.gate].delayDays();
      pending_.push_back(next);
      return;
    }
  }

  // The last gate is passed: this response asks for the drug
  if (response.cooldown_days > 0) {
    auto& last = last_request_[static_cast<size_t>(p.response)];
    const auto seen = last.find(p.person);
    if (seen != last.end() && day - seen->second < response.cooldown_days) {
      ++stats.cooldown_skips;
      return;
    }
    last[p.person] = day;
  }
  ++stats.requested;
  const DrugSpec& spec = drugs_.config().drugs.at(response.drug_index);
  const Regimen& regimen = spec.regimens.at(response.regimen_index);
  // The course acts from the next day
  const int32_t start = day + 1;
  if (!drugs_.startCourse(*person, regimen, start)) {
    ++stats.blocked_by_course;
    return;
  }
  ++stats.courses_started;
  if (person->infection) ++stats.started_on_infected;

  if (spec.treated_paths.at(response.regimen_index).empty()) return;
  // The paths act when the course reaches its onset, at the end of the day
  // before it. An onset of nothing acts in this pass.
  const int32_t pass =
      static_cast<int32_t>(std::ceil(start + regimen.days_to_onset)) - 1;
  if (pass <= day) {
    applyPath(*person, response.drug_index, response.regimen_index, start, 0);
    return;
  }
  Pending path;
  path.kind = Pending::TreatedPath;
  path.person = p.person;
  path.due = pass;
  path.drug = response.drug_index;
  path.regimen = response.regimen_index;
  path.course_start = start;
  pending_.push_back(path);
}

void ResponseRunner::runDailyPass(int day) {
  // The pass is the end of the day
  world_.clock = day + 1.0;
  const auto& responses = drugs_.config().responses;
  std::vector<Pending> due;
  const auto split =
      std::stable_partition(pending_.begin(), pending_.end(),
                            [&](const Pending& p) { return p.due > day; });
  due.assign(split, pending_.end());
  pending_.erase(split, pending_.end());
  for (const Pending& p : due)
    if (p.due < day)
      throw std::runtime_error("a response request for person " +
                               std::to_string(p.person) + " was due on day " +
                               std::to_string(p.due) +
                               " but the pass for that day did not run");

  // Sorted by data only, so the order is the same at any rank count. Requests
  // of one person are served by priority, lowest first.
  const auto key = [&](const Pending& p) {
    const int priority =
        p.kind == Pending::Gate
            ? responses.at(static_cast<size_t>(p.response)).priority
            : 0;
    return std::make_tuple(p.person, static_cast<int>(p.kind), priority,
                           static_cast<int>(p.gate), p.trigger_day,
                           p.index_case, p.drug, p.regimen, p.course_start);
  };
  std::sort(due.begin(), due.end(), [&](const Pending& a, const Pending& b) {
    return key(a) < key(b);
  });

  for (const Pending& p : due) {
    if (p.kind == Pending::Gate) {
      serveGate(p, day);
      continue;
    }
    Person* person = world_.getPerson(p.person);
    if (!person)
      throw std::runtime_error("treated path request for person " +
                               std::to_string(p.person) +
                               " on a rank that does not hold them");
    if (person->is_dead)
      ++counters_.paths_skipped_dead;
    else
      applyPath(*person, p.drug, p.regimen, p.course_start, 0);
  }

  // A cooldown that has run out can never skip anyone again
  for (size_t r = 0; r < responses.size(); ++r) {
    auto& last = last_request_[r];
    for (auto it = last.begin(); it != last.end();)
      it = day - it->second >= responses[r].cooldown_days ? last.erase(it)
                                                          : std::next(it);
  }
}

std::vector<ResponseRunner::Pending> ResponseRunner::sortedPending() const {
  std::vector<Pending> out = pending_;
  const auto key = [](const Pending& p) {
    return std::make_tuple(p.person, static_cast<int>(p.kind), p.due,
                           p.response, static_cast<int>(p.gate), p.trigger_day,
                           p.index_case, p.drug, p.regimen, p.course_start);
  };
  std::sort(out.begin(), out.end(), [&](const Pending& a, const Pending& b) {
    return key(a) < key(b);
  });
  return out;
}

std::vector<ResponseRunner::Cooldown> ResponseRunner::sortedCooldowns() const {
  std::vector<Cooldown> out;
  for (size_t r = 0; r < last_request_.size(); ++r)
    for (const auto& [person, day] : last_request_[r])
      out.push_back({static_cast<int32_t>(r), person, day});
  std::sort(out.begin(), out.end(), [](const Cooldown& a, const Cooldown& b) {
    return std::tie(a.person, a.response) < std::tie(b.person, b.response);
  });
  return out;
}

int ResponseRunner::findResponse(const std::string& name) const {
  const auto& responses = drugs_.config().responses;
  for (size_t r = 0; r < responses.size(); ++r)
    if (responses[r].name == name) return static_cast<int>(r);
  throw std::runtime_error("no response named '" + name + "'");
}

uint64_t ResponseRunner::stateHash() const {
  // XOR, so neither the order of the requests nor the split over ranks shows
  uint64_t h = 0;
  for (const Pending& p : pending_)
    h ^= mix_seed(mix_seed(0x5E9D1A6ULL, static_cast<uint64_t>(p.person),
                           (static_cast<uint64_t>(p.kind) << 8) | p.gate,
                           static_cast<uint64_t>(p.due)),
                  static_cast<uint64_t>(p.trigger_day),
                  static_cast<uint64_t>(p.response + 1) ^
                      (static_cast<uint64_t>(p.drug + 1) << 16) ^
                      (static_cast<uint64_t>(p.regimen + 1) << 32),
                  static_cast<uint64_t>(p.index_case + 1) ^
                      (static_cast<uint64_t>(p.course_start) << 32));
  for (size_t r = 0; r < last_request_.size(); ++r)
    for (const auto& [person, day] : last_request_[r])
      h ^= mix_seed(0xC001D0ULL, r, static_cast<uint64_t>(person),
                    static_cast<uint64_t>(day));
  return h;
}

void ResponseRunner::printRunSummary(std::ostream& out) const {
  // Every counter is added up over the ranks in one fixed order
  const auto total = [](int64_t mine) { return mpi_runtime::globalSum(mine); };
  const bool print = mpi_runtime::state().rank == 0;
  if (print) out << "\n=== Case response summary ===\n";
  const auto& responses = drugs_.config().responses;
  for (size_t r = 0; r < responses.size(); ++r) {
    const auto& c = counters_.responses[r];
    const int64_t triggered = total(c.triggered);
    std::vector<int64_t> failed;
    for (const int64_t f : c.failed_gate) failed.push_back(total(f));
    const int64_t dropped = total(c.dropped_dead);
    const int64_t skips = total(c.cooldown_skips);
    const int64_t offered = total(c.contacts_offered);
    const int64_t refused = total(c.not_selected);
    const int64_t requested = total(c.requested);
    const int64_t blocked = total(c.blocked_by_course);
    const int64_t started = total(c.courses_started);
    const int64_t on_infected = total(c.started_on_infected);
    if (!print) continue;
    out << "[response] " << responses[r].name << ": triggered " << triggered;
    for (size_t g = 0; g < failed.size(); ++g)
      out << ", failed gate " << g + 1 << ": " << failed[g];
    if (responses[r].contact_category >= 0)
      out << ", contacts offered " << offered << ", not selected " << refused;
    out << ", dropped (dead) " << dropped << ", cooldown skips " << skips
        << ", requested " << requested << ", blocked by course " << blocked
        << ", courses started " << started << " (" << on_infected
        << " on people already infected)\n";
  }
  const int64_t onset = total(counters_.paths_applied_at_onset);
  const int64_t infection = total(counters_.paths_applied_at_infection);
  const int64_t not_drawn = total(counters_.paths_not_drawn);
  const int64_t no_future = total(counters_.paths_no_future);
  const int64_t not_infected = total(counters_.paths_skipped_not_infected);
  const int64_t dead = total(counters_.paths_skipped_dead);
  std::string no_rule;
  for (size_t id = 0; id < disease_.getSymptomNames().size(); ++id) {
    const auto found = epidemiology_.treatedPathNoRuleByStage().find(
        static_cast<uint16_t>(id));
    const int64_t n =
        total(found == epidemiology_.treatedPathNoRuleByStage().end()
                  ? 0
                  : static_cast<int64_t>(found->second));
    if (n > 0)
      no_rule += (no_rule.empty() ? "" : ", ") +
                 disease_.getSymptomName(static_cast<uint16_t>(id)) + " " +
                 std::to_string(n);
  }
  if (!print) return;
  out << "[treated paths] applied at onset " << onset
      << ", applied at infection " << infection << ", not drawn " << not_drawn
      << ", nothing left to replace " << no_future
      << ", skipped because not infected " << not_infected
      << ", skipped because dead " << dead
      << ", no rule by stage: " << (no_rule.empty() ? "none" : no_rule)
      << std::endl;
}

}  // namespace june
