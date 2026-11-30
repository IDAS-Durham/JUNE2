#pragma once

#include <algorithm>
#include <optional>
#include <ostream>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

#include "core/types.h"
#include "epidemiology/disease.h"
#include "epidemiology/drug_course.h"
#include "epidemiology/response.h"

namespace june {

// An optional stockpile of one drug, shared by every response that gives it.
// Unspent courses carry over. `priority` lists every response that gives the
// drug (indices), served strictly in that order.
struct DrugStock {
  int64_t initial = 0;
  int64_t resupply_courses = 0;  // 0 when the pile is never refilled
  int resupply_every_days = 0;
  std::vector<int> priority;
};

// One drug as the case response file names it: its regimens and, per regimen,
// what a treated person does next.
struct DrugSpec {
  std::string name;
  std::vector<Regimen> regimens;
  std::vector<std::vector<TreatedRule>> treated_paths;  // parallel to regimens
  std::optional<DrugStock> stock;  // none means the supply is unlimited
};

struct CaseResponseConfig {
  std::vector<DrugSpec> drugs;
  std::vector<TestSpec> tests;
  std::vector<ContactCategory> contact_categories;
  std::vector<ResponseSpec> responses;
  // Days of encounters the Contact window keeps, 0 when the file leaves it out.
  // It may only raise the least the responses need.
  int contact_history_days = 0;
};

// Holds the drugs of a run and who is on a course. A course is a pointer into
// the config, so the manager must stay where it is once courses exist.
class DrugManager {
 public:
  explicit DrugManager(CaseResponseConfig config)
      : config_(std::move(config)) {}
  DrugManager(const DrugManager&) = delete;
  DrugManager& operator=(const DrugManager&) = delete;

  const CaseResponseConfig& config() const { return config_; }
  // The runner resolves the responses' gate tables against the world
  CaseResponseConfig& config() { return config_; }

  // The regimen `regimen` of drug `drug`; throws on a name it does not have.
  const Regimen& findRegimen(const std::string& drug,
                             const std::string& regimen) const {
    for (const auto& d : config_.drugs) {
      if (d.name != drug) continue;
      for (const auto& r : d.regimens)
        if (r.name == regimen) return r;
      throw std::runtime_error("drug '" + drug + "' has no regimen '" +
                               regimen + "'");
    }
    throw std::runtime_error("no drug named '" + drug + "'");
  }

  // Index of the named test; throws on a name it does not have.
  int findTest(const std::string& name) const {
    for (size_t t = 0; t < config_.tests.size(); ++t)
      if (config_.tests[t].name == name) return static_cast<int>(t);
    throw std::runtime_error("no test named '" + name + "'");
  }

  // May a course of `regimen` start on `day`? Not while a course of the same
  // drug is active. A course of another drug may run beside it only if each
  // regimen lists the other's drug.
  bool canStart(const Person& person, const Regimen& regimen,
                double day) const {
    if (!person.drug_courses) return true;
    const auto lists = [](const Regimen& r, int drug) {
      return std::find(r.compatible_with.begin(), r.compatible_with.end(),
                       drug) != r.compatible_with.end();
    };
    for (const auto& c : person.drug_courses->courses) {
      if (c.finishedAt(day)) continue;
      const Regimen& other = *c.regimen;
      if (other.drug_index == regimen.drug_index) return false;
      if (!lists(regimen, other.drug_index) ||
          !lists(other, regimen.drug_index))
        return false;
    }
    return true;
  }

  // Start a course on `day` if the person may take it. False when blocked.
  bool startCourse(Person& person, const Regimen& regimen, double day,
                   int priority = 0) {
    if (!canStart(person, regimen, day)) return false;
    addCourse(person, regimen, day, priority);
    dirty_ = true;
    return true;
  }

  // Put a course on a person without the compatibility check: a checkpoint
  // restore, where it was already allowed.
  void addCourse(Person& person, const Regimen& regimen, double day,
                 int priority = 0) {
    if (!person.drug_courses)
      person.drug_courses = std::make_unique<DrugCourses>();
    // A course that has finished has nothing left to say
    auto& courses = person.drug_courses->courses;
    courses.erase(
        std::remove_if(courses.begin(), courses.end(),
                       [&](const DrugCourse& c) { return c.finishedAt(day); }),
        courses.end());
    courses.push_back({&regimen, day, priority});
    on_course_.insert(person.id);
  }

  // People whose transmission modifier may still need a refresh
  std::set<PersonId>& onCourse() { return on_course_; }
  // True once since the last call if a course started
  bool takeDirty() { return std::exchange(dirty_, false); }

  // Startup summary, one line per regimen with the stages that have a treated
  // path rule and those that do not, and a note for each pair of drugs where
  // only one side lists the other (such a pair can never overlap).
  void printSummary(std::ostream& out, const Disease& disease) const;

 private:
  CaseResponseConfig config_;
  std::set<PersonId> on_course_;
  bool dirty_ = false;
};

}  // namespace june
