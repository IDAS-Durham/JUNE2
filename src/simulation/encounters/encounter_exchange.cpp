#include "simulation/encounters/encounter_exchange.h"

#ifdef USE_MPI
#include "mpi_encounter_exchange.h"
#endif

namespace june {

std::vector<EncounterProposal> SerialEncounterExchange::proposals(
    const std::vector<EncounterProposal>& local) {
  return local;
}

std::vector<EncounterReply> SerialEncounterExchange::replies(
    std::vector<EncounterReply> local) {
  return local;
}

std::vector<CoordinatedEncounter> SerialEncounterExchange::remoteFinalised(
    const std::vector<CoordinatedEncounter>&) {
  return {};
}

std::vector<EligibilityShare> SerialEncounterExchange::eligibility(
    const std::vector<EligibilityShare>& local) {
  return local;
}

std::unique_ptr<EncounterExchange> makeEncounterExchange(
    DomainManager* domain_mgr) {
#ifdef USE_MPI
  if (domain_mgr) return makeMpiEncounterExchange(*domain_mgr);
#else
  (void)domain_mgr;
#endif
  return std::make_unique<SerialEncounterExchange>();
}

}  // namespace june
