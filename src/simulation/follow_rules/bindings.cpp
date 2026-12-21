// Follow binding helpers: who follows whom, and the per-slot exception checks.
// Declared in simulation/follow_rules/bindings.h; driven by the Simulator::
// follow methods in simulator_follows.cpp.
#include "simulation/follow_rules/bindings.h"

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

#include "utils/deterministic_rng.h"
#ifdef USE_MPI
#include "parallel/mpi_utils.h"
#endif

namespace june {

// The binding helpers live in a named namespace (rather than the anonymous one)
// so the follow unit tests can drive them directly on a synthetic world. They
// are otherwise internal to the simulator's follow code.
namespace follow_detail {

template <typename T>
void sortUnique(std::vector<T>& v) {
  std::sort(v.begin(), v.end());
  v.erase(std::unique(v.begin(), v.end()), v.end());
}

// The venues that feed this person's pool: the ones of the rule's types the
// person is assigned to, narrowed by venue_choice. Sorted by id with no
// duplicates, so the result does not depend on how the world file orders a
// person's activities. A random choice is one draw per (seed, rule, person,
// key_day): the caller passes day 0 for a standing rule so the venue is held
// for the run, and the trip's start day for a hop rule so it is held for the
// trip.
std::vector<VenueId> poolVenues(const WorldState& world, const FollowConfig& fc,
                                uint64_t seed, const Person& person,
                                int key_day) {
  std::vector<VenueId> venues;
  for (const auto& meta : world.getActivityMetas(person)) {
    for (const auto& vs : world.getActivityVenues(meta)) {
      const uint8_t type = world.getVenueTypeId(vs.first);
      if (std::find(fc.pool_venue_type_ids.begin(),
                    fc.pool_venue_type_ids.end(),
                    type) != fc.pool_venue_type_ids.end())
        venues.push_back(vs.first);
    }
  }
  sortUnique(venues);
  switch (fc.pool.venue_choice.value_or(FollowPool::VenueChoice::All)) {
    case FollowPool::VenueChoice::All:
      break;
    case FollowPool::VenueChoice::LowestId:
      if (venues.size() > 1) venues.resize(1);
      break;
    case FollowPool::VenueChoice::Random:
      if (venues.size() > 1) {
        SplitMix64 rng(mix_seed(seed, hash_name(fc.name),
                                static_cast<uint64_t>(person.id),
                                static_cast<uint64_t>(key_day)));
        venues = {venues[bounded(rng, venues.size())]};
      }
      break;
  }
  return venues;
}

// Lowest hash first, ties by id, so the people a cap keeps are fixed by the
// seed and the host alone, however the world is partitioned.
void keepLowestHashes(const FollowConfig& fc, uint64_t seed, PersonId host,
                      std::vector<PersonId>& followers) {
  if (!fc.max_followers ||
      followers.size() <= static_cast<size_t>(*fc.max_followers))
    return;
  const uint64_t tag = hash_name("follow_cap:" + fc.name);
  auto key = [&](PersonId m) {
    return std::make_pair(mix_seed(seed, tag, static_cast<uint64_t>(host),
                                   static_cast<uint64_t>(m)),
                          m);
  };
  std::sort(followers.begin(), followers.end(),
            [&](PersonId x, PersonId y) { return key(x) < key(y); });
  followers.resize(static_cast<size_t>(*fc.max_followers));
}

// Does an exception keep this follower on its own schedule for the slot?
//
// Two of the three ask where the host is going. An excepted host activity peels
// an infant off to its own nursery while the parent is at work, and drops a
// host who is a patient being treated (medical_facility) while still following
// one merely sent home sick (residence). An excepted host venue type makes the
// cut activity cannot: leisure reaches a cinema, a gym and a grocery alike.
//
// The third asks what the follower would otherwise be doing, and it is the only
// one that can outrank a host who is somewhere perfectly followable. A
// school-age child trails a parent all day, but when the child's own schedule
// says school, school wins, whether the parent is at work, at home, or out. The
// host-side exceptions cannot express that: a parent with no primary activity
// is never at an excepted activity, so without this the parent's venue would
// overwrite the child's school every time.
bool venueExcepted(const FollowConfig& fc, uint8_t venue_type) {
  return std::find(fc.venue_exception_type_ids.begin(),
                   fc.venue_exception_type_ids.end(),
                   venue_type) != fc.venue_exception_type_ids.end();
}

bool mirrorSuppressed(const FollowConfig& fc, int16_t host_activity,
                      uint8_t host_venue_type, int16_t follower_activity) {
  // Every rank types every Venue, and the host is known to have one, so an
  // unresolvable type here can only be an id naming no Venue at all — a defect
  // under every configuration, gated rule or not. Keep this check independent
  // of venue_exceptions. Otherwise an invalid venue type could reach the
  // mirroring code without a valid venue-based policy decision.
  if (host_venue_type == kUnknownVenueTypeId)
    throw std::runtime_error(
        "follow: host venue type is unresolvable at the mirror gate");
  auto listed = [](const auto& ids, auto value) {
    return std::find(ids.begin(), ids.end(), value) != ids.end();
  };
  if (listed(fc.activity_exception_ids, host_activity)) return true;
  if (venueExcepted(fc, host_venue_type)) return true;
  // -1 means the follower has nowhere of its own to be this slot, so there is
  // nothing for an exception to protect and it follows.
  if (follower_activity >= 0 &&
      listed(fc.follower_activity_exception_ids, follower_activity))
    return true;
  return false;
}

bool strandsRider(const RuntimeGroupAllocator& allocator,
                  VenueId follower_venue, VenueId host_venue) {
  return allocator.isPartialPresenceVenue(follower_venue) &&
         !allocator.isPartialPresenceVenue(host_venue);
}

bool policySuppressesMirror(PolicyManager* policy_manager,
                            const Person& follower,
                            int16_t follower_activity_index,
                            uint8_t host_venue_type, VenueId host_venue,
                            double current_time) {
  if (!policy_manager) return false;
  // known(), not fromVenue(): the host's type travelled with its venue, so no
  // local lookup is needed and none would succeed for a cross-rank host. A host
  // only enters host_loc with a venue, so the type is never absent here. The
  // venue goes along too, so a venue a trigger has closed is closed to a
  // follower mirroring into it.
  return policy_manager->suppressesParticipation(
      follower, follower_activity_index,
      SlotVenueType::known(host_venue_type, host_venue), current_time);
}

// Gather a packed int record list from every rank, or return the local list
// when the world is not split across ranks. The order of the result depends on
// the rank count, so every caller groups and sorts what it gets back.
std::vector<int32_t> gatherAllRanks(const std::vector<int32_t>& local,
                                    bool exchange) {
#ifdef USE_MPI
  if (exchange) return mpi_utils::allgathervInt32(local);
#endif
  (void)exchange;
  return local;
}

// Gather (key, value) pairs from every rank and group them by key, each group
// sorted with no repeats, so the result does not depend on the rank count.
std::map<int32_t, std::vector<int32_t>> gatherGrouped(
    const std::vector<int32_t>& local_pairs, bool exchange) {
  std::map<int32_t, std::vector<int32_t>> grouped;
  const std::vector<int32_t> all = gatherAllRanks(local_pairs, exchange);
  for (size_t i = 0; i + 2 <= all.size(); i += 2)
    grouped[all[i]].push_back(all[i + 1]);
  for (auto& [key, values] : grouped) sortUnique(values);
  return grouped;
}

PersonId maxPersonIdAcrossRanks(const WorldState& world, bool exchange) {
  PersonId max_id = -1;
  for (const Person& p : world.people) max_id = std::max(max_id, p.id);
#ifdef USE_MPI
  if (exchange)
    MPI_Allreduce(MPI_IN_PLACE, &max_id, 1, MPI_INT32_T, MPI_MAX,
                  MPI_COMM_WORLD);
#endif
  (void)exchange;
  return max_id;
}

void orAcrossRanks(std::vector<uint8_t>& bits, bool exchange) {
#ifdef USE_MPI
  if (exchange)
    MPI_Allreduce(MPI_IN_PLACE, bits.data(), static_cast<int>(bits.size()),
                  MPI_UINT8_T, MPI_BOR, MPI_COMM_WORLD);
#endif
  (void)bits;
  (void)exchange;
}

std::unordered_map<PersonId, PersonId> flattenFollowEdges(
    std::vector<FollowEdge> edges, std::vector<FollowEdge>& refused) {
  std::sort(edges.begin(), edges.end(),
            [](const FollowEdge& a, const FollowEdge& b) {
              return std::tie(a.rule, a.host, a.follower) <
                     std::tie(b.rule, b.host, b.follower);
            });
  std::unordered_map<PersonId, PersonId> parent;
  for (const FollowEdge& e : edges) {
    if (followRoot(parent, e.host) == e.follower) {
      refused.push_back(e);
      continue;
    }
    parent[e.follower] = e.host;
  }
  return parent;
}

// Who may follow and who may host under one rule, for every person in the world
// on every rank. A rank sees the full record only of the people it owns, so
// each rank fills in its own people and one bitwise-or reduction gives everyone
// the whole table. Eligibility, being alive, being free to follow (not away on
// a trip of one's own, for a hop rule) and being barred by an earlier rule are
// all folded in, so what the table says is the same at any rank count.
FollowPeople buildFollowPeople(
    WorldState& world, const FollowConfig& fc, bool free_followers_only,
    const std::unordered_set<PersonId>& follower_excl, bool exchange) {
  const PersonId max_id = maxPersonIdAcrossRanks(world, exchange);
  FollowPeople out;
  out.bits.assign(static_cast<size_t>(max_id + 1), 0);
  for (const Person& p : world.people) {
    if (p.is_dead) continue;
    uint8_t b = 0;
    if (!follower_excl.count(p.id) &&
        (!free_followers_only || !p.schedule_hop.isActive()) &&
        filtering::matchesCriteria(p, &world, fc.follower))
      b |= FollowPeople::kCanFollow;
    if (filtering::matchesCriteria(p, &world, fc.host))
      b |= FollowPeople::kCanHost;
    out.bits[static_cast<size_t>(p.id)] = b;
  }
  orAcrossRanks(out.bits, exchange);
  return out;
}

// Rebuild the criteria bindings from scratch. Every eligible local person
// becomes a follower of the lowest-id eligible host in its pool. There is no
// randomness in the choice of host, so the result is the same at any rank count
// and can be thrown away and recomputed each day rather than saved.
//
// For a venue pool, the rank that owns a venue has its full member list, so it
// finds the venue's lowest two eligible hosts, once per venue that is in some
// follower's pool, from the shared table. The second is there because a person
// who is both a follower and host-eligible must not pick themselves. Answers
// another rank asked for are shared, and a follower in several pool venues
// takes the lowest across them. The cost grows with the number of people and
// not with the square of a venue's size. For a
// network pool the follower's rank lists its partners itself, and the table
// says which of them may host, wherever they live. A host on another rank is
// collected into remote_hosts for the caller to route to its owning rank.
// A host with more followers than max_followers keeps the lowest hashes; the
// rest stay unbound under this rule. The cap looks at every follower of a host,
// so the picks are shared before it is applied.
void rebuildCriteriaBindings(
    WorldState& world, const FollowConfig& fc, uint64_t seed,
    const FollowPeople& people,
    std::unordered_map<PersonId, PersonId>& follower_host,
    std::unordered_set<PersonId>& active_hosts,
    std::vector<std::pair<PersonId, PersonId>>* remote_hosts,
    std::unordered_map<PersonId, PersonId>* new_follows, bool exchange) {
  follower_host.clear();
  active_hosts.clear();
  const bool net = fc.usesNetwork();

  struct VenueHosts {
    PersonId lowest = -1, second = -1;
  };
  std::unordered_map<VenueId, VenueHosts> venue_hosts;
  // The pool venues of this rank's followers, in the order the followers are
  // visited below. Only these venues need their hosts found.
  std::vector<std::vector<VenueId>> pools;
  if (!net) {
    std::unordered_set<VenueId> wanted;
    std::vector<int32_t> elsewhere;  // wanted venues another rank owns
    for (const Person& f : world.people) {
      if (!people.canFollow(f.id)) continue;
      pools.push_back(poolVenues(world, fc, seed, f, 0));
      for (VenueId v : pools.back())
        if (wanted.insert(v).second && !world.getVenue(v))
          elsewhere.push_back(v);
    }
    const std::vector<int32_t> asked_all = gatherAllRanks(elsewhere, exchange);
    const std::unordered_set<VenueId> asked(asked_all.begin(), asked_all.end());

    std::vector<int32_t> answers;
    for (const Venue& v : world.venues) {
      if (std::find(fc.pool_venue_type_ids.begin(),
                    fc.pool_venue_type_ids.end(),
                    v.type_id) == fc.pool_venue_type_ids.end())
        continue;
      const bool local = wanted.count(v.id) != 0;
      const bool remote = asked.count(v.id) != 0;
      if (!local && !remote) continue;
      VenueHosts vh;
      for (const auto& sub : world.getSubsets(v)) {
        for (PersonId m : world.getSubsetMembers(sub)) {
          if (!people.canHost(m)) continue;
          if (vh.lowest < 0 || m < vh.lowest) {
            vh.second = vh.lowest;
            vh.lowest = m;
          } else if (vh.second < 0 || m < vh.second) {
            vh.second = m;
          }
        }
      }
      if (local) venue_hosts[v.id] = vh;
      if (remote) answers.insert(answers.end(), {v.id, vh.lowest, vh.second});
    }
    const std::vector<int32_t> all = gatherAllRanks(answers, exchange);
    for (size_t i = 0; i + 3 <= all.size(); i += 3)
      venue_hosts[all[i]] = {all[i + 1], all[i + 2]};
  }

  std::vector<std::pair<PersonId, PersonId>> picks;  // (follower, host)
  size_t next_pool = 0;
  for (const Person& f : world.people) {
    if (!people.canFollow(f.id)) continue;
    PersonId host = -1;
    if (net) {
      for (PersonId m : world.getNetworkPartners(f, fc.network_idx)) {
        if (m == f.id || (host >= 0 && m >= host)) continue;
        if (people.canHost(m)) host = m;
      }
    } else {
      for (VenueId v : pools[next_pool++]) {
        auto it = venue_hosts.find(v);
        if (it == venue_hosts.end())
          throw std::runtime_error("follow rule '" + fc.name +
                                   "': pool venue " + std::to_string(v) +
                                   " has no owning rank to list its members");
        const VenueHosts& vh = it->second;
        PersonId cand = vh.lowest != f.id ? vh.lowest : vh.second;
        if (cand >= 0 && (host < 0 || cand < host)) host = cand;
      }
    }
    if (host >= 0) picks.push_back({f.id, host});
  }

  if (fc.max_followers) {
    std::vector<int32_t> flat;
    for (const auto& [f, h] : picks) flat.insert(flat.end(), {h, f});
    std::unordered_set<PersonId> kept;
    for (auto& [h, followers] : gatherGrouped(flat, exchange)) {
      keepLowestHashes(fc, seed, h, followers);
      kept.insert(followers.begin(), followers.end());
    }
    picks.erase(
        std::remove_if(picks.begin(), picks.end(),
                       [&](const auto& p) { return !kept.count(p.first); }),
        picks.end());
  }

  for (const auto& [f, host] : picks) {
    follower_host[f] = host;
    if (new_follows) (*new_follows)[f] = host;
    // Activate the host so its location is available for mirroring. A local
    // host is added here; a remote one is routed to its owning rank.
    if (world.person_index.count(host))
      active_hosts.insert(host);
    else if (remote_hosts)
      remote_hosts->push_back({f, host});
  }
}

// A host passes its once-per-trip probability roll. Deterministic per
// (seed, host, hop-start day) so the same host commits the same way at any rank
// count and stays committed for every day of a multi-day trip.
bool hostRollsFollow(const FollowConfig& fc, uint64_t seed, PersonId host,
                     int hop_start_day) {
  if (fc.probability >= 1.0) return true;
  SplitMix64 rng(mix_seed(seed, static_cast<uint64_t>(host),
                          static_cast<uint64_t>(hop_start_day)));
  return uniform01(rng) < fc.probability;
}

// A host rolls once to gather followers from its pool. For a hop span the host
// must be on a trip and the roll is keyed on the trip's start day, so a trip
// resumed from a checkpoint mid-way re-rolls the same way. For a standing span
// there is no trip: any alive host rolls once, keyed on (seed, host) with a
// fixed day of 0, so re-considering it each slot is idempotent and the bond
// simply persists once formed. A host already tried, someone already following,
// or a host who does not meet host_eligibility, never rolls. A candidate is
// enrolled only if the table says it may follow: eligible, alive, not away on a
// trip of its own, and not barred by an earlier rule.
//
// A network pool is listed by the host's rank, which also decides the capped
// set, since the table covers partners on any rank; each chosen partner on
// another rank is collected into remote_invites for the caller to route. A
// venue pool is listed by the rank that owns the venue: each host that passes
// its roll sends its pool venues out, the owners list the eligible members, and
// every rank then groups the candidates by host, applies the cap and binds the
// followers it owns. Nothing in that depends on the rank count.
// A person picked by several hosts follows the smallest host id, so the outcome
// does not depend on the order hosts are visited.
void enrolFollowHosts(
    WorldState& world, const FollowConfig& fc, const ScheduleConfig& sched,
    uint64_t seed, bool standing, const FollowPeople& people,
    std::unordered_set<PersonId>& active_hosts,
    std::unordered_map<PersonId, PersonId>& follower_host, int current_day,
    std::vector<std::pair<PersonId, PersonId>>* remote_invites,
    std::unordered_map<PersonId, PersonId>* new_follows, bool exchange) {
  const bool net = fc.usesNetwork();

  // Bind a local follower to a host, keeping the smaller host id when it is
  // already bound. Returns false when the follower is not on this rank.
  auto bindLocal = [&](PersonId host_id, PersonId m) {
    if (!world.person_index.count(m)) return false;
    auto existing = follower_host.find(m);
    if (existing != follower_host.end() && existing->second <= host_id)
      return true;
    follower_host[m] = host_id;
    if (new_follows) (*new_follows)[m] = host_id;
    return true;
  };
  std::vector<int32_t> requests;  // venue pools: host, venue count, venues
  for (Person& host : world.people) {
    if (host.is_dead) continue;
    if (!standing && !host.schedule_hop.isActive()) continue;
    if (active_hosts.count(host.id)) continue;
    if (!people.canHost(host.id)) continue;
    active_hosts.insert(host.id);

    int roll_day = 0;
    if (!standing) {
      // At least one slot, so an unknown or empty schedule still counts as
      // started today.
      const int trip_length =
          std::max(1, sched.tripLength(host.schedule_hop.hopped_schedule_id));
      roll_day = ScheduleHop::hopStartDay(current_day,
                                          static_cast<int16_t>(trip_length),
                                          host.schedule_hop.temp_slot_progress);
    }
    if (!hostRollsFollow(fc, seed, host.id, roll_day)) continue;

    if (!net) {
      std::vector<VenueId> venues = poolVenues(world, fc, seed, host, roll_day);
      if (venues.empty()) continue;
      requests.push_back(host.id);
      requests.push_back(static_cast<int32_t>(venues.size()));
      requests.insert(requests.end(), venues.begin(), venues.end());
      continue;
    }

    std::vector<PersonId> picked;
    for (PersonId m : world.getNetworkPartners(host, fc.network_idx)) {
      if (m == host.id || !people.canFollow(m)) continue;
      picked.push_back(m);
    }
    sortUnique(picked);
    keepLowestHashes(fc, seed, host.id, picked);
    for (PersonId m : picked) {
      if (bindLocal(host.id, m)) continue;
      if (!remote_invites)
        throw std::runtime_error("follow rule '" + fc.name + "': partner " +
                                 std::to_string(m) +
                                 " lives on another rank and no route to it "
                                 "was given");
      remote_invites->push_back({m, host.id});
    }
  }

  if (!net) {
    const std::vector<int32_t> all_requests =
        gatherAllRanks(requests, exchange);
    std::vector<int32_t> candidates;  // host, member
    for (size_t i = 0; i + 2 <= all_requests.size();) {
      const PersonId host_id = all_requests[i];
      const size_t n = static_cast<size_t>(all_requests[i + 1]);
      for (size_t k = 0; k < n; ++k) {
        const Venue* venue = world.getVenue(all_requests[i + 2 + k]);
        if (!venue) continue;  // another rank owns it and lists it
        for (const auto& sub : world.getSubsets(*venue)) {
          for (PersonId m : world.getSubsetMembers(sub)) {
            if (m == host_id || !people.canFollow(m)) continue;
            candidates.insert(candidates.end(), {host_id, m});
          }
        }
      }
      i += 2 + n;
    }
    for (auto& [host_id, pool] : gatherGrouped(candidates, exchange)) {
      keepLowestHashes(fc, seed, host_id, pool);
      for (PersonId m : pool) bindLocal(host_id, m);
    }
  }
}

}  // namespace follow_detail

}  // namespace june
