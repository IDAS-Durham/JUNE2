#pragma once

#include <vector>

#include "core/config.h"
#include "core/world_state.h"
#include "simulation/encounters/coordinated_encounter_types.h"
#include "simulation/encounters/encounter_daily_stats.h"
#include "simulation/encounters/encounter_exchange.h"
#include "simulation/encounters/proposal_answers.h"
#include "simulation/encounters/proposal_generator.h"

namespace june {

class CoordinatedEncounterManager {
 public:
  // Build only when coordinated encounters are switched on: nothing in here
  // checks. Every rank reads the same config, so all build one or none.
  CoordinatedEncounterManager(const WorldState& world, const Config& config,
                              int mpi_rank);

  // A day's negotiation as this rank sees it. Across ranks the hosted lists
  // hold each encounter once; remote ones are copies of encounters other
  // ranks host that have a participant here.
  struct NegotiatedDay {
    std::vector<CoordinatedEncounter> hosted;
    std::vector<CoordinatedEncounter> remote;
  };

  // Clears yesterday's counts, then proposes, replies and finalises, counting
  // each step into the daily summary. Collective under MPI: every rank calls
  // it, and the ranks talk only through exchange.
  NegotiatedDay negotiateDay(int current_day, int day_type_idx,
                             EncounterExchange& exchange);

  // Prints the [ENCOUNTER DAILY SUMMARY] on rank 0. Collective under MPI:
  // every rank calls it.
  void printDailyEncounterSummary(int day, EncounterExchange& exchange) const;

 private:
  const WorldState& world_;
  int mpi_rank_;

  // --- built once, in the constructor ---
  const EncounterPlan& plan_;
  const ProposalGenerator generator_;
  const ProposalAnswers answers_;

  // Today's counts for the daily summary, cleared as each day starts.
  EncounterDailyStats stats_;

  // Logs every def that runs, one line each; rank 0, at construction.
  void logEncounterConfig() const;
  void logEncounterConfig(const EncounterType& type) const;
};

}  // namespace june
