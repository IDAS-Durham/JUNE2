#include <stdexcept>
#include <string>
#include <vector>

#include "doctest.h"
#include "utils/event_logging/event_logger.h"
#include "utils/event_logging/event_type_names.h"

using namespace june;

namespace {

// Log one event of every recordable type, plus one coordinated encounter.
void logOneOfEach(EventLogger& logger) {
  logger.logInfection(1, 2, 3, 0.5, 0, TransmissionRecord{});
  logger.logSymptomChange(1, 3, 0.5, 0, 1);
  logger.logDeath(1, 3, 0.5);
  logger.logHospitalAdmission(1, 3, 0.5, "severe");
  logger.logICUAdmission(1, 3, 0.5);
  logger.logHospitalDischarge(1, 3, 0.5, "recovered");
  logger.logVaccination(1, "pfizer", 0, 0.5);
  logger.logRelationship(1, 2, 0.5, 1.5, "partner");
  logger.logFollow(1, 2, 0.5, 0, 0);
  logger.logTreatedPath(1, 0, 0, 0.5, 0, 0, 0);
  logger.logTest(1, 0, 0, 0.5, 1.0, true, true, true);
  logger.logCampaignDay(0, 0, 0, 10, 5, 1, 5, 5);
  logger.logCoordinatedEncounter(1, 2, 0.5, 0, 0, 7);
}

}  // namespace

TEST_CASE("EventLogger records every type by default") {
  EventLogger logger;
  logOneOfEach(logger);
  CHECK(logger.getTotalRecordCount() ==
        recordableEventTypeNames().size() + 1);
}

TEST_CASE("EventLogger skips unrecorded event types") {
  EventLogger logger(std::vector<std::string>{"deaths", "hospital_admissions"});
  logOneOfEach(logger);

  CHECK(logger.getDeathCount() == 1);
  CHECK(logger.getHospitalAdmissionCount() == 1);
  CHECK(logger.getInfectionCount() == 0);
  CHECK(logger.getSymptomChangeCount() == 0);
  CHECK(logger.getICUAdmissionCount() == 0);
  CHECK(logger.getHospitalDischargeCount() == 0);
  CHECK(logger.getVaccinationCount() == 0);
  CHECK(logger.getRelationshipCount() == 0);
  CHECK(logger.getTreatedPathCount() == 0);
  CHECK(logger.getTestEvents().empty());
  CHECK(logger.getCampaignDayEvents().empty());
  // Coordinated encounters answer to save_coordinated_encounters, not here.
  CHECK(logger.getCoordinatedEncounterCount() == 1);
  // deaths + hospital_admissions + coordinated encounter; follows dropped.
  CHECK(logger.getTotalRecordCount() == 3);
}

TEST_CASE("EventLogger with no recorded types logs only coordinated encounters") {
  EventLogger logger(std::vector<std::string>{});
  logOneOfEach(logger);
  CHECK(logger.getTotalRecordCount() == 1);
  CHECK(logger.getCoordinatedEncounterCount() == 1);
}

TEST_CASE("EventLogger rejects an unknown event type name") {
  CHECK_THROWS_AS(EventLogger(std::vector<std::string>{"funerals"}),
                  std::invalid_argument);
}
