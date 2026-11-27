// Contact requests across ranks. A person's contacts through a network can be
// held by another rank, so the request must reach that rank, once, and the
// result must not depend on how many ranks there are.
#define DOCTEST_CONFIG_IMPLEMENT
#include "doctest.h"

#ifdef USE_MPI
#include <mpi.h>

#include <memory>
#include <vector>

#include "core/world_state.h"
#include "epidemiology/disease.h"
#include "epidemiology/drug_manager.h"
#include "epidemiology/epidemiology.h"
#include "epidemiology/response_runner.h"
#include "loaders/disease_loader.h"
#include "utils/event_logging/event_logger.h"
#include "utils/mpi_utils.h"

using namespace june;

int main(int argc, char** argv) {
  MPI_Init(&argc, &argv);
  doctest::Context context;
  context.applyCommandLine(argc, argv);
  const int result = context.run();
  MPI_Finalize();
  return result;
}

namespace {

int rankOf() {
  int rank = 0;
  MPI_Comm_rank(MPI_COMM_WORLD, &rank);
  return rank;
}
int sizeOf() {
  int size = 1;
  MPI_Comm_size(MPI_COMM_WORLD, &size);
  return size;
}

// Ten people, person i on rank i % size. Person 0 has partners 1 to 5 in a
// network called "friends"; nobody else has any.
struct Rank {
  Disease disease =
      DiseaseLoader::loadFromYAML("tests/configs/simulator_disease.yaml");
  WorldState world;
  EventLogger logger;
  std::unique_ptr<Epidemiology> epi;
  std::unique_ptr<DrugManager> drugs;
  std::unique_ptr<ResponseRunner> runner;

  explicit Rank(const std::vector<PersonId>& partners_of_zero) {
    for (PersonId id = 0; id < 10; ++id) {
      if (id % sizeOf() != rankOf()) continue;
      auto& p = world.people.emplace_back();
      p.id = id;
      p.age = 30.0f;
      p.geo_unit_id = -1;
      p.network_meta_start = static_cast<uint32_t>(world.network_meta.size());
      if (id == 0) {
        world.network_meta.push_back(
            {0, 0, static_cast<uint32_t>(partners_of_zero.size())});
        world.network_partners = partners_of_zero;
        p.network_meta_count = 1;
      }
    }
    world.network_names = {"friends"};
    world.buildIndices();

    CaseResponseConfig config;
    DrugSpec drug;
    drug.name = "av";
    Regimen r;
    r.name = "course";
    r.days_to_effective = 1;
    r.days_to_waning = 5;
    r.days_to_finished = 5;
    drug.regimens.push_back(r);
    drug.treated_paths.resize(1);
    config.drugs.push_back(std::move(drug));
    ContactCategory category;
    category.name = "friends";
    ContactLink link;
    link.kind = ContactLink::Network;
    link.network = "friends";
    category.links.push_back(link);
    config.contact_categories.push_back(category);
    ResponseSpec response;
    response.name = "offer";
    response.enters = {disease.getSymptomId("mild")};
    response.contact_category = 0;
    response.drug_index = 0;
    response.regimen_index = 0;
    response.priority = 1;
    config.responses.push_back(response);
    drugs = std::make_unique<DrugManager>(std::move(config));
    epi = std::make_unique<Epidemiology>(world, &disease, &logger);
    runner = std::make_unique<ResponseRunner>(*drugs, *epi, world, disease, 7);
    epi->setResponseRunner(runner.get());
    runner->setRankOf([](PersonId id) { return id % sizeOf(); });
    runner->resolveContacts();
  }

  void enterMild(PersonId id) {
    const std::vector<std::pair<double, uint16_t>> t = {
        {0.0, disease.getSymptomId("exposed")},
        {1.0, disease.getSymptomId("mild")}};
    if (world.getPerson(id)) runner->onEnter(id, t, 1);
  }
};

}  // namespace

TEST_CASE("Contact requests reach the rank that holds the contact, once") {
  Rank rank({1, 2, 3, 4, 5});
  rank.runner->beginDay(5);
  rank.enterMild(0);
  rank.runner->runDailyPass(5);
  // Wherever they live, persons 1 to 5 each got one course, and no one else
  for (const Person& p : rank.world.people)
    CHECK((p.drug_courses != nullptr) == (p.id >= 1 && p.id <= 5));
  int64_t courses = 0, offered = 0;
  for (const Person& p : rank.world.people) courses += p.drug_courses ? 1 : 0;
  offered = rank.runner->counters().responses[0].contacts_offered;
  MPI_Allreduce(MPI_IN_PLACE, &courses, 1, MPI_INT64_T, MPI_SUM,
                MPI_COMM_WORLD);
  MPI_Allreduce(MPI_IN_PLACE, &offered, 1, MPI_INT64_T, MPI_SUM,
                MPI_COMM_WORLD);
  CHECK(courses == 5);
  CHECK(offered == 5);
  CHECK(rank.runner->outboxSize() == 0);
}

TEST_CASE("A contact no rank holds stops every rank with the same message") {
  Rank rank({1, 2, 77});
  rank.runner->beginDay(5);
  rank.enterMild(0);
  std::string message;
  try {
    rank.runner->runDailyPass(5);
  } catch (const std::runtime_error& e) {
    message = e.what();
  }
  CHECK(message.find("no rank holds") != std::string::npos);
  // The same text everywhere: compare its hash across ranks
  int64_t h = static_cast<int64_t>(std::hash<std::string>{}(message) >> 2);
  int64_t lo = h, hi = h;
  MPI_Allreduce(MPI_IN_PLACE, &lo, 1, MPI_INT64_T, MPI_MIN, MPI_COMM_WORLD);
  MPI_Allreduce(MPI_IN_PLACE, &hi, 1, MPI_INT64_T, MPI_MAX, MPI_COMM_WORLD);
  CHECK(lo == hi);
}

#else
int main() { return 0; }
#endif
