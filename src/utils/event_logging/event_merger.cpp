#include "utils/event_logging/event_merger.h"

#include <zlib.h>

#include <algorithm>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <thread>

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

    // Copy metadata (registries) from first input file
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
            std::cout << "  Copied /metadata registries from "
                      << input_files[0] << std::endl;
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

}  // namespace june
