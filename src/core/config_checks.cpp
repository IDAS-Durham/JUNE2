#include "utils/config_checks.h"

#include <algorithm>
#include <stdexcept>
#include <string>

#include "core/config.h"
#include "core/world_state.h"

namespace june {

namespace {

// An encounter with rate_source: participation reads its host's
// participation rate for the trigger activity. A day type whose slots offer
// the trigger (allowed or coordinated-only) but which has no participation
// row for it would silently read 0, so fail loud. An explicit 0.0 is fine.
// Temporary schedules have no day types and are skipped, as are encounters
// that are switched off (feature-wide or individually).
void checkParticipationRowsForRateSources(
    const ScheduleConfig& schedule,
    const CoordinatedEncounterConfig& coordinated_encounters) {
  if (!coordinated_encounters.enabled) return;
  for (const auto& enc : coordinated_encounters.encounters) {
    if (!enc.enabled || !enc.rate_from_participation) continue;
    const std::string& trigger = enc.trigger_slots.front();
    auto lists = [&](const std::vector<std::string>& names) {
      return std::find(names.begin(), names.end(), trigger) != names.end();
    };
    auto offers = [&](const TimeSlot& slot) {
      return lists(slot.allowed_activities) ||
             lists(slot.coordinated_only_activities);
    };
    for (const auto& sched_type : schedule.schedule_types) {
      if (sched_type.is_temporary) continue;
      for (const auto& [day_type, slots] : sched_type.slots_by_day_type) {
        if (std::none_of(slots.begin(), slots.end(), offers)) continue;
        auto row = sched_type.participation_by_day_type.find(day_type);
        if (row == sched_type.participation_by_day_type.end() ||
            row->second.count(trigger) == 0) {
          throw std::runtime_error(
              "coordinated encounter '" + enc.name +
              "' uses rate_source: participation, but schedule '" +
              sched_type.name + "' offers '" + trigger + "' on day type '" +
              day_type + "' with no participation rate for it. Add '" +
              trigger +
              "' to that day type's participation (0.0 is "
              "allowed).");
        }
      }
    }
  }
}

// A hop_schedule that cannot be hopped onto would leave invitees at home after
// the visit, silently, so it stops the load. (A temporary schedule with no
// flat_slots is already rejected when schedules resolve.)
void checkHopSchedules(
    const ScheduleConfig& schedule,
    const CoordinatedEncounterConfig& coordinated_encounters) {
  if (!coordinated_encounters.enabled) return;
  for (const auto& enc : coordinated_encounters.encounters) {
    if (enc.hop_schedule.empty()) continue;
    const std::string where = "coordinated_encounters.yaml: encounter '" +
                              enc.name + "' hop_schedule '" + enc.hop_schedule +
                              "'";
    auto type = std::find_if(
        schedule.schedule_types.begin(), schedule.schedule_types.end(),
        [&](const ScheduleType& t) { return t.name == enc.hop_schedule; });
    if (type == schedule.schedule_types.end())
      throw std::runtime_error(where + " is not a schedule type");
    if (!type->is_temporary)
      throw std::runtime_error(where + " is not a temporary schedule");
  }
}

}  // namespace

void checkConfigConsistency(const Config& config, const WorldState& world) {
  // Activity bitmasks (e.g. allowed_activity_mask) are ActivityMask
  // (__uint128_t), so at most 128 distinct activity names are supported.
  // Abort early rather than silently dropping high-index activities.
  constexpr size_t kActivityMaskWidth = 128;
  if (world.activity_names.size() > kActivityMaskWidth) {
    throw std::runtime_error(
        "Configuration error: " + std::to_string(world.activity_names.size()) +
        " activity types registered, but bitmask width is only " +
        std::to_string(kActivityMaskWidth) +
        ". Reduce the number of activity types or widen the mask type.");
  }
  // Venue types share the 128 limit. Features with a narrower mask (e.g. the
  // 64-bit enabled_venue_type_mask for partial presence) are checked separately
  // where that mask is resolved.
  constexpr size_t kVenueTypeMaskWidth = 128;
  if (world.venue_type_names.size() > kVenueTypeMaskWidth) {
    throw std::runtime_error(
        "Configuration error: " +
        std::to_string(world.venue_type_names.size()) +
        " venue types registered, but bitmask width is only " +
        std::to_string(kVenueTypeMaskWidth) +
        ". Reduce the number of venue types or widen the mask type.");
  }

  // --- DESIGN-01: default_schedule_type must name a defined schedule type ---
  // If the name does not match any loaded schedule type, the simulator falls
  // back silently to schedule_types[0], which may be a different type entirely.
  const auto& sched = config.schedule;
  if (!sched.schedule_types.empty()) {
    bool found = false;
    for (const auto& st : sched.schedule_types) {
      if (st.name == sched.default_schedule_type) {
        found = true;
        break;
      }
    }
    if (!found) {
      std::string valid;
      for (const auto& st : sched.schedule_types) {
        if (!valid.empty()) valid += ", ";
        valid += "\"" + st.name + "\"";
      }
      throw std::runtime_error(
          "Configuration error: default_schedule_type \"" +
          sched.default_schedule_type +
          "\" does not match any defined schedule type. Valid names: " + valid +
          ".");
    }
  }

  // All non-temporary schedule types must share the reference schedule's
  // slot boundaries and count.
  // The simulator uses schedule_types[0] as the reference for time-slot
  // boundaries. If other schedule types define different slot counts or
  // boundaries, persons assigned to them will be processed with incorrect
  // slot durations.
  if (sched.schedule_types.size() > 1) {
    const auto& ref = sched.schedule_types[0];
    for (size_t i = 1; i < sched.schedule_types.size(); ++i) {
      const auto& st = sched.schedule_types[i];
      // Temporary schedules use flat_slots and have no day-type structure to
      // compare
      if (st.is_temporary) continue;
      const std::string prefix =
          "Configuration error: schedule type \"" + st.name + "\"";

      for (const auto& [dt_name, ref_slots] : ref.slots_by_day_type) {
        auto it = st.slots_by_day_type.find(dt_name);
        if (it == st.slots_by_day_type.end()) {
          throw std::runtime_error(
              prefix + " is missing day type \"" + dt_name +
              "\" which is present in \"" + ref.name +
              "\". All schedule types must share the same slot structure.");
        }
        const auto& st_slots = it->second;
        if (st_slots.size() != ref_slots.size()) {
          throw std::runtime_error(
              prefix + " has " + std::to_string(st_slots.size()) +
              " slot(s) for day type \"" + dt_name + "\" but \"" + ref.name +
              "\" (the reference) has " + std::to_string(ref_slots.size()) +
              ". All schedule types must share the same slot structure.");
        }
        for (size_t s = 0; s < ref_slots.size(); ++s) {
          if (st_slots[s].start != ref_slots[s].start ||
              st_slots[s].end != ref_slots[s].end) {
            throw std::runtime_error(
                prefix + " day type \"" + dt_name + "\" slot " +
                std::to_string(s) + " (start=" + st_slots[s].start +
                ", end=" + st_slots[s].end +
                ") does not match the reference slot from \"" + ref.name +
                "\" (start=" + ref_slots[s].start +
                ", end=" + ref_slots[s].end +
                "). All schedule types must share the same time boundaries.");
          }
        }
      }
    }
  }

  checkParticipationRowsForRateSources(config.schedule,
                                       config.coordinated_encounters);
  checkHopSchedules(config.schedule, config.coordinated_encounters);
}

}  // namespace june
