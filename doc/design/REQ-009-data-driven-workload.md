<!--
SPDX-FileCopyrightText: Copyright 2026 LG Electronics Inc.
SPDX-License-Identifier: MIT
-->

# REQ-009: Data-Driven Workload Support — Requirements Specification

**Date:** 2026-10-27
**Last Updated:** 2026-12-09 (009 independent-SHM rebaseline)
**Status:** Phase 0 Design Approved (2026-12-02) — Project Leader approved
`OI-DD-01`/`03`, the 008 field-allocation baseline, and Phase 0 scope; implementation and
target verification are not yet complete. The independent 009 SHM decision supersedes the prior 011 extension design and requires separate Project Leader approval before implementation.
**Current Design Baseline:** Phase 0 — Verification of Basic Data-Driven Workload Chain Operation
**Author:** Human + AI
**Parent Requirement:** [SRS-000](SRS-000-timpani-system.md) §5.1 `REQ-DD-001`

**Related Documents:** [DDR-001](DDR-001-workload-model.md) (Workload Model), [DDR-002](DDR-002-scheduling-architecture.md) (Scheduling Architecture), [DDR-003](DDR-003-interface-protocol.md) (Interfaces/Protocols), [DDR-004](DDR-004-resource-allocation.md) (Resource Allocation), [DDR-005](DDR-005-sched-ext-bpf-scheduler.md) (BPF Scheduler), [DDR-006](DDR-006-communication-architecture.md) (Communication), [DDR-007](DDR-007-tt-cbs-integrated-scheduling.md) (TT/CBS), [REQ-011](REQ-011-runtime-table-update.md)·[DDR-011](DDR-011-runtime-table-update.md) (Runtime Table Update), [DDR-012](DDR-012-fault-management.md) (Fault Management)

**Follow-On Documents:** [SRS-009](SRS-009-data-driven-workload.md), [HLD-009](HLD-009-data-driven-workload.md), [DDR-009](DDR-009-data-driven-workload.md), [LLD-009](LLD-009-data-driven-workload.md), `PLAN-009` (to be written). All documents subject to the current revision are authored on the **Phase 0 baseline**; functionality from all phases (Phase 1/2) is not automatically inherited into the current implementation scope (§8.2).

> **Role of This Document.** This document is a **requirements specification (What & Why)**. At the system level, it defines *what* TIMPANI must guarantee, and *why*, when a successor task executes after its predecessor task has completed data preparation (`Data-Ready`). Detailed protocol fields, shared-memory (SHM) bit layouts, and topological-sorting algorithms are not fixed here; they are specified in [SRS-009](SRS-009-data-driven-workload.md), and decisions and details are developed in [DDR-009](DDR-009-data-driven-workload.md) and [LLD-009](LLD-009-data-driven-workload.md).
>
> **Keyword Convention:** **SHALL** = mandatory in the applicable phase, **SHOULD** = recommended, **MAY** = optional.

---

## 1. Purpose and Scope

### 1.1 Purpose

This document defines requirements for the phased implementation of **Data-Driven Workload** functionality, extending TIMPANI's existing activation methods (Time-Triggered / Event-Triggered) so that successor tasks execute in a chain when predecessor tasks complete data preparation (`Data-Ready`). The current design and implementation target is **verification of basic Data-Driven chain operation in Phase 0**. Control of execution time based on an `Activation Window`, offline E2E verification, and consistency at the successful runtime-update boundary are separated into **Phase 1**; missing-input timeout `SKIP`, root-cause fault reporting, and safe initialization of abnormal state (Fail-Safe) are separated into **Phase 2**.

The complete requirements (§5) are retained to preserve the final objective and traceability. **The current applicable scope follows §1.5, and the current acceptance criteria follow §7.1.** Failure to satisfy a Phase 1/2 requirement is not a reason for Phase 0 to be considered incomplete, and completion of Phase 0 does not imply compliance at the complete-feature or functional-safety (ISO 26262) level.

### 1.2 Background and Requirements Formalization

#### 1.2.1 Comparison of Activation Models

In an SDV/autonomous-driving environment (sensor → perception → fusion → decision → control), both the execution order and end-to-end (`E2E`) response time of the complete data-flow chain are important, in addition to adherence to individual-task periods. A fixed-offset (TT) method alone requires waiting until the end of the predecessor sensor's worst-case execution time (`WCET`), wasting waiting time when the predecessor completes early and creating a risk that a successor may read data that is not ready if the predecessor has not completed.

| Activation Method | Activation Condition | Execution Layer | Target |
|:---|:---|:---|:---|
| **Time-Triggered** | Fixed timer | L1 TT | Periodic tasks |
| **Event-Triggered** | External sporadic event | L2 CBS | Sporadic tasks |
| **Data-Triggered** *(this document)* | Direct-predecessor `Data-Ready` (`ALL`) completion | **Retains the original Task's L1 or L2 layer** | DAG Successor |

A Data-Driven Workload **separates graph roles from execution layers**. `Source`/`Successor` are DAG roles determined by `predecessors`, whereas L1/L2 are determined by the Task's existing `TemporalClass`. Therefore, either an L1 or L2 Task may be a Source or Successor, and, after predecessor data readiness satisfies `ALL`, each Task executes through the existing firing, budget, and CPU gates of its own layer.

#### 1.2.2 Phase 0 Basic Operational Flow (Current Design Baseline)

The following diagram shows the basic chain flow that operates within the **current Phase 0 scope**. (`Activation Window` open/close control, `E2E deadline` `Feasibility` checking, and transition at the boundary of a successful runtime update are extended in Phase 1; missing-input timeout `SKIP` and `Fault Monitor` `DATA_TIMEOUT` reporting are extended in Phase 2.)

```mermaid
flowchart LR
    subgraph Offline["1. Offline Generation: Timpani-O"]
        direction TB
        O1["Input Pipeline DAG + Task execution class"]
        O2["Validate DAG"]
        O3["Existing TT/CBS placement per Task + common dependency metadata"]
        O1 --> O2 --> O3
    end

    subgraph Runtime["2. Runtime Enforcement: Timpani-N & libttsched"]
        direction TB
        R1["Publish independent 009 graph<br/>Register 011 TT/CBS entries"]
        R2["Predecessor completion -> Data-Ready ready sequence"]
        R3{"Is ALL ready satisfied?"}
        R4["Continue waiting<br/>(control wake not consumed)"]
        R5["L1 TT slot gate or L2 CBS release gate"]
        R1 --> R2 --> R3
        R3 -- "Not satisfied" --> R4
        R3 -- "Satisfied" --> R5
    end

    Offline -->|"Existing O -> N table transfer"| Runtime
```

#### 1.2.3 Normalized System Requirement Statements (Full-Objective Baseline)

The following statements represent the objective upon completion of **all of Phase 0–2** and provide the basis for the requirements in §5. Phase 0 does not require every property at once; applicability by phase follows §1.5 and the phase notation in §5.

| ID | Normalized Requirement Statement |
|:---|:---|
| **SR-DD-01** | The system shall accept predecessor data dependencies among tasks as a **Pipeline** in the form of a directed acyclic graph (DAG), and an invalid graph (cycle, self-reference, or nonexistent reference) shall be rejected during schedule generation. |
| **SR-DD-02** | Only **`Timpani-O`** shall perform Pipeline schedule generation and `Feasibility` determination; **`Timpani-N`** shall not recalculate topological ordering or schedulability, but shall enforce the delivered table after checking only its suitability for local application. |
| **SR-DD-03** | A Data-Driven DAG shall not change a Task's L1/L2 execution layer. An L1 Task uses the TT gate, an L2 Task uses the CBS gate, and placement is independent of the Source/Successor role. |
| **SR-DD-04** | A successor task shall not execute before direct-predecessor `Data-Ready` (`ALL`) is satisfied, and shall not consume a control wake as `Data-Ready`. |
| **SR-DD-05** | `Data-Ready` transfer shall be handled commonly through SHM + futex, while actual dispatch is delegated to the Task's existing execution layer (L1 TT or L2 CBS). |
| **SR-DD-06** | `Timpani-O` shall validate Task schedulability for the original layer (TT slot/Window or CBS budget/Gap), and shall transfer the DAG readiness condition as separate common metadata. |
| **SR-DD-07** | Upon completion of all phases, a successor task shall meet its allowed time window and `E2E deadline` (Phase 1) and, when input is missing, shall block cascading delay through `SKIP` and initial-cause `DATA_TIMEOUT` reporting (Phase 2). Runtime updates shall follow the dependency and state-transition principles of [REQ-011](REQ-011-runtime-table-update.md). |

### 1.3 In Scope

The following defines the functional scope across all phases (Phase 0–2). **The scope included in the current design and implementation is restricted in §1.5.**

- Declaration, validation, and chained execution of a Data-Driven Pipeline that connects Tasks classified as L1 TT or L2 CBS in a DAG on a single node
- O preserves each Task's original execution layer while generating the DAG readiness condition as common metadata, and N connects it to the existing TT/CBS-specific firing and dispatch paths
- Multi-predecessor `ALL` synchronization and the `libttsched` Data-Ready API
- Per-layer TT slot/Window or CBS budget/Gap validation, FFI, and `E2E deadline` `Feasibility` checking
- `SKIP` isolation on missing-input timeout, retention of Sink Fallback, and root-cause predecessor `DATA_TIMEOUT` reporting *(Phase 2)*
- Shared-interface compatibility with the [REQ-011](REQ-011-runtime-table-update.md) runtime table update *(Phase 0)*, consistency of successful boundary transitions *(Phase 1)*, and abnormal/recovery state initialization *(Phase 2)*

`Source`/`Successor` are only DAG roles and do not determine L1/L2. A Source may also be activated by an external L2 Event, and a Successor may execute as L1 TT or L2 CBS.

### 1.4 Out of Scope

- General CPU-allocation and slot-placement policies themselves ([DDR-004](DDR-004-resource-allocation.md), [DDR-007](DDR-007-tt-cbs-integrated-scheduling.md)); the runtime table update transaction and state machine themselves ([REQ-011](REQ-011-runtime-table-update.md)); and the fault-recovery policy decision logic itself ([DDR-012](DDR-012-fault-management.md))
- Internal scheduling of L3/L4 (`NonSafety`) workloads not represented in the Schedule Table ([DDR-002](DDR-002-scheduling-architecture.md))
- **Distributed Pipeline (Multi-Node Pipeline):** inter-node DAG scheduling over a network (TSN/gPTP)
- **Heterogeneous Accelerator Integration (GPU/NPU Modeling):** modeling asynchronous execution intervals for AI-inference accelerators (`REQ-AI-001`)
- **Non-harmonic Multi-Period and LET Buffering:** ring-buffer/LET state management across periods that are not integer multiples (for example, `33ms` + `100ms`)
- **Dynamic Early Release:** dynamic slot adjustment during an idle CPU interval before the `Activation Window` starts
- **`ANY` Sequence Enhancement:** a structure that executes upon one or more of multiple predecessors
- **Runtime CPU Migration During Execution:** prohibited by the Partitioned Scheduling principle; CPU changes occur only when a new table generated by O is applied
- **In-Place Pipeline Parameter Modification (`UPD-MODIFY`) and Updates That Change the `Hyperperiod`:** follow-on extension work after [REQ-011](REQ-011-runtime-table-update.md) Phase 1

### 1.5 Phased Implementation Scope and Current Baseline

#### 1.5.1 Phase Definition

The Data-Driven Workload is implemented using the same three-phase structure—**Phase 0 / Phase 1 / Phase 2**—as [REQ-011](REQ-011-runtime-table-update.md).

| Phase | Objective | Implementation Scope | Completion Criterion |
|:---|:---|:---|:---|
| **Phase 0 — Basic Operation** | Verify that a Data-Driven chain operates independently of execution layers | On a fixed table, verify DAG validation, `ALL`, and common SHM state; L1 Tasks execute through the TT gate and L2 Tasks through the CBS gate. Verify L1/L2 mixed connections in a minimal combination | Acceptance criteria in §7.1 are satisfied |
| **Phase 1 — Precise Timing, Placement, and Updates** | Guarantee per-layer deadlines and `E2E` | TT `Activation Window`, CBS TT Gap/budget validation, Harmonic periods, `E2E Feasibility`, and successful runtime updates | Phase 1 SRS |
| **Phase 2 — Fail-Safe** | Isolate faults caused by input or update anomalies | `SKIP` at Window expiry, root-cause `DATA_TIMEOUT`, Sink Fallback, and state initialization on update/restart. Do not arbitrarily change the execution layer during an update | Phase 2 SRS |

The phases are cumulative. A later phase adds functionality while preserving correct operation from the preceding phase. **Deferral means postponement of new implementation or verification; it is not permission to remove existing behavior or safeguards.** Phase 0 also retains `Timpani-O`/`Timpani-N` separation of responsibilities, RT critical-path discipline, backward compatibility of existing L1/L2 behavior, validation of a valid SHM publication under [DDR-011](DDR-011-runtime-table-update.md) Phase 0, and the pre-approval constraint on interface changes.

#### 1.5.2 Phase 0 Test Boundary

- **Target Workload:** On a basic chain with fixed `E/H` and equal periods, verify combinations in which L1/L2 Tasks assume the Source or Successor role. The role does not determine the execution layer; the actual layer follows the input Task's `TemporalClass`.
- **Execution and State Boundary:** `ALL` is the common readiness condition. An L2 Task is released immediately to CBS budget/Gap dispatch, while an L1 Task is dispatched in its next allowed TT slot only when `ALL` is satisfied. Phase 0 tests use only the normal condition in which `ALL` for an L1 Successor is satisfied before that slot.
- **Boundary with Runtime Table Updates ([DDR-011](DDR-011-runtime-table-update.md)):**
  - During Phase 0 tests, **do not perform runtime updates (`UPD-REPLACE / ADD / REMOVE / CLEAR`) on a table that contains a Pipeline**. Consistency of successful boundary transitions for a Pipeline-containing table (`REQ-DD-016`) is deferred to Phase 1, and state initialization on update failure, rollback, recovery `STOP`, or restart (`REQ-DD-014`) is deferred to Phase 2.
  - However, **shared-interface consistency with the Phase 0 baseline of [DDR-011](DDR-011-runtime-table-update.md)** is mandatory in Phase 0:
    1. Preserve the current 011 1296-byte layout (`tasks[32]`, `releases[32]`, version 2). Put 009 Pipeline state only in a separate `/timpani_data` working object with an independent 009-owned header + `pipeline[]`. Do not change 011 `ttsched_init()`, `ttsched_wait_next_period()`, or 784/1296 B compatibility. A 009 client opens separate mapping/TLS state and validates its exact own ABI size.
    2. The 009 header contains `magic`, `abi_version`, `abi_size`, `instance_id`, `publication_generation`, `schedule_generation`, and capacity/count. A 009 API runs only when the stable 011 generation equals 009 `schedule_generation` and Task key/model match. Return `ESTALE` for pair mismatch, `ENOTSUP`/`EINVAL` for 009 ABI skew, and `EACCES` for permission; all are fail-closed.
    3. First publication is **011 stable → 009 valid → Pipeline role enable**. The 009 `publication_guard` serializes only 009 commits/publication; it does not replace or modify 011 `tt_handover_gate`, BPF banks, or `tasks[i].counter`. During an intermediate mismatch, ordinary TT may follow 011, but Pipeline execute/signal/wait performs zero work.
    4. 009 retirement/restart kicks only 009 dispatch counters and unlinks `/timpani_data`. Old consumers observe 009 magic/instance/publication or 011 binding mismatch as `ESTALE`. The 011 object is independently retired by its 011 owner.
    5. Publish L1 release/deadline only in 011 `releases[]`; do not duplicate it in 009. L2 009 wake uses only the 009 dispatch-counter futex. Do not share or correlate 008 `/timpani_evt` Event/Job/deadline with 009 state/counters.
    6. Missing/corrupt/stale 009 must not affect ordinary 011 TT. Invalid 011 blocks both 011 TT and 009 Pipeline execution.
    7. Ordinary 011 non-Pipeline updates retain DDR-011 `AC-P0-01` through `08`; add 011/009 generation-skew interleavings and 009 missing/skew/retire/late-attach tests.
  - **Phase Boundary:** Phase 0 requires initial publication, invalidation, and fixed-Pipeline commit serialization, but does not perform successful runtime updates of a Pipeline-containing table. Phase 1 applies the same guard to a Pipeline boundary update, while Phase 2 additionally reclaims remaining guards/state after update failure, rollback, or restart.
- **Inputs and Responsibilities:** O validates the DAG and the Task's existing L1/L2 placement separately. N publishes the independent 009 graph after the existing 011 table; TT Tasks use the Timer Master/TT gate while CBS Tasks use the CBS gate. `Data-Ready` does not itself reclassify the execution layer or change the CPU.
- **Assurance Level:** Verify non-execution on partial predecessors and a control wake, and the dispatch conditions for the L1/L2 layers. Timeout `SKIP`, `DATA_TIMEOUT`, and quantitative worst-case `E2E` are left to later phases.

#### 1.5.3 Minimum Operation Required in Phase 0

For items in §5 whose phase notation includes `0`, **only the following applies in Phase 0**. Other detailed obligations in items marked with multiple phases (`0/1`, `0/1/2`) are deferred to later phases. This is phase-specific refinement of the same ID and does not mean that the entire requirement is complete in Phase 0.

| Applicable Requirement | Phase 0 Applicability | Subsequent Enhancement |
|:---|:---|:---|
| **REQ-DD-001** | When generating a fixed table, resolve the structured predecessor reference `TaskReference(workload_id, task_id)` (`TaskReference.task_id` is an exact one-to-one match to `TaskInfo.name` (field 1)). An empty `workload_id` means the current workload, and Phase 0 permits only same-workload references and a **node-unique `1..15`-byte ASCII `task_id`**. Pre-reject cycles, self-references, nonexistent references, duplicate declarations in the same Task's `predecessors` (`[A, A]`), duplicate Task identifier pairs/node-local `task_id` values, hash collisions, capacity overruns, duplicate assignment of an incoming predecessor bit, or mismatch between the incoming bit union and `required_mask`, and retain the committed model (preserving rollback of the existing workload model on failure) | Cross-workload references (including resolution of `task_id` collisions across workloads), `E2E deadline` `Feasibility`, and candidate validation for runtime updates: Phase 1 |
| **REQ-DD-002** | Use an explicitly supplied `optional TaskInfo.temporal_class = 12` as the Task execution layer, and inherit `SchedInfo.temporal_class` only when the field is absent. Explicit `TEMPORAL_PERIODIC = 0` selects L1 and supersedes the 008 P2 placeholder `0 = inherit` (approved by Project Leader on 2026-12-02; reflected in `DDR-001`/`007` and `LLD-008`). O separates DAG roles from layers, separates TT/CBS representation from common DAG metadata, and identifies O→N Tasks by the `(workload_id_hash, task_id_hash)` pair. Existing `ExecutionModel.DATA_FLOW = 2` remains in the enum for wire compatibility but is fixed as unused in Phase 0 (not emitted by O; rejected with `EINVAL` if received by N). In Phase 0, `DDR-011` L1-TT-only runtime update (`phase0_runtime.cpp`) rejects candidates containing `pipeline_tasks` or L2 overrides | Precise per-layer validation and a cross-workload Pipeline: Phase 1 |
| **REQ-DD-004** | Validate 011/009 pair; L1 publishes 011 release/deadline then wakes 009 counter, and L2 uses 009 ALL then CBS gate. | Exact gate/pair completion and error behavior are detailed in DDR/HLD/LLD. |
| **REQ-DD-005** | An L1 Source (`Timer Master` `Phase0RtPort::fire()`, using a single common `base_cycle_start` and a Pipeline-period ordinal keyed by the logical SHM Task index) and an L2 CBS Source (`O_RDWR` event adapter/test generator calling `ttsched_release_source(task_name, k)`, forcing `execution_model == TIMPANI_EXEC_CBS`) atomically transition the Source Pipeline slot's 64-bit `ready_state` via CAS (`FREE -> PUBLISHED(k)`, rejecting duplicate `EALREADY`, stale/regression/discontinuous `ESTALE`, and unconsumed/in-flight `EAGAIN`). Repeated TtSlot occurrences for one `period < H` Task advance the same per-Task ordinal stream and never key it by occurrence `slot_idx`. Immediately after activation, the `O_RDWR` Source application destructively claims `k` once via `ttsched_current_job_token()` (`PUBLISHED -> CLAIMED` CAS; `EAGAIN` on repeat/unreleased, `EACCES` on `O_RDONLY`) and transitions `CLAIMED -> FREE` upon successful `ttsched_signal_ready(k)`; the application/library SHALL NOT recompute the token from `CLOCK_REALTIME` or an application-local counter. Permit one per-layer dispatch per cycle in cooperative execution only when every immediate predecessor presents a `job_token` equal to the Successor's active `ready_sequence`. `ttsched_init()` accepts attachment before publication (`g_attached_before_publish = 1`, cursor `0`) or before any activation (`dispatch_counter == 0 && ready_state == 0`), and all four Pipeline APIs reject active-generation late attach (`g_late_attach`) with `ENOTSUP` before acquiring `publication_guard` (and `ttsched_release_source()` also enforces target Source admission for external adapters). A Successor's `ttsched_wait_data()` enforces unsigned `(uint32_t)(cur - token) <= 1U` before updating cursor/output (returning `-1` with `EOVERFLOW` and no mutation on backlog `> 1U`) and otherwise returns tokens by FIFO sequential consumption (`g_last_dispatch_counter++`); a Sink (`num_out_edges == 0`) returns no-op `0` from `signal_ready()` after validation. For an L1 Successor target, `signal_ready()` preflight rejects `counter_ahead(ready_sequence, dispatch_counter)` with `EOVERFLOW` (`pending <= 1` enforcement). Prevalidate the Source's complete outgoing-edge set before changing the first destination; malformed metadata or a duplicate/stale/overflow failure at any destination leaves all mask, sequence, dispatch, and wake state in the complete fan-out unchanged. A repeat `signal_ready(k)` from a Source that already transitioned `CLAIMED(k) -> FREE(k)` returns `ESTALE`; `EALREADY` applies to duplicate `ttsched_release_source(k)` or an active duplicate predecessor bit while the caller holds valid `CLAIMED`/Successor state. This mutation-free guarantee is limited to failures before preflight completes; rollback/retry atomicity after a process crash following the first CAS is outside the Phase 0 guarantee. Emit the CBS wake only after all successful `ALL` CAS operations are complete A Task with outgoing edges (Source or intermediate Producer) must use 009 `O_RDWR`; only a terminal Sink with no outgoing edge may use `O_RDONLY` for wait.| Generic idempotency, `ANY`, multi-sink completion ack/bounded ring, and Harmonic multi-period mapping: Phase 1 |
| **REQ-DD-007** | Deliver `Data-Ready` through the independent `/timpani_data` SHM using atomics + `futex`; bind it to the stable 011 schedule generation without blocking IPC/gRPC, allocation, VFS/fd calls, or kernel privilege | Quantitative multicore contention verification: Phase 1 |
| **REQ-DD-008** | For an L1 Successor, validate the 011 TT slot + 011/009 pair, publish 011 `release/deadline`, then increment/wake the 009 counter only when pending; otherwise omit both updates. For L2, use ready + existing CBS gate. | `Activation Window` and Gap refinement: Phase 1 |
| **REQ-DD-009** | O applies the existing TT slot placement or CBS admission/worst-fit policy for each Task's resolved execution layer. For Phase 0 `L1 → L1` slot placement, apply the ordering key `(topo_rank, deadline_us, workload_id, task_id)` and validation of `min_start` based on predecessor completion time plus `offset(succ) >= offset(pred) + duration(pred)` to ensure predecessor completion within the same period (`ASM-DD-03`) (non-DAG tasks retain existing DM with `topo_rank == 0`). For a CBS-only Pipeline, ensure `hyperperiod_us > 0` using the LCM of CBS periods. Do not permit runtime CPU migration | `E2E` analysis of a mixed DAG, including TT Window and CBS Gap/interference: Phase 1 |
| **REQ-DD-015** | Preserve 011 ABI/API; use independent 009 `/timpani_data` with exact ABI, ACL, 011 generation binding, pair publication, and retirement. | Phase 1/2 live update/recovery extension. |
| **REQ-DD-013** | On a fixed basic chain, verify TT→TT, TT→CBS, CBS→TT, and CBS→CBS connections, partial input/control wake, invalid DAG, existing TT/CBS regressions, and generation/commit races | Mixed-layer `E2E` and successful updates: Phase 1; Fail-Safe: Phase 2 |
The current follow-on documents ([SRS-009](SRS-009-data-driven-workload.md), [HLD-009](HLD-009-data-driven-workload.md), [DDR-009](DDR-009-data-driven-workload.md), [LLD-009](LLD-009-data-driven-workload.md), and `PLAN-009` (to be written)) elaborate only this section. Later-phase items are retained as traceability lists, but their internal state flags, Window-expiry timers, and `SKIP`/recovery state machines are not to be pulled into Phase 0 implementation work.

---

## 2. Terminology

The following terms are common to the full objective and use the standards in [DDR-001](DDR-001-workload-model.md) through [DDR-012](DDR-012-fault-management.md) and [REQ-011](REQ-011-runtime-table-update.md). `Activation Window` and the Pipeline application-boundary transition are elaborated in Phase 1, while `DATA_TIMEOUT` and abnormal-state initialization are elaborated in Phase 2; **the presence of a term alone does not require Phase 0 implementation.**

| Term | Standard Notation and Definition in This Document Set | Baseline Document |
|:---|:---|:---|
| **Pipeline** | A workload/task execution chain connected through DAG dependencies (with a common `Hyperperiod` and `E2E deadline`) | [DDR-001](DDR-001-workload-model.md) §2 |
| **Task (Source / Successor / Sink)** | A graph role. A Source is a starting Task with no predecessors, a Successor is a Task with `predecessors`, and a Sink is the final Task in the chain. No role forces L1/L2 | This document set |
| **Data-Ready** | A common signal that updates the successor Task's logical ready state after the predecessor Task publishes output data. Actual dispatch is delegated to the Task's execution layer | This document set |
| **Execution Adapter** | Connects a Data-Driven readiness condition to a layer-specific scheduler. Phase 0 uses the Timer Master TT slot gate for L1 and `ALL`-commit release plus the BPF CBS budget/Gap gate for L2. `Activation Window` is Phase 1 | This document set, DDR-007/008 |
| **Trigger Condition (`ALL` / `ANY`)** | The direct-predecessor readiness condition. Phase 0 requires `ALL`; `ANY` is only considered as an extension | This document set |
| **Activation Window** | The time interval in which successor activation and execution are permitted after offline validation (`[EST, window_end_us]`). *(Applies in Phase 1)* | This document set |
| **Harmonic Periods** | A period configuration in which task periods are integer multiples and do not cause `Hyperperiod` explosion | [DDR-004](DDR-004-resource-allocation.md) §8.A |
| **Timer Master / Fault Monitor** | The precision timer-firing thread and fault collection/reporting component in `timpani-n` (`userspace`) | [DDR-002](DDR-002-scheduling-architecture.md), [DDR-012](DDR-012-fault-management.md) |
| **Deadline Miss (`DMISS`) / `DATA_TIMEOUT`** | Exceeding an execution deadline (`DMISS`) and a Fault type for missing predecessor data at the end of an `Activation Window` *(the latter applies in Phase 2)* | [DDR-003](DDR-003-interface-protocol.md), [DDR-012](DDR-012-fault-management.md) |
| **Application Boundary (Activation Instant)** | The `Hyperperiod` boundary (`T = E + kH`) on the common `Epoch` grid at which a candidate Schedule Table prepared by a runtime update becomes the active table. Because this is distinct from the Task-level execution interval, the **`Activation Window`**, this document set uses “application boundary” | [REQ-011](REQ-011-runtime-table-update.md) §2 |
| **Publication / Control Wake** | The process by which `Timer Master` writes and validates a table image in `/timpani_ttsched` SHM (publication), and a `futex` wakeup used to notify publication, shutdown, and similar events (control wake). A control wake is not treated as job execution or `Data-Ready` | [REQ-011](REQ-011-runtime-table-update.md) F-051, [DDR-011](DDR-011-runtime-table-update.md) D-P0-05 |

---

## 3. Stakeholder Requirements and Lessons from Comparable Projects

### 3.1 Stakeholders and Requirements

The following are stakeholder requirements across all phases. Phase 0 applies the test boundary and minimum operation in §1.5.

| Stakeholder | Requirement |
|:---|:---|
| **Pullpiri** | Supplies DAG dependencies, Task execution classes, timing, and `E2E`, and receives reasons for rejection. |
| **Timpani-O** | Is the sole entity that performs DAG validation and existing TT/CBS placement for Tasks. |
| **Timpani-N** | Locally validates and enforces TT/CBS entries and common DAG metadata. |
| **Pipeline Application** | Transmits `Data-Ready` after publishing output data. |
| **Functional-Safety Authority** | Obtains evidence for per-layer TT/CBS isolation, execution order, and timeouts. |

### 3.2 Key Lessons from Comparable Projects

| Reference | Key Characteristic | Application to the Timpani Design | Applicable Phase |
|:---|:---|:---|:---:|
| **ROS 2 (rclc Executor)** | `ALL`/`ANY` trigger conditions and static execution order | Adopt an `ALL` trigger and deterministic execution order for multi-sensor fusion | **Phase 0** |
| **NVIDIA STM (Alpamayo deployment)** | Offline DAG compilation + simple runtime enforcement | Exclude runtime graph traversal and enforce only offline-generated static tables and indices | **Phase 0** |
| **MotionWise (TTTech)** | Dataflow combined atop Time-Triggered execution | Permit data triggering only within an offline-validated `Activation Window` | Phase 1 |
| **Apex.OS (Apex.Grace)** | Task chaining and monitoring of execution deadlines and missing input | Verify chain-level `E2E deadline` (Phase 1) and missing-input `SKIP`/fault monitoring (Phase 2) | Phase 1 / 2 |

---

## 4. Operational Scenarios

Each scenario describes target behavior by phase. **In Phase 0, only `UC-DD-01`, `UC-DD-02`, and basic invalid-DAG rejection in `E-DD-01` are verified under the fixed-table conditions of §1.5.** `UC-DD-03` (Harmonic multi-period operation and `Activation Window`) and `UC-DD-04` (successful runtime update of a Pipeline-containing table) apply to Phase 1; `E-DD-02` (timeout `SKIP` and root-cause reporting) and `E-DD-03` (initialization of abnormal/recovery state) apply to Phase 2.

### UC-DD-01 — Basic Chain Execution for Same-Period Multi-Sensor Fusion *(Current Phase 0 Target)*

```mermaid
flowchart LR
    CAM["Front Camera<br/>(100ms, Source)"]
    LIDAR["Front Lidar<br/>(100ms, Source)"]
    FUSION["Sensor Fusion Task<br/>(100ms, Trigger: ALL)"]
    PLAN["Collision Decision Task<br/>(100ms, Trigger: ALL)"]

    CAM -->|Data-Ready| FUSION
    LIDAR -->|Data-Ready| FUSION
    FUSION -->|Data-Ready| PLAN
```

- **Precondition:** Each of the four Tasks is placed as L1 TT or L2 CBS according to its input, and the DAG roles are conveyed separately.
- **Main Flow:** A Source starts using the existing TT/CBS method → fully publishes the token-addressed payload → transmits `Data-Ready` for that token → creates `ALL` ready → an L1 Successor executes in the next allowed TT slot, while an L2 Successor executes upon CBS release → completion wakes the next Task.
- **Postcondition:** The Task executes only after direct predecessors complete and complies with each Task's original TT/CBS timing rules.

### UC-DD-02 — Continue Waiting on Partial Predecessor Input or a Control Wake *(Current Phase 0 Target)*

- **Precondition:** The same chain as `UC-DD-01` is operating, and the active chain job token is `k`.
- **Main Flow:** (a) After `camera(k)` sets its bit, the same `(camera, k)` is sent again, or `camera(k+1)`/another predecessor token `k+1` is sent while `lidar(k)` has not arrived; or (b) a control wake, such as an SHM table-publication or shutdown notification without an increase in the `Data-Ready` counter, occurs.
- **Postcondition:** A repeat `signal_ready(k)` from a Source whose claim already transitioned `CLAIMED(k) -> FREE(k)`, or any token other than active `k`, fails with `ESTALE`; a duplicate `release_source(k)` or an active duplicate predecessor bit while the caller holds valid `CLAIMED`/Successor state fails with `EALREADY`; ready/dispatch state does not change. `Sensor Fusion` and `Collision Decision` continue waiting until all predecessors present token `k`. Token-addressed storage prevents a rejected attempt from overwriting the payload for active token `k`. *(Forced `SKIP` and `DATA_TIMEOUT` reporting at timeout are covered by Phase 2 `E-DD-02`.)*

### UC-DD-03 — AEB Chain Based on Harmonic Multi-Period Operation and an `Activation Window` *(Phase 1 Objective)*

- **Configuration:** Camera (`50ms`) + lidar (`100ms`) → sensor fusion → collision decision → braking control/Fallback. Each Task's TT/CBS class follows its declaration; the example does not force a particular class.
- **Target Behavior:** The fusion task does not execute when only one `50ms` camera cycle completes or when input arrives early before `EST`. It executes only when `ALL` is satisfied within the offline-validated `Activation Window` (`[EST, window_end_us]`), allowing the complete chain to finish within the `E2E deadline`.

### UC-DD-04 — Successful Runtime Update of a Pipeline-Containing Table *(Phase 1 Objective, Linked to REQ-011)*

- **Target Behavior:** During a Pipeline update, an in-progress chain instance completes or is safely terminated before the application boundary. At boundary `T=E+kH`, the TT/CBS execution representation, common DAG metadata, and ready state transition together. Unrelated Pipelines are preserved.

### Exceptional Scenarios

| ID | Scenario | Required Result (Summary) | Applicable Phase |
|:---|:---|:---|:---:|
| **E-DD-01** | Submission of an invalid or constraint-violating Pipeline (cyclic dependency, self-reference, nonexistent reference / FFI violation, Non-harmonic periods, exceeded `E2E deadline`, or reference to a removal target as a predecessor) | `Timpani-O` (or `Timpani-N` for local representation/capacity limits) rejects the Pipeline with a reason before activation; the existing committed model and active table remain unchanged | **Basic DAG and Capacity: Phase 0**<br/>FFI, E2E, and Update References: Phase 1 |
| **E-DD-02** | A predecessor input has not arrived by the end of the `Activation Window` | Prevent cascading delay by omitting wakeup (`SKIP`) for the successor task in that cycle; report only the first incomplete predecessor Task as `DATA_TIMEOUT`; keep the Sink control Task on the last valid output (Fallback) | Phase 2 |
| **E-DD-03** | Runtime-update activation failure or rollback, workload recovery `STOP`/`RESTART`, or `Timpani-N` restart occurs | Guarantee `0` erroneous wakeups caused by residual predecessor completion bits or previous-generation state, and prohibit re-firing a Task under recovery `STOP` | Phase 2 |

---

## 5. Requirements

Priority: **M** = mandatory for acceptance in the applicable phase (`SHALL`), **S** = recommended (`SHOULD`)

**Phase Notation:** `0`, `1`, and `2` identify the applicable phases. Where multiple phases appear, such as `0/1` or `0/1/2`, that ID is satisfied incrementally. **Phase 0 applies only the content in §1.5.3.** Items marked `1` or `2` are not prerequisites for current implementation or acceptance. The original wording below preserves the objective through later phases and is not to be used wholesale as detailed input to the current design.

> Requirement IDs are neither renumbered nor reused, so IDs within a section may be nonconsecutive; this is not an error.

### 5.1 Pipeline Model

| ID | Requirement | Priority | Phase | Rationale / Source |
|:---|:---|:-:|:---:|:---|
| **REQ-DD-001** | **DAG Model Declaration and Validation**: The system SHALL be able to declare a DAG Pipeline comprising predecessor edges represented as `TaskReference(workload_id, task_id)` (SHALL; `TaskReference.task_id` is an exact one-to-one match to `TaskInfo.name` (field 1)). In Phase 0, an empty `workload_id` is interpreted as the current workload, references to another workload are rejected, and `task_id` SHALL be a **node-unique `1..15`-byte ASCII** value for SHM name-lookup compatibility (SHALL). Before schedule generation, reject cycles, self-references, nonexistent references, duplicate predecessor declarations within the same Task's `predecessors` array (`[A, A]`), duplicate `(workload_id, task_id)` or node-local `task_id`, FNV-1a hash-pair collisions, supported-capacity overruns, and predecessor-bit encoding violations, while preserving rollback of the existing committed model. Each Successor's direct incoming edges and `required_mask` bits SHALL be one-to-one. Reject the request if two edges share a bit, an assigned bit is outside the mask, or the OR-union of incoming bits differs from the mask. Phase 1 extends this with cross-workload references (including `task_id` collision resolution across workloads) and `E2E deadline` checking. | M | 0/1 | [SRS-000](SRS-000-timpani-system.md) REQ-DD-001, E-DD-01 |
| **REQ-DD-002** | **Layer-Independent Mapping and Separation of Responsibilities**: When `TaskInfo.temporal_class` is explicitly present, that value SHALL be used; only an absent field SHALL inherit `SchedInfo.temporal_class` (SHALL). Thus explicit `TEMPORAL_PERIODIC = 0` selects L1, and this presence-sensitive rule supersedes the 008 P2 placeholder `0 = inherit`; the semantic change is subject to `CON-DD-05` approval. This resolved class is independent of the DAG role, and O generates the existing TT/CBS execution representation. Common DAG metadata is conveyed separately using the `(workload_id_hash, task_id_hash)` pair, and N does not recalculate schedulability. Existing `ExecutionModel.DATA_FLOW = 2` remains in the enum for wire compatibility but is unused in Phase 0 (not emitted by O; rejected with `EINVAL` if received by N). The workload supplies its default class and lifecycle grouping, and a Task override determines the Scheduling layer. | M | 0/1 | DDR-001, DDR-002, DDR-007 |
| **REQ-DD-003** | **Freedom From Interference (FFI)**: `NonSafety` dependencies shall be rejected, and every Task SHALL pass the TT/CBS interference and budget checks for its original layer. | M | 1 | SRS-000 REQ-NFR-002 |

### 5.2 Activation and Runtime Enforcement

| ID | Requirement | Priority | Phase | Rationale / Source |
|:---|:---|:-:|:---:|:---|
| **REQ-DD-004** | **Predecessor guarantee and per-layer gate**: At an 011 scheduled slot, an L1 Successor publishes the 011 release/deadline in `/timpani_ttsched`, and increments the 009 dispatch-counter futex only after 011/009 pair validation. An L2 Successor increments the 009 counter after 009 `ALL` commit and follows the existing CBS gate. The 009 object stores no 011 `releases[]` copy; generation mismatch/control wake performs zero execution and returns `ESTALE`. | M | 0 | UC-DD-01, UC-DD-02 |
| **REQ-DD-005** | **Trigger Condition and Chain-Job Identity**: An L1 Source (`Timer Master` `Phase0RtPort::fire()`, a single common `base_cycle_start`, and a per-logical-Task Pipeline-period ordinal) and an L2 CBS Source (`O_RDWR` event adapter/test generator calling `ttsched_release_source()`, enforcing `execution_model == TIMPANI_EXEC_CBS`) SHALL atomically transition the Source Pipeline slot's 64-bit `ready_state` via lock-free CAS (`FREE -> PUBLISHED(k)`, rejecting duplicate `EALREADY`, stale/regression/discontinuous `ESTALE`, and unconsumed/in-flight `EAGAIN`) at actual activation (SHALL). The L1 ordinal state SHALL be keyed by the logical Task's SHM index, not a repeated TT occurrence `slot_idx`, so every firing of a Task with `period < H` advances `0, 1, 2, ...` without reuse. Immediately after activation, the `O_RDWR` Source application shall destructively claim `k` once via `ttsched_current_job_token()` (`PUBLISHED -> CLAIMED` CAS under `publication_guard`; `EAGAIN` on repeat/unreleased, `EACCES` on `O_RDONLY`) and transition `CLAIMED -> FREE` upon successful `ttsched_signal_ready(k)`; it SHALL NOT recompute the token using `CLOCK_REALTIME`, division by `origin_epoch_ns`, or a Task-local counter (SHALL). Permit one per-layer dispatch per cycle in cooperative execution only after all direct predecessors signal a `job_token` equal to the Successor's active `ready_sequence`. `ttsched_init()` permits attachment before publication (`g_attached_before_publish = 1`, cursor `0`) or before any activation (`dispatch_counter == 0 && ready_state == 0`, Source `HAS_TOKEN == 0`), and all four Pipeline APIs reject active-generation late attach (`g_late_attach`) with `ENOTSUP` before acquiring `publication_guard`. A Successor's `ttsched_wait_data()` enforces unsigned `(uint32_t)(cur - token) <= 1U` before updating cursor/output (returning `EOVERFLOW` without mutation on backlog `> 1U`) and returns `job_token` values by FIFO sequential consumption; a Sink (`num_out_edges == 0`) returns a validated, no-op `0` from `signal_ready`. A Producer shall call `signal_ready(token)` only after fully publishing the token-addressed payload, and a Consumer shall read the same token payload after `wait_data(token)`. Before changing the first destination, `signal_ready` SHALL validate/preflight `n_tasks`, its own identity (including Source `CLAIMED(job_token)` state, and for an intermediate Successor `required_mask != 0 && num_out_edges > 0`, verifying that `job_token` matches the token consumed by its successful `ttsched_wait_data()` via `g_has_consumed_token`/`g_consumed_token` and was actually dispatched on its slot via `counter_ahead(src->dispatch_counter, job_token)`—rejecting unconsumed callers with `EAGAIN` and unreleased/future/mismatched tokens with `ESTALE`), and the complete outgoing-edge set (including L1 `pending <= 1` `EOVERFLOW` check) (SHALL). Static or preflight failure shall not change any predecessor mask, sequence, dispatch counter, or wake in the complete fan-out. If the Source process exits after the first destination CAS begins, a partial commit may remain; automatic rollback and retry atomicity are defined in Phase 2 recovery, not Phase 0. After preflight, identical concurrent commits converge, and CBS `dispatch_counter` update/wake occurs only after all required CAS operations complete. A duplicate `release_source(k)` or active duplicate predecessor bit yields `EALREADY`; a repeat `signal_ready(k)` after Source `CLAIMED -> FREE` or any stale/future token yields `ESTALE`. Defer `ANY`, generic idempotency, multi-sink ack/bounded ring, and Harmonic multi-period mapping. A Task with outgoing edges (Source or intermediate Producer) must use 009 `O_RDWR`; only a terminal Sink with no outgoing edge may use `O_RDONLY` for wait.| M | 0 | UC-DD-01, UC-DD-02 |
| **REQ-DD-006** | **Activation Window Enforcement**: Independently of execution layer, combine an `Activation Window` atop the existing L1/L2 time gates (SHALL). Beginning in Phase 1, execution shall not occur before `ALL` is ready or outside the Window. | M | 1 | UC-DD-03 |
| **REQ-DD-007** | **Low-Latency Data-Ready Synchronization**: Use the independent `/timpani_data` atomics + `futex`; validate its binding to the stable 011 generation; use no blocking IPC/gRPC, allocation, VFS/fd call, or `CAP_BPF`. | M | 0 | [SRS-000](SRS-000-timpani-system.md) REQ-NFR-003, [DDR-006](DDR-006-communication-architecture.md) |
| **REQ-DD-008** | **Static Enforcement by Layer**: At an allowed 011 TT slot, an L1 Successor validates the 011/009 pair, publishes the existing 011 `ttsched_shm_publish_release(tt_shm, ...)`, then release-increments and wakes only the 009 dispatch counter. On `pending == false`, pair failure, or publication failure, omit both release and wake and never overwrite 011 `releases[]`/`SLOT_NONE`. L2 uses 009 ALL + existing CBS CPU/budget/Gap. No 009 metadata bypasses scheduler timing/budget. | M | 0 | DDR-005, DDR-007, 008 |
| **REQ-DD-015** | **Independent SHM publication and trust boundary**: Preserve the 011 `/timpani_ttsched` 1296 B ABI (`version=2`, `tasks[]`, `releases[]`) and public TT API. 009 uses a separate `/timpani_data` object with its own `magic/abi_version/abi_size/instance_id/publication_generation/schedule_generation`; dispatch/signal/wait is allowed only after pair validation with the stable 011 generation. Require 011 stable → 009 valid → Pipeline enable, exact-size mapping, per-object ACL/unmap/retire, 009-only skew with no 011 TT impact, and fail-closed 011 mismatch. RT paths use atomic pair checks only. | M | 0/1/2 | REQ-011 F-037/038/041 |

### 5.3 Offline Scheduling (`Timpani-O`)

| ID | Requirement | Priority | Phase | Rationale / Source |
|:---|:---|:-:|:---:|:---|
| **REQ-DD-009** | **Placement Synthesis by Execution Layer**: O SHALL apply existing TT/CBS placement rules to each Task and validate DAG ordering (SHALL). In Phase 0, apply the ordering key `(topo_rank, deadline_us, workload_id, task_id)`, per-occurrence predecessor-completion-based `min_start(k) = max(frame_start(k), max_placed_l1_pred_end(k))`, and per-occurrence validation of `offset(succ, k) >= offset(pred, k) + duration(pred, k)` to `L1 → L1` slot placement, thereby guaranteeing predecessor completion within each matching activation ordinal `k` even when `period < H` (non-DAG Tasks retain existing DM). For a CBS-only Pipeline, guarantee `hyperperiod_us > 0` using the LCM of CBS periods. Phase 1 includes TT Window and CBS Gap/interference in `E2E` analysis. Runtime migration shall not be permitted. | M | 0/1 | DDR-004, DDR-007, 008 |
| **REQ-DD-010** | **E2E Deadline Guarantee and Measurement**: O SHALL sum L1 TT wait/slot delay and L2 CBS Gap/budget delay according to the layer along each DAG path, and SHALL reject the schedule if worst-case `E2E` exceeds the declared value. | M | 1 | SRS-000 REQ-DD-001 |

### 5.4 Fault and Monitoring

| ID | Requirement | Priority | Phase | Rationale / Source |
|:---|:---|:-:|:---:|:---|
| **REQ-DD-011** | **Input Timeout and Cascading-Delay Prevention**: If `ALL` is not satisfied by Window expiry, the applicable chain instance SHALL be `SKIP`ped to prevent cascading delay (SHALL). A Sink/Fallback Task SHALL be able to apply a valid-output retention strategy under its own TT or CBS execution rule; 009 shall not fix a Sink to a particular class. | M | 2 | E-DD-02 |
| **REQ-DD-012** | **Root-Cause Task Fault Reporting**: On an input-missing timeout, only the first incomplete predecessor Task SHALL be identified and reported (`FaultInfo`) as a `DATA_TIMEOUT` Fault, without duplicate cascading reports from downstream Tasks (SHALL). The reporting condition shall follow the threshold (`current_limit`) policy in [DDR-012](DDR-012-fault-management.md). | M | 2 | [DDR-012](DDR-012-fault-management.md), E-DD-02 |
| **REQ-DD-014** | **Safe Pipeline-State Initialization (abnormal cases)**: On update failure/rollback, `STOP/RESTART`, or daemon restart, reset the independent 009 ready/token state and `data_header.publication_guard` active/pending state, and invalidate/recreate the binding between 011 generation and 009 `schedule_generation`. Old-generation 009 state or 011 release must not wake a Successor or revive a removed Pipeline. | M | 2 | E-DD-03, [REQ-011](REQ-011-runtime-table-update.md) Phase 2 |

### 5.5 Integration with Runtime Schedule Table Updates

> This requirement applies in a later phase (Phase 1) when the runtime updates (`UPD-REPLACE / ADD / REMOVE / CLEAR`) defined by [REQ-011](REQ-011-runtime-table-update.md) apply to a **table containing a Pipeline**. Phase 0 does not perform runtime updates on a Pipeline-containing table (§1.5.2); the update procedure itself follows [REQ-011](REQ-011-runtime-table-update.md).

| ID | Requirement | Priority | Phase | Rationale / Source |
|:---|:---|:-:|:---:|:---|
| **REQ-DD-016** | **Successful-Update Pipeline Consistency**: ① Transition common DAG metadata and the TT/CBS execution representation at the same application boundary. ② Initialize ready/dispatch state so a previous-generation signal does not wake the new generation. ③ Complete or safely terminate the chain instance so it does not cross the application boundary. ④ Reject a candidate that references a Task being removed. ⑤ Preserve TT slots, CBS budgets, and dependency state for unrelated Pipelines. | M | 1 | UC-DD-04, E-DD-01 |

### 5.6 Verification

| ID | Requirement | Priority | Phase | Rationale / Source |
|:---|:---|:-:|:---:|:---|
| **REQ-DD-013** | **Phased Verification of the Sensor-Fusion PoC**: The acceptance criteria for each implementation phase (§7) SHALL be verified by measurement (SHALL). Phase 0 verifies a same-period (`100ms`) basic chain and the SRS-009 `BM-DD-P0-01` through `07` boundary matrix. Upon completion of all phases, execution-order guarantee, `E2E deadline` satisfaction, and missing-input `SKIP` isolation SHALL be verified in a Harmonic-period camera (`50ms`) + lidar (`100ms`) → sensor fusion (`ALL`) → decision → control chain. | M | 0/1/2 | [SRS-000](SRS-000-timpani-system.md) REQ-DD-001, §7 |

---

## 6. Constraints and Assumptions

### 6.1 Constraints

| ID | Constraint | Source |
|:---|:---|:---|
| **CON-DD-01** | A build environment with Linux 6.12+ supporting `sched_ext` (`SCX_OPS_SWITCH_PARTIAL`), `PREEMPT_RT`, cgroup v2, an Isolated CPU environment, and `protoc >= 3.15` for `proto3 optional` support | [SRS-000](SRS-000-timpani-system.md) REQ-ENV-001..003 |
| **CON-DD-02** | Follow Partitioned Scheduling. A Task follows the existing TT Harmonic/slot or CBS admission rules of its input execution layer, and its DAG role does not change its layer or CPU. CPU changes are permitted only when a new table is applied | DDR-004/007/008 |
| **CON-DD-03** | Pullpiri supplies execution-layer and timing information; only O generates and validates the DAG and per-layer TT/CBS representation; N does not recalculate schedulability | DDR-002, REQ-011 CON-03 |
| **CON-DD-04** | Prohibit dynamic allocation, blocking IPC/gRPC, data-file/network I/O, **`shm_open`/`fstat`/`close` VFS/fd system calls**, and unordered containers (`std::unordered_map`) within the RT critical path (`Timer Master` loop, `libttsched` `release_source`/`signal_ready`/`wait_data`/`current_job_token` paths, and `kernel` BPF callbacks). SHM-size `fstat()` validation is performed only once in non-RT `ttsched_init()`; RT paths use only userspace atomic loads/CAS and `futex` | Repository engineering constraints, [DDR-005](DDR-005-sched-ext-bpf-scheduler.md) |
| **CON-DD-05** | Before implementation begins, obtain explicit Project Leader approval for interface (`.proto`) schema changes, `/timpani_ttsched` SHM layout changes, external dependencies, or addition of a new public API (see the approval items in §9) | Repository engineering constraints, [REQ-011](REQ-011-runtime-table-update.md) CON-05, CON-06 |
| **CON-DD-06** | Do not delete or rename existing public methods of `TimerMaster`, `BpfLoader`, `TaskRegistry`, `FaultMonitor`, or `GlobalScheduler` | Repository engineering constraints, [REQ-011](REQ-011-runtime-table-update.md) CON-07 |
| **CON-DD-07** | `O_RDWR` permission and writer/reader ACLs for 008 `/timpani_evt`, 011 `/timpani_ttsched`, and 009 `/timpani_data` are independent. 009 `O_RDWR` grants no write permission for 008 Event or 011 TT state. Malicious corruption isolation inside one writer group is not guaranteed. | LLD-009 §2.4, deployment trust boundary |

### 6.2 Assumptions

Phase 0 uses a fixed `Epoch`/`Hyperperiod` test table and the existing isolated-CPU configuration of the node. The prior-approval, public-method-preservation, and RT critical-path constraints in §6.1 apply regardless of phase.

| ID | Assumption |
|:---|:---|
| **ASM-DD-01** | For SHM name-lookup compatibility, every Pipeline Task has a **node-unique `1..15`-byte ASCII `task_id`** (matching `prctl(PR_SET_NAME)`) and an existing `TemporalClass`; only N applies the kernel policy. A DAG role is not a reason to change class. |
| **ASM-DD-02** | Payload storage is application-owned; the Producer writes the complete final content of the token-addressed payload and performs any required visibility barrier before calling `ttsched_signal_ready(token)`. After obtaining the same token through `wait_data(token)`/TT dispatch, the Consumer reads the payload and shall not reuse it until processing is complete. The Producer shall not overwrite the same slot before confirming, by application contract, that the corresponding dispatch and processing at all immediate Successors have completed. To fit the Phase 0 PoC assumption of at most one pending item, use at least two token slots; payload location, size, and ownership/ack mechanism are not owned or validated by the 009 SHM/API. |
| **ASM-DD-03** | In normal Phase 0 startup, 011 `/timpani_ttsched` and 009 `/timpani_data` publish in the fixed pair order and all clients attach before first activation except explicitly tested pre-publish/late-attach cases. Assume cooperative operation and `wake_delay < Source_period`. L2 CBS tests require positive budget/period, `SCX_OPS_ENQ_LAST`/replenisher baseline and record PR #87/#84/#53 risks. PR #87 DeadlineMonitor is 008 Event-only and supplies no 009 chain deadline claim. |
| **ASM-DD-04** | CPU placement is determined statically by the Task's existing TT/CBS policy and the O table, with no migration during execution. |

---

## 7. Acceptance Criteria (Requirements Level)

### 7.1 Current Acceptance Criteria — Phase 0

If all of the following are satisfied under the test conditions in §1.5, **Phase 0 alone** is considered complete. [SRS-009](SRS-009-data-driven-workload.md) refines these into test inputs, observation points, and pass criteria. Actual execution in the target environment shall be verified, but this shall not be interpreted as proving `Activation Window` guarantees or Fail-Safe isolation.

| ID | Phase 0 Acceptance Criterion | Verification Target |
|:---|:---|:---|
| **AC-DD-P0-01** | When each Task in the same graph is declared as L1 or L2, a Successor executes only after `ALL` ready is produced when all predecessors present the same active job token (in cooperative execution), with L1 obeying the TT gate and L2 the CBS gate. There are `0` token-consistency, `ALL`-ordering, or dispatch-ordering violations on mixed L1/L2 connections. *(Note: `Data-Ready` is not a payload transport or payload byte-integrity guarantee; payload generation/overwrite checks belong to the PoC application precondition diagnostic `BM-DD-P0-04`, not this TIMPANI system AC.)* | REQ-DD-001, 002, 004, 005, 007, 008, 013 |
| **AC-DD-P0-02** | For valid partial completion, exactly the completed predecessor bit(s) are recorded; the ready sequence, dispatch, and wake remain unchanged and the Successor executes `0` times. For a later outgoing edge invalid before the first CAS, a duplicate/stale/future token, an unconsumed Source activation (`EAGAIN`), or an L1 Successor pending overflow (`EOVERFLOW`), the rejected call leaves the complete affected fan-out unchanged, and the Successor still executes `0` times regardless of Task class. A Source process crash after CAS begins is not a Phase 0 atomicity acceptance target; if it occurs, record that chain run as failed and subject to reinitialization. | REQ-DD-004, 005, 013 |
| **AC-DD-P0-03** | With a missing/skewed/retired 009 object or an 011↔009 generation mismatch, Pipeline wait/signal/release performs zero work and returns `ESTALE/ENOTSUP/EINVAL`. A 009-only failure has zero regression on ordinary 011 TT; invalid 011 yields zero TT and 009 dispatch. Host/target tests cover exact 011 1296 B ABI, independent 009 mapping, intermediate pair publication, retirement/late attach, and ACL separation. | REQ-DD-004, 015, 013 |
| **AC-DD-P0-04** | Reject in advance an invalid DAG, duplicate incoming predecessor-bit assignment, mismatch between `required_mask` and incoming edges, or a TT/CBS representation, CPU, or capacity limit violation, while preserving existing state. | REQ-DD-001, 002 |
| **AC-DD-P0-05** | Mixing L1/L2 Tasks in the same Pipeline does not regress either Task's existing TT/CBS behavior, and there is no regression in normal 011 TT updates. | REQ-DD-002, 008, 009, 015, 013 |
| **AC-DD-P0-06** | The same input produces the same DAG and per-layer placement regardless of input order, and no prohibited operation occurs on the RT path. | REQ-DD-007, 008, 009, CON-DD-04 |

### 7.2 Full-Objective Acceptance Criteria — For Subsequent-Phase Traceability

The `AC-DD-01` through `AC-DD-07` criteria below are objectives for the complete feature, including Phase 1/2, and **are not Phase 0 completion gates**. Activate and verify each criterion when the applicable phase begins.

| ID | Acceptance Criterion | Phase | Verification Target |
|:---|:---|:---:|:---|
| **AC-DD-01** | In a Harmonic multi-period mixed L1/L2 chain, guarantee one execution per `ALL` and satisfy the TT Window/slot and CBS budget/Gap. | Phase 1 | REQ-DD-005, 006, 009, 013 |
| **AC-DD-02** | In a mixed DAG, Source-to-Sink `E2E` is within the declared value when TT slot/Window delays and CBS Gap/budget delays are summed. | Phase 1 | REQ-DD-010, 013 |
| **AC-DD-03** | Candidates with Non-harmonic periods (`33ms` + `100ms`), an exceeded `E2E deadline`, an FFI violation (`SafetyCritical` → `NonSafety`), or an update that references a removal target as a predecessor are all rejected with a reason before activation. | Phase 1 | REQ-DD-003, 009, 010, 016 |
| **AC-DD-04** | During successful runtime updates (`UPD-REPLACE / ADD / REMOVE / CLEAR`) of a Pipeline-containing table, there are `0` chain executions crossing the application boundary or triggers mixing old/new tables, and unrelated Pipelines remain undisturbed. | Phase 1 | REQ-DD-016 |
| **AC-DD-05** | At Window expiry, the chain instance is `SKIP`ped without interfering with other TT/CBS Tasks, and the Sink/Fallback retains valid output under its own execution-layer rules. | Phase 2 | REQ-DD-011, 013 |
| **AC-DD-06** | On missing input, only the first incomplete predecessor Task is identified and reported as `DATA_TIMEOUT`, with no duplicate cascading reports by downstream tasks. | Phase 2 | REQ-DD-012, 013 |
| **AC-DD-07** | Immediately after runtime-update activation failure or rollback, recovery `STOP`/`RESTART`, or `Timpani-N` restart, there are `0` erroneous wakeups caused by residual state and recovery-`STOP` target Tasks are not re-fired. | Phase 2 | REQ-DD-014 |

---

## 8. Traceability

### 8.1 Upstream Traceability

| REQ-009 Group | SRS-000 | Related DDR / REQ |
|:---|:---|:---|
| §5.1 Pipeline Model | `REQ-DD-001`, `REQ-NFR-002` | [DDR-001](DDR-001-workload-model.md), [DDR-002](DDR-002-scheduling-architecture.md), [REQ-011](REQ-011-runtime-table-update.md) |
| §5.2 Activation and Runtime Enforcement | `REQ-DD-001`, `REQ-FUN-007`, `REQ-NFR-001`, `REQ-NFR-003` | [DDR-002](DDR-002-scheduling-architecture.md), [DDR-005](DDR-005-sched-ext-bpf-scheduler.md), [DDR-006](DDR-006-communication-architecture.md), [DDR-011](DDR-011-runtime-table-update.md) |
| §5.3 Offline Scheduling | `REQ-DD-001`, `REQ-FUN-013` | [DDR-004](DDR-004-resource-allocation.md), [DDR-007](DDR-007-tt-cbs-integrated-scheduling.md) |
| §5.4 Fault and Monitoring | `REQ-FUN-014`, `REQ-FUN-015` | [DDR-003](DDR-003-interface-protocol.md), [DDR-012](DDR-012-fault-management.md), [REQ-011](REQ-011-runtime-table-update.md) |
| §5.5 Integration with Runtime Table Updates | `REQ-FUN-012`, `REQ-DD-001` | [REQ-011](REQ-011-runtime-table-update.md), [DDR-011](DDR-011-runtime-table-update.md) |

### 8.2 Downstream Traceability — Phase 0 Baseline for Follow-On Documents

The traceability targets for the current revision are **the Phase 0 applicability in §1.5.3 and `AC-DD-P0-01` through `06` in §7.1**. The complete requirement ID set in §5 (`REQ-DD-001` through `016`) remains as the final objective list, while Phase 1/2-only items (`003`, `006`, `010`, `011`, `012`, `014`, `016`) and the later portions of multi-phase items remain only in the deferral list and are not expanded into current active design or implementation work.

| Document | Phase 0 Authoring Baseline |
|:---|:---|
| **[SRS-009](SRS-009-data-driven-workload.md)** | Activate only the Phase 0 applicability in §1.5.3 and `AC-DD-P0-01` through `06`, and refine the functional, non-functional, and acceptance criteria. Concurrent specification of Phase 1/2 items is not required. |
| **[HLD-009](HLD-009-data-driven-workload.md)** | Define the SHM `ALL` readiness condition independent of execution layer, the L1 TT/L2 CBS adapter boundary, and RT/non-RT responsibilities. |
| **[DDR-009](DDR-009-data-driven-workload.md)** | Record common SHM/futex, single `CAS`, execution-class independence, and per-layer dispatch decisions. |
| **[LLD-009](LLD-009-data-driven-workload.md)** | Detail common DAG metadata, TT/CBS execution adapters, and mixed-layer tests. |
| **`PLAN-009`** *(to be written)* | Decompose only Phase 0 implementation and unit/integration-verification work (`WP-0` through `WP-5`) into an execution plan and link it to active requirements and test cases. Do not link Phase 1/2 work as a prerequisite. |

Traceability is **REQ-009 (Phase 0 applicable portion) → SRS-009 → HLD-009 / DDR-009 / LLD-009 → `PLAN-009` (to be written) and tests**. Each follow-on document SHALL state the applicable phase (`Phase 0`) (SHALL). When Phase 1/2 begins, activate the applicable deferred items and extend the traceability matrix.

---

## 9. Prior Approvals and Subsequent-Phase Decision Items

The following are decision items to be resolved or approved across all phases. **Phase 0 follow-on documents resolve only the `Phase 0` portion of the table**; finalizing Phase 1/2 items in advance is not a prerequisite for starting Phase 0. **(Approval pending)** means explicit Project Leader approval is still required before incorporation into code or schema (CON-DD-05).

| Resolution Phase | Item | Current Disposition |
|:---|:---|:---|
| **Phase 0** | OI-DD-01, OI-DD-02, OI-DD-03 | Task-class explicit-over-inherit rule, same-workload `TaskReference`, hash-pair common DAG metadata, SHM/API, L1/L2 adapters, and mixed-combination tests |
| **Phase 1** | OI-DD-04, OI-DD-05, OI-DD-06 | Per-layer Window/budget and mixed-DAG `E2E`, and Pipeline updates |
| **Phase 2** | OI-DD-07, OI-DD-08 | `DATA_TIMEOUT` and layer-common recovery-state initialization |

| ID | Open / Approval Item | Related Requirements |
|:---|:---|:---|
| **OI-DD-01** | Phase 0 Task interface: `TaskInfo.temporal_class` is `optional` (`protoc >= 3.15`); an explicit value takes precedence, and only an absent value inherits `SchedInfo.temporal_class`. Explicit `TEMPORAL_PERIODIC = 0` selects L1 and supersedes the 008 P2 placeholder `0 = inherit` (aligned in `DDR-001`/`004`/`007` and `LLD-008`). Preserve `TaskInfo.min_inter_arrival_us = 11`, use field 12 for `TaskInfo.temporal_class`, field 13 for `predecessors`, and `HierarchicalScheduleTable.pipeline_tasks = 6`. Represent `predecessors` as same-workload `TaskReference(workload_id, task_id)` (`task_id` ↔ `TaskInfo.name` 1:1, node-unique `1..15`B ASCII, reject duplicate predecessors). Separate execution representation from common DAG metadata (`(workload_id_hash, task_id_hash)`), keep `ExecutionModel.DATA_FLOW = 2` unused/rejected (`EINVAL`), support only `ALL`, and defer `E2E` to Phase 1 `OI-DD-05` **(Approved — 2026-12-02 Project Leader Phase 0 design approval)** | REQ-DD-001, 002, CON-DD-05 |
| **OI-DD-02** | **009 independent SHM/API ABI (separate reapproval required)**: Leave the 011 1296 B ABI unchanged and approve the 009 `/timpani_data` header+Pipeline layout, independent mapping/API namespace, 011 `schedule_generation` binding, pair publication/retirement, exact ABI/ACL/errno contract. Replace and re-review the 2026-12-02 011 backward-extension approval with this independent-object decision. | REQ-DD-001, 005, 007, 015, CON-DD-05, CON-DD-07 |
| **OI-DD-03** | Phase 0 execution uses the DDR-011 resident RT thread without changing 011 ABI. L1 validates the 011 slot and 011/009 pair, publishes release/deadline in 011, then wakes the 009 dispatch counter. L2 wakes from 009 ALL and follows existing CBS gating. Same-Task 008 Event/009 Data-Ready mixing is forbidden. 008 PR #87 Event DeadlineMonitor does not cover 009; common TT/EVT/DAG deadline policy remains #59, and TT/CBS isolation depends on 008 risk disposition (#53/#84/#82/#86). | REQ-DD-004, 008, 009, 013, 015 |
| **OI-DD-04** | Synchronize the common `Activation Window` with the per-layer slot/budget gate **(Interface approval)** | REQ-DD-006, 009, CON-DD-05 |
| **OI-DD-05** | `E2E Feasibility` formula and multi-path selection for summing TT/CBS delays in a mixed L1/L2 DAG | REQ-DD-009, 010 |
| **OI-DD-06** | In a Pipeline-containing table update, conditions for completing or safely terminating L1/L2 chain instances; common-metadata transition conditions; SHM version management; and, for Phase 1 cross-workload references, collision resolution for SHM identification of the same `task_id` in different workloads | REQ-DD-001, 015, 016 |
| **OI-DD-07** | `FaultType.DATA_TIMEOUT` protocol extension; identification of the first root-cause predecessor Task; suppression of cascading reports; and integration with `current_limit` **(Approval if interface changes)** | REQ-DD-011, 012, CON-DD-05 |
| **OI-DD-08** | Boundary for safe initialization of Pipeline state on runtime-update activation failure or rollback, recovery `STOP`/`RESTART`, or daemon restart (linked to [REQ-011](REQ-011-runtime-table-update.md) Phase 2) | REQ-DD-014 |

---

## 10. Reference Documents

- [SRS-000-timpani-system.md](SRS-000-timpani-system.md) — System requirements baseline (`REQ-DD-001`, `REQ-FUN-012`)
- [DDR-001-workload-model.md](DDR-001-workload-model.md) — Workload classification (L1–L4) and the Pipeline concept
- [DDR-002-scheduling-architecture.md](DDR-002-scheduling-architecture.md) — Hierarchical scheduling architecture and `Timer Master`
- [DDR-003-interface-protocol.md](DDR-003-interface-protocol.md) — `Timpani-O` ↔ `Timpani-N` and fault-reporting interfaces
- [DDR-004-resource-allocation.md](DDR-004-resource-allocation.md) — Partitioned CPU allocation and Harmonic-period constraints
- [DDR-005-sched-ext-bpf-scheduler.md](DDR-005-sched-ext-bpf-scheduler.md) — `scx_timpani` BPF scheduler and `/timpani_ttsched` integration
- [DDR-006-communication-architecture.md](DDR-006-communication-architecture.md) — Communication architecture and RT critical-path constraints
- [DDR-007-tt-cbs-integrated-scheduling.md](DDR-007-tt-cbs-integrated-scheduling.md) — Integrated TT/CBS scheduling and `Hyperperiod`
- [REQ-011-runtime-table-update.md](REQ-011-runtime-table-update.md) — Runtime Schedule Table update requirements specification (Phase 0 baseline)
- [DDR-011-runtime-table-update.md](DDR-011-runtime-table-update.md) — Phase 0 design decisions for runtime Schedule Table updates (`D-P0-01` through `D-P0-08`)
- [DDR-012-fault-management.md](DDR-012-fault-management.md) — Fault management and the `FaultAction` recovery policy
