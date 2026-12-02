// SPDX-FileCopyrightText: Copyright 2026 LG Electronics Inc.
// SPDX-License-Identifier: MIT

#include "bpf_loader.h"

#include <bpf/bpf.h>
#include <bpf/libbpf.h>
#include <dirent.h>
#include <sched.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstring>
#include <fstream>
#include <iostream>
#include <map>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "phase0_prepare.h"
#include "timpani.skel.h"

#ifndef SCHED_EXT
#define SCHED_EXT 7
#endif

namespace {

struct StageSchedAttr {
    uint32_t size;
    uint32_t sched_policy;
    uint64_t sched_flags;
    int32_t sched_nice;
    uint32_t sched_priority;
    uint64_t sched_runtime;
    uint64_t sched_deadline;
    uint64_t sched_period;
};

struct SavedSchedPolicy {
    pid_t pid;
    int policy;
    struct sched_param param;
};

static void restore_sched_policies(const std::vector<SavedSchedPolicy>& saved)
{
    for (auto it = saved.rbegin(); it != saved.rend(); ++it) {
        sched_setscheduler(it->pid, it->policy, &it->param);
    }
}

static bool ensure_tasks_sched_ext(
    const std::map<uint64_t, timpani::node::phase0::TaskRecord>& tasks,
    std::vector<SavedSchedPolicy>& switched)
{
    for (const auto& [task_hash, task] : tasks) {
        (void)task_hash;
        if (task.pid <= 0) {
            restore_sched_policies(switched);
            switched.clear();
            return false;
        }
        const pid_t pid = static_cast<pid_t>(task.pid);
        const int policy = sched_getscheduler(pid);
        if (policy < 0) {
            std::cerr << "[BpfLoader] sched_getscheduler failed for pid=" << pid
                      << ": " << std::strerror(errno) << std::endl;
            restore_sched_policies(switched);
            switched.clear();
            return false;
        }
        if (policy == SCHED_EXT) continue;

        struct sched_param prev_param = {};
        if (sched_getparam(pid, &prev_param) != 0) {
            std::cerr << "[BpfLoader] sched_getparam failed for pid=" << pid
                      << ": " << std::strerror(errno) << std::endl;
            restore_sched_policies(switched);
            switched.clear();
            return false;
        }

        StageSchedAttr attr = {};
        attr.size = sizeof(attr);
        attr.sched_policy = SCHED_EXT;
        if (syscall(SYS_sched_setattr, pid, &attr, 0) < 0) {
            std::cerr << "[BpfLoader] sched_setattr(SCHED_EXT) failed for pid="
                      << pid << ": " << std::strerror(errno) << std::endl;
            restore_sched_policies(switched);
            switched.clear();
            return false;
        }
        switched.push_back(SavedSchedPolicy{pid, policy, prev_param});
    }
    return true;
}

/**
 * parse_cpu_range_to_mask() - Convert a cpuset range string (e.g. "2-3,5") to
 * a bitmask.  Returns 0 if the string is empty or unparseable.
 */
static uint64_t parse_cpu_range_to_mask(const std::string& range_str)
{
    uint64_t mask = 0;
    std::istringstream ss(range_str);
    std::string token;
    while (std::getline(ss, token, ',')) {
        // strip whitespace
        auto trim = [](std::string& s) {
            s.erase(0, s.find_first_not_of(" \t\r\n"));
            s.erase(s.find_last_not_of(" \t\r\n") + 1);
        };
        trim(token);
        if (token.empty()) continue;
        auto dash = token.find('-');
        if (dash == std::string::npos) {
            int cpu = std::stoi(token);
            if (cpu >= 0 && cpu < 64) mask |= (1ULL << cpu);
        } else {
            int lo = std::stoi(token.substr(0, dash));
            int hi = std::stoi(token.substr(dash + 1));
            for (int c = lo; c <= hi && c < 64; c++) mask |= (1ULL << c);
        }
    }
    return mask;
}

/**
 * read_file_line() - Read the first non-empty line of a file.
 * Returns empty string on failure.
 */
static std::string read_file_line(const std::string& path)
{
    std::ifstream f(path);
    if (!f.is_open()) return {};
    std::string line;
    while (std::getline(f, line)) {
        if (!line.empty()) return line;
    }
    return {};
}

/**
 * scan_cgroup_tree_for_isolated() - Walk /sys/fs/cgroup recursively and
 * aggregate cpuset.cpus.effective for all cgroups whose
 * cpuset.cpus.partition == "isolated".
 *
 * This is the Stage-2 fallback when the root-level cpuset.cpus.isolated knob
 * is unavailable or empty (older kernels, unusual configs).
 */
static uint64_t scan_cgroup_tree_for_isolated(const std::string& base)
{
    uint64_t mask = 0;
    DIR* dir = opendir(base.c_str());
    if (!dir) return 0;

    struct dirent* entry;
    while ((entry = readdir(dir)) != nullptr) {
        if (entry->d_name[0] == '.') continue;
        if (entry->d_type != DT_DIR) continue;

        std::string sub = base + "/" + entry->d_name;

        // Check if this cgroup is an isolated partition
        std::string part_val = read_file_line(sub + "/cpuset.cpus.partition");
        if (part_val == "isolated") {
            std::string eff = read_file_line(sub + "/cpuset.cpus.effective");
            if (eff.empty()) eff = read_file_line(sub + "/cpuset.cpus");
            mask |= parse_cpu_range_to_mask(eff);
        }

        // Recurse
        mask |= scan_cgroup_tree_for_isolated(sub);
    }
    closedir(dir);
    return mask;
}

/**
 * detect_isolated_cpu_mask() - Detect isolated CPUs from cgroup v2.
 *
 * Stage 1: Read /sys/fs/cgroup/cpuset.cpus.isolated (root-level aggregate).
 *          This file is always accurate regardless of where child cgroup
 *          partitions were created.
 * Stage 2: If Stage 1 is unavailable or empty, scan the cgroup tree for
 *          cgroups with cpuset.cpus.partition == "isolated".
 *
 * Returns the bitmask of isolated CPUs, or 0 if none found.
 */
static uint64_t detect_isolated_cpu_mask()
{
    // Stage 1: root aggregate knob (kernel 5.14+, cgroup v2)
    static const std::string ISOLATED_KNOB = "/sys/fs/cgroup/cpuset.cpus.isolated";
    std::string val = read_file_line(ISOLATED_KNOB);
    if (!val.empty()) {
        uint64_t mask = parse_cpu_range_to_mask(val);
        if (mask != 0) {
            std::cout << "[BpfLoader] Isolated CPUs (Stage 1 — "
                      << ISOLATED_KNOB << "): " << val << std::endl;
            return mask;
        }
    }

    // Stage 2: cgroup tree scan
    std::cout << "[BpfLoader] cpuset.cpus.isolated empty or unavailable, "
                 "falling back to cgroup tree scan..." << std::endl;
    uint64_t mask = scan_cgroup_tree_for_isolated("/sys/fs/cgroup");
    if (mask != 0) {
        std::cout << "[BpfLoader] Isolated CPUs (Stage 2 — tree scan): "
                  << "mask=0x" << std::hex << mask << std::dec << std::endl;
    }
    return mask;
}

} // anonymous namespace

namespace timpani {
namespace node {

BpfLoader::BpfLoader()
    : active_map_idx_(0),
      isolated_cpu_mask_(0),
      banking_enabled_(false),
      skel_(nullptr)
{
}

BpfLoader::~BpfLoader() {
    unload_programs();
}

void BpfLoader::enable_banking() {
    if (skel_) {
        std::cerr << "[BpfLoader] Ignoring enable_banking() after BPF "
                     "programs are loaded; call before load_programs()."
                  << std::endl;
        return;
    }
    banking_enabled_ = true;
}

bool BpfLoader::load_programs() {
    // Detect isolated CPUs before loading the BPF program so the mask can be
    // injected into the BPF global (skel->bss->isolated_cpu_mask) before
    // attach.  The BPF init() op uses this mask to create per-CPU TT DSQs
    // only for actually-isolated CPUs — no hardcoded CPU count needed.
    uint64_t iso_mask = detect_isolated_cpu_mask();
    if (iso_mask == 0) {
        // No isolated CPUs found: scx_timpani has no CPUs to manage.
        // This is a fatal misconfiguration for an RT system — abort rather
        // than silently running without RT guarantees.
        std::cerr << "[BpfLoader] FATAL: No isolated CPUs detected from cgroup.\n"
                  << "            Expected: /sys/fs/cgroup/cpuset.cpus.isolated\n"
                  << "                  or: a cgroup with cpuset.cpus.partition=isolated\n"
                  << "            Configure CPU isolation before starting timpani-n."
                  << std::endl;
        return false;
    }

    isolated_cpu_mask_ = iso_mask;

    // Open skeleton (parse BPF ELF, do NOT load yet)
    skel_ = timpani_bpf__open();
    if (!skel_) {
        std::cerr << "[BpfLoader] Failed to open BPF skeleton" << std::endl;
        return false;
    }

    // Inject isolated CPU mask into BPF .rodata global BEFORE load+verifier.
    // isolated_cpu_mask is declared `volatile const` in BPF source, so the
    // skeleton exposes it via ->rodata (writable before load, read-only after).
    // The BPF init() callback reads this to create per-CPU TT DSQs.
    skel_->rodata->isolated_cpu_mask = iso_mask;
    skel_->rodata->banking_enabled = banking_enabled_ ? 1u : 0u;
    std::cout << "[BpfLoader] Injecting isolated_cpu_mask=0x"
              << std::hex << iso_mask << std::dec
              << " banking_enabled=" << (banking_enabled_ ? 1 : 0)
              << " into BPF .rodata" << std::endl;

    // Load (verifier runs here) then attach (init() called here)
    if (timpani_bpf__load(skel_) != 0) {
        std::cerr << "[BpfLoader] Failed to load BPF skeleton" << std::endl;
        unload_programs();
        return false;
    }

    int err = timpani_bpf__attach(skel_);
    if (err) {
        std::cerr << "[BpfLoader] Failed to attach BPF skeleton" << std::endl;
        unload_programs();
        return false;
    }

    return true;
}

void BpfLoader::unload_programs() {
    if (skel_) {
        timpani_bpf__destroy(skel_);
        skel_ = nullptr;
    }
    isolated_cpu_mask_ = 0;
}

int BpfLoader::tt_table_fd() const {
    if (!skel_) return -1;
    return bpf_map__fd(active_map_idx_ == 0 ? skel_->maps.tt_table_map_0
                                             : skel_->maps.tt_table_map_1);
}

int BpfLoader::cbs_fd() const {
    if (!skel_) return -1;
    return bpf_map__fd(active_map_idx_ == 0 ? skel_->maps.cbs_map_0
                                             : skel_->maps.cbs_map_1);
}

int BpfLoader::task_meta_fd() const {
    if (!skel_) return -1;
    return bpf_map__fd(active_map_idx_ == 0 ? skel_->maps.task_meta_map_0
                                             : skel_->maps.task_meta_map_1);
}

bool BpfLoader::update_tt_slot(const TtSlotKey& key, const TtSlotBpf& slot) {
    int fd = tt_table_fd();
    if (fd < 0) return false;
    return bpf_map_update_elem(fd, &key, &slot, BPF_ANY) == 0;
}

bool BpfLoader::update_cbs_state(uint64_t hash, const CbsState& state) {
    int fd = cbs_fd();
    if (fd < 0) return false;
    return bpf_map_update_elem(fd, &hash, &state, BPF_ANY) == 0;
}

bool BpfLoader::update_task_meta(uint32_t pid, const TaskMeta& meta) {
    int fd = task_meta_fd();
    if (fd < 0) return false;
    return bpf_map_update_elem(fd, &pid, &meta, BPF_ANY) == 0;
}

bool BpfLoader::delete_task_meta(uint32_t pid) {
    int fd = task_meta_fd();
    if (fd < 0) return false;
    return bpf_map_delete_elem(fd, &pid) == 0;
}

bool BpfLoader::delete_tt_slot(const TtSlotKey& key) {
    int fd = tt_table_fd();
    if (fd < 0) return false;
    return bpf_map_delete_elem(fd, &key) == 0;
}

bool BpfLoader::delete_cbs_state(uint64_t hash) {
    int fd = cbs_fd();
    if (fd < 0) return false;
    return bpf_map_delete_elem(fd, &hash) == 0;
}

bool BpfLoader::update_current_slot(uint32_t cpu, uint32_t slot_idx) {
    if (!skel_) return false;
    return bpf_map_update_elem(bpf_map__fd(skel_->maps.current_slot_map), &cpu, &slot_idx, BPF_ANY) == 0;
}

bool BpfLoader::update_next_tt_start(uint32_t cpu, uint64_t next_start_ns) {
    if (!skel_) return false;
    return bpf_map_update_elem(bpf_map__fd(skel_->maps.next_tt_start_map), &cpu, &next_start_ns, BPF_ANY) == 0;
}

int BpfLoader::get_fault_ringbuf_fd() const {
    if (!skel_) return -1;
    return bpf_map__fd(skel_->maps.fault_ringbuf);
}

void BpfLoader::swap_shadow_maps() {
    active_map_idx_ = 1 - active_map_idx_;
}

int BpfLoader::get_active_map_idx() const {
    return active_map_idx_;
}

int BpfLoader::get_shadow_map_idx() const {
    return 1 - active_map_idx_;
}

bool BpfLoader::clear_bank(int bank) {
    if (!skel_) return false;
    bank = clamp_bank(bank);

    struct {
        struct bpf_map* map;
        size_t key_size;
    } maps[3] = {
        {bank == 0 ? skel_->maps.tt_table_map_0 : skel_->maps.tt_table_map_1,
         sizeof(TtSlotKey)},
        {bank == 0 ? skel_->maps.cbs_map_0 : skel_->maps.cbs_map_1,
         sizeof(uint64_t)},
        {bank == 0 ? skel_->maps.task_meta_map_0 : skel_->maps.task_meta_map_1,
         sizeof(uint32_t)},
    };

    for (const auto& m : maps) {
        int fd = bpf_map__fd(m.map);
        if (fd < 0) return false;
        std::vector<uint8_t> key(m.key_size, 0);
        std::vector<uint8_t> next(m.key_size, 0);
        // Walk every entry and delete it. bpf_map_get_next_key() returns
        // -ENOENT when the walk is exhausted.
        int ret = bpf_map_get_next_key(fd, nullptr, next.data());
        while (ret == 0) {
            std::swap(key, next);
            if (bpf_map_delete_elem(fd, key.data()) != 0) {
                return false;  // cleanup failure: bank left dirty
            }
            ret = bpf_map_get_next_key(fd, key.data(), next.data());
        }
        if (ret != -ENOENT) return false;
    }
    return true;
}

bool BpfLoader::stage_table(const phase0::NPrepared& prepared) {
    if (!skel_) return false;

    int shadow = get_shadow_map_idx();
    // The shadow bank must have no in-flight BPF references before it is
    // cleared; otherwise a running callback could read a half-written bank.
    if (__atomic_load_n(
            &skel_->bss->kernel_control.bank_active_refs[shadow],
            __ATOMIC_ACQUIRE) != 0) {
        return false;
    }

    int tt_fd = bpf_map__fd(shadow == 0 ? skel_->maps.tt_table_map_0
                                        : skel_->maps.tt_table_map_1);
    int meta_fd = bpf_map__fd(shadow == 0 ? skel_->maps.task_meta_map_0
                                           : skel_->maps.task_meta_map_1);
    int cbs_fd = bpf_map__fd(shadow == 0 ? skel_->maps.cbs_map_0
                                          : skel_->maps.cbs_map_1);
    if (tt_fd < 0 || meta_fd < 0 || cbs_fd < 0) {
        return false;
    }

    // With SCX_OPS_SWITCH_PARTIAL, a task not on SCHED_EXT is invisible to
    // scx_timpani. Ensure every prepared PID/TID is on SCHED_EXT on this
    // non-RT path; if staging itself fails, roll back tasks newly switched
    // in this call. If a later handover step rejects and discards the staged
    // bank, newly switched tasks stay on SCHED_EXT with no active TaskMeta
    // and fall back to SCX_DSQ_GLOBAL (matching sample_apps startup).
    std::vector<SavedSchedPolicy> switched_policies;
    if (!prepared.tasks.empty() &&
        !ensure_tasks_sched_ext(prepared.tasks, switched_policies)) {
        return false;
    }

    struct StageContext {
        BpfLoader* self;
        int shadow;
        int tt_fd;
        int meta_fd;
        const std::vector<phase0::PreparedSlot>* slots;
        std::vector<std::pair<uint64_t, const phase0::TaskRecord*>> tasks;
        std::map<uint64_t, const phase0::PreparedSlot*> slot_by_task;
    };

    StageContext ctx;
    ctx.self = this;
    ctx.shadow = shadow;
    ctx.tt_fd = tt_fd;
    ctx.meta_fd = meta_fd;
    ctx.slots = &prepared.slots;
    for (const auto& slot : prepared.slots) {
        ctx.slot_by_task.emplace(slot.task_id_hash, &slot);
    }
    ctx.tasks.reserve(prepared.tasks.size());
    for (const auto& [task_hash, task] : prepared.tasks) {
        ctx.tasks.emplace_back(task_hash, &task);
    }

    BankWriter writer = {};
    writer.ctx = &ctx;
    writer.clear = [](void* raw) -> int {
        auto* c = static_cast<StageContext*>(raw);
        return c->self->clear_bank(c->shadow) ? 0 : -1;
    };
    writer.write_tt = [](void* raw, int i) -> int {
        auto* c = static_cast<StageContext*>(raw);
        const auto& slot = (*c->slots)[static_cast<size_t>(i)];
        TtSlotKey key = {.cpu = slot.cpu, .slot_idx = slot.slot_idx};
        TtSlotBpf bpf_slot = {};
        bpf_slot.workload_id_hash = slot.workload_id_hash;
        bpf_slot.task_id_hash = slot.task_id_hash;
        bpf_slot.offset_us = slot.offset_us;
        bpf_slot.duration_us = slot.duration_us;
        bpf_slot.deadline_us = slot.deadline_us;
        bpf_slot.cpu = slot.cpu;
        return bpf_map_update_elem(c->tt_fd, &key, &bpf_slot, BPF_ANY) == 0
                   ? 0
                   : -1;
    };
    writer.write_meta = [](void* raw, int i) -> int {
        auto* c = static_cast<StageContext*>(raw);
        const auto& [task_hash, task_ptr] = c->tasks[static_cast<size_t>(i)];
        if (!task_ptr || task_ptr->pid <= 0) return -1;
        TaskMeta meta = {};
        meta.workload_id_hash = task_ptr->workload_id_hash;
        meta.task_id_hash = task_hash;
        meta.assigned_cpu = task_ptr->assigned_cpu;
        meta.scheduling_type = SCHED_TYPE_TT;
        meta.tt_runnable = 0;
        meta.activation_ns = 0;
        auto it = c->slot_by_task.find(task_hash);
        if (it != c->slot_by_task.end()) {
            meta.slot_duration_us = it->second->duration_us;
            meta.layer = static_cast<uint8_t>(it->second->layer_index);
        }
        uint32_t pid = static_cast<uint32_t>(task_ptr->pid);
        return bpf_map_update_elem(c->meta_fd, &pid, &meta, BPF_ANY) == 0 ? 0
                                                                          : -1;
    };
    writer.write_cbs = [](void*, int) -> int { return 0; };

    // CBS states: Phase 0 candidates never contain CBS entries (rejected at
    // the P0-T02 pre-check), so n_cbs=0 leaves the cleared shadow CBS map
    // empty. CBS staging is deferred to a later phase.
    if (!stage_bank(writer, static_cast<int>(prepared.slots.size()),
                    static_cast<int>(ctx.tasks.size()), 0)) {
        restore_sched_policies(switched_policies);
        return false;
    }

    return true;
}

void BpfLoader::apply_table_update() {
    if (!skel_) return;
    int old = clamp_bank(active_map_idx_);
    swap_shadow_maps();
    // Legacy/non-boundary compatibility switchover (DDR-011 D-P0-03).
    // Phase 0 boundary handover uses select_staged_bank() instead.
    apply_handover(&skel_->bss->kernel_control, active_map_idx_);
    if (__atomic_load_n(
            &skel_->bss->kernel_control.bank_active_refs[old],
            __ATOMIC_ACQUIRE) == 0) {
        clear_bank(old);
    }
}

::KernelControl* BpfLoader::kernel_control() {
    if (!skel_ || !skel_->bss) return nullptr;
    return &skel_->bss->kernel_control;
}

bool BpfLoader::tt_runnable_count(uint32_t cpu, uint64_t& count) const {
    if (!skel_) return false;
    int fd = bpf_map__fd(skel_->maps.tt_runnable_count_map);
    if (fd < 0) return false;
    return bpf_map_lookup_elem(fd, &cpu, &count) == 0;
}

bool BpfLoader::tt_held_count(uint32_t cpu, uint64_t& count) const {
    if (!skel_) return false;
    int fd = bpf_map__fd(skel_->maps.tt_held_count_map);
    if (fd < 0) return false;
    return bpf_map_lookup_elem(fd, &cpu, &count) == 0;
}

bool BpfLoader::tt_retired_count(uint32_t cpu, uint64_t& count) const {
    if (!skel_) return false;
    int fd = bpf_map__fd(skel_->maps.tt_retired_count_map);
    if (fd < 0) return false;
    return bpf_map_lookup_elem(fd, &cpu, &count) == 0;
}

bool BpfLoader::reset_tt_hold_tracking() {
    if (!skel_ || !skel_->bss) return false;
    const uint64_t dec_failures = __atomic_load_n(
        &skel_->bss->tt_decrement_failure_count, __ATOMIC_ACQUIRE);
    if (dec_failures != 0) {
        std::cerr << "[BpfLoader] TT counter CAS exhaustion detected ("
                  << dec_failures << "); refusing to reset hold tracking"
                  << std::endl;
        return false;
    }
    const uint64_t prev_hold_failures = __atomic_exchange_n(
        &skel_->bss->tt_hold_failure_count, 0u, __ATOMIC_ACQ_REL);
    if (prev_hold_failures != 0) {
        std::cerr << "[BpfLoader] Clearing prior tt_hold_failure_count="
                  << prev_hold_failures << " before next Phase 0 attempt"
                  << std::endl;
    }
    return true;
}

bool BpfLoader::tt_hold_tracking_healthy() const {
    return skel_ && skel_->bss &&
           __atomic_load_n(&skel_->bss->tt_hold_failure_count,
                           __ATOMIC_ACQUIRE) == 0 &&
           __atomic_load_n(&skel_->bss->tt_decrement_failure_count,
                           __ATOMIC_ACQUIRE) == 0;
}

bool BpfLoader::kick_tt_cpu(uint32_t cpu) {
    if (!skel_ || !skel_->data || cpu >= 64) return false;
    __atomic_store_n(&skel_->data->tt_kick_cpu_request, cpu,
                     __ATOMIC_RELEASE);
    LIBBPF_OPTS(bpf_test_run_opts, options);
    const int program_fd = bpf_program__fd(skel_->progs.kick_tt_cpu);
    return program_fd >= 0 &&
           bpf_prog_test_run_opts(program_fd, &options) == 0 &&
           options.retval == 0;
}

bool BpfLoader::drain_tt_held() {
    constexpr auto timeout = std::chrono::milliseconds(100);
    constexpr auto poll = std::chrono::milliseconds(1);
    const auto deadline = std::chrono::steady_clock::now() + timeout;

    for (;;) {
        if (!tt_hold_tracking_healthy()) return false;

        bool pending = false;
        for (uint32_t cpu = 0; cpu < 64; ++cpu) {
            if ((isolated_cpu_mask_ & (1ULL << cpu)) == 0) continue;
            uint64_t held = 0;
            uint64_t retired = 0;
            if (!tt_held_count(cpu, held) ||
                !tt_retired_count(cpu, retired))
                return false;
            if (held != 0 || retired != 0) {
                pending = true;
                if (!kick_tt_cpu(cpu)) return false;
            }
        }
        if (!pending) return true;
        if (std::chrono::steady_clock::now() >= deadline) return false;
        std::this_thread::sleep_for(poll);
    }
}

bool BpfLoader::select_staged_bank() {
    if (!skel_ || !skel_->bss) return false;
    swap_shadow_maps();
    __atomic_store_n(&skel_->bss->kernel_control.active_bank_idx,
                     static_cast<uint32_t>(active_map_idx_), __ATOMIC_SEQ_CST);
    return true;
}

} // namespace node
} // namespace timpani
