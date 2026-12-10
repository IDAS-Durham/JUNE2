#include <stdexcept>
#include <string>
#include <unordered_set>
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
  logger.logTreatedPath(1, 0, 0, 0.5, 0, 0, 0, 0);
  logger.logTest(1, 0, 0, 0.5, 1.0, true, true, true);
  logger.logDrugCourse(1, 0, 0, 0.5, 0, true);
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
  CHECK(logger.getDrugCourseEvents().empty());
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

TEST_CASE("Event people are the person_id subjects of recorded events") {
  EventLogger logger;
  const PersonId infected = 1, infector = 2, vaccinated = 3, tested = 4,
                 treated = 5, died = 6, admitted = 7, icu_patient = 8,
                 discharged = 9, symptomatic = 10, partner_a = 11,
                 partner_b = 12, follow_host = 13, follower = 14,
                 encounter_a = 15, encounter_b = 16, drug_taker = 17;
  logger.logInfection(infected, infector, 0, 0.5, 0, TransmissionRecord{});
  logger.logVaccination(vaccinated, "pfizer", 0, 0.5);
  logger.logTest(tested, 0, 0, 0.5, 1.0, false, false, true);
  logger.logTreatedPath(treated, 0, 0, 0.5, 0, 0, 0, 0);
  logger.logDrugCourse(drug_taker, 0, 0, 0.5, 0, true);
  logger.logDeath(died, 0, 0.5);
  logger.logHospitalAdmission(admitted, 0, 0.5, "severe");
  logger.logICUAdmission(icu_patient, 0, 0.5);
  logger.logHospitalDischarge(discharged, 0, 0.5, "recovered");
  logger.logSymptomChange(symptomatic, 0, 0.5, 0, 1);
  logger.logRelationship(partner_a, partner_b, 0.5, 1.5, "partner");
  logger.logFollow(follow_host, follower, 0.5, 0, 0);
  logger.logCoordinatedEncounter(encounter_a, encounter_b, 0.5, 0, 0, 7);

  const auto event_people = logger.getEventPersonIds();
  CHECK(event_people ==
        std::unordered_set<PersonId>{infected, vaccinated, tested, treated,
                                     died, admitted, icu_patient, discharged,
                                     symptomatic, drug_taker});
}

TEST_CASE("Event people come only from recorded event types") {
  EventLogger logger(std::vector<std::string>{"deaths"});
  logger.logInfection(1, 2, 0, 0.5, 0, TransmissionRecord{});
  logger.logVaccination(3, "pfizer", 0, 0.5);
  logger.logDeath(4, 0, 0.5);
  CHECK(logger.getEventPersonIds() == std::unordered_set<PersonId>{4});
}

TEST_CASE("EventLogger rejects an unknown event type name") {
  CHECK_THROWS_AS(EventLogger(std::vector<std::string>{"funerals"}),
                  std::invalid_argument);
}
