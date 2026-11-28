#include "loaders/case_response_loader.h"

#include <yaml-cpp/yaml.h>

#include <algorithm>
#include <filesystem>
#include <iostream>
#include <map>
#include <set>
#include <stdexcept>

#include "loaders/config_loader_detail.h"
#include "loaders/disease_loader.h"
#include "loaders/policy_loader.h"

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

// A whole number of days, at least `lowest`
int readDays(const YAML::Node& node, const std::string& where, int lowest) {
  int value = 0;
  try {
    value = node.as<int>();
  } catch (const YAML::Exception&) {
    throw std::runtime_error(where + " must be a whole number of days, got '" +
                             YAML::Dump(node) + "'");
  }
  if (value < lowest)
    throw std::runtime_error(where + " must be at least " +
                             std::to_string(lowest) + ", got " +
                             std::to_string(value));
  return value;
}

// Read the `tests` block: a specificity, the days from sample to result and a
// sensitivity curve over days since infection with the shape of a vaccine dose.
void parseTests(const YAML::Node& node, CaseResponseConfig& config) {
  if (!node) return;
  if (!node.IsMap())
    throw std::runtime_error("tests must be a map keyed by test name");
  for (const auto& kv : node) {
    TestSpec t;
    t.name = kv.first.as<std::string>();
    const std::string where = "test '" + t.name + "'";
    for (const auto& other : config.tests)
      if (other.name == t.name)
        throw std::runtime_error(where + " is defined twice");
    rejectUnknownKeys(kv.second,
                      {"specificity", "result_days_after", "sensitivity"},
                      where + ": ");
    for (const char* required :
         {"specificity", "result_days_after", "sensitivity"})
      if (!kv.second[required])
        throw std::runtime_error(where + ": missing required field '" +
                                 required + "'");
    t.specificity =
        readUnitInterval(kv.second["specificity"], where + " specificity");
    t.result_days_after = readDays(kv.second["result_days_after"],
                                   where + " result_days_after", 0);
    const YAML::Node& s = kv.second["sensitivity"];
    const std::string curve = where + " sensitivity";
    rejectUnknownKeys(s,
                      {"peak", "days_to_onset", "days_to_effective",
                       "days_to_waning", "days_to_finished", "after_finished"},
                      curve + ": ");
    for (const char* required :
         {"peak", "days_to_effective", "days_to_waning", "days_to_finished"})
      if (!s[required])
        throw std::runtime_error(curve + ": missing required field '" +
                                 required + "'");
    t.peak = readUnitInterval(s["peak"], curve + " peak");
    if (s["after_finished"])
      t.after_finished =
          readUnitInterval(s["after_finished"], curve + " after_finished");
    t.days_to_effective = requireDays(s, "days_to_effective", curve);
    t.days_to_waning = requireDays(s, "days_to_waning", curve);
    t.days_to_finished = requireDays(s, "days_to_finished", curve);
    if (s["days_to_onset"]) t.days_to_onset = s["days_to_onset"].as<double>();
    config_detail::checkMilestoneOrder(t.days_to_onset, t.days_to_effective,
                                       t.days_to_waning, t.days_to_finished,
                                       curve);
    config.tests.push_back(std::move(t));
  }
}

// Read the `contact_categories` block. Only links the engine runs are accepted.
void parseContactCategories(const YAML::Node& node,
                            CaseResponseConfig& config) {
  if (!node) return;
  if (!node.IsMap())
    throw std::runtime_error(
        "contact_categories must be a map keyed by category name");
  for (const auto& kv : node) {
    ContactCategory category;
    category.name = kv.first.as<std::string>();
    const std::string where = "contact category '" + category.name + "'";
    for (const auto& other : config.contact_categories)
      if (other.name == category.name)
        throw std::runtime_error(where + " is defined twice");
    rejectUnknownKeys(kv.second, {"links"}, where + ": ");
    const YAML::Node& links = kv.second["links"];
    if (!links || !links.IsSequence() || links.size() == 0)
      throw std::runtime_error(where +
                               " needs 'links', a list of at least one");
    for (const auto& link : links) {
      rejectUnknownKeys(link,
                        {"shared_venue", "max_group_size", "venue_types",
                         "network", "coordinated_encounters", "lookback_days"},
                        where + " link: ");
      const int kinds = (link["shared_venue"] ? 1 : 0) +
                        (link["network"] ? 1 : 0) +
                        (link["coordinated_encounters"] ? 1 : 0);
      if (kinds != 1)
        throw std::runtime_error(
            where +
            " link needs exactly one of 'shared_venue' (an activity name), "
            "'network' (a network name) or 'coordinated_encounters' (a list "
            "of encounter names)");
      const auto refuse = [&](const char* key, const char* kind) {
        if (link[key])
          throw std::runtime_error(where + " link: '" + key +
                                   "' belongs to a " + kind + " link only");
      };
      ContactLink parsed;
      if (link["network"]) {
        if (!link["network"].IsScalar())
          throw std::runtime_error(where +
                                   " link 'network' must be a network name");
        refuse("max_group_size", "shared_venue");
        refuse("venue_types", "shared_venue");
        refuse("lookback_days", "coordinated_encounters");
        parsed.kind = ContactLink::Network;
        parsed.network = link["network"].Scalar();
        category.links.push_back(std::move(parsed));
        continue;
      }
      if (link["coordinated_encounters"]) {
        const YAML::Node& types = link["coordinated_encounters"];
        if (!types.IsSequence() || types.size() == 0)
          throw std::runtime_error(
              where +
              " link 'coordinated_encounters' must be a list of at least one "
              "encounter name");
        refuse("max_group_size", "shared_venue");
        refuse("venue_types", "shared_venue");
        parsed.kind = ContactLink::Encounters;
        for (const auto& type : types)
          parsed.encounter_types.push_back(type.as<std::string>());
        if (!link["lookback_days"])
          throw std::runtime_error(
              where + " link 'coordinated_encounters' needs 'lookback_days'");
        try {
          parsed.lookback_days = link["lookback_days"].as<int>();
        } catch (const YAML::Exception&) {
          parsed.lookback_days = 0;
        }
        if (parsed.lookback_days < 1)
          throw std::runtime_error(
              where + " link lookback_days must be a whole number, at least 1");
        category.links.push_back(std::move(parsed));
        continue;
      }
      refuse("lookback_days", "coordinated_encounters");
      if (!link["shared_venue"].IsScalar())
        throw std::runtime_error(
            where + " link needs 'shared_venue', an activity name");
      parsed.activity = link["shared_venue"].Scalar();
      // A shared venue is only a contact list if it is small enough to offer
      // to everyone in it, so the author states how large one may be
      if (!link["max_group_size"])
        throw std::runtime_error(where + " link needs 'max_group_size'");
      try {
        parsed.max_group_size = link["max_group_size"].as<int>();
      } catch (const YAML::Exception&) {
        parsed.max_group_size = 0;
      }
      if (parsed.max_group_size < 1)
        throw std::runtime_error(
            where + " link max_group_size must be a whole number, at least 1");
      if (link["venue_types"]) {
        if (!link["venue_types"].IsSequence() ||
            link["venue_types"].size() == 0)
          throw std::runtime_error(where +
                                   " link venue_types must be a list of at "
                                   "least one venue type");
        for (const auto& type : link["venue_types"])
          parsed.venue_types.push_back(type.as<std::string>());
      }
      category.links.push_back(std::move(parsed));
    }
    config.contact_categories.push_back(std::move(category));
  }
}

// Read the `responses` block. Only the parts the engine runs are accepted: a
// key for something not built yet is an error and not a silent no-op.
void parseResponses(const YAML::Node& node, CaseResponseConfig& config,
                    const Disease& disease,
                    const std::filesystem::path& yaml_dir) {
  if (!node) return;
  if (!node.IsMap())
    throw std::runtime_error("responses must be a map keyed by response name");
  // The tags some Trajectory passes through
  std::set<std::string> in_some_trajectory;
  for (const auto& trajectory : disease.getTrajectories())
    for (const auto& stage : trajectory.stages)
      in_some_trajectory.insert(stage.symptom_tag);

  std::map<int, std::string> priorities;
  std::vector<std::pair<int, std::vector<std::string>>> requested_names;
  int responses_seen = 0;
  for (const auto& kv : node) {
    ResponseSpec r;
    r.name = kv.first.as<std::string>();
    const std::string where = "response '" + r.name + "'";
    for (const auto& earlier : config.responses)
      if (earlier.name == r.name)
        throw std::runtime_error(where + " is defined twice");
    const YAML::Node& n = kv.second;
    rejectUnknownKeys(n,
                      {"when", "subjects", "gates", "action", "priority",
                       "cooldown_days", "trace_if_dead", "active_when"},
                      where + ": ");
    for (const char* required :
         {"when", "subjects", "action", "priority", "cooldown_days"})
      if (!n[required])
        throw std::runtime_error(where + ": missing required field '" +
                                 required + "'");

    // when: enters, test_positive, or every_days
    const YAML::Node& when = n["when"];
    rejectUnknownKeys(when, {"enters", "test_positive", "every_days"},
                      where + " when: ");
    if (static_cast<int>(when["enters"].IsDefined()) +
            static_cast<int>(when["test_positive"].IsDefined()) +
            static_cast<int>(when["every_days"].IsDefined()) !=
        1)
      throw std::runtime_error(where +
                               " when needs exactly one of 'enters', "
                               "'test_positive' and 'every_days'");
    if (when["every_days"]) {
      const YAML::Node& every = when["every_days"];
      if (!every.IsMap())
        throw std::runtime_error(
            where +
            " when every_days must be a map with 'period' (days) and "
            "optionally 'same_day'");
      rejectUnknownKeys(every, {"period", "same_day"},
                        where + " when every_days: ");
      if (!every["period"])
        throw std::runtime_error(where +
                                 " when every_days needs 'period', the days "
                                 "between one turn and the next");
      r.every_days = readDays(every["period"], where + " every_days period", 1);
      if (every["same_day"]) {
        try {
          r.same_day = every["same_day"].as<bool>();
        } catch (const YAML::Exception&) {
          throw std::runtime_error(
              where + " every_days same_day must be true or false");
        }
      }
    }
    if (when["test_positive"]) {
      const YAML::Node& positive = when["test_positive"];
      r.on_test_positive = true;
      rejectUnknownKeys(positive, {"requested_by"},
                        where + " when test_positive: ");
      const YAML::Node& by = positive["requested_by"];
      if (!by)
        throw std::runtime_error(
            where +
            " when test_positive needs 'requested_by': a list of the "
            "responses whose tests count, or the word any. Leaving it out "
            "would let any test start this response");
      if (by.IsScalar() && by.Scalar() == "any") {
        r.requested_by_any = true;
      } else if (by.IsSequence() && by.size() > 0) {
        std::vector<std::string> names;
        for (const auto& name : by) names.push_back(name.as<std::string>());
        requested_names.push_back({responses_seen, std::move(names)});
      } else {
        throw std::runtime_error(
            where +
            " requested_by must be a list of response names, or the word any");
      }
    } else if (when["enters"]) {
      if (!when["enters"].IsSequence() || when["enters"].size() == 0)
        throw std::runtime_error(
            where + " when needs 'enters', a list of at least one stage");
      for (const auto& tag_node : when["enters"]) {
        const std::string tag = tag_node.as<std::string>();
        const SymptomTag* found = disease.findSymptomTag(tag);
        if (!found)
          throw std::runtime_error(where + " enters '" + tag +
                                   "' is not a stage of disease '" +
                                   disease.getName() + "'");
        if (!in_some_trajectory.count(tag))
          throw std::runtime_error(where + " enters '" + tag +
                                   "' is in no Trajectory of disease '" +
                                   disease.getName() + "', so it never fires");
        r.enters.push_back(found->id);
      }
    }

    // subjects: self, or a map naming a contact category
    const YAML::Node& subjects = n["subjects"];
    if (subjects.IsMap() && subjects["group"]) {
      rejectUnknownKeys(subjects, {"group"}, where + " subjects: ");
      const YAML::Node& group = subjects["group"];
      if (!group.IsMap())
        throw std::runtime_error(
            where +
            " subjects group must be a map with optional 'selection' and "
            "'exclude' (group: {} is everyone)");
      rejectUnknownKeys(group, {"selection", "exclude"},
                        where + " subjects group: ");
      try {
        config_detail::parseSelectionCriteria(group["selection"], r.selection);
        config_detail::parseSelectionCriteria(group["exclude"], r.exclude);
      } catch (const std::exception& e) {
        throw std::runtime_error(where + " subjects group: " + e.what());
      }
      r.group = true;
    } else if (subjects.IsMap()) {
      rejectUnknownKeys(
          subjects,
          {"contacts", "selection", "exclude", "lookback_from", "if_no_onset"},
          where + " subjects: ");
      if (!subjects["contacts"] || !subjects["contacts"].IsScalar())
        throw std::runtime_error(where +
                                 " subjects needs 'contacts', the name of a "
                                 "contact category");
      const std::string category = subjects["contacts"].Scalar();
      for (size_t c = 0; c < config.contact_categories.size(); ++c)
        if (config.contact_categories[c].name == category)
          r.contact_category = static_cast<int>(c);
      if (r.contact_category < 0)
        throw std::runtime_error(where + " subjects name contact category '" +
                                 category +
                                 "', which the file does not define");
      try {
        config_detail::parseSelectionCriteria(subjects["selection"],
                                              r.selection);
        config_detail::parseSelectionCriteria(subjects["exclude"], r.exclude);
      } catch (const std::exception& e) {
        throw std::runtime_error(where +
                                 " subjects selection or exclude: " + e.what());
      }
      if (subjects["lookback_from"]) {
        if (subjects["lookback_from"].Scalar() != "onset")
          throw std::runtime_error(where + " subjects lookback_from '" +
                                   subjects["lookback_from"].Scalar() +
                                   "' is not one the engine knows. Known: "
                                   "onset");
        if (!subjects["if_no_onset"])
          throw std::runtime_error(
              where +
              " subjects lookback_from: onset needs 'if_no_onset', "
              "sample_day or response_day, for a person with no onset");
        r.lookback_onset = true;
        const std::string fallback = subjects["if_no_onset"].Scalar();
        if (fallback == "sample_day") {
          if (!r.on_test_positive)
            throw std::runtime_error(
                where +
                " subjects if_no_onset 'sample_day': a response that fires "
                "on entering a stage has no sample. Use response_day");
          r.if_no_onset = IfNoOnset::SampleDay;
        } else if (fallback == "response_day") {
          r.if_no_onset = IfNoOnset::ResponseDay;
        } else {
          throw std::runtime_error(where + " subjects if_no_onset '" +
                                   fallback +
                                   "' is not one the engine knows. Known: "
                                   "sample_day, response_day");
        }
      } else if (subjects["if_no_onset"]) {
        throw std::runtime_error(where +
                                 " subjects has 'if_no_onset' without "
                                 "'lookback_from'");
      }
    } else if (!subjects.IsScalar() || subjects.Scalar() != "self") {
      throw std::runtime_error(where + " subjects '" + YAML::Dump(subjects) +
                               "' must be 'self', a map with 'contacts' or a "
                               "map with 'group'");
    }
    if (r.every_days > 0 && !r.group)
      throw std::runtime_error(
          where +
          " fires on every_days, so its subjects must be a 'group' (the people "
          "matching a filter), not 'self' or contacts");
    if (r.group && r.every_days == 0)
      throw std::runtime_error(
          where +
          " has subjects 'group', which only a response that fires on "
          "every_days can use");
    if (n["active_when"]) {
      if (!n["active_when"].IsMap())
        throw std::runtime_error(
            where +
            " active_when must be a trigger map, such as {metric: name, "
            "activate_at: 5, deactivate_at: 2}");
      r.active_when_yaml = YAML::Dump(n["active_when"]);
    }
    if (n["trace_if_dead"]) {
      try {
        r.trace_if_dead = n["trace_if_dead"].as<bool>();
      } catch (const YAML::Exception&) {
        throw std::runtime_error(where +
                                 " trace_if_dead must be true or false");
      }
      if (r.trace_if_dead && !r.on_test_positive)
        throw std::runtime_error(
            where +
            " has trace_if_dead, which only a test_positive response "
            "can use");
      if (r.trace_if_dead && r.contact_category < 0)
        throw std::runtime_error(
            where +
            " has trace_if_dead but its subjects are 'self': a dead "
            "person has nothing to trace");
    }

    // gates
    if (n["gates"]) {
      if (!n["gates"].IsSequence())
        throw std::runtime_error(where + " gates must be a list");
      int number = 0;
      for (const auto& gate_node : n["gates"]) {
        const std::string gate_where =
            where + " gate " + std::to_string(++number);
        rejectUnknownKeys(gate_node, {"probability", "days_after"},
                          gate_where + ": ");
        ResponseGate gate;
        if (gate_node["probability"])
          gate.probability = config_detail::parseUptake(
              gate_node["probability"], gate_where + " probability", yaml_dir);
        if (gate_node["days_after"])
          gate.days_after =
              readDays(gate_node["days_after"], gate_where + " days_after", 0);
        r.gates.push_back(std::move(gate));
      }
    }

    // action: give_drug, or request_test
    const YAML::Node& action = n["action"];
    rejectUnknownKeys(action, {"give_drug", "request_test"},
                      where + " action: ");
    if (action["give_drug"].IsDefined() == action["request_test"].IsDefined())
      throw std::runtime_error(
          where +
          " action needs exactly one of 'give_drug' and 'request_test'");
    if (action["request_test"]) {
      const YAML::Node& request = action["request_test"];
      rejectUnknownKeys(request, {"test"}, where + " request_test: ");
      if (!request["test"] || !request["test"].IsScalar())
        throw std::runtime_error(where + " request_test needs 'test'");
      const std::string test_name = request["test"].Scalar();
      for (size_t t = 0; t < config.tests.size(); ++t)
        if (config.tests[t].name == test_name)
          r.test_index = static_cast<int>(t);
      if (r.test_index < 0)
        throw std::runtime_error(where + " requests test '" + test_name +
                                 "', which the file does not define");
    } else {
      const YAML::Node& give = action["give_drug"];
      rejectUnknownKeys(give, {"drug", "regimen", "max_wait_days"},
                        where + " give_drug: ");
      for (const char* required : {"drug", "regimen"})
        if (!give[required])
          throw std::runtime_error(where + " give_drug needs '" + required +
                                   "'");
      const std::string drug_name = give["drug"].as<std::string>();
      const std::string regimen_name = give["regimen"].as<std::string>();
      for (size_t d = 0; d < config.drugs.size(); ++d) {
        if (config.drugs[d].name != drug_name) continue;
        r.drug_index = static_cast<int>(d);
        for (size_t k = 0; k < config.drugs[d].regimens.size(); ++k)
          if (config.drugs[d].regimens[k].name == regimen_name)
            r.regimen_index = static_cast<int>(k);
      }
      if (r.drug_index < 0)
        throw std::runtime_error(where + " gives drug '" + drug_name +
                                 "', which the file does not define");
      if (r.regimen_index < 0)
        throw std::runtime_error(where + " gives drug '" + drug_name +
                                 "' regimen '" + regimen_name +
                                 "', which the drug does not have");
    }

    if (r.drug_index >= 0) {
      const YAML::Node& wait = action["give_drug"]["max_wait_days"];
      const DrugSpec& drug = config.drugs[static_cast<size_t>(r.drug_index)];
      if (drug.stock && !wait)
        throw std::runtime_error(where + " gives drug '" + drug.name +
                                 "', which has a stock, so give_drug needs "
                                 "'max_wait_days' (0 drops a request at once)");
      if (!drug.stock && wait)
        throw std::runtime_error(where + " sets max_wait_days, but drug '" +
                                 drug.name + "' has no stock to wait for");
      if (wait) r.max_wait_days = readDays(wait, where + " max_wait_days", 0);
    }
    r.priority = readDays(n["priority"], where + " priority", 0);
    r.cooldown_days = readDays(n["cooldown_days"], where + " cooldown_days", 0);
    const auto taken = priorities.emplace(r.priority, r.name);
    if (!taken.second)
      throw std::runtime_error(where + " has priority " +
                               std::to_string(r.priority) + ", the same as '" +
                               taken.first->second +
                               "'. Priorities must differ, so the order never "
                               "depends on a name");
    config.responses.push_back(std::move(r));
    ++responses_seen;
  }

  // requested_by names are resolved once every response is known. A response
  // that requests no test can never have one counted.
  for (auto& [index, names] : requested_names) {
    ResponseSpec& r = config.responses[static_cast<size_t>(index)];
    for (const std::string& name : names) {
      int found = -1;
      for (size_t k = 0; k < config.responses.size(); ++k)
        if (config.responses[k].name == name) found = static_cast<int>(k);
      if (found < 0)
        throw std::runtime_error("response '" + r.name +
                                 "' requested_by names '" + name +
                                 "', which is not a response of the file");
      if (config.responses[static_cast<size_t>(found)].test_index < 0)
        throw std::runtime_error(
            "response '" + r.name + "' requested_by names '" + name +
            "', which does not request a test, so none of its tests exist");
      r.requested_by.push_back(found);
    }
  }
}
// Turn each stock's list of response names into indices. Every response that
// gives the drug must be listed, once, and no other response may be.
void resolveStockPriority(
    CaseResponseConfig& config,
    const std::map<std::string, std::vector<std::string>>& names) {
  for (size_t d = 0; d < config.drugs.size(); ++d) {
    DrugSpec& drug = config.drugs[d];
    if (!drug.stock) continue;
    const std::string where = "drug '" + drug.name + "' stock priority";
    const auto listed = names.find(drug.name);
    if (listed == names.end()) throw std::runtime_error(where + " is missing");
    for (const std::string& name : listed->second) {
      int found = -1;
      for (size_t r = 0; r < config.responses.size(); ++r)
        if (config.responses[r].name == name) found = static_cast<int>(r);
      if (found < 0)
        throw std::runtime_error(where + " names '" + name +
                                 "', which is not a response of the file");
      if (config.responses[static_cast<size_t>(found)].drug_index !=
          static_cast<int>(d))
        throw std::runtime_error(where + " names '" + name +
                                 "', which does not give this drug");
      if (std::find(drug.stock->priority.begin(), drug.stock->priority.end(),
                    found) != drug.stock->priority.end())
        throw std::runtime_error(where + " names '" + name + "' twice");
      drug.stock->priority.push_back(found);
    }
    for (size_t r = 0; r < config.responses.size(); ++r)
      if (config.responses[r].drug_index == static_cast<int>(d) &&
          std::find(drug.stock->priority.begin(), drug.stock->priority.end(),
                    static_cast<int>(r)) == drug.stock->priority.end())
        throw std::runtime_error(
            where + " leaves out response '" + config.responses[r].name +
            "', which gives the drug. Every response that gives a drug with a "
            "stock must be listed");
  }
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
    rejectUnknownKeys(root,
                      {"drugs", "tests", "contact_categories",
                       "contact_history_days", "responses"},
                      "");

    // The responses each stock lists, resolved once the responses are known
    std::map<std::string, std::vector<std::string>> stock_priority;
    // Drug names first, so compatible_with can point at any of them
    std::vector<std::string> names;
    if (root["drugs"])
      for (const auto& kv : root["drugs"])
        names.push_back(kv.first.as<std::string>());

    for (const auto& drug_kv : root["drugs"]) {
      const std::string drug_name = drug_kv.first.as<std::string>();
      const std::string drug_where = "drug '" + drug_name + "'";
      // A regimen is named "drug/regimen" where one name is needed, so a slash
      // in either would make two different pairs the same name
      if (drug_name.find('/') != std::string::npos)
        throw std::runtime_error(drug_where + " holds a '/' in its name");
      for (const auto& earlier : config.drugs)
        if (earlier.name == drug_name)
          throw std::runtime_error(drug_where + " is defined twice");
      rejectUnknownKeys(drug_kv.second, {"regimens", "stock"},
                        drug_where + ": ");
      DrugSpec drug;
      drug.name = drug_name;
      if (drug_kv.second["stock"]) {
        const YAML::Node& n = drug_kv.second["stock"];
        const std::string where = drug_where + " stock";
        rejectUnknownKeys(n, {"initial", "resupply", "priority"}, where + ": ");
        for (const char* required : {"initial", "priority"})
          if (!n[required])
            throw std::runtime_error(where + " needs '" + required + "'");
        DrugStock stock;
        stock.initial = readDays(n["initial"], where + " initial", 0);
        if (n["resupply"]) {
          rejectUnknownKeys(n["resupply"], {"courses", "per_days"},
                            where + " resupply: ");
          for (const char* required : {"courses", "per_days"})
            if (!n["resupply"][required])
              throw std::runtime_error(where + " resupply needs '" + required +
                                       "'");
          stock.resupply_courses = readDays(n["resupply"]["courses"],
                                            where + " resupply courses", 1);
          stock.resupply_every_days = readDays(n["resupply"]["per_days"],
                                               where + " resupply per_days", 1);
        }
        if (!n["priority"].IsSequence())
          throw std::runtime_error(
              where + " priority must be a list of response names");
        for (const auto& name : n["priority"])
          stock_priority[drug_name].push_back(name.as<std::string>());
        drug.stock = stock;
      }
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
        if (r.name.find('/') != std::string::npos)
          throw std::runtime_error(where + " holds a '/' in its name");
        for (const auto& earlier : drug.regimens)
          if (earlier.name == r.name)
            throw std::runtime_error(where + " is defined twice");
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
    parseTests(root["tests"], config);
    parseContactCategories(root["contact_categories"], config);
    if (root["contact_history_days"]) {
      try {
        config.contact_history_days = root["contact_history_days"].as<int>();
      } catch (const YAML::Exception&) {
        config.contact_history_days = 0;
      }
      if (config.contact_history_days < 1)
        throw std::runtime_error(
            "contact_history_days must be a whole number of days, at least 1");
    }
    parseResponses(root["responses"], config, disease,
                   std::filesystem::path(path).parent_path());
    resolveStockPriority(config, stock_priority);
    return config;
  } catch (const std::exception& e) {
    throw std::runtime_error("Error loading case response file '" + path +
                             "': " + e.what());
  }
}

void resolveActiveWhen(CaseResponseConfig& config, ObservedMetrics& metrics) {
  for (ResponseSpec& r : config.responses) {
    if (r.active_when_yaml.empty()) continue;
    const std::string label = "response '" + r.name + "' active_when";
    PolicyTrigger trigger = PolicyLoader::loadTriggerBlock(
        YAML::Load(r.active_when_yaml), metrics, label);
    if (trigger.voluntary())
      throw std::runtime_error(
          label +
          ": a response reads the threshold form (metric, activate_at and "
          "the fields that go with it), not the 'response' form");
    if (trigger.perUnit())
      throw std::runtime_error(
          label + ": metric '" + trigger.metric +
          "' is counted per venue, and a response switches for the whole "
          "world. Use a metric with scope world");
    metrics.require(trigger.metric);
    r.active_when = std::move(trigger);
  }
}

}  // namespace CaseResponseLoader

void DrugManager::printSummary(std::ostream& out,
                               const Disease& disease) const {
  // The stages some Trajectory passes through, in the order of the tags
  std::vector<uint16_t> stages;
  for (const auto& trajectory : disease.getTrajectories())
    for (const auto& stage : trajectory.stages) {
      const uint16_t id = disease.getSymptomId(stage.symptom_tag);
      if (std::find(stages.begin(), stages.end(), id) == stages.end())
        stages.push_back(id);
    }
  std::sort(stages.begin(), stages.end());
  for (const auto& drug : config_.drugs) {
    for (size_t k = 0; k < drug.regimens.size(); ++k) {
      const Regimen& r = drug.regimens[k];
      out << "[drug] " << drug.name << "/" << r.name << ": onset "
          << r.days_to_onset << ", effective " << r.days_to_effective
          << ", waning " << r.days_to_waning << ", finished "
          << r.days_to_finished << " days\n";
      std::string with, without;
      for (const uint16_t id : stages) {
        const bool has = std::any_of(
            drug.treated_paths[k].begin(), drug.treated_paths[k].end(),
            [&](const TreatedRule& rule) { return rule.if_in == id; });
        std::string& list = has ? with : without;
        list += (list.empty() ? "" : ", ") + disease.getSymptomName(id);
      }
      out << "[drug]   treated path rule for: "
          << (with.empty() ? "no stage" : with)
          << "; no rule for: " << (without.empty() ? "no stage" : without)
          << "\n";
    }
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
