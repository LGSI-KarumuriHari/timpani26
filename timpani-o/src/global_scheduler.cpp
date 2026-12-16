/*
 * SPDX-FileCopyrightText: Copyright 2026 LG Electronics Inc.
 * SPDX-License-Identifier: MIT
 */

#include "global_scheduler.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <functional>
#include <numeric>
#include <set>

#include "tlog.h"

using namespace timpani::node::v1;

// ---------------------------------------------------------------------------
// Constructor
// ---------------------------------------------------------------------------

GlobalScheduler::GlobalScheduler(
    std::shared_ptr<NodeConfigManager> node_config_manager)
    : node_config_manager_(node_config_manager)
{
    TLOG_INFO("GlobalScheduler created (DDR-007 TT+CBS pipeline)");
}

// ---------------------------------------------------------------------------
// Public entry point
// ---------------------------------------------------------------------------

ScheduleResult GlobalScheduler::generate_schedule(
    const std::string& node_id,
    const std::vector<ClassifiedTask>& tasks)
{
    if (tasks.empty()) {
        TLOG_INFO("=== GlobalScheduler: generating empty schedule for node '",
                  node_id, "' (0 tasks) ===");
        return build_table(node_id, {}, 10000);
    }

    TLOG_INFO("=== GlobalScheduler: generating schedule for node '",
              node_id, "' with ", tasks.size(), " tasks ===");

    // ── Step 1: Separate by mechanism (already classified by caller) ──
    std::vector<ClassifiedTask> tt_tasks;
    std::vector<ClassifiedTask> cbs_tasks;

    for (const auto& t : tasks) {
        if (t.mechanism == Mechanism::TT) {
            tt_tasks.push_back(t);
        } else {
            cbs_tasks.push_back(t);
        }
    }

    TLOG_INFO("  L1 TT tasks: ", tt_tasks.size(),
              ", L2 CBS tasks: ", cbs_tasks.size());

    // ── Step 2: CPU assignment ──
    std::map<int, PerCpuSchedule> cpu_schedules;
    InfeasibleError assign_error;
    if (!assign_cpus(node_id, tt_tasks, cbs_tasks, cpu_schedules,
                     assign_error)) {
        return assign_error;
    }

    // ── Utilization Admissibility Check per CPU (DDR-007 §3.5, §6.3, §8.1 / #68) ──
    for (const auto& [cpu_id, sched] : cpu_schedules) {
        if (sched.u_tt > 0.0 || sched.u_cbs > 0.0) {
            if (!is_utilization_admissible(sched.u_tt, sched.u_cbs)) {
                return InfeasibleError(
                    InfeasibleReason::UtilizationExceeded, cpu_id, "",
                    "Total utilization exceeds bound on CPU " + std::to_string(cpu_id) +
                    ": U_tt=" + std::to_string(sched.u_tt) +
                    ", U_cbs=" + std::to_string(sched.u_cbs) +
                    ", U_overhead=" + std::to_string(U_OVERHEAD) +
                    " (sum=" + std::to_string(sched.u_tt + sched.u_cbs + U_OVERHEAD) +
                    " > U_bound=" + std::to_string(U_BOUND) + ")");
            }
        }
    }

    // ── Compute global hyperperiod across all CPUs (TT tasks only, DDR-011) ──
    std::vector<uint64_t> all_periods;
    for (const auto& t : tt_tasks) {
        if (t.period_us > 0) all_periods.push_back(t.period_us);
    }
    uint64_t global_hp = all_periods.empty() ? 0 : calculate_hyperperiod(all_periods);

    // ── Hyperperiod must fit in 32-bit limit without loss (REQ-011 AC-16) ──
    if (global_hp > UINT32_MAX) {
        return InfeasibleError(InfeasibleReason::TtSlotCapacityExceeded, -1, "",
            "Global hyperperiod exceeds 32-bit limit (" + std::to_string(global_hp) +
            " us > " + std::to_string(UINT32_MAX) + " us)");
    }

    // ── Bound total unrolled TT slots across node (DDR-011 / tt_table_map capacity) ──
    if (global_hp > 0) {
        uint64_t total_slots = 0;
        for (const auto& t : tt_tasks) {
            if (t.period_us > 0) {
                total_slots += global_hp / t.period_us;
                if (total_slots > MAX_NODE_TT_SLOTS) {
                    return InfeasibleError(InfeasibleReason::TtSlotCapacityExceeded, -1, "",
                        "Total unrolled TT slots (" + std::to_string(total_slots) +
                        ") exceeds node capacity (" + std::to_string(MAX_NODE_TT_SLOTS) + ")");
                }
            }
        }
    }

    // ── Step 3: TT slot placement (per CPU) ──
    for (auto& [cpu_id, sched] : cpu_schedules) {
        // Collect TT tasks assigned to this CPU
        std::vector<ClassifiedTask> cpu_tt;
        for (const auto& t : tt_tasks) {
            if (t.assigned_cpu == cpu_id) {
                cpu_tt.push_back(t);
            }
        }

        if (cpu_tt.empty()) continue;

        // Collect periods for hyperperiod calculation
        std::vector<uint64_t> periods;
        for (const auto& t : cpu_tt) {
            if (t.period_us > 0) {
                periods.push_back(t.period_us);
            }
        }

        // Validate harmonic periods
        if (!validate_harmonic(periods)) {
            std::string detail = "Non-harmonic periods on CPU " + std::to_string(cpu_id) + ":";
            for (auto p : periods) detail += " " + std::to_string(p);
            return InfeasibleError(InfeasibleReason::NonHarmonicPeriod,
                                   cpu_id, "", detail);
        }

        // Slots are expanded over the fixed node-wide hyperperiod (DDR-011)
        uint64_t hp_us = global_hp;

        InfeasibleError err;
        if (!place_tt_slots(cpu_id, cpu_tt, hp_us, sched, err)) {
            return err;
        }
    }

    // ── Step 4: Gap analysis + CBS allocation (per CPU) ──
    for (auto& [cpu_id, sched] : cpu_schedules) {
        // Use global hyperperiod for gap computation
        uint64_t hp_us = global_hp;
        if (hp_us == 0) {
            // If no periods, use a default; shouldn't happen with valid tasks
            hp_us = 10000; // 10ms default
        }

        sched.gaps = compute_gaps(sched.tt_slots, hp_us);

        // Collect CBS tasks assigned to this CPU
        std::vector<ClassifiedTask> cpu_cbs;
        for (const auto& t : cbs_tasks) {
            if (t.assigned_cpu == cpu_id) {
                cpu_cbs.push_back(t);
            }
        }

        if (!cpu_cbs.empty()) {
            InfeasibleError err;
            if (!allocate_cbs_budgets(cpu_id, cpu_cbs, sched.u_tt,
                                       sched.gaps, sched, err)) {
                return err;
            }
        }
    }

    // ── Step 5: Build protobuf table ──
    auto table = build_table(node_id, cpu_schedules, global_hp);
    return table;
}

// ---------------------------------------------------------------------------
// Step 2: CPU Assignment (DDR-007 §3.3 + §6)
// ---------------------------------------------------------------------------

bool GlobalScheduler::can_fit_tt_workload_on_cpu(
    int cpu, const std::vector<ClassifiedTask>& existing_cpu_tt,
    const std::vector<ClassifiedTask>& workload_tasks, double current_u_tt,
    double current_u_cbs, double workload_util, InfeasibleError& error)
{
    const double candidate_u_tt = current_u_tt + workload_util;
    if (!is_utilization_admissible(candidate_u_tt, current_u_cbs)) {
        error = InfeasibleError(
            InfeasibleReason::UtilizationExceeded, cpu, "",
            "Total utilization exceeds bound on CPU " + std::to_string(cpu) +
                ": U_tt=" + std::to_string(candidate_u_tt) +
                ", U_cbs=" + std::to_string(current_u_cbs) +
                ", U_overhead=" + std::to_string(U_OVERHEAD) + " (sum=" +
                std::to_string(candidate_u_tt + current_u_cbs + U_OVERHEAD) +
                " > U_bound=" + std::to_string(U_BOUND) + ")");
        return false;
    }

    std::vector<ClassifiedTask> tentative_tt = existing_cpu_tt;
    tentative_tt.insert(tentative_tt.end(), workload_tasks.begin(),
                        workload_tasks.end());

    std::vector<uint64_t> periods;
    periods.reserve(tentative_tt.size());
    for (const auto& t : tentative_tt) {
        if (t.period_us > 0) {
            periods.push_back(t.period_us);
        }
    }

    if (!validate_harmonic(periods)) {
        std::string detail =
            "Non-harmonic periods on CPU " + std::to_string(cpu) + ":";
        for (auto p : periods) detail += " " + std::to_string(p);
        error = InfeasibleError(InfeasibleReason::NonHarmonicPeriod, cpu, "",
                                detail);
        return false;
    }

    const uint64_t cpu_hp =
        periods.empty() ? 0 : calculate_hyperperiod(periods);
    if (cpu_hp > UINT32_MAX) {
        error = InfeasibleError(
            InfeasibleReason::TtSlotCapacityExceeded, cpu, "",
            "CPU hyperperiod exceeds 32-bit limit (" + std::to_string(cpu_hp) +
                " us > " + std::to_string(UINT32_MAX) + " us)");
        return false;
    }

    if (cpu_hp > 0) {
        uint64_t cpu_slots = 0;
        for (const auto& t : tentative_tt) {
            if (t.period_us > 0) {
                cpu_slots += cpu_hp / t.period_us;
                if (cpu_slots > MAX_NODE_TT_SLOTS) {
                    error = InfeasibleError(
                        InfeasibleReason::TtSlotCapacityExceeded, cpu, "",
                        "Unrolled TT slots on CPU " + std::to_string(cpu) +
                            " exceed node capacity (" +
                            std::to_string(MAX_NODE_TT_SLOTS) + ")");
                    return false;
                }
            }
        }
    }

    PerCpuSchedule probe_schedule(cpu);
    return place_tt_slots(cpu, tentative_tt, cpu_hp, probe_schedule, error);
}

bool GlobalScheduler::assign_cpus(const std::string& node_id,
                                  std::vector<ClassifiedTask>& tt_tasks,
                                  std::vector<ClassifiedTask>& cbs_tasks,
                                  std::map<int, PerCpuSchedule>& cpu_schedules,
                                  InfeasibleError& error)
{
    // Get available isolated CPUs from node config
    std::vector<int> available_cpus;
    if (node_config_manager_ && node_config_manager_->IsLoaded()) {
        available_cpus = node_config_manager_->GetAvailableCpus(node_id);
    }

    if (available_cpus.empty()) {
        // Fallback: use default CPUs [2, 3] for isolated scheduling
        available_cpus = {2, 3};
        TLOG_WARN("No CPU config for node '", node_id,
                  "', using default isolated CPUs [2, 3]");
    }

    // Sort CPUs highest ID first for deterministic packing (restored legacy
    // order)
    std::sort(available_cpus.begin(), available_cpus.end(),
              std::greater<int>());
    available_cpus.erase(
        std::unique(available_cpus.begin(), available_cpus.end()),
        available_cpus.end());

    // Initialize PerCpuSchedule for each available CPU
    for (int cpu : available_cpus) {
        cpu_schedules[cpu] = PerCpuSchedule(cpu);
    }

    // ① L1 TT tasks: pack workloads onto isolated CPUs in fixed order.
    //    All TT tasks of one workload stay on one CPU; a workload fits when the
    //    per-CPU utilization bound holds, periods remain harmonic, and TT slots
    //    can all be placed within deadlines.
    std::map<std::string, std::vector<size_t>> tt_workload_groups;
    for (size_t i = 0; i < tt_tasks.size(); ++i) {
        tt_workload_groups[tt_tasks[i].workload_id].push_back(i);
    }

    std::map<int, std::vector<ClassifiedTask>> cpu_tt_tasks;
    std::map<std::string, int> tt_workload_cpu;

    // Preserve explicit Phase 0 assignments before placing new workloads.
    for (const auto& [wl_id, task_indices] : tt_workload_groups) {
        int pinned_cpu = -1;
        for (size_t idx : task_indices) {
            const int task_cpu = tt_tasks[idx].assigned_cpu;
            if (task_cpu < 0) continue;
            if (std::find(available_cpus.begin(), available_cpus.end(),
                          task_cpu) == available_cpus.end()) {
                TLOG_ERROR("Pinned TT workload '", wl_id,
                           "' uses unavailable CPU ", task_cpu);
                return false;
            }
            if (pinned_cpu >= 0 && pinned_cpu != task_cpu) {
                TLOG_ERROR("Pinned TT workload '", wl_id,
                           "' spans multiple CPUs");
                return false;
            }
            pinned_cpu = task_cpu;
        }
        if (pinned_cpu >= 0) {
            for (size_t idx : task_indices) {
                tt_tasks[idx].assigned_cpu = pinned_cpu;
                cpu_tt_tasks[pinned_cpu].push_back(tt_tasks[idx]);
            }
            double wl_util = 0.0;
            for (size_t idx : task_indices) {
                if (tt_tasks[idx].period_us > 0) {
                    wl_util += static_cast<double>(tt_tasks[idx].wcet_us) /
                               tt_tasks[idx].period_us;
                }
            }
            cpu_schedules[pinned_cpu].u_tt += wl_util;
            tt_workload_cpu[wl_id] = pinned_cpu;
            TLOG_INFO("  TT workload '", wl_id, "' → CPU ", pinned_cpu,
                      " (pinned, ", task_indices.size(),
                      " tasks, U_tt=", cpu_schedules[pinned_cpu].u_tt, ")");
        }
    }

    for (const auto& [wl_id, task_indices] : tt_workload_groups) {
        if (tt_workload_cpu.count(wl_id) != 0) continue;

        std::vector<ClassifiedTask> wl_tasks;
        wl_tasks.reserve(task_indices.size());
        double wl_util = 0.0;
        for (size_t idx : task_indices) {
            wl_tasks.push_back(tt_tasks[idx]);
            if (tt_tasks[idx].period_us > 0) {
                wl_util += static_cast<double>(tt_tasks[idx].wcet_us) /
                           tt_tasks[idx].period_us;
            }
        }

        int chosen_cpu = -1;
        InfeasibleError last_cpu_error;
        for (int cpu : available_cpus) {
            InfeasibleError cpu_error;
            if (can_fit_tt_workload_on_cpu(
                    cpu, cpu_tt_tasks[cpu], wl_tasks, cpu_schedules[cpu].u_tt,
                    cpu_schedules[cpu].u_cbs, wl_util, cpu_error)) {
                chosen_cpu = cpu;
                break;
            }
            TLOG_DEBUG("TT workload '", wl_id, "' does not fit CPU ", cpu, ": ",
                       cpu_error.details);
            last_cpu_error = cpu_error;
        }

        if (chosen_cpu < 0) {
            error = last_cpu_error;
            if (available_cpus.size() > 1) {
                error.cpu = -1;
            }
            error.details = "TT workload '" + wl_id +
                            "' fits no isolated CPU (" +
                            last_cpu_error.details + ")";
            TLOG_ERROR(error.details);
            return false;
        }

        for (size_t idx : task_indices) {
            tt_tasks[idx].assigned_cpu = chosen_cpu;
            cpu_tt_tasks[chosen_cpu].push_back(tt_tasks[idx]);
        }
        cpu_schedules[chosen_cpu].u_tt += wl_util;
        tt_workload_cpu[wl_id] = chosen_cpu;

        TLOG_INFO("  TT workload '", wl_id, "' → CPU ", chosen_cpu, " (",
                  task_indices.size(), " tasks, U_wl=", wl_util,
                  ", U_tt=", cpu_schedules[chosen_cpu].u_tt, ")");
    }

    // ② L2 CBS tasks: worst-fit decreasing by residual capacity (DDR-007 §3.3)
    //    Sort CBS tasks by utilization (decreasing)
    std::vector<size_t> cbs_indices(cbs_tasks.size());
    std::iota(cbs_indices.begin(), cbs_indices.end(), 0);
    std::stable_sort(
        cbs_indices.begin(), cbs_indices.end(),
        [&cbs_tasks](size_t a, size_t b) {
            double ua = (cbs_tasks[a].period_us > 0)
                ? static_cast<double>(cbs_tasks[a].wcet_us) / cbs_tasks[a].period_us
                : 0.0;
            double ub = (cbs_tasks[b].period_us > 0)
                ? static_cast<double>(cbs_tasks[b].wcet_us) / cbs_tasks[b].period_us
                : 0.0;
            return ua > ub;  // decreasing
        });

    std::map<int, size_t> l2_count;
    for (size_t idx : cbs_indices) {
        double us = (cbs_tasks[idx].period_us > 0)
            ? static_cast<double>(cbs_tasks[idx].wcet_us) / cbs_tasks[idx].period_us
            : 0.0;

        // Find CPU with the most residual capacity (worst-fit)
        int best_cpu = -1;
        double best_residual = -1.0;
        bool has_cpu_below_cap = false;

        for (int cpu : available_cpus) {
            // A CPU past the BPF scan limit could leave a due server unseen.
            if (l2_count[cpu] >= MAX_L2_PER_CPU) continue;
            has_cpu_below_cap = true;
            double residual = available_cbs_bandwidth(cpu_schedules[cpu].u_tt,
                                                      cpu_schedules[cpu].u_cbs);
            if (is_utilization_admissible(cpu_schedules[cpu].u_tt,
                                          cpu_schedules[cpu].u_cbs + us) &&
                residual > best_residual) {
                best_residual = residual;
                best_cpu = cpu;
            }
        }

        if (!has_cpu_below_cap) {
            error = InfeasibleError(
                InfeasibleReason::NoCbsCpu,
                available_cpus.size() == 1 ? available_cpus[0] : -1,
                cbs_tasks[idx].task_id,
                "Every CPU already holds " + std::to_string(MAX_L2_PER_CPU) +
                    " L2 tasks; no CPU for CBS task '" +
                    cbs_tasks[idx].task_id + "'");
            TLOG_ERROR(error.details);
            return false;
        }

        if (best_cpu < 0) {
            error = InfeasibleError(
                InfeasibleReason::UtilizationExceeded,
                available_cpus.size() == 1 ? available_cpus[0] : -1,
                cbs_tasks[idx].task_id,
                "No CPU can accommodate CBS task '" + cbs_tasks[idx].task_id +
                    "' (U_s=" + std::to_string(us) + ")");
            TLOG_ERROR(error.details);
            return false;
        }

        cbs_tasks[idx].assigned_cpu = best_cpu;
        cpu_schedules[best_cpu].u_cbs += us;
        ++l2_count[best_cpu];

        TLOG_INFO("  CBS task '", cbs_tasks[idx].task_id, "' → CPU ", best_cpu,
                  " (U_s=", us, ", residual=", best_residual - us, ")");
    }

    return true;
}

// ---------------------------------------------------------------------------
// Step 3: TT Slot Placement (DDR-007 §3.4)
// ---------------------------------------------------------------------------

bool GlobalScheduler::place_tt_slots(
    int cpu,
    const std::vector<ClassifiedTask>& tt_tasks,
    uint64_t hyperperiod_us,
    PerCpuSchedule& schedule,
    InfeasibleError& error)
{
    if (hyperperiod_us == 0) {
        error = InfeasibleError(InfeasibleReason::TtSlotConflict, cpu, "",
                                "Hyperperiod is zero");
        return false;
    }

    // Sort by deadline (DM ordering — shorter deadline first)
    std::vector<ClassifiedTask> sorted = tt_tasks;
    std::stable_sort(sorted.begin(), sorted.end(),
                     [](const ClassifiedTask& a, const ClassifiedTask& b) {
                         return a.deadline_us < b.deadline_us;
                     });

    // Timeline occupancy tracking: set of occupied intervals [start, end)
    struct Interval {
        uint32_t start;
        uint32_t end;
    };
    std::vector<Interval> occupied;

    auto find_free_slot = [&occupied](uint32_t start, uint32_t duration,
                                       uint32_t deadline_end) -> int32_t {
        uint32_t candidate = start;
        // Scan forward for a gap that can hold 'duration' before deadline_end
        while (candidate + duration <= deadline_end) {
            bool conflict = false;
            for (const auto& occ : occupied) {
                if (candidate < occ.end && candidate + duration > occ.start) {
                    // Jump past this occupied interval
                    candidate = occ.end;
                    conflict = true;
                    break;
                }
            }
            if (!conflict) {
                return static_cast<int32_t>(candidate);
            }
        }
        return -1;  // No free slot found
    };

    for (const auto& task : sorted) {
        if (task.period_us == 0) continue;

        uint64_t repeats = hyperperiod_us / task.period_us;
        for (uint64_t k = 0; k < repeats; ++k) {
            uint32_t frame_start = static_cast<uint32_t>(k * task.period_us);
            uint32_t frame_end   = frame_start + task.deadline_us;
            if (frame_end > hyperperiod_us) {
                frame_end = static_cast<uint32_t>(hyperperiod_us);
            }

            int32_t offset = find_free_slot(frame_start, task.wcet_us, frame_end);
            if (offset < 0) {
                error = InfeasibleError(InfeasibleReason::TtSlotConflict, cpu,
                    task.task_id,
                    "TT slot conflict in frame [" + std::to_string(frame_start) +
                    ", " + std::to_string(frame_end) + ") on CPU " +
                    std::to_string(cpu));
                return false;
            }

            TtSlotPlacement slot;
            slot.workload_id = task.workload_id;
            slot.task_id     = task.task_id;
            slot.offset_us   = static_cast<uint32_t>(offset);
            slot.duration_us = task.wcet_us;
            slot.deadline_us = task.deadline_us;
            slot.max_dmiss   = task.max_dmiss;
            slot.cpu         = cpu;

            schedule.tt_slots.push_back(slot);
            occupied.push_back({static_cast<uint32_t>(offset),
                                static_cast<uint32_t>(offset) + task.wcet_us});
        }
    }

    // Sort slots by offset for gap computation
    std::sort(schedule.tt_slots.begin(), schedule.tt_slots.end(),
        [](const TtSlotPlacement& a, const TtSlotPlacement& b) {
            return a.offset_us < b.offset_us;
        });

    TLOG_INFO("  CPU ", cpu, ": placed ", schedule.tt_slots.size(),
              " TT slots in hyperperiod ", hyperperiod_us, "us");
    return true;
}

// ---------------------------------------------------------------------------
// Step 4-A: Gap Extraction (DDR-007 §3.5)
// ---------------------------------------------------------------------------

std::vector<GapInterval> GlobalScheduler::compute_gaps(
    const std::vector<TtSlotPlacement>& slots,
    uint64_t hyperperiod_us)
{
    std::vector<GapInterval> gaps;
    uint32_t cursor = 0;

    // Slots must be sorted by offset (done in place_tt_slots)
    for (const auto& slot : slots) {
        if (cursor < slot.offset_us) {
            GapInterval gap;
            gap.start_us  = cursor;
            gap.end_us    = slot.offset_us;
            gap.length_us = slot.offset_us - cursor;
            gaps.push_back(gap);
        }
        uint32_t slot_end = slot.offset_us + slot.duration_us;
        if (slot_end > cursor) {
            cursor = slot_end;
        }
    }

    // Trailing gap after last slot
    if (cursor < static_cast<uint32_t>(hyperperiod_us)) {
        GapInterval gap;
        gap.start_us  = cursor;
        gap.end_us    = static_cast<uint32_t>(hyperperiod_us);
        gap.length_us = static_cast<uint32_t>(hyperperiod_us) - cursor;
        gaps.push_back(gap);
    }

    return gaps;
}

// ---------------------------------------------------------------------------
// Step 4-B/C/D: CBS Budget Allocation (DDR-007 §3.5)
// ---------------------------------------------------------------------------

bool GlobalScheduler::allocate_cbs_budgets(
    int cpu,
    const std::vector<ClassifiedTask>& cbs_tasks,
    double u_tt,
    const std::vector<GapInterval>& gaps,
    PerCpuSchedule& schedule,
    InfeasibleError& error)
{
    double u_avail = available_cbs_bandwidth(u_tt, 0.0);

    if (u_avail <= 0.0) {
        error = InfeasibleError(InfeasibleReason::NoCbsBandwidth, cpu, "",
            "No residual bandwidth on CPU " + std::to_string(cpu) +
            " (U_tt=" + std::to_string(u_tt) + ")");
        return false;
    }

    // Check minimum gap condition
    if (!gaps.empty()) {
        uint32_t min_gap = gaps[0].length_us;
        for (const auto& g : gaps) {
            if (g.length_us < min_gap) min_gap = g.length_us;
        }
        if (min_gap < CBS_MIN_EXEC_US) {
            TLOG_WARN("CPU ", cpu, ": minimum gap ", min_gap,
                      "us < CBS_MIN_EXEC_US (", CBS_MIN_EXEC_US, "us)");
        }
    }

    // Sort CBS tasks by utilization (decreasing) for fail-fast (DDR-007 §3.5 4-D)
    std::vector<ClassifiedTask> sorted = cbs_tasks;
    std::sort(sorted.begin(), sorted.end(),
        [](const ClassifiedTask& a, const ClassifiedTask& b) {
            double ua = (a.period_us > 0)
                ? static_cast<double>(a.wcet_us) / a.period_us : 0.0;
            double ub = (b.period_us > 0)
                ? static_cast<double>(b.wcet_us) / b.period_us : 0.0;
            return ua > ub;
        });

    double u_alloc = 0.0;

    for (const auto& task : sorted) {
        double us = (task.period_us > 0)
            ? static_cast<double>(task.wcet_us) / task.period_us : 0.0;

        if (u_alloc + us > u_avail + U_EPSILON) {
            // L2 is SafetyCritical — cannot reject silently (DDR-007 §3.5 4-D)
            error = InfeasibleError(InfeasibleReason::SafetyCbsExceeded, cpu,
                task.task_id,
                "CBS task '" + task.task_id + "' requires U_s=" +
                std::to_string(us) + " but only " +
                std::to_string(u_avail - u_alloc) + " available on CPU " +
                std::to_string(cpu));
            return false;
        }

        CbsAllocation alloc;
        alloc.workload_id = task.workload_id;
        alloc.task_id     = task.task_id;
        alloc.budget_us   = task.wcet_us;      // Cs = WCET
        alloc.period_us   = task.period_us;     // Ts = MIT
        alloc.deadline_us = task.deadline_us;
        alloc.max_dmiss   = task.max_dmiss;
        alloc.cpu         = cpu;

        schedule.cbs_allocations.push_back(alloc);
        u_alloc += us;
    }

    schedule.u_cbs = u_alloc;

    TLOG_INFO("  CPU ", cpu, ": allocated ", schedule.cbs_allocations.size(),
              " CBS budgets (U_cbs=", u_alloc,
              ", U_total=", u_tt + u_alloc + U_OVERHEAD, ")");
    return true;
}

// ---------------------------------------------------------------------------
// Step 5: Build HierarchicalScheduleTable (DDR-007 §3.6)
// ---------------------------------------------------------------------------

timpani::node::v1::HierarchicalScheduleTable GlobalScheduler::build_table(
    const std::string& node_id,
    const std::map<int, PerCpuSchedule>& cpu_schedules,
    uint64_t hyperperiod_us)
{
    HierarchicalScheduleTable table;
    table.set_table_id("table_v1");
    table.set_node_id(node_id);
    table.set_hyperperiod_us(static_cast<uint32_t>(hyperperiod_us));

    // epoch_ns is left unset here: one common epoch is applied to every
    // table of a publication batch by PublicationCoordinator (DDR-004 §9).

    int total_tt = 0;
    int total_cbs = 0;

    for (const auto& [cpu_id, sched] : cpu_schedules) {
        // Skip CPUs with no assignments
        if (sched.tt_slots.empty() && sched.cbs_allocations.empty()) {
            continue;
        }

        // One PartitionConfig per isolated CPU (DDR-007 §3.6)
        PartitionConfig* partition = table.add_partitions();
        partition->set_partition_id("isolated-" + std::to_string(cpu_id));

        CpuSetSpec* cpuset = partition->mutable_cpuset();
        cpuset->add_cpus(static_cast<uint32_t>(cpu_id));
        cpuset->set_isolated(true);

        // Single layer with both TT slots and CBS entries
        LayerConfig* layer = partition->add_layers();
        layer->set_layer_index(1);
        layer->set_model(ExecutionModel::TIME_TRIGGERED);

        // Populate TT slots
        for (const auto& slot : sched.tt_slots) {
            TtSlot* tt = layer->add_tt_slots();
            tt->set_workload_id(slot.workload_id);
            tt->set_task_id(slot.task_id);
            tt->set_offset_us(slot.offset_us);
            tt->set_duration_us(slot.duration_us);
            tt->set_deadline_us(slot.deadline_us);
            tt->set_cpu(static_cast<uint32_t>(slot.cpu));
            tt->set_current_limit(slot.max_dmiss);
            tt->set_workload_id_hash(fnv1a_hash(slot.workload_id.c_str()));
            tt->set_task_id_hash(fnv1a_hash(slot.task_id.c_str()));
            ++total_tt;
        }

        // Populate CBS entries
        for (const auto& alloc : sched.cbs_allocations) {
            CbsConfig* cbs = layer->add_cbs_entries();
            cbs->set_workload_id(alloc.workload_id);
            cbs->set_task_id(alloc.task_id);
            cbs->set_budget_us(alloc.budget_us);
            cbs->set_period_us(alloc.period_us);
            cbs->set_deadline_us(alloc.deadline_us);
            cbs->set_current_limit(alloc.max_dmiss);
            cbs->set_workload_id_hash(fnv1a_hash(alloc.workload_id.c_str()));
            cbs->set_task_id_hash(fnv1a_hash(alloc.task_id.c_str()));
            ++total_cbs;
        }
    }

    TLOG_INFO("BuildScheduleTable: node='", node_id,
              "' partitions=", table.partitions_size(),
              " tt_slots=", total_tt,
              " cbs_entries=", total_cbs,
              " hyperperiod=", hyperperiod_us, "us");

    return table;
}

// ---------------------------------------------------------------------------
// Math utilities
// ---------------------------------------------------------------------------

uint64_t GlobalScheduler::gcd(uint64_t a, uint64_t b)
{
    while (b != 0) {
        uint64_t temp = b;
        b = a % b;
        a = temp;
    }
    return a;
}

uint64_t GlobalScheduler::lcm(uint64_t a, uint64_t b)
{
    if (a == 0 || b == 0) return 0;
    return (a / gcd(a, b)) * b;
}

uint64_t GlobalScheduler::calculate_hyperperiod(
    const std::vector<uint64_t>& periods)
{
    if (periods.empty()) return 0;

    uint64_t result = periods[0];
    for (size_t i = 1; i < periods.size(); ++i) {
        if (result > UINT32_MAX || periods[i] > UINT32_MAX) {
            return static_cast<uint64_t>(UINT32_MAX) + 1;
        }
        uint64_t g = gcd(result, periods[i]);
        uint64_t a = result / g;
        // Stop as soon as the running LCM exceeds UINT32_MAX to prevent uint64 overflow
        if (periods[i] > 0 && a > UINT32_MAX / periods[i]) {
            return static_cast<uint64_t>(UINT32_MAX) + 1;
        }
        result = a * periods[i];
    }
    return result;
}

bool GlobalScheduler::validate_harmonic(const std::vector<uint64_t>& periods)
{
    if (periods.size() <= 1) return true;

    // Deduplicate and sort
    std::set<uint64_t> unique_set(periods.begin(), periods.end());
    std::vector<uint64_t> sorted(unique_set.begin(), unique_set.end());
    std::sort(sorted.begin(), sorted.end());

    // Harmonic condition: for every pair, the larger must be divisible by the smaller
    for (size_t i = 0; i < sorted.size(); ++i) {
        for (size_t j = i + 1; j < sorted.size(); ++j) {
            if (sorted[j] % sorted[i] != 0) {
                TLOG_WARN("Non-harmonic periods: ", sorted[i], " and ", sorted[j]);
                return false;
            }
        }
    }
    return true;
}

uint64_t GlobalScheduler::fnv1a_hash(const char* s)
{
    uint64_t hash = 14695981039346656037ULL;
    while (*s) {
        hash ^= static_cast<uint64_t>(static_cast<unsigned char>(*s++));
        hash *= 1099511628211ULL;
    }
    return hash;
}
