// Simulator follow rules: each slot, followers are placed at the venue their
// host resolved, then the slot's encounter attendance (with the followers it
// gained) is recorded for the Contact window. Split from
// simulator_encounters.cpp (declared in simulation/simulator.h; the binding
// helpers in simulation/follow_rules/bindings.h).
#include <algorithm>
#include <cstdint>
#include <iostream>
#include <map>
#include <stdexcept>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "simulation/follow_rules/bindings.h"
#include "simulation/simulator.h"
#include "utils/deterministic_rng.h"
#ifdef USE_MPI
#include "parallel/mpi_utils.h"
#endif

namespace june {

namespace {

// Where a host is this slot, as seen by its followers. activity is the host's
// resolved activity, used to decide the follower-side activity exception.
// venue_type travels with the venue because a follower's rank may not hold the
// host's venue in its own halo and so cannot type it locally.
using follow_detail::HostSlot;

#ifdef USE_MPI
// Route network follow invites across ranks: apply each (follower, host) pair
// whose follower is local, keeping the smallest host_id (order-independent, so
// identical at any rank count). A follower already claimed by an earlier rule
// on its own rank is dropped here, so exclusivity holds at any rank count.
void applyFollowInvites(
    const std::vector<std::pair<PersonId, PersonId>>& invites,
    const FollowConfig& fc, WorldState& world,
    std::unordered_map<PersonId, PersonId>& follower_host,
    std::unordered_map<PersonId, PersonId>* new_follows,
    const std::unordered_set<PersonId>& follower_excl) {
  std::vector<int32_t> local;
  local.reserve(invites.size() * 2);
  for (const auto& [f, h] : invites) {
    local.push_back(f);
    local.push_back(h);
  }
  std::vector<int32_t> all = mpi_utils::allgathervInt32(local);
  for (size_t i = 0; i + 1 < all.size(); i += 2) {
    PersonId f = all[i], h = all[i + 1];
    if (follower_excl.count(f)) continue;  // claimed by an earlier rule
    auto existing = follower_host.find(f);
    if (existing != follower_host.end() && existing->second <= h) continue;
    auto mi = world.person_index.find(f);
    if (mi == world.person_index.end()) continue;  // not local to this rank
    const Person& fp = world.people[mi->second];
    if (fp.is_dead || fp.schedule_hop.isActive()) continue;
    if (!filtering::matchesCriteria(fp, &world, fc.follower)) continue;
    follower_host[f] = h;
    if (new_follows) (*new_follows)[f] = h;
  }
}

// A network criteria follower picks its host locally, but that host may live on
// another rank. This gathers every (follower, host) pick and each rank adds to
// its active set the hosts it owns, so their locations get broadcast for
// mirroring. The follower side of the pick was already recorded locally.
void activateRemoteCriteriaHosts(
    const std::vector<std::pair<PersonId, PersonId>>& picks, WorldState& world,
    std::unordered_set<PersonId>& active_hosts) {
  std::vector<int32_t> local;
  local.reserve(picks.size() * 2);
  for (const auto& [f, h] : picks) {
    local.push_back(f);
    local.push_back(h);
  }
  std::vector<int32_t> all = mpi_utils::allgathervInt32(local);
  for (size_t i = 0; i + 1 < all.size(); i += 2) {
    PersonId h = all[i + 1];
    if (world.person_index.count(h)) active_hosts.insert(h);
  }
}

// Broadcast the hosts that are active this slot so remote followers can mirror.
// The caller passes active_now already holding this rank's active hosts; each
// is sent with its location and the received remote hosts are added back into
// active_now (and, where they have a venue, host_loc). The host's activity
// travels too so the activity exception works cross-rank. Sending only the
// slot-active hosts (not every enrolled host) keeps an off-hop host from being
// mirrored on a hop span.
//
// Ints per host on the wire. Shared by the packer, the bounds guard and the
// unpack stride so the two halves cannot drift.
constexpr size_t kHostLocationInts = 5;

void broadcastHostLocations(WorldState& world,
                            const std::vector<PersonLocation>& locations,
                            std::unordered_map<PersonId, HostSlot>& host_loc,
                            std::unordered_set<PersonId>& active_now) {
  std::vector<int32_t> local;
  for (PersonId h : active_now) {
    auto hi = world.person_index.find(h);
    if (hi == world.person_index.end()) continue;
    const PersonLocation& hl = locations[hi->second];
    local.push_back(h);
    local.push_back(hl.venue_id);
    local.push_back(hl.subset_index);
    local.push_back(hl.activity_index);
    local.push_back(world.getVenueTypeId(hl.venue_id));
  }
  std::vector<int32_t> all = mpi_utils::allgathervInt32(local);
  for (size_t i = 0; i + kHostLocationInts <= all.size();
       i += kHostLocationInts) {
    PersonId h = all[i];
    VenueId v = all[i + 1];
    SubsetIndex s = all[i + 2];
    int16_t act = static_cast<int16_t>(all[i + 3]);
    uint8_t venue_type = static_cast<uint8_t>(all[i + 4]);
    active_now.insert(h);
    if (v < 0) continue;
    // The sender typed this venue against its own all-venue type map, and the
    // v < 0 check above has already excluded venue-less hosts, so an unknown
    // type arriving here means the wire and the sender's venue registry have
    // diverged.
    if (venue_type == kUnknownVenueTypeId)
      throw std::runtime_error(
          "follow: host " + std::to_string(h) +
          " was broadcast with an unresolvable venue type for venue " +
          std::to_string(v));
    host_loc[h] = {v, s, act, venue_type};
  }
}
#endif  // USE_MPI

}  // namespace

void Simulator::injectFollowsIntoSlot(int time_slot_index) {
  const auto& rules = config_.follows.rules;
  if (rules.empty()) return;
  if (follow_state_.size() != rules.size()) follow_state_.resize(rules.size());

  const int day = static_cast<int>(current_simulation_time_);
  bool exchange = false;
#ifdef USE_MPI
  exchange = domain_mgr_ != nullptr && domain_mgr_->getNumRanks() > 1;
#endif

  // The rules run in config order, carrying forward everyone an earlier rule
  // has bound as a follower. A later rule yields to them, so a follower belongs
  // to the first rule that binds it, and a host may recur across rules. Config
  // order is fixed on every rank, so the resolution is the same at any rank
  // count.
  std::unordered_set<PersonId> committed_followers;
  std::vector<follow_detail::RuleSlot> slots(rules.size());
  for (size_t ri = 0; ri < rules.size(); ++ri) {
    if (!rules[ri].enabled) continue;
    processFollowRule(time_slot_index, day, static_cast<uint8_t>(ri), rules[ri],
                      follow_state_[ri], slots[ri], committed_followers);
  }

  // A host may itself follow, so some followers' hosts are followers too. Find
  // the live bonds whose follower is also someone's host (everyone else cannot
  // be part of a loop), share them, and settle them: a loop is cut by refusing
  // its last bond in a fixed order, so the cut is the same at any rank count.
  std::vector<follow_detail::FollowEdge> edges;
  for (size_t ri = 0; ri < rules.size(); ++ri)
    for (const auto& [f, h] : follow_state_[ri].follower_host)
      if (slots[ri].active_now.count(h))
        edges.push_back({static_cast<int>(ri), f, h});
  std::vector<uint8_t> is_host(
      static_cast<size_t>(
          follow_detail::maxPersonIdAcrossRanks(world_, exchange) + 1),
      0);
  for (const auto& e : edges) is_host[static_cast<size_t>(e.host)] = 1;
  follow_detail::orAcrossRanks(is_host, exchange);
  std::vector<int32_t> flat;
  for (const auto& e : edges)
    if (is_host[static_cast<size_t>(e.follower)])
      flat.insert(flat.end(), {e.rule, e.follower, e.host});
  std::vector<follow_detail::FollowEdge> chain;
  const std::vector<int32_t> all =
      follow_detail::gatherAllRanks(flat, exchange);
  for (size_t i = 0; i + 3 <= all.size(); i += 3)
    chain.push_back({all[i], all[i + 1], all[i + 2]});

  std::unordered_map<PersonId, PersonId> parent;
  std::unordered_map<PersonId, follow_detail::HostSlot> all_loc;
  if (!chain.empty()) {
    std::vector<follow_detail::FollowEdge> refused;
    parent = follow_detail::flattenFollowEdges(chain, refused);
    for (const auto& r : refused)
      follow_state_[static_cast<size_t>(r.rule)].follower_host.erase(
          r.follower);
    if (!refused.empty() && getRank() == 0)
      std::cout << "[follow] day " << day << ": refused " << refused.size()
                << " bond(s) that would close a loop\n";
    // A chain's root can be on another rank and in no rule's broadcast, so
    // share every rule's hosts once, before anyone moves.
    std::unordered_set<PersonId> active;
    for (const auto& s : slots) {
      all_loc.insert(s.host_loc.begin(), s.host_loc.end());
      active.insert(s.active_now.begin(), s.active_now.end());
    }
#ifdef USE_MPI
    if (exchange) broadcastHostLocations(world_, locations_, all_loc, active);
#endif
  }

  // Followers bound for a line take over their host's rider entries, so they
  // board the same runtime groups at the same time. Done once for all rules,
  // since it costs one exchange between ranks.
  std::vector<std::pair<PersonId, PersonId>> cotravel;
  for (size_t ri = 0; ri < rules.size(); ++ri) {
    if (!rules[ri].enabled) continue;
    mirrorFollowRule(rules[ri], follow_state_[ri],
                     chain.empty() ? slots[ri].host_loc : all_loc, parent,
                     cotravel);
  }
  if (runtime_group_allocator_)
    runtime_group_allocator_->attachFollowers(cotravel);
}

void Simulator::processFollowRule(
    int time_slot_index, int day, uint8_t rule_id, const FollowConfig& fc,
    FollowRuntime& st, follow_detail::RuleSlot& slot,
    std::unordered_set<PersonId>& committed_followers) {
  // With the world split across ranks, who may follow, the hosts of a venue
  // pool and the capped sets all come from exchanges every rank joins, so the
  // outcome does not depend on the rank count.
  bool exchange = false;
#ifdef USE_MPI
  exchange = domain_mgr_ != nullptr && domain_mgr_->getNumRanks() > 1;
#endif

  // A person follows under at most one rule, the first that binds them; a
  // host may follow too, and a chain is settled once every rule has run. These
  // are this rank's people; the table merges them across ranks.
  const std::unordered_set<PersonId>& follower_excl = committed_followers;

  // A binding this rule already holds may have just been claimed by an earlier
  // rule; drop it so exclusivity holds. A criteria rebuild would redo this, but
  // it only runs on a new day, so this also covers a criteria rule between
  // rebuilds.
  for (auto it = st.follower_host.begin(); it != st.follower_host.end();) {
    if (follower_excl.count(it->first))
      it = st.follower_host.erase(it);
    else
      ++it;
  }

  // 1. Form the bindings. Criteria has no randomness, so its whole set of
  //    bindings is rebuilt once a day; being derived rather than rolled, a
  //    fresh run and one resumed from a checkpoint arrive at the same bindings
  //    with nothing saved. Stochastic instead enrols each host once (as a trip
  //    starts for a hop span, or once up front for a standing span) and keeps
  //    it, serialising the result. In both cases a network pool may reach
  //    across ranks: criteria routes each remote host to its owner so its
  //    location is broadcast, stochastic routes each remote follower to its
  //    owner.
  bool span_standing = fc.span == FollowConfig::Span::Standing;
  const uint64_t seed = config_.simulation.random_seed;
  std::vector<std::pair<PersonId, PersonId>> remote_pairs;
  std::unordered_map<PersonId, PersonId> new_follows;
  if (fc.usesCriteria()) {
    if (day != st.follow_day) {
      st.follow_day = day;
      const follow_detail::FollowPeople people =
          follow_detail::buildFollowPeople(world_, fc, false, follower_excl,
                                           exchange);
      follow_detail::rebuildCriteriaBindings(
          world_, fc, seed, people, st.follower_host, st.active_hosts,
          exchange ? &remote_pairs : nullptr, fc.log ? &new_follows : nullptr,
          exchange);
#ifdef USE_MPI
      if (exchange)
        activateRemoteCriteriaHosts(remote_pairs, world_, st.active_hosts);
#endif
    }
  } else {
    const follow_detail::FollowPeople people = follow_detail::buildFollowPeople(
        world_, fc, true, follower_excl, exchange);
    follow_detail::enrolFollowHosts(world_, fc, config_.schedule, seed,
                                    span_standing, people, st.active_hosts,
                                    st.follower_host, day,
                                    exchange ? &remote_pairs : nullptr,
                                    fc.log ? &new_follows : nullptr, exchange);
#ifdef USE_MPI
    if (exchange && fc.usesNetwork())
      applyFollowInvites(remote_pairs, fc, world_, st.follower_host,
                         fc.log ? &new_follows : nullptr, follower_excl);
#endif
  }

  // Does any follower on any rank have a host on another rank? Only then does
  // a per-slot broadcast of host locations have anything to carry.
  bool cross_rank = false;
#ifdef USE_MPI
  if (exchange) {
    int remote = 0;
    for (const auto& [follower, host] : st.follower_host)
      if (!world_.person_index.count(host)) {
        remote = 1;
        break;
      }
    MPI_Allreduce(MPI_IN_PLACE, &remote, 1, MPI_INT, MPI_MAX, MPI_COMM_WORLD);
    cross_rank = remote != 0;
  }
#endif

  // Log each newly-established follow on the follower's rank (single log; event
  // shards merge at run end). These go to /events/follows, not the encounter
  // dataset: a follow is a binding, not a negotiated encounter, and a host's
  // travel party is recovered by grouping on (rule_id, host).
  if (fc.log) {
    for (const auto& [follower, host] : new_follows)
      event_logger_.logFollow(host, follower, current_simulation_time_, rule_id,
                              time_slot_index);
  }

  // 2. Which hosts are placed somewhere this slot, and where? Local hosts come
  //    from locations_; remote (network) hosts from a broadcast. A hop-span
  //    host counts while its trip runs; a standing host counts while it is
  //    alive. For a stochastic binding a host that has dropped out is removed
  //    here so it stops being broadcast and its followers get released below. A
  //    criteria binding is owned by the daily rebuild, so its set is left
  //    untouched: an off-hop or just-dead host is simply skipped this slot (its
  //    followers keep their own schedule) and the next rebuild revises the set.
  bool criteria = fc.usesCriteria();
  std::unordered_map<PersonId, HostSlot>& host_loc = slot.host_loc;
  std::unordered_set<PersonId>& active_now = slot.active_now;
  host_loc.clear();
  active_now.clear();
  for (auto it = st.active_hosts.begin(); it != st.active_hosts.end();) {
    auto hi = world_.person_index.find(*it);
    bool live =
        hi != world_.person_index.end() && !world_.people[hi->second].is_dead &&
        (span_standing || world_.people[hi->second].schedule_hop.isActive());
    if (!live) {
      if (criteria) {
        ++it;
        continue;
      }
      it = st.active_hosts.erase(it);
      continue;
    }
    active_now.insert(*it);
    const PersonLocation& hl = locations_[hi->second];
    if (hl.venue_id >= 0)
      host_loc[*it] = {hl.venue_id, hl.subset_index, hl.activity_index,
                       world_.getVenueTypeId(hl.venue_id)};
    ++it;
  }
#ifdef USE_MPI
  if (cross_rank)
    broadcastHostLocations(world_, locations_, host_loc, active_now);
#endif

  // 3. Release followers whose host has dropped out. Only stochastic bindings
  //    are consumed this way; a criteria binding persists until the daily
  //    rebuild, so nothing is erased here for it.
  if (!criteria) {
    for (auto f = st.follower_host.begin(); f != st.follower_host.end();) {
      if (!active_now.count(f->second))
        f = st.follower_host.erase(f);
      else
        ++f;
    }
  }

  // This rule's followers are now committed, so later rules skip them.
  for (const auto& [follower, host] : st.follower_host)
    committed_followers.insert(follower);
}

// Mirror each of a rule's followers onto the location of the end of its chain
// (its root host) for this slot. Every location was read before any follower
// moved, so the result does not depend on the order rules run in. The rule's
// own exceptions still decide whether this follower moves.
void Simulator::mirrorFollowRule(
    const FollowConfig& fc, const FollowRuntime& st,
    const std::unordered_map<PersonId, follow_detail::HostSlot>& host_loc,
    const std::unordered_map<PersonId, PersonId>& parent,
    std::vector<std::pair<PersonId, PersonId>>& cotravel) {
  for (const auto& [follower, direct_host] : st.follower_host) {
    const PersonId host = follow_detail::followRoot(parent, direct_host);
    auto fi = world_.person_index.find(follower);
    if (fi == world_.person_index.end() || world_.people[fi->second].is_dead)
      continue;
    auto hl = host_loc.find(host);
    if (hl == host_loc.end()) continue;  // host active but no venue this slot

    PersonLocation& floc = locations_[fi->second];
    // Off the wire, not a local lookup: a cross-rank host's venue is outside
    // this rank's halo and would type as unresolvable here.
    const uint8_t host_venue_type = hl->second.venue_type;
    if (follow_detail::mirrorSuppressed(fc, hl->second.activity,
                                        host_venue_type, floc.activity_index))
      continue;
    // The follower's own policy wins. If a policy would move them (sick and
    // sent home, say), decline the mirror and leave them on their own
    // schedule — ActivityManager has already placed them, and declining to
    // mirror moves nobody anywhere. The question is asked about the host's
    // venue type, since that is where the mirror is about to put them; a
    // venue-gated policy asked about their own venue would miss. Only the
    // named leg is gated — a partial-presence host's other legs are handled by
    // the venue exceptions below.
    if (follow_detail::policySuppressesMirror(
            policy_manager_.get(), world_.people[fi->second],
            floc.activity_index, host_venue_type, hl->second.venue,
            current_simulation_time_))
      continue;

    // A rider cannot be dropped off mid-journey; see strandsRider.
    if (runtime_group_allocator_ &&
        follow_detail::strandsRider(*runtime_group_allocator_, floc.venue_id,
                                    hl->second.venue))
      continue;

    // Travelling with the host means riding the host's whole journey, not the
    // single leg their location happens to name. A journey is all or nothing:
    // if any leg of it is a venue type this rule excepts, the follower stays on
    // its own schedule, because a child cannot be dropped at a bus stop and
    // rejoin two legs later.
    if (runtime_group_allocator_ &&
        runtime_group_allocator_->isPartialPresenceVenue(hl->second.venue)) {
      const auto& legs = runtime_group_allocator_->legsOf(host);
      bool excepted = false;
      for (VenueId leg : legs) {
        // The host's line may belong to another rank, whose venue types this
        // rank does not hold, so take the type the rider broadcast carried.
        if (follow_detail::venueExcepted(
                fc, runtime_group_allocator_->venueTypeOf(leg))) {
          excepted = true;
          break;
        }
      }
      if (excepted) continue;
      cotravel.emplace_back(follower, host);
    }

    // Copy the host's (venue, subset). The host resolved the subset against
    // this venue, so it is valid there and identical at any rank count.
    floc.venue_id = hl->second.venue;
    floc.encounter_type_id = fc.encounter_type_id;
    floc.subset_index = hl->second.subset;
    if (response_runner_ && response_runner_->windowActive())
      follow_placed_.push_back({follower, host});
  }
}

void Simulator::recordEncounterAttendance() {
  if (!response_runner_ || !response_runner_->windowActive()) return;
  bool exchange = false;
#ifdef USE_MPI
  exchange = domain_mgr_ != nullptr && domain_mgr_->getNumRanks() > 1;
#endif
  // Every rank takes the same branches, since both inputs are the same on all
  exchange = exchange && !config_.follows.rules.empty();

  // Followers live on their own rank, and so does the encounter they join, or
  // not: share the placements, then the records that gained a follower.
  std::vector<FollowerPlacement> placed = follow_placed_;
#ifdef USE_MPI
  if (exchange) {
    std::vector<int32_t> flat;
    for (const auto& p : follow_placed_)
      flat.insert(flat.end(), {p.follower, p.root});
    placed.clear();
    const std::vector<int32_t> all = mpi_utils::allgathervInt32(flat);
    for (size_t i = 0; i + 2 <= all.size(); i += 2)
      placed.push_back({all[i], all[i + 1]});
  }
#endif
  const int32_t day = current_day_num_;
  std::vector<EncounterRecord> records =
      attendanceRecords(day, slot_injected_, placed);
#ifdef USE_MPI
  if (exchange) {
    // ponytail: every rank gets every record that gained a follower, routing by
    // rank is the upgrade if this volume ever matters
    std::vector<int32_t> flat;
    for (const auto& r : records) {
      if (r.followers == 0) continue;
      flat.insert(flat.end(), {r.day, r.slot, r.type,
                               static_cast<int32_t>(r.attendees.size())});
      flat.insert(flat.end(), r.attendees.begin(), r.attendees.end());
    }
    const std::vector<int32_t> all = mpi_utils::allgathervInt32(flat);
    for (size_t i = 0; i < all.size();) {
      EncounterRecord r;
      r.day = all[i];
      r.slot = static_cast<uint8_t>(all[i + 1]);
      r.type = static_cast<uint8_t>(all[i + 2]);
      const size_t n = static_cast<size_t>(all[i + 3]);
      r.attendees.assign(all.begin() + i + 4, all.begin() + i + 4 + n);
      r.followers = 1;
      records.push_back(std::move(r));
      i += 4 + n;
    }
    sortUniqueRecords(records);
  }
#endif
  for (auto& r : records) response_runner_->window().add(std::move(r), world_);
  slot_injected_.clear();
  follow_placed_.clear();
}

}  // namespace june
