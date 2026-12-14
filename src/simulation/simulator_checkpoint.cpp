// Checkpoint writer (P3). Serializes all mutable simulation state into an
// atomic, rank-count-independent checkpoint directory. The restore/overlay
// path lives in simulator_restore.cpp.

#include <H5Cpp.h>
#include <yaml-cpp/yaml.h>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#include "epidemiology/policy_roster/policy_roster.h"
#include "simulation/checkpoint_datasets/chunked_dataset.h"
#include "simulation/checkpoint_manifest/checkpoint_manifest.h"
#include "simulation/checkpoint_masks/policy_mask_io.h"
#include "simulation/simulator.h"

#ifdef USE_MPI
#include <mpi.h>
#endif

namespace june {
namespace {

namespace fs = std::filesystem;

std::string pad3(int d) {
  std::string s = std::to_string(d);
  while (s.size() < 3) s = "0" + s;
  return s;
}

std::string ymd(const std::string& iso) {  // "YYYY-MM-DD" -> "YYYYMMDD"
  std::string o;
  for (char c : iso)
    if (c != '-') o += c;
  return o;
}

// Create + write a 1-D numeric dataset.
template <typename T>
void writeVec(H5::H5File& f, const std::string& name,
              const std::vector<T>& data, const H5::PredType& t,
              int compression) {
  const hsize_t dims[1] = {data.size()};
  writeChunkedDataSet(f, name, data.data(), t, dims, compression);
}

void writeStrs(H5::H5File& f, const std::string& name,
               const std::vector<std::string>& v) {
  H5::StrType st(H5::PredType::C_S1, H5T_VARIABLE);
  hsize_t dims[1] = {v.size()};
  H5::DataSpace space(1, dims);
  if (v.empty()) {
    f.createDataSet(name, st, space);
    return;
  }
  std::vector<const char*> ptrs;
  ptrs.reserve(v.size());
  for (auto& s : v) ptrs.push_back(s.c_str());
  H5::DataSet ds = f.createDataSet(name, st, space);
  ds.write(ptrs.data(), st);
}

// Stable, rank-count-independent order over this rank's owned people:
// (geo_unit_id, person_id). Contiguous geo_unit runs in the resulting order
// become the embedded partition_index in the shard, mirroring the world file
// so restore can selectively read.
std::vector<uint32_t> buildOwnedPersonOrder(const std::vector<Person>& people) {
  std::vector<uint32_t> ord(people.size());
  for (uint32_t i = 0; i < ord.size(); ++i) ord[i] = i;
  std::sort(ord.begin(), ord.end(), [&](uint32_t a, uint32_t b) {
    const auto& pa = people[a];
    const auto& pb = people[b];
    if (pa.geo_unit_id != pb.geo_unit_id)
      return pa.geo_unit_id < pb.geo_unit_id;
    return pa.id < pb.id;
  });
  return ord;
}

// Gather + write the dense per-person shard section under /population/, plus
// the embedded partition_index over contiguous geo_unit runs (so restore can
// selectively read by geo without a full population scan). Rows follow `ord`
// (sorted by geo_unit_id, person_id) so the run-based index aligns.
// Applicable-policy set ids are rank-local, so the decided and participating
// policies are written as global-index masks. Applicable policies are not
// written: restore recomputes them from the current config. `locations` is
// where each person spent the last slot, which remain_at_previous_venue reads.
void writeShardPopulation(H5::H5File& f, const std::vector<uint32_t>& ord,
                          const std::vector<Person>& people,
                          const std::vector<PersonLocation>& locations,
                          const PolicyManager& policy_manager, int comp) {
  std::vector<int32_t> ids, geo, hop, ret, tslot, hop_rep;
  std::vector<int32_t> prev_venue, prev_subset;
  std::vector<double> imm_l, imm_a, imm_w, death_t, last_start;
  std::vector<uint8_t> dead, last_traj;
  std::vector<uint16_t> last_onset;
  std::vector<PolicyMask> m_ps, m_pt, m_ds, m_dt;
  ids.reserve(ord.size());
  for (uint32_t idx : ord) {
    const Person& p = people[idx];
    ids.push_back(p.id);
    geo.push_back(p.geo_unit_id);
    imm_l.push_back(p.immunity.natural_level);
    imm_a.push_back(p.immunity.natural_acquisition_time);
    imm_w.push_back(p.immunity.natural_waning_rate);
    last_start.push_back(p.immunity.last_start_day);
    last_traj.push_back(p.immunity.last_trajectory);
    last_onset.push_back(p.immunity.last_onset_offset);
    dead.push_back(p.is_dead ? 1 : 0);
    death_t.push_back(p.death_time);
    const ApplicablePolicyMasks policy_masks =
        policy_manager.applicablePolicies().exportState(p);
    m_ps.push_back(policy_masks.symptom.participating);
    m_pt.push_back(policy_masks.temporal.participating);
    m_ds.push_back(policy_masks.symptom.decided);
    m_dt.push_back(policy_masks.temporal.decided);
    hop.push_back(p.schedule_hop.hopped_schedule_id);
    ret.push_back(p.schedule_hop.return_schedule_id);
    tslot.push_back(p.schedule_hop.temp_slot_progress);
    hop_rep.push_back(p.schedule_hop.repeats_remaining);
    prev_venue.push_back(locations[idx].venue_id);
    prev_subset.push_back(locations[idx].subset_index);
  }
  std::vector<int32_t> pi_gu, pi_start, pi_count;
  for (size_t i = 0; i < geo.size();) {
    size_t j = i;
    while (j < geo.size() && geo[j] == geo[i]) ++j;
    pi_gu.push_back(geo[i]);
    pi_start.push_back(static_cast<int32_t>(i));
    pi_count.push_back(static_cast<int32_t>(j - i));
    i = j;
  }
  const auto I32 = H5::PredType::NATIVE_INT32;
  const auto U8 = H5::PredType::NATIVE_UINT8;
  const auto U16 = H5::PredType::NATIVE_UINT16;
  const auto F64 = H5::PredType::NATIVE_DOUBLE;
  writeVec(f, "/population/ids", ids, I32, comp);
  writeVec(f, "/population/geo_unit_ids", geo, I32, comp);
  writeVec(f, "/population/partition_index/geo_unit_ids", pi_gu, I32, comp);
  writeVec(f, "/population/partition_index/start_indices", pi_start, I32, comp);
  writeVec(f, "/population/partition_index/counts", pi_count, I32, comp);
  writeVec(f, "/population/immunity_natural_level", imm_l, F64, comp);
  writeVec(f, "/population/immunity_natural_acquisition_time", imm_a, F64,
           comp);
  writeVec(f, "/population/immunity_natural_waning_rate", imm_w, F64, comp);
  writeVec(f, "/population/immunity_last_start_day", last_start, F64, comp);
  writeVec(f, "/population/immunity_last_trajectory", last_traj, U8, comp);
  writeVec(f, "/population/immunity_last_onset_offset", last_onset, U16, comp);
  writeVec(f, "/population/is_dead", dead, U8, comp);
  writeVec(f, "/population/death_time", death_t, F64, comp);
  writeMasks(f, "/population/active_symptom_policy_participation", m_ps, comp);
  writeMasks(f, "/population/active_temporal_policy_participation", m_pt, comp);
  writeMasks(f, "/population/symptom_policy_decisions", m_ds, comp);
  writeMasks(f, "/population/temporal_policy_decisions", m_dt, comp);
  writeVec(f, "/population/hopped_schedule_id", hop, I32, comp);
  writeVec(f, "/population/return_schedule_id", ret, I32, comp);
  writeVec(f, "/population/temp_slot_progress", tslot, I32, comp);
  writeVec(f, "/population/hop_repeats_remaining", hop_rep, I32, comp);
  writeVec(f, "/population/previous_venue_id", prev_venue, I32, comp);
  writeVec(f, "/population/previous_subset_index", prev_subset, I32, comp);
}

// Gather + write the sparse infection shard section. One record per infected
// person (in sorted `ord` order); the per-person symptom trajectory transitions
// sit at /infection/traj_times[offset..offset+count). Sorted person order is
// preserved so reads land in the same layout the partition_index advertises.
void writeShardInfection(H5::H5File& f, const std::vector<uint32_t>& ord,
                         const std::vector<Person>& people, int comp) {
  std::vector<int32_t> inf_pid;
  std::vector<double> inf_t, inf_mi, inf_sh, inf_ra, inf_sf, inf_tt, inf_tf,
      inf_lc, inf_cs;
  std::vector<uint16_t> inf_csym;
  std::vector<int64_t> traj_off;
  std::vector<int32_t> traj_cnt, traj_idx, onset_idx;
  std::vector<double> already_days;
  std::vector<double> traj_time;
  std::vector<uint16_t> traj_sym;
  for (uint32_t idx : ord) {
    const Person& p = people[idx];
    if (!p.infection) continue;
    const Infection& in = *p.infection;
    const auto& tr = in.getTrajectory();
    inf_pid.push_back(p.id);
    inf_t.push_back(in.getInfectionTime());
    inf_mi.push_back(in.ckptMaxInfectiousness());
    inf_sh.push_back(in.ckptTransmissionShape());
    inf_ra.push_back(in.ckptTransmissionRate());
    inf_sf.push_back(in.ckptTransmissionShift());
    inf_tt.push_back(tr.infection_time);
    inf_tf.push_back(tr.infectiousness_factor);
    traj_idx.push_back(tr.trajectory_index);
    onset_idx.push_back(tr.onset_index);
    already_days.push_back(tr.already_infected_days);
    inf_lc.push_back(in.ckptLastCheckedTime());
    inf_csym.push_back(in.ckptCachedSymptomId());
    inf_cs.push_back(in.ckptCachedSymptomStartTime());
    traj_off.push_back(static_cast<int64_t>(traj_time.size()));
    traj_cnt.push_back(static_cast<int32_t>(tr.transitions.size()));
    for (auto& [tt, sid] : tr.transitions) {
      traj_time.push_back(tt);
      traj_sym.push_back(sid);
    }
  }
  const auto I32 = H5::PredType::NATIVE_INT32;
  const auto I64 = H5::PredType::NATIVE_INT64;
  const auto U16 = H5::PredType::NATIVE_UINT16;
  const auto F64 = H5::PredType::NATIVE_DOUBLE;
  writeVec(f, "/infection/person_id", inf_pid, I32, comp);
  writeVec(f, "/infection/infection_time", inf_t, F64, comp);
  writeVec(f, "/infection/max_infectiousness", inf_mi, F64, comp);
  writeVec(f, "/infection/transmission_shape", inf_sh, F64, comp);
  writeVec(f, "/infection/transmission_rate", inf_ra, F64, comp);
  writeVec(f, "/infection/transmission_shift", inf_sf, F64, comp);
  writeVec(f, "/infection/traj_infection_time", inf_tt, F64, comp);
  writeVec(f, "/infection/traj_infectiousness_factor", inf_tf, F64, comp);
  writeVec(f, "/infection/trajectory_index", traj_idx, I32, comp);
  writeVec(f, "/infection/onset_index", onset_idx, I32, comp);
  writeVec(f, "/infection/already_infected_days", already_days, F64, comp);
  writeVec(f, "/infection/last_checked_time", inf_lc, F64, comp);
  writeVec(f, "/infection/cached_symptom_id", inf_csym, U16, comp);
  writeVec(f, "/infection/cached_symptom_start_time", inf_cs, F64, comp);
  writeVec(f, "/infection/traj_offsets", traj_off, I64, comp);
  writeVec(f, "/infection/traj_counts", traj_cnt, I32, comp);
  writeVec(f, "/infection/traj_times", traj_time, F64, comp);
  writeVec(f, "/infection/traj_symptom_ids", traj_sym, U16, comp);
}

// Gather + write the sparse vaccine-trajectory shard section. One record per
// vaccinated person (in sorted `ord` order); per-dose fields sit at
// /vaccine/dose_*[offset..offset+count). Efficacy is re-derived from config
// on restore, so it is not written here.
void writeShardVaccine(H5::H5File& f, const std::vector<uint32_t>& ord,
                       const std::vector<Person>& people, int comp) {
  std::vector<int32_t> vx_pid;
  std::vector<std::string> vx_name;
  std::vector<int64_t> dose_off;
  std::vector<int32_t> dose_cnt, dose_num;
  std::vector<double> d_admin, d_onset, d_eff, d_wane, d_fin, d_wfac;
  for (uint32_t idx : ord) {
    const Person& p = people[idx];
    if (!p.vaccine_trajectory) continue;
    const auto& vt = *p.vaccine_trajectory;
    vx_pid.push_back(p.id);
    vx_name.push_back(vt.vaccine_name);
    dose_off.push_back(static_cast<int64_t>(dose_num.size()));
    dose_cnt.push_back(static_cast<int32_t>(vt.doses.size()));
    for (const auto& d : vt.doses) {
      dose_num.push_back(d.number);
      d_admin.push_back(d.day_administered);
      d_onset.push_back(d.days_to_onset);
      d_eff.push_back(d.days_to_effective);
      d_wane.push_back(d.days_to_waning);
      d_fin.push_back(d.days_to_finished);
      d_wfac.push_back(d.waning_factor);
    }
  }
  const auto I32 = H5::PredType::NATIVE_INT32;
  const auto I64 = H5::PredType::NATIVE_INT64;
  const auto F64 = H5::PredType::NATIVE_DOUBLE;
  writeVec(f, "/vaccine/person_id", vx_pid, I32, comp);
  writeStrs(f, "/vaccine/vaccine_name", vx_name);
  writeVec(f, "/vaccine/dose_offsets", dose_off, I64, comp);
  writeVec(f, "/vaccine/dose_counts", dose_cnt, I32, comp);
  writeVec(f, "/vaccine/dose_number", dose_num, I32, comp);
  writeVec(f, "/vaccine/dose_day_administered", d_admin, F64, comp);
  writeVec(f, "/vaccine/dose_days_to_onset", d_onset, F64, comp);
  writeVec(f, "/vaccine/dose_days_to_effective", d_eff, F64, comp);
  writeVec(f, "/vaccine/dose_days_to_waning", d_wane, F64, comp);
  writeVec(f, "/vaccine/dose_days_to_finished", d_fin, F64, comp);
  writeVec(f, "/vaccine/dose_waning_factor", d_wfac, F64, comp);
}

// One record per person on a course, in sorted `ord` order. The regimen is
// written by name and looked up again on restore.
void writeShardDrugCourses(H5::H5File& f, const std::vector<uint32_t>& ord,
                           const std::vector<Person>& people,
                           const DrugManager* drugs, int comp) {
  std::vector<int32_t> pid, count, priority;
  std::vector<std::string> drug, regimen;
  std::vector<double> start;
  for (uint32_t idx : ord) {
    const Person& p = people[idx];
    if (!p.drug_courses) continue;
    pid.push_back(p.id);
    count.push_back(static_cast<int32_t>(p.drug_courses->courses.size()));
    for (const auto& c : p.drug_courses->courses) {
      drug.push_back(drugs->config().drugs.at(c.regimen->drug_index).name);
      regimen.push_back(c.regimen->name);
      start.push_back(c.start_day);
      priority.push_back(c.priority);
    }
  }
  f.createGroup("/drug_courses");
  writeVec(f, "/drug_courses/person_id", pid, H5::PredType::NATIVE_INT32, comp);
  writeVec(f, "/drug_courses/course_counts", count, H5::PredType::NATIVE_INT32,
           comp);
  writeStrs(f, "/drug_courses/drug_name", drug);
  writeStrs(f, "/drug_courses/regimen_name", regimen);
  writeVec(f, "/drug_courses/start_day", start, H5::PredType::NATIVE_DOUBLE,
           comp);
  writeVec(f, "/drug_courses/priority", priority, H5::PredType::NATIVE_INT32,
           comp);
}

// Pending response requests and the days of each response's last request, in
// sorted order. Names are written, not indices, and looked up again on restore.
void writeShardResponses(H5::H5File& f, const ResponseRunner* runner,
                         const DrugManager* drugs, int comp) {
  std::vector<uint8_t> kind, gate, flags;
  std::vector<int32_t> person, index_case, trigger_day, due, course_start,
      anchor_day;
  std::vector<std::string> response, drug, regimen, test;
  std::vector<int32_t> cool_person, cool_day;
  std::vector<std::string> cool_response;
  if (runner) {
    for (const auto& p : runner->sortedPending()) {
      kind.push_back(p.kind);
      gate.push_back(p.gate);
      person.push_back(p.person);
      index_case.push_back(p.index_case);
      trigger_day.push_back(p.trigger_day);
      due.push_back(p.due);
      course_start.push_back(p.course_start);
      flags.push_back(p.flags);
      anchor_day.push_back(p.anchor_day);
      const bool is_path = p.kind == ResponseRunner::Pending::TreatedPath;
      response.push_back(runner->responseName(p.response));
      drug.push_back(is_path ? drugs->config().drugs.at(p.drug).name : "");
      regimen.push_back(
          is_path ? drugs->config().drugs.at(p.drug).regimens.at(p.regimen).name
                  : "");
      test.push_back(p.kind == ResponseRunner::Pending::Result
                         ? drugs->config().tests.at(p.test).name
                         : "");
    }
    for (const auto& c : runner->sortedCooldowns()) {
      cool_response.push_back(runner->responseName(c.response));
      cool_person.push_back(c.person);
      cool_day.push_back(c.day);
    }
  }
  // The Contact window: one row per record, the attendees flat after them
  std::vector<int32_t> window_day, window_count, window_attendee;
  std::vector<uint8_t> window_slot;
  std::vector<std::string> window_type;
  if (runner)
    for (const auto& r : runner->window().sortedRecords()) {
      window_day.push_back(r.day);
      window_slot.push_back(r.slot);
      window_type.push_back(runner->encounterTypeName(r.type));
      window_count.push_back(static_cast<int32_t>(r.attendees.size()));
      window_attendee.insert(window_attendee.end(), r.attendees.begin(),
                             r.attendees.end());
    }
  // This rank's counters, so a resumed run prints the totals of the whole run
  std::vector<int64_t> counters;
  std::vector<int32_t> no_rule_stage;
  std::vector<int64_t> no_rule_count;
  if (runner) {
    counters = runner->savedCounters();
    for (const auto& [stage, n] : runner->savedNoRule()) {
      no_rule_stage.push_back(stage);
      no_rule_count.push_back(n);
    }
  }
  const auto I32 = H5::PredType::NATIVE_INT32;
  const auto U8 = H5::PredType::NATIVE_UINT8;
  f.createGroup("/case_response");
  writeVec(f, "/case_response/counters", counters, H5::PredType::NATIVE_INT64,
           comp);
  writeVec(f, "/case_response/no_rule_stage", no_rule_stage, I32, comp);
  writeVec(f, "/case_response/no_rule_count", no_rule_count,
           H5::PredType::NATIVE_INT64, comp);
  writeVec(f, "/case_response/window_day", window_day, I32, comp);
  writeVec(f, "/case_response/window_slot", window_slot, U8, comp);
  writeVec(f, "/case_response/window_count", window_count, I32, comp);
  writeVec(f, "/case_response/window_attendee", window_attendee, I32, comp);
  writeStrs(f, "/case_response/window_type", window_type);
  writeVec(f, "/case_response/pending_kind", kind, U8, comp);
  writeVec(f, "/case_response/pending_gate", gate, U8, comp);
  writeVec(f, "/case_response/pending_person", person, I32, comp);
  writeVec(f, "/case_response/pending_index_case", index_case, I32, comp);
  writeVec(f, "/case_response/pending_trigger_day", trigger_day, I32, comp);
  writeVec(f, "/case_response/pending_due", due, I32, comp);
  writeVec(f, "/case_response/pending_course_start", course_start, I32, comp);
  writeVec(f, "/case_response/pending_flags", flags, U8, comp);
  writeVec(f, "/case_response/pending_anchor_day", anchor_day, I32, comp);
  writeStrs(f, "/case_response/pending_test", test);
  writeStrs(f, "/case_response/pending_response", response);
  writeStrs(f, "/case_response/pending_drug", drug);
  writeStrs(f, "/case_response/pending_regimen", regimen);
  writeStrs(f, "/case_response/cooldown_response", cool_response);
  writeVec(f, "/case_response/cooldown_person", cool_person, I32, comp);
  writeVec(f, "/case_response/cooldown_day", cool_day, I32, comp);
}

// Gather + write last_processed_transition_time_ as two parallel arrays under
// /epidemiology/. Per-rank, global-id-keyed manager state: lives in the
// shard, not state.h5, so resume at a different rank count keeps every
// rank's entries.
void writeShardEpidemiology(H5::H5File& f, Epidemiology* epi, int comp) {
  std::vector<int32_t> lpt_pid;
  std::vector<double> lpt_t;
  if (epi) {
    for (const auto& [pid, t] : epi->getLastProcessedTransitionTimes()) {
      lpt_pid.push_back(pid);
      lpt_t.push_back(t);
    }
  }
  f.createGroup("/epidemiology");
  writeVec(f, "/epidemiology/lpt_person_id", lpt_pid,
           H5::PredType::NATIVE_INT32, comp);
  writeVec(f, "/epidemiology/lpt_time", lpt_t, H5::PredType::NATIVE_DOUBLE,
           comp);
}

// Gather + write the policy manager's frozen_states_ under
// /policy_frozen_states. Per-rank, global-id-keyed manager state: lives in the
// shard, not state.h5.
void writeShardFrozenStates(H5::H5File& f, const PolicyManager& pm, int comp) {
  std::vector<int32_t> fz_pid, fz_hop, fz_ret, fz_venue, fz_subset;
  std::vector<uint8_t> fz_pol;
  for (const auto& [pid, st] : pm.getFrozenStates()) {
    fz_pid.push_back(pid);
    fz_pol.push_back(st.triggering_policy_index);
    fz_hop.push_back(st.paused_hopped_schedule_id);
    fz_ret.push_back(st.paused_return_schedule_id);
    fz_venue.push_back(st.pin_venue_id);
    fz_subset.push_back(st.pin_subset_index);
  }
  const auto I32 = H5::PredType::NATIVE_INT32;
  const auto U8 = H5::PredType::NATIVE_UINT8;
  f.createGroup("/policy_frozen_states");
  writeVec(f, "/policy_frozen_states/person_id", fz_pid, I32, comp);
  writeVec(f, "/policy_frozen_states/triggering_policy_index", fz_pol, U8,
           comp);
  writeVec(f, "/policy_frozen_states/paused_hopped_schedule_id", fz_hop, I32,
           comp);
  writeVec(f, "/policy_frozen_states/paused_return_schedule_id", fz_ret, I32,
           comp);
  writeVec(f, "/policy_frozen_states/pin_venue_id", fz_venue, I32, comp);
  writeVec(f, "/policy_frozen_states/pin_subset_index", fz_subset, I32, comp);
}

// Follow relationships + tried-hosts, for one rule. follower_host is keyed by
// (local) follower, active_hosts by (local) host. Per-rank global-id-keyed
// manager state, so it lives in the shard and a resume at a different rank
// count keeps every rank's entries. Both are needed: restoring the
// relationships alone would let a still-active host re-attach a follower that
// had been released mid-trip, which the uninterrupted run does not do. Several
// rules can be active at once, so each stochastic rule writes under its own
// name below the shared `/follow` group.
void writeShardFollows(
    H5::H5File& f, const std::string& name,
    const std::unordered_map<PersonId, PersonId>& follower_host,
    const std::unordered_set<PersonId>& active_hosts, int comp) {
  std::vector<int32_t> f_follower, f_host, active;
  for (const auto& [follower, host] : follower_host) {
    f_follower.push_back(static_cast<int32_t>(follower));
    f_host.push_back(static_cast<int32_t>(host));
  }
  for (PersonId h : active_hosts) active.push_back(static_cast<int32_t>(h));
  const auto I32 = H5::PredType::NATIVE_INT32;
  if (H5Lexists(f.getId(), "/follow", H5P_DEFAULT) <= 0)
    f.createGroup("/follow");
  const std::string g = "/follow/" + name;
  f.createGroup(g);
  writeVec(f, g + "/follower_id", f_follower, I32, comp);
  writeVec(f, g + "/host_id", f_host, I32, comp);
  writeVec(f, g + "/active_host_id", active, I32, comp);
}

void writeShardCalendarEvents(H5::H5File& f,
                              const CalendarEventManager::Snapshot& snap,
                              int comp) {
  if (snap.active_event.empty()) return;
  std::vector<int32_t> ce_pids, ce_eids;
  ce_pids.reserve(snap.active_event.size());
  ce_eids.reserve(snap.active_event.size());
  for (const auto& [pid, eid] : snap.active_event) {
    ce_pids.push_back(static_cast<int32_t>(pid));
    ce_eids.push_back(eid);
  }
  f.createGroup("/calendar_events");
  writeVec(f, "/calendar_events/person_ids", ce_pids,
           H5::PredType::NATIVE_INT32, comp);
  writeVec(f, "/calendar_events/event_ids", ce_eids, H5::PredType::NATIVE_INT32,
           comp);
}

// Gather + write the sparse venue fomite-history shard section. One record
// per (venue, mode) with a non-empty deposit deque; the contiguous deposits
// for each record sit at /venue_fomite/deposit_time[offset..offset+count).
void writeShardFomite(H5::H5File& f, const std::vector<Venue>& venues,
                      int comp) {
  std::vector<int32_t> fo_vid, fo_mode;
  std::vector<int64_t> fo_off;
  std::vector<int32_t> fo_cnt;
  std::vector<double> fo_time, fo_amt;
  for (const Venue& v : venues) {
    for (size_t m = 0; m < v.fomite_history.size(); ++m) {
      const auto& dq = v.fomite_history[m];
      if (dq.empty()) continue;
      fo_vid.push_back(v.id);
      fo_mode.push_back(static_cast<int32_t>(m));
      fo_off.push_back(static_cast<int64_t>(fo_time.size()));
      fo_cnt.push_back(static_cast<int32_t>(dq.size()));
      for (const auto& de : dq) {
        fo_time.push_back(de.time);
        fo_amt.push_back(de.amount);
      }
    }
  }
  const auto I32 = H5::PredType::NATIVE_INT32;
  const auto I64 = H5::PredType::NATIVE_INT64;
  const auto F64 = H5::PredType::NATIVE_DOUBLE;
  writeVec(f, "/venue_fomite/venue_id", fo_vid, I32, comp);
  writeVec(f, "/venue_fomite/mode_index", fo_mode, I32, comp);
  writeVec(f, "/venue_fomite/offsets", fo_off, I64, comp);
  writeVec(f, "/venue_fomite/counts", fo_cnt, I32, comp);
  writeVec(f, "/venue_fomite/deposit_time", fo_time, F64, comp);
  writeVec(f, "/venue_fomite/deposit_amount", fo_amt, F64, comp);
}

// Atomic commit: rename the staging "<root>.tmp" dir into place, refresh the
// "latest" symlink, then drop the oldest checkpoints down to keep_last.
// Returns true on a successful commit (rename succeeded); false otherwise so
// the caller can skip the post-commit log line.
bool commitAndRotate(const fs::path& tmp, const fs::path& cp_root,
                     const fs::path& cp_parent, const std::string& cp_name,
                     int keep_last) {
  std::error_code ec;
  fs::remove_all(cp_root, ec);
  fs::rename(tmp, cp_root, ec);
  if (ec) {
    std::cerr << "[checkpoint] ERROR: commit rename failed: " << ec.message()
              << std::endl;
    return false;
  }
  fs::path latest = cp_parent / "latest";
  fs::remove(latest, ec);
  fs::create_symlink(cp_name, latest, ec);

  if (keep_last > 0) {
    std::vector<fs::path> cps;
    for (auto& de : fs::directory_iterator(cp_parent)) {
      if (!de.is_directory()) continue;
      std::string n = de.path().filename().string();
      if (n.rfind("checkpoint_", 0) == 0 && n.find(".tmp") == std::string::npos)
        cps.push_back(de.path());
    }
    std::sort(cps.begin(), cps.end());
    int remove_n = static_cast<int>(cps.size()) - keep_last;
    for (int i = 0; i < remove_n; ++i) fs::remove_all(cps[i], ec);
  }
  return true;
}

// Re-reads each shard's embedded partition_index and emits a YAML mapping of
// (rank -> [(geo_unit, start, count), ...]) so restore can locate per-geo
// rows in any shard without scanning the population dataset.
void writeShardIndex(const fs::path& tmp, int nranks) {
  YAML::Emitter e;
  e << YAML::BeginMap;
  e << YAML::Key << "num_ranks" << YAML::Value << nranks;
  e << YAML::Key << "shards" << YAML::Value << YAML::BeginSeq;
  for (int r = 0; r < nranks; ++r) {
    std::string sf = "delta_rank" + std::to_string(r) + ".h5";
    H5::H5File f((tmp / sf).string(), H5F_ACC_RDONLY);
    auto rd = [&](const std::string& n) {
      H5::DataSet d = f.openDataSet(n);
      hsize_t dim[1];
      d.getSpace().getSimpleExtentDims(dim);
      std::vector<int32_t> v(dim[0]);
      if (dim[0]) d.read(v.data(), H5::PredType::NATIVE_INT32);
      return v;
    };
    auto gu = rd("/population/partition_index/geo_unit_ids");
    auto st = rd("/population/partition_index/start_indices");
    auto ct = rd("/population/partition_index/counts");
    f.close();
    e << YAML::BeginMap;
    e << YAML::Key << "file" << YAML::Value << sf;
    e << YAML::Key << "geo_units" << YAML::Value << YAML::BeginSeq;
    for (size_t i = 0; i < gu.size(); ++i) {
      e << YAML::Flow << YAML::BeginSeq << gu[i] << st[i] << ct[i]
        << YAML::EndSeq;
    }
    e << YAML::EndSeq << YAML::EndMap;
  }
  e << YAML::EndSeq << YAML::EndMap;
  std::ofstream(tmp / "shard_index.yaml") << e.c_str() << "\n";
}

}  // namespace

void Simulator::writeCheckpoint(int completed_day,
                                const std::string& date_iso) {
  const int rank = getRank();
  const int nranks = getNumRanks();
  const auto& ck = config_.simulation.checkpoint;
  const int comp = config_.simulation.compression_level;

  fs::path run_dir = fs::path(events_filename_).parent_path();
  std::string cp_name =
      "checkpoint_" + ymd(date_iso) + "_day" + pad3(completed_day);
  fs::path cp_parent = run_dir / ck.output_dir;
  fs::path cp_root = cp_parent / cp_name;
  fs::path tmp = cp_parent / (cp_name + ".tmp");

  if (rank == 0) {
    std::error_code ec;
    fs::remove_all(tmp, ec);
    fs::create_directories(tmp);
  }
#ifdef USE_MPI
  if (domain_mgr_) MPI_Barrier(MPI_COMM_WORLD);
#endif

  writeCheckpointRankShard(tmp, rank, comp);

#ifdef USE_MPI
  if (domain_mgr_) MPI_Barrier(MPI_COMM_WORLD);
#endif

  if (rank != 0) return;

  writeCheckpointStateFile(tmp, completed_day, nranks);

  writeShardIndex(tmp, nranks);

  writeManifest(tmp, completed_day, date_iso, nranks, current_simulation_time_,
                config_.simulation.random_seed);

  if (!commitAndRotate(tmp, cp_root, cp_parent, cp_name, ck.keep_last)) return;

  std::cout << "[checkpoint] wrote " << cp_root.string() << " (day "
            << completed_day << ", " << date_iso << ", " << nranks
            << " shard(s))" << std::endl;
}

void Simulator::writeCheckpointRankShard(const fs::path& tmp, int rank,
                                         int comp) {
  const std::vector<uint32_t> ord = buildOwnedPersonOrder(world_.people);

  fs::path shard = tmp / ("delta_rank" + std::to_string(rank) + ".h5");
  H5::H5File f(shard.string(), H5F_ACC_TRUNC);
  f.createGroup("/population");
  f.createGroup("/population/partition_index");
  f.createGroup("/infection");
  f.createGroup("/vaccine");
  f.createGroup("/venue_fomite");

  writeShardPopulation(f, ord, world_.people, locations_, *policy_manager_,
                       comp);
  writeShardInfection(f, ord, world_.people, comp);
  writeShardVaccine(f, ord, world_.people, comp);
  writeShardDrugCourses(f, ord, world_.people, drug_manager_.get(), comp);
  writeShardResponses(f, response_runner_.get(), drug_manager_.get(), comp);
  writeShardFomite(f, world_.venues, comp);

  writeShardEpidemiology(f, epidemiology_.get(), comp);
  writeShardFrozenStates(f, *policy_manager_, comp);
  // Only stochastic bindings need saving. A criteria binding is derived from a
  // deterministic rule with no randomness, so it rebuilds itself on the first
  // slot after a resume and writing it would be redundant. Each stochastic rule
  // writes its own shard, named after the rule.
  {
    const auto& rules = config_.coordinated_encounters.follows;
    for (size_t ri = 0; ri < rules.size() && ri < follow_state_.size(); ++ri) {
      if (rules[ri].establishment != FollowConfig::Establishment::Stochastic)
        continue;
      writeShardFollows(f, rules[ri].name, follow_state_[ri].follower_host,
                        follow_state_[ri].active_hosts, comp);
    }
  }
  writeShardCalendarEvents(f, calendar_event_manager_.snapshot_for_checkpoint(),
                           comp);

  f.close();
}

void Simulator::writeCheckpointStateFile(const fs::path& tmp, int completed_day,
                                         int nranks) {
  H5::H5File f((tmp / "state.h5").string(), H5F_ACC_TRUNC);
  f.createGroup("/scalars");
  f.createGroup("/infection_seeder");
  f.createGroup("/event_log");
  const auto I32 = H5::PredType::NATIVE_INT32;

  writeVec(f, "/scalars/completed_day", std::vector<int32_t>{completed_day},
           I32, 0);
  writeVec(f, "/scalars/num_ranks", std::vector<int32_t>{nranks}, I32, 0);
  writeVec(f, "/scalars/current_simulation_time",
           std::vector<double>{current_simulation_time_},
           H5::PredType::NATIVE_DOUBLE, 0);
  writeVec(f, "/scalars/effective_random_seed",
           std::vector<uint32_t>{config_.simulation.random_seed},
           H5::PredType::NATIVE_UINT32, 0);
  writeVec(f, "/scalars/day_type_counts", day_type_counts_, I32, 0);

  // Policy names per kind in global-index order, so restore can match the
  // stored masks and indices with the current policy list by name.
  const PolicyRoster roster =
      makePolicyRoster(policy_manager_->getSymptomPolicies(),
                       policy_manager_->getTemporalPolicies());
  f.createGroup("/policy_roster");
  writeStrs(f, "/policy_roster/symptom_names", roster.symptom);
  writeStrs(f, "/policy_roster/temporal_names", roster.temporal);

  // event-log on-disk durability marker (rank-0 logger record counts)
  std::vector<int64_t> ec = {
      (int64_t)event_logger_.getInfectionCount(),
      (int64_t)event_logger_.getSymptomChangeCount(),
      (int64_t)event_logger_.getDeathCount(),
      (int64_t)event_logger_.getHospitalAdmissionCount(),
      (int64_t)event_logger_.getICUAdmissionCount(),
      (int64_t)event_logger_.getHospitalDischargeCount(),
      (int64_t)event_logger_.getVaccinationCount(),
      (int64_t)event_logger_.getRelationshipCount(),
      (int64_t)event_logger_.getCoordinatedEncounterCount()};
  writeVec(f, "/event_log/rank0_buffered_counts", ec,
           H5::PredType::NATIVE_INT64, 0);
  // Observed metric totals and trigger state. Already reduced at the day
  // boundary, so every rank holds the same numbers and one global file is
  // enough. Written only when a metric is active, so a run without one adds
  // nothing here. What is kept per unit (a metric counted per unit, or a
  // trigger counted per unit) goes in one table of flat rows, led by the index
  // of the metric or trigger it belongs to: a metric row is (metric, unit,
  // value), holding the running total of a cumulative metric or the last day's
  // count of a current one, which a voluntary response reads on the first day
  // after a resume. A trigger row is (trigger, unit, closed, anchor day, anchor
  // value).
  const auto metrics = policy_manager_->observedMetrics().snapshot();
  if (!metrics.empty()) {
    f.createGroup("/observed_metrics");
    std::vector<std::string> names;
    std::vector<int64_t> values;
    std::vector<int64_t> scopes;
    std::vector<int64_t> unit_rows;
    for (const auto& m : metrics) {
      for (const auto& [unit, total] : m.units)
        unit_rows.insert(unit_rows.end(),
                         {static_cast<int64_t>(names.size()), unit, total});
      names.push_back(m.name);
      values.push_back(m.value);
      scopes.push_back(static_cast<int64_t>(m.scope));
    }
    writeStrs(f, "/observed_metrics/names", names);
    writeVec(f, "/observed_metrics/values", values, H5::PredType::NATIVE_INT64,
             0);
    writeVec(f, "/observed_metrics/scopes", scopes, H5::PredType::NATIVE_INT64,
             0);
    writeVec(f, "/observed_metrics/unit_rows", unit_rows,
             H5::PredType::NATIVE_INT64, 0);
  }
  // Three numbers per trigger for a world scope state: closed, anchor day,
  // anchor value.
  const auto triggers = policy_manager_->triggerStates();
  if (!triggers.empty()) {
    f.createGroup("/policy_triggers");
    std::vector<std::string> keys;
    std::vector<int64_t> state;
    std::vector<int64_t> scopes;
    std::vector<int64_t> forms;
    std::vector<int64_t> unit_rows;
    for (const auto& t : triggers) {
      const int64_t index = static_cast<int64_t>(keys.size());
      for (const auto& [unit, cell] : t.units)
        unit_rows.insert(unit_rows.end(), {index, unit, cell.closed ? 1 : 0,
                                           cell.anchor_day, cell.anchor_value});
      keys.push_back(t.key);
      state.insert(state.end(), {t.cell.closed ? 1 : 0, t.cell.anchor_day,
                                 t.cell.anchor_value});
      scopes.push_back(static_cast<int64_t>(t.scope));
      forms.push_back(static_cast<int64_t>(t.form));
    }
    writeStrs(f, "/policy_triggers/keys", keys);
    writeVec(f, "/policy_triggers/state", state, H5::PredType::NATIVE_INT64, 0);
    writeVec(f, "/policy_triggers/scopes", scopes, H5::PredType::NATIVE_INT64,
             0);
    writeVec(f, "/policy_triggers/forms", forms, H5::PredType::NATIVE_INT64, 0);
    writeVec(f, "/policy_triggers/unit_rows", unit_rows,
             H5::PredType::NATIVE_INT64, 0);
  }
  // The courses left in each stock. One number per drug, the same on every
  // rank, so a resume at any rank count reads the same level.
  if (response_runner_ && drug_manager_) {
    std::vector<std::string> drug_names;
    std::vector<int64_t> levels;
    const auto& drugs = drug_manager_->config().drugs;
    for (size_t d = 0; d < drugs.size(); ++d) {
      if (!drugs[d].stock) continue;
      drug_names.push_back(drugs[d].name);
      levels.push_back(response_runner_->stockLevel(static_cast<int>(d)));
    }
    if (!drug_names.empty()) {
      f.createGroup("/drug_stock");
      writeStrs(f, "/drug_stock/names", drug_names);
      writeVec(f, "/drug_stock/levels", levels, H5::PredType::NATIVE_INT64, 0);
    }
  }
  // The on or off state of each response's active_when: closed, anchor day and
  // anchor value, by response name. The same on every rank.
  if (response_runner_) {
    const auto states = response_runner_->activeStates();
    if (!states.empty()) {
      std::vector<std::string> names;
      std::vector<int64_t> values;
      for (const auto& s : states) {
        names.push_back(s.response);
        values.insert(values.end(), {s.cell.closed ? 1 : 0, s.cell.anchor_day,
                                     s.cell.anchor_value});
      }
      f.createGroup("/response_triggers");
      writeStrs(f, "/response_triggers/names", names);
      writeVec(f, "/response_triggers/state", values,
               H5::PredType::NATIVE_INT64, 0);
    }
  }
  f.close();
}

}  // namespace june
