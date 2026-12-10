#include "epidemiology/calendar_event.h"

#include <algorithm>
#include <random>
#include <stdexcept>
#include <string_view>
#include <unordered_set>

#include "activity/on_the_fly_venue_allocator.h"
#include "core/world_state.h"
#include "utils/deterministic_rng.h"
#include "utils/filtering.h"

namespace june {

namespace {

// Whether a person on `slot` can be given a venue: one of their own, or one
// from an on-the-fly pool. A property-dispatched activity counts, as its venue
// comes from the schedule it leads to.
bool slotOffersVenue(const Person& person, const TimeSlot& slot,
                     GeoUnitId hosting_geo_unit_id,
                     OnTheFlyVenueAllocator& allocator,
                     const WorldState& world) {
  VenueResolveContext context;
  context.resident_geo_unit_id = person.geo_unit_id;
  context.hosting_geo_unit_id = hosting_geo_unit_id;
  for (const auto& activity : slot.allowed_activities) {
    if (slot.property_hop_dispatch.count(activity) ||
        !world.getActivityVenues(person, activity).empty() ||
        !allocator.resolve(activity, context, world).empty())
      return true;
  }
  return false;
}

}  // namespace

CalendarEventManager::CalendarEventManager(
    std::vector<std::vector<CalendarEvent>> events_by_day)
    : events_by_day_(std::move(events_by_day)) {
  for (const auto& day_events : events_by_day_)
    for (const auto& ev : day_events) events_by_id_[ev.calendar_event_id] = &ev;
}

std::vector<PersonId> CalendarEventManager::attendeesForCatchmentEvent(
    const CalendarEvent& event, const WorldState& world,
    const std::unordered_map<int32_t, std::vector<GeoUnitId>>& catchment_rules,
    uint64_t& in_catchment) const {
  std::vector<PersonId> attendees;
  in_catchment = 0;
  auto rule_it = catchment_rules.find(event.catchment_rule_id);
  if (rule_it == catchment_rules.end()) return attendees;

  for (GeoUnitId geo_unit_id : rule_it->second) {
    auto ppl_it = world.people_by_geo_unit.find(geo_unit_id);
    if (ppl_it == world.people_by_geo_unit.end()) continue;
    for (uint32_t person_idx : ppl_it->second) {
      const Person& person = world.people[person_idx];
      ++in_catchment;
      if (event.attendee_filters.empty() ||
          filtering::matchesCriteria(person, &world, event.attendee_filters)) {
        attendees.push_back(person.id);
      }
    }
  }
  return attendees;
}

void CalendarEventManager::sweepCompletedHops(
    const std::unordered_map<PersonId, size_t>& person_index,
    const std::vector<Person>& people) {
  if (active_event_.empty()) return;
  for (auto it = active_event_.begin(); it != active_event_.end();) {
    auto idx_it = person_index.find(it->first);
    if (idx_it == person_index.end() ||
        !people[idx_it->second].schedule_hop.isActive())
      it = active_event_.erase(it);
    else
      ++it;
  }
}

void CalendarEventManager::triggerEventsForDay(
    int day, const WorldState& world, std::vector<Person>& people,
    uint64_t base_seed,
    const std::unordered_map<int32_t, std::vector<GeoUnitId>>&
        catchment_rules) {
  sweepCompletedHops(world.person_index, people);
  last_day_counts_.clear();

  if (day < 0 || day >= static_cast<int>(events_by_day_.size())) return;
  const auto& todays_events = events_by_day_[day];
  if (todays_events.empty()) return;

  for (const auto& event : todays_events) {
    EventDayCounts counts;
    counts.calendar_event_id = event.calendar_event_id;
    counts.catchment_rule_id = event.catchment_rule_id;
    const std::vector<PersonId> attendees = attendeesForCatchmentEvent(
        event, world, catchment_rules, counts.in_catchment);

    for (PersonId pid : attendees) {
      auto idx_it = world.person_index.find(pid);
      if (idx_it == world.person_index.end()) continue;  // not on this rank
      ++counts.passed_filters;
      Person& person = people[idx_it->second];

      // Collision: never override a person already mid-hop.
      if (person.schedule_hop.isActive()) {
        ++stats_.skipped_collision;
        ++counts.already_hopping;
        continue;
      }

      // Deterministic per-(person, event) compliance roll.
      SplitMix64 rng(mix_seed(base_seed, person.id,
                              static_cast<uint64_t>(event.calendar_event_id)));
      double roll = uniform01(rng);
      if (roll >= event.compliance_rate) {
        ++stats_.skipped_compliance;
        ++counts.refused;
        continue;
      }

      // Deferred onset: no advance here; slot 0 runs on the first
      // advanceAndCheckComplete.
      person.schedule_hop = ScheduleHop::begin(event.schedule_type_idx, -1,
                                               event.duration_days - 1);
      active_event_[person.id] = event.calendar_event_id;
      ++stats_.triggered;
      ++counts.hopping;
    }
    last_day_counts_.push_back(counts);
  }
}

void CalendarEventManager::checkCatchmentRules(
    const std::unordered_map<int32_t, std::vector<GeoUnitId>>& catchment_rules,
    const std::string& rules_source) const {
  for (const auto& day_events : events_by_day_) {
    for (const auto& event : day_events) {
      if (catchment_rules.count(event.catchment_rule_id)) continue;
      throw std::runtime_error(
          "calendar event " + std::to_string(event.calendar_event_id) +
          " names catchment_rule_id " +
          std::to_string(event.catchment_rule_id) + ", which is not in " +
          (rules_source.empty()
               ? std::string("any catchment rules file (none is configured)")
               : rules_source));
    }
  }
}

void CalendarEventManager::checkHostingVenues(
    const std::vector<ScheduleType>& schedule_types,
    const std::unordered_map<int32_t, std::vector<GeoUnitId>>& catchment_rules,
    OnTheFlyVenueAllocator& allocator, const WorldState& world) const {
  constexpr size_t kMaxListed = 10;
  std::vector<std::string> failures;
  for (const auto& day_events : events_by_day_) {
    for (const auto& event : day_events) {
      if (!world.getGeoUnit(event.hosting_geo_unit_id)) continue;
      if (event.schedule_type_idx < 0 ||
          static_cast<size_t>(event.schedule_type_idx) >= schedule_types.size())
        continue;
      const ScheduleType& schedule = schedule_types[event.schedule_type_idx];
      VenueResolveContext context;
      context.hosting_geo_unit_id = event.hosting_geo_unit_id;
      // An activity offered in several slots is reported once per event.
      std::unordered_set<std::string_view> reported;
      // Gathered only once a slot turns out to have an empty pool.
      std::optional<std::vector<PersonId>> attendees;
      auto leavesAttendeeWithoutVenue = [&](const TimeSlot& slot) {
        if (!attendees) {
          uint64_t in_catchment = 0;
          attendees = attendeesForCatchmentEvent(event, world, catchment_rules,
                                                 in_catchment);
        }
        return std::any_of(
            attendees->begin(), attendees->end(), [&](PersonId person_id) {
              const Person* person = world.getPerson(person_id);
              return person &&
                     !slotOffersVenue(*person, slot, event.hosting_geo_unit_id,
                                      allocator, world);
            });
      };
      for (const auto& slot : schedule.flat_slots) {
        for (const auto& activity : slot.allowed_activities) {
          if (!allocator.usesHostingGeoUnit(activity)) continue;
          if (!allocator.resolve(activity, context, world).empty()) continue;
          if (reported.count(activity)) continue;
          if (!leavesAttendeeWithoutVenue(slot)) continue;
          reported.insert(activity);
          failures.push_back(
              "calendar event " + std::to_string(event.calendar_event_id) +
              " (day " + std::to_string(event.start_day) + ", schedule '" +
              schedule.name + "'): activity '" + activity +
              "' has no venue of type '" + allocator.venueType(activity) +
              "' in hosting geo unit " +
              std::to_string(event.hosting_geo_unit_id) + ", and slot '" +
              slot.name + "' offers some attendees no other venue");
        }
      }
    }
  }
  if (failures.empty()) return;
  std::string message = std::to_string(failures.size()) +
                        " calendar event activit" +
                        (failures.size() == 1 ? "y has" : "ies have") +
                        " no venue where the event is held:";
  for (size_t i = 0; i < failures.size() && i < kMaxListed; ++i)
    message += "\n  " + failures[i];
  if (failures.size() > kMaxListed)
    message +=
        "\n  ... and " + std::to_string(failures.size() - kMaxListed) + " more";
  throw std::runtime_error(message);
}

std::string formatCalendarEventLine(
    const CalendarEventManager::EventDayCounts& counts,
    const std::string& date) {
  return "[CalendarEvent] id=" + std::to_string(counts.calendar_event_id) +
         " " + date +
         " catchment_rule=" + std::to_string(counts.catchment_rule_id) + ": " +
         std::to_string(counts.in_catchment) + " in catchment, " +
         std::to_string(counts.passed_filters) + " pass filters, " +
         std::to_string(counts.already_hopping) + " already hopping, " +
         std::to_string(counts.refused) + " refused, " +
         std::to_string(counts.hopping) + " hopping\n";
}

std::optional<GeoUnitId> CalendarEventManager::getActiveHostingGeoUnit(
    PersonId person_id) const {
  auto active_it = active_event_.find(person_id);
  if (active_it == active_event_.end()) return std::nullopt;
  auto ev_it = events_by_id_.find(active_it->second);
  if (ev_it == events_by_id_.end()) return std::nullopt;
  GeoUnitId gid = ev_it->second->hosting_geo_unit_id;
  if (gid < 0) return std::nullopt;
  return gid;
}

std::vector<GeoUnitId> CalendarEventManager::hostingGeoUnits() const {
  std::vector<GeoUnitId> gs;
  for (const auto& [id, ev] : events_by_id_)
    if (ev->hosting_geo_unit_id >= 0) gs.push_back(ev->hosting_geo_unit_id);
  return gs;
}

CalendarEventManager::Snapshot CalendarEventManager::snapshot_for_checkpoint()
    const {
  return {active_event_};
}

void CalendarEventManager::restore(Snapshot snapshot) {
  active_event_ = std::move(snapshot.active_event);
}

}  // namespace june
