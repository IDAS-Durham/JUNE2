// Encounter daily stats: per-type and per-group counters and the summary.

#include <sstream>
#include <string>
#include <vector>

#include "core/encounter_plan.h"
#include "doctest.h"
#include "simulation/encounters/encounter_daily_stats.h"
#include "simulation/encounters/encounter_exchange.h"

using namespace june;

// The daily summary counts each record under its encounter type id. A def is
// printed with its type's counts, so two defs of one type print the same
// block, and records of a type no def has still count in the totals.
TEST_CASE("daily stats: count by type id and print the summary") {
  EncounterDailyStats stats;
  stats.reset(2);

  EncounterProposal prop{};
  prop.encounter_type_id = 3;
  std::vector<EncounterProposal> props(6, prop);
  props[5].encounter_type_id = 9;
  stats.countProposals(props);

  EncounterReply reply{};
  reply.encounter_type_id = 3;
  std::vector<EncounterReply> replies(5, reply);
  replies[0].status = ReplyStatus::ACCEPTED;
  replies[1].status = ReplyStatus::ACCEPTED;
  replies[2].status = ReplyStatus::REJECTED_DECLINED;
  replies[3].status = ReplyStatus::REJECTED_DEAD;
  replies[4].status = ReplyStatus::WITHDRAWN;
  stats.countReplies(replies);

  CoordinatedEncounter enc{};
  enc.encounter_type_id = 3;
  enc.participants = {1, 2, 3};
  std::vector<CoordinatedEncounter> finalized(2, enc);
  finalized[1].encounter_type_id = 9;
  finalized[1].participants = {4, 5};
  stats.countFinalized(finalized);

  std::vector<EncounterDailyStats::GroupCounts> group_counts(2);
  group_counts[0].persons_evaluated = 2;
  group_counts[0].budget_hits = 1;
  group_counts[0].encounters_emitted = 1;
  group_counts[0].sum_daily_p = 0.75;
  stats.countGroups(group_counts);

  CHECK(stats.byType(3)[EncounterDailyStats::kProposals] == 5);
  CHECK(stats.byType(3)[EncounterDailyStats::kAccepted] == 2);
  CHECK(stats.byType(9)[EncounterDailyStats::kParticipants] == 2);
  CHECK(stats.group(0).budget_hits == 1);

  // One block per type, in plan order, counted under its own id.
  std::vector<EncounterType> types(3);
  types[0].name = "a";
  types[0].type_id = 3;
  types[1].name = "b";
  types[1].type_id = 5;
  types[2].name = "c";
  types[2].type_id = 7;
  const EncounterPlan plan(types, {{"g0", false, 0}, {"g1", false, 0}});
  const std::string empty_block =
      "        Proposals:  0\n"
      "        Accepted:   0 / 0 (0.0%)\n"
      "        Finalized:  0 encounters, 0 participants\n";

  const std::string type_3_block =
      "        Proposals:  5\n"
      "        Accepted:   2 / 5 (40.0%)\n"
      "        Rej(declined):  1\n"
      "        Rej(dead):      1\n"
      "        Withdrawn:      1\n"
      "        Finalized:  1 encounters, 3 participants\n";
  const std::string expected =
      "\n      ========== [ENCOUNTER DAILY SUMMARY] Day 4 ==========\n"
      "      Total proposals: 6  Total finalized: 2\n"
      "      --- a ---\n" +
      type_3_block + "      --- b ---\n" + empty_block + "      --- c ---\n" +
      empty_block +
      "      --- frequency_groups (budget rolls) ---\n"
      "        [g0] persons=2 avg_daily_p=0.3750 hits=1 (50.0%) emitted=1 "
      "(100.0% of hits)\n"
      "        [g1] persons=0 avg_daily_p=0.0000 hits=0 (0.0%) emitted=0 "
      "(0.0% of hits)\n"
      "      ==================================================\n";

  SerialEncounterExchange exchange;
  std::ostringstream out;
  stats.reduceAndPrint(4, plan, true, out, exchange);
  CHECK(out.str() == expected);

  std::ostringstream silent;
  stats.reduceAndPrint(4, plan, false, silent, exchange);
  CHECK(silent.str().empty());

  stats.reset(2);
  CHECK(stats.byType(3)[EncounterDailyStats::kProposals] == 0);
  CHECK(stats.group(0).persons_evaluated == 0);
}
