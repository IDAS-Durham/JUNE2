#include "loaders/case_response_loader.h"

#include <yaml-cpp/yaml.h>

#include <algorithm>
#include <filesystem>
#include <iostream>
#include <set>
#include <stdexcept>

#include "loaders/config_loader_detail.h"
#include "loaders/disease_loader.h"

namespace june {
namespace CaseResponseLoader {

namespace {

using config_detail::readUnitInterval;
using config_detail::rejectUnknownKeys;

double requireDays(const YAML::Node& node, const std::string& key,
                   const std::string& where) {
  if (!node[key])
    throw std::runtime_error(where + ": missing required field '" + key + "'");
  return node[key].as<double>();
}

// Every disease key of a regimen block has to be the disease of the run, or
// the entry would be read by nobody.
void requireThisDisease(const YAML::Node& node, const Disease& disease,
                        const std::string& where) {
  if (!node) return;
  if (!node.IsMap())
    throw std::runtime_error(where + " must be a map keyed by disease");
  for (const auto& kv : node)
    if (kv.first.as<std::string>() != disease.getName())
      throw std::runtime_error(
          where + " names disease '" + kv.first.as<std::string>() +
          "' but this run's disease is '" + disease.getName() + "'");
}

// One number cuts every transmission mode. A map cuts the named modes.
std::vector<double> parseInfectiousness(const YAML::Node& node,
                                        const Disease& disease,
                                        const std::string& where) {
  std::vector<double> cut;
  if (!node) return cut;
  const int modes = disease.numModes();
  const std::string here = where + " infectiousness_efficacy";
  if (!node.IsMap()) {
    cut.assign(modes, readUnitInterval(node, here));
    return cut;
  }
  cut.assign(modes, 0.0);
  for (const auto& kv : node) {
    const std::string mode = kv.first.as<std::string>();
    int found = -1;
    for (int i = 0; i < modes; ++i)
      if (disease.getModeName(static_cast<uint8_t>(i)) == mode) found = i;
    if (found < 0) {
      std::string known;
      for (const auto& name : disease.getModeNames())
        known += (known.empty() ? "" : ", ") + name;
      throw std::runtime_error(
          here + " names transmission mode '" + mode +
          "', which this disease does not have. Known: " + known);
    }
    if (disease.getTransmissionParams().modes[found].type ==
        TransmissionModeType::CompartmentalUptake)
      throw std::runtime_error(here + " mode '" + mode +
                               "' is an uptake mode and has no person source "
                               "to cut");
    cut[found] = readUnitInterval(kv.second, here + " '" + mode + "'");
  }
  return cut;
}

}  // namespace

CaseResponseConfig load(const std::string& path, const Disease& disease) {
  if (!std::filesystem::exists(path))
    throw std::runtime_error("Case response file not found: " + path +
                             ". simulation.yaml's `case_response_file` must "
                             "point at an existing YAML, or be left out.");
  try {
    const YAML::Node root = YAML::LoadFile(path);
    CaseResponseConfig config;
    if (!root) return config;
    rejectUnknownKeys(root, {"drugs"}, "");

    // Drug names first, so compatible_with can point at any of them
    std::vector<std::string> names;
    if (root["drugs"])
      for (const auto& kv : root["drugs"])
        names.push_back(kv.first.as<std::string>());

    for (const auto& drug_kv : root["drugs"]) {
      const std::string drug_name = drug_kv.first.as<std::string>();
      const std::string drug_where = "drug '" + drug_name + "'";
      rejectUnknownKeys(drug_kv.second, {"regimens"}, drug_where + ": ");
      DrugSpec drug;
      drug.name = drug_name;
      const int drug_index = static_cast<int>(config.drugs.size());
      const YAML::Node& regimens = drug_kv.second["regimens"];
      if (!regimens || !regimens.IsMap() || regimens.size() == 0)
        throw std::runtime_error(drug_where + " needs 'regimens', a map");
      for (const auto& reg_kv : regimens) {
        Regimen r;
        r.name = reg_kv.first.as<std::string>();
        r.drug_index = drug_index;
        r.regimen_index = static_cast<int>(drug.regimens.size());
        const std::string where = drug_where + " regimen '" + r.name + "'";
        const YAML::Node& n = reg_kv.second;
        rejectUnknownKeys(
            n,
            {"days_to_onset", "days_to_effective", "days_to_waning",
             "days_to_finished", "infection_efficacy",
             "infectiousness_efficacy", "treated_paths", "compatible_with"},
            where + ": ");
        r.days_to_effective = requireDays(n, "days_to_effective", where);
        r.days_to_waning = requireDays(n, "days_to_waning", where);
        r.days_to_finished = requireDays(n, "days_to_finished", where);
        if (n["days_to_onset"])
          r.days_to_onset = n["days_to_onset"].as<double>();
        config_detail::checkMilestoneOrder(r.days_to_onset, r.days_to_effective,
                                           r.days_to_waning, r.days_to_finished,
                                           where);
        requireThisDisease(n["infection_efficacy"], disease,
                           where + " infection_efficacy");
        r.infection_efficacy = config_detail::parseEfficacies(
            n["infection_efficacy"], where + " infection_efficacy");
        r.infectiousness_cut =
            parseInfectiousness(n["infectiousness_efficacy"], disease, where);
        if (n["compatible_with"]) {
          for (const auto& c : n["compatible_with"]) {
            const std::string other = c.as<std::string>();
            const auto it = std::find(names.begin(), names.end(), other);
            if (it == names.end())
              throw std::runtime_error(where + " compatible_with names drug '" +
                                       other +
                                       "', which the file does not "
                                       "define");
            r.compatible_with.push_back(static_cast<int>(it - names.begin()));
          }
        }
        std::vector<TreatedRule> rules;
        requireThisDisease(n["treated_paths"], disease,
                           where + " treated_paths");
        if (n["treated_paths"] && n["treated_paths"][disease.getName()])
          rules = DiseaseLoader::parseTreatedPaths(
              n["treated_paths"][disease.getName()], disease,
              where + " treated_paths");
        drug.regimens.push_back(std::move(r));
        drug.treated_paths.push_back(std::move(rules));
      }
      config.drugs.push_back(std::move(drug));
    }
    return config;
  } catch (const std::exception& e) {
    throw std::runtime_error("Error loading case response file '" + path +
                             "': " + e.what());
  }
}

}  // namespace CaseResponseLoader

void DrugManager::printSummary(std::ostream& out) const {
  for (const auto& drug : config_.drugs) {
    for (const auto& r : drug.regimens)
      out << "[drug] " << drug.name << "/" << r.name << ": onset "
          << r.days_to_onset << ", effective " << r.days_to_effective
          << ", waning " << r.days_to_waning << ", finished "
          << r.days_to_finished << " days\n";
  }
  for (size_t a = 0; a < config_.drugs.size(); ++a)
    for (size_t b = 0; b < config_.drugs.size(); ++b) {
      if (a == b) continue;
      const auto lists = [&](size_t from, size_t to) {
        for (const auto& r : config_.drugs[from].regimens)
          if (std::find(r.compatible_with.begin(), r.compatible_with.end(),
                        static_cast<int>(to)) != r.compatible_with.end())
            return true;
        return false;
      };
      if (lists(a, b) && !lists(b, a))
        out << "[drug] " << config_.drugs[a].name << " lists "
            << config_.drugs[b].name << " as compatible but "
            << config_.drugs[b].name
            << " does not list it back, so they can never overlap\n";
    }
}

}  // namespace june
