// SPDX-FileCopyrightText: Copyright 2026 LG Electronics Inc.
// SPDX-License-Identifier: MIT

#pragma once

#include <cstdint>
#include <mutex>
#include <set>

namespace timpani {
namespace node {

/**
 * @brief One DMISS report per workload, for TT slots and L2 sources alike.
 *
 * A deadline miss is judged per task: each task has its own count and its
 * own limit (current_limit). The report is gated per workload, because
 * Pullpiri handles a deadline-miss fault per workload: once one task of a
 * workload reported, a report of another task of the same workload has no
 * use while Pullpiri handles the first one. Such a miss is still counted
 * and logged on the node.
 *
 * FaultMonitor (TT path) and EvtRuntime (L2 path) ask the same gate, so a
 * workload with both kinds of task is reported once. reset() opens the
 * gate again when a new table starts a fresh monitoring cycle.
 *
 * Safe to call from several threads.
 */
class DmissReportGate
{
  public:
    /// True for the first claim of the workload since the last reset: the
    /// caller sends the report. False: the workload was already reported.
    bool claim(uint64_t workload_id_hash)
    {
        std::lock_guard<std::mutex> lock(mu_);
        return reported_.insert(workload_id_hash).second;
    }

    bool is_reported(uint64_t workload_id_hash) const
    {
        std::lock_guard<std::mutex> lock(mu_);
        return reported_.count(workload_id_hash) != 0;
    }

    /// Forgets every report (a new table replaces the old one).
    void reset()
    {
        std::lock_guard<std::mutex> lock(mu_);
        reported_.clear();
    }

  private:
    mutable std::mutex mu_;
    std::set<uint64_t> reported_;
};

}  // namespace node
}  // namespace timpani
