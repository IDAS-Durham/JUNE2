#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "core/selection_criterion.h"
#include "core/types.h"

namespace june {

// A follower is placed wherever a host ends up, every slot they are bound. The
// subsystem has three independent settings: which pool a host's followers come
// from, how the binding forms (establishment), and how long it lasts (span).

// Where a host's followers come from: the co-members of its venues of the named
// types, or its partners in a network. Exactly one of the two is set. A person
// can be assigned to several venues of a type (a child with two homes), and
// venue_choice says which of them feed the pool.
struct FollowPool {
  std::vector<std::string> venue_types;
  std::string network;
  // All: the co-members of every such venue together, with no per-venue quota.
  // LowestId: only the venue with the lowest id. Random: one venue, drawn once
  // and then held (for the run on a standing rule, for the trip on a hop rule).
  enum class VenueChoice { All, LowestId, Random };
  std::optional<VenueChoice> venue_choice;  // unset means All
};

struct FollowConfig {
  bool enabled = false;

  // A short label for this rule, unique within the follows list. It defaults to
  // the rule's position and names its checkpoint shard, so it must be a valid
  // HDF5 group token (non-empty, no '/').
  std::string name;

  // Pool: who a host can draw followers from. See FollowPool.
  FollowPool pool;

  // Establishment: how a follower binds to a host. Stochastic rolls a per-host
  // probability, keyed so the outcome is the same at any rank count. Criteria
  // uses the two predicates below instead, with no randomness, so the binding
  // can be recomputed from scratch and never needs to be saved in a checkpoint.
  enum class Establishment { Stochastic, Criteria };
  Establishment establishment = Establishment::Stochastic;
  double probability = 1.0;  // stochastic only: per-host chance to enrol

  // Optional limit on followers per host, for any establishment. A host with
  // more eligible followers than this keeps the ones with the lowest hash of
  // (seed, host, person); the rest stay unbound under this rule. Unset means
  // everyone eligible follows.
  std::optional<int> max_followers;

  // Who becomes a follower, and who may host them, under either establishment
  // mode. Each list is
  // a conjunction, so every criterion must hold and an empty list matches
  // everyone. These are the same person criteria policies and seeds take, which
  // is why the engine knows nothing about age here: whether a follower is a
  // toddler, a nurse or anyone at all is a sentence the scenario writes.
  std::vector<SelectionCriterion> follower;
  std::vector<SelectionCriterion> host;

  // Span: how long a binding survives. Hop lasts one of the host's trips and
  // ends when the host returns. Standing is re-checked each day and lasts until
  // the follower or host stops qualifying (a death, say).
  enum class Span { Hop, Standing };
  Span span = Span::Hop;

  // Three ways to stop mirroring for a slot, combined with OR, each meaning
  // "the follower keeps its own schedule this slot".
  //
  // Two of them ask where the HOST is going. activity_exceptions lists host
  // activities: an infant does not trail a parent to work (primary_activity) or
  // onto a ward when the parent is a patient (medical_facility), while a parent
  // sent home sick (residence) is still followed. venue_exceptions lists host
  // venue types, the cut activity cannot make since one activity reaches many
  // venues: leisure reaches a cinema, a gym and a grocery, so "follow to the
  // cinema but not the gym" can only be said as a venue type.
  //
  // The third asks what the FOLLOWER would otherwise be doing.
  // follower_activity_exceptions lists the follower's own activities, and it is
  // how a follower with somewhere of its own to be keeps that appointment: a
  // school-age child follows a parent around, but when the child's own day says
  // school, school wins, whether the parent is at work, at home or out. Without
  // it the host's location always overwrites the follower's, so a child bound
  // to a parent who has no primary activity would overwrite the child's
  // location and prevent the child from reaching school.
  std::vector<std::string> activity_exceptions;
  std::vector<std::string> venue_exceptions;
  std::vector<std::string> follower_activity_exceptions;

  std::string encounter_type;  // tag stamped on a follower's mirrored location
  bool log = false;            // log each follow when it forms (can be many)

  // Filled in by FollowRulesConfig::resolve against the world:
  std::vector<int> pool_venue_type_ids;
  int network_idx = -1;
  uint8_t encounter_type_id = kDefaultEncounterTypeId;
  std::vector<int16_t> activity_exception_ids;
  std::vector<uint8_t> venue_exception_type_ids;
  std::vector<int16_t> follower_activity_exception_ids;

  bool usesNetwork() const { return !pool.network.empty(); }
  bool usesCriteria() const { return establishment == Establishment::Criteria; }
};

// The follow rules, resolved in list order. They live in the
// coordinated_encounters file but stand apart from the encounters there: they
// work whether or not coordinated encounters are enabled.
struct FollowRulesConfig {
  std::vector<FollowConfig> rules;

  // Resolve every enabled rule against the world. Config::resolve calls this
  // after CoordinatedEncounterConfig::resolve, which adds the encounter names
  // to world.encounter_type_names that a rule's encounter_type may name.
  void resolve(WorldState& world);
};

}  // namespace june
