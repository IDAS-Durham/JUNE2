#include "epidemiology/contact_window.h"

#include <algorithm>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

#include "utils/deterministic_rng.h"

namespace june {

namespace {

uint64_t contentHash(const EncounterRecord& r) {
  uint64_t h =
      mix_seed(0xC0117AC7ULL, static_cast<uint64_t>(r.day), r.slot, r.type);
  for (const PersonId id : r.attendees)
    h = mix_seed(h, static_cast<uint64_t>(id));
  return h;
}

bool sameRecord(const EncounterRecord& a, const EncounterRecord& b) {
  return a.day == b.day && a.slot == b.slot && a.type == b.type &&
         a.attendees == b.attendees;
}

bool before(const EncounterRecord& a, const EncounterRecord& b) {
  return std::tie(a.day, a.slot, a.attendees, a.type) <
         std::tie(b.day, b.slot, b.attendees, b.type);
}

}  // namespace

void sortUniqueRecords(std::vector<EncounterRecord>& records) {
  std::sort(records.begin(), records.end(), before);
  records.erase(std::unique(records.begin(), records.end(), sameRecord),
                records.end());
}

std::vector<EncounterRecord> attendanceRecords(
    int32_t day, const std::vector<InjectedEncounter>& injected,
    const std::vector<FollowerPlacement>& placed) {
  // The later encounter keeps a person two encounters both stamped. Later is
  // in (id, host) order, the order the injection stamps in: ids alone can tie.
  std::vector<size_t> order(injected.size());
  for (size_t i = 0; i < order.size(); ++i) order[i] = i;
  std::sort(order.begin(), order.end(), [&](size_t a, size_t b) {
    return std::tie(injected[a].id, injected[a].host) <
           std::tie(injected[b].id, injected[b].host);
  });
  std::unordered_map<PersonId, size_t> owner;  // person -> position in order
  for (size_t k = 0; k < order.size(); ++k)
    for (const PersonId id : injected[order[k]].eligible) owner[id] = k;

  // A follower was moved by a rule, so wherever they were stamped, they left
  std::unordered_set<PersonId> moved;
  for (const auto& p : placed) moved.insert(p.follower);

  std::vector<EncounterRecord> out(order.size());
  for (size_t k = 0; k < order.size(); ++k) {
    const InjectedEncounter& e = injected[order[k]];
    out[k].day = day;
    out[k].slot = e.slot;
    out[k].type = e.type;
    for (const PersonId id : e.eligible)
      if (owner.at(id) == k && !moved.count(id)) out[k].attendees.push_back(id);
  }
  // A follower goes where the root of their chain is. The root is an attendee
  // only if it was stamped for the encounter and not moved itself.
  for (const auto& p : placed) {
    const auto at = owner.find(p.root);
    if (at == owner.end() || moved.count(p.root)) continue;
    out[at->second].attendees.push_back(p.follower);
    ++out[at->second].followers;
  }
  std::vector<EncounterRecord> kept;
  for (auto& r : out) {
    std::sort(r.attendees.begin(), r.attendees.end());
    r.attendees.erase(std::unique(r.attendees.begin(), r.attendees.end()),
                      r.attendees.end());
    if (r.attendees.size() >= 2) kept.push_back(std::move(r));
  }
  std::sort(kept.begin(), kept.end(),
            [](const EncounterRecord& a, const EncounterRecord& b) {
              return std::tie(a.slot, a.attendees) <
                     std::tie(b.slot, b.attendees);
            });
  return kept;
}

void ContactWindow::add(EncounterRecord record, const WorldState& world) {
  std::vector<PersonId> local;
  for (const PersonId id : record.attendees)
    if (world.person_index.count(id)) local.push_back(id);
  if (local.empty()) return;
  record.content_hash = contentHash(record);
  const int32_t cut = record.day - retention_;
  days_.erase(days_.begin(), days_.lower_bound(cut));
  auto& day = days_[record.day];
  const Ref ref{record.day, static_cast<uint32_t>(day.size())};
  day.push_back(std::move(record));
  for (const PersonId id : local) {
    auto& refs = refs_[id];
    const auto old = std::find_if(refs.begin(), refs.end(),
                                  [&](const Ref& r) { return r.day >= cut; });
    refs.erase(refs.begin(), old);
    refs.push_back(ref);
  }
}

std::vector<PersonId> ContactWindow::contactsOf(
    PersonId person, int32_t from_day, int32_t now,
    const std::vector<uint8_t>& types) const {
  std::vector<PersonId> out;
  const auto found = refs_.find(person);
  if (found == refs_.end()) return out;
  const int32_t cut = std::max(from_day, now - retention_);
  for (const Ref& ref : found->second) {
    if (ref.day < cut) continue;
    const auto day = days_.find(ref.day);
    if (day == days_.end()) continue;
    const EncounterRecord& r = day->second[ref.index];
    if (std::find(types.begin(), types.end(), r.type) == types.end()) continue;
    for (const PersonId id : r.attendees)
      if (id != person) out.push_back(id);
  }
  std::sort(out.begin(), out.end());
  out.erase(std::unique(out.begin(), out.end()), out.end());
  return out;
}

std::vector<EncounterRecord> ContactWindow::sortedRecords() const {
  std::vector<EncounterRecord> out;
  for (const auto& [day, records] : days_)
    out.insert(out.end(), records.begin(), records.end());
  std::sort(out.begin(), out.end(), before);
  return out;
}

void ContactWindow::finishRestore(const WorldState& world, int32_t now) {
  std::vector<EncounterRecord> all = std::move(restoring_);
  restoring_.clear();
  sortUniqueRecords(all);
  for (auto& r : all)
    if (r.day >= now - retention_) add(std::move(r), world);
}

uint64_t ContactWindow::stateHash(int32_t now) const {
  uint64_t h = 0;
  const int32_t cut = now - retention_;
  for (const auto& [person, refs] : refs_)
    for (const Ref& ref : refs) {
      if (ref.day < cut) continue;
      const auto day = days_.find(ref.day);
      if (day == days_.end()) continue;
      h ^= mix_seed(0x71D0ULL, static_cast<uint64_t>(person),
                    day->second[ref.index].content_hash);
    }
  return h;
}

size_t ContactWindow::recordCount() const {
  size_t n = 0;
  for (const auto& [day, records] : days_) n += records.size();
  return n;
}

}  // namespace june
