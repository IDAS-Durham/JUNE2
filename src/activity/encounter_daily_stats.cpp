#include "activity/encounter_daily_stats.h"

#include <iomanip>
#include <ostream>
#include <type_traits>

#ifdef USE_MPI
#include <mpi.h>
#endif

namespace june {

namespace {

static_assert(sizeof(EncounterDailyStats::ByType) ==
                  256 * EncounterDailyStats::kNumTypeFields * sizeof(int),
              "the all-reduce reads ByType as one flat int array");

// Sums `count` values at `data` over MPI_COMM_WORLD, in place, when running
// under MPI with more than one rank. Otherwise leaves them as they are.
template <typename T>
void allReduceIfMulti(T* data, int count) {
#ifdef USE_MPI
  if (count == 0) return;
  int world_size = 1;
  MPI_Comm_size(MPI_COMM_WORLD, &world_size);
  if (world_size > 1) {
    MPI_Datatype mpi_type;
    if constexpr (std::is_same_v<T, int>) {
      mpi_type = MPI_INT;
    } else if constexpr (std::is_same_v<T, long long>) {
      mpi_type = MPI_LONG_LONG;
    } else {
      static_assert(std::is_same_v<T, int> || std::is_same_v<T, long long>,
                    "unsupported MPI reduction type");
    }
    MPI_Allreduce(MPI_IN_PLACE, data, count, mpi_type, MPI_SUM, MPI_COMM_WORLD);
  }
#else
  (void)data;
  (void)count;
#endif
}

// The field a reply is counted in; kNumTypeFields for a status this build
// does not know, which is not counted.
EncounterDailyStats::TypeField replyField(ReplyStatus status) {
  using S = EncounterDailyStats;
  switch (status) {
    case ReplyStatus::ACCEPTED:
      return S::kAccepted;
    case ReplyStatus::REJECTED_NOT_FOUND:
      return S::kRejectedNotFound;
    case ReplyStatus::REJECTED_DEAD:
      return S::kRejectedDead;
    case ReplyStatus::REJECTED_ALREADY_COMMITTED:
      return S::kRejectedCommitted;
    case ReplyStatus::REJECTED_NO_MATCHING_DEF:
      return S::kRejectedNoDef;
    case ReplyStatus::REJECTED_SCHEDULE_CONFLICT:
      return S::kRejectedSchedule;
    case ReplyStatus::REJECTED_DECLINED:
      return S::kRejectedDeclined;
  }
  return S::kNumTypeFields;
}

// One group's counts as they travel in the all-reduce. sum_daily_p is
// scaled to an integer so it can be summed exactly with the others.
enum GroupField : int {
  kPersons,
  kHits,
  kEmitted,
  kSumDailyPMicro,
  kNumGroupFields
};

void printTypeBlock(const CoordinatedEncounterDef& def,
                    const EncounterDailyStats::TypeCounts& c,
                    std::ostream& out) {
  using S = EncounterDailyStats;
  const int accepted = c[S::kAccepted];
  int total_replies = 0;
  for (int f = S::kAccepted; f <= S::kRejectedDeclined; ++f)
    total_replies += c[f];
  double accept_rate =
      total_replies > 0 ? 100.0 * accepted / total_replies : 0.0;

  out << "      --- " << def.name << " ---" << std::endl;
  out << "        Proposals:  " << c[S::kProposals] << std::endl;
  out << "        Accepted:   " << accepted << " / " << total_replies << " ("
      << std::fixed << std::setprecision(1) << accept_rate << "%)" << std::endl;
  if (c[S::kRejectedCommitted] > 0)
    out << "        Rej(committed): " << c[S::kRejectedCommitted] << std::endl;
  if (c[S::kRejectedSchedule] > 0)
    out << "        Rej(schedule):  " << c[S::kRejectedSchedule] << std::endl;
  if (c[S::kRejectedDeclined] > 0)
    out << "        Rej(declined):  " << c[S::kRejectedDeclined] << std::endl;
  if (c[S::kRejectedNotFound] > 0)
    out << "        Rej(not_found): " << c[S::kRejectedNotFound] << std::endl;
  if (c[S::kRejectedDead] > 0)
    out << "        Rej(dead):      " << c[S::kRejectedDead] << std::endl;
  if (c[S::kRejectedNoDef] > 0)
    out << "        Rej(no_def):    " << c[S::kRejectedNoDef] << std::endl;
  out << "        Finalized:  " << c[S::kFinalized] << " encounters, "
      << c[S::kParticipants] << " participants" << std::endl;
}

void printGroupLines(const std::vector<std::string>& group_names,
                     const std::vector<long long>& fg, std::ostream& out) {
  if (group_names.empty()) return;
  out << "      --- frequency_groups (budget rolls) ---" << std::endl;
  for (size_t gi = 0; gi < group_names.size(); ++gi) {
    const long long* g = &fg[gi * kNumGroupFields];
    long long persons = g[kPersons];
    long long hits = g[kHits];
    long long emitted = g[kEmitted];
    double sum_p = static_cast<double>(g[kSumDailyPMicro]) / 1e6;
    double hit_rate = persons > 0 ? 100.0 * hits / persons : 0.0;
    double avg_p = persons > 0 ? sum_p / persons : 0.0;
    double emit_rate = hits > 0 ? 100.0 * emitted / hits : 0.0;
    out << "        [" << group_names[gi] << "] persons=" << persons
        << " avg_daily_p=" << std::fixed << std::setprecision(4) << avg_p
        << " hits=" << hits << " (" << std::fixed << std::setprecision(1)
        << hit_rate << "%) emitted=" << emitted << " (" << std::fixed
        << std::setprecision(1) << emit_rate << "% of hits)" << std::endl;
  }
}

}  // namespace

void EncounterDailyStats::reset(size_t num_groups) {
  by_type_ = ByType{};
  groups_.assign(num_groups, GroupCounts{});
}

void EncounterDailyStats::countProposals(
    const std::vector<EncounterProposal>& proposals) {
  for (const auto& p : proposals) by_type_[p.encounter_type_id][kProposals]++;
}

void EncounterDailyStats::countReplies(
    const std::vector<EncounterReply>& replies) {
  for (const auto& r : replies) {
    const TypeField f = replyField(r.status);
    if (f != kNumTypeFields) by_type_[r.encounter_type_id][f]++;
  }
}

void EncounterDailyStats::countFinalized(
    const std::vector<CoordinatedEncounter>& finalized) {
  for (const auto& enc : finalized) {
    TypeCounts& c = by_type_[enc.encounter_type_id];
    c[kFinalized]++;
    c[kParticipants] += static_cast<int>(enc.participants.size());
  }
}

void EncounterDailyStats::reduceAndPrint(
    int day, const std::vector<CoordinatedEncounterDef>& defs,
    const std::vector<std::string>& group_names, bool print,
    std::ostream& out) const {
  ByType by_type = by_type_;
  allReduceIfMulti(by_type.front().data(),
                   static_cast<int>(by_type.size() * kNumTypeFields));

  std::vector<long long> fg(group_names.size() * kNumGroupFields, 0);
  for (size_t gi = 0; gi < group_names.size() && gi < groups_.size(); ++gi) {
    long long* g = &fg[gi * kNumGroupFields];
    g[kPersons] = groups_[gi].persons_evaluated;
    g[kHits] = groups_[gi].budget_hits;
    g[kEmitted] = groups_[gi].encounters_emitted;
    g[kSumDailyPMicro] = static_cast<long long>(groups_[gi].sum_daily_p * 1e6);
  }
  allReduceIfMulti(fg.data(), static_cast<int>(fg.size()));

  if (!print) return;

  // Every proposal and finalised encounter is counted under its type id, so
  // the totals are the sums over all type ids, a def or not.
  int total_proposals = 0;
  int total_finalized = 0;
  for (const TypeCounts& c : by_type) {
    total_proposals += c[kProposals];
    total_finalized += c[kFinalized];
  }

  out << "\n      ========== [ENCOUNTER DAILY SUMMARY] Day " << day
      << " ==========" << std::endl;
  out << "      Total proposals: " << total_proposals
      << "  Total finalized: " << total_finalized << std::endl;
  for (const auto& def : defs)
    printTypeBlock(def, by_type[def.cached_encounter_type_id], out);
  printGroupLines(group_names, fg, out);
  out << "      =================================================="
      << std::endl;
}

}  // namespace june
