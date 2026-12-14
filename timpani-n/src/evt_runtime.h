// SPDX-FileCopyrightText: Copyright 2026 LG Electronics Inc.
// SPDX-License-Identifier: MIT

#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "deadline_monitor.h"
#include "dmiss_report_gate.h"
#include "evt_fault_poller.h"
#include "evt_shm_owner.h"

namespace timpani {
namespace node {

/// Settings of an EvtRuntime; the defaults are the daemon's.
struct EvtRuntimeConfig {
    std::string shm_name = EvtShmOwner::DEFAULT_SHM_NAME;
    uint64_t scan_period_ns = DeadlineMonitor::SCAN_PERIOD_NS;
    int monitor_priority = DeadlineMonitor::FIFO_PRIORITY;
    uint64_t poll_period_ns = EvtFaultPoller::POLL_PERIOD_NS;
    /// Log sink of the runtime, tracker and poller; empty = stderr.
    EvtLogSink log;
    /// Asked before a DMISS report is forwarded, so a workload that a TT
    /// slot or another L2 source already reported is not reported again.
    /// Not owned; must outlive the runtime. Null = every source reports.
    DmissReportGate* dmiss_gate = nullptr;
};

/// One L2 source as a table apply bound it: CbsConfig plus the worker
/// that was switched to SCHED_EXT.
struct EvtBinding {
    std::string task_name;  ///< CbsConfig.task_id, name of the worker
    std::string workload_id;
    uint64_t workload_id_hash = 0;
    uint64_t task_id_hash = 0;
    uint32_t deadline_us = 0;    ///< D, > 0
    uint32_t period_us = 0;      ///< CbsConfig.period_us = MIT = T_s, > 0
    uint32_t current_limit = 0;  ///< DMISS limit, 0 = none
    int32_t worker_id = 0;       ///< pid or tid that was switched
};

/// One fault report of an L2 source with the identity known for it.
struct EvtRuntimeReport {
    EvtFaultKind kind = EvtFaultKind::DMISS;
    uint32_t count = 0;
    std::string task_name;
    std::string workload_id;
    uint64_t workload_id_hash = 0;
    uint64_t task_id_hash = 0;
    uint32_t current_limit = 0;
};

using EvtReportCallback = std::function<void(const EvtRuntimeReport&)>;

/**
 * @brief Daemon side of the L2 Event object (feature 008 P1) behind a few
 *        calls for main.cpp: owns EvtShmOwner, DeadlineMonitor and the
 *        EvtFaultTracker / EvtFaultPoller pair.
 *
 * Table apply: begin_table() pins every CBS name, bind_source() activates
 * a source after its worker was switched to SCHED_EXT, finish_table()
 * deactivates every active source the apply did not bind. A source whose
 * D, MIT and worker are unchanged keeps its activation (LLD §5.6, retained
 * binding). Removal deactivates with KEEP_RUNNING (worker alive, LLD §5.6
 * protocol 5) and stops the reports of the source.
 *
 * If the object cannot be created, the runtime stays usable: every call
 * logs or returns false and every L2 source stays inactive.
 */
class EvtRuntime
{
  public:
    explicit EvtRuntime(EvtReportCallback on_report,
                        EvtRuntimeConfig config = EvtRuntimeConfig());
    ~EvtRuntime();  ///< stop()

    EvtRuntime(const EvtRuntime&) = delete;
    EvtRuntime& operator=(const EvtRuntime&) = delete;

    /// Creates the object and starts the monitor and the poller. Returns
    /// false (and logs) if any of them fails; the runtime then holds no
    /// object. Call once.
    bool start();

    /// Stops the poller and the monitor, then deactivates and removes the
    /// object. Safe to call twice.
    void stop();

    bool available() const;  ///< object created and threads running

    /// Starts an apply round: pins each CBS task name. Returns the names
    /// that got no slot (also logged); the caller reports them as apply
    /// errors. Empty when the runtime holds no object.
    std::vector<std::string> begin_table(
        const std::vector<std::string>& cbs_task_names);

    /// Activates @binding (fresh generation) or keeps a retained one, and
    /// registers it for reports. False (and logged) if it stays inactive.
    bool bind_source(const EvtBinding& binding);

    /// Ends the round: deactivates every active source not bound since
    /// begin_table(). Returns their names.
    std::vector<std::string> finish_table();

    /// Recovery STOP: deactivates the active sources of @workload_id.
    std::vector<std::string> remove_workload(const std::string& workload_id);

    bool is_active(const std::string& task_name) const;

    /// Mapped object for inspection, nullptr when unavailable.
    const timpani_evt_shm* object() const;

  private:
    struct Source {
        EvtBinding binding;
        bool active = false;
        bool bound_in_round = false;
    };

    void log(const std::string& line) const;
    bool start_threads_locked();
    bool activate_locked(const EvtBinding& binding, Source& src);
    void deactivate_locked(const std::string& name, Source& src);
    void forward(const EvtFaultReport& report) const;
    bool workload_dmiss_already_reported(const EvtRuntimeReport& report) const;

    const EvtReportCallback on_report_;
    const EvtRuntimeConfig config_;
    mutable std::mutex mu_;  // guards everything below
    EvtShmOwner owner_;
    std::unique_ptr<DeadlineMonitor> monitor_;
    std::unique_ptr<EvtFaultTracker> tracker_;
    std::unique_ptr<EvtFaultPoller> poller_;
    std::map<std::string, Source> sources_;  // kept after removal: identity
};

}  // namespace node
}  // namespace timpani
