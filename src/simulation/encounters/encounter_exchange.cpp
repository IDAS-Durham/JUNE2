#include "simulation/encounters/encounter_exchange.h"

#include <utility>

#ifdef USE_MPI
#include "parallel/domain_manager.h"
#include "parallel/mpi_utils.h"

#include <mpi.h>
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

#ifdef USE_MPI
namespace {

class MpiEncounterExchange : public EncounterExchange {
 public:
  explicit MpiEncounterExchange(DomainManager& domain_mgr)
      : domain_mgr_(domain_mgr) {}

  std::vector<EncounterProposal> proposals(
      const std::vector<EncounterProposal>& local) override {
    std::vector<EncounterProposal> for_this_rank;
    domain_mgr_.exchangeEncounterProposals(local, for_this_rank);
    return for_this_rank;
  }

  std::vector<EncounterReply> replies(
      std::vector<EncounterReply> local) override {
    std::vector<EncounterReply> for_this_rank;
    domain_mgr_.exchangeEncounterReplies(local, for_this_rank);
    return for_this_rank;
  }

  std::vector<CoordinatedEncounter> remoteFinalised(
      const std::vector<CoordinatedEncounter>& hosted) override {
    std::vector<CoordinatedEncounter> for_this_rank;
    domain_mgr_.exchangeFinalizedEncounters(hosted, for_this_rank);
    return for_this_rank;
  }

  std::vector<EligibilityShare> eligibility(
      const std::vector<EligibilityShare>& local) override {
    // Flat [host, slot, type, value, ...]
    std::vector<int32_t> flat;
    flat.reserve(local.size() * 4);
    for (const auto& share : local)
      flat.insert(flat.end(),
                  {share.host, share.slot, share.type, share.value});
    const std::vector<int32_t> all = mpi_utils::allgathervInt32(flat);
    std::vector<EligibilityShare> out;
    out.reserve(all.size() / 4);
    for (size_t i = 0; i + 3 < all.size(); i += 4)
      out.push_back({all[i], all[i + 1], all[i + 2], all[i + 3]});
    return out;
  }

  // Physical venues already have ownership via the venue ownership map;
  // virtual venues need explicit registration. Domain::ownsVenue reads this
  // registry back.
  void hostVirtualVenue(VenueId venue_id, PersonId host_id) override {
    const int host_rank = domain_mgr_.getPersonRank(host_id);
    domain_mgr_.setVenueRank(venue_id, host_rank);
    if (host_rank == domain_mgr_.getRank())
      domain_mgr_.getDomain().registerVirtualVenue(venue_id);
  }

  // The count comes from the plan, the same on every rank, so every rank
  // skips together.
  void sum(std::span<int> values) override {
    if (values.empty()) return;
    MPI_Allreduce(MPI_IN_PLACE, values.data(), static_cast<int>(values.size()),
                  MPI_INT, MPI_SUM, MPI_COMM_WORLD);
  }

  void sum(std::span<long long> values) override {
    if (values.empty()) return;
    MPI_Allreduce(MPI_IN_PLACE, values.data(), static_cast<int>(values.size()),
                  MPI_LONG_LONG, MPI_SUM, MPI_COMM_WORLD);
  }

 private:
  DomainManager& domain_mgr_;
};

}  // namespace
#endif

std::unique_ptr<EncounterExchange> makeEncounterExchange(
    DomainManager* domain_mgr) {
#ifdef USE_MPI
  if (domain_mgr) return std::make_unique<MpiEncounterExchange>(*domain_mgr);
#else
  (void)domain_mgr;
#endif
  return std::make_unique<SerialEncounterExchange>();
}

}  // namespace june
