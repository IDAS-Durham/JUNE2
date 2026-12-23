#pragma once

#ifdef USE_MPI

#include <memory>

#include "simulation/encounters/encounter_exchange.h"

namespace june {

// The exchange over MPI, used by makeEncounterExchange. The domain manager
// must outlive the result.
std::unique_ptr<EncounterExchange> makeMpiEncounterExchange(
    DomainManager& domain_mgr);

}  // namespace june

#endif  // USE_MPI
