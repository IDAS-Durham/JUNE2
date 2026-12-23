#include "simulation/encounters/coordinated_encounter_manager.h"

#include <iostream>
#include <utility>

#include "simulation/encounters/finalise_encounters.h"

namespace june {

CoordinatedEncounterManager::CoordinatedEncounterManager(
    const WorldState& world, const Config& config, int mpi_rank)
    : world_(world),
      mpi_rank_(mpi_rank),
      plan_(config.coordinated_encounters.plan()),
      generator_(world_, plan_, config.schedule, config.simulation.random_seed),
      answers_(world_, plan_, config.schedule, config.simulation.random_seed) {
  if (mpi_rank_ == 0) logEncounterConfig();
  stats_.reset(plan_.groups().size());
}

void CoordinatedEncounterManager::logEncounterConfig() const {
  // One line per type, in priority order, at construction so a resumed run
  // prints it too.
  for (const EncounterType& type : plan_.types()) logEncounterConfig(type);
}

void CoordinatedEncounterManager::logEncounterConfig(
    const EncounterType& type) const {
  // One-line config dump. Shows the rate source and the resolved acceptance
  // value, so silent defaults (acceptance_probability omitted -> 1.0) are
  // visible in the log rather than invisible.
  // Names come from the registries the plan's indices point into.
  const PlannedGroup* group =
      type.group >= 0 ? &plan_.groups()[type.group] : nullptr;
  std::cout << "[CoordEnc] '" << type.name << "' rate=";
  switch (type.rate_source) {
    case ProposalRateSource::Participation:
      std::cout << "participation('"
                << world_.activity_names[type.trigger_activity_indices.front()]
                << "')";
      break;
    case ProposalRateSource::FrequencyGroup:
      std::cout << "frequency_group('" << group->name << "')";
      break;
    case ProposalRateSource::Probability:
      std::cout << "proposal_probability=" << type.proposal_probability;
      break;
  }
  if (group != nullptr && group->budget_only)
    std::cout << "  budget=frequency_group('" << group->name << "')";
  std::cout << "  accept=" << type.acceptance_probability
            << "  priority=" << type.priority << "  network='"
            << world_.network_names[type.network_idx] << "'";
  std::cout << std::endl;
}

CoordinatedEncounterManager::NegotiatedDay
CoordinatedEncounterManager::negotiateDay(int current_day, int day_type_idx,
                                          EncounterExchange& exchange) {
  stats_.reset(plan_.groups().size());

  ProposalGenerator::GeneratedDay generated =
      generator_.generate(current_day, day_type_idx);
  const std::vector<EncounterProposal>& local_proposals = generated.proposals;
  stats_.countProposals(local_proposals);
  stats_.countGroups(std::move(generated.group_counts));

  // The local proposals stay: the answers need them too.
  const std::vector<EncounterProposal> proposals_here =
      exchange.proposals(local_proposals);
  std::vector<EncounterReply> local_replies =
      answers_.answer(proposals_here, local_proposals, day_type_idx);

  const std::vector<EncounterReply> replies_here =
      exchange.replies(std::move(local_replies));
  stats_.countReplies(replies_here);

  NegotiatedDay negotiated;
  negotiated.hosted = finaliseEncounters(replies_here, plan_, world_);
  stats_.countFinalized(negotiated.hosted);
  negotiated.remote = exchange.remoteFinalised(negotiated.hosted);
  return negotiated;
}

void CoordinatedEncounterManager::printDailyEncounterSummary(
    int day, EncounterExchange& exchange) const {
  stats_.reduceAndPrint(day, plan_, mpi_rank_ == 0, std::cout, exchange);
}

}  // namespace june
