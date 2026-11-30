#pragma once

#include <filesystem>
#include <initializer_list>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

#include "core/config.h"
#include "epidemiology/vaccine.h"

// Forward-declare YAML::Node to keep yaml-cpp out of the public include
// surface. Only TUs that actually parse YAML need the full header.
namespace YAML {
class Node;
}  // namespace YAML

namespace june {
namespace config_detail {

class MalformedSelectionError : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

// Parse a YAML sequence of `{property, operator, value}` entries into a
// vector of SelectionCriterion. Scalar values use the shared bool -> int ->
// double -> string dispatch; sequence values are validated by the loader's
// local sequence parser.
// Shared by schedule, activity preferences, vaccination, encounters, and
// policy loading.
void parseSelectionCriteria(const YAML::Node& selection_node,
                            std::vector<SelectionCriterion>& out);

// Throws on the first key of `node` that is not one of `fields`, naming it and
// listing the ones that are. `within` says where the key was found when `where`
// does not already.
void rejectUnknownKeys(const YAML::Node& node,
                       std::initializer_list<const char*> fields,
                       const std::string& where,
                       const std::string& within = "");

// The same check for a list of fields only known at run time, such as the day
// type names a schedule file declares.
void rejectUnknownKeysAmong(const YAML::Node& node,
                            const std::vector<std::string>& fields,
                            const std::string& where,
                            const std::string& within = "");

// An efficacy or a probability, so it has to be from 0 to 1. `where` names the
// value in the error.
double readUnitInterval(const YAML::Node& node, const std::string& where);

// Throws unless 0 <= onset <= effective <= waning <= finished, naming the two
// fields that are out of order. `where` names the dose or course.
void checkMilestoneOrder(double onset, double effective, double waning,
                         double finished, const std::string& where);

// An efficacy node: a number for every age, or a map of "min-max" age bands to
// numbers, per disease. Used by vaccine doses and drug regimens.
std::unordered_map<std::string, std::vector<AgeEfficacy>> parseEfficacies(
    const YAML::Node& node, const std::string& where);

// The uptake of a tier or a response: a number for everyone, a list of rows, or
// a CSV file. A relative file is taken as given, else relative to `yaml_dir`.
UptakeTable parseUptake(const YAML::Node& node, const std::string& where,
                        const std::filesystem::path& yaml_dir);

}  // namespace config_detail
}  // namespace june
