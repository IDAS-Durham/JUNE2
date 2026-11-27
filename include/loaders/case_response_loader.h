#pragma once

#include <string>

#include "epidemiology/disease.h"
#include "epidemiology/drug_manager.h"

namespace june {
namespace CaseResponseLoader {

// Read the case response file. Every name is checked against `disease` and
// against the file itself, and a key the engine does not read is an error.
CaseResponseConfig load(const std::string& path, const Disease& disease);

}  // namespace CaseResponseLoader
}  // namespace june
