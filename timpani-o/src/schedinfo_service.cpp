/*
 * SPDX-FileCopyrightText: Copyright 2026 LG Electronics Inc.
 * SPDX-License-Identifier: MIT
 */

#include <cstring>
#include <iomanip>

#include "tlog.h"
#include "schedinfo_service.h"

namespace {

// Linux comm limit (TASK_COMM_LEN - 1): TIMPANI-N finds the worker by name.
constexpr size_t MAX_TASK_ID_LEN = 15;
constexpr const char* NO_VALUE = "-";

InfeasibleError ParamInvalid(const std::string& task, const std::string& detail)
{
    return InfeasibleError(InfeasibleReason::ParamInvalid, -1, task, detail);
}

// FR-O-003 for one L2 task. P1 has no MIT field: the period is the MIT.
std::optional<InfeasibleError> ValidateL2Task(const TaskInfo& task)
{
    const std::string& name = task.name();
    if (name.empty() || name.size() > MAX_TASK_ID_LEN) {
        return ParamInvalid(name, "task name must be 1..15 bytes");
    }
    if (task.period() <= 0) {
        return ParamInvalid(name, "period (MIT) must be > 0");
    }
    if (task.runtime() <= 0) {
        return ParamInvalid(name, "runtime must be > 0");
    }
    if (task.deadline() < 0 || task.max_dmiss() < 0) {
        return ParamInvalid(name, "deadline and max_dmiss must be >= 0");
    }
    const int32_t deadline =
        task.deadline() == 0 ? task.period() : task.deadline();
    if (deadline > task.period()) {
        return ParamInvalid(name, "deadline must not exceed period (MIT)");
    }
    if (task.runtime() > deadline) {
        return ParamInvalid(name, "runtime must not exceed deadline");
    }
    return std::nullopt;
}

// Runs before the uint32 casts of ConvertToClassifiedTasks.
std::optional<InfeasibleError> ValidateL2Request(const SchedInfo& request)
{
    std::set<std::string> names;
    for (const auto& task : request.tasks()) {
        if (auto error = ValidateL2Task(task)) return error;
        if (!names.insert(task.name()).second) {
            return ParamInvalid(task.name(), "task name used twice");
        }
    }
    return std::nullopt;
}

// The scheduler may fail on a task of a stored workload; task= names only a
// task of the rejected request (the detail keeps the scheduler's text).
InfeasibleError WithRequestTaskOnly(const InfeasibleError& error,
                                    const SchedInfo& request)
{
    for (const auto& task : request.tasks()) {
        if (task.name() == error.task_id) return error;
    }
    InfeasibleError copy = error;
    copy.task_id.clear();
    return copy;
}

// One line per reject (FR-O-004, P1 log part); Pullpiri only sees -1.
Status RejectWorkload(Response* reply, const InfeasibleError& error,
                      const std::string& workload_id,
                      const std::string& node_id)
{
    TLOG_ERROR("Workload rejected: reason=",
               infeasible_reason_code(error.reason), " workload=", workload_id,
               " node=", node_id.empty() ? NO_VALUE : node_id,
               " task=", error.task_id.empty() ? NO_VALUE : error.task_id,
               " detail=", error.details);
    reply->set_status(-1);
    return Status::OK;
}

}  // namespace

// ---------------------------------------------------------------------------
// SchedInfoServiceImpl
// ---------------------------------------------------------------------------

SchedInfoServiceImpl::SchedInfoServiceImpl(
    std::shared_ptr<NodeConfigManager> node_config_manager)
    : node_config_manager_(node_config_manager),
      schedule_changed_(false)
{
    TLOG_INFO("SchedInfoServiceImpl created with GlobalScheduler (DDR-007)");

    global_scheduler_ =
        std::make_shared<GlobalScheduler>(node_config_manager_);

    if (node_config_manager_ && node_config_manager_->IsLoaded()) {
        TLOG_INFO("Node configuration loaded with ",
                  node_config_manager_->GetAllNodes().size(), " nodes");
    } else {
        TLOG_INFO("Using default node configuration");
    }
}

Status SchedInfoServiceImpl::AddSchedInfo(ServerContext* context,
                                          const SchedInfo* request,
                                          Response* reply)
{
    if (phase0_) {
        reply->set_status(
            SubmitPhase0Update(Phase0Operation::Add, {*request}) ? 0 : -1);
        return Status::OK;
    }
    TLOG_INFO("Received SchedInfo: ", request->workload_id(), " with ",
              request->tasks_size(), " tasks");

    // Print detailed task information
    for (int i = 0; i < request->tasks_size(); i++) {
        const auto& task = request->tasks(i);
        TLOG_DEBUG("Task ", i, ": ", task.name());
        TLOG_DEBUG("  Priority: ", task.priority());
        TLOG_DEBUG("  Policy: ", task.policy());
        TLOG_DEBUG("  CPU Affinity: 0x", std::setfill('0'), std::setw(16),
                   std::hex, task.cpu_affinity(), std::dec);
        TLOG_DEBUG("  Period: ", task.period());
        TLOG_DEBUG("  Runtime: ", task.runtime());
        TLOG_DEBUG("  Deadline: ", task.deadline());
        TLOG_DEBUG("  Release Time: ", task.release_time());
        TLOG_DEBUG("  Max Deadline Misses: ", task.max_dmiss());
        TLOG_DEBUG("  Node ID: ", task.node_id());
    }

    // Schedule table generation logic remains below...

    // ── Step 1: Classify workload by TemporalClass (DDR-007 §3.2) ──
    const std::string& workload_id = request->workload_id();
    Mechanism mechanism;
    switch (request->temporal_class()) {
        case TemporalClass::TEMPORAL_PERIODIC:
            mechanism = Mechanism::TT;
            TLOG_INFO("Workload '", workload_id,
                      "' classified as L1 (TT — Time-Triggered)");
            break;
        case TemporalClass::TEMPORAL_SPORADIC:
            mechanism = Mechanism::CBS;
            TLOG_INFO("Workload '", workload_id,
                      "' classified as L2 (CBS — Constant Bandwidth Server)");
            break;
        default:
            return RejectWorkload(reply,
                                  ParamInvalid("", "unknown temporal_class"),
                                  workload_id, "");
    }

    std::string node_id;
    if (auto error = ResolveWorkloadNode(*request, node_id)) {
        return RejectWorkload(reply, *error, workload_id, "");
    }

    if (mechanism == Mechanism::CBS) {
        if (auto error = ValidateL2Request(*request)) {
            return RejectWorkload(reply, *error, workload_id, node_id);
        }
    }

    std::vector<ClassifiedTask> classified =
        ConvertToClassifiedTasks(request, mechanism);

    std::unique_lock<std::shared_mutex> lock(schedule_mutex_);

    // Names are compared with the stored map, so this needs the lock.
    if (mechanism == Mechanism::CBS) {
        if (auto error = FindNodeNameClash(*request, node_id)) {
            return RejectWorkload(reply, *error, workload_id, node_id);
        }
    }

    InfeasibleError error;
    if (!StoreAndRegenerate(workload_id, node_id, std::move(classified),
                            error)) {
        return RejectWorkload(reply, WithRequestTaskOnly(error, *request),
                              workload_id, node_id);
    }

    schedule_changed_ = true;

    TLOG_INFO("Successfully scheduled workload '", workload_id, "' (",
              workload_tasks_.size(), " total workload(s), ",
              schedule_tables_.size(), " node(s))");

    reply->set_status(0);
    return Status::OK;
}

// A workload is bound to exactly one node (DDR-001): every task must carry
// the same, non-empty node_id.
std::optional<InfeasibleError> SchedInfoServiceImpl::ResolveWorkloadNode(
    const SchedInfo& request, std::string& node_id)
{
    if (request.tasks_size() == 0) {
        return ParamInvalid("", "workload has no tasks");
    }

    std::set<std::string> node_ids;
    for (const auto& task : request.tasks()) {
        node_ids.insert(task.node_id());
    }

    if (node_ids.count("")) {
        return ParamInvalid("", "task(s) without node_id");
    }

    if (node_ids.size() != 1) {
        return ParamInvalid("", "workload spans " +
                                    std::to_string(node_ids.size()) +
                                    " nodes; it must be bound to one node");
    }

    node_id = *node_ids.begin();
    return std::nullopt;
}

// TIMPANI-N keys the Event slot and the thread lookup by task name, so an L2
// name must be unique on its node. The same workload_id is an update and
// does not clash with itself. Caller holds schedule_mutex_.
std::optional<InfeasibleError> SchedInfoServiceImpl::FindNodeNameClash(
    const SchedInfo& request, const std::string& node_id) const
{
    std::set<std::string> names;
    for (const auto& task : request.tasks()) {
        names.insert(task.name());
    }

    for (const auto& [wl_id, entry] : workload_tasks_) {
        if (wl_id == request.workload_id() || entry.node_id != node_id) {
            continue;
        }
        for (const auto& task : entry.tasks) {
            if (names.count(task.task_id) != 0) {
                return ParamInvalid(task.task_id,
                                    "task name already used by workload '" +
                                        wl_id + "' on this node");
            }
        }
    }
    return std::nullopt;
}

// On failure the stored map is put back exactly as it was. The tables need
// no second regeneration: RegenerateAllSchedules replaces them only on
// success (FR-O-005).
bool SchedInfoServiceImpl::StoreAndRegenerate(const std::string& workload_id,
                                              const std::string& node_id,
                                              std::vector<ClassifiedTask> tasks,
                                              InfeasibleError& error)
{
    std::optional<WorkloadEntry> previous;
    auto existing = workload_tasks_.find(workload_id);
    if (existing != workload_tasks_.end()) {
        previous = existing->second;
    }

    WorkloadEntry entry;
    entry.node_id = node_id;
    entry.tasks = std::move(tasks);
    workload_tasks_[workload_id] = std::move(entry);

    if (RegenerateAllSchedules(error)) {
        return true;
    }

    if (previous) {
        workload_tasks_[workload_id] = std::move(*previous);
    } else {
        workload_tasks_.erase(workload_id);
    }
    return false;
}

bool SchedInfoServiceImpl::RegenerateAllSchedules(InfeasibleError& error)
{
    // Collect all target nodes across all workloads, plus any previously scheduled nodes
    // so nodes with 0 remaining tasks receive an empty table.
    std::set<std::string> all_nodes;
    for (const auto& [wl_id, entry] : workload_tasks_) {
        all_nodes.insert(entry.node_id);
    }
    for (const auto& [node_id, table] : schedule_tables_) {
        all_nodes.insert(node_id);
    }

    ScheduleTableMap new_tables;

    for (const auto& node_id : all_nodes) {
        // Gather the classified tasks of every workload bound to this node
        std::vector<ClassifiedTask> all_tasks;
        for (const auto& [wl_id, entry] : workload_tasks_) {
            if (entry.node_id == node_id) {
                all_tasks.insert(all_tasks.end(),
                                 entry.tasks.begin(), entry.tasks.end());
            }
        }

        auto result = global_scheduler_->generate_schedule(node_id, all_tasks);

        if (std::holds_alternative<InfeasibleError>(result)) {
            error = std::get<InfeasibleError>(result);
            error.details = "node '" + node_id + "': " + error.details;
            return false;
        }

        new_tables[node_id] =
            std::move(std::get<timpani::node::v1::HierarchicalScheduleTable>(result));
    }

    schedule_tables_ = std::move(new_tables);
    return true;
}

std::vector<ClassifiedTask> SchedInfoServiceImpl::ConvertToClassifiedTasks(
    const SchedInfo* request, Mechanism mechanism)
{
    std::vector<ClassifiedTask> tasks;
    tasks.reserve(request->tasks_size());

    for (int i = 0; i < request->tasks_size(); i++) {
        const auto& grpc_task = request->tasks(i);

        ClassifiedTask ct;
        ct.workload_id = request->workload_id();
        ct.task_id     = grpc_task.name();
        ct.mechanism   = mechanism;
        ct.period_us   = static_cast<uint32_t>(grpc_task.period());
        ct.wcet_us     = static_cast<uint32_t>(grpc_task.runtime());
        ct.deadline_us = static_cast<uint32_t>(grpc_task.deadline());
        ct.assigned_cpu = -1;
        ct.max_dmiss    = static_cast<uint32_t>(grpc_task.max_dmiss());

        // Use period as deadline if deadline is not set
        if (ct.deadline_us == 0 && ct.period_us > 0) {
            ct.deadline_us = ct.period_us;
        }

        tasks.push_back(ct);
    }

    return tasks;
}

ScheduleTableMap SchedInfoServiceImpl::GetScheduleTables(bool* changed)
{
    if (phase0_) {
        std::lock_guard<std::mutex> lock(phase0_->mutex);
        if (changed) {
            *changed = phase0_->changed;
            phase0_->changed = false;
        }
        if (!phase0_->confirmed) return {};
        return {{phase0_->node_id, phase0_->confirmed->table}};
    }
    std::shared_lock<std::shared_mutex> lock(schedule_mutex_);
    if (changed) {
        *changed = schedule_changed_;
        schedule_changed_ = false;
    }
    return schedule_tables_;
}

int SchedInfoServiceImpl::SchedPolicyToInt(SchedPolicy policy)
{
    switch (policy) {
        case SchedPolicy::NORMAL: return 0;
        case SchedPolicy::FIFO:   return 1;
        case SchedPolicy::RR:     return 2;
        default:                  return -1;
    }
}

// ---------------------------------------------------------------------------
// SchedInfoServer
// ---------------------------------------------------------------------------

SchedInfoServer::SchedInfoServer(std::shared_ptr<NodeConfigManager> node_config_manager)
    : service_(node_config_manager), server_(nullptr), server_thread_(nullptr)
{
    TLOG_INFO("SchedInfoServer created with node configuration");
}

SchedInfoServer::~SchedInfoServer() { Stop(); }

bool SchedInfoServer::Start(int port, std::vector<grpc::Service*> additional_services)
{
    std::string server_addr = "0.0.0.0:" + std::to_string(port);

    ServerBuilder builder;
    builder.AddListeningPort(server_addr, grpc::InsecureServerCredentials());
    builder.AddChannelArgument(GRPC_ARG_ALLOW_REUSEPORT, 0);
    builder.RegisterService(&service_);
    for (auto* s : additional_services) {
        if (s) builder.RegisterService(s);
    }

    server_ = builder.BuildAndStart();
    if (!server_) {
        TLOG_ERROR("Failed to start SchedInfoService on ", server_addr);
        return false;
    }

    server_thread_ =
        std::make_unique<std::thread>([this]() { server_->Wait(); });
    return true;
}

void SchedInfoServer::Stop()
{
    if (server_) {
        server_->Shutdown();
    }
    if (server_thread_ && server_thread_->joinable()) {
        server_thread_->join();
    }
}

ScheduleTableMap SchedInfoServer::GetScheduleTables(bool* changed)
{
    return service_.GetScheduleTables(changed);
}

void SchedInfoServer::DumpSchedInfo()
{
    auto tables = service_.GetScheduleTables();

    if (tables.empty()) {
        TLOG_INFO("No schedule tables available");
        return;
    }

    TLOG_INFO("Dumping ScheduleTableMap:");
    for (const auto& [node_id, table] : tables) {
        TLOG_INFO("Node: ", node_id,
                  " partitions=", table.partitions_size(),
                  " hyperperiod=", table.hyperperiod_us(), "us");
        for (int p = 0; p < table.partitions_size(); ++p) {
            const auto& part = table.partitions(p);
            TLOG_DEBUG("  Partition: ", part.partition_id(),
                        " cpuset=", "[ ", [&part] {
                            std::string cpus;
                            for (int c = 0; c < part.cpuset().cpus_size(); ++c) {
                                cpus += std::to_string(part.cpuset().cpus(c)) + " ";
                            }
                            return cpus.empty() ? "none" : cpus;
                        }(), "]");
            for (int l = 0; l < part.layers_size(); ++l) {
                const auto& layer = part.layers(l);
                TLOG_DEBUG("    Layer ", l, ": model=", layer.model());
                TLOG_DEBUG("    TT slots: ", layer.tt_slots_size(),
                           ", CBS entries: ", layer.cbs_entries_size());
                for (int s = 0; s < layer.tt_slots_size(); ++s) {
                    const auto& slot = layer.tt_slots(s);
                    TLOG_DEBUG("      TT Slot: task_id=", slot.task_id(),
                               ", offset=", slot.offset_us(), "us",
                               ", duration=", slot.duration_us(), "us",
                               ", deadline=", slot.deadline_us(), "us",
                               ", CPU=", slot.cpu());
                }
                for (int c = 0; c < layer.cbs_entries_size(); ++c) {
                    const auto& cbs = layer.cbs_entries(c);
                    TLOG_DEBUG("      CBS Entry: task_id=", cbs.task_id(),
                               ", budget=", cbs.budget_us(), "us",
                               ", period=", cbs.period_us(), "us",
                               ", deadline=", cbs.deadline_us(), "us");
                }
            }
        }
    }
}

bool SchedInfoServiceImpl::RemoveWorkload(const std::string& workload_id, std::string* resolved_id, bool trigger_push)
{
    if (phase0_) {
        return RemovePhase0Workload(workload_id, resolved_id, trigger_push);
    }
    std::unique_lock<std::shared_mutex> lock(schedule_mutex_);
    auto existing_it = workload_tasks_.find(workload_id);
    if (existing_it == workload_tasks_.end()) {
        for (auto it = workload_tasks_.begin(); it != workload_tasks_.end(); ++it) {
            uint64_t h = GlobalScheduler::fnv1a_hash(it->first.c_str());
            if (std::to_string(h) == workload_id ||
                (workload_id.rfind("0x", 0) == 0 && std::stoull(workload_id, nullptr, 16) == h)) {
                existing_it = it;
                TLOG_INFO("Resolved hashed workload_id '", workload_id, "' to actual name '", existing_it->first, "'");
                break;
            }
        }
    }

    if (existing_it != workload_tasks_.end()) {
        if (resolved_id) {
            *resolved_id = existing_it->first;
        }
        std::string actual_id = existing_it->first;
        workload_tasks_.erase(existing_it);

        InfeasibleError error;
        if (!RegenerateAllSchedules(error)) {
            TLOG_ERROR(
                "Failed to regenerate schedules after removing workload '",
                actual_id, "': ", error.details);
            return false;
        } else {
            if (trigger_push) {
                schedule_changed_ = true;
            }
            TLOG_INFO("Removed workload '", actual_id, "' from local schedule state due to STOP policy. trigger_push=", trigger_push);
            return true;
        }
    } else {
        TLOG_WARN("STOP policy received for unknown workload '", workload_id, "'.");
        return false;
    }
}
