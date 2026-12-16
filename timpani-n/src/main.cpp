// SPDX-FileCopyrightText: Copyright 2026 LG Electronics Inc.
// SPDX-License-Identifier: MIT

#include <dirent.h>
#include <errno.h>
#include <getopt.h>
#include <sched.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include <cctype>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <set>
#include <utility>
#include <vector>

#include "bpf_loader.h"
#include "bpf_replenish_port.h"
#include "evt_runtime.h"
#include "fault_monitor.h"
#ifdef CONFIG_TRACE_BPF_EVENT
#include "gpdata_writer.h"
#endif
#include "grpc/node_client.h"
#include "late_binding.h"
#include "phase0_attempt.h"
#include "phase0_prepare.h"
#include "replenish_kicker.h"
#include "replenish_report.h"
#include "replenisher.h"
#ifdef CONFIG_TRACE_BPF_EVENT
#include "schedstat_monitor.h"
#endif
#include "task_name_map.h"
#include "task_registry.h"
#include "timer_master.h"
#include "version.h"

volatile sig_atomic_t g_shutdown = 0;

void signal_handler(int /* signum */) { g_shutdown = 1; }

// Set by CMake (option TIMPANI_SCX_ENQ_LAST); 0 when built without it.
#ifndef TIMPANI_SCX_ENQ_LAST
#define TIMPANI_SCX_ENQ_LAST 0
#endif

#ifndef SCHED_EXT
#define SCHED_EXT 7
#endif

/* Minimal sched_attr layout for sched_setattr(2) to avoid naming collisions */
struct timpani_sched_attr {
    uint32_t size;
    uint32_t sched_policy;
    uint64_t sched_flags;
    int32_t  sched_nice;
    uint32_t sched_priority;
    uint64_t sched_runtime;
    uint64_t sched_deadline;
    uint64_t sched_period;
};

/**
 * apply_sched_ext() - Set SCHED_EXT policy on a task via pid (or tid).
 *
 * Called from table_callback after update_task_meta() so that
 * scx_timpani (SCX_OPS_SWITCH_PARTIAL) takes ownership of the task.
 * Must be called with scx_timpani already loaded.
 *
 * Required: timpani-n runs with CAP_SYS_NICE (setuid or systemd capability).
 */
static int apply_sched_ext(pid_t pid, const char* id_kind = "pid")
{
    struct timpani_sched_attr attr = {};
    attr.size        = sizeof(attr);
    attr.sched_policy = SCHED_EXT;
    if (syscall(SYS_sched_setattr, pid, &attr, 0) < 0) {
        int saved = errno;
        std::cerr << "[main] sched_setattr(SCHED_EXT) failed for " << id_kind << "=" << pid
                  << ": " << strerror(saved) << std::endl;
        return -1;
    }
    return 0;
}

/**
 * kick_removed_cbs_servers() - Make the CPU of each removed CBS server scan
 * its throttled queue once (issue #82).
 *
 * Call it after the CbsState of the keys is deleted. A throttled task of a
 * server is then moved out of that queue; left there, it would never run
 * again and the sched_ext watchdog would end the scheduler.
 */
static void kick_removed_cbs_servers(
    timpani::node::ReplenishKickPort& port,
    const timpani::node::CbsServerCpus& removed)
{
    const timpani::node::CbsServerCpus failed =
        timpani::node::kick_after_removals(port, removed);

    for (const auto& [cbs_key, cpu] : failed) {
        std::cerr << "[main] Kick after removal of CBS server [key=0x"
                  << std::hex << cbs_key << std::dec << " cpu=" << cpu
                  << "] could not be run; a throttled task of it can stay "
                     "queued"
                  << std::endl;
    }
}

/* The same for one server. */
static void kick_removed_cbs_server(timpani::node::ReplenishKickPort& port,
                                    uint64_t cbs_key, uint32_t cpu)
{
    kick_removed_cbs_servers(port, {{cbs_key, cpu}});
}

namespace {
struct RuntimeOptions {
    std::string orchestrator_host = "127.0.0.1";
    int orchestrator_port = 50060;
    std::string node_id_override;
    bool enable_plot = false;
    bool runtime_table_update_phase0 = false;
    bool show_help = false;
    bool show_version = false;
};

constexpr int kOptRuntimeTableUpdatePhase0 = 0x100;

void print_usage(const char* prog)
{
    std::cerr << "Usage: " << prog << " [options] [orchestrator_host]\n"
              << "Options:\n"
              << "  -p <port>   Orchestrator gRPC port (default: 50060)\n"
              << "  -n <name>   Node ID override (default: hostname)\n"
              << "  -l <level>  (compat) log level flag accepted but handled "
                 "elsewhere\n"
              << "  -P <prio>   (compat) RT priority flag accepted but handled "
                 "elsewhere\n"
              << "  -g          Enable gpdata output (<node>.gpdata)\n"
              << "  -s          (compat) accepted\n"
              << "  --runtime-table-update-phase0\n"
              << "              Enable the DDR-011 Phase 0 table update path\n"
              << "  -V          Show version information\n"
              << "  -h          Show this help\n";
}

bool parse_port(const char* text, int& port_out)
{
    if (!text || *text == '\0') return false;

    char* end = nullptr;
    long parsed = std::strtol(text, &end, 10);
    if (end == text || *end != '\0') return false;
    if (parsed < 1 || parsed > 65535) return false;

    port_out = static_cast<int>(parsed);
    return true;
}

bool parse_runtime_options(int argc, char** argv, RuntimeOptions& options)
{
    static const struct option kLongOptions[] = {
        {"runtime-table-update-phase0", no_argument, nullptr,
         kOptRuntimeTableUpdatePhase0},
        {nullptr, 0, nullptr, 0},
    };

    opterr = 0;
    int opt;
    while ((opt = getopt_long(argc, argv, "hVn:p:l:P:gs", kLongOptions,
                              nullptr)) != -1) {
        switch (opt) {
            case 'h':
                options.show_help = true;
                return true;
            case 'V':
                options.show_version = true;
                return true;
            case 'n':
                options.node_id_override = optarg ? std::string(optarg) : "";
                break;
            case 'p':
                if (!parse_port(optarg, options.orchestrator_port)) {
                    std::cerr << "Invalid orchestrator port: "
                              << (optarg ? optarg : "<null>") << std::endl;
                    return false;
                }
                break;
            case 'l':
            case 'P':
                // Compatibility option: accepted for legacy launch scripts.
                break;
            case 'g':
                options.enable_plot = true;
                break;
            case 's':
                // Compatibility flag: accepted for legacy launch scripts.
                break;
            case kOptRuntimeTableUpdatePhase0:
                options.runtime_table_update_phase0 = true;
                break;
            case '?':
            default:
                if (optopt > 0 && optopt < kOptRuntimeTableUpdatePhase0) {
                    std::cerr << "Unknown option: -"
                              << static_cast<char>(optopt) << std::endl;
                } else {
                    std::cerr << "Unknown option: " << argv[optind - 1]
                              << std::endl;
                }
                return false;
        }
    }

    if (optind < argc) {
        options.orchestrator_host = argv[optind++];
    }

    if (optind < argc) {
        std::cerr << "Unexpected extra arguments." << std::endl;
        return false;
    }

    return true;
}

std::string resolve_node_id(const RuntimeOptions& options)
{
    if (!options.node_id_override.empty()) {
        return options.node_id_override;
    }

    char hostname[256] = {};
    if (gethostname(hostname, sizeof(hostname) - 1) == 0 &&
        hostname[0] != '\0') {
        return std::string(hostname);
    }

    return "node";
}

timpani::node::v1::FaultType to_proto_fault_type(uint8_t bpf_fault_type)
{
    switch (bpf_fault_type) {
        case FAULT_DMISS:
            return timpani::node::v1::FaultType::DMISS;
        case FAULT_BUDGET_EXCEED:
            return timpani::node::v1::FaultType::BUDGET_EXCEED;
        default:
            return timpani::node::v1::FaultType::UNKNOWN;
    }
}

// Feature 008 P1: names of the table's CBS entries, pinned as L2 sources.
std::vector<std::string> cbs_task_names(
    const timpani::node::v1::HierarchicalScheduleTable& table)
{
    std::vector<std::string> names;
    for (const auto& partition : table.partitions())
        for (const auto& layer : partition.layers())
            for (const auto& cbs_entry : layer.cbs_entries())
                names.push_back(cbs_entry.task_id());
    return names;
}

// L2 source of a CBS entry whose worker was switched to SCHED_EXT:
// D = deadline_us, MIT = T_s = period_us.
timpani::node::EvtBinding to_evt_binding(
    const timpani::node::v1::CbsConfig& cbs_entry, pid_t worker)
{
    timpani::node::EvtBinding binding;
    binding.task_name = cbs_entry.task_id();
    binding.workload_id = cbs_entry.workload_id();
    binding.workload_id_hash = cbs_entry.workload_id_hash();
    binding.task_id_hash = cbs_entry.task_id_hash();
    binding.deadline_us = cbs_entry.deadline_us();
    binding.period_us = cbs_entry.period_us();
    binding.current_limit = cbs_entry.current_limit();
    binding.worker_id = static_cast<int32_t>(worker);
    return binding;
}

// FaultInfo of an L2 report, filled like the BPF fault path plus the
// names, which are known for L2. dmiss_count keeps its meaning for DMISS.
timpani::node::v1::FaultInfo to_evt_fault_info(
    const timpani::node::EvtRuntimeReport& report)
{
    const bool is_dmiss = report.kind == timpani::node::EvtFaultKind::DMISS;
    timpani::node::v1::FaultInfo fault;
    fault.set_workload_id(report.workload_id);
    fault.set_task_id(report.task_name);
    fault.set_workload_id_hash(report.workload_id_hash);
    fault.set_task_id_hash(report.task_id_hash);
    fault.set_fault_type(is_dmiss
                             ? timpani::node::v1::FaultType::DMISS
                             : timpani::node::v1::FaultType::MIT_VIOLATION);
    fault.set_dmiss_count(is_dmiss ? report.count : 0);
    fault.set_current_limit(is_dmiss ? report.current_limit : 0);
    fault.set_count(report.count);
    return fault;
}
}  // namespace

/**
 * @brief Search /proc for a process with matching comm name.
 * @param comm  Task comm name (up to 15 chars as in /proc/<pid>/comm)
 * @return PID on success, -1 if not found
 */
static pid_t find_pid_by_comm(const std::string& comm)
{
    DIR* proc = opendir("/proc");
    if (!proc) return -1;

    struct dirent* entry;
    pid_t found = -1;
    while ((entry = readdir(proc)) != nullptr) {
        if (entry->d_type != DT_DIR) continue;
        bool is_num = true;
        for (const char* p = entry->d_name; *p; ++p)
            if (!std::isdigit(static_cast<unsigned char>(*p))) {
                is_num = false;
                break;
            }
        if (!is_num) continue;

        std::string comm_path = std::string("/proc/") + entry->d_name + "/comm";
        std::ifstream f(comm_path);
        if (!f.is_open()) continue;

        std::string proc_comm;
        std::getline(f, proc_comm);
        // comm is truncated to 15 chars in the kernel
        std::string cmp_comm = comm.substr(0, 15);
        if (proc_comm == cmp_comm || proc_comm == comm) {
            found = static_cast<pid_t>(std::stoi(entry->d_name));
            break;
        }
    }
    closedir(proc);
    return found;
}

/**
 * @brief Search /proc for a thread with matching comm name (DDR-005).
 * @param comm  Task comm name (up to 15 chars as in /proc/<pid>/task/<tid>/comm)
 * @return TID on success (equals PID for a main thread), -1 if not found
 */
static pid_t find_tid_by_comm(const std::string& comm)
{
    DIR* proc = opendir("/proc");
    if (!proc) return -1;

    // comm is truncated to 15 chars in the kernel
    const std::string cmp_comm = comm.substr(0, 15);
    auto is_numeric = [](const char* s) {
        if (*s == '\0') return false;
        for (; *s; ++s)
            if (!std::isdigit(static_cast<unsigned char>(*s))) return false;
        return true;
    };

    struct dirent* entry;
    pid_t found = -1;
    while (found < 0 && (entry = readdir(proc)) != nullptr) {
        if (entry->d_type != DT_DIR || !is_numeric(entry->d_name)) continue;

        const std::string task_dir =
            std::string("/proc/") + entry->d_name + "/task";
        DIR* tasks = opendir(task_dir.c_str());
        if (!tasks) continue;

        struct dirent* tent;
        while ((tent = readdir(tasks)) != nullptr) {
            if (!is_numeric(tent->d_name)) continue;

            std::ifstream f(task_dir + "/" + tent->d_name + "/comm");
            if (!f.is_open()) continue;

            std::string thread_comm;
            std::getline(f, thread_comm);
            if (thread_comm == cmp_comm || thread_comm == comm) {
                found = static_cast<pid_t>(std::stoi(tent->d_name));
                break;
            }
        }
        closedir(tasks);
    }
    closedir(proc);
    return found;
}

/**
 * @brief Resolve a task name to the id timpani-n schedules.
 *
 * A process whose main thread carries the task name (e.g. sample_apps) is
 * returned as its PID; otherwise a named worker thread is returned as its TID.
 * Either way the value is the kernel pid used as the key of task_meta_map.
 * @param is_thread  Set to true when the match is a worker thread (TID), false for a process (PID)
 * @return PID or TID, -1 if no process or thread has that name
 */
static pid_t find_task_by_comm(const std::string& comm, bool& is_thread)
{
    pid_t id = find_pid_by_comm(comm);
    is_thread = (id < 0);
    return is_thread ? find_tid_by_comm(comm) : id;
}

/// The late binding lookup: the same /proc search as a table apply.
static bool task_exists(const std::string& comm)
{
    bool is_thread = false;
    return find_task_by_comm(comm, is_thread) >= 0;
}

/**
 * @brief Result of one full-table apply.
 *
 * A task without a process or thread yet is not an apply error: the
 * application may start after the table (feature 008 P1, late binding).
 */
struct FullTableApplyResult {
    bool success = true;
    std::string error;
    std::set<std::string> unresolved;
};

int main(int argc, char** argv)
{
    RuntimeOptions runtime_options;
    if (!parse_runtime_options(argc, argv, runtime_options)) {
        print_usage(argv[0]);
        return 2;
    }
    if (runtime_options.show_help) {
        print_usage(argv[0]);
        return 0;
    }
    if (runtime_options.show_version) {
        std::cout << "timpani-n version " << PROJECT_VERSION << std::endl;
        std::cout << "  Git commit: " << GIT_COMMIT_HASH << std::endl;
        std::cout << "  Build time: " << BUILD_TIMESTAMP << std::endl;
        return 0;
    }

    const std::string orchestrator_endpoint =
        runtime_options.orchestrator_host + ":" +
        std::to_string(runtime_options.orchestrator_port);

    std::signal(SIGINT, signal_handler);
    std::signal(SIGTERM, signal_handler);

    std::cout << "Starting TIMPANI Node Executor (timpani-n C++ rework)..."
              << std::endl;
    std::cout << "[main] Orchestrator endpoint: " << orchestrator_endpoint
              << std::endl;
    if (!runtime_options.node_id_override.empty()) {
        std::cout << "[main] Node ID override: "
                  << runtime_options.node_id_override << std::endl;
    }
    if (runtime_options.runtime_table_update_phase0) {
        std::cout << "[main] DDR-011 Phase 0 table update path enabled"
                  << std::endl;
    }
    if (runtime_options.enable_plot) {
#ifdef CONFIG_TRACE_BPF_EVENT
        std::cout << "[main] gpdata output enabled (-g)" << std::endl;
#else
        std::cerr << "[main] -g was requested but this binary was built "
                     "without CONFIG_TRACE_BPF_EVENT=ON."
                  << std::endl;
#endif
    }

    try {
        // 1. Initialize BPF Loader and ensure safe termination
        timpani::node::BpfLoader bpf_loader;
        if (runtime_options.runtime_table_update_phase0) {
            // Fix banking_enabled=1 in BPF .rodata before load/attach so
            // callbacks take symmetric per-bank refs from the first event.
            // Legacy mode keeps banking_enabled=0 (ref-count-free path).
            bpf_loader.enable_banking();
        }
        if (!bpf_loader.load_programs()) {
            std::cerr << "Failed to load BPF programs." << std::endl;
            return 1;
        }

        // Backup replenishment (LLD-008 5.3, DDR-008 D-07): makes the CPU
        // of a throttled CBS server schedule again at its window end.
        // Declared after bpf_loader: the thread is joined before the BPF
        // programs are unloaded.
        //
        // Built with TIMPANI_SCX_ENQ_LAST, a throttled task that is alone
        // on its CPU leaves that CPU idle and only this thread makes it run
        // again, so the daemon does not start without it. Otherwise the
        // daemon starts without it, but each isolated CPU promotes only the
        // throttled tasks of its own queue: when all runnable CBS tasks of
        // a CPU are throttled, the CPU can stay idle until a wakeup or a TT
        // slot, and a task left waiting for more than 30 s ends the
        // scheduler through the sched_ext watchdog. The kick after a removed
        // CBS registration (issue #82) needs the same program.
        timpani::node::BpfReplenishKickPort replenish_port(bpf_loader);
        timpani::node::ProgramReplenishKicker replenish_kicker(replenish_port);
        timpani::node::Replenisher replenisher(replenish_kicker);
        bool replenisher_running = false;
        if (!replenish_kicker.probe()) {
            std::cerr << "[main] The BPF program timpani_replenish_kick "
                         "cannot be run on this kernel. The kicker-thread "
                         "fallback of LLD-008 5.3 is not implemented."
                      << std::endl;
        } else if (!replenisher.start()) {
            std::cerr << "[main] Failed to start the backup replenisher."
                      << std::endl;
        } else {
            replenisher_running = true;
            std::cout << "[main] Backup replenisher started: the kick "
                         "program passed its probe."
                      << std::endl;
        }
        if (!replenisher_running) {
            if (TIMPANI_SCX_ENQ_LAST) {
                return 1;
            }
            std::cerr << "[main] Running without backup replenishment."
                      << std::endl;
        }
        // The Replenisher thread writes no log. What it counts is reported
        // here, from the main thread.
        uint64_t reported_kick_failures = 0;
        uint64_t reported_slowed_down = 0;
        auto report_kick_failures = [&replenish_kicker, &replenisher,
                                     &reported_kick_failures,
                                     &reported_slowed_down]() {
            const uint64_t failures = replenish_kicker.failed_runs();
            if (failures != reported_kick_failures) {
                std::cerr << "[main] Backup replenisher: " << failures
                          << " kick run(s) failed since start" << std::endl;
                reported_kick_failures = failures;
            }
            const uint64_t slowed_down = replenisher.slowed_down_servers();
            if (slowed_down != reported_slowed_down) {
                std::cerr << "[main] Backup replenisher: " << slowed_down
                          << " time(s) since start a throttled CBS server "
                             "was not promoted after "
                          << timpani::node::Replenisher::REPLENISH_FAST_RETRIES
                          << " retries of 1 ms; it is now checked once per "
                             "period (its CPU runs a longer slice, the task "
                             "left the queue, or the CPU does not schedule)"
                          << std::endl;
                reported_slowed_down = slowed_down;
            }
        };
        // The counters of the backup replenishment and of the promotion
        // scan in one line: while they change, at most once per
        // REPLENISH_STATS_LOG_PERIOD, and once more at shutdown. The scan
        // counts also when the Replenisher is not running. A target
        // verification reads this line (scripts/target-verify).
        constexpr auto REPLENISH_STATS_LOG_PERIOD = std::chrono::seconds(10);
        std::string reported_stats_line;
        auto last_stats_log = std::chrono::steady_clock::now();
        auto report_replenish_stats = [&bpf_loader, &replenish_kicker,
                                       &replenisher, &reported_stats_line,
                                       &last_stats_log, replenisher_running,
                                       REPLENISH_STATS_LOG_PERIOD](
                                          bool is_final) {
            const auto now = std::chrono::steady_clock::now();
            if (!is_final && now - last_stats_log < REPLENISH_STATS_LOG_PERIOD)
                return;
            last_stats_log = now;

            timpani::node::ReplenishReport report;
            report.is_running = replenisher_running;
            report.runs = replenish_kicker.runs();
            report.kicks = replenish_kicker.kicks_sent();
            report.failed_runs = replenish_kicker.failed_runs();
            report.slowed_down = replenisher.slowed_down_servers();
            report.wake_late_max_ns = replenisher.max_wake_late_ns();
            report.has_promote_stats =
                bpf_loader.read_promote_stats(report.promote);

            const std::string line =
                timpani::node::format_replenish_report(report);
            if (!is_final && line == reported_stats_line)
                return;
            reported_stats_line = line;
            // One insertion for the whole line: the fault callback prints
            // from its own thread, and a line put together from pieces
            // could be torn by it.
            std::cout << "[main] " + line + (is_final ? " final=1" : "") + "\n"
                      << std::flush;
        };

        // Initialize Task Registry
        timpani::node::TaskRegistry task_registry(bpf_loader);
        task_registry.scan_cgroups();

        // Initialize Fault Monitor
        // One DMISS report per workload, shared by the TT path
        // (FaultMonitor) and the L2 path (EvtRuntime): Pullpiri handles a
        // deadline-miss fault per workload.
        timpani::node::DmissReportGate dmiss_gate;
        timpani::node::FaultMonitor fault_monitor;
        fault_monitor.set_dmiss_gate(&dmiss_gate);
        fault_monitor.set_ringbuf_fd(bpf_loader.get_fault_ringbuf_fd());

#ifdef CONFIG_TRACE_BPF_EVENT
        std::unique_ptr<timpani::node::GpdataWriter> gpdata_writer;
        timpani::node::SchedstatMonitor schedstat_monitor;
        std::map<pid_t, std::string> gpdata_pid_to_task;
        std::mutex gpdata_pid_map_mutex;

        if (runtime_options.enable_plot) {
            const std::string gpdata_node_id = resolve_node_id(runtime_options);
            gpdata_writer =
                std::make_unique<timpani::node::GpdataWriter>(gpdata_node_id);

            if (!gpdata_writer->start()) {
                std::cerr << "[main] Failed to start gpdata writer. "
                             "Continuing without gpdata output."
                          << std::endl;
                gpdata_writer.reset();
            } else if (!schedstat_monitor.start(
                           [&gpdata_writer, &gpdata_pid_to_task,
                            &gpdata_pid_map_mutex](
                               const schedstat_event& event) {
                               if (!gpdata_writer) {
                                   return;
                               }

                               std::string task_name;
                               {
                                   std::lock_guard<std::mutex> lock(
                                       gpdata_pid_map_mutex);
                                   auto it = gpdata_pid_to_task.find(
                                       static_cast<pid_t>(event.pid));
                                   if (it != gpdata_pid_to_task.end()) {
                                       task_name = it->second;
                                   }
                               }

                               if (task_name.empty()) {
                                   return;
                               }

                               gpdata_writer->write_event(event, task_name);
                           })) {
                std::cerr << "[main] Failed to start schedstat monitor. "
                             "Continuing without gpdata output."
                          << std::endl;
                gpdata_writer->stop();
                gpdata_writer.reset();
            } else {
                std::cout << "[main] gpdata path: " << gpdata_node_id
                          << ".gpdata" << std::endl;
            }
        }
#endif

        // DDR-011 Phase 0 state is owned by the main loop and must outlive
        // the gRPC reader thread.
        const bool phase0_enabled = runtime_options.runtime_table_update_phase0;
        timpani::node::phase0::AttemptSlot phase0_attempt;
        timpani::node::phase0::ActiveBaseline phase0_active;
        std::string phase0_node_id;
        uint64_t phase0_isolated_mask = 0;
        if (phase0_enabled) {
            // Validate against the exact node_id reported to Timpani-O and the
            // isolated CPU mask already injected into BPF .rodata.
            phase0_node_id = resolve_node_id(runtime_options);
            phase0_isolated_mask = bpf_loader.isolated_cpu_mask();
            std::cout << "[main] Phase 0 isolated CPU mask: 0x" << std::hex
                      << phase0_isolated_mask << std::dec << std::endl;
        }

        // Initialize NodeClient (gRPC)
        timpani::node::NodeClient node_client(
            orchestrator_endpoint,
            phase0_enabled ? phase0_node_id : runtime_options.node_id_override);

        // 5. Initialize Timer Master (Time-Triggered / CBS Execution Thread)
        timpani::node::TimerMaster timer_master(bpf_loader);

        // Feature 008 P1: L2 Event object /timpani_evt with its deadline
        // monitor and fault poller. Reports go out like BPF faults. Not
        // started under Phase 0, which rejects CBS entries.
        timpani::node::EvtRuntimeConfig evt_config;
        evt_config.dmiss_gate = &dmiss_gate;
        timpani::node::EvtRuntime evt_runtime(
            [&node_client](const timpani::node::EvtRuntimeReport& report) {
                std::cout << "[main] L2 fault: "
                          << timpani::node::evt_fault_kind_text(report.kind)
                          << " task=" << report.task_name
                          << " count=" << report.count
                          << ". Forwarding fault to Timpani-O." << std::endl;
                node_client.send_fault(to_evt_fault_info(report));
            },
            evt_config);
        if (!phase0_enabled) {
            evt_runtime.start();  // failure is logged; TT and CBS run on
        }

        // Workload tracking for Recovery Eviction
        std::map<std::string, std::vector<pid_t>> workload_to_pids;
        std::map<std::string, std::vector<TtSlotKey>> workload_to_slots;
        std::map<std::string, uint64_t> workload_to_hash;
        std::map<std::string, std::vector<uint64_t>> workload_to_cbs_keys;
        // Assigned CPU of each registered CBS key: where its throttled task
        // waits, for the kick after its removal (issue #82).
        timpani::node::CbsServerCpus cbs_key_to_cpu;
        std::map<uint64_t, std::string> workload_hash_to_id;
        // task_id of a BPF fault report, which carries only hashes.
        timpani::node::TaskNameMap task_hash_to_name;
        std::mutex workload_map_mutex;
        // Serializes full-table apply with recovery eviction. Lock order:
        // table_apply_mutex, then workload_map_mutex.
        std::mutex table_apply_mutex;
        // Late binding (feature 008 P1): the last table from Timpani-O and
        // the task names its apply could not find. Guarded by
        // late_bind_mutex, which is taken before table_apply_mutex, so a new
        // table, a STOP and the main loop scan never interleave.
        std::mutex late_bind_mutex;
        timpani::node::LateBinding<timpani::node::v1::HierarchicalScheduleTable>
            late_binding;

        // Connect callbacks
        node_client.set_shutdown_callback([](uint32_t grace_period_ms) {
            std::cout << "[main] Received shutdown command: " << grace_period_ms
                      << " ms" << std::endl;
            // Handle shutdown
        });

        // ===================================================================
        // EVICTION PATH (sole path for workload removal from Time-Triggered / CBS Execution Domain)
        // ===================================================================
        // Design Decision (0612 Meeting):
        //   Workload lifecycle is managed by Pullpiri. Timpani-N must NOT
        //   self-evict workloads upon fault detection. Eviction is performed
        //   ONLY when a STOP signal is received through this path:
        //
        //   [Fault Flow]
        //     BPF fault → FaultMonitor (threshold check)
        //       → callback → send_fault(N→O) → O forwards to Pullpiri
        //
        //   [Eviction Flow — the ONLY eviction path]
        //     Pullpiri decides STOP → O relays RecoverySignal(ACTION_STOP)
        //       → recovery_callback (this handler) → BPF cleanup + affinity reset
        //
        //   These two flows are on separate paths. Fault sending is inherently
        //   prioritized because it occurs immediately upon detection, while
        //   eviction requires a round-trip through Pullpiri.
        // ===================================================================
        if (runtime_options.runtime_table_update_phase0) {
            // DDR-011 Phase 0 does not use RecoverySignal; removal goes only
            // through full_table replacement so active BPF state is never
            // edited outside a boundary handover attempt.
            node_client.set_recovery_callback([](const auto& recovery_signal) {
                std::cerr << "[main] Phase 0 rejects RecoverySignal (workload="
                          << recovery_signal.workload_id()
                          << ", action=" << recovery_signal.action()
                          << "); use full_table replacement" << std::endl;
            });
        } else {
            node_client.set_recovery_callback([&timer_master, &bpf_loader,
                                               &workload_to_pids,
                                               &workload_to_slots,
                                               &workload_to_hash,
                                               &workload_to_cbs_keys,
                                               &workload_hash_to_id,
                                               &workload_map_mutex,
                                               &table_apply_mutex, &evt_runtime,
                                               &fault_monitor, &replenisher,
                                               &replenish_port, &cbs_key_to_cpu,
                                               &late_bind_mutex, &late_binding](
                                                  const auto& recovery_signal) {
                std::cout << "[main] Received recovery signal for workload: " << recovery_signal.workload_id()
                          << " action: " << recovery_signal.action() << std::endl;
                if (recovery_signal.action() == timpani::node::v1::RecoverySignal::ACTION_STOP) {
                    std::lock_guard<std::mutex> late_lock(late_bind_mutex);
                    // Applying the stored table again would bring the
                    // stopped workload back, so late binding ends here.
                    late_binding.on_stop();
                    std::lock_guard<std::mutex> apply_lock(table_apply_mutex);
                    std::lock_guard<std::mutex> lock(workload_map_mutex);
                    std::string wid = recovery_signal.workload_id();
                    if (workload_to_pids.find(wid) == workload_to_pids.end()) {
                        for (const auto& [hash_val, name_str] : workload_hash_to_id) {
                            if (std::to_string(hash_val) == wid ||
                                (wid.rfind("0x", 0) == 0 && std::stoull(wid, nullptr, 16) == hash_val)) {
                                wid = name_str;
                                std::cout << "[main] Resolved hashed recovery signal workload ID to '" << wid << "'" << std::endl;
                                break;
                            }
                        }
                    }
                    std::cout << "[main] Evicting workload " << wid << std::endl;

                    auto pids_it = workload_to_pids.find(wid);
                    if (pids_it != workload_to_pids.end()) {
                        cpu_set_t full_mask;
                        CPU_ZERO(&full_mask);
                        for (int i = 0; i < CPU_SETSIZE; ++i) {
                            CPU_SET(i, &full_mask);
                        }
                        for (pid_t pid : pids_it->second) {
                            sched_setaffinity(pid, sizeof(full_mask), &full_mask);
                            bpf_loader.delete_task_meta(pid);
                            std::cout << "[main] Evicted PID " << pid << " from Time-Triggered / CBS Execution Domain." << std::endl;
                        }
                        workload_to_pids.erase(pids_it);
                    }

                    auto slots_it = workload_to_slots.find(wid);
                    if (slots_it != workload_to_slots.end()) {
                        for (const auto& key : slots_it->second) {
                            bpf_loader.delete_tt_slot(key);
                            std::cout << "[main] Deleted TT slot [cpu=" << key.cpu << " idx=" << key.slot_idx << "] from BPF." << std::endl;
                        }
                        workload_to_slots.erase(slots_it);
                    }

                    auto hash_it = workload_to_hash.find(wid);
                    if (hash_it != workload_to_hash.end()) {
                        timer_master.remove_workload(hash_it->second);
                        workload_to_hash.erase(hash_it);
                    }

                    auto cbs_it = workload_to_cbs_keys.find(wid);
                    if (cbs_it != workload_to_cbs_keys.end()) {
                        for (const auto& key : cbs_it->second) {
                            // Stop watching the server before its state goes.
                            replenisher.remove(key);
                            bpf_loader.delete_cbs_state(key);
                            std::cout << "[main] Deleted CBS state [key=0x" << std::hex << key << std::dec << "] from BPF." << std::endl;
                            auto cpu_it = cbs_key_to_cpu.find(key);
                            if (cpu_it != cbs_key_to_cpu.end()) {
                                kick_removed_cbs_server(replenish_port, key,
                                                        cpu_it->second);
                                cbs_key_to_cpu.erase(cpu_it);
                            }
                        }
                        workload_to_cbs_keys.erase(cbs_it);
                    }

                    for (const auto& name : evt_runtime.remove_workload(wid)) {
                        std::cout << "[main] Deactivated L2 Event source "
                                  << name << std::endl;
                    }
                }
            });
        }

        // Fault callback: invoked only when a task's cumulative dmiss exceeds
        // its current_limit (threshold filtering is done inside FaultMonitor).
        //
        // IMPORTANT: This callback must ONLY send the fault event to O.
        // It must NOT perform any workload eviction (BPF cleanup, affinity
        // reset, TimerMaster slot removal). Eviction is exclusively handled
        // by the recovery_callback above, triggered by Pullpiri's STOP signal.
        // Pullpiri owns the workload lifecycle; N does not know whether the
        // workload is still alive or already terminated.
        fault_monitor.set_callback([&node_client, &workload_hash_to_id,
                                    &task_hash_to_name, &workload_map_mutex](
                                       const auto& event,
                                       uint32_t current_dmiss) {
            timpani::node::v1::FaultInfo fault;
            {
                std::lock_guard<std::mutex> lock(workload_map_mutex);
                auto it = workload_hash_to_id.find(event.workload_id_hash);
                if (it != workload_hash_to_id.end()) {
                    fault.set_workload_id(it->second);
                }
                // Unknown hash: task_id stays empty, the hash still goes out.
                const auto task_name =
                    task_hash_to_name.find(event.task_id_hash);
                if (task_name) {
                    fault.set_task_id(*task_name);
                }
            }
            fault.set_workload_id_hash(event.workload_id_hash);
            fault.set_task_id_hash(event.task_id_hash);
            fault.set_fault_type(to_proto_fault_type(event.fault_type));
            fault.set_dmiss_count(current_dmiss);
            fault.set_current_limit(0);  // debug: limit info is in FaultMonitor logs
            fault.set_count(timpani::node::fault_report_count(event.fault_type));

            std::cout << "[main] Fault threshold exceeded! Forwarding fault to Timpani-O. "
                      << "workload_hash=0x" << std::hex << event.workload_id_hash
                      << " task_hash=0x" << event.task_id_hash << std::dec
                      << " dmiss_count=" << current_dmiss << std::endl;

            node_client.send_fault(fault);
        });

        fault_monitor.start();

        // Wire table_callback: received HierarchicalScheduleTable → TimerMaster
        // slots (Re-set callback now that timer_master is in scope).
        // apply_full_table() is the legacy full-table apply; the caller sends
        // TableApplied with the returned success and error; the unresolved
        // task names go to late binding.
        auto apply_full_table =
            [&timer_master, &bpf_loader, &runtime_options, &workload_to_pids,
             &workload_to_slots, &workload_to_hash, &workload_to_cbs_keys,
             &workload_hash_to_id, &task_hash_to_name, &workload_map_mutex,
             &table_apply_mutex, &fault_monitor, &replenisher, &replenish_port,
             &cbs_key_to_cpu, &evt_runtime
#ifdef CONFIG_TRACE_BPF_EVENT
             ,
             &schedstat_monitor, &gpdata_pid_to_task, &gpdata_pid_map_mutex
#endif
        ](const timpani::node::v1::HierarchicalScheduleTable& table)
            -> FullTableApplyResult {
            std::lock_guard<std::mutex> apply_lock(table_apply_mutex);
            std::cout << "[main] Received table: " << table.table_id()
                      << " hyperperiod=" << table.hyperperiod_us() << "us"
                      << " partitions=" << table.partitions_size() << std::endl;
            // A name is pinned for the daemon's life, so one run holds at
            // most TIMPANI_EVT_SLOTS distinct L2 names (LLD-008 §5.6).
            const std::vector<std::string> evt_unpinned =
                evt_runtime.begin_table(cbs_task_names(table));

            {
                std::set<std::string> new_workloads;
                for (const auto& partition : table.partitions()) {
                    for (const auto& layer : partition.layers()) {
                        for (const auto& tt_slot : layer.tt_slots()) {
                            if (!tt_slot.workload_id().empty()) {
                                new_workloads.insert(tt_slot.workload_id());
                            }
                        }
                        for (const auto& cbs_entry : layer.cbs_entries()) {
                            if (!cbs_entry.workload_id().empty()) {
                                new_workloads.insert(cbs_entry.workload_id());
                            }
                        }
                    }
                }

                std::lock_guard<std::mutex> wl_lock(workload_map_mutex);
                for (const auto& [wid, pids] : workload_to_pids) {
                    if (new_workloads.find(wid) == new_workloads.end()) {
                        std::cout << "[main] Workload '" << wid << "' removed from new schedule table. Evicting from Time-Triggered / CBS Execution Domain..." << std::endl;
                        cpu_set_t full_mask;
                        CPU_ZERO(&full_mask);
                        for (int i = 0; i < CPU_SETSIZE; ++i) {
                            CPU_SET(i, &full_mask);
                        }
                        for (pid_t pid : pids) {
                            sched_setaffinity(pid, sizeof(full_mask), &full_mask);
                            bpf_loader.delete_task_meta(pid);
                            std::cout << "[main] Evicted PID " << pid << " from Time-Triggered / CBS Execution Domain." << std::endl;
                        }
                        auto hash_it = workload_to_hash.find(wid);
                        if (hash_it != workload_to_hash.end()) {
                            timer_master.remove_workload(hash_it->second);
                        }
                    }
                }

                for (const auto& [wid, slots] : workload_to_slots) {
                    for (const auto& key : slots) {
                        bpf_loader.delete_tt_slot(key);
                    }
                }
                // No server of the old table is watched while its state is
                // deleted; the new set is handed over after registration.
                replenisher.set_servers({});
                for (const auto& [wid, cbs_keys] : workload_to_cbs_keys) {
                    for (const auto& key : cbs_keys) {
                        bpf_loader.delete_cbs_state(key);
                    }
                }
                // Now, before the new table registers a key again: once a
                // key is known again, the program would not kick its old
                // CPU (issue #82).
                kick_removed_cbs_servers(replenish_port, cbs_key_to_cpu);

                workload_to_pids.clear();
                workload_to_slots.clear();
                workload_to_hash.clear();
                workload_to_cbs_keys.clear();
                cbs_key_to_cpu.clear();
                workload_hash_to_id.clear();
                task_hash_to_name.clear();
            }
            // Reset FaultMonitor dmiss counters and limits for fresh table
            fault_monitor.clear_state();

#ifdef CONFIG_TRACE_BPF_EVENT
            if (runtime_options.enable_plot && schedstat_monitor.is_active()) {
                std::vector<pid_t> stale_pids;
                {
                    std::lock_guard<std::mutex> lock(gpdata_pid_map_mutex);
                    for (const auto& entry : gpdata_pid_to_task) {
                        stale_pids.push_back(entry.first);
                    }
                    gpdata_pid_to_task.clear();
                }

                for (pid_t stale_pid : stale_pids) {
                    schedstat_monitor.remove_pid(stale_pid);
                }
            }
#endif

            // Build SlotEntry list from TtSlots
            std::vector<timpani::node::TimerMaster::SlotEntry> slots;
            // Pre-pass: Collect per-task current_limit for FaultMonitor threshold checks
            // This MUST be done before applying BPF/SCHED_EXT to prevent a race condition
            // where a task immediately faults but FaultMonitor hasn't received the limits yet.
            std::map<std::pair<uint64_t, uint64_t>, uint32_t> new_limits;
            for (const auto& partition : table.partitions()) {
                for (const auto& layer : partition.layers()) {
                    for (const auto& tt_slot : layer.tt_slots()) {
                        if (tt_slot.current_limit() > 0) {
                            new_limits[{tt_slot.workload_id_hash(), tt_slot.task_id_hash()}] = tt_slot.current_limit();
                        }
                    }
                    for (const auto& cbs_entry : layer.cbs_entries()) {
                        if (cbs_entry.current_limit() > 0) {
                            new_limits[{cbs_entry.workload_id_hash(), cbs_entry.task_id_hash()}] = cbs_entry.current_limit();
                        }
                    }
                }
            }
            fault_monitor.update_current_limits(new_limits);

            uint32_t slot_idx = 0;
            bool apply_success = true;
            std::string apply_error;
            // Tasks without a process or thread yet: not an error, the
            // application may start after the table (late binding).
            std::set<std::string> unresolved_tasks;
            // CBS servers of this table, for the backup replenisher.
            std::vector<timpani::node::ReplenishServer> replenish_servers;

            auto record_apply_error = [&](const std::string& error) {
                apply_success = false;
                if (!apply_error.empty()) {
                    apply_error += "; ";
                }
                apply_error += error;
            };
            for (const auto& name : evt_unpinned) {
                record_apply_error("CBS Event slot not available: " + name);
            }

            for (const auto& partition : table.partitions()) {
                uint32_t partition_cpu = 0;
                bool has_partition_cpu = partition.has_cpuset() &&
                                         partition.cpuset().cpus_size() > 0;
                if (has_partition_cpu) {
                    partition_cpu = partition.cpuset().cpus(0);
                }

                for (const auto& layer : partition.layers()) {
                    for (const auto& tt_slot : layer.tt_slots()) {
                        // Apply SCHED_FIFO + affinity to matching process
                        const std::string& task_id = tt_slot.task_id();
                        bool is_thread = false;
                        pid_t pid = find_task_by_comm(task_id, is_thread);
                        const char* id_kind = is_thread ? "tid" : "pid";
                        if (pid < 0) {
                            std::cerr
                                << "[main] Task not found in /proc: " << task_id
                                << std::endl;
                            unresolved_tasks.insert(task_id);
                        } else {
#ifdef CONFIG_TRACE_BPF_EVENT
                            if (runtime_options.enable_plot &&
                                schedstat_monitor.is_active()) {
                                if (schedstat_monitor.add_pid(pid)) {
                                    std::lock_guard<std::mutex> lock(
                                        gpdata_pid_map_mutex);
                                    gpdata_pid_to_task[pid] = task_id;
                                } else {
                                    std::cerr << "[main] Failed to register "
                                                 "PID for gpdata: "
                                              << pid << std::endl;
                                }
                            }
#endif

                            // Apply CPU affinity to matching process (BPF
                            // handles scheduling) Register task in BPF
                            // task_meta_map so scx_timpani can route it to the
                            // correct DSQ.
                            TaskMeta meta = {};
                            meta.workload_id_hash = tt_slot.workload_id_hash();
                            meta.task_id_hash = tt_slot.task_id_hash();
                            meta.scheduling_type = SCHED_TYPE_TT;
                            meta.layer = layer.layer_index();
                            meta.assigned_cpu =
                                static_cast<uint32_t>(tt_slot.cpu());
                            meta.slot_duration_us = tt_slot.duration_us();
                            meta.activation_ns = 0;
                            meta.cgroup_id =
                                0;  // TODO: resolve from cgroup path
                            if (bpf_loader.update_task_meta(
                                    static_cast<uint32_t>(pid), meta)) {
                                std::cout << "[main] Registered task in BPF: "
                                          << task_id << " " << id_kind << "=" << pid
                                          << " type=TT hash=0x" << std::hex
                                          << meta.task_id_hash << std::dec
                                          << std::endl;
                                /* Ensure task is managed by scx_timpani.
                                 * On timpani-n restart scx unload demotes
                                 * SCHED_EXT tasks to SCHED_OTHER; re-apply
                                 * here so select_cpu()/enqueue() fire. */
                                if (apply_sched_ext(pid, id_kind) == 0) {
                                    std::cout << "[main] Applied SCHED_EXT to "
                                              << task_id << " " << id_kind << "=" << pid
                                              << std::endl;
                                }
                            } else {
                                std::cerr
                                    << "[main] Failed to register task in "
                                       "BPF task_meta_map: "
                                    << task_id << " " << id_kind << "=" << pid << std::endl;
                                record_apply_error("TT task_meta update failed: " +
                                                   task_id);
                            }

                            /* sched_setaffinity is NOT used with scx_timpani:
                             * CPU placement is enforced by BPF select_cpu() and
                             * per-CPU DSQ dispatch. Calling setaffinity on an
                             * isolated CPU partition returns EINVAL. */
                        }

                        // Add TimerMaster slot entry
                        timpani::node::TimerMaster::SlotEntry entry;
                        entry.cpu = tt_slot.cpu();
                        entry.slot_idx = slot_idx;
                        entry.offset_ns =
                            static_cast<uint64_t>(tt_slot.offset_us()) *
                            1000ULL;
                        entry.duration_ns =
                            static_cast<uint64_t>(tt_slot.duration_us()) *
                            1000ULL;
                        entry.task_id_hash = tt_slot.task_id_hash();
                        entry.task_name =
                            tt_slot.task_id(); /* comm name, e.g. "task_1" */
                        entry.workload_id_hash = tt_slot.workload_id_hash();
                        if (tt_slot.deadline_us() > 0)
                            entry.deadline_us = tt_slot.deadline_us();
                        slots.push_back(entry);

                        // Populate BPF tt_table_map so dispatch() can consume
                        // from DSQ_TT_WAIT
                        TtSlotKey tt_key = {.cpu = tt_slot.cpu(),
                                            .slot_idx = slot_idx};
                        TtSlotBpf slot_bpf = {};
                        slot_bpf.workload_id_hash = tt_slot.workload_id_hash();
                        slot_bpf.task_id_hash = tt_slot.task_id_hash();
                        slot_bpf.offset_us = tt_slot.offset_us();
                        slot_bpf.duration_us = tt_slot.duration_us();
                        slot_bpf.deadline_us = tt_slot.deadline_us();
                        slot_bpf.cpu = tt_slot.cpu();
                        if (!bpf_loader.update_tt_slot(tt_key, slot_bpf)) {
                            record_apply_error("TT slot update failed: " +
                                               tt_slot.task_id());
                        }

                        // Update workload tracking maps
                        if (pid >= 0) {
                            std::lock_guard<std::mutex> wl_lock(workload_map_mutex);
                            workload_to_pids[tt_slot.workload_id()].push_back(pid);
                            workload_to_slots[tt_slot.workload_id()].push_back(tt_key);
                            workload_to_hash[tt_slot.workload_id()] = tt_slot.workload_id_hash();
                            workload_hash_to_id[tt_slot.workload_id_hash()] = tt_slot.workload_id();
                            task_hash_to_name.set(tt_slot.task_id_hash(),
                                                  tt_slot.task_id());
                        }



                        slot_idx++;
                    }

                    if (!has_partition_cpu && layer.cbs_entries_size() > 0) {
                        record_apply_error("CBS partition has empty cpuset: " +
                                           partition.partition_id());
                    }

                    for (const auto& cbs_entry : layer.cbs_entries()) {
                        const std::string& task_id = cbs_entry.task_id();
                        // A server needs a budget and a window length: with
                        // either at 0 the budget cannot be enforced.
                        if (cbs_entry.budget_us() == 0 ||
                            cbs_entry.period_us() == 0) {
                            std::cerr << "[main] CBS entry rejected, budget="
                                      << cbs_entry.budget_us() << "us period="
                                      << cbs_entry.period_us()
                                      << "us: " << task_id << std::endl;
                            record_apply_error(
                                "CBS budget or period is 0: " + task_id);
                            continue;
                        }
                        const uint64_t cbs_key = cbs_entry.workload_id_hash() ^
                                                 cbs_entry.task_id_hash();
                        // The window-end kick is sent to isolated CPUs
                        // only. Built with TIMPANI_SCX_ENQ_LAST, a server
                        // elsewhere could wait for it for ever, so it is
                        // rejected; otherwise it is registered and not
                        // watched. Only isolated CPUs have L2 queues: BPF
                        // runs such a task from the global queue, without
                        // its budget.
                        const std::optional<timpani::node::ReplenishServer>
                            replenish_server =
                                timpani::node::make_replenish_server(
                                    cbs_key, partition_cpu,
                                    cbs_entry.period_us(),
                                    bpf_loader.isolated_cpu_mask());
                        if (!replenish_server) {
                            std::cerr << "[main] CBS cpu=" << partition_cpu
                                      << " is not an isolated CPU, no "
                                         "window-end kick and no budget "
                                         "enforcement for: "
                                      << task_id << std::endl;
                            if (TIMPANI_SCX_ENQ_LAST) {
                                record_apply_error(
                                    "CBS CPU is not isolated: " + task_id);
                                continue;
                            }
                        }
                        bool is_thread = false;
                        pid_t pid = find_task_by_comm(task_id, is_thread);
                        const char* id_kind = is_thread ? "tid" : "pid";
                        if (pid < 0) {
                            std::cerr << "[main] CBS task not found in /proc: "
                                      << task_id << std::endl;
                            unresolved_tasks.insert(task_id);
                            continue;
                        }

#ifdef CONFIG_TRACE_BPF_EVENT
                        if (runtime_options.enable_plot &&
                            schedstat_monitor.is_active()) {
                            if (schedstat_monitor.add_pid(pid)) {
                                std::lock_guard<std::mutex> lock(
                                    gpdata_pid_map_mutex);
                                gpdata_pid_to_task[pid] = task_id;
                            } else {
                                std::cerr << "[main] Failed to register "
                                             "CBS PID for gpdata: "
                                          << pid << std::endl;
                            }
                        }
#endif

                        TaskMeta meta = {};
                        meta.workload_id_hash = cbs_entry.workload_id_hash();
                        meta.task_id_hash = cbs_entry.task_id_hash();
                        meta.scheduling_type = SCHED_TYPE_CBS;
                        meta.layer = layer.layer_index();
                        meta.assigned_cpu = partition_cpu;
                        meta.slot_duration_us = 0;
                        meta.activation_ns = 0;
                        meta.cgroup_id = 0;

                        // Written before TaskMeta, through which BPF finds
                        // it. No window is open yet (replenish_at_ns = 0);
                        // the first activation opens it.
                        CbsState cbs_state = {};
                        cbs_state.task_id_hash = cbs_entry.task_id_hash();
                        cbs_state.budget_us = cbs_entry.budget_us();
                        cbs_state.period_us = cbs_entry.period_us();
                        cbs_state.remaining_us = cbs_entry.budget_us();
                        cbs_state.exec_start_ns = 0;
                        cbs_state.replenish_at_ns = 0;
                        cbs_state.deadline_us = cbs_entry.deadline_us();

                        if (!bpf_loader.update_cbs_state(cbs_key, cbs_state)) {
                            std::cerr << "[main] Failed to update CBS state: "
                                      << task_id << std::endl;
                            record_apply_error("CBS state update failed: " +
                                               task_id);
                            continue;
                        }

                        if (!bpf_loader.update_task_meta(
                                static_cast<uint32_t>(pid), meta)) {
                            std::cerr << "[main] Failed to register CBS task "
                                         "in BPF task_meta_map: "
                                      << task_id << " " << id_kind << "=" << pid
                                      << std::endl;
                            bpf_loader.delete_cbs_state(cbs_key);
                            kick_removed_cbs_server(replenish_port, cbs_key,
                                                    partition_cpu);
                            record_apply_error("CBS task_meta update failed: " +
                                               task_id);
                            continue;
                        }

                        if (apply_sched_ext(pid, id_kind) != 0) {
                            bpf_loader.delete_task_meta(
                                static_cast<uint32_t>(pid));
                            bpf_loader.delete_cbs_state(cbs_key);
                            kick_removed_cbs_server(replenish_port, cbs_key,
                                                    partition_cpu);
                            record_apply_error("CBS SCHED_EXT failed: " +
                                               task_id);
                            continue;
                        }
                        std::cout << "[main] Applied SCHED_EXT to CBS "
                                  << task_id << " " << id_kind << "=" << pid
                                  << std::endl;
                        // Worker bound: its Events are accepted from now.
                        if (evt_runtime.bind_source(
                                to_evt_binding(cbs_entry, pid))) {
                            std::cout << "[main] Activated L2 Event source "
                                      << task_id << std::endl;
                        }

                        std::cout << "[main] Registered CBS task in BPF: "
                                  << task_id << " " << id_kind << "=" << pid << " cpu="
                                  << partition_cpu << " budget="
                                  << cbs_state.budget_us << "us period="
                                  << cbs_state.period_us << "us hash=0x"
                                  << std::hex << meta.task_id_hash << std::dec
                                  << std::endl;
                        // Update workload tracking maps
                        if (pid >= 0) {
                            std::lock_guard<std::mutex> wl_lock(workload_map_mutex);
                            workload_to_pids[cbs_entry.workload_id()].push_back(pid);
                            workload_to_cbs_keys[cbs_entry.workload_id()].push_back(cbs_key);
                            cbs_key_to_cpu[cbs_key] = partition_cpu;
                            if (replenish_server) {
                                replenish_servers.push_back(*replenish_server);
                            }
                            workload_to_hash[cbs_entry.workload_id()] = cbs_entry.workload_id_hash();
                            workload_hash_to_id[cbs_entry.workload_id_hash()] = cbs_entry.workload_id();
                            task_hash_to_name.set(cbs_entry.task_id_hash(),
                                                  cbs_entry.task_id());
                        }


                    }
                }
            }

            // CBS entries that left the table or were not bound again.
            for (const auto& name : evt_runtime.finish_table()) {
                std::cout << "[main] Deactivated L2 Event source " << name
                          << std::endl;
            }

            uint64_t hyperperiod_us = table.hyperperiod_us();
            uint64_t epoch_ns = table.epoch_ns();
            timer_master.set_schedule_table(slots, hyperperiod_us, epoch_ns);
            std::cout << "[main] TimerMaster table updated: " << slots.size()
                      << " slots, hyperperiod=" << hyperperiod_us << "us"
                      << std::endl;
            std::cout << "[main] Backup replenisher watches "
                      << replenish_servers.size() << " CBS server(s)"
                      << std::endl;
            replenisher.set_servers(std::move(replenish_servers));
            return {apply_success, apply_error, unresolved_tasks};
        };

        // DDR-011 Phase 0 (L-P0-06) side effects of one attempt, used only by
        // the main non-RT loop. Removed tasks keep their affinity and policy.
        class Phase0Port final : public timpani::node::phase0::AttemptPort
        {
          public:
            Phase0Port(timpani::node::TimerMaster& timer,
                       timpani::node::BpfLoader& bpf,
                       timpani::node::FaultMonitor& faults,
                       std::mutex& map_mutex,
                       std::map<std::string, std::vector<pid_t>>& pids,
                       std::map<std::string, std::vector<TtSlotKey>>& slots,
                       std::map<std::string, uint64_t>& hashes,
                       std::map<std::string, std::vector<uint64_t>>& cbs_keys,
                       std::map<uint64_t, std::string>& ids,
                       timpani::node::TaskNameMap& task_names)
                : timer_(timer),
                  bpf_(bpf),
                  faults_(faults),
                  map_mutex_(map_mutex),
                  pids_(pids),
                  slots_(slots),
                  hashes_(hashes),
                  cbs_keys_(cbs_keys),
                  ids_(ids),
                  task_names_(task_names)
            {
            }

            uint64_t now_ns() override
            {
                return timpani::node::phase0::realtime_now_ns();
            }
            void sleep_until(uint64_t ns) override
            {
                struct timespec ts;
                ts.tv_sec = static_cast<time_t>(ns / 1000000000ULL);
                ts.tv_nsec = static_cast<long>(ns % 1000000000ULL);
                while (clock_nanosleep(CLOCK_REALTIME, TIMER_ABSTIME, &ts,
                                       nullptr) == EINTR) {
                }
            }
            int active_bank() override
            {
                ::KernelControl* control = bpf_.kernel_control();
                if (!control) return -1;
                return static_cast<int>(
                    __atomic_load_n(&control->active_bank_idx,
                                    __ATOMIC_SEQ_CST) &
                    1u);
            }
            bool apply(const timpani::node::phase0::NPrepared& prepared,
                       timpani::node::phase0::ApplyResult& result) override
            {
                return timer_.apply_phase0_table(prepared, result);
            }
            bool shm_state(uint32_t& generation, bool& magic_valid) override
            {
                return timpani::node::phase0::read_shm_state(generation,
                                                             magic_valid);
            }
            bool clear_inactive_bank() override
            {
                // Staging an empty table clears the inactive (old) bank.
                return bpf_.stage_table(timpani::node::phase0::NPrepared());
            }
            void update_tracking(
                const timpani::node::phase0::NPrepared& prepared) override
            {
                std::lock_guard<std::mutex> lock(map_mutex_);
                pids_.clear();
                slots_.clear();
                hashes_.clear();
                cbs_keys_.clear();
                ids_.clear();
                task_names_.clear();
                for (const auto& item : prepared.tasks) {
                    const auto& task = item.second;
                    pids_[task.workload_id].push_back(task.pid);
                    hashes_[task.workload_id] = task.workload_id_hash;
                    ids_[task.workload_id_hash] = task.workload_id;
                    task_names_.set(item.first, task.task_id);
                }
                for (const auto& slot : prepared.slots) {
                    const auto id =
                        prepared.workloads.find(slot.workload_id_hash);
                    if (id != prepared.workloads.end()) {
                        slots_[id->second].push_back(
                            TtSlotKey{slot.cpu, slot.slot_idx});
                    }
                }
            }
            void reset_faults(
                const timpani::node::phase0::FaultLimits& limits) override
            {
                faults_.clear_state();
                faults_.update_current_limits(limits);
            }

          private:
            timpani::node::TimerMaster& timer_;
            timpani::node::BpfLoader& bpf_;
            timpani::node::FaultMonitor& faults_;
            std::mutex& map_mutex_;
            std::map<std::string, std::vector<pid_t>>& pids_;
            std::map<std::string, std::vector<TtSlotKey>>& slots_;
            std::map<std::string, uint64_t>& hashes_;
            std::map<std::string, std::vector<uint64_t>>& cbs_keys_;
            std::map<uint64_t, std::string>& ids_;
            timpani::node::TaskNameMap& task_names_;
        };
        Phase0Port phase0_port(
            timer_master, bpf_loader, fault_monitor, workload_map_mutex,
            workload_to_pids, workload_to_slots, workload_to_hash,
            workload_to_cbs_keys, workload_hash_to_id, task_hash_to_name);

        // Phase 0 attempt on the main non-RT loop: pre-check, boundary
        // handover, completion checks and cleanup before the ACK decision.
        auto run_phase0_attempt =
            [&phase0_active, &phase0_node_id, &phase0_isolated_mask,
             &phase0_port](
                const timpani::node::v1::HierarchicalScheduleTable& table)
            -> timpani::node::phase0::AttemptResult {
            namespace phase0 = timpani::node::phase0;
            phase0::NodeEnvironment env;
            env.node_id = phase0_node_id;
            env.isolated_cpu_mask = phase0_isolated_mask;
            env.now_ns = phase0::realtime_now_ns();
            env.resolve_pids = phase0::scan_proc_pids;
            if (!phase0::read_shm_generation(env.shm_generation)) {
                return phase0::rejected_attempt(phase0_node_id,
                                                table.table_id(),
                                                "SHM generation unavailable");
            }
            return phase0::run_attempt(table, env, phase0_active, phase0_port);
        };

        // A table from Timpani-O: apply it, then keep it and the names it
        // could not find for the late binding scan. The new table replaces
        // the old one and its names.
        auto apply_table_from_o =
            [&apply_full_table, &late_bind_mutex, &late_binding](
                const timpani::node::v1::HierarchicalScheduleTable& table)
            -> FullTableApplyResult {
            std::lock_guard<std::mutex> late_lock(late_bind_mutex);
            FullTableApplyResult result = apply_full_table(table);
            late_binding.on_table(table, result.unresolved);
            if (!result.unresolved.empty()) {
                std::cout << "[main] Table applied with unresolved task(s): "
                          << timpani::node::format_task_names(result.unresolved)
                          << std::endl;
            }
            return result;
        };

        // One scan of the main loop: apply the stored table again when a
        // task it could not find has appeared, by the same code path as at
        // apply time. Without such a task it does nothing, so a name that
        // never appears causes no apply.
        auto run_late_binding_scan = [&apply_full_table, &late_bind_mutex,
                                      &late_binding]() {
            std::lock_guard<std::mutex> late_lock(late_bind_mutex);
            late_binding.scan(
                task_exists,
                [&apply_full_table](
                    const timpani::node::v1::HierarchicalScheduleTable& table,
                    const std::set<std::string>& found) {
                    std::cout << "[main] Late binding: found "
                              << timpani::node::format_task_names(found)
                              << "; applying the stored table again"
                              << std::endl;
                    // No second TableApplied: Timpani-O already has the
                    // answer for this table_id.
                    const FullTableApplyResult result = apply_full_table(table);
                    if (!result.success) {
                        std::cerr << "[main] Late binding apply error: "
                                  << result.error << std::endl;
                    }
                    std::cout
                        << "[main] Late binding done: unresolved="
                        << timpani::node::format_task_names(result.unresolved)
                        << std::endl;
                    return result.unresolved;
                });
        };

        if (!phase0_enabled) {
            node_client.set_table_callback(
                [&node_client, &apply_table_from_o](const auto& table) {
                    const auto result = apply_table_from_o(table);
                    node_client.send_table_applied(
                        table.table_id(), result.success, result.error);
                });
        } else {
            node_client.set_table_callback([&node_client, &phase0_attempt](
                                               const auto& table) {
                if (!phase0_attempt.offer(table)) {
                    node_client.send_table_applied(table.table_id(), false,
                                                   "busy: update in progress");
                }
            });
            node_client.set_update_callback([&node_client](const auto& update) {
                node_client.send_table_applied(
                    update.table_id(), false,
                    "delta update is outside Phase 0");
            });
        }

        if (phase0_enabled && !timer_master.enable_phase0()) {
            std::cerr << "[main] Failed to enable the Phase 0 timer mode"
                      << std::endl;
            return 1;
        }
        timer_master.start();
        node_client.connect();

        if (!phase0_enabled) {
            // Daemon simply waits for shutdown signal
            while (!g_shutdown) {
                sleep(1);
                report_kick_failures();
                report_replenish_stats(/*is_final=*/false);
                // A signal ends sleep() early: no apply once shutdown began.
                if (!g_shutdown) run_late_binding_scan();
            }
        } else {
            namespace phase0 = timpani::node::phase0;
            timpani::node::v1::HierarchicalScheduleTable phase0_table;
            while (!g_shutdown) {
                report_kick_failures();
                report_replenish_stats(/*is_final=*/false);
                if (!phase0_attempt.wait_take(phase0_table,
                                              std::chrono::milliseconds(500))) {
                    continue;
                }
                const phase0::AttemptResult result =
                    run_phase0_attempt(phase0_table);
                const bool applied =
                    result.outcome == phase0::AttemptOutcome::kApplied;
                (applied ? std::cout : std::cerr) << result.log << std::endl;
                if (result.outcome == phase0::AttemptOutcome::kTrialFailed) {
                    // Neither ACK nor restore after the handover started.
                    // The attempt stays busy and Timpani-O stops the trial on
                    // the disconnect (L-P0-06).
                    node_client.disconnect();
                    break;
                }
                // Clear busy before ACK so the next request is not rejected.
                phase0_attempt.finish();
                node_client.send_table_applied(phase0_table.table_id(),
                                               applied, result.reason);
            }
            while (!g_shutdown) {
                sleep(1);
                report_kick_failures();
                report_replenish_stats(/*is_final=*/false);
            }
        }

        std::cout << "\nShutting down..." << std::endl;

        timer_master.stop();
        replenisher.stop();
        report_replenish_stats(/*is_final=*/true);
        fault_monitor.stop();
        evt_runtime.stop();  // before disconnect: its reports use node_client
#ifdef CONFIG_TRACE_BPF_EVENT
        schedstat_monitor.stop();
        if (gpdata_writer) {
            gpdata_writer->stop();
        }
#endif
        node_client.disconnect();

    } catch (const std::exception& e) {
        std::cerr << "Fatal error: " << e.what() << std::endl;
        return 1;
    }

    return 0;
}
