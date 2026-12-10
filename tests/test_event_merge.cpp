#include <H5Cpp.h>

#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "doctest.h"
#include "utils/event_logging/event_merger.h"

namespace {

namespace fs = std::filesystem;

struct TempDir {
  fs::path path = fs::temp_directory_path() / "june_test_event_merge";
  TempDir() {
    fs::remove_all(path);
    fs::create_directories(path);
  }
  ~TempDir() { fs::remove_all(path); }
  std::string file(const std::string& name) const {
    return (path / name).string();
  }
};

void writeRankFile(const std::string& path,
                   const std::vector<int>& network_ids) {
  H5::H5File file(path, H5F_ACC_TRUNC);
  file.createGroup("/events");
  H5::Group lookups = file.createGroup("/lookups");
  if (network_ids.empty()) return;
  H5::Group net =
      lookups.createGroup("population_networks").createGroup("friends");
  const hsize_t n = network_ids.size();
  for (const char* field : {"person_id", "partner_id"})
    net.createDataSet(field, H5::PredType::NATIVE_INT32, H5::DataSpace(1, &n))
        .write(network_ids.data(), H5::PredType::NATIVE_INT32);
}

}  // namespace

TEST_CASE("merge stops when a rank file is missing and leaves no output") {
  TempDir dir;
  writeRankFile(dir.file("rank0.h5"), {1, 2});
  CHECK_THROWS_WITH(
      june::mergeEventFiles({dir.file("rank0.h5"), dir.file("rank1.h5")},
                            dir.file("merged.h5")),
      doctest::Contains("rank1.h5"));
  CHECK_FALSE(fs::exists(dir.file("merged.h5")));
}

TEST_CASE("merge stops when a rank file is not readable HDF5") {
  TempDir dir;
  writeRankFile(dir.file("rank0.h5"), {1, 2});
  std::ofstream(dir.file("rank1.h5")) << "truncated";
  CHECK_THROWS_WITH(
      june::mergeEventFiles({dir.file("rank0.h5"), dir.file("rank1.h5")},
                            dir.file("merged.h5")),
      doctest::Contains("rank1.h5"));
}

TEST_CASE("merge accepts a rank file that lacks a dataset and its groups") {
  TempDir dir;
  writeRankFile(dir.file("rank0.h5"), {});
  writeRankFile(dir.file("rank1.h5"), {7, 8, 9});
  june::mergeEventFiles({dir.file("rank0.h5"), dir.file("rank1.h5")},
                        dir.file("merged.h5"));
  H5::H5File merged(dir.file("merged.h5"), H5F_ACC_RDONLY);
  std::vector<int> ids(3);
  merged.openDataSet("/lookups/population_networks/friends/person_id")
      .read(ids.data(), H5::PredType::NATIVE_INT32);
  CHECK(ids == std::vector<int>{7, 8, 9});
}
