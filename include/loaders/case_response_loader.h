#pragma once

#include <string>

#include "epidemiology/disease.h"
#include "epidemiology/drug_manager.h"
#include "epidemiology/observed_metrics.h"

namespace june {
namespace CaseResponseLoader {

// Read the case response file. Every name is checked against `disease` and
// against the file itself, and a key the engine does not read is an error.
CaseResponseConfig load(const std::string& path, const Disease& disease);

// Read each response's active_when against the declared metrics and mark the
// metrics it reads as active. Call after the metrics are resolved and before
// anything is counted. Throws, naming the response, on a metric that was not
// declared or a trigger form a response cannot use.
void resolveActiveWhen(CaseResponseConfig& config, ObservedMetrics& metrics);

}  // namespace CaseResponseLoader
}  // namespace june
