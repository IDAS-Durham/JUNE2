#pragma once

#include <cstdint>
#include <vector>

#include "core/config.h"
#include "core/encounter_plan.h"
#include "core/world_state.h"
#include "simulation/encounters/coordinated_encounter_types.h"
#include "simulation/encounters/day_slots.h"

namespace june {

// Decides the answer to every encounter proposal: all acceptance rules live
// here. The answers do not depend on the order proposals arrive in, so they
// are the same at any rank count.
class ProposalAnswers {
 public:
  // Keeps references: world, plan and schedule must outlive this.
  ProposalAnswers(const WorldState& world, const EncounterPlan& plan,
                  const ScheduleConfig& schedule, uint64_t random_seed)
      : world_(world),
        plan_(plan),
        schedule_(schedule),
        random_seed_(random_seed) {}

  // One reply per received proposal.
  // received: today's proposals to people on this rank.
  // made_here: all of today's proposals by hosts on this rank, and only
  //   theirs, wherever they went. A host is committed in each slot it
  //   proposed in, so is not free to accept there.
  std::vector<EncounterReply> answer(
      const std::vector<EncounterProposal>& received,
      const std::vector<EncounterProposal>& made_here, int day_type_idx) const;

 private:
  // Today's proposals, for the mutual-proposal check. Defined in the .cpp.
  struct ProposalSet;

  // committed_slots: by person_idx, the slots each person has committed today,
  // as host or as invitee. An accepted proposal's slots are added.
  EncounterReply answerOne(const EncounterProposal& proposal,
                           const ProposalSet& proposal_set,
                           std::vector<SlotMask>& committed_slots,
                           int day_type_idx) const;

  const WorldState& world_;
  const EncounterPlan& plan_;
  const ScheduleConfig& schedule_;  // trip lengths of hop schedules
  uint64_t random_seed_;
};

}  // namespace june
