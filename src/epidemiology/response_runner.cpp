#include "epidemiology/response_runner.h"

#include <algorithm>
#include <cmath>
#include <functional>
#include <iostream>
#include <limits>
#include <optional>
#include <stdexcept>
#include <tuple>

#include "epidemiology/epidemiology.h"
#include "epidemiology/vaccination_allocation.h"
#include "utils/deterministic_rng.h"
#include "utils/mpi_utils.h"
#ifdef USE_MPI
#include <mpi.h>

#include "parallel/mpi_utils.h"
#endif

namespace june {

namespace {

// Tags so the stream of a gate and the stream of a treated path are never the
// same number as each other or as any other keyed stream
constexpr uint64_t kGateTag = 0x6A7E5ULL;
constexpr uint64_t kPathTag = 0x9A74ULL;
constexpr uint64_t kTestTag = 0x7E57ULL;
constexpr uint64_t kStockTag = 0x57C0C5ULL;
constexpr uint64_t kRoutineTag = 0x4071EULL;

// Gate failures of one kind, counted over the people of this rank
struct GateCheck {
  int64_t checked = 0;
  int64_t failed = 0;
  int64_t lowest = std::numeric_limits<int64_t>::max();
};

// One block of ints for each rank, sent rank to rank. Returns what arrived,
// one block per source rank in rank order. Collective: every rank calls it.
std::vector<std::vector<int32_t>> routeInts(
    const std::vector<std::vector<int32_t>>& blocks) {
#ifdef USE_MPI
  const int ranks = mpi_runtime::state().size;
  if (ranks > 1) {
    std::vector<int> send_counts(ranks), recv_counts(ranks), send_disp(ranks),
        recv_disp(ranks);
    std::vector<int32_t> sbuf;
    for (int r = 0; r < ranks; ++r) {
      send_counts[r] = static_cast<int>(blocks[r].size());
      send_disp[r] = static_cast<int>(sbuf.size());
      sbuf.insert(sbuf.end(), blocks[r].begin(), blocks[r].end());
    }
    MPI_Alltoall(send_counts.data(), 1, MPI_INT, recv_counts.data(), 1, MPI_INT,
                 MPI_COMM_WORLD);
    int total = 0;
    for (int r = 0; r < ranks; ++r) {
      recv_disp[r] = total;
      total += recv_counts[r];
    }
    std::vector<int32_t> all(static_cast<size_t>(total));
    MPI_Alltoallv(sbuf.data(), send_counts.data(), send_disp.data(), MPI_INT,
                  all.data(), recv_counts.data(), recv_disp.data(), MPI_INT,
                  MPI_COMM_WORLD);
    std::vector<std::vector<int32_t>> out(ranks);
    for (int r = 0; r < ranks; ++r)
      out[r].assign(all.begin() + recv_disp[r],
                    all.begin() + recv_disp[r] + recv_counts[r]);
    return out;
  }
#endif
  return {blocks.at(0)};
}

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
  counters_.tests.resize(drugs_.config().tests.size());
  for (size_t r = 0; r < responses.size(); ++r)
    counters_.responses[r].failed_gate.assign(responses[r].gates.size(), 0);
  for (const DrugSpec& drug : drugs_.config().drugs)
    stock_level_.push_back(drug.stock ? drug.stock->initial : 0);
}

void ResponseRunner::restoreStockLevel(int drug, int64_t level) {
  if (!drugs_.config().drugs.at(static_cast<size_t>(drug)).stock)
    throw std::runtime_error("drug '" + drugs_.config().drugs.at(drug).name +
                             "' has no stock, so it has no level to restore");
  stock_level_.at(static_cast<size_t>(drug)) = level;
}

uint64_t ResponseRunner::stockHash() const {
  uint64_t h = 0;
  for (size_t d = 0; d < stock_level_.size(); ++d)
    if (drugs_.config().drugs[d].stock)
      h ^= mix_seed(0x57C0CULL, d, static_cast<uint64_t>(stock_level_[d]));
  return h;
}

uint64_t ResponseRunner::stockKey(uint64_t seed, PersonId person, int drug,
                                  int tier, int32_t request_day) {
  return lotteryKey(
      seed ^ kStockTag, static_cast<uint64_t>(person),
      static_cast<uint64_t>(drug),
      (static_cast<uint64_t>(tier) << 32) | static_cast<uint64_t>(request_day));
}

void ResponseRunner::allocateStock(int day) {
  const auto& config = drugs_.config();
  // Every waiting request leaves the queue here and the ones that stay go back
  const auto split = std::stable_partition(
      pending_.begin(), pending_.end(),
      [](const Pending& p) { return p.kind != Pending::Waiting; });
  std::vector<Pending> queue(split, pending_.end());
  pending_.erase(split, pending_.end());

  for (size_t d = 0; d < config.drugs.size(); ++d) {
    if (!config.drugs[d].stock) continue;
    const DrugStock& stock = *config.drugs[d].stock;
    // A delivery on every multiple of the period, from the first one on
    if (stock.resupply_courses > 0 && day > 0 &&
        day % stock.resupply_every_days == 0)
      stock_level_[d] += stock.resupply_courses;
    if (stock.priority.empty()) continue;

    const auto tierOf = [&](const Pending& p) {
      const auto at =
          std::find(stock.priority.begin(), stock.priority.end(), p.response);
      if (at == stock.priority.end())
        throw std::runtime_error(
            "response '" + responseName(p.response) + "' gives drug '" +
            config.drugs[d].name +
            "', which has a stock, but is not in its priority list");
      return static_cast<int>(at - stock.priority.begin());
    };
    const auto waitOf = [&](const Pending& p) {
      return config.responses.at(static_cast<size_t>(p.response)).max_wait_days;
    };
    int longest = 0;
    for (const int r : stock.priority)
      longest = std::max(longest, config.responses.at(r).max_wait_days);

    // This drug's requests, by data: a person's requests together, best first
    const auto split_d = std::stable_partition(
        queue.begin(), queue.end(), [&](const Pending& p) {
          return config.responses.at(static_cast<size_t>(p.response))
                     .drug_index != static_cast<int>(d);
        });
    std::vector<Pending> mine(split_d, queue.end());
    queue.erase(split_d, queue.end());
    const auto requestDay = [&](const Pending& p) { return p.due - waitOf(p); };
    std::sort(mine.begin(), mine.end(),
              [&](const Pending& a, const Pending& b) {
                return std::make_tuple(a.person, tierOf(a), requestDay(a),
                                       a.trigger_day, a.index_case, a.gate,
                                       a.response) <
                       std::make_tuple(b.person, tierOf(b), requestDay(b),
                                       b.trigger_day, b.index_case, b.gate,
                                       b.response);
              });

    // A person who is dead or may not take the course is dropped. Of the rest
    // only the best request of each person is a candidate today.
    std::vector<Pending> candidates, waiting;
    PersonId chosen = -1;
    for (const Pending& p : mine) {
      auto& stats = counters_.responses[static_cast<size_t>(p.response)];
      Person* person = world_.getPerson(p.person);
      if (!person)
        throw std::runtime_error(
            "a request waiting for stock belongs to "
            "person " +
            std::to_string(p.person) + ", whom this rank does not hold");
      if (person->is_dead) {
        ++stats.dropped_dead;
        continue;
      }
      const ResponseSpec& response =
          config.responses.at(static_cast<size_t>(p.response));
      if (!drugs_.canStart(
              *person, config.drugs.at(d).regimens.at(response.regimen_index),
              day + 1.0)) {
        ++stats.blocked_by_course;
        continue;
      }
      if (chosen == p.person) {
        waiting.push_back(p);
        continue;
      }
      chosen = p.person;
      candidates.push_back(p);
    }

    // The cells, oldest request first inside a tier and the tiers in order
    const int width = longest + 1;
    const auto cellOf = [&](const Pending& p) {
      const int age = day - requestDay(p);
      if (age < 0 || age > longest)
        throw std::runtime_error(
            "a request for person " + std::to_string(p.person) +
            " waiting for stock is " + std::to_string(age) +
            " days old, outside the 0 to " + std::to_string(longest) +
            " its responses allow");
      return static_cast<size_t>(tierOf(p) * width + (longest - age));
    };
    std::vector<int64_t> counts(stock.priority.size() * width, 0);
    for (const Pending& p : candidates) ++counts[cellOf(p)];
    mpi_runtime::globalSumInPlace(counts);
    const std::vector<int64_t> taken =
        fillTiers(stock_level_[d], counts,
                  std::vector<bool>(counts.size(), false), std::nullopt);

    // Inside a cell that is only partly served, the lowest keys go first
    std::vector<std::optional<uint64_t>> cutoff(counts.size());
    for (size_t c = 0; c < counts.size(); ++c) {
      if (taken[c] == 0 || taken[c] == counts[c]) continue;
      std::vector<uint64_t> keys;
      for (const Pending& p : candidates)
        if (cellOf(p) == c)
          keys.push_back(stockKey(seed_, p.person, static_cast<int>(d),
                                  tierOf(p), requestDay(p)));
      std::sort(keys.begin(), keys.end());
      cutoff[c] = lotteryCutoff(counts[c], taken[c], [&](uint64_t t) {
        return mpi_runtime::globalSum(
            std::upper_bound(keys.begin(), keys.end(), t) - keys.begin());
      });
    }

    int64_t used = 0;
    for (const Pending& p : candidates) {
      const size_t c = cellOf(p);
      const bool served =
          taken[c] == counts[c] ||
          (taken[c] > 0 && stockKey(seed_, p.person, static_cast<int>(d),
                                    tierOf(p), requestDay(p)) <= *cutoff[c]);
      if (served) {
        if (!giveCourse(*world_.getPerson(p.person), p.response, day))
          throw std::runtime_error(
              "a course that stock allowed could not start for person " +
              std::to_string(p.person));
        ++used;
      } else {
        waiting.push_back(p);
      }
    }
    stock_level_[d] -= mpi_runtime::globalSum(used);

    // What is left waits for tomorrow, unless today was its last day
    for (const Pending& p : waiting) {
      if (p.due <= day)
        ++counters_.responses[static_cast<size_t>(p.response)].expired_no_stock;
      else
        queue.push_back(p);
    }
  }
  pending_.insert(pending_.end(), queue.begin(), queue.end());
}

bool ResponseRunner::giveCourse(Person& person, int response_index, int day) {
  const ResponseSpec& response =
      drugs_.config().responses.at(static_cast<size_t>(response_index));
  auto& stats = counters_.responses[static_cast<size_t>(response_index)];
  const DrugSpec& spec = drugs_.config().drugs.at(response.drug_index);
  const Regimen& regimen = spec.regimens.at(response.regimen_index);
  // The course acts from the next day
  const int32_t start = day + 1;
  if (!drugs_.startCourse(person, regimen, start, response.priority)) {
    ++stats.blocked_by_course;
    return false;
  }
  ++stats.courses_started;
  if (person.infection) ++stats.started_on_infected;

  if (spec.treated_paths.at(response.regimen_index).empty()) return true;
  // The paths act when the course reaches its onset, at the end of the day
  // before it. An onset of nothing acts in this pass.
  const int32_t pass =
      static_cast<int32_t>(std::ceil(start + regimen.days_to_onset)) - 1;
  if (pass <= day) {
    applyPath(person, response.drug_index, response.regimen_index, start, 0);
    return true;
  }
  Pending path;
  path.kind = Pending::TreatedPath;
  path.person = person.id;
  path.response = response_index;
  path.due = pass;
  path.drug = response.drug_index;
  path.regimen = response.regimen_index;
  path.course_start = start;
  pending_.push_back(path);
  return true;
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

void ResponseRunner::resolveContacts(
    std::function<bool(const std::string&)> on_the_fly) {
  auto& config = drugs_.config();
  // Every rank reads the same disease, so every rank throws the same text
  bool any_onset = false;
  for (const auto& trajectory : disease_.getTrajectories())
    for (const auto& stage : trajectory.stages) any_onset |= stage.onset;
  for (const auto& response : config.responses)
    if (response.lookback_onset && !any_onset)
      throw std::runtime_error(
          "response '" + response.name +
          "' counts its lookback from onset, but no Trajectory of disease '" +
          disease_.getName() + "' marks a stage with onset: true");
  for (auto& response : config.responses) {
    for (auto& criterion : response.selection)
      criterion.resolveOrThrow(
          world_, "response '" + response.name + "' subjects selection");
    for (auto& criterion : response.exclude)
      criterion.resolveOrThrow(
          world_, "response '" + response.name + "' subjects exclude");
  }
  const int ranks = mpi_runtime::state().size;
  members_.clear();
  // One pass per link, in file order, so every rank runs the same collectives
  for (auto& category : config.contact_categories)
    for (auto& link : category.links) {
      if (link.kind == ContactLink::Network) {
        link.network_index = world_.getNetworkTypeIndex(link.network);
        if (link.network_index < 0)
          throw std::runtime_error("contact category '" + category.name +
                                   "' link 'network " + link.network +
                                   "': the world has no such network");
        continue;
      }
      if (link.kind == ContactLink::Encounters) {
        link.encounter_type_ids.clear();
        for (const std::string& type : link.encounter_types) {
          const int id = world_.getEncounterTypeIndex(type);
          if (id < 0)
            throw std::runtime_error(
                "contact category '" + category.name +
                "' link 'coordinated_encounters': the world has no "
                "encounter type '" +
                type + "'");
          link.encounter_type_ids.push_back(static_cast<uint8_t>(id));
        }
        continue;
      }
      const std::string where = "contact category '" + category.name +
                                "' link 'shared_venue " + link.activity + "'";
      const int index = world_.getActivityIndex(link.activity);
      if (index < 0)
        throw std::runtime_error(where + ": the world has no activity '" +
                                 link.activity + "'");
      link.activity_index = static_cast<int16_t>(index);
      if (on_the_fly && on_the_fly(link.activity))
        throw std::runtime_error(
            where + ": activity '" + link.activity +
            "' has a rule for venues made on the fly, so it has no fixed "
            "members and cannot be a link");
      link.venue_type_ids.clear();
      for (const std::string& type : link.venue_types) {
        const auto& names = world_.venue_type_names;
        const auto at = std::find(names.begin(), names.end(), type);
        if (at == names.end())
          throw std::runtime_error(where + ": the world has no venue type '" +
                                   type + "'");
        link.venue_type_ids.push_back(static_cast<uint8_t>(at - names.begin()));
      }
      // Every registration goes to the rank that owns its venue
      int64_t registered = 0;  // people with a venue for the activity
      int64_t unfixed = 0;     // registrations that carry route metadata
      int64_t orphans = 0;     // venues no rank owns or the world cannot type
      int64_t lowest = std::numeric_limits<int64_t>::max();
      std::vector<std::vector<int32_t>> blocks(static_cast<size_t>(ranks));
      for (const Person& person : world_.people) {
        const auto venues =
            world_.getActivityVenues(person, link.activity_index);
        if (!venues.empty()) ++registered;
        const size_t base =
            venues.empty() ? 0
                           : static_cast<size_t>(venues.data() -
                                                 world_.activity_venues.data());
        for (size_t k = 0; k < venues.size(); ++k) {
          const VenueId venue_id = venues[k].first;
          for (const auto& field : world_.membership_field_values)
            if (field.count(static_cast<uint32_t>(base + k))) {
              ++unfixed;
              break;
            }
          const uint8_t type = world_.getVenueTypeId(venue_id);
          const int owner =
              type == kUnknownVenueTypeId ? -1 : ownerOfVenue(venue_id);
          if (owner < 0) {
            ++orphans;
            lowest = std::min<int64_t>(lowest, venue_id);
            continue;
          }
          if (!link.countsVenueType(type)) continue;
          blocks[static_cast<size_t>(owner)].insert(
              blocks[static_cast<size_t>(owner)].end(), {venue_id, person.id});
        }
      }
      registered = mpi_runtime::globalSum(registered);
      unfixed = mpi_runtime::globalSum(unfixed);
      orphans = mpi_runtime::globalSum(orphans);
      lowest = mpi_runtime::globalMin(lowest);
      if (registered == 0)
        throw std::runtime_error(
            where + ": nobody is registered to a venue for activity '" +
            link.activity +
            "', so it links no one. Venues made on the fly and transport lines "
            "have no fixed members and cannot be a link.");
      if (unfixed > 0)
        throw std::runtime_error(
            where + ": activity '" + link.activity + "' has " +
            std::to_string(unfixed) +
            " registrations on a transport line, which has no fixed members "
            "and cannot be a link");
      if (orphans > 0)
        throw std::runtime_error(
            where + ": venue " + std::to_string(lowest) +
            " is registered for the activity but the world has no such venue "
            "(" +
            std::to_string(orphans) + " registrations)");
      // The owner now holds every registration of its venues, so its count of
      // a venue is complete
      std::vector<std::pair<VenueId, PersonId>> table;
      for (const auto& block : routeInts(blocks))
        for (size_t i = 0; i + 1 < block.size(); i += 2)
          table.push_back({block[i], block[i + 1]});
      std::sort(table.begin(), table.end());
      table.erase(std::unique(table.begin(), table.end()), table.end());
      int64_t too_big = 0, big_venue = std::numeric_limits<int64_t>::max(),
              big_size = 0;
      for (size_t lo = 0; lo < table.size();) {
        size_t hi = lo;
        while (hi < table.size() && table[hi].first == table[lo].first) ++hi;
        if (static_cast<int>(hi - lo) > link.max_group_size) {
          ++too_big;
          if (table[lo].first < big_venue) {
            big_venue = table[lo].first;
            big_size = static_cast<int64_t>(hi - lo);
          }
        }
        lo = hi;
      }
      too_big = mpi_runtime::globalSum(too_big);
      // Only the rank that owns the lowest such venue knows how big it is
      const int64_t lowest_big = mpi_runtime::globalMin(big_venue);
      big_size = mpi_runtime::globalSum(big_venue == lowest_big ? big_size : 0);
      if (too_big > 0)
        throw std::runtime_error(
            where + ": venue " + std::to_string(lowest_big) + " holds " +
            std::to_string(big_size) + " people, more than max_group_size " +
            std::to_string(link.max_group_size) + ". " +
            std::to_string(too_big) +
            " venues are over the limit. Raise max_group_size, or limit the "
            "link to the venue types that are real groups with venue_types.");
      link.table = static_cast<int>(members_.size());
      members_.push_back(std::move(table));
    }

  // What the responses read decides what has to be recorded and for how long
  window_active_ = false;
  remote_contacts_ = false;
  for (const auto& response : config.responses) {
    if (response.contact_category < 0) continue;
    for (const ContactLink& link :
         config.contact_categories.at(response.contact_category).links) {
      window_active_ |= link.kind == ContactLink::Encounters;
      remote_contacts_ = true;
    }
  }
  retention_floor_ = window_active_ ? computeRetentionFloor() : 0;
  if (config.contact_history_days != 0 && !window_active_)
    throw std::runtime_error(
        "contact_history_days is set, but no response reads encounter "
        "attendance, so nothing is kept");
  if (config.contact_history_days != 0 &&
      config.contact_history_days < retention_floor_)
    throw std::runtime_error(
        "contact_history_days is " +
        std::to_string(config.contact_history_days) + ", less than the " +
        std::to_string(retention_floor_) +
        " days the responses need (the longest lookback plus the longest wait "
        "before a trace). It may only raise that.");
  window_.setRetention(std::max(retention_floor_, config.contact_history_days));
}

int ResponseRunner::computeRetentionFloor() const {
  const auto& config = drugs_.config();
  // Days from the trigger of a response that requests a test to its positive
  // result reaching the response that follows it, going back through requesters
  std::vector<int> seen;
  const std::function<int(int)> chain = [&](int r) -> int {
    const ResponseSpec& response = config.responses.at(static_cast<size_t>(r));
    if (!response.on_test_positive) return 0;
    seen.push_back(r);
    int longest = 0;
    for (size_t q = 0; q < config.responses.size(); ++q) {
      const ResponseSpec& asker = config.responses[q];
      if (asker.test_index < 0) continue;
      if (!response.requested_by_any &&
          std::find(response.requested_by.begin(), response.requested_by.end(),
                    static_cast<int>(q)) == response.requested_by.end())
        continue;
      if (std::find(seen.begin(), seen.end(), static_cast<int>(q)) !=
          seen.end())
        continue;  // a cascade that asks itself again adds no new link
      longest = std::max(
          longest, chain(static_cast<int>(q)) + asker.minDaysToAction() +
                       config.tests.at(asker.test_index).resultDelayDays());
    }
    seen.pop_back();
    return longest;
  };
  int floor = 0;
  for (size_t r = 0; r < config.responses.size(); ++r) {
    const ResponseSpec& response = config.responses[r];
    if (response.contact_category < 0) continue;
    int lookback = 0;
    bool reads_window = false;
    for (const ContactLink& link :
         config.contact_categories.at(response.contact_category).links)
      if (link.kind == ContactLink::Encounters) {
        reads_window = true;
        lookback = std::max(lookback, link.lookback_days);
      }
    if (reads_window)
      floor = std::max(floor, lookback + chain(static_cast<int>(r)));
  }
  return floor;
}

std::vector<PersonId> ResponseRunner::contactsOf(
    const Person& index, int category, int32_t anchor_day, bool* past_retention,
    std::vector<std::pair<int, VenueId>>* remote) const {
  std::vector<PersonId> out;
  const ContactCategory& cat =
      drugs_.config().contact_categories.at(static_cast<size_t>(category));
  for (const ContactLink& link : cat.links) {
    if (link.kind == ContactLink::Network) {
      for (const PersonId id :
           world_.getNetworkPartners(index, link.network_index))
        if (id != index.id) out.push_back(id);
      continue;
    }
    if (link.kind == ContactLink::Encounters) {
      const int32_t from = anchor_day - link.lookback_days;
      if (past_retention && window_.reachesPastRetention(from, day_))
        *past_retention = true;
      const auto met =
          window_.contactsOf(index.id, from, day_, link.encounter_type_ids);
      out.insert(out.end(), met.begin(), met.end());
      continue;
    }
    const int me = mpi_runtime::state().rank;
    for (const auto& [venue_id, subset] :
         world_.getActivityVenues(index, link.activity_index)) {
      if (!link.countsVenueType(world_.getVenueTypeId(venue_id))) continue;
      if (mpi_runtime::state().size > 1 && ownerOfVenue(venue_id) != me) {
        if (!remote)
          throw std::runtime_error(
              "contact category '" + cat.name + "': venue " +
              std::to_string(venue_id) + " of person " +
              std::to_string(index.id) +
              " is owned by another rank and no lookup was asked for");
        remote->push_back({link.table, venue_id});
        continue;
      }
      for (const PersonId id : membersOf(link.table, venue_id))
        if (id != index.id) out.push_back(id);
    }
  }
  std::sort(out.begin(), out.end());
  out.erase(std::unique(out.begin(), out.end()), out.end());
  return out;
}

void ResponseRunner::printStartup(std::ostream& out) const {
  const auto& config = drugs_.config();
  for (const auto& t : config.tests)
    out << "[test] " << t.name << ": specificity " << t.specificity
        << ", result " << t.resultDelayDays()
        << " days after the sample, sensitivity peak " << t.peak << " from day "
        << t.days_to_effective << " to day " << t.days_to_waning << ", down to "
        << t.after_finished << " by day " << t.days_to_finished << "\n";
  for (const auto& d : config.drugs) {
    if (!d.stock) continue;
    out << "[stock] " << d.name << ": " << d.stock->initial
        << " courses at the start";
    if (d.stock->resupply_courses > 0)
      out << ", " << d.stock->resupply_courses << " more every "
          << d.stock->resupply_every_days << " days";
    out << ". Served in the order";
    for (const int r : d.stock->priority)
      out << " " << config.responses.at(static_cast<size_t>(r)).name
          << " (waits up to "
          << config.responses.at(static_cast<size_t>(r)).max_wait_days
          << " days)";
    out << "\n";
  }
  for (const auto& r : config.responses) {
    out << "[response] " << r.name << ": on ";
    if (r.every_days > 0) {
      out << "every " << r.every_days << " days, "
          << (r.same_day ? "everyone on the first day of the period"
                         : "each person on a day of the period drawn from "
                           "their id")
          << ", for a group";
    } else if (r.on_test_positive) {
      out << "a positive result of a test requested by";
      if (r.requested_by_any) out << " any response";
      for (const int by : r.requested_by)
        out << " " << config.responses.at(static_cast<size_t>(by)).name;
    } else {
      out << "entering";
      for (const uint16_t id : r.enters)
        out << " " << disease_.getSymptomName(id);
    }
    if (r.contact_category >= 0)
      out << ", to contacts in '"
          << config.contact_categories.at(r.contact_category).name << "'";
    if (r.test_index >= 0) {
      out << ", request test " << config.tests.at(r.test_index).name;
    } else {
      const DrugSpec& drug = config.drugs.at(r.drug_index);
      out << ", give " << drug.name << "/"
          << drug.regimens.at(r.regimen_index).name;
    }
    out << ", priority " << r.priority << ", cooldown " << r.cooldown_days
        << " days, minimum days from trigger to action "
        << r.minDaysToAction() + (r.on_test_positive ? 1 : 0);
    if (r.active_when)
      out << ", only while '" << r.active_when->metric << "' is on (on at "
          << r.active_when->activate_at << ")";
    out << "\n";
  }
  if (config.responses.empty()) return;
  if (window_active_)
    out << "[contact window] encounter attendance kept for "
        << window_.retention() << " days (the responses need at least "
        << retention_floor_
        << "). A lookback that reaches further is counted in the run "
           "summary\n";
  std::string none;
  for (const auto& trajectory : disease_.getTrajectories()) {
    bool marked = false;
    for (const auto& stage : trajectory.stages) marked |= stage.onset;
    if (!marked)
      none += (none.empty() ? "" : ", ") + (trajectory.selection_key.empty()
                                                ? trajectory.description
                                                : trajectory.selection_key);
  }
  out << "[onset] Trajectories with no stage marked as the onset: "
      << (none.empty() ? "none" : none) << "\n";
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
    trigger(r, person, day_, 0, day_);
  }
}

void ResponseRunner::trigger(size_t r, PersonId person, int32_t trigger_day,
                             int extra_days, int32_t sample_day) {
  const ResponseSpec& response = drugs_.config().responses[r];
  // While the response's trigger is off, it fires and asks for nothing
  if (response.switchedOff()) {
    ++counters_.responses[r].skipped_inactive;
    return;
  }
  const Person* subject = world_.getPerson(person);
  if (!subject)
    throw std::runtime_error("response '" + response.name + "': person " +
                             std::to_string(person) +
                             " triggered on a rank that does not hold them");
  Pending p;
  p.person = person;
  p.trigger_day = trigger_day;
  p.response = static_cast<int32_t>(r);
  p.due = trigger_day + extra_days +
          (response.gates.empty() ? 1 : response.gates[0].delayDays()) - 1;
  // A lookback counts back from the onset if the response says so, and from the
  // day it fired if not
  int32_t anchor = trigger_day;
  if (response.lookback_onset)
    anchor = p.anchor_day =
        anchorDay(response, *subject, trigger_day, sample_day);
  ++counters_.responses[r].triggered;
  if (response.contact_category < 0) {
    pending_.push_back(p);
    return;
  }
  // One request for each contact of the person who triggered. A venue owned by
  // another rank is asked for at the next exchange, and a contact held by
  // another rank waits in the outbox for it.
  p.index_case = person;
  bool past_retention = false;
  std::vector<std::pair<int, VenueId>> asks;
  auto contacts = contactsOf(*subject, response.contact_category, anchor,
                             &past_retention, &asks);
  if (past_retention) ++counters_.responses[r].lookbacks_past_retention;
  if (asks.empty())
    offerTo(p, r, person, std::move(contacts));
  else
    waiting_.push_back({p, r, person, std::move(contacts), std::move(asks)});
}

void ResponseRunner::offerTo(const Pending& request, size_t r, PersonId index,
                             std::vector<PersonId> contacts) {
  std::sort(contacts.begin(), contacts.end());
  contacts.erase(std::unique(contacts.begin(), contacts.end()), contacts.end());
  Pending p = request;
  for (const PersonId contact : contacts) {
    if (contact == index) continue;
    p.person = contact;
    (world_.getPerson(contact) ? pending_ : outbox_).push_back(p);
    ++counters_.responses[r].contacts_offered;
  }
}

int ResponseRunner::ownerOfVenue(VenueId venue) const {
  if (mpi_runtime::state().size == 1) return 0;
  if (!venue_rank_of_)
    throw std::runtime_error(
        "shared venue links need to know which rank owns a venue, and no "
        "venue rank lookup was set");
  return venue_rank_of_(venue);
}

std::vector<PersonId> ResponseRunner::membersOf(int table,
                                                VenueId venue) const {
  const auto& pairs = members_.at(static_cast<size_t>(table));
  const auto range = std::equal_range(
      pairs.begin(), pairs.end(), std::make_pair(venue, PersonId(-1)),
      [](const auto& a, const auto& b) { return a.first < b.first; });
  std::vector<PersonId> out;
  for (auto it = range.first; it != range.second; ++it)
    out.push_back(it->second);
  return out;
}

void ResponseRunner::resolveWaiting() {
  const int ranks = mpi_runtime::state().size;
  // Round one: each waiting trigger asks the owner of each venue it needs
  std::vector<std::vector<int32_t>> asks(static_cast<size_t>(ranks));
  for (size_t i = 0; i < waiting_.size(); ++i)
    for (const auto& [table, venue] : waiting_[i].asks) {
      const int owner = ownerOfVenue(venue);
      if (owner < 0 || owner >= ranks)
        throw std::runtime_error("venue " + std::to_string(venue) +
                                 " has no owning rank");
      auto& block = asks[static_cast<size_t>(owner)];
      block.insert(block.end(), {static_cast<int32_t>(i), table,
                                 static_cast<int32_t>(venue)});
      ++counters_.venue_asks;
    }
  const auto received = routeInts(asks);
  // Round two: the owner answers each ask with the members of that venue
  std::vector<std::vector<int32_t>> answers(static_cast<size_t>(ranks));
  for (int from = 0; from < ranks; ++from) {
    const auto& block = received[static_cast<size_t>(from)];
    for (size_t k = 0; k + 2 < block.size(); k += 3) {
      const auto members = membersOf(block[k + 1], block[k + 2]);
      auto& out = answers[static_cast<size_t>(from)];
      out.push_back(block[k]);
      out.push_back(static_cast<int32_t>(members.size()));
      out.insert(out.end(), members.begin(), members.end());
      counters_.venue_ids_sent += static_cast<int64_t>(members.size());
    }
  }
  for (const auto& block : routeInts(answers))
    for (size_t k = 0; k < block.size();) {
      auto& found = waiting_.at(static_cast<size_t>(block[k])).contacts;
      const size_t n = static_cast<size_t>(block[k + 1]);
      found.insert(found.end(), block.begin() + k + 2,
                   block.begin() + k + 2 + n);
      k += 2 + n;
    }
  for (Waiting& w : waiting_)
    offerTo(w.request, w.response, w.index, std::move(w.contacts));
  waiting_.clear();
}

void ResponseRunner::exchangeRemoteRequests() {
  if (!remote_contacts_) return;
  resolveWaiting();
  std::vector<Pending> mine = std::move(outbox_);
  outbox_.clear();
  int64_t landed = 0;
  const int ranks = mpi_runtime::state().size;
  if (ranks > 1 && !rank_of_)
    throw std::runtime_error(
        "contact requests need to know which rank holds a person, and no "
        "rank lookup was set");
  // One block per destination rank. A person no rank holds is not sent, so it
  // shows in the landing check below.
  std::vector<std::vector<int32_t>> blocks(static_cast<size_t>(ranks));
  for (const Pending& p : mine) {
    const int to = ranks > 1 ? rank_of_(p.person) : 0;
    if (to < 0 || to >= ranks) continue;
    blocks[static_cast<size_t>(to)].insert(
        blocks[static_cast<size_t>(to)].end(),
        {p.kind, p.gate, p.person, p.index_case, p.trigger_day, p.due,
         p.response, p.drug, p.regimen, p.course_start, p.test, p.flags,
         p.anchor_day});
  }
  // Sources arrive in rank order, and requests are sorted by data when served
  constexpr size_t kInts = 13;
  for (const auto& all : routeInts(blocks))
    for (size_t i = 0; i + kInts <= all.size(); i += kInts) {
      Pending p;
      p.kind = static_cast<Pending::Kind>(all[i]);
      p.gate = static_cast<uint8_t>(all[i + 1]);
      p.person = all[i + 2];
      p.index_case = all[i + 3];
      p.trigger_day = all[i + 4];
      p.due = all[i + 5];
      p.response = all[i + 6];
      p.drug = all[i + 7];
      p.regimen = all[i + 8];
      p.course_start = all[i + 9];
      p.test = all[i + 10];
      p.flags = static_cast<uint8_t>(all[i + 11]);
      p.anchor_day = all[i + 12];
      if (!world_.getPerson(p.person)) continue;
      pending_.push_back(p);
      ++landed;
    }
  // Each request must be held by exactly one rank. Every rank adds up the same
  // numbers and throws the same text.
  const int64_t sent =
      mpi_runtime::globalSum(static_cast<int64_t>(mine.size()));
  const int64_t held = mpi_runtime::globalSum(landed);
  if (sent != held)
    throw std::runtime_error(
        "a contact request was made for a person no rank holds: " +
        std::to_string(sent) + " requests were sent and " +
        std::to_string(held) + " found their person");
}

int32_t ResponseRunner::anchorDay(const ResponseSpec& response,
                                  const Person& person, int32_t trigger_day,
                                  int32_t sample_day) const {
  // Entering a stage is the onset as far as the response is concerned
  if (!response.on_test_positive) return trigger_day;
  std::optional<double> onset;
  if (person.infection)
    onset = person.infection->getTrajectory().onsetTime(world_.clock);
  else if (person.immunity.last_trajectory != Immunity::kNoTrajectory &&
           person.immunity.last_onset_offset != Immunity::kNoOnset)
    onset = std::floor(static_cast<double>(person.immunity.last_start_day)) +
            person.immunity.last_onset_offset;
  if (onset) return static_cast<int32_t>(std::floor(*onset));
  return response.if_no_onset == IfNoOnset::SampleDay ? sample_day
                                                      : trigger_day;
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
      pathKey(drug, regimen, person.id, course_start), moment,
      static_cast<uint16_t>(drug), static_cast<uint16_t>(regimen));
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
  // One after the other, by the moment each course takes effect, and by the
  // priority of the response that gave it when that is the same
  std::sort(acting.begin(), acting.end(),
            [](const DrugCourse* a, const DrugCourse* b) {
              return std::make_tuple(a->start_day + a->regimen->days_to_onset,
                                     a->priority, a->regimen->drug_index,
                                     a->regimen->regimen_index) <
                     std::make_tuple(b->start_day + b->regimen->days_to_onset,
                                     b->priority, b->regimen->drug_index,
                                     b->regimen->regimen_index);
            });
  for (const DrugCourse* c : acting)
    applyPath(person, c->regimen->drug_index, c->regimen->regimen_index,
              static_cast<int32_t>(c->start_day), 1);
}

void ResponseRunner::takeSample(const ResponseSpec& response, const Pending& p,
                                Person& person, int day) {
  const TestSpec& test = drugs_.config().tests.at(response.test_index);
  // The sample is taken at the end of the day, and the result is decided now
  const double now = world_.clock;
  const auto& trajectories = disease_.getTrajectories();
  const auto heightOf = [&](int index) {
    if (index < 0 || static_cast<size_t>(index) >= trajectories.size())
      throw std::runtime_error(
          "test '" + test.name + "': person " + std::to_string(person.id) +
          " has an infection with no Trajectory, so its test_height is "
          "unknown");
    return trajectories[static_cast<size_t>(index)].test_height;
  };
  bool infected = true;
  double chance = 0.0;
  if (person.infection) {
    // A reinfection is read from the infection they have now
    const InfectionTrajectory& live = person.infection->getTrajectory();
    chance = test.sensitivity(now - live.testStartDay()) *
             heightOf(live.trajectory_index);
  } else if (person.immunity.last_trajectory != Immunity::kNoTrajectory) {
    chance = test.sensitivity(now - person.immunity.last_start_day) *
             heightOf(person.immunity.last_trajectory);
  } else {
    infected = false;
    chance = 1.0 - test.specificity;
  }
  SplitMix64 rng(mix_seed(mix_seed(seed_, hash_name(test.name), kTestTag),
                          static_cast<uint64_t>(person.id),
                          static_cast<uint64_t>(day),
                          hash_name(response.name)));
  const bool positive = uniform01(rng) < chance;
  auto& stats = counters_.tests.at(static_cast<size_t>(response.test_index));
  ++stats.samples;
  ++(infected ? (positive ? stats.true_positive : stats.false_negative)
              : (positive ? stats.false_positive : stats.true_negative));

  Pending result;
  result.kind = Pending::Result;
  result.person = person.id;
  result.trigger_day = day;
  result.due = day + test.resultDelayDays();
  result.response = p.response;
  result.test = response.test_index;
  result.flags =
      (positive ? Pending::kPositive : 0) | (infected ? Pending::kInfected : 0);
  pending_.push_back(result);
}

void ResponseRunner::deliverResult(const Pending& p, int day) {
  const auto& config = drugs_.config();
  Person* person = world_.getPerson(p.person);
  if (!person)
    throw std::runtime_error("a test result for person " +
                             std::to_string(p.person) +
                             " is on a rank that does not hold them");
  const bool positive = p.flags & Pending::kPositive;
  const bool dead = person->is_dead;
  // Only a positive result starts anything, so only that has anything to drop
  if (dead && positive)
    ++counters_.tests.at(static_cast<size_t>(p.test)).dropped_dead;
  if (EventLogger* log = epidemiology_.eventLogger())
    log->logTest(p.person, static_cast<uint16_t>(p.test),
                 static_cast<uint16_t>(p.response), p.trigger_day + 1.0,
                 day + 1.0, p.flags & Pending::kInfected, positive, !dead);
  if (!positive) return;
  for (size_t r = 0; r < config.responses.size(); ++r) {
    const ResponseSpec& response = config.responses[r];
    if (!response.on_test_positive) continue;
    if (!response.requested_by_any &&
        std::find(response.requested_by.begin(), response.requested_by.end(),
                  p.response) == response.requested_by.end())
      continue;
    // A result for someone who has died starts nothing for them, and only
    // traces their contacts when the response says so
    if (dead && !(response.trace_if_dead && response.contact_category >= 0))
      continue;
    const std::pair<int32_t, PersonId> key{static_cast<int32_t>(r), p.person};
    if (!started_by_result_.insert(key).second) continue;
    trigger(r, p.person, day, 1, p.trigger_day);
  }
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
  if (response.test_index >= 0) {
    takeSample(response, p, *person, day);
    return;
  }
  if (drugs_.config().drugs.at(response.drug_index).stock) {
    // Served at the end of this pass from what the stock holds
    Pending waiting = p;
    waiting.kind = Pending::Waiting;
    waiting.due = day + response.max_wait_days;
    pending_.push_back(waiting);
    return;
  }
  giveCourse(*person, p.response, day);
}

void ResponseRunner::runDailyPass(int day) {
  // The pass is the end of the day
  world_.clock = day + 1.0;
  started_by_result_.clear();
  // The routine responses of today, decided by the state that held all day
  fireRoutine(day);
  // Requests made during the day for people on other ranks, due today
  exchangeRemoteRequests();
  const auto& responses = drugs_.config().responses;
  std::vector<Pending> due;
  const auto split = std::stable_partition(
      pending_.begin(), pending_.end(), [&](const Pending& p) {
        return p.kind == Pending::Waiting || p.due > day;
      });
  due.assign(split, pending_.end());
  pending_.erase(split, pending_.end());
  for (const Pending& p : due)
    if (p.due < day)
      throw std::runtime_error("a response request for person " +
                               std::to_string(p.person) + " was due on day " +
                               std::to_string(p.due) +
                               " but the pass for that day did not run");

  // Sorted by data only, so the order is the same at any rank count. Requests
  // of one person are served by priority, lowest first. Treated paths go by
  // the moment their course takes effect first, then by priority.
  const auto key = [&](const Pending& p) {
    const int priority = responses.at(static_cast<size_t>(p.response)).priority;
    const double takes_effect =
        p.kind == Pending::TreatedPath
            ? p.course_start + drugs_.config()
                                   .drugs.at(static_cast<size_t>(p.drug))
                                   .regimens.at(static_cast<size_t>(p.regimen))
                                   .days_to_onset
            : 0.0;
    return std::make_tuple(p.person, static_cast<int>(p.kind), takes_effect,
                           priority, static_cast<int>(p.gate), p.trigger_day,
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
    if (p.kind == Pending::Result) {
      deliverResult(p, day);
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

  allocateStock(day);

  // Requests made in this pass for people on other ranks, so none is left
  // unsent when the checkpoint is written
  exchangeRemoteRequests();

  // A cooldown that has run out can never skip anyone again
  for (size_t r = 0; r < responses.size(); ++r) {
    auto& last = last_request_[r];
    for (auto it = last.begin(); it != last.end();)
      it = day - it->second >= responses[r].cooldown_days ? last.erase(it)
                                                          : std::next(it);
  }
  // A change of an active_when holds from the next day
  stepActive(day);
}

std::vector<ResponseRunner::Pending> ResponseRunner::sortedPending() const {
  std::vector<Pending> out = pending_;
  const auto key = [](const Pending& p) {
    return std::make_tuple(p.person, static_cast<int>(p.kind), p.due,
                           p.response, static_cast<int>(p.gate), p.trigger_day,
                           p.index_case, p.drug, p.regimen, p.course_start,
                           p.test, static_cast<int>(p.flags), p.anchor_day);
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

void ResponseRunner::restoreWindowRecord(int32_t day, uint8_t slot,
                                         const std::string& type,
                                         std::vector<PersonId> attendees) {
  const int id = world_.getEncounterTypeIndex(type);
  if (id < 0)
    throw std::runtime_error(
        "restoreFromCheckpoint: the Contact window holds encounter type '" +
        type + "', which the world does not have");
  EncounterRecord r;
  r.day = day;
  r.slot = slot;
  r.type = static_cast<uint8_t>(id);
  r.attendees = std::move(attendees);
  window_.restore(std::move(r));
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
    h ^= mix_seed(
        mix_seed(mix_seed(0x5E9D1A6ULL, static_cast<uint64_t>(p.person),
                          (static_cast<uint64_t>(p.kind) << 8) | p.gate,
                          static_cast<uint64_t>(p.due)),
                 static_cast<uint64_t>(p.trigger_day),
                 static_cast<uint64_t>(p.response + 1) ^
                     (static_cast<uint64_t>(p.drug + 1) << 16) ^
                     (static_cast<uint64_t>(p.regimen + 1) << 32),
                 static_cast<uint64_t>(p.index_case + 1) ^
                     (static_cast<uint64_t>(p.course_start) << 32)),
        static_cast<uint64_t>(p.test + 1) |
            (static_cast<uint64_t>(p.flags) << 32),
        static_cast<uint64_t>(p.anchor_day));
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
    const int64_t expired = total(c.expired_no_stock);
    const int64_t inactive = total(c.skipped_inactive);
    const int64_t past_retention = total(c.lookbacks_past_retention);
    if (!print) continue;
    out << "[response] " << responses[r].name << ": triggered " << triggered;
    for (size_t g = 0; g < failed.size(); ++g)
      out << ", failed gate " << g + 1 << ": " << failed[g];
    if (responses[r].contact_category >= 0) {
      out << ", contacts offered " << offered << ", not selected " << refused;
      for (const ContactLink& link :
           drugs_.config()
               .contact_categories.at(responses[r].contact_category)
               .links)
        if (link.kind == ContactLink::Encounters) {
          out << ", lookbacks past the " << window_.retention() << " days kept "
              << past_retention;
          break;
        }
    }
    out << ", dropped (dead) " << dropped << ", cooldown skips " << skips
        << ", requested " << requested << ", blocked by course " << blocked
        << ", courses started " << started << " (" << on_infected
        << " on people already infected)";
    if (responses[r].max_wait_days >= 0)
      out << ", expired for want of stock " << expired;
    if (responses[r].active_when) out << ", skipped while off " << inactive;
    out << "\n";
  }
  for (size_t d = 0; d < drugs_.config().drugs.size(); ++d)
    if (print && drugs_.config().drugs[d].stock)
      out << "[stock] " << drugs_.config().drugs[d].name << ": "
          << stock_level_[d] << " courses left\n";
  const int64_t asks = total(counters_.venue_asks);
  const int64_t ids = total(counters_.venue_ids_sent);
  if (print && asks > 0)
    out << "[contacts] venue lookups " << asks << ", member ids returned "
        << ids << "\n";
  for (size_t t = 0; t < counters_.tests.size(); ++t) {
    const auto& c = counters_.tests[t];
    const int64_t samples = total(c.samples);
    const int64_t tp = total(c.true_positive);
    const int64_t fp = total(c.false_positive);
    const int64_t tn = total(c.true_negative);
    const int64_t fn = total(c.false_negative);
    const int64_t dropped = total(c.dropped_dead);
    if (print)
      out << "[test] " << drugs_.config().tests[t].name << ": samples "
          << samples << ", true positive " << tp << ", false positive " << fp
          << ", true negative " << tn << ", false negative " << fn
          << ", results dropped (dead) " << dropped << "\n";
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

namespace {
// Every counter in one fixed order, so saving and adding back cannot differ
template <typename Counters, typename Visit>
void visitCounters(Counters& c, Visit&& visit) {
  for (auto& r : c.responses) {
    visit(r.triggered);
    for (auto& f : r.failed_gate) visit(f);
    visit(r.dropped_dead);
    visit(r.cooldown_skips);
    visit(r.contacts_offered);
    visit(r.lookbacks_past_retention);
    visit(r.not_selected);
    visit(r.requested);
    visit(r.skipped_inactive);
    visit(r.expired_no_stock);
    visit(r.blocked_by_course);
    visit(r.courses_started);
    visit(r.started_on_infected);
  }
  for (auto& t : c.tests) {
    visit(t.samples);
    visit(t.true_positive);
    visit(t.false_positive);
    visit(t.true_negative);
    visit(t.false_negative);
    visit(t.dropped_dead);
  }
  visit(c.paths_applied_at_onset);
  visit(c.paths_applied_at_infection);
  visit(c.paths_not_drawn);
  visit(c.paths_no_future);
  visit(c.paths_skipped_not_infected);
  visit(c.paths_skipped_dead);
  // The venue lookups are left out: they count messages between ranks, which
  // depend on how many ranks this run has
}
}  // namespace

std::vector<int64_t> ResponseRunner::savedCounters() const {
  std::vector<int64_t> out;
  visitCounters(counters_, [&](const int64_t& v) { out.push_back(v); });
  return out;
}

void ResponseRunner::addSavedCounters(const std::vector<int64_t>& values,
                                      bool keep) {
  size_t expected = 0;
  visitCounters(counters_, [&](int64_t&) { ++expected; });
  if (values.size() != expected)
    throw std::runtime_error(
        "restoreFromCheckpoint: the checkpoint holds " +
        std::to_string(values.size()) +
        " response counters but this run's case_response_file has " +
        std::to_string(expected) +
        ". Resume with the responses, gates and tests it ran with.");
  if (!keep) return;
  size_t at = 0;
  visitCounters(counters_, [&](int64_t& v) { v += values[at++]; });
}

std::vector<std::pair<uint16_t, int64_t>> ResponseRunner::savedNoRule() const {
  std::vector<std::pair<uint16_t, int64_t>> out;
  for (const auto& [stage, n] : epidemiology_.treatedPathNoRuleByStage())
    out.push_back({stage, static_cast<int64_t>(n)});
  return out;
}

void ResponseRunner::addSavedNoRule(uint16_t stage, int64_t count) {
  epidemiology_.addTreatedPathNoRule(stage, static_cast<uint64_t>(count));
}

int ResponseRunner::routineDay(uint64_t seed, const std::string& response,
                               PersonId person, int period) {
  SplitMix64 rng(mix_seed(mix_seed(seed, hash_name(response), kRoutineTag),
                          static_cast<uint64_t>(person)));
  return static_cast<int>(bounded(rng, static_cast<uint64_t>(period)));
}

void ResponseRunner::fireRoutine(int day) {
  const auto& responses = drugs_.config().responses;
  for (size_t r = 0; r < responses.size(); ++r) {
    const ResponseSpec& response = responses[r];
    if (response.every_days == 0) continue;
    const int today = day % response.every_days;
    if (response.same_day && today != 0) continue;
    // One integer test for each person here. Only the people whose day it is
    // meet the filter.
    // ponytail: scans every local person, bucket them by day if it shows in a
    // profile
    for (const Person& person : world_.people) {
      if (person.is_dead) continue;
      if (!response.same_day && routineDay(seed_, response.name, person.id,
                                           response.every_days) != today)
        continue;
      if (!matchesAllCriteria(person, response.selection, &world_) ||
          (!response.exclude.empty() &&
           matchesAllCriteria(person, response.exclude, &world_)))
        continue;
      trigger(r, person.id, day, 0, day);
    }
  }
}

void ResponseRunner::stepActive(int day) {
  for (ResponseSpec& response : drugs_.config().responses) {
    if (!response.active_when) continue;
    if (!metrics_)
      throw std::logic_error("response '" + response.name +
                             "' has an active_when, but the runner was given "
                             "no observed metrics to read it from");
    response.active_when->step(day,
                               metrics_->value(response.active_when->metric));
  }
}

std::vector<ResponseRunner::ActiveState> ResponseRunner::activeStates() const {
  std::vector<ActiveState> out;
  for (const ResponseSpec& response : drugs_.config().responses)
    if (response.active_when)
      out.push_back({response.name,
                     static_cast<const TriggerCell&>(*response.active_when)});
  return out;
}

void ResponseRunner::restoreActiveStates(
    const std::vector<ActiveState>& stored) {
  auto current = activeStates();
  const auto names = [](const std::vector<ActiveState>& states) {
    std::vector<std::string> out;
    for (const auto& s : states) out.push_back(s.response);
    std::sort(out.begin(), out.end());
    return out;
  };
  if (names(stored) != names(current)) {
    const auto join = [](const std::vector<std::string>& v) {
      std::string out;
      for (const auto& n : v) out += (out.empty() ? "" : ", ") + n;
      return out.empty() ? std::string("none") : out;
    };
    throw std::runtime_error(
        "restoreFromCheckpoint: the checkpoint holds the active_when state of "
        "responses [" +
        join(names(stored)) +
        "] but this run's case_response_file has an "
        "active_when on [" +
        join(names(current)) +
        "]. A trigger's state cannot be rebuilt; resume with the same "
        "responses");
  }
  for (ResponseSpec& response : drugs_.config().responses) {
    if (!response.active_when) continue;
    for (const auto& s : stored)
      if (s.response == response.name)
        static_cast<TriggerCell&>(*response.active_when) = s.cell;
  }
}

uint64_t ResponseRunner::activeHash() const {
  uint64_t h = 0;
  for (const auto& s : activeStates())
    h ^= mix_seed(mix_seed(0xAC71FEULL, hash_name(s.response),
                           static_cast<uint64_t>(s.cell.closed)),
                  static_cast<uint64_t>(s.cell.anchor_day),
                  static_cast<uint64_t>(s.cell.anchor_value));
  return h;
}

}  // namespace june
