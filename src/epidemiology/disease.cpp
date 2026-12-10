#include "epidemiology/disease.h"

#include <algorithm>
#include <cmath>
#include <iostream>
#include <stdexcept>
#include <unordered_set>

#include "epidemiology/trajectory/stage_curve_integral.h"
#include "epidemiology/transmission/infection_context.h"
#include "utils/filtering.h"
#ifdef USE_MPI
#include <mpi.h>
#endif
#include <sstream>

#include "utils/random.h"

namespace june {

// =============================================================================
// OutcomeRates Implementation
// =============================================================================

double OutcomeRates::getRate(const Person& person, const WorldState* world,
                             const std::string& outcome,
                             const InfectionContext& ctx) const {
  for (const auto& row : rows) {
    if (filtering::matchesCriteria(person, world, row.criteria, ctx)) {
      auto it = row.probabilities.find(outcome);
      return (it != row.probabilities.end()) ? it->second : 0.0;
    }
  }
  return 0.0;
}

std::string formatUnmatchedTrajectoryWarning(const std::string& disease_name,
                                             uint64_t unmatched_count) {
  if (unmatched_count == 0) return "";
  return "[WARNING] trajectory selection (" + disease_name +
         "): " + std::to_string(unmatched_count) +
         " infection(s) matched no outcome row with a non-zero rate; they "
         "took the first trajectory. Add a default row (blank filters) to the "
         "outcome table.\n";
}

size_t requireKnownName(const std::string& name,
                        const std::vector<std::string>& known_names,
                        const std::string& message_prefix) {
  auto it = std::find(known_names.begin(), known_names.end(), name);
  if (it != known_names.end()) {
    return static_cast<size_t>(it - known_names.begin());
  }
  std::string known_list;
  for (const std::string& known : known_names) {
    known_list += (known_list.empty() ? "" : ", ") + known;
  }
  throw std::runtime_error(
      message_prefix + " '" + name +
      "' is not one this disease defines. Known: " + known_list);
}

// Throw unless every value `criterion` names is one of `known_names`.
static void requireKnownContextValue(
    const SelectionCriterion& criterion,
    const std::vector<std::string>& known_names, const std::string& row_label) {
  // A non-string value gets a placeholder no disease defines, so it throws.
  const std::string* value = std::get_if<std::string>(&criterion.value);
  requireKnownName(value ? *value : std::string("<not a single name>"),
                   known_names, row_label + ": " + criterion.property_path);
}

std::vector<std::string> OutcomeRates::resolve(
    const WorldState& world, const std::vector<std::string>& symptom_names,
    const std::vector<std::string>& mode_names) {
  std::vector<std::string> absent;
  for (size_t i = 0; i < rows.size(); ++i) {
    const std::string row_label =
        "disease outcome rates row " + std::to_string(i);
    for (auto& c : rows[i].criteria) {
      if (filtering::isInfectionContextCriterion(c)) {
        const std::vector<std::string>& known_names =
            c.property_path == "infector_symptom"    ? symptom_names
            : c.property_path == "transmission_mode" ? mode_names
                                                     : infectionSourceNames();
        requireKnownContextValue(c, known_names, row_label);
        continue;
      }
      c.allow_absent_geo_units = true;
      c.resolveOrThrow(world, row_label);
      for (const std::string& name : c.absentGeoUnitNames()) {
        absent.push_back("row " + std::to_string(i) +
                         ": no geographical unit named '" + name + "'");
      }
    }
  }
  return absent;
}

std::vector<std::string> OutcomeRates::resolve(const WorldState& world) {
  std::vector<std::string> absent;
  for (size_t i = 0; i < rows.size(); ++i) {
    const std::string row_label =
        "disease outcome rates row " + std::to_string(i);
    for (auto& c : rows[i].criteria) {
      // A standalone OutcomeRates has no disease registries with which to
      // validate context names. Keep the historical world-only behavior; the
      // Disease::resolve wrapper uses the strict overload above.
      if (filtering::isInfectionContextCriterion(c)) continue;
      c.allow_absent_geo_units = true;
      c.resolveOrThrow(world, row_label);
      for (const std::string& name : c.absentGeoUnitNames()) {
        absent.push_back("row " + std::to_string(i) +
                         ": no geographical unit named '" + name + "'");
      }
    }
  }
  return absent;
}

// =============================================================================
// Disease Implementation
// =============================================================================

Disease::Disease(const std::string& name,
                 const std::vector<SymptomTag>& symptom_tags,
                 const DiseaseStageSettings& stage_settings,
                 const std::vector<TrajectoryDefinition>& trajectories,
                 const OutcomeRates& outcome_rates,
                 const TransmissionParams& transmission_params)
    : name_(name),
      symptom_tags_(symptom_tags),
      stage_settings_(stage_settings),
      trajectories_(trajectories),
      outcome_rates_(outcome_rates),
      transmission_params_(transmission_params) {
  // Build lookup maps and ID name mapping
  id_to_name_.resize(symptom_tags_.size());
  for (const auto& tag : symptom_tags_) {
    symptom_tag_map_[tag.name] = tag;
    if (tag.id < id_to_name_.size()) {
      id_to_name_[tag.id] = tag.name;
    }
  }

  // Ensure at least one mode is always defined.
  if (transmission_params_.modes.empty()) {
    TransmissionMode default_mode;
    default_mode.name = "default";
    default_mode.symptom_curves = transmission_params_.symptom_id_curves;
    transmission_params_.modes.push_back(std::move(default_mode));
  }
}

const std::string& Disease::getModeName(uint8_t index) const {
  const auto& modes = transmission_params_.modes;
  if (index < modes.size()) return modes[index].name;
  static const std::string empty;
  return empty;
}

int Disease::numModes() const {
  return static_cast<int>(transmission_params_.modes.size());
}

std::vector<std::string> Disease::getModeNames() const {
  std::vector<std::string> mode_names;
  for (const auto& mode : transmission_params_.modes) {
    mode_names.push_back(mode.name);
  }
  return mode_names;
}

uint16_t Disease::getSymptomId(const std::string& name) const {
  auto it = symptom_tag_map_.find(name);
  if (it == symptom_tag_map_.end()) {
    static std::unordered_set<std::string> warned_names;
    if (warned_names.find(name) == warned_names.end()) {
      warned_names.insert(name);
      std::cerr << "[WARNING] getSymptomId: unrecognized symptom name '" << name
                << "' -> returning 0 (recovered). "
                << "Check trajectory symptom_tag names match symptom_tags "
                   "definitions."
                << std::endl;
    }
    return 0;
  }
  return it->second.id;
}

const std::string& Disease::getSymptomName(uint16_t id) const {
  if (id < id_to_name_.size()) {
    return id_to_name_[id];
  }
  static const std::string unknown = "unknown";
  return unknown;
}

const SymptomTag* Disease::findSymptomTag(const std::string& name) const {
  auto it = symptom_tag_map_.find(name);
  if (it != symptom_tag_map_.end()) {
    return &it->second;
  }
  return nullptr;
}

bool Disease::isInCategory(const std::string& symptom_name,
                           const std::vector<std::string>& category) const {
  return std::find(category.begin(), category.end(), symptom_name) !=
         category.end();
}

bool Disease::isFatalStage(const std::string& symptom_name) const {
  return isInCategory(symptom_name, stage_settings_.fatality_stages);
}

bool Disease::isRecoveredStage(const std::string& symptom_name) const {
  return isInCategory(symptom_name, stage_settings_.recovered_stages);
}

bool Disease::isHospitalisedStage(const std::string& symptom_name) const {
  return isInCategory(symptom_name, stage_settings_.hospitalised_stages);
}

bool Disease::isICUStage(const std::string& symptom_name) const {
  return isInCategory(symptom_name, stage_settings_.intensive_care_stages);
}

double Disease::evaluateStageDrivenInfectiousness(int mode_index,
                                                  uint16_t symptom_id,
                                                  float time_in_stage) const {
  if (transmission_params_.mode != InfectiousnessMode::STAGE_DRIVEN) {
    static bool warned = false;
    if (!warned) {
      std::cerr << "[WARNING] evaluateStageDrivenInfectiousness called on a "
                   "TRAJECTORY_DRIVEN disease. "
                << "Cross-rank visitor infectiousness will be zero. Use "
                   "STAGE_DRIVEN for multi-rank multi-mode simulations.\n";
      warned = true;
    }
    return 0.0;
  }

  const auto& modes = transmission_params_.modes;
  int safe_mode = mode_index;
  if (mode_index < 0 || mode_index >= (int)modes.size()) {
    safe_mode = 0;
    static int mode_clamp_count = 0;
    if (mode_clamp_count < 10) {
      std::cerr << "[WARNING] evaluateStageDrivenInfectiousness: mode_index="
                << mode_index << " out of range (modes.size()=" << modes.size()
                << ") -> clamped to 0" << std::endl;
      mode_clamp_count++;
    }
  }
  const auto& curves = modes.empty() ? transmission_params_.symptom_id_curves
                                     : modes[safe_mode].symptom_curves;

  if (symptom_id >= curves.size() || !curves[symptom_id]) {
    static int missing_curve_count = 0;
    if (missing_curve_count < 20) {
      std::cerr << "[WARNING] evaluateStageDrivenInfectiousness: no curve for"
                << " mode=" << safe_mode << " ("
                << (safe_mode < (int)modes.size() ? modes[safe_mode].name : "?")
                << ")"
                << " symptom_id=" << symptom_id << " ("
                << getSymptomName(symptom_id) << ")"
                << " -> returning 0.0" << std::endl;
      missing_curve_count++;
      if (missing_curve_count == 20)
        std::cerr << "[WARNING] (suppressing further missing curve warnings in "
                     "evaluateStageDrivenInfectiousness)"
                  << std::endl;
    }
    return 0.0;
  }
  return curves[symptom_id]->evaluate(static_cast<double>(time_in_stage));
}

// =============================================================================
// Infection Implementation
// =============================================================================

Infection::Infection(const Disease* disease, double infection_time,
                     const Person* person, uint64_t random_seed,
                     const TransmissionRecord& transmission,
                     const WorldState* world, const std::string& venue_type,
                     int venue_id, const std::string& trajectory_key_override,
                     const std::string& start_symptom_override,
                     double already_infected_days)
    : disease_(disease), infection_time_(infection_time) {
  SplitMix64 rng(random_seed);

  // Sample transmission parameters only for TRAJECTORY_DRIVEN mode
  if (disease_->getTransmissionParams().mode ==
      InfectiousnessMode::TRAJECTORY_DRIVEN) {
    sampleTransmissionParameters(rng);
  }

  // Generate trajectory
  trajectory_ = generateTrajectoryFromRates(
      rng, person, world, transmission, venue_type, venue_id,
      trajectory_key_override, start_symptom_override);
  trajectory_.already_infected_days = already_infected_days;

  if (disease_->getTransmissionParams().mode ==
          InfectiousnessMode::TRAJECTORY_DRIVEN &&
      trajectory_.transitions.size() >= 2) {
    uint16_t exposed_id = disease_->getSymptomId("exposed");
    if (trajectory_.transitions[0].second == exposed_id) {
      double time_to_symptoms_onset =
          trajectory_.transitions[1].first - infection_time_;
      transmission_shift_ += time_to_symptoms_onset;
    }

    // Scale max_infectiousness by the trajectory's infectiousness_factor
    // (original JUNE: self.norm *= _modify_infectiousness_for_symptoms).
    // Applied once at creation, not per-timestep.
    max_infectiousness_ *= trajectory_.infectiousness_factor;
  }
}

TreatedPathResult Infection::applyTreatedPath(
    const std::vector<TreatedRule>& rules, double boundary, uint64_t key,
    int& rule_index, uint8_t moment, int* outcome) {
  rule_index = -1;
  if (outcome) *outcome = -1;
  auto& transitions = trajectory_.transitions;
  // The stage the person is in: the last transition at or before the boundary
  size_t current = 0;
  for (size_t i = 0; i < transitions.size() && transitions[i].first <= boundary;
       ++i)
    current = i;
  if (transitions.empty() || current + 1 >= transitions.size())
    return TreatedPathResult::NoFuture;

  const uint16_t stage = transitions[current].second;
  // Which time the drawn Trajectory enters this stage, or 0 when the person is
  // no longer on it as drawn (a treated path changed it). A seed's later start
  // drops leading stages, so the transitions are the Trajectory's tail.
  int occurrence = 0;
  if (trajectory_.trajectory_index >= 0) {
    const auto& stages =
        disease_->getTrajectories()[trajectory_.trajectory_index].stages;
    const size_t offset = stages.size() - transitions.size();
    bool as_drawn = stages.size() >= transitions.size();
    for (size_t i = 0; as_drawn && i < transitions.size(); ++i)
      as_drawn = disease_->getSymptomId(stages[offset + i].symptom_tag) ==
                 transitions[i].second;
    for (size_t i = 0; as_drawn && i <= offset + current; ++i)
      occurrence += disease_->getSymptomId(stages[i].symptom_tag) == stage;
  }
  // Of the rules that match, one for this path wins, then one for this moment
  int best = -1;
  for (size_t r = 0; r < rules.size(); ++r) {
    const TreatedRule& rule = rules[r];
    if (rule.if_in != stage) continue;
    if (rule.at >= 0 && rule.at != moment) continue;
    if (rule.on_path >= 0 && (rule.on_path != trajectory_.trajectory_index ||
                              rule.occurrence != occurrence))
      continue;
    const int score = (rule.on_path >= 0) * 2 + (rule.at >= 0);
    if (score > best) best = score, rule_index = static_cast<int>(r);
  }
  if (rule_index < 0) return TreatedPathResult::NoRule;

  // One draw picks the branch: the first whose running total passes it
  const TreatedRule& rule = rules[rule_index];
  SplitMix64 draw(mix_seed(key, 1));
  const double u = uniform01(draw);
  const TreatedOutcome* chosen = nullptr;
  double total = 0.0;
  for (size_t o = 0; o < rule.outcomes.size() && !chosen; ++o) {
    total += rule.outcomes[o].probability;
    if (u < total) {
      chosen = &rule.outcomes[o];
      if (outcome) *outcome = static_cast<int>(o);
    }
  }
  if (!chosen) return TreatedPathResult::NotDrawn;

  // Keep up to the current stage; the next stage's start is where it ends
  const double stage_end = transitions[current + 1].first;
  transitions.resize(current + 1);
  if (trajectory_.onset_index > static_cast<int>(current))
    trajectory_.onset_index = -1;  // the marked stage will not be lived
  SplitMix64 durations(mix_seed(key, 2));
  double start = stage_end;
  for (size_t k = 0; k < chosen->then.size(); ++k) {
    transitions.push_back({start, chosen->then[k].symptom_id});
    if (k + 1 < chosen->then.size())
      start +=
          sampleFromDistribution(*chosen->then[k].completion_time, durations);
  }
  last_checked_time_ = -1.0;  // the stage cache described the old path
  return TreatedPathResult::Applied;
}

std::unique_ptr<Infection> Infection::fromCheckpoint(
    const Disease* disease, double infection_time,
    const InfectionTrajectory& trajectory, double max_infectiousness,
    double transmission_shape, double transmission_rate,
    double transmission_shift, double last_checked_time,
    uint16_t cached_symptom_id, double cached_symptom_start_time) {
  // Bypass the sampling constructor entirely; restore every
  // behaviour-defining field verbatim so the resumed run is bit-identical.
  std::unique_ptr<Infection> inf(new Infection(disease, RestoreTag{}));
  inf->infection_time_ = infection_time;
  inf->trajectory_ = trajectory;
  inf->max_infectiousness_ = max_infectiousness;
  inf->transmission_shape_ = transmission_shape;
  inf->transmission_rate_ = transmission_rate;
  inf->transmission_shift_ = transmission_shift;
  inf->last_checked_time_ = last_checked_time;
  inf->cached_symptom_id_ = cached_symptom_id;
  inf->cached_symptom_start_time_ = cached_symptom_start_time;
  return inf;
}

std::string Infection::getCurrentSymptom(double current_time) const {
  uint16_t id = trajectory_.getCurrentSymptomId(current_time);
  return disease_->getSymptomName(id);
}

bool Infection::isSymptomatic(double current_time) const {
  uint16_t id = trajectory_.getCurrentSymptomId(current_time);
  const std::string& current_symptom = disease_->getSymptomName(id);

  if (current_symptom == "healthy" || current_symptom == "exposed" ||
      current_symptom == "asymptomatic") {
    return false;
  }
  if (disease_->isRecoveredStage(current_symptom)) return false;
  if (disease_->isFatalStage(current_symptom)) return false;

  return true;
}

bool Infection::isRecovered(double current_time) const {
  uint16_t id = trajectory_.getCurrentSymptomId(current_time);
  return disease_->isRecoveredStage(disease_->getSymptomName(id));
}

bool Infection::isDead(double current_time) const {
  uint16_t id = trajectory_.getCurrentSymptomId(current_time);
  return disease_->isFatalStage(disease_->getSymptomName(id));
}

double Infection::sampleFromDistribution(const DistributionParams& dist,
                                         SplitMix64& rng) {
  if (dist.type == "constant") {
    return dist.params.at("value");
  } else if (dist.type == "normal") {
    double loc = dist.params.count("loc") ? dist.params.at("loc") : 0.0;
    double scale = dist.params.count("scale") ? dist.params.at("scale") : 1.0;
    if (!std::isfinite(loc) || !std::isfinite(scale))
      throw std::runtime_error(
          "normal distribution needs a finite loc and scale");
    return std::max(0.0, loc + scale * normal01(rng));
  } else if (dist.type == "lognormal") {
    double s = dist.params.at("s");
    double loc = dist.params.at("loc");
    double scale = dist.params.at("scale");
    return lognormal(rng, loc, scale, s);
  } else if (dist.type == "beta") {
    double a = dist.params.at("a");
    double b = dist.params.at("b");
    double loc = dist.params.at("loc");
    double scale = dist.params.at("scale");

    // Beta distribution from two gamma draws
    return loc + scale * beta(rng, a, b);
  } else if (dist.type == "exponweib") {
    double a = dist.params.at("a");
    double c = dist.params.at("c");
    double loc = dist.params.at("loc");
    double scale = dist.params.at("scale");

    if (!(a > 0.0) || !(c > 0.0) || !(scale > 0.0) || !std::isfinite(loc))
      throw std::runtime_error(
          "exponweib distribution needs a, c and scale above 0 and a finite "
          "loc");

    // Inverse of the CDF (1 - exp(-z^c))^a with z = (x - loc) / scale. The
    // expm1 form stays finite when u^(1/a) rounds up to 1.
    double u = uniform01(rng);
    double z = std::pow(-std::log(-std::expm1(std::log(u) / a)), 1.0 / c);
    return loc + scale * z;
  } else if (dist.type == "gamma") {
    double shape = dist.params.at("shape");
    double scale = dist.params.at("scale");
    double loc = dist.params.count("loc") ? dist.params.at("loc") : 0.0;
    return loc + gamma(rng, shape, scale);
  }

  // An unset parameter (shape, rate, shift) has an empty type and means 0.
  // Any other type that is not handled above is a config error.
  if (!dist.type.empty())
    throw std::runtime_error("Unknown distribution type '" + dist.type + "'");
  return 0.0;
}

void Infection::buildTransitionsFromStages(InfectionTrajectory& traj,
                                           const TrajectoryDefinition& traj_def,
                                           const std::string& start_target,
                                           SplitMix64& rng) {
  int start_stage_idx = 0;
  if (!start_target.empty()) {
    for (int s = 0; s < (int)traj_def.stages.size(); ++s) {
      if (traj_def.stages[s].symptom_tag == start_target) {
        start_stage_idx = s;
        break;
      }
    }
    // A start the path does not have would place the person at its first
    // stage without a word
    if (traj_def.stages[start_stage_idx].symptom_tag != start_target)
      throw std::runtime_error("trajectory '" + traj_def.selection_key +
                               "' has no stage '" + start_target +
                               "', so a person cannot start there");
  }
  double current_time = infection_time_;
  for (int s = start_stage_idx; s < (int)traj_def.stages.size(); ++s) {
    const auto& stage = traj_def.stages[s];
    if (stage.onset && traj.onset_index < 0)
      traj.onset_index = static_cast<int16_t>(s - start_stage_idx);
    traj.transitions.push_back(
        {current_time, disease_->getSymptomId(stage.symptom_tag)});
    current_time += sampleFromDistribution(stage.completion_time, rng);
  }
}

std::pair<std::vector<double>, double> Infection::gatherTrajectoryRates(
    const Person& person, const WorldState* world,
    const InfectionContext& ctx) const {
  const auto& trajectories = disease_->getTrajectories();
  const auto& outcome_rates = disease_->getOutcomeRates();
  std::vector<double> rates;
  rates.reserve(trajectories.size());
  double total = 0.0;
  for (const auto& traj_def : trajectories) {
    double rate = 0.0;
    if (traj_def.probability.has_value()) {
      rate = traj_def.probability.value();
    } else if (!traj_def.selection_key.empty()) {
      rate = outcome_rates.getRate(person, world, traj_def.selection_key, ctx);
    }
    rates.push_back(rate);
    total += rate;
  }
  if (total > 1.0001) {
    for (double& r : rates) r /= total;
    total = 1.0;
  }
  return {std::move(rates), total};
}

int Infection::sampleTrajectoryIndex(const std::vector<double>& rates,
                                     double total_rate, SplitMix64& rng) {
  if (total_rate <= 0.0) return 0;
  double rand_val = uniform01(rng);
  double cumulative = 0.0;
  for (size_t i = 0; i < rates.size(); ++i) {
    cumulative += rates[i];
    if (rand_val <= cumulative) {
      return static_cast<int>(i);
    }
  }
  return 0;
}

void Infection::applyVaccineEfficacyShift(std::vector<double>& rates,
                                          const Person& person,
                                          double infection_time,
                                          double total_rate) const {
  if (!person.vaccine_trajectory || total_rate <= 0.0) return;
  double ve_symptoms = person.vaccine_trajectory->getEfficacy(
      infection_time, disease_->getName(), person.age, true);
  if (ve_symptoms <= 0.0) return;

  const auto& trajectories = disease_->getTrajectories();
  size_t safe_idx = 0;
  double min_severity = trajectories[0].severity;
  for (size_t i = 1; i < trajectories.size(); ++i) {
    if (trajectories[i].severity < min_severity) {
      min_severity = trajectories[i].severity;
      safe_idx = i;
    }
  }

  double total_shifted = 0.0;
  for (size_t i = 0; i < trajectories.size(); ++i) {
    if (i == safe_idx) continue;
    if (trajectories[i].severity > min_severity) {
      double shift = rates[i] * ve_symptoms;
      rates[i] -= shift;
      total_shifted += shift;
    }
  }
  rates[safe_idx] += total_shifted;
}

std::optional<InfectionTrajectory> Infection::tryBuildForcedTrajectory(
    const std::string& key, const std::string& start_symptom_override,
    SplitMix64& rng) {
  const auto& trajectories = disease_->getTrajectories();
  for (size_t i = 0; i < trajectories.size(); ++i) {
    const auto& traj_def = trajectories[i];
    if (traj_def.selection_key == key) {
      InfectionTrajectory traj;
      traj.infection_time = infection_time_;
      traj.trajectory_index = static_cast<int32_t>(i);
      // A start stated by the caller wins over the Trajectory's own, as it
      // does for a path drawn from the rates
      buildTransitionsFromStages(traj, traj_def,
                                 !start_symptom_override.empty()
                                     ? start_symptom_override
                                     : traj_def.start_stage.value_or(""),
                                 rng);
      traj.infectiousness_factor = traj_def.infectiousness_factor;
      return traj;
    }
  }
  return std::nullopt;
}

InfectionTrajectory Infection::generateTrajectoryFromRates(
    SplitMix64& rng, const Person* person, const WorldState* world,
    const TransmissionRecord& transmission, const std::string& venue_type,
    int venue_id, const std::string& trajectory_key_override,
    const std::string& start_symptom_override) {
  if (!person)
    throw std::runtime_error(
        "Infection for disease '" + disease_->getName() +
        "' was built with no person, so no path can be chosen for it");

  InfectionTrajectory traj;
  traj.infection_time = infection_time_;

  const auto& trajectories = disease_->getTrajectories();
  if (trajectories.empty())
    throw std::runtime_error("disease '" + disease_->getName() +
                             "' defines no Trajectories, so an infection "
                             "has no path to follow");

  if (!trajectory_key_override.empty()) {
    if (auto forced = tryBuildForcedTrajectory(trajectory_key_override,
                                               start_symptom_override, rng)) {
      return std::move(*forced);
    }
    std::string known;
    for (const auto& t : trajectories)
      known += (known.empty() ? "" : ", ") + t.selection_key;
    throw std::runtime_error("trajectory_key '" + trajectory_key_override +
                             "' names no Trajectory of disease '" +
                             disease_->getName() + "'. Known: " + known);
  }

  InfectionContext infection_ctx =
      buildInfectionContext(transmission, *disease_);
  auto [trajectory_rates, total_rate] =
      gatherTrajectoryRates(*person, world, infection_ctx);
  applyVaccineEfficacyShift(trajectory_rates, *person, traj.infection_time,
                            total_rate);
  if (total_rate <= 0.0) disease_->countUnmatchedTrajectorySelection();
  int selected_idx = sampleTrajectoryIndex(trajectory_rates, total_rate, rng);

  const auto& final_def = trajectories[selected_idx];
  traj.infectiousness_factor = final_def.infectiousness_factor;
  traj.trajectory_index = selected_idx;
  // start_symptom_override (from seeding) takes priority over the trajectory's
  // start_stage field.
  const std::string start_target = !start_symptom_override.empty()
                                       ? start_symptom_override
                                       : final_def.start_stage.value_or("");
  buildTransitionsFromStages(traj, final_def, start_target, rng);
  return traj;
}

void Infection::sampleTransmissionParameters(SplitMix64& rng) {
  const auto& trans_params = disease_->getTransmissionParams();

  // Sample max_infectiousness
  max_infectiousness_ =
      sampleFromDistribution(trans_params.max_infectiousness, rng);

  // Sample shape
  transmission_shape_ = sampleFromDistribution(trans_params.shape, rng);

  // Sample rate
  transmission_rate_ = sampleFromDistribution(trans_params.rate, rng);

  // Sample shift
  transmission_shift_ = sampleFromDistribution(trans_params.shift, rng);
}

double Infection::evaluateTransmissionProfile(double x) const {
  const auto& trans_params = disease_->getTransmissionParams();

  if (trans_params.type == "gamma") {
    // Gamma PDF: f(x; k, θ) = (1 / (Γ(k) * θ^k)) * x^(k-1) * e^(-x/θ)
    // Where k = shape, θ = 1/rate (scale parameter)
    double shape = transmission_shape_;
    double rate = transmission_rate_;

    if (x <= 0.0) return 0.0;
    double scale = 1.0 / rate;

    // Use log-space to avoid numerical overflow
    double log_pdf = (shape - 1.0) * std::log(x) - x / scale -
                     shape * std::log(scale) - std::lgamma(shape);
    return std::exp(log_pdf);
  }

  // Default or unknown type fallback
  return 1.0;
}

void Infection::cacheCurrentSymptom(double lookup_time, uint16_t& symptom_id,
                                    double& stage_start_time) const {
  if (lookup_time == last_checked_time_) {
    symptom_id = cached_symptom_id_;
    stage_start_time = cached_symptom_start_time_;
    return;
  }
  symptom_id = 0;
  stage_start_time = infection_time_;
  for (const auto& trans : trajectory_.transitions) {
    if (lookup_time >= trans.first) {
      stage_start_time = trans.first;
      symptom_id = trans.second;
    } else {
      break;
    }
  }
  last_checked_time_ = lookup_time;
  cached_symptom_id_ = symptom_id;
  cached_symptom_start_time_ = stage_start_time;
}

double Infection::getInfectiousness(double current_time) const {
  const auto& trans_params = disease_->getTransmissionParams();

  // MODE 1: TRAJECTORY-DRIVEN
  if (trans_params.mode == InfectiousnessMode::TRAJECTORY_DRIVEN) {
    // Time since infection
    double time_since_infection = current_time - infection_time_;

    // Apply shift
    double shifted_time = time_since_infection - transmission_shift_;

    // If we're before the shift, not yet infectious
    if (shifted_time <= 0.0) {
      return 0.0;
    }

    // Evaluate distribution profile at shifted time (e.g. Gamma PDF)
    double profile_value = evaluateTransmissionProfile(shifted_time);

    // Scale by max infectiousness (already includes infectiousness_factor
    // from the selected trajectory, applied once at infection creation)
    return max_infectiousness_ * profile_value;
  }

  // MODE 2: STAGE-DRIVEN
  uint16_t current_symptom_id = 0;
  double stage_start_time = infection_time_;
  cacheCurrentSymptom(current_time, current_symptom_id, stage_start_time);

  // Evaluate curve for the specific symptom stage
  if (current_symptom_id < trans_params.symptom_id_curves.size()) {
    const auto& curve = trans_params.symptom_id_curves[current_symptom_id];
    if (curve) {
      double time_in_stage = current_time - stage_start_time;
      return curve->evaluate(time_in_stage) * trajectory_.infectiousness_factor;
    }
  }

  return 0.0;
}

double Infection::getInfectiousness(int mode_index, double current_time) const {
  const auto& trans_params = disease_->getTransmissionParams();

  // TRAJECTORY-DRIVEN: per-mode not supported; return scalar infectiousness for
  // all modes.
  if (trans_params.mode == InfectiousnessMode::TRAJECTORY_DRIVEN) {
    return getInfectiousness(current_time);
  }

  // STAGE-DRIVEN: use mode-specific curve.
  const auto& modes = trans_params.modes;
  int safe_mode = mode_index;
  if (mode_index < 0 || mode_index >= (int)modes.size()) {
    safe_mode = 0;
    static int mode_clamp_count2 = 0;
    if (mode_clamp_count2 < 10) {
      std::cerr << "[WARNING] getInfectiousness(mode): mode_index="
                << mode_index << " out of range (modes.size()=" << modes.size()
                << ") -> clamped to 0" << std::endl;
      mode_clamp_count2++;
    }
  }
  const auto& curves = modes.empty() ? trans_params.symptom_id_curves
                                     : modes[safe_mode].symptom_curves;

  uint16_t current_symptom_id = 0;
  double stage_start_time = infection_time_;
  cacheCurrentSymptom(current_time, current_symptom_id, stage_start_time);

  if (current_symptom_id >= curves.size() || !curves[current_symptom_id]) {
    static int missing_curve_count2 = 0;
    if (missing_curve_count2 < 20) {
      std::cerr << "[WARNING] getInfectiousness(mode): no curve for"
                << " mode=" << safe_mode << " ("
                << (safe_mode < (int)modes.size() ? modes[safe_mode].name : "?")
                << ")"
                << " symptom_id=" << current_symptom_id << " ("
                << disease_->getSymptomName(current_symptom_id) << ")"
                << " -> returning 0.0" << std::endl;
      missing_curve_count2++;
      if (missing_curve_count2 == 20)
        std::cerr << "[WARNING] (suppressing further missing curve warnings in "
                     "getInfectiousness)"
                  << std::endl;
    }
    return 0.0;
  }
  double t_in_stage = current_time - stage_start_time;
  return curves[current_symptom_id]->evaluate(t_in_stage) *
         trajectory_.infectiousness_factor;
}

double Infection::getIntegratedInfectiousness(int mode_index, double t0,
                                              double t1) const {
  const auto& trans_params = disease_->getTransmissionParams();

  // TRAJECTORY-DRIVEN: no per-stage curve; use point-eval midpoint fallback.
  // The profile ignores stage, so a Person recovered or dead at t0 is zeroed
  // explicitly.
  if (trans_params.mode == InfectiousnessMode::TRAJECTORY_DRIVEN) {
    if (isRecovered(t0) || isDead(t0)) return 0.0;
    return getInfectiousness(mode_index, 0.5 * (t0 + t1)) * (t1 - t0) * 24.0;
  }

  // STAGE-DRIVEN: integrate the mode's curves, split at stage transitions.
  const auto& modes = trans_params.modes;
  int safe_mode =
      (mode_index >= 0 && mode_index < (int)modes.size()) ? mode_index : 0;
  const auto& curves = modes.empty() ? trans_params.symptom_id_curves
                                     : modes[safe_mode].symptom_curves;
  return integrateStageCurves(curves, trajectory_, t0, t1);
}

double Infection::getFomiteDepositRate(int fomite_mode_index,
                                       double current_time) const {
  const auto& trans_params = disease_->getTransmissionParams();
  const auto& modes = trans_params.modes;
  if (fomite_mode_index < 0 || fomite_mode_index >= (int)modes.size())
    return 0.0;
  if (modes[fomite_mode_index].type != TransmissionModeType::Fomite) return 0.0;
  const auto& cfg = std::get<FomiteConfig>(modes[fomite_mode_index].config);

  uint16_t current_symptom_id = 0;
  double stage_start_time = infection_time_;
  cacheCurrentSymptom(current_time, current_symptom_id, stage_start_time);

  if (current_symptom_id >= cfg.deposition_by_symptom.size()) return 0.0;
  const auto& curve = cfg.deposition_by_symptom[current_symptom_id];
  if (!curve) return 0.0;
  return curve->evaluate(current_time - stage_start_time) *
         trajectory_.infectiousness_factor;
}

double Infection::getIntegratedFomiteDeposition(int fomite_mode_index,
                                                double t0, double t1) const {
  const auto& trans_params = disease_->getTransmissionParams();
  const auto& modes = trans_params.modes;
  if (fomite_mode_index < 0 || fomite_mode_index >= (int)modes.size())
    return 0.0;
  if (modes[fomite_mode_index].type != TransmissionModeType::Fomite) return 0.0;
  const auto& cfg = std::get<FomiteConfig>(modes[fomite_mode_index].config);

  return integrateStageCurves(cfg.deposition_by_symptom, trajectory_, t0, t1);
}

}  // namespace june
