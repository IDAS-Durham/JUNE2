#pragma once

#include <cstdint>
#include <functional>
#include <iosfwd>
#include <set>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "core/world_state.h"
#include "epidemiology/contact_window.h"
#include "epidemiology/disease.h"
#include "epidemiology/drug_manager.h"
#include "epidemiology/observed_metrics.h"

namespace june {

class Epidemiology;

// Runs the responses of a case response file. A hook in the infection replay
// notes who triggered a response during the day. The daily pass, after the last
// slot, decides the gates, starts courses and applies treated paths. Whatever
// it produces acts from the next day.
//
// Every random choice is a pure function of the run seed, the response name,
// the gate position, the person, the index case and the trigger day. Requests
// are sorted by data before they are served, so the result is the same at any
// rank count. A request lives on the rank that owns its person.
class ResponseRunner {
 public:
  // One request waiting for its day. A Gate request is a person who has to
  // pass gate `gate` of response `response`. A TreatedPath request is a course
  // that reaches its onset: the drug and regimen, and the day the course began.
  // A Waiting request has passed its last gate and waits for the stock of its
  // drug: `due` is the last day it can be served, the request was made
  // `max_wait_days` before it.
  // A Result is a test whose sample was taken (trigger_day is the sample day)
  // and whose result, already decided, comes back on `due`.
  struct Pending {
    enum Kind : uint8_t { Gate = 0, TreatedPath = 1, Result = 2, Waiting = 3 };
    static constexpr uint8_t kPositive = 1;  // Result: the result is positive
    static constexpr uint8_t kInfected = 2;  // Result: they were infected
    Kind kind = Gate;
    uint8_t gate = 0;
    PersonId person = -1;
    PersonId index_case = -1;  // -1 when the person is their own subject
    int32_t trigger_day = 0;
    int32_t due = 0;           // the daily pass that handles it
    int32_t response = -1;     // the response behind the request, always set
    int32_t drug = -1;         // TreatedPath
    int32_t regimen = -1;      // TreatedPath
    int32_t course_start = 0;  // TreatedPath
    int32_t test = -1;         // Result
    uint8_t flags = 0;         // Result
    // The day a lookback counts back from, for a response that has one
    int32_t anchor_day = 0;

    friend bool operator==(const Pending& a, const Pending& b) {
      return a.kind == b.kind && a.gate == b.gate && a.person == b.person &&
             a.index_case == b.index_case && a.trigger_day == b.trigger_day &&
             a.due == b.due && a.response == b.response && a.drug == b.drug &&
             a.regimen == b.regimen && a.course_start == b.course_start &&
             a.test == b.test && a.flags == b.flags &&
             a.anchor_day == b.anchor_day;
    }
  };

  // What the run did, on this rank. printRunSummary adds them over the ranks.
  struct Counters {
    struct PerResponse {
      int64_t triggered = 0;
      std::vector<int64_t> failed_gate;  // one per gate
      int64_t dropped_dead = 0;
      int64_t cooldown_skips = 0;
      int64_t contacts_offered = 0;          // requests made for contacts
      int64_t lookbacks_past_retention = 0;  // reached days already forgotten
      int64_t not_selected = 0;  // contacts the selection filter refused
      int64_t requested = 0;
      int64_t skipped_inactive =
          0;  // triggers that fired while active_when was off
      int64_t expired_no_stock = 0;  // waited for the stock and ran out of days
      int64_t blocked_by_course = 0;
      int64_t courses_started = 0;
      int64_t started_on_infected = 0;
    };
    // What each test did, decided when the sample was taken
    struct PerTest {
      int64_t samples = 0;
      int64_t true_positive = 0;
      int64_t false_positive = 0;
      int64_t true_negative = 0;
      int64_t false_negative = 0;
      int64_t dropped_dead = 0;  // results for people who died before the day
    };
    std::vector<PerResponse> responses;
    std::vector<PerTest> tests;
    int64_t paths_applied_at_onset = 0;
    int64_t paths_applied_at_infection = 0;
    int64_t paths_not_drawn = 0;
    int64_t paths_no_future = 0;
    int64_t paths_skipped_not_infected = 0;
    int64_t paths_skipped_dead = 0;
    // Messages for venues owned by another rank: members asked for, and the
    // ids that came back, counted on the rank that answers
    int64_t venue_asks = 0;
    int64_t venue_ids_sent = 0;
  };

  ResponseRunner(DrugManager& drugs, Epidemiology& epidemiology,
                 WorldState& world, const Disease& disease, uint64_t seed);

  bool active() const { return !drugs_.config().responses.empty(); }

  // Collective. Resolves each gate's table against the world, and checks that
  // every person on every rank has a row. Every rank throws the same message.
  void resolveGates();

  // Collective. Resolves each contact link's activity against the world and
  // each response's selection filter. For a shared venue link it sends every
  // registration to the rank that owns the venue, which keeps the members of
  // its venues, and checks max_group_size over each venue with its people
  // added up over the ranks. An activity with no fixed members (made on the
  // fly, or a transport line) is refused with its name. Every rank throws the
  // same message. `on_the_fly` says whether an activity has a rule for venues
  // made on the fly.
  void resolveContacts(
      std::function<bool(const std::string&)> on_the_fly = nullptr);

  // The people `index` is in contact with through the links of `category`,
  // once each, in ascending id order: those registered to one of the index's
  // venues for a linked activity, their partners in a linked
  // Network, and those who attended a linked kind of encounter with them since
  // `from_day` (`lookback_days` of a link before `anchor_day`). A contact may
  // be on another rank. `past_retention` is set when an encounters link wanted
  // days the window has already forgotten. A venue owned by another rank is
  // not read here: with `remote` it is added there as (link table, venue) for
  // the caller to ask its owner, and without it that is an error.
  std::vector<PersonId> contactsOf(
      const Person& index, int category, int32_t anchor_day = 0,
      bool* past_retention = nullptr,
      std::vector<std::pair<int, VenueId>>* remote = nullptr) const;

  // True when some response reads encounter attendance, so the simulator must
  // record it
  bool windowActive() const { return window_active_; }
  ContactWindow& window() { return window_; }
  const ContactWindow& window() const { return window_; }
  // Days of attendance the responses need at the least, and the days kept
  int retentionFloor() const { return retention_floor_; }
  // Contact requests made on this rank for people held by another, not yet sent
  size_t outboxSize() const { return outbox_.size(); }

  // Startup lines: each response and the days it takes, from trigger to action
  void printStartup(std::ostream& out) const;

  // The day being simulated, for the trigger day of what fires in it
  void beginDay(int day) {
    day_ = day;
    world_.clock = day;
  }

  // A person has entered the stage at `index` of their transitions. Fires each
  // response that lists the stage and whose listed stages the person has not
  // entered before in this infection, worked out from the list itself.
  void onEnter(PersonId person,
               const std::vector<std::pair<double, uint16_t>>& transitions,
               size_t index);

  // A new infection is first looked at: apply the treated paths of courses
  // that are already past their onset.
  void onInfection(Person& person);

  // Position in `transitions` of the stage a person is in at `time`
  static size_t stageIndexAt(
      const std::vector<std::pair<double, uint16_t>>& transitions, double time);

  // End of the day `day`, after the last slot
  void runDailyPass(int day);

  // Says which rank holds a person, for requests made for people on other
  // ranks. Needed when the run has more than one rank.
  void setRankOf(std::function<int(PersonId)> rank_of) {
    rank_of_ = std::move(rank_of);
  }
  void setVenueRankOf(std::function<int(VenueId)> venue_rank_of) {
    venue_rank_of_ = std::move(venue_rank_of);
  }

  // Collective when contacts may be on other ranks, and every rank calls it:
  // first asks the owner of each venue another rank holds for its members and
  // finishes the triggers that were waiting for them, then sends each request
  // made for a person on another rank to the rank that holds them, rank to
  // rank. Every request must land on exactly one rank, or every rank throws.
  void exchangeRemoteRequests();

  // The metrics an active_when reads, which must be set before the first pass
  // when some response has one
  void setObservedMetrics(const ObservedMetrics* metrics) {
    metrics_ = metrics;
  }
  // The state of every active_when, by response name in response order. The
  // same on every rank.
  struct ActiveState {
    std::string response;
    TriggerCell cell;
  };
  std::vector<ActiveState> activeStates() const;
  // A checkpoint restore. The stored names must be exactly the responses that
  // have an active_when now, or it throws.
  void restoreActiveStates(const std::vector<ActiveState>& stored);
  // The state of every active_when for the day hash. The same on every rank,
  // so a caller XORing over ranks counts it on one rank only.
  uint64_t activeHash() const;

  // The day of the period a person is routinely reached on, 0 to period - 1.
  // Depends on the seed, the response name and the person only.
  static int routineDay(uint64_t seed, const std::string& response,
                        PersonId person, int period);

  // Courses left in the stock of `drug`. Only drugs with a stock have a level.
  int64_t stockLevel(int drug) const {
    return stock_level_.at(static_cast<size_t>(drug));
  }
  // A checkpoint restore: the level every rank holds
  void restoreStockLevel(int drug, int64_t level);
  // The level of every stock, for the day hash. The same on every rank, so a
  // caller XORing over ranks counts it on one rank only.
  uint64_t stockHash() const;
  // A person's place in the lottery of one cell of a drug's stock: the lowest
  // keys are served first
  static uint64_t stockKey(uint64_t seed, PersonId person, int drug, int tier,
                           int32_t request_day);

  // Collective, every rank calls it, rank 0 prints
  void printRunSummary(std::ostream& out) const;

  const Counters& counters() const { return counters_; }

  // The counters in a fixed order, for the checkpoint, so a resumed run prints
  // totals for the whole run. Per rank. A restore adds every rank's values to
  // one rank, since only their sum over the ranks is ever read.
  std::vector<int64_t> savedCounters() const;
  // Throws when the length is not the one this file's responses and tests give,
  // on every rank, and adds the values on the rank that is told to keep them
  void addSavedCounters(const std::vector<int64_t>& values, bool keep);
  // People left unchanged for want of a rule, by stage: (stage, count)
  std::vector<std::pair<uint16_t, int64_t>> savedNoRule() const;
  void addSavedNoRule(uint16_t stage, int64_t count);

  // A number that depends on the pending requests and the cooldowns only, not
  // on how they are stored or on the rank count once XORed over the ranks.
  uint64_t stateHash() const;
  // The same for the Contact window, as it stands on the current day
  uint64_t windowHash() const { return window_.stateHash(day_); }

  // --- Checkpoint ---
  // Pending requests in sorted order
  std::vector<Pending> sortedPending() const;
  void restorePending(const Pending& pending) { pending_.push_back(pending); }
  // (response index, person, day of the last request) in sorted order
  struct Cooldown {
    int32_t response;
    PersonId person;
    int32_t day;
  };
  std::vector<Cooldown> sortedCooldowns() const;
  void restoreCooldown(const Cooldown& c) {
    last_request_[static_cast<size_t>(c.response)][c.person] = c.day;
  }
  // The Contact window's records, named by encounter type, and their restore
  const std::string& encounterTypeName(uint8_t id) const {
    return world_.encounter_type_names.at(id);
  }
  // Throws on an unknown encounter type name
  void restoreWindowRecord(int32_t day, uint8_t slot, const std::string& type,
                           std::vector<PersonId> attendees);
  // After every shard has been read: keep the records that have someone here
  void finishWindowRestore(int32_t now) { window_.finishRestore(world_, now); }
  // Index of the named response, throws on an unknown name
  int findResponse(const std::string& name) const;
  const std::string& responseName(int index) const {
    return drugs_.config().responses.at(static_cast<size_t>(index)).name;
  }

 private:
  uint64_t gateKey(const ResponseSpec& response, uint8_t gate,
                   const Pending& p) const;
  // Make the requests of response `r` for `person`, one for each contact when
  // the response is about contacts. They are due `extra_days` after the
  // response's own first delay would put them.
  void trigger(size_t r, PersonId person, int32_t trigger_day, int extra_days,
               int32_t sample_day);
  int32_t anchorDay(const ResponseSpec& response, const Person& person,
                    int32_t trigger_day, int32_t sample_day) const;
  void takeSample(const ResponseSpec& response, const Pending& p,
                  Person& person, int day);
  void deliverResult(const Pending& p, int day);
  uint64_t pathKey(int drug, int regimen, PersonId person,
                   int32_t course_start) const;
  void serveGate(const Pending& p, int day);
  // Start the course a response gives, from the day after `day`, and schedule
  // its treated path. False when the person may not take it.
  bool giveCourse(Person& person, int response, int day);
  // End of the pass: refill the stocks, and serve the waiting requests of each
  // drug with a stock from what is left. Collective.
  void allocateStock(int day);
  // Fire each routine response for the people whose day it is
  void fireRoutine(int day);
  // Step each active_when with the metrics of the day that just ended
  void stepActive(int day);
  void applyPath(Person& person, int drug, int regimen, int32_t course_start,
                 uint8_t moment);

  // The rank that owns a venue, -1 when none does
  int ownerOfVenue(VenueId venue) const;
  // Everyone registered to `venue` for the link's activity, in ascending id
  // order. Only for a venue this rank owns.
  std::vector<PersonId> membersOf(int table, VenueId venue) const;
  // Hand the request to each contact: this rank's pending queue, or the outbox
  void offerTo(const Pending& request, size_t r, PersonId index,
               std::vector<PersonId> contacts);
  // Ask the owners of the venues the waiting triggers need, in two rounds
  void resolveWaiting();

  // The least days of attendance the responses can look back, from the longest
  // lookback and the longest wait before a trace
  int computeRetentionFloor() const;

  DrugManager& drugs_;
  Epidemiology& epidemiology_;
  WorldState& world_;
  const Disease& disease_;
  uint64_t seed_;
  int day_ = 0;
  std::vector<Pending> pending_;
  // Within one pass: the (response, person) pairs a positive result already
  // started, so two results for one person on one day start a response once
  std::set<std::pair<int32_t, PersonId>> started_by_result_;
  // Requests for contacts held by other ranks, until the next exchange
  std::vector<Pending> outbox_;
  // A trigger whose contacts include venues owned by another rank, until the
  // exchange has the members. Empty whenever a checkpoint is written.
  struct Waiting {
    Pending request;
    size_t response;
    PersonId index;
    std::vector<PersonId> contacts;
    std::vector<std::pair<int, VenueId>> asks;
  };
  std::vector<Waiting> waiting_;
  // Per shared venue link: (venue, person) pairs for the venues this rank
  // owns, sorted, one per registration
  std::vector<std::vector<std::pair<VenueId, PersonId>>> members_;
  ContactWindow window_;
  std::function<int(PersonId)> rank_of_;
  std::function<int(VenueId)> venue_rank_of_;
  bool window_active_ = false;
  // Some category has a link whose contacts can be on another rank
  bool remote_contacts_ = false;
  int retention_floor_ = 0;
  // Per response: the day this response last requested for a person
  std::vector<std::unordered_map<PersonId, int32_t>> last_request_;
  Counters counters_;
  // Per drug, courses left. Meaningful for drugs with a stock.
  std::vector<int64_t> stock_level_;
  const ObservedMetrics* metrics_ = nullptr;
};

}  // namespace june
