<!--
SPDX-FileCopyrightText: Copyright 2026 LG Electronics Inc.
SPDX-License-Identifier: MIT
-->

# DDR-009: Data-Driven Workload — Phase 0 Design Decision Record

**Date:** 2026-10-27
**Last Updated:** 2026-12-09 (009 independent-SHM rebaseline)
**Status:** Phase 0 Design Approved (2026-12-02) — Project Leader approved
`OI-DD-01`/`03`, the 008 field-allocation baseline, and Phase 0 scope; implementation and
target verification are not yet complete. The independent 009 SHM decision supersedes the prior 011 extension design and requires separate Project Leader approval before implementation.
**Parent Baseline:** [REQ-009](REQ-009-data-driven-workload.md) §1.5, §7.1, §9, [SRS-009](SRS-009-data-driven-workload.md)
**Related Designs:** [HLD-009](HLD-009-data-driven-workload.md), [LLD-009](LLD-009-data-driven-workload.md), [DDR-011](DDR-011-runtime-table-update.md)

---

## 1. Decision Scope and Assumptions

This DDR targets the basic Phase 0 Data-Driven chain on a single node with a fixed `Epoch`/`Hyperperiod`. A Task's execution layer is retained as L1 TT or L2 CBS according to its input `TemporalClass`; it is not determined by its Source/Successor role in the DAG.

| Assumption | Relationship to This DDR |
|:---|:---|
| DAG role and execution layer are independent | `Source`/`Successor` are represented only as common DAG metadata. The TT/CBS scheduling representation is retained as is. |
| O exclusively generates; N does not recalculate | O performs both DAG validation and TT/CBS placement, while N only enforces the received representation and the common ready state. |
| RT path discipline | SHM atomic operations and per-layer adapters operate without allocation, blocking, or gRPC. |
| 011 stable SHM publication | The common Pipeline state is updated only in a stable generation, and a control wake is distinguished from Data-Ready. |

---

## 2. D-DD-P0-01 (Decision 9A) — Independent `/timpani_data` + `futex` and `scx_timpani` Reuse

- **Decision**:
  - Following 008's separate-object ownership principle, store `Data-Ready` graph
    state in a Timpani-N-owned 009 POSIX SHM object (working name `/timpani_data`).
    Do not change the 011 `struct timpani_ttsched_shm` 1296 B layout, offsets, magic,
    `version = 2U`, `tasks[]`/`releases[]`, or publication protocol.
  - The 009 object has an independent `magic`, `abi_version`, `abi_size`,
    `instance_id`, `publication_generation`, `schedule_generation`, capacity/count,
    and `pipeline[]`. A Source CAS-transitions `ready_state` through
    `{FREE, PUBLISHED, CLAIMED}`; a Successor updates predecessor mask + ready sequence
    in one CAS. Only the 009 `dispatch_counter` is a futex word.
  - A 009 Task is bound to its hash key and the active 011 schedule generation. If
    the 011/009 pair does not match, every 009 wait/signal/release fails closed with
    `ESTALE`.
  - The 011 TT slot still owns L1 permission; the existing CBS CPU/budget/Gap gate
    owns L2 permission. 009 never bypasses either gate and stores no copy of 011
    release/deadline records.
  - Fix publication as **011 stable publish → 009 valid publish → Pipeline role
    enable**. Ordinary non-Pipeline TT keeps the 011 behavior, while a Pipeline Task
    cannot execute before pair validation completes.
- **Rationale**:
  1. Feature-specific object ownership, as in 008, keeps ABI, version, ACL, restart,
     and retirement independent and reduces 011 legacy-client regression risk.
  2. Because two POSIX SHM objects cannot be replaced in one atomic transaction,
     generation binding and ordered publication are more explicit and testable than
     an extension ABI.
  3. Data-Ready is a logical condition before the TT/CBS gate, not a new scheduler
     or DSQ.
- **Condition**: Before Phase 0 implementation, separately approve the 009 object
  name/API namespace, header layout, permission, instance/publication/schedule
  generations, pair publication/retirement, mismatch errno, source late attach,
  and exact ABI size. 009 must not change the 011 `/timpani_ttsched` layout or
  public 011 API.
- **Permission boundary**: `/timpani_data` `O_RDWR` grants no write permission on
  008 `/timpani_evt` or 011 `/timpani_ttsched`. Split Source-writer and reader ACLs
  by object. Malicious same-group corruption isolation remains separate.
- **Not selected**: a 009 extension after the 011 prefix, a 3,640 B combined ABI,
  physical ABI unification with 008 SHM, duplicated 011 release/deadline state, or
  DAG calculation in BPF.
- **Traceability**: `REQ-DD-P0-F-006`, `F-007`, `N-001`, `N-002`, `N-004`; `OI-DD-02`.

---

## 3. D-DD-P0-02 (Decision 9B) — Single-CAS Update of the Predecessor Bit and Ready Sequence in `ready_state`

- **Decision**:
  - Assign each direct predecessor of a Successor exactly one distinct bit. The complete incoming-edge OR-union equals that Successor's `required_mask`; the number of incoming edges equals `popcount(required_mask)`; and a zero mask has no incoming edge. O generates this encoding deterministically, and N rejects bit aliasing, a missing required bit, or an extra incoming bit before publication.
  - `signal_ready(job_token)` enforces caller-token ownership before changing any destination: a Source verifies `CLAIMED(job_token)` (`PUBLISHED` → `EAGAIN`, otherwise `ESTALE`), and an intermediate Successor (`required_mask != 0 && num_out_edges > 0`) verifies that `job_token` matches the token consumed by its successful `ttsched_wait_data()` (`!g_has_consumed_token` → `EAGAIN`, `job_token != g_consumed_token || !counter_ahead(src->dispatch_counter, job_token)` → `ESTALE`, rejecting unreleased/future tokens before any fan-out mutation; Sink `num_out_edges == 0` remains a validated no-op `0`). It then changes the destination only when `job_token == ready_sequence` and the corresponding predecessor bit is not set. A duplicate `ttsched_release_source(k)` or an active duplicate predecessor bit while the caller still holds valid `CLAIMED` or consumed-token Successor state returns `EALREADY`; a repeat `signal_ready(k)` from a Source that already transitioned `CLAIMED(k) -> FREE(k)`, or any stale/future token, returns `ESTALE`; neither changes state.
  - Before the first destination CAS, a Source validates and preflights the entire outgoing-edge plan. It checks edge count, index, self/duplicate destination, required-bit membership, trigger mode, execution model, and token/duplicate state of each destination. Preflight failure produces no mutation anywhere in the fan-out. This guarantee is pre-first-CAS validation atomicity, not a transaction that rolls back a process crash between multiple destination CAS operations. Because one Source cannot prove the global union that includes other predecessors, runtime preflight relies on the global bijection check performed at publication. If an identical concurrent call completes the bit/sequence first during CAS retry, it is treated as converged completion rather than a late failure.
  - If the Source process terminates after the first destination CAS, only part of the destination bits can remain. Phase 0 does not recover this as success; it records the chain run as failed or as a test-assumption departure. A commit marker, idempotent retry, and quarantine during a crash are determined by the Phase 2 recovery contract.
  - The `ALL` CAS is a single lock-free 64-bit CAS on `ready_state` that clears the predecessor mask and increments the active token/ready sequence by one. Token and bit checks are repeated after every CAS failure. After all outgoing-edge CAS operations, the CBS `dispatch_counter` update/futex wake is performed, and these operations are serialized against publication-generation transitions by the publication guard.
  - `ttsched_init()` enforces strict Phase 0 attach admission. On a normal startup path where 009 `/timpani_data` is not yet published or the 011/009 pair binding is absent and the slot is not present, it records `g_attached_before_publish = 1` and starts at cursor `0` upon entry into the first valid generation (consistent with the `Timpani-N` `/proc` prerequisite discovery startup order). Attachment to an already stable-published 009 object is permitted only before any activation (`dispatch_counter == 0 && ready_state == 0`, or Source `HAS_TOKEN == 0`); active-generation late attach is rejected with `ENOTSUP` in Phase 0 (chain-level resynchronization is deferred to Phase 1/2). `ttsched_wait_data()` **consumes sequentially in FIFO order (`token = g_last_dispatch_counter++`)** and classifies `cur - token > 1U` as an explicit Phase 0 precondition violation/fail-stop diagnostic. For L1 Successor targets, `signal_ready()` preflight rejects `counter_ahead(ready_sequence, dispatch_counter)` with `EOVERFLOW` (`pending <= 1` enforcement while preserving the terminal `O_RDONLY` consumer contract and an intermediate Producer's `O_RDWR` capability). The CBS adapter increments `dispatch_counter` inside the same guard, and the TT adapter increments it only when `Timer Master` (`Phase0RtPort::fire()`) finds pending ready in an allowed slot. In cooperative execution, the same token is never dispatched twice.
- **Rationale**:
  - A mask alone has no cycle identity. Repeated OR of the predecessor bit can retain cycle `N` while a different predecessor later supplies cycle `N+1`, creating `ALL` from mixed payloads.
  - Exact token matching and duplicate-bit rejection distinguish logical instances without adding an SHM field. Including mask reset and sequence increment in one CAS prevents observation of an intermediate state. `dispatch_counter` is the sole wake word, so a ready-only L1 Task is not awakened before its TT slot.
  - Generation verification followed only by CAS cannot prevent a publication/consumption TOCTOU; the guard serializes the complete commit.
  - If mutation occurs as soon as an edge is validated, an invalid later edge leaves partial notification at an earlier Successor. Complete plan prevalidation and deferred wake prevent partial fan-out **caused by a validation/preflight failure**, while per-edge CAS continues to handle concurrent predecessor updates. This does not imply process-crash atomicity.
  - The Phase 1/2 Window and `SKIP` state machines are not implemented in advance.
- **Not Selected**: A design that validates and mutates one edge at a time, tokenless OR of predecessor bits, bit aliasing among incoming predecessors, a required-mask bit without a corresponding incoming edge, simple decrement of a remaining counter, and intervention to reset state at a `Timer Master` period boundary in Phase 0.
- **Traceability**: `REQ-DD-P0-F-005`, `REQ-DD-P0-N-001`.

---

## 4. D-DD-P0-03 — Execution-Layer-Independent DAG and TT/CBS Execution Adapters

- **Decision**:
  - `SchedInfo.temporal_class` remains the workload default. `TaskInfo.temporal_class` is `optional`: an explicit Task value is used when present, and only an absent value inherits the workload default. Therefore explicit `TEMPORAL_PERIODIC = 0` selects L1. This presence-sensitive rule supersedes the 008 P2 placeholder `0 = inherit`; adopting that semantic change is part of `CON-DD-05` approval. The DAG role does not imply a class. A workload groups lifecycle/default classification, and a Task override is the 009 extension that determines each Task's TT/CBS execution layer.
  - A predecessor is transmitted as `TaskReference(workload_id, task_id)`. An empty `workload_id` means the current workload, and Phase 0 permits only references within the same workload. `predecessors` and `trigger_mode=ALL` do not determine the execution layer.
  - O creates the existing `TtSlot` or `CbsConfig` according to the resolved class. Common DAG metadata is separated from the execution representation and transmitted O→N as the `PipelineTaskKey(workload_id_hash, task_id_hash)` pair. The existing `ExecutionModel.DATA_FLOW = 2` in `node_control.proto` remains in the enum to preserve wire compatibility, but Phase 0 fixes its use to unused (O does not publish it; N rejects it with `EINVAL` on reception).
  - A Source may be either L1 TT or L2 CBS. At `start()`, `Timer Master` for an L1 Source fixes a single `base_cycle_start` shared by all CPU threads and stores ordinal state per logical SHM Task index, not per repeated TT occurrence `slot_idx`. Every firing of a Task with `period < H` therefore advances the same `k = 0, 1, 2, ...` stream before the existing `tasks[i].counter` wake. For an L2 CBS Source, without adding an L2 release daemon/IPC to `Timpani-N`, an event adapter/test generator with `O_RDWR` (`timpani-pub`) permission calls `ttsched_release_source(task_name, k)` (with mandatory validation that `execution_model == TIMPANI_EXEC_CBS`), stamps `k`, and then wakes the Task through the existing event path. Both Sources fix the stamped `k` with `ttsched_current_job_token(&token)` immediately after activation and call the same `ttsched_signal_ready(k)` API on completion.
  - `origin_epoch_ns` and `hyperperiod_us` are schedule/diagnostic metadata validated before publication and are not the source from which `job_token` is derived. The Source token authority is `Timer Master` for L1 and the caller of `ttsched_release_source()` for L2.
  - In a lightweight `tm_pipeline_commit_enter()` commit on `Phase0RtPort::fire()`, the L1 Timer Master transitions the Source `ready_state` via 64-bit CAS (`FREE -> PUBLISHED(k)`), increments `src_ordinal[shm_idx]++`, updates `current_slot`, calls `ttsched_shm_publish_release()` (preserving `releases[]` deadline records and release-storing `tasks[i].counter`), and performs the futex wake on `tasks[i].counter`; it releases with `pipeline_commit_exit()` only after successful acquisition. If the Source slot is still `PUBLISHED`/`CLAIMED`, it skips overwriting and logs a Phase 0 overrun/backlog violation. If acquisition fails, the caller performs no release and no wake. To prevent an L1 Source from missing its first release (`PUBLISHED(0)`, `tasks[i].counter: 0 -> 1`) and permanently stalling when release occurs between `ttsched_init()` and the first `ttsched_wait_next_period()`, `ttsched_wait_next_period()` retains its public signature and ordinary non-Pipeline TT path unchanged, while using a **persistent, release-aware Source wait protocol** (`g_last_task_counter` / `g_task_counter_synced`, initialized and bound on pre-activation admission in `ttsched_init()`, verifying `counter_ahead(cur, g_last_task_counter)`, `gap == 1U`, `PUBLISHED` state, and `releases[idx]` deadline before advancing `g_last_task_counter`, and pairing untimed `FUTEX_WAIT(&tasks[idx].counter, cur, NULL)` with a permanently preserved `tasks[i].counter += 1` control kick on retired objects).
  - The payload is application-owned. `Data-Ready` is not a payload transport or payload byte-integrity guarantee. The Producer calls `signal_ready(k)` only after completely publishing the token-addressed payload, and the ready/CAS and dispatch release-acquire ordering becomes that payload's visibility edge. Payload generation/overwrite checks are PoC application preconditions (`BM-DD-P0-04`), not TIMPANI system guarantees (`AC-DD-P0-01`).
  - A Successor's `ALL` creates only a ready sequence. The actual dispatch gate is opened by the layer-specific adapter.
    - **L1 TT adapter (`Phase0RtPort::fire()`):** At the 011 scheduled slot, acquire the 011/009 pair guard and check 009 `ready_sequence > dispatch_counter`. On success + pending, publish the existing 011 `update_current_slot()` and `ttsched_shm_publish_release(tt_shm, ...)`, then release-store only 009 `pipeline[idx].dispatch_counter` and wake the 009 futex. 009 stores no copy of 011 `releases[]`; on pair mismatch or 011 publication failure the 009 dispatch increment count is zero. If not pending, release the guard without an 011 release update or 009 wake.
    - **L2 CBS adapter:** After all outgoing-edge CAS operations, increment the 009 `ALL` destination counter and wake the 009 futex. CPU execution remains under the existing CBS DSQ/budget/Gap gate. Same-Task 008 Event/009 Data-Ready mixing is prohibited. The 008 PR #87 `DeadlineMonitor` does not monitor 009 chains; `DATA_TIMEOUT` is Phase 2. CBS target claims depend on #53/#84/#82/#86 disposition.
  - N does not recalculate the DAG or schedulability and applies only the received metadata and per-layer gates. No Data-Ready dependency calculation or separate Data-Driven DSQ is added to BPF.
- **Rationale**: Separating ready from execution permission prevents early L1 wake while reusing the existing CBS admission, budget, and Gap path for L2. `Timer Master` owns the TT slot and BPF owns execution of a Runnable CBS Task, so responsibility does not overlap.
- **Not Selected**: Inferring a Task class from the presence of `predecessors`, forcing every Successor into either CBS or TT, waking an L1 Successor early with `tasks[i].counter`, or creating a separate Data-Driven DSQ for an L2 Successor.
- **Phase 0 Test Precondition**: A normal test has the L1 Successor's `ALL` ready satisfied once before its TT slot. If there is no ready at the slot, there are `0` wakes; ready that arrives after the slot remains pending until the next TT slot. A backlog of two or more pending items is not a normal Phase 0 acceptance condition. Cross-workload references, `Activation Window`, missed-slot expiry, and `SKIP` are deferred to Phase 1/2.
- **Traceability**: `REQ-DD-P0-F-001`..`F-004`, `F-007`, `N-003` (parents `REQ-DD-001`..`009`, `013`); `OI-DD-01`, `OI-DD-03` *(Phase 1 deferral: `OI-DD-05`)*.

---

## 5. D-DD-P0-04 — 011 Stable Publication + Independent 009 Publication/Retirement

- **Decision**:
  - Existing 011 clients retain `void ttsched_init(void)` and
    `ttsched_wait_next_period()` on `/timpani_ttsched` alone. 009 APIs open and
    clean an independent 009 mapping/TLS cursor. A missing/skewed 009 object does
    not break an 011-only client.
  - Every 009 RT call atomically validates the 011 stable generation against the
    009 `schedule_generation`, plus 009 magic/ABI/instance/even publication
    generation.
  - Publication is **011 stable → 009 valid → Pipeline role enable**. The 009
    `publication_guard` serializes only 009 commits/publication and does not replace
    the 011 `tt_handover_gate` or BPF-bank handover.
  - After active-commit drain, Safe Abandonment invalidates the 009 magic and
    publication generation, kicks 009 dispatch counters, and unlinks only
    `/timpani_data`. It does not increment 011 `tasks[i].counter`.
  - `ttsched_wait_data()` is a read-only seqlock on 009 and uses only 009
    `dispatch_counter` as the futex word. It reads 011 release/deadline from the 011
    mapping.
  - If 011 generation is newer than the 009 binding, Pipeline Task execute/signal/
    wait performs zero work and returns `ESTALE`. An invalid 009 object does not
    affect ordinary non-Pipeline TT.
  - Phase 0 continues to reject live Pipeline table updates. Live 009 handover,
    wake_epoch/non-resetting sequence, and recovery owner reclamation are Phase
    1/2 work.
- **Not selected**: a 011 `pipeline_header` extension, combined 011/009 generation,
  009-writer updates to 011, 011 Task-counter kicks during 009 retirement, or
  automatic old/new-object adoption.
- **Tests**: 011-only 784/1296 B client regression `0`; 009 exact ABI mismatch
  `ENOTSUP/EINVAL`; generation mismatch stale execution `0`; intermediate 011/009
  publication execution `0`; 009 restart/late attach; ACL separation; old-object
  wake leak `0`.
- **Traceability**: `REQ-DD-P0-F-004`..`F-008`, `REQ-DD-015`; `OI-DD-02`, `OI-DD-03`.

---

## 6. D-DD-P0-05 — Retaining Per-Execution-Layer Placement Policy

- **Phase 0 Decision**: A DAG role does not force a CPU/slot. An L1 Task follows the existing TT slot placement, and an L2 Task follows the existing CBS admission/CPU placement. No separate layer or CPU rule is created for either L1 or L2 merely because the Task is a `Source/Successor`. However, for Phase 0 `L1 → L1` slot placement, apply the sort key `(topo_rank, deadline_us, workload_id, task_id)` and per-occurrence predecessor bounds `min_start(k) = max(frame_start(k), max_placed_l1_pred_end(k))` (`offset(succ, k) >= offset(pred, k) + duration(pred, k)` for each matching activation ordinal `k`) so that predecessor completion within the same period (`ASM-DD-03`) is not broken even when `period < H` (non-DAG Tasks use `topo_rank == 0`, preserving the existing DM ordering). For a CBS-only Pipeline, guarantee `hyperperiod_us > 0` using the LCM of the CBS periods.
- **CBS Enhancement Possibility**: The existing CBS worst-fit policy may choose a lightly loaded CPU, but this is a CBS placement policy, not a Data-Driven rule applied to all Successors.
- **Phase 1**: Include per-layer slot/Window/Gap, TT preemption, and CBS interference in E2E analysis of a mixed DAG.
- **Phase 2**: Do not automatically migrate during execution. CPU/slot changes are made only when O applies a new table.
- **Traceability**: `REQ-DD-P0-F-002`, `F-007`, `N-003` (parents `REQ-DD-008`, `REQ-DD-009`), `AC-DD-P0-05`; `OI-DD-03` *(Phase 1 deferral: `AC-DD-01`, `OI-DD-05`)*.

---

## 7. Deferrals and Design Review Gates

- **Phase 1**: `Activation Window`, Harmonic periods, `E2E` analysis for mixed L1/L2 DAGs, normal updates, and SHM version management.
- **Phase 2**: `SKIP`, root-cause `DATA_TIMEOUT`, Sink Fallback, and initialization of recovery state common across layers.
- **Phase 0 Review Gates**:
  1. Project Leader approved `OI-DD-01`, `OI-DD-02`, and `OI-DD-03` Phase 0
     design on 2026-12-02; pass all implementation and target verification tests
     prior to code merge.
  2. Represent Source/Successor and L1/L2 independently and connect them to the independent 009 SHM graph.
  3. Ensure that an L1 Successor obeys the TT gate and an L2 Successor obeys the CBS gate.
  4. Verify the minimum TT→TT, TT→CBS, CBS→TT, and CBS→CBS combinations.
  5. Verify that duplicate, stale, and future token rejection leaves ready/dispatch state unchanged and produces `0` mixed-cycle executions.
  6. Verify O→N End-to-End operation and existing TT/CBS regressions.
