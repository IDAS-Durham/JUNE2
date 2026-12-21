#pragma once

#include <cstdint>
#include <memory>
#include <span>
#include <vector>

#include "simulation/encounters/coordinated_encounter_types.h"

namespace june {

class DomainManager;

// One (host, slot, type, value) record of eligibility shared across ranks: an
// encounter's key fields, then a person id or a count.
struct EligibilityShare {
  int32_t host, slot, type, value;
};

// Everything encounter code does about other ranks. Each call except
// hostVirtualVenue is collective under MPI: every rank makes it, in the same
// order, even with nothing to send.
//
// Ranks trust each other's messages. Every rank resolves the same plan from the
// same config and checks its own work, so receiving code does not recheck what
// another rank sent, and no code rechecks what resolve has proved. Anything
// knowable from config and world is refused at startup. A defect found mid-day
// throws on whichever rank finds it: main catches it and calls MPI_Abort, which
// ends every rank.
class EncounterExchange {
 public:
  virtual ~EncounterExchange() = default;

  // This rank's proposals in; the proposals whose invitee lives here out.
  virtual std::vector<EncounterProposal> proposals(
      const std::vector<EncounterProposal>& local) = 0;

  // This rank's replies in; the replies to hosts that live here out.
  virtual std::vector<EncounterReply> replies(
      std::vector<EncounterReply> local) = 0;

  // The encounters this rank hosts in; the encounters hosted on other ranks
  // that have a participant here out.
  virtual std::vector<CoordinatedEncounter> remoteFinalised(
      const std::vector<CoordinatedEncounter>& hosted) = 0;

  // This rank's eligibility records in; every rank's out, in rank order.
  virtual std::vector<EligibilityShare> eligibility(
      const std::vector<EligibilityShare>& local) = 0;

  // Record that the host's rank owns this virtual venue, so the visitor
  // exchange routes cross-rank participants there. Local: sends nothing.
  virtual void hostVirtualVenue(VenueId venue_id, PersonId host_id) = 0;

  // Sums each value over all ranks, in place.
  virtual void sum(std::span<int> values) = 0;
  virtual void sum(std::span<long long> values) = 0;
};

// One rank holds everyone: proposals, replies and eligibility come straight
// back, no encounter is hosted elsewhere, every venue is already here, and
// a sum over ranks is this rank's values.
class SerialEncounterExchange : public EncounterExchange {
 public:
  std::vector<EncounterProposal> proposals(
      const std::vector<EncounterProposal>& local) override;
  std::vector<EncounterReply> replies(
      std::vector<EncounterReply> local) override;
  std::vector<CoordinatedEncounter> remoteFinalised(
      const std::vector<CoordinatedEncounter>& hosted) override;
  std::vector<EligibilityShare> eligibility(
      const std::vector<EligibilityShare>& local) override;
  void hostVirtualVenue(VenueId, PersonId) override {}
  void sum(std::span<int>) override {}
  void sum(std::span<long long>) override {}
};

// Serial without a domain manager (or without MPI), else the MPI exchange
// over it. The domain manager must outlive the result.
std::unique_ptr<EncounterExchange> makeEncounterExchange(
    DomainManager* domain_mgr);

}  // namespace june
