<!--
SPDX-FileCopyrightText: Copyright 2026 LG Electronics Inc.
SPDX-License-Identifier: MIT
-->

# LLD-009: Data-Driven Workload — Phase 0 Low-Level Design

**Date:** 2026-10-27
**Last Updated:** 2026-12-09 (009 independent-SHM rebaseline)
**Status:** Phase 0 Design Approved (2026-12-02) — Project Leader approved
`OI-DD-01`/`03`, the 008 field-allocation baseline, and Phase 0 scope; implementation and
target verification are not yet complete. The independent 009 SHM decision supersedes the prior 011 extension design and requires separate Project Leader approval before implementation.
**Parent Baseline:** [REQ-009](REQ-009-data-driven-workload.md) §1.5, §6, §7.1, §8.2, [SRS-009](SRS-009-data-driven-workload.md), [HLD-009](HLD-009-data-driven-workload.md)
**Design Decisions:** [DDR-009](DDR-009-data-driven-workload.md) `D-DD-P0-01`..`05`, [DDR-011](DDR-011-runtime-table-update.md) `D-P0-05`, `D-P0-06`

---

## 1. Design Boundary, Pre-Approval Scope, and Existing Integration Points

This document details only the common DAG data structures, ready/dispatch separation, TT/CBS execution adapters, prechecks, and test integration points for Phase 0. Phase 1 Window/mixed-`E2E` support and the Phase 2 `SKIP`/recovery state machine are excluded.

| Existing Integration Point | Phase 0 Detailed Design Intent | Approval / Compatibility Constraint |
|:---|:---|:---|
| `timpani-o/proto/*.proto` | An `optional` Task class override (`protoc >= 3.15`), structured `TaskReference` (`task_id` ↔ `TaskInfo.name`), and common DAG metadata for workload/task hash pairs (`ExecutionModel.DATA_FLOW = 2` is not used) | **`OI-DD-01` approved (2026-12-02; 008 `11/12/13` aligned)** |
| `sample-apps/src/libttsched.h/c` | Preserve the 011 1296 B ABI/API; add independent 009 `/timpani_data` mapping/TLS, exact-size ABI, 011/009 pair-generation validation, Source CAS, late attach, read-only `wait_data`, `pipeline_commit_alive`, and VFS-free RT checks | **`OI-DD-02` requires separate reapproval; replaces the 2026-12-02 011 extension approval** |
| `timpani-o/src/schedinfo_service.{h,cpp}` | Explicit-over-inherit resolution of `TaskInfo.temporal_class` in `ConvertToClassifiedTasks()`, safe rollback when `RegenerateAllSchedules()` fails, and Phase 0 rejection in `DDR-011` `phase0_runtime.cpp` whenever either the active or candidate table contains a Pipeline or L2 override (including active Pipeline removal/ordinary-TT replacement) | Preserve the existing API |
| `timpani-o/src/global_scheduler.*` | DAG validation, the CBS-only `hyperperiod_us > 0` guarantee, L1→L1 ordering in `place_tt_slots()` through `(topo_rank, deadline_us, ...)` + `min_start`, and separate graph metadata generation | Preserve the existing API |
| `timpani-n/src/main.cpp` | Local validation and registration of TT/CBS entries with common graph metadata, rejection of `ExecutionModel.DATA_FLOW` (`EINVAL`), routing Pipeline metadata into `phase0::NPrepared` / `TimerMaster::enable_phase0()`, and Phase 0 rejection of runtime updates whenever either the active or candidate table contains a Pipeline (including removal or ordinary-TT replacement) | No per-layer feasibility recalculation |
| `timpani-n/src/timer_master.*`, `phase0_handover.*` | On the `DDR-011 Phase 0` resident RT thread, preserve existing `ttsched_shm_publish_release()` while validating the 011 generation / 009 `schedule_generation` pair for L1 Source/Successor gates. Connect the independent 009 `publication_guard` to 011 `tt_handover_gate` only through the ordered publication protocol. | No 011 layout change or L2 release |
| `timpani-n/src/bpf/timpani.bpf.c` | Reuse the existing `SCHED_TYPE_TT`/`CBS` dispatch gates without change | No separate DSQ |

---

## 2. L-DD-P0-01 — Independent `/timpani_data` Shared-Memory Layout

Apply the same ownership principle used by 008 `/timpani_evt`: 009 Pipeline state is
not appended to DDR-011 `/timpani_ttsched`. Timpani-N owns a separate POSIX SHM
object. The 011 `struct timpani_ttsched_shm` size, field offsets,
`version = 2U`, `tasks[]`/`releases[]`, and publication protocol remain unchanged.
The working 009 object name `/timpani_data` and library namespace are fixed at
implementation approval; both must remain independent of every other feature's
name, magic, and version.

```c
#define TIMPANI_DATA_NAME        "/timpani_data" /* working name */
#define TIMPANI_DATA_MAGIC       0x44415441U      /* "DATA" */
#define TIMPANI_DATA_ABI_VERSION 1U
#define TIMPANI_MAX_TASKS        32U
#define TIMPANI_MAX_OUT_EDGES    8U

#define TIMPANI_PUB_WRITER_PENDING 0x80000000U
#define TIMPANI_PUB_SHUTDOWN_MS    50U
#define TIMPANI_TRIG_ALL           0U
#define TIMPANI_TRIG_ANY           1U /* prohibited in Phase 0 */

#define TIMPANI_READY_MASK             0x0000FFFFULL
#define TIMPANI_SOURCE_STATE_FREE      0x00000000ULL
#define TIMPANI_SOURCE_STATE_PUBLISHED 0x00010000ULL
#define TIMPANI_SOURCE_STATE_CLAIMED   0x00020000ULL
#define TIMPANI_SLOT_ACTIVATED         0x00040000ULL
#define TIMPANI_SOURCE_HAS_TOKEN       TIMPANI_SLOT_ACTIVATED
#define TIMPANI_READY_SEQUENCE_SHIFT   32
#define TIMPANI_READY_SEQUENCE_MASK    0xFFFFFFFFULL

struct timpani_out_edge {
    uint16_t dst_slot_idx;
    uint16_t bit_idx;
};

enum timpani_exec_model {
    TIMPANI_EXEC_TT = 0,
    TIMPANI_EXEC_CBS = 1
};

struct timpani_pipeline_slot {
    uint64_t workload_id_hash;
    uint64_t task_id_hash;
    uint64_t ready_state;
    uint32_t required_mask;
    uint32_t dispatch_counter; /* sole 009 futex wait/wake word */
    uint16_t num_out_edges;
    uint16_t trigger_mode;
    uint16_t execution_model;
    uint16_t reserved;
    struct timpani_out_edge out_edges[TIMPANI_MAX_OUT_EDGES];
};

struct timpani_data_header {
    uint32_t magic;
    uint16_t abi_version;
    uint16_t reserved0;
    uint32_t abi_size;
    uint32_t publication_guard;
    uint64_t instance_id;
    uint64_t publication_generation;
    uint64_t schedule_generation; /* binding to active /timpani_ttsched generation */
    uint64_t origin_epoch_ns;
    uint64_t hyperperiod_us;
    uint32_t n_pipeline_tasks;
    uint32_t max_pipeline_tasks;
};

struct timpani_data_shm {
    struct timpani_data_header header;
    struct timpani_pipeline_slot pipeline[TIMPANI_MAX_TASKS];
};

_Static_assert(__atomic_always_lock_free(sizeof(uint64_t), 0),
               "64-bit ready_state must be lock-free");
_Static_assert(sizeof(struct timpani_pipeline_slot) == 72,
               "keep Pipeline slot size stable");
_Static_assert(sizeof(struct timpani_data_shm) ==
                   sizeof(struct timpani_data_header) +
                       TIMPANI_MAX_TASKS * sizeof(struct timpani_pipeline_slot),
               "009 ABI size must be self-consistent");
```

### 2.1 011 ABI Invariance and Three-Object Separation

| Object | Ownership / Content | 009 Contract |
|:---|:---|:---|
| `/timpani_evt` | 008 Event queue, Job, deadline | 009 neither reads nor writes its layout, permission, generation, or Event identity. |
| `/timpani_ttsched` | 011 TT wake/release/deadline | Preserve its size, offsets, version, and API. The 009 owner reads only the stable `generation` for binding validation. |
| `/timpani_data` | 009 DAG ready/token/dispatch state | 009-owned object with independent magic, version, size, instance, generation, ACL, and retirement. |

A missing, skewed, or corrupt 009 object must not break an 011-only client's
`ttsched_init()` or `ttsched_wait_next_period()`. Only Pipeline APIs fail closed.
Conversely, an invalid `/timpani_ttsched` object prevents both TT execution and 009
dispatch.

### 2.2 Mapping and API Initialization

- Preserve the existing `libttsched` public API and 011 mapping unchanged.
- 009 APIs add separate mapping state and TLS cursors. `/timpani_data` is opened
  once on the non-RT path, either at Pipeline-API first use or through an opt-in
  `ttsched_init()` branch.
- `fstat()` is independent per object. The 009 mapping uses exactly its advertised
  `abi_size`; the legacy 784/1296-byte 011 tiers do not apply.
- A 009 initialization failure is recorded in `g_data_init_errno` and returned by
  009 APIs. Existing TT APIs continue if the 011 mapping is valid.
- Unmapping uses object-specific mapping descriptors and sizes; unmapping one
  object must not reset the other object's state.
- RT paths perform no `shm_open`/`fstat`/`close`; stable-state checks use only
  atomic fields, Task name, and the generation pair.

### 2.3 Generation Binding and Ordered Publication

A 009 slot is bound to its Task key and 011 `schedule_generation`. Pair validation
requires:

1. `/timpani_ttsched`: valid magic, `version = 2U`, and a nonzero even generation.
2. `/timpani_data`: valid magic, 009 ABI version/size, nonzero even
   `publication_generation`, and matching `instance_id`.
3. 009 `schedule_generation == /timpani_ttsched.generation`.
4. Task key and execution model exactly match O→N metadata and 011 TT/CBS
   registration.

Any mismatch is stale and 009 wait/signal/release performs no work. Because two
POSIX SHM objects cannot be atomically replaced in one transaction, fix one
publication order: **011 stable publish → 009 valid publish → Timpani-N Pipeline-role
enable**. During the intermediate states, ordinary TT may run under 011, while
Pipeline Task TT release and every 009 API dispatch are disabled.

Phase 0 rejects Pipeline-bearing runtime table updates. Therefore no live 009
object handover is implemented; only startup, restart, and stop retirement are in
scope. On shutdown/restart, drain or abandon active 009 commits, invalidate and
unlink the object, and issue a new `instance_id` on recreation. An old client
mapping observes magic/instance mismatch, returns `ESTALE`, and reattaches on a
non-RT path.

### 2.4 Permission and Failure Boundary

Write access to `/timpani_data` grants no permission on 008 `/timpani_evt` or 011
`/timpani_ttsched`. Tasks with outgoing Pipeline edges (Source or intermediate producer) use an 009 writer mapping and are on the `timpani-data-pub` ACL allowlist. A Sink/terminal consumer that never signals a successor may use `O_RDONLY`; this requires no 008 or 011 write permission. Isolation against malicious corruption by a
writer in the same group remains a separate capability/mediator concern.

---

## 3. L-DD-P0-02 — `libttsched` Synchronization and Stable-Publication Checks (`libttsched.c`)

### 3.1 SHM Mapping, Deployment Permission Model, and Public API Contract

- Preserve `void ttsched_init(void)` and `int ttsched_wait_next_period(void)` as
  the 011 `/timpani_ttsched` ABI and behavior. An ordinary TT client must work
  without opening the 009 object.
- Pipeline APIs use an independent mapping descriptor (`g_data_mapping`) and 009
  TLS state (`g_data_shm`, `g_data_init_errno`, `g_data_generation`, Task index,
  cursor). Initialization validates and cleans the 011 and 009 mappings
  independently; failure in one does not reset the other's valid mapping.
- A Pipeline client's 009 call reads the stable 011 generation first and then
  validates `/timpani_data` `schedule_generation` against it together with the
  even 009 `publication_generation`. A mismatching
  `magic/version/abi_size/instance_id` fails immediately with `ENOTSUP`,
  `EINVAL`, or `ESTALE` as appropriate.
- A Task that can publish fan-out (Source or intermediate Producer) attaches to `/timpani_data` with `O_RDWR` and gains no write capability on `/timpani_evt` or `/timpani_ttsched`. A terminal Sink/Consumer may attach `O_RDONLY`; an intermediate Successor must use its writer mapping for `signal_ready()`.
- The four Pipeline APIs preserve the L2 Source release, destructive claim,
  signal, and Successor wait contract, while every RT revalidation checks the
  011/009 generation pair. Object permission errors use `EACCES`, skew uses
  `ENOTSUP`, stale/retired uses `ESTALE`, and ordinary inactive/unreceived state
  uses `EAGAIN` or an explicitly approved existing errno.
- Active-generation late attach is rejected with `ENOTSUP` in Phase 0. Only a
  client attached before first publication joins at cursor zero; multi-hop chain
  resynchronization remains unsupported.
- `ttsched_wait_data()` remains a read-only path and does not write the
  `publication_guard`. Source fan-out and writer commits use the guard to serialize
  with publication generation transitions.
- The existing TT `unmap_shm()` and the 009-specific unmap use each object's stored
  `map_size`. The 011 784/1296-byte compatibility tiers belong to the 011
  implementation and are never reinterpreted as a 009 layout.

### 3.2 Stable-Pair Checks and Pipeline API Algorithms

#### 3.2.1 Independent Mapping State

```c
static __thread volatile struct timpani_ttsched_shm* g_tt_shm;
static __thread volatile struct timpani_data_shm*     g_data_shm;
static __thread struct mapping_desc                  g_tt_mapping;
static __thread struct mapping_desc                  g_data_mapping;
static __thread int      g_data_init_errno;
static __thread uint64_t g_data_instance_id;
static __thread uint64_t g_data_publication_generation;
static __thread int32_t  g_task_idx = -1;
static __thread uint32_t g_last_dispatch_counter;
static __thread int      g_has_consumed_token;
static __thread uint32_t g_consumed_token;
```

Task-name lookup obtains the index from 011 `g_tt_shm->tasks[]` and uses that index
in 009 `g_data_shm->pipeline[]`. The 009 object stores no `tasks[]` name/counter/
release copy.

#### 3.2.2 011/009 Stable-Pair Check

```c
static inline int read_stable_tt_data_pair(
    const volatile struct timpani_ttsched_shm* tt,
    const volatile struct timpani_data_shm* data,
    uint64_t* out_tt_gen, uint64_t* out_data_gen, uint64_t* out_inst)
{
    uint32_t tt_magic = load_acquire(&tt->magic);
    uint32_t tt_ver   = load_acquire(&tt->version);
    uint32_t tt_gen   = load_acquire(&tt->generation);
    if (tt_magic != TIMPANI_TTSCHED_MAGIC || tt_ver != TIMPANI_TTSCHED_VERSION)
        return stale_errno(ENOTSUP);
    if (tt_gen == 0U || (tt_gen & 1U) != 0U)
        return stale_errno(ESTALE);

    const volatile struct timpani_data_header* h = &data->header;
    uint32_t data_guard = load_acquire(&h->publication_guard);
    if ((data_guard & TIMPANI_PUB_WRITER_PENDING) != 0U)
        return stale_errno(ESTALE);
    if (load_acquire(&h->magic) != TIMPANI_DATA_MAGIC ||
        load_acquire(&h->abi_version) != TIMPANI_DATA_ABI_VERSION ||
        load_acquire(&h->abi_size) != sizeof(*data))
        return stale_errno(ENOTSUP);

    uint64_t data_gen = load_acquire(&h->publication_generation);
    uint64_t inst     = load_acquire(&h->instance_id);
    uint64_t binding  = load_acquire(&h->schedule_generation);
    if (inst == 0ULL || data_gen == 0ULL || (data_gen & 1ULL) != 0ULL ||
        binding != tt_gen ||
        (g_data_instance_id != 0ULL && inst != g_data_instance_id))
        return stale_errno(ESTALE);

    *out_tt_gen   = tt_gen;
    *out_data_gen = data_gen;
    *out_inst     = inst;
    return 0;
}
```

The pair check uses no RT VFS. 011 skew follows 011 error policy; 009 skew follows
009 error policy. On mismatch it changes no SHM, cursor, or output.

#### 3.2.3 Source Release and Destructive Claim

```c
int ttsched_release_source(const char* task_name, uint32_t k)
{
    if (g_data_init_errno) return set_errno(g_data_init_errno);
    if (ttsched_pair_guard_enter(g_tt_shm, g_data_shm) < 0) return -1;

    int32_t idx = find_task_slot_in_011(g_tt_shm, task_name);
    if (idx < 0 || pipeline[idx].execution_model != TIMPANI_EXEC_CBS) {
        pair_guard_exit(); errno = EINVAL; return -1;
    }
    uint64_t old = load_acquire(&pipeline[idx].ready_state);
    for (;;) {
        if (source_state(old) != FREE || source_token(old) != previous_token(k)) {
            pair_guard_exit(); errno = source_error(old, k); return -1;
        }
        uint64_t next = source_word(k, PUBLISHED, HAS_TOKEN);
        if (cas_acq_rel(&pipeline[idx].ready_state, &old, next)) {
            pair_guard_exit(); return 0;
        }
    }
}

int ttsched_current_job_token(uint32_t* token)
{
    if (g_data_writable == 0) return set_errno(EACCES);
    if (ttsched_pair_guard_enter(g_tt_shm, g_data_shm) < 0) return -1;
    uint64_t old = load_acquire(&pipeline[g_task_idx].ready_state);
    if (source_state(old) != PUBLISHED) {
        pair_guard_exit(); errno = EAGAIN; return -1;
    }
    uint64_t claimed = source_word(source_token(old), CLAIMED, HAS_TOKEN);
    if (!cas_acq_rel(&pipeline[g_task_idx].ready_state, &old, claimed)) {
        pair_guard_exit(); errno = EAGAIN; return -1;
    }
    pair_guard_exit();
    *token = source_token(claimed);
    return 0;
}
```

There is no conversion between 008 Event `(gen,seq)` and 009 `k`. Timer Master stamps
an L1 Source and the transport adapter stamps an L2 Source only at actual
activation.

#### 3.2.4 `signal_ready(k)` and Fan-Out CAS

1. Acquire the pair guard and verify either Source `CLAIMED(k)` or a Successor token
   actually consumed by the previous `wait_data()`.
2. Preflight all outgoing-edge destination indices, required bits, trigger, model,
   destination sequence/duplicate state before the first CAS.
3. CAS-set the same-token predecessor bit. Duplicate is `EALREADY`, stale/future
   token is `ESTALE`, and unconsumed caller is `EAGAIN`.
4. When all bits are present, commit ready-sequence increment + mask reset in one
   64-bit CAS.
5. On fan-out success, transition Source `CLAIMED(k) -> FREE(k)`.
6. An L2 destination increments its 009 dispatch counter and wakes 009 futex after
   `ALL`; an L1 destination stays dormant until its next 011 TT slot adapter.

Preflight failure has zero mutation. A process exit during partial edge CAS is not a
Phase 0 atomic transaction and is not automatically recovered as success.

#### 3.2.5 `ttsched_wait_data()`

```c
int ttsched_wait_data(uint32_t* token)
{
    uint32_t cur;
    for (;;) {
        uint64_t tt_gen, data_gen, inst;
        if (read_stable_tt_data_pair(g_tt_shm, g_data_shm,
                                     &tt_gen, &data_gen, &inst) < 0)
            return -1;

        cur = load_acquire(
            &g_data_shm->pipeline[g_task_idx].dispatch_counter);
        if (counter_ahead(cur, g_last_dispatch_counter)) {
            uint32_t gap = (uint32_t)(cur - g_last_dispatch_counter);
            if (gap > 1U) { errno = EOVERFLOW; return -1; }

            uint32_t k = g_last_dispatch_counter;
            if (execution_model == TIMPANI_EXEC_TT)
                if (read_matching_tt_release(g_tt_shm, g_task_idx, k) < 0)
                    return -1;

            *token = k;
            g_last_dispatch_counter = k + 1U;
            g_has_consumed_token = 1;
            g_consumed_token = k;
            return 0;
        }
        futex_wait_009(&g_data_shm->pipeline[g_task_idx].dispatch_counter, cur);
    }
}
```

Wait uses only the 009 counter, never the 011 `tasks[].counter`. It reads an L1
deadline from 011 `releases[idx]` only after pair validation. Active-generation late
attach is `ENOTSUP`; cursor/output overflow is `EOVERFLOW`; 009 skew is
`ENOTSUP/EINVAL`; pair mismatch is `ESTALE`.

#### 3.2.6 Commit Guard and Publication

- `ttsched_pair_guard_enter()` validates 011/009, then acquires only the 009
  `publication_guard`.
- Source fan-out, writer commits, and Timer Master's L1 009 dispatch call
  `pipeline_commit_alive()` inside the guard.
- Wait uses a read-only seqlock and does not write the guard.
- Publication is 011 stable → 009 valid → Pipeline role enable; 009 retirement is
  009 magic invalidation → 009 counter kick/wake → `/timpani_data` unlink.
- The 009 owner never kicks 011 `tasks[].counter`.

---

---

## 4. L-DD-P0-03 — `Timpani-N` Prechecks, Stable Publication, and Timer Discipline

### 4.1 Non-RT Node-Local Suitability Checks (`main.cpp`)

Before applying a table, perform **(a) validation of the O→N wire input** and **(b) self-validation of the N-internal builder invariants immediately before SHM publication (§4.2 step 3)** on the non-RT path. On failure, reject the execution candidate without changing active state.
- **(a) Validate the O→N wire input (`HierarchicalScheduleTable` and `PipelineTaskConfig`):**
  - On receiving `model == ExecutionModel.DATA_FLOW (2)` in `LayerConfig`, immediately reject it as unsupported in Phase 0 with `EINVAL`.
  - Verify `hyperperiod_us > 0`, duplicate `PipelineTaskConfig` keys, predecessor/Successor limits, self-references, duplicate predecessors, and `trigger_mode == PIPELINE_TRIGGER_ALL`.
  - Group TT occurrence records by `(workload_id_hash, task_id_hash)`. A logical L1 Task may have one or more repeated `TtSlot` records on the same assigned CPU when `period < H`; all occurrences must use consistent Task identity and layer. A logical L2 Task maps to one `CbsConfig`.
  - Require every logical Task to map to exactly one execution model and reject a Task that appears in both TT and CBS representations.
  - Validate the representation ranges for TT-entry CPU/slot/timing and CBS-entry CPU/budget/period/deadline.
  - Verify that the Source/Successor role and execution layer are independent and that the class was not forcibly changed.
- **(b) Self-validate N-internal builder invariants (§4.2 step 3):** For `required_mask` and `out_edges` deterministically built from `predecessor_keys`, verify before publication that the upper 16 bits of `required_mask` are 0, `dst != src`, the incoming-bit OR-union equals `required_mask`, and the bijection `incoming_edges == popcount(required_mask)` holds (unit tests validate this through fault injection into the builder output).
- *(N does not recalculate DAG or TT/CBS schedulability.)*

### 4.2 Non-RT 009 Graph Registration and 011 TT/CBS Binding

1. The SHM publisher uses the `(workload_id_hash, task_id_hash)` pair from each TT/CBS entry as the canonical key for the common `pipeline[]` index and records that pair in `pipeline[i].{workload_id_hash, task_id_hash}`. This hash pair is **for internal `Timpani-N` join validation and consumption by diagnostic tools**; Phase 0 `libttsched` looks up a slot with `prctl(PR_GET_NAME)` and `tasks[i].name` (node-unique `1..15`-byte ASCII). When recording `tasks[i].name`, `write_tasks_and_pipeline_slots()` uses `atomic_name_store()` (16-byte `__ATOMIC_RELAXED` stores followed by the later `even_gen` `__ATOMIC_RELEASE`) to prevent C11 data races.
2. On a brand-new unpublished `O_CREAT | O_EXCL` SHM object, initialize `workload_id_hash`, `task_id_hash`, `execution_model`, `trigger_mode`, `required_mask`, and `out_edges` for every pipeline slot, and set `ready_state=0`, `dispatch_counter=0`, and `releases[i] = {0, 0, 0}`. Reset every logical Source's `src_ordinal[task_shm_idx]` to `0` for this newly published generation so the initial release and the reset Successor `ready_sequence` start from the same domain. `ready_state=0` for a Source means `HAS_TOKEN=0, state=FREE`; token `k` becomes valid when the release authority transitions `ready_state` via 64-bit CAS to `make_source_state(k, TIMPANI_SOURCE_STATE_PUBLISHED)`. `ready_state=0` for a Successor means active `ready_sequence == 0`. Before publication, the publisher validates `hyperperiod_us > 0`, then records a new `instance_id`, `origin_epoch_ns`, and `hyperperiod_us` in `data_header` as diagnostic/Phase 1 metadata; these values are not used to calculate `job_token` or validate the RT fast path.
3. Immediately before publication, **self-validate the N-internal builder invariants** while constructing and checking the destination-indexed incoming-bit map and slot metadata (`n_tasks`, `dst == src` self-reference, `trigger_mode`, `execution_model`, and contamination of the upper 16 bits of `required_mask`).
   - Traverse the common DAG metadata's predecessor keys and assign a distinct bit position from `0..15` to every immediate predecessor of each Successor. Build `required_mask` from these assignments and create one corresponding `out_edge` for every predecessor.
   - Initialize the fixed arrays `incoming_masks[TIMPANI_MAX_TASKS]` and `incoming_edges[TIMPANI_MAX_TASKS]` to 0. During the complete slot traversal, validate `trigger_mode == TIMPANI_TRIG_ALL`, `execution_model ∈ {TIMPANI_EXEC_TT, TIMPANI_EXEC_CBS}`, and `(required_mask & ~TIMPANI_READY_MASK) == 0U`. During the complete outgoing-edge traversal, validate `dst_slot_idx < n_tasks`, `dst_slot_idx != src` (no self-reference), `bit_idx < 16`, membership in the destination `required_mask`, and absence of a duplicate edge between a Source and destination. Reject the execution candidate as a duplicate incoming-bit assignment if `incoming_masks[dst]` already contains the bit; otherwise set the bit and increment `incoming_edges[dst]`.
   - After traversing every active Source, require `incoming_masks[i] == required_mask[i]` and `incoming_edges[i] == popcount(required_mask[i])` for every active Pipeline slot. Thus, every required bit in `ALL` has exactly one incoming edge and no required bit lacks an edge. Reject bit aliases, an extra required bit, an edge bit outside the required mask, or contamination of the upper 16 bits before publication. A Task with `required_mask == 0` SHALL have `incoming_edges == 0`.

   ```c
   uint32_t incoming_masks[TIMPANI_MAX_TASKS] = {};
   uint16_t incoming_edges[TIMPANI_MAX_TASKS] = {};

   if (n_tasks == 0U || n_tasks > TIMPANI_MAX_TASKS)
       return EINVAL;
   for (uint16_t i = 0; i < n_tasks; i++) {
       if (pipeline[i].trigger_mode != TIMPANI_TRIG_ALL)
           return EINVAL;
       if (pipeline[i].execution_model != TIMPANI_EXEC_TT &&
           pipeline[i].execution_model != TIMPANI_EXEC_CBS)
           return EINVAL;
       if ((pipeline[i].required_mask & ~TIMPANI_READY_MASK) != 0U)
           return EINVAL;
   }
   for (uint16_t src = 0; src < n_tasks; src++) {
       uint16_t n_edges = pipeline[src].num_out_edges;
       if (n_edges > TIMPANI_MAX_OUT_EDGES)
           return EINVAL;
       for (uint16_t edge = 0; edge < n_edges; edge++) {
           uint16_t dst = pipeline[src].out_edges[edge].dst_slot_idx;
           uint16_t bit_idx = pipeline[src].out_edges[edge].bit_idx;

           if (dst >= n_tasks || dst == src || bit_idx >= 16)
               return EINVAL;
           for (uint16_t prior = 0; prior < edge; prior++) {
               if (pipeline[src].out_edges[prior].dst_slot_idx == dst)
                   return EINVAL;
           }
           uint32_t bit = 1U << bit_idx;
           if ((pipeline[dst].required_mask & bit) == 0U ||
               (incoming_masks[dst] & bit) != 0U)
               return EINVAL;
           incoming_masks[dst] |= bit;
           incoming_edges[dst]++;
       }
   }

   for (uint16_t dst = 0; dst < n_tasks; dst++) {
       uint32_t required = pipeline[dst].required_mask;
       if ((required & ~TIMPANI_READY_MASK) != 0U ||
           incoming_masks[dst] != required ||
           incoming_edges[dst] != __builtin_popcount(required))
           return EINVAL;
   }
   ```

   This full-table check is a precondition for N publication. A Source-local plan in RT `signal_ready()` cannot prove global bijection by itself, so it relies on validated immutable metadata for the lifetime of the publication generation.
4. Register TT Tasks with `phase0::NPrepared` / `TimerMaster` (`enable_phase0()` / `apply_phase0_table()`, preserving the existing `TimerMaster::set_schedule_table()` signature untouched per `CON-DD-06`) and CBS Tasks with the existing `CbsConfig`/`CbsState`. `build_context()` populates immutable `PipelineRole` (`kNone` / `kSource` / `kSuccessor`) on each `phase0::RtSlot`, while `prepare_table()` rejects runtime table updates in Phase 0 whenever either the active or candidate table contains a Pipeline (`active_has_pipeline || !candidate.pipeline_tasks.empty()`, including removing an active Pipeline or replacing it with an ordinary TT table; Phase 1 `REQ-DD-016`) and publishes non-Pipeline `011` TT updates (when neither table contains a Pipeline) without regression.
5. **Independent object publication order and generation binding**:
   For the first Phase 0 activation, the non-RT Timpani-N path uses one fixed order.

   1. Prevalidate O→N table/DAG metadata, 011 TT/CBS entries, and 009 Pipeline slots.
   2. Create an inactive 009 candidate with `O_CREAT|O_EXCL` and populate its header
      and slots.
   3. Publish the 011 schedule through the unchanged DDR-011 path into a stable even
      generation. Do not change its ABI or `tasks[]`/`releases[]`.
   4. Record the active 011 generation as the 009 `schedule_generation`, transition
      the 009 publication generation to a valid even value, and validate 009 magic.
   5. Enable the Pipeline role inside Timpani-N only after 011/009 pair validation.

   A failure in steps 2–5 may invalidate/unlink the 009 candidate and report failure
   without changing ordinary 011 TT behavior. A Pipeline Task cannot execute until
   pair validation succeeds. Because Phase 0 rejects live table replacement, the
   011 runtime handover and a 009 live object handover are not combined.

6. **009 publication guard and initialization**:
   The only publication guard is `data_header.publication_guard` in the 009 object.
   It serializes writer commits and 009 publication with the normal 5 ms/H-quarter
   drain and 50 ms shutdown limit. A new object records `magic=0` and an odd
   publication generation, fills the header/slots, then publishes the valid even
   generation and magic with RELEASE stores. `schedule_generation` must equal the
   stable 011 generation.

   The 009 owner never writes 011 `tasks[]`, `releases[]`, Task counters,
   `magic/generation/version`. Existing Timer Master publishes 011 wake/release
   deadline using the existing 011 seqlock protocol. The 009 L1 adapter increments
   only 009 `pipeline[idx].dispatch_counter` at an allowed slot after pair validation.

7. **009 object retirement/restart**:
   Disable the 009 Pipeline role first, set 009 `WRITER_PENDING`, and wait for active
   commits for a bounded interval. On timeout, use Safe Abandonment: record 009
   `magic=0`, a retired/odd publication generation, kick every 009 dispatch counter,
   and unlink only `/timpani_data`. Do not read or increment 011 `tasks[i].counter`
   in this procedure. Recreate with a new 009 inode and `instance_id` using
   `O_CREAT|O_EXCL`.

8. **Old-object waiters and non-RT remap**:
   Old mappings detect 009 magic/instance/publication-generation mismatch and the
   011 schedule-generation mismatch at the first loop step after FUTEX_WAIT and
   return `ESTALE`. If 011 changed generation while 009 still has the old binding,
   every 009 API performs zero execution. A non-RT `ttsched_init()` or 009-specific
   reattach replaces only the 009 mapping and preserves a valid 011 mapping.

Phase 0 recognizes one active bound 011/009 snapshot and its generation pair. Crash
recovery, partial-fan-out process failure, owner-pending reclamation, and rolling
multi-instance update remain separate Phase 1/2 state machines.

### 4.3 RT TT/CBS Execution Adapters

Timer Master and the application adapter use two object pointers by role.

- `tt_shm`: 011 `/timpani_ttsched`; existing Task slot, release/deadline, TT generation.
- `data_shm`: 009 `/timpani_data`; Pipeline ready/token/dispatch state, 009
  publication generation, and the 011 schedule binding.

#### 4.3.1 Pair Validation and Guarding

RT admission starts with
`read_stable_tt_data_pair(tt_shm, data_shm, expected)`. 011 must expose valid `TIMP`
magic, version 2, and a nonzero even generation; 009 must expose valid DATA magic,
ABI/instance, an even publication generation, and
`data_header.schedule_generation == tt generation`. Any mismatch performs no
dispatch, wake, or signal and fails with `ESTALE` or `ENOTSUP`.
`tm_pipeline_commit_enter()` and `pipeline_commit_enter()` use only the 009
`publication_guard`; each validates the pair before entering and calls `pair_alive()`
after entering. Neither writes 011 state.

#### 4.3.2 L1 Source

- `kNone`: preserve the existing `Phase0RtPort::fire()` behavior exactly.
- `kSource`: after acquiring the pair guard, perform only the 009
  `pipeline[slot].ready_state` `FREE -> PUBLISHED(k)` CAS. After success, increment
  the Source ordinal and run the existing 011
  `update_current_slot()` → `ttsched_shm_publish_release(tt_shm, idx, deadline)` →
  `FUTEX_WAKE(&tt_shm->tasks[idx].counter)`. The 009 object stores no 011 release
  record copy.
- On 009 CAS/validation failure, perform no 011 TT wake. If guard entry failed, do
  not call `pipeline_commit_exit()`.

#### 4.3.3 L1 Successor

1. Timer Master acquires the pair guard at the 011 scheduled slot time.
2. Check 009 `ready_sequence > dispatch_counter` pending.
3. If not pending, release the guard without either wake.
4. If pending, first commit the existing 011 `update_current_slot()` and
   `ttsched_shm_publish_release(tt_shm, idx, deadline)`.
5. Then RELEASE-store 009 `pipeline[idx].dispatch_counter = next_dispatch` and wake
   only the 009 futex. If 011 publication fails or the pair is lost, do not increment
   the 009 dispatch counter.
6. `ttsched_wait_data()` reads the 011 `releases[idx].counter == token + 1` and
   deadline only after 011/009 pair validation. 009 keeps no separate deadline copy.

#### 4.3.4 L2 Source/Successor

Immediately before its existing transport wake, an L2 Source publisher calls
`ttsched_release_source(task_name, k)` against `/timpani_data` to stamp only 009
ready state. This is neither a write to 011 nor 008 `timpani_evt_post()`. The L2
Source then calls `ttsched_current_job_token()` →
`ttsched_signal_ready(token)`. An L2 Successor wakes its own 009
`dispatch_counter` futex after the ready `ALL` commit; BPF keeps enforcing the
existing CBS CPU/budget/Gap gates.

#### 4.3.5 Publication Transition and Failure

- Pair enable/disable is controlled by Timpani-N's internal Pipeline-role state.
- A non-Pipeline 011 runtime table update keeps the existing 011 handover protocol.
- Phase 0 rejects a runtime update if either table contains an active/candidate
  Pipeline.
- On daemon stop/retire, drain 009 commits, invalidate/kick/unlink 009 per §4.2,
  while 011 retirement remains owned by the 011 path.
- If 011 generation changes before 009 `schedule_generation` catches up, every 009
  wait/signal/release returns `ESTALE`. Conversely, a skewed 009 object does not
  affect ordinary non-Pipeline TT, but the Pipeline role remains disabled.

### 4.4 Per-Layer Enforcement in `scx_timpani` (PR `#66` and pending 008 PR `#87` baseline)

- A TT Successor does not become Runnable before the `dispatch_counter` futex wake. After `Phase0RtPort::fire()` verifies `pending ready` and performs `update_current_slot()` and `FUTEX_WAKE`, the kernel dispatches it through the existing `ops.enqueue()` in `timpani.bpf.c` (using PR `#66` 2-bank lookup `acquire_current_bank()`/`release_bank_ref()`, `SCX_DSQ_LOCAL_ON | acpu`, and `scx_bpf_kick_cpu(acpu, SCX_KICK_PREEMPT)`).
- A CBS Successor becomes Runnable from the `ALL` commit wake and is enqueued on the existing `SCHED_TYPE_CBS` path. `ALL` only adds a release condition; it does not change BPF's budget/Gap/TT-active decisions. In Phase 0, mixing `008` Event queue (`ttsched_evt_wait()`) and `009` `ttsched_wait_data()` on the same L2 Task is prohibited (mutually exclusive; 1:1 `(event_seq, job_token)` integration is Phase 1).
- **Current CBS/fault baseline including pending 008 follow-on work (before PR #75/#87 disposition):**
  1. **TT and 009 Data-Ready faults:** TT retains the existing `FAULT_DMISS` path.
     The 008 PR #87 `DeadlineMonitor` watches only `/timpani_evt` Event Jobs; it does
     not watch a 009 `Data-Ready` chain, `DATA_TIMEOUT`, or TT jobs. Therefore 009
     Phase 0 creates no separate deadline/timeout fault and observes only existing
     TT/CBS execution faults. A common TT/EVT/DAG monitor and chain-deadline anchor
     are #59 Phase 1/2 decisions.
  2. **CBS faults and entry validation:** BPF retains per-throttle
     `BUDGET_EXCEED`; 009 readiness does not create L2 DMISS. Reject
     `budget_us == 0 || period_us == 0` at apply, and induce throttling by runtime
     budget exhaustion in tests.
  3. **Replenisher/queue baseline:** PR #87 combines PR #75 replenisher/L2-queue work
     with the Event runtime, but #84 lone-CBS budget enforcement and the intermittent
     #53 TT stall remain 008 disposition items. 009 target evidence must say TT/CBS
     isolation depends on that 008 baseline; it is not claimed as an independent
     009 verification result.
  4. **Carryover:** Keep observing `CBS_ACT_TOL_US = 50 µs` and
     `JOB_FLAG_CARRYOVER`; these are existing CBS release behavior, not 009 token or
     timing semantics.
  5. **2-bank alignment:** All L2 BPF callbacks follow the PR #66 two-bank lookup;
     never copy 009 SHM state into BPF maps/DSQs.

---

## 5. L-DD-P0-04 — `Timpani-O` Execution Candidate Validation and Deterministic Topological Placement (`schedinfo_service.{h,cpp}`, `global_scheduler.{h,cpp}`)

1. **Protect the committed model and resolve the Task class (`schedinfo_service.{h,cpp}`, `phase0_runtime.cpp`)**:
   - In `ConvertToClassifiedTasks()`, use the explicit value when `grpc_task.has_temporal_class()` is true; otherwise inherit `request->temporal_class()` to determine `ct.mechanism`. Verify that the resolved class is not changed by `predecessors` or the Source/Successor role.
   - In `DDR-011 Phase 0` runtime update mode (`phase0_runtime.cpp`, L1-TT-only path), explicitly reject runtime updates in Phase 0 whenever either the active or candidate table contains a Pipeline or L2 override (`active_has_pipeline || !candidate.pipeline_tasks.empty()`, including removing an active Pipeline or replacing it with an ordinary TT-only table) so ordinary `011` L1 TT updates (when neither table contains a Pipeline) have zero regression (Pipeline runtime updates are Phase 1 `REQ-DD-016`).
   - In `AddSchedInfo()`, before updating `workload_tasks_[wid]`, back up an existing entry (`auto prev_it = workload_tasks_.find(wid);`). If `RegenerateAllSchedules()` fails, restore the backup when one exists (`workload_tasks_[wid] = std::move(prev_entry);`); otherwise roll back with `erase(wid)`, preserving the existing committed model intact.
2. **Normalize Task references and validate/sort the DAG deterministically (`ValidateAndSortDag`)**:
   - Standardize the internal identity as `TaskNameKey = std::pair<std::string, std::string>` `(workload_id, task_id)`. Interpret `TaskReference.task_id` as an exact 1:1 match with `TaskInfo.name` (field 1). Use only `std::map` and lexicographically ordered `std::set` (prohibit `std::unordered_map`).
   - If `TaskReference.workload_id` is an empty string, fill it with the current `SchedInfo.workload_id`. In Phase 0, reject the reference with `InfeasibleReason::InvalidDag` if the normalized result differs from the current workload.
   - For compatibility with the existing SHM lookup, the Task name (`task_id`) MUST be node-unique and `1..15` bytes of ASCII (`REQ-DD-001`, `ASM-DD-01`). Reject duplicate normalized Task keys, duplicate `task_id` values or length violations within the node, self-references, nonexistent references, **duplicate predecessor declarations within the same Task's `predecessors` array (for example, `[CAM, CAM]` — implicit deduplication is prohibited)**, and collisions of the `(fnv1a(workload_id), fnv1a(task_id))` hash pair with `InfeasibleReason::InvalidDag`.
   - Enforce a maximum of `16` immediate predecessors and `8` outgoing edges per vertex. If `out_topo_rank.size() != task_index.size()` after Kahn's Algorithm terminates using a lexicographically ordered ready queue, reject the cyclic dependency.
3. **Class-independent table construction and correction of L1→L1/CBS-only placement (`build_table`, `place_tt_slots`)**:
   - `PipelineTaskConfig` has no execution-layer field; it contains only `PipelineTaskKey(workload_id_hash, task_id_hash)` and the predecessor-key list. Deterministically sort the normalized predecessor keys of every Successor and assign distinct bit positions in ascending order. With `n` predecessors, the generated `required_mask` is exactly `(1U << n) - 1U`; with `n == 0`, it is `0`. Create TT/CBS entries separately according to the resolved class and do not publish the existing `ExecutionModel.DATA_FLOW = 2`.
   - **Guarantee CBS-only `hyperperiod_us > 0`:** When `all_periods.empty()` and `!cbs_tasks.empty()`, calculate `calculate_hyperperiod()` from the positive `period_us` values in `cbs_tasks` and use it as `global_hp` (reject with `InfeasibleReason::InvalidDag` if every CBS `period_us == 0`). Existing behavior remains unchanged if there is at least 1 TT Task.
   - **Guarantee L1 → L1 slot-offset ordering (`place_tt_slots()`):** Apply the sort key `(topo_rank, deadline_us, workload_id, task_id)` (this produces 0 regressions for non-DAG Tasks because they all have `topo_rank == 0`, preserving the existing DM ordering plus a deterministic tie-break). Because `place_tt_slots()` places all `repeats = hyperperiod_us / period_us` occurrences of a predecessor before its Successor, record each placed L1 predecessor occurrence end time by matching activation ordinal `k` (`placed_end[pred][k]`, `k = 0..repeats-1`). For each occurrence `k` of an L1 Task, search `find_free_slot(min_start(k), task.wcet_us, frame_end(k))` from `min_start(k) = std::max(frame_start(k), max_placed_l1_pred_end(k))` (where `max_placed_l1_pred_end(k) = max_{pred in L1_preds} placed_end[pred][k]`). After placement, verify `offset(succ, k) >= offset(pred, k) + duration(pred, k)` for every `L1(pred) → L1(succ)` edge and every matching occurrence `k`, and reject a violation in advance with `InfeasibleReason::TtSlotConflict`.
   - Build a `TtSlot` from the input timing for an L1 Task and a `CbsConfig` from the input timing for an L2 Task. Source/Successor does not determine this branch. Emit one outgoing edge for every assigned predecessor/destination pair and perform the same exact incoming-mask equality check as in §4.2 before returning the execution candidate.
4. **Phase 0 placement and deferral**:
   - Support mixtures of Tasks with explicit/inherited classes in the same workload, using the existing TT placement (including the L1→L1 ordering correction above) and CBS admission/worst-fit, respectively.
   - Phase 1 extends support to cross-workload `TaskReference` (including collision-resolution rules for `task_id` values across different workloads, `OI-DD-06`), TT Window/CBS Gap and budget-delay aggregation in mixed DAGs, `E2E` validation, and Pipeline updates. Do not include an `E2E` field in the Phase 0 OI-DD-01 protobuf.

---

## 6. Protobuf Interface Specification (`OI-DD-01`, Approved 2026-12-02)

> **Approval Status (2026-12-02):** Project Leader approved `OI-DD-01`
> (`min_inter_arrival_us = 11`, `optional TemporalClass temporal_class = 12`
> explicit `0 = L1` / absent = inherit, `predecessors = 13`, and
> `HierarchicalScheduleTable.pipeline_tasks = 6`, requiring **`protoc >= 3.15`**)
> for Phase 0 design under `CON-DD-05` (reflected in `DDR-001`/`004`/`007` and
> `LLD-008` supplements). Actual `.proto` schema edits are applied in the
> implementation PR.

```protobuf
// timpani-o/proto/schedinfo.proto (package schedinfo.v1)
message TaskReference {
  // Phase 0: empty means the enclosing SchedInfo.workload_id.
  string workload_id = 1;
  // Matches TaskInfo.name (field 1) 1:1.
  string task_id = 2;
}

message TaskInfo {
  // ... existing fields 1..10 (field 1: string name) ...
  // Field 11 is owned by the 008 Event-Driven extension.
  uint32 min_inter_arrival_us = 11;
  // 008 reserved field 12 for this per-Task override.
  // Explicit value 0 selects L1; only absence inherits.
  optional TemporalClass temporal_class = 12;
  repeated TaskReference predecessors = 13;
}

// timpani-o/proto/node_control.proto (package timpani.node.v1)
enum PipelineTriggerMode {
  PIPELINE_TRIGGER_ALL = 0;
}

message PipelineTaskKey {
  uint64 workload_id_hash = 1;
  uint64 task_id_hash = 2;
}

message PipelineTaskConfig {
  PipelineTaskKey task_key = 1;
  repeated PipelineTaskKey predecessor_keys = 2;
  PipelineTriggerMode trigger_mode = 3;
}

message HierarchicalScheduleTable {
  // ... existing fields 1..5 ...
  repeated PipelineTaskConfig pipeline_tasks = 6;
}
```

The `TaskInfo` allocation is proposed as `11`/`12`/`13`. Field `11` remains the
008-owned `min_inter_arrival_us`, field `12` uses the 008 reservation for the
per-Task `temporal_class`, and field `13` holds `predecessors`. Keep
`HierarchicalScheduleTable.pipeline_tasks = 6`. This resolves the wire-number
collision but does not by itself approve moving the Task-level class override
into Phase 0 or applying the schema change.

Interpret `TaskReference.task_id` as an exact 1:1 match with
`TaskInfo.name` (field 1). Retain `SchedInfo.temporal_class` as the existing
workload default. Because O must detect the presence of
`TaskInfo.temporal_class`, use `proto3 optional` (`protoc >= 3.15`) rather
than a plain enum. The proposed presence rule supersedes the 008 P2 placeholder
`0 = inherit`: explicit `TEMPORAL_PERIODIC = 0` selects L1, while only an absent
field inherits. Adopting that semantic change is part of the required
`CON-DD-05` approval.

`PIPELINE_TRIGGER_ALL` is the sole valid trigger-enum value in Phase 0.
Retain `ExecutionModel.DATA_FLOW = 2`, already defined in
`node_control.proto`, in the enum to preserve wire compatibility, but keep
it unused in Phase 0. O does not publish it, and N rejects receipt with
`EINVAL`.

Do not duplicate dependencies in the TT/CBS entries themselves. Place O→N DAG metadata only in `PipelineTaskConfig`, and require N to connect each key pair to exactly one `TtSlot` or `CbsConfig`. For node-level SHM name lookup, retain the `REQ-DD-001` and `ASM-DD-01` constraint that the `1..15`-byte ASCII `task_id` be node-unique in Phase 0 as well.

---

## 7. L-DD-P0-05 — Test Integration Points

Unit tests SHALL verify that the DAG is processed without inferring an execution layer and that L1/L2 connections execute through the gate for each layer.

| Test | Verification |
|:---|:---|
| Class resolution and rollback | In `SchedInfoServiceImpl`, an explicit Task class takes precedence over the workload default, while an omitted Task class inherits the default (`predecessors` do not affect the class). If `RegenerateAllSchedules()` fails, the existing committed workload entry is restored and preserved. |
| Reference normalization/rejection | Verify the 1:1 mapping `TaskReference.task_id` ↔ `TaskInfo.name`; resolve an empty `workload_id` to the current workload; and reject, before activation, Phase 0 cross-workload references, duplicate keys, duplicate node-local `task_id` values or `1..15`B ASCII violations, duplicate `predecessors` within the same Task (`[CAM, CAM]`), hash-pair collisions, and nonexistent references. |
| O DAG/placement | Normalized keys, topological order, and TT/CBS placement are input-order independent, and the execution class equals the explicit/inherited value. `L1 → L1` uses `(topo_rank, deadline_us, workload_id, task_id)` + per-occurrence `min_start(k) = max(frame_start(k), max_placed_l1_pred_end(k))` to guarantee `offset(succ, k) >= offset(pred, k) + duration(pred, k)` across every matching activation ordinal `k` (e.g., a feasible `10 ms` `A → B` chain in `H = 100 ms` with `k = 0..9` is placed without false conflict, and non-DAG cases have `0` regressions), while a CBS-only chain creates `hyperperiod_us > 0` from the LCM of the CBS periods. |
| N wire registration | Register TT/CBS entries once in 011 and Pipeline metadata once in 009. Obtain the 011 `tasks[]` name-lookup index and bind it to 009 `pipeline[]`, recording 011 generation as 009 `schedule_generation`. Reject TT+CBS mixing, DATA_FLOW=2, and pair mismatch. Reject Pipeline-bearing runtime updates in Phase 0 and retain 011-only no-regression. |
| N-internal builder bijection (fault injection) | Immediately before publication, accept a normal N-internal builder output for a Successor with two predecessors represented by bits `0` and `1` and `required_mask=0b11`. In separate fault-injection unit tests, inject an out-of-range `n_tasks`, `dst == src`, two incoming edges both on bit `0`, mask `0b111` without a third edge, an edge bit outside the mask, and upper-16-bit contamination (`0x10003`); verify rejection and immutability of the committed execution candidate/active SHM. |
| SHM ABI and initialization | Preserve the 011 1296 B exact layout/version-2 contract and 784 B fallback for ordinary clients. Map 009 `/timpani_data` independently at exact own `abi_size` and manage independent 009 TLS/error/map-size/unmap. A missing/skewed 009 has no impact on ordinary 011 TT and returns `ENOTSUP/ESTALE/EINVAL`; invalid 011 yields zero TT/009 dispatch. Verify zero object-crossed double-unmap, fd leak, TLS reset, or ACL leak. |
| Exact Task-name identity | Given distinct slots named `task` and `task2`, `find_task_slot("task")` selects only `task`, and `find_task_slot("task3")` returns `-1` rather than binding the `task`/`task2` prefix. If a previously bound slot is replaced by another valid name, the `atomic_name_equals()` recheck returns `EINVAL`. A slot with no NUL in 16 bytes, an empty name, or nonzero bytes after the terminating NUL is malformed and cannot match a valid expected name. |
| VFS-free pair replacement/shutdown detection | Verify zero `shm_open/fstat/close` calls on the 009 RT path. An 011 generation vs `/timpani_data.schedule_generation` mismatch makes release/signal/wait/TT Source perform zero work and return `ESTALE`. 009 retirement kicks/unlinks only 009 dispatch counters; 011 `tasks[].counter` remains unchanged. Test the 009-only intermediate replacement, old wake, changed-011/waiting-009 state, 009 reattach, and ordinary 011 no-regression. |
| Permissions and read-only seqlock | A Source or intermediate Producer with outgoing edges uses `/timpani_data` `O_RDWR`: `ttsched_current_job_token()` succeeds once for Source and `ttsched_signal_ready()` commits downstream bits for Producer roles. A terminal Sink without outgoing edges may use `O_RDONLY` only for `wait_data()` and receives `EACCES` on writer APIs. Ordinary TT uses `ttsched_wait_next_period()`. Verify an intermediate Successor can wait on its reader capability and then signal on its writer mapping/capability, while 008/011 permissions remain absent. A Sink `O_RDWR` `signal_ready()` is a validated no-op only after identity/token checks. |
| Common `job_token` acquisition | Stamp/claim the 009 L1/L2 Source token stream, independent of 008 Event `(gen,seq)`, only after 011/009 pair validation. Publish the 011 L1 release through `ttsched_shm_publish_release(tt_shm, ...)`; mutate only `/timpani_data` `ready_state` for the 009 Source claim. Verify errno and zero mutation for duplicate/regression/in-flight/late-attach/wrap. |
| Fan-out preflight | On a Source with multiple edges, contaminate `n_tasks` and corrupt a later edge (`dst_idx`, `bit_idx`, upper bits/membership of `required_mask`, `trigger_mode`, `execution_model`, duplicate destination, `num_out_edges` overflow, or L1 Successor `pending >= 1` → `EOVERFLOW`), then call `signal_ready`. Require `-1` with exact `errno` (`EINVAL`/`EOVERFLOW`/`ESTALE`/`EALREADY`) and 0 changes across the complete fan-out before the first CAS. For a valid fan-out, the first CBS wake occurs only after all CAS operations finish. On a Source crash failpoint after the first CAS, Phase 0 records the chain run as failed/partial-state observation (cooperative-only; recovery is Phase 2). |
| Payload visibility/retention | *(PoC application precondition diagnostic `BM-DD-P0-04`, separated from system `AC-DD-P0-01`)* Verify with a minimum 2-slot PoC that Producer publish-before-signal and Consumer read-after-`wait_data(token)` match without overwrite; payload location, acknowledgement, and byte integrity are application contracts not owned by TIMPANI. |
| Concurrency and drain/Lost Wakeup | Verify lock-free 64-bit 009 ready CAS, 009 `WRITER_PENDING` normal drain, zero Lost Wakeup, 011/009 pair validation, and ordered publication. A 009 guard-failure rollback wakes only the drain waiter and never mutates 011 state. 009 does not own 011 Task-counter retirement. Apply min(5 ms,H/4) drain and 50 ms shutdown Safe Abandonment. |
| Cycle identity and FIFO consumption | With active token `k`, valid partial completion A records bit A without advancing ready sequence, dispatch, or wake. Separately verify: completed Source A repeat `signal_ready(k)` (after `CLAIMED(k) -> FREE(k)`) returns `ESTALE`; duplicate `release_source(k)` and active duplicate predecessor bit (while caller holds valid `CLAIMED` or consumed-token Successor state) return `EALREADY`; in `A → B → C`, intermediate Successor B calling `signal_ready(0)` before any successful `wait_data()` returns `EAGAIN`, and calling `signal_ready(1)` after only forwarding `0` (without consuming job `1`) returns `ESTALE` with `0` mutation to C (including `UINT32_MAX -> 0` wrap); `A(k+1)`/`B(k+1)` return `ESTALE`; rejected calls leave fan-out unchanged. Attachment to an unpublished `/timpani_data` object (`g_data_capable = 1`, `g_attached_before_publish = 1`, valid 011 stable binding) succeeds at the first pair publication and consumes token `0` via FIFO; pre-activation attachment (`!slot_has_activated(st) && cur == 0 && st == 0`) immediately binds `(gen, inst, idx, cursor = 0, synced = 1)` and still consumes token `0` even when a dispatch (`0 -> 1`) occurs before first `wait_data()` or an L1 Source release (`PUBLISHED(0)`, `tasks[].counter: 0 -> 1`) occurs before first `ttsched_wait_next_period()`; active-generation late attach—including after `UINT32_MAX -> 0` wrap where `dispatch_counter == 0`, `ready_sequence == 0`, `ready_mask == 0`, and sticky bit 18 `TIMPANI_SLOT_ACTIVATED == 1`—returns `ENOTSUP` across all Pipeline APIs before acquiring `publication_guard` (`0` guard entry, `0` replay, unchanged state). For external adapters in `release_source()`, verify `pipeline_precheck_release_target()` + `g_adapter_authorized_mask` isolation: after releasing unused Source A, targeting already-active Source B returns `ENOTSUP` with **`0` `publication_guard` writes/entry** and `0` mutation (with in-guard revalidation catching concurrent TOCTOU), a failed first call (`job_token = 1` → `ESTALE`) does not mark the slot bit, and `ttsched_init()` resets `g_late_attach`, `g_adapter_authorized_mask`, `g_last_task_counter`, `g_task_counter_synced`, and `g_job.deadline_ns`. In `wait_data()`, verify boundary cases `(cur=1, cursor=0) -> 0`, `(cur=2, cursor=0) -> EOVERFLOW`, `(cur=0, cursor=0xFFFFFFFF) -> 0xFFFFFFFF`, and `(cur=1, cursor=0xFFFFFFFF) -> EOVERFLOW` (including an L1 Successor entering with pending `g_job.deadline_ns != 0`: completion is reported and cleared to `0` at entry, then on `EOVERFLOW` cursor/output/SHM and post-report `g_job` (`0`) remain unchanged). |
| Wake contract | Treat only a 009 stable-pair dispatch-counter advance as an execution wake (paired with an 011 TT release for L1, with 009 ALL commit for L2). 009 retirement performs only 009 counter kick → futex wake → unlink; an old waiter validates generation/instance and returns `ESTALE`. 009 never changes 011 `tasks[].counter`. Verify zero stale execution/permanent reset-before-wait sleep and 011-only TT no-regression. |
| L1 gate | `Phase0RtPort::fire()` validates the 011 scheduled slot and 011/009 pair guard. When pending, commit the existing 011 `ttsched_shm_publish_release(tt_shm, ...)`, then increment/wake only the 009 dispatch counter. On pending/guard/pair failure, omit the 011 release, 009 wake, and `SLOT_NONE` overwrite. L1 `wait_data()` reads 011 `releases[idx]` deadline only after pair validation; 009 stores no deadline copy. |
| L2 gate | Immediately after the packed `ALL` CAS, increment `dispatch_counter` by 1 and perform 1 futex wake; actual CPU execution may be delayed by CBS budget/Gap. Same-Task mixing of `008` `ttsched_evt_wait()` and `009` `ttsched_wait_data()` is prohibited in Phase 0. |
| CBS BPF boundary | Under TT active or runtime budget exhaustion, the CBS Task is not dispatched immediately and retains its release until promotion. Record 008 PR #87/#84/#53 baseline, positive budget/period validation, `SCX_OPS_ENQ_LAST`/replenisher, carryover, and TT/CBS isolation risk. The 009 SHM does not introduce a BPF L2 DMISS monitor. |
| Combinations | Mix Source/Successor roles and pass TT→TT, TT→CBS, CBS→TT, and CBS→CBS at least once each. |

The boundary matrix in SRS-009 §5.1 traces backward to the test rows above as follows.

| BM | LLD Test Integration Point | Minimum Observed Fields |
|:---|:---|:---|
| **BM-DD-P0-01** | `Common job_token acquisition`, `Wake contract` | source release state, token, downstream ready sequence, `clock_gettime` call count |
| **BM-DD-P0-02** | `Cycle identity and FIFO consumption`, `SHM ABI and initialization` | `dispatch_counter`, `g_attached_before_publish`, init cursor, first returned token, replay count |
| **BM-DD-P0-03** | `Fan-out preflight`, `Concurrency and drain/Lost Wakeup` | failpoint, destination-specific mask/sequence, wake count, partial-state/disposition |
| **BM-DD-P0-04** | `payload visibility/retention` | payload token/generation/pattern, producer reuse event, consumer completion |
| **BM-DD-P0-05** | `Permissions and read-only seqlock` | UID/GID/ACL, allowlist membership, API `errno` |
| **BM-DD-P0-06** | `VFS-free replacement/shutdown detection`, `Concurrency and drain/Lost Wakeup`, `Wake contract` | normal drain `WRITER_PENDING` wake completion, `g→g+2` `ESTALE`, pause/resume point, old/new instance, late CAS/wake, old API result |
| **BM-DD-P0-07** | `Fan-out preflight`, `Concurrency and drain/Lost Wakeup` | fan-out=8, concurrent writers, latency distribution, wake order/count, timeout/`EAGAIN` |

Record hardware verification as not performed when target execution is not performed.
