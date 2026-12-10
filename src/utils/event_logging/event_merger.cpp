#include "utils/event_logging/event_merger.h"

#include <zlib.h>

#include <algorithm>
#include <filesystem>
#include <iostream>
#include <map>
#include <stdexcept>
#include <thread>
#include <unordered_set>

#include "utils/event_logging/event_schemas.h"

namespace june {

namespace event_merger_detail {

namespace {
constexpr int kDeflateLevel = 6;
}

DeflateChunkWriter::DeflateChunkWriter(H5::DataSet& dataset, size_t row_bytes)
    : dataset_(dataset), row_bytes_(row_bytes) {
  dataset_.getCreatePlist().getChunk(1, &chunk_rows_);
  threads_ = std::clamp<size_t>(std::thread::hardware_concurrency(), 1, 32);
}

void DeflateChunkWriter::append(const void* rows, hsize_t count) {
  const auto* bytes = static_cast<const unsigned char*>(rows);
  pending_.insert(pending_.end(), bytes, bytes + count * row_bytes_);
  const size_t full = pending_.size() / (chunk_rows_ * row_bytes_);
  if (full >= threads_) writeChunks(full);
}

void DeflateChunkWriter::finish() {
  const size_t chunk_bytes = chunk_rows_ * row_bytes_;
  const size_t rows = pending_.size() / row_bytes_;
  const hsize_t total_rows = written_rows_ + rows;
  // A chunk is always stored whole; the tail of the last one is fill
  pending_.resize((pending_.size() + chunk_bytes - 1) / chunk_bytes *
                  chunk_bytes);
  writeChunks(pending_.size() / chunk_bytes);
  H5::DataSpace space = dataset_.getSpace();
  hsize_t dims = 0;
  space.getSimpleExtentDims(&dims);
  if (dims != total_rows) dataset_.extend(&total_rows);
}

void DeflateChunkWriter::writeChunks(size_t n_chunks) {
  const size_t chunk_bytes = chunk_rows_ * row_bytes_;
  std::vector<std::vector<unsigned char>> packed(n_chunks);
  std::vector<int> status(n_chunks, Z_OK);
  std::vector<std::thread> workers;
  const size_t n_workers = std::min(threads_, n_chunks);
  for (size_t w = 0; w < n_workers; ++w) {
    workers.emplace_back([&, w] {
      for (size_t c = w; c < n_chunks; c += n_workers) {
        uLongf size = compressBound(chunk_bytes);
        packed[c].resize(size);
        status[c] = compress2(packed[c].data(), &size,
                              pending_.data() + c * chunk_bytes, chunk_bytes,
                              kDeflateLevel);
        packed[c].resize(size);
      }
    });
  }
  for (auto& worker : workers) worker.join();

  for (size_t c = 0; c < n_chunks; ++c) {
    if (status[c] != Z_OK)
      throw std::runtime_error("Event merge: zlib failed with code " +
                               std::to_string(status[c]));
    const hsize_t offset = written_rows_;
    H5::DataSpace space = dataset_.getSpace();
    hsize_t dims = 0;
    space.getSimpleExtentDims(&dims);
    if (offset + chunk_rows_ > dims) {
      // Grows an extendible dataset; a fixed one already has its final size
      hsize_t max_dims = 0;
      space.getSimpleExtentDims(&dims, &max_dims);
      if (max_dims == H5S_UNLIMITED) {
        const hsize_t grown = offset + chunk_rows_;
        dataset_.extend(&grown);
      }
    }
    if (H5Dwrite_chunk(dataset_.getId(), H5P_DEFAULT, 0, &offset,
                       packed[c].size(), packed[c].data()) < 0)
      throw std::runtime_error("Event merge: could not write a chunk");
    written_rows_ += chunk_rows_;
  }
  pending_.erase(pending_.begin(), pending_.begin() + n_chunks * chunk_bytes);
}

}  // namespace event_merger_detail

void mergeEventFiles(const std::vector<std::string>& input_files,
                     const std::string& output_file) {
  std::cout << "\n=== Merging Event Files ===" << std::endl;
  std::cout << "Input files: " << input_files.size() << std::endl;
  std::cout << "Output file: " << output_file << std::endl;

  // A half-written merged file would pass for a complete one, so a failed merge
  // removes it. The rank files stay.
  try {
    H5::H5File out_file(output_file, H5F_ACC_TRUNC);
    out_file.createGroup("/events");
    out_file.createGroup("/lookups");

    event_merger_detail::mergeDatasetTemplate<InfectionEvent>(
        out_file, "/events/infections", input_files, event_schema::infection());
    event_merger_detail::mergeDatasetTemplate<SymptomChangeEvent>(
        out_file, "/events/symptom_changes", input_files,
        event_schema::symptomChange());
    event_merger_detail::mergeDatasetTemplate<DeathEvent>(
        out_file, "/events/deaths", input_files, event_schema::death());
    event_merger_detail::mergeDatasetTemplate<detail::HospitalAdmissionRecord>(
        out_file, "/events/hospital_admissions", input_files,
        event_schema::hospitalAdmission());
    event_merger_detail::mergeDatasetTemplate<ICUAdmissionEvent>(
        out_file, "/events/icu_admissions", input_files,
        event_schema::icuAdmission());
    event_merger_detail::mergeDatasetTemplate<detail::HospitalDischargeRecord>(
        out_file, "/events/hospital_discharges", input_files,
        event_schema::hospitalDischarge());
    event_merger_detail::mergeDatasetTemplate<VaccinationEvent>(
        out_file, "/events/vaccinations", input_files,
        event_schema::vaccination());
    event_merger_detail::mergeDatasetTemplate<RelationshipEvent>(
        out_file, "/events/relationships", input_files,
        event_schema::relationship());
    std::cout << "  Merged /events/relationships" << std::endl;
    event_merger_detail::mergeDatasetTemplate<CoordinatedEncounterEvent>(
        out_file, "/events/coordinated_encounters", input_files,
        event_schema::coordinatedEncounter());
    std::cout << "  Merged /events/coordinated_encounters" << std::endl;
    event_merger_detail::mergeDatasetTemplate<FollowEvent>(
        out_file, "/events/follows", input_files, event_schema::follow());
    std::cout << "  Merged /events/follows" << std::endl;
    event_merger_detail::mergeDatasetTemplate<TreatedPathEvent>(
        out_file, "/events/treated_paths", input_files,
        event_schema::treatedPath());
    std::cout << "  Merged /events/treated_paths" << std::endl;
    event_merger_detail::mergeDatasetTemplate<TestEvent>(
        out_file, "/events/tests", input_files, event_schema::test());
    std::cout << "  Merged /events/tests" << std::endl;
    event_merger_detail::mergeDatasetTemplate<DrugCourseEvent>(
        out_file, "/events/drug_courses", input_files,
        event_schema::drugCourse());
    std::cout << "  Merged /events/drug_courses" << std::endl;
    event_merger_detail::mergeDatasetTemplate<CampaignDayEvent>(
        out_file, "/events/campaign_days", input_files,
        event_schema::campaignDay());
    std::cout << "  Merged /events/campaign_days" << std::endl;

    event_merger_detail::mergePeopleLookup(out_file, input_files);
    event_merger_detail::mergeVenueLookup(out_file, input_files);
    event_merger_detail::mergePersonActivityLookup(out_file, input_files);
    event_merger_detail::mergePopulationSummary(out_file, input_files);
    event_merger_detail::mergeProfileAssignments(out_file, input_files);
    event_merger_detail::mergePopulationNetworks(out_file, input_files);

    // Copy metadata (registries) from the first input file. Without them the
    // merged ids cannot be decoded, so a failed copy fails the merge.
    if (!input_files.empty()) {
      event_merger_detail::withInputFile(
          input_files[0], [&](H5::H5File& first_file) {
            if (!event_merger_detail::pathExists(first_file, "/metadata"))
              return;
            if (H5Ocopy(first_file.getId(), "/metadata", out_file.getId(),
                        "/metadata", H5P_DEFAULT, H5P_DEFAULT) < 0)
              throw std::runtime_error(
                  "Event merge: could not copy /metadata from " +
                  input_files[0]);
            std::cout << "  Copied /metadata registries from " << input_files[0]
                      << std::endl;
          });
    }

    std::cout << "\nMerge complete!" << std::endl;
  } catch (const H5::Exception& e) {
    std::cerr << "Error writing merged file: " << e.getDetailMsg() << std::endl;
    std::filesystem::remove(output_file);
    throw std::runtime_error("Failed to write merged event file");
  } catch (...) {
    std::filesystem::remove(output_file);
    throw;
  }
}

namespace {

// Rows of every dataset under /events, /lookups and /metadata in `filename`,
// by full path. Throws if the file does not exist or is not HDF5.
std::map<std::string, hsize_t> datasetRowCounts(const std::string& filename) {
  if (!std::filesystem::exists(filename) || H5Fis_hdf5(filename.c_str()) <= 0)
    throw std::runtime_error("not an HDF5 file: " + filename);
  H5::H5File file(filename, H5F_ACC_RDONLY);
  std::map<std::string, hsize_t> row_counts;
  std::vector<std::string> groups_to_visit;
  for (const char* top : {"/events", "/lookups", "/metadata"})
    if (H5Lexists(file.getId(), top, H5P_DEFAULT) > 0)
      groups_to_visit.push_back(top);
  while (!groups_to_visit.empty()) {
    const std::string group_path = groups_to_visit.back();
    groups_to_visit.pop_back();
    H5::Group group = file.openGroup(group_path);
    for (hsize_t index = 0; index < group.getNumObjs(); ++index) {
      const std::string path = group_path + "/" + group.getObjnameByIdx(index);
      if (group.getObjTypeByIdx(index) == H5G_GROUP) {
        groups_to_visit.push_back(path);
      } else if (group.getObjTypeByIdx(index) == H5G_DATASET) {
        H5::DataSpace space = file.openDataSet(path).getSpace();
        hsize_t rows = 1;  // a scalar dataset holds one value
        if (space.getSimpleExtentNdims() > 0) {
          std::vector<hsize_t> dims(space.getSimpleExtentNdims());
          space.getSimpleExtentDims(dims.data());
          rows = dims[0];
        }
        row_counts[path] = rows;
      }
    }
  }
  return row_counts;
}

bool startsWith(const std::string& text, const std::string& prefix) {
  return text.compare(0, prefix.size(), prefix) == 0;
}

// How the merge builds a dataset, and so what the check expects of it.
enum class MergeKind { kConcatenated, kDeduplicated, kCopied };

MergeKind mergeKindOf(const std::string& path) {
  if (path == "/lookups/people" || path == "/lookups/venues" ||
      path == "/lookups/population_summary")
    return MergeKind::kDeduplicated;
  if (startsWith(path, "/events/") || path == "/lookups/person_activities" ||
      startsWith(path, "/lookups/profile_assignments/") ||
      startsWith(path, "/lookups/population_networks/"))
    return MergeKind::kConcatenated;
  return MergeKind::kCopied;
}

// The field the merge deduplicates a lookup's rows on.
const char* deduplicationKeyOf(const std::string& path) {
  return path == "/lookups/venues" ? "venue_id" : "person_id";
}

// Distinct keys across every input's copy of the deduplicated lookup at
// `path`: the rows the merge must keep. A rank file may repeat a key, as
// each flush appends the people it saw.
hsize_t countDistinctKeys(const std::vector<std::string>& input_files,
                          const std::string& path) {
  H5::CompType key_type(sizeof(int));
  key_type.insertMember(deduplicationKeyOf(path), 0, H5::PredType::NATIVE_INT);
  std::unordered_set<int> keys;
  for (const auto& input : input_files) {
    H5::H5File file(input, H5F_ACC_RDONLY);
    if (H5Lexists(file.getId(), "/lookups", H5P_DEFAULT) <= 0 ||
        H5Lexists(file.getId(), path.c_str(), H5P_DEFAULT) <= 0)
      continue;
    H5::DataSet dataset = file.openDataSet(path);
    std::vector<int> values(dataset.getSpace().getSimpleExtentNpoints());
    if (!values.empty()) dataset.read(values.data(), key_type);
    keys.insert(values.begin(), values.end());
  }
  return keys.size();
}

}  // namespace

bool mergedEventFileIsComplete(const std::vector<std::string>& input_files,
                               const std::string& merged_file) {
  try {
    std::map<std::string, hsize_t> input_rows;
    for (const auto& input : input_files)
      for (const auto& [path, rows] : datasetRowCounts(input))
        input_rows[path] += rows;

    const auto merged_rows = datasetRowCounts(merged_file);
    for (const auto& [path, rows] : input_rows) {
      const auto found = merged_rows.find(path);
      if (found == merged_rows.end()) {
        std::cerr << "Merged file lacks " << path << "." << std::endl;
        return false;
      }
      const hsize_t merged = found->second;
      bool matches = true;
      switch (mergeKindOf(path)) {
        case MergeKind::kConcatenated:
          matches = merged == rows;
          break;
        case MergeKind::kDeduplicated:
          matches = merged == countDistinctKeys(input_files, path);
          break;
        case MergeKind::kCopied:
          break;
      }
      if (!matches) {
        std::cerr << "Merged " << path << " has " << merged
                  << " rows; the inputs have " << rows << "." << std::endl;
        return false;
      }
    }
    return true;
  } catch (const std::exception& e) {
    std::cerr << "Could not check merged event file: " << e.what()
              << std::endl;
  } catch (const H5::Exception& e) {
    std::cerr << "Could not check merged event file: " << e.getDetailMsg()
              << std::endl;
  }
  return false;
}

}  // namespace june
