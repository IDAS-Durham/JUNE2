#define DOCTEST_CONFIG_IMPLEMENT
#include "doctest.h"

#ifdef USE_MPI
#include <mpi.h>

#include <cstdio>
#include <cstring>
#include <fstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "core/config.h"
#include "core/world_state.h"
#include "parallel/domain.h"
#include "parallel/domain_manager.h"
#include "parallel/geography_partitioner.h"

using namespace june;

int main(int argc, char** argv) {
  MPI_Init(&argc, &argv);

  doctest::Context context;
  context.applyCommandLine(argc, argv);
  int res = context.run();

  MPI_Finalize();
  return res;
}

struct AdvancedMPIFixture {
  WorldState world;
  Config config;
  int rank;
  int num_ranks;

  AdvancedMPIFixture() {
    MPI_Comm_rank(MPI_COMM_WORLD, &rank);
    MPI_Comm_size(MPI_COMM_WORLD, &num_ranks);

    config.parallel.partition_level = "MGU";
    config.parallel.metis_imbalance_tolerance = 0.1;
  }

  void setupMockGeographyFiles() {
    config.parallel.centroids_file = "test_centroids.csv";
    config.parallel.adjacency_file = "test_adjacency.yaml";

    if (rank == 0) {
      std::ofstream cfile(config.parallel.centroids_file);
      cfile << "name,x,y\n";
      cfile << "MGU1,0.0,0.0\n";
      cfile << "MGU2,1.0,1.0\n";
      cfile.close();

      std::ofstream afile(config.parallel.adjacency_file);
      afile << "MGU1: [MGU2]\n";
      afile << "MGU2: [MGU1]\n";
      afile.close();
    }
    MPI_Barrier(MPI_COMM_WORLD);
  }

  void cleanupMockFiles() {
    MPI_Barrier(MPI_COMM_WORLD);
    if (rank == 0) {
      std::remove(config.parallel.centroids_file.c_str());
      std::remove(config.parallel.adjacency_file.c_str());
    }
  }
};

TEST_CASE_FIXTURE(
    AdvancedMPIFixture,
    "SelectionCriterion: global venue types are rank independent") {
  REQUIRE(num_ranks >= 2);

  world.activity_names = {"residence"};
  world.venue_type_names = {"household", "hospital"};

  Person& person = world.people.emplace_back();
  person.id = rank;
  person.activity_meta_start = 0;
  person.activity_meta_count = 1;
  world.activity_meta.push_back({0, 0, 1});
  world.activity_venues.push_back({1, 0});

  // The same global venue ID is at local index 1 on both ranks, but rank 0's
  // local index 1 is a different venue. The old implementation indexed the
  // rank-local vector with the global ID, so the two ranks disagreed.
  Venue first;
  first.id = 0;
  first.type_id = 0;
  Venue second;
  second.id = rank == 0 ? 2 : 1;
  second.type_id = rank == 0 ? 0 : 1;
  world.venues = {first, second};
  world.buildIndices();
  world.setGlobalVenueType(1, 1);

  SelectionCriterion criterion;
  criterion.property_path = "activities.residence.venue_type";
  criterion.operator_type = "==";
  criterion.value = std::string("hospital");
  criterion.resolveOrThrow(world, "test");

  const int local_match = criterion.evaluate(person, &world) ? 1 : 0;
  int minimum_match = 0;
  int maximum_match = 0;
  MPI_Allreduce(&local_match, &minimum_match, 1, MPI_INT, MPI_MIN,
                MPI_COMM_WORLD);
  MPI_Allreduce(&local_match, &maximum_match, 1, MPI_INT, MPI_MAX,
                MPI_COMM_WORLD);

  CHECK(local_match == 1);
  CHECK(minimum_match == 1);
  CHECK(maximum_match == 1);
}

TEST_CASE_FIXTURE(AdvancedMPIFixture,
                  "GeographyPartitioner: metadata loading and hierarchical "
                  "parent resolution") {
  setupMockGeographyFiles();
  world.geo_level_names = {"SGU", "MGU", "LGU"};

  GeographicalUnit mgu1;
  mgu1.id = 0;
  mgu1.name = "MGU1";
  mgu1.level_id = 1;
  mgu1.parent_id = -1;
  world.geo_units.push_back(std::move(mgu1));

  GeographicalUnit sgu1;
  sgu1.id = 1;
  sgu1.name = "SGU1";
  sgu1.level_id = 0;
  sgu1.parent_id = 0;
  world.geo_units.push_back(std::move(sgu1));

  world.buildIndices();
  GeographyPartitioner partitioner(world, config);
  partitioner.loadGeographyMetadata();

  const auto& geo_data = partitioner.getGeoData();
  CHECK(geo_data.count("MGU1") == 1);
  CHECK(geo_data.at("MGU1").id == 0);

  GeoUnitId parent_id = partitioner.findParentAtLevel(1, "MGU");
  CHECK(parent_id == 0);

  cleanupMockFiles();
}

TEST_CASE_FIXTURE(
    AdvancedMPIFixture,
    "DomainManager: Virtual Venue ownership (Coordinated Encounters)") {
  DomainManager manager(world, config);
  manager.setMPI(rank, num_ranks);

  VenueId vv0 = -1005;
  VenueId vv1 = -10000000 - 1005;

  // Virtual venue ownership is now determined by setVenueRank (dynamic
  // registry), not by encoding rank in the ID.
  manager.setVenueRank(vv0, 0);
  CHECK(manager.getVenueRank(vv0) == 0);
  if (num_ranks > 1) {
    manager.setVenueRank(vv1, 1);
    CHECK(manager.getVenueRank(vv1) == 1);
  }
}

TEST_CASE_FIXTURE(
    AdvancedMPIFixture,
    "DomainManager: Ownership of venues above partition level (Bug Spotting)") {
  world.geo_level_names = {"SGU", "MGU", "LGU"};

  GeographicalUnit lgu;
  lgu.id = 10;
  lgu.name = "LGU1";
  lgu.level_id = 2;
  lgu.parent_id = -1;
  world.geo_units.push_back(std::move(lgu));

  GeographicalUnit mgu;
  mgu.id = 0;
  mgu.name = "MGU1";
  mgu.level_id = 1;
  mgu.parent_id = 10;
  world.geo_units.push_back(std::move(mgu));

  Venue v;
  v.id = 500;
  v.geo_unit_id = 10;  // In LGU1
  world.venues.push_back(v);

  world.buildIndices();

  DomainManager manager(world, config);
  manager.setMPI(rank, num_ranks);
  manager.setGeoUnitRank(0, 0);  // Rank 0 owns MGU0

  int owning_rank = manager.getVenueRank(500);

  if (rank == 0) {
    std::cout << "[BUG_CHECK] Venue 500 in LGU1 is owned by rank: "
              << owning_rank << " (expected 0)" << std::endl;
  }

  CHECK(owning_rank == 0);
}

// A world whose people all live in the geo unit that holds their home, plus an
// optional straddler: person 2 sits in geo unit 0 but is housed in venue 1,
// which belongs to geo unit 1.
static WorldState buildResidenceWorld(bool with_straddler) {
  WorldState world;
  world.activity_names = {"residence"};
  world.venue_type_names = {"home"};
  world.geo_level_names = {"MGU"};

  for (GeoUnitId geo_unit_id : {0, 1}) {
    GeographicalUnit unit;
    unit.id = geo_unit_id;
    unit.name = "MGU" + std::to_string(geo_unit_id + 1);
    unit.level_id = 0;
    unit.parent_id = -1;
    world.geo_units.push_back(unit);

    Venue home;
    home.id = geo_unit_id;
    home.type_id = 0;
    home.geo_unit_id = geo_unit_id;
    world.venues.push_back(home);
  }

  // (person geo unit, home venue): two housed where they live, then the
  // straddler.
  std::vector<std::pair<GeoUnitId, VenueId>> residents = {{0, 0}, {0, 0}};
  if (with_straddler) residents.push_back({0, 1});

  for (size_t i = 0; i < residents.size(); ++i) {
    Person& person = world.people.emplace_back();
    person.id = static_cast<PersonId>(i);
    person.geo_unit_id = residents[i].first;
    person.activity_meta_start =
        static_cast<uint32_t>(world.activity_meta.size());
    person.activity_meta_count = 1;
    world.activity_meta.push_back(
        {0, static_cast<uint32_t>(world.activity_venues.size()), 1});
    world.activity_venues.push_back({residents[i].second, 0});
  }

  world.buildIndices();
  return world;
}

TEST_CASE("Domain: a residence venue and its occupants share a geo unit") {
  int rank = 0;
  int num_ranks = 1;
  MPI_Comm_rank(MPI_COMM_WORLD, &rank);
  MPI_Comm_size(MPI_COMM_WORLD, &num_ranks);

  // No collectives here: every rank builds the same world and checks it alone,
  // so the result does not depend on the rank count. That is the point of
  // testing geo units rather than ownership -- an ownership test
  // would pass vacuously at np=1.
  SUBCASE("a household inside the owned geo unit passes") {
    WorldState world = buildResidenceWorld(false);
    Domain domain(rank, num_ranks, &world);
    domain.addGeoUnit(0);

    CHECK_NOTHROW(domain.assignPeopleAndVenues());
    CHECK(domain.local_population == 2);
  }

  SUBCASE("a resident housed in another geo unit is fatal, and is named") {
    WorldState world = buildResidenceWorld(true);
    Domain domain(rank, num_ranks, &world);
    domain.addGeoUnit(0);

    REQUIRE_THROWS_AS(domain.assignPeopleAndVenues(), std::runtime_error);
    try {
      domain.assignPeopleAndVenues();
    } catch (const std::runtime_error& error) {
      const std::string message = error.what();
      CHECK(message.find("person 2") != std::string::npos);
      CHECK(message.find("held whole by one rank") != std::string::npos);
    }
  }
}

#endif
