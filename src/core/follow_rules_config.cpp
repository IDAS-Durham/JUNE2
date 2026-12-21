#include "core/follow_rules_config.h"

#include <stdexcept>
#include <string>

#include "core/world_state.h"

namespace june {

void FollowRulesConfig::resolve(WorldState& world) {
  // Each rule in the list resolves independently against the world.
  for (FollowConfig& follow : rules) {
    if (!follow.enabled) continue;
    const std::string where = "follow rule '" + follow.name + "'";
    bool has_venue = !follow.pool.venue_types.empty();
    bool has_network = follow.usesNetwork();
    if (has_venue == has_network) {
      throw std::runtime_error(
          where +
          ": pool requires exactly one source: set either 'venue_types' "
          "(a non-empty list) or 'network', not both and not neither");
    }
    if (has_network && follow.pool.venue_choice) {
      throw std::runtime_error(where +
                               ": pool.venue_choice only applies to a pool of "
                               "'venue_types', not a 'network'");
    }
    if (has_venue) {
      for (const std::string& vt : follow.pool.venue_types) {
        int id = world.getVenueTypeIndex(vt);
        if (id < 0) {
          throw std::runtime_error(where + ": pool.venue_types '" + vt +
                                   "' is not a venue type in this world");
        }
        follow.pool_venue_type_ids.push_back(id);
      }
    } else {
      follow.network_idx = world.getNetworkTypeIndex(follow.pool.network);
      if (follow.network_idx < 0) {
        throw std::runtime_error(where + ": pool.network '" +
                                 follow.pool.network +
                                 "' is not a network in this world");
      }
    }
    if (!follow.encounter_type.empty()) {
      const int e = world.getEncounterTypeIndex(follow.encounter_type);
      if (e < 0 || e >= kDefaultEncounterTypeId)
        throw std::runtime_error(where + ": encounter_type '" +
                                 follow.encounter_type +
                                 "' is not an encounter type in this world");
      follow.encounter_type_id = static_cast<uint8_t>(e);
    }

    // Criteria establishment resolves both criteria lists against the world. An
    // empty list is fine and matches everyone, but a criterion the world cannot
    // answer is a config mistake, not a filter that nobody passes.
    auto resolveCriteria = [&](std::vector<SelectionCriterion>& criteria,
                               const char* which) {
      for (SelectionCriterion& c : criteria)
        c.resolveOrThrow(world, std::string("follow.") + which);
    };
    resolveCriteria(follow.follower, "eligibility");
    resolveCriteria(follow.host, "host_eligibility");

    if (follow.max_followers && *follow.max_followers < 1)
      throw std::runtime_error("follow rule '" + follow.name +
                               "': max_followers must be at least 1");

    // The three suppression lists name activities and venue types. Reject any
    // name the world does not know rather than silently ignoring it.
    for (const auto& a : follow.activity_exceptions) {
      int idx = world.getActivityIndex(a);
      if (idx < 0)
        throw std::runtime_error("follow.activity_exceptions: '" + a +
                                 "' is not an activity in this world");
      follow.activity_exception_ids.push_back(static_cast<int16_t>(idx));
    }
    for (const auto& a : follow.follower_activity_exceptions) {
      int idx = world.getActivityIndex(a);
      if (idx < 0)
        throw std::runtime_error("follow.follower_activity_exceptions: '" + a +
                                 "' is not an activity in this world");
      follow.follower_activity_exception_ids.push_back(
          static_cast<int16_t>(idx));
    }
    for (const auto& m : follow.venue_exceptions) {
      int idx = world.getVenueTypeIndex(m);
      if (idx < 0)
        throw std::runtime_error("follow.venue_exceptions: '" + m +
                                 "' is not a venue type in this world");
      follow.venue_exception_type_ids.push_back(static_cast<uint8_t>(idx));
    }

    // All eight pool x establishment x span combinations are implemented, so
    // there is nothing left to reject here. The one guard that remains is the
    // network host_eligibility case above.
  }
}

}  // namespace june
