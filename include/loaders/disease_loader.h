#pragma once

#include <string>
#include <vector>

#include "epidemiology/disease.h"

namespace YAML {
class Node;
}  // namespace YAML

namespace june {

// =============================================================================
// Disease Configuration Loader
// =============================================================================

namespace DiseaseLoader {
// Load disease from YAML config with trajectories and CSV outcome rates.
// When verbose is true, a [DEBUG] line is printed for each PDF-based curve
// (gamma, lognormal, beta) showing the old peak value and the
// max_infectiousness value required to preserve previous infectiousness
// magnitudes.
Disease loadFromYAML(const std::string& yaml_path, bool verbose = false,
                     std::vector<std::string>* referenced_paths = nullptr);

// Read a regimen's treated paths for `disease`: a list of rules, each
// {if_in, probability, then}. Every stage name is looked up with a lookup that
// throws on an unknown one. Throws unless: no if_in is listed twice, every
// if_in is in some Trajectory, probability is 0 to 1, every non-last step has
// a completion_time, and each path ends in exactly one recovered or fatality
// stage, as its last step. `where` names the regimen for the messages.
std::vector<TreatedRule> parseTreatedPaths(const YAML::Node& node,
                                           const Disease& disease,
                                           const std::string& where);

// Load outcome rates from filter-column CSV
OutcomeRates loadOutcomeRatesFromCSV(const std::string& csv_path);
}  // namespace DiseaseLoader

}  // namespace june
