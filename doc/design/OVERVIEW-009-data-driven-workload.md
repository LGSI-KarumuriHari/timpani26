<!--
SPDX-FileCopyrightText: Copyright 2026 LG Electronics Inc.
SPDX-License-Identifier: MIT
-->

# OVERVIEW-009: Data-Driven Workload Support Overview

| Item | Details |
|:--|:--|
| Purpose | Explain at a glance what problem Data-Driven Workload solves, how it works, and what Phase 0 supports |
| Audience | Architecture, scheduler, application, and verification personnel |
| Baseline | The `REQ`/`SRS`/`DDR`/`HLD`/`LLD-009` Phase 0 design and the related 008·011 documents, updated on 2026-12-09 to use a 009-specific shared-memory object |
| Status | **Phase 0 Design Direction Retained** — the execution-layer and DAG principles continue to use the existing approval baseline. However, `OI-DD-02` changed from extending the 011 shared-memory object to using a 009-specific SHM, so that SHM design requires separate approval before implementation |

> **One-Sentence Summary:** Once all required predecessor work completes, a successor Task becomes an **execution candidate**, while the Task's original **L1(TT) or L2(CBS) scheduler rules** determine actual CPU execution. `Data-Ready` coordinates data dependencies and execution ordering; it is not a payload transport or payload byte-integrity guarantee.

| Key Question | Summary Answer |
|:--|:--|
| **Why is it needed?** | With fixed-time wakeups alone, an early predecessor leaves time unused, while a late predecessor can allow the next Task to run on incomplete data |
| **What changes?** | Predecessor completion is recorded separately as `Data-Ready`, while the existing TT/CBS schedulers still make the final execution decision. Per-Task layers, L1 placement, waiting rules, and state storage are clarified, while 008 Event and 011 TT state remain in their own shared-memory objects ([§2 Detailed Comparison](#2-what-changes-from-the-existing-design-conflicts-vs-supplements)) |
| **How much is supported now?** | The current baseline is **Phase 0** (single-node, fixed-table, mixed L1/L2 basic `ALL` chains). Time windows (`Window`), quantitative `E2E`, runtime updates, and fault recovery are staged in Phase 1/2 |

> This document is an introductory summary of the 009 design chain. Detailed protocol fields, shared-memory layouts, state machines, and test criteria are governed by the normative documents in [§8 Detailed Document Guide](#8-detailed-document-guide).

---

## Key Terms

| Term | Meaning in This Document |
|:--|:--|
| **DAG** | An acyclic graph representing predecessor-to-successor data dependencies among Tasks |
| **Source / Successor / Sink** | A starting Task / a downstream Task waiting on predecessors / the final Task in a chain |
| **`Data-Ready` / `ALL`** | The state in which all required direct predecessors have completed for the same execution cycle |
| **Execution Candidate vs. Execution Permission** | Satisfying data dependencies (`Data-Ready`) vs. the scheduler permitting actual CPU execution (`Dispatch`) |
| **L1(TT) / L2(CBS)** | Periodic layer executing in reserved time slots / sporadic layer controlled by CPU budget and replenishment rules |
| **TIMPANI-O / N / App** | Graph validation & placement (O) / plan enforcement (N) / actual data publication & completion signaling (Application) |

---

## 1. What Problem Does It Solve?

Workloads such as `Camera & Lidar Acquisition → Sensor Fusion → Collision Decision → Control` form a data pipeline where each stage depends on results from earlier stages.

Driving such a pipeline with fixed timing (Time-Triggered) alone creates two limitations:

- **Unnecessary delay:** When an earlier stage finishes early, the next stage still waits idly until its next reserved time.
- **Premature execution:** When an earlier stage runs late, a successor waking at its fixed slot can read incomplete data.

Data-Driven Workload addresses these constraints according to each Task's execution layer by **making a successor Task an execution candidate only after all required predecessor data is ready**, while delegating actual CPU execution to its existing **L1(TT) or L2(CBS)** rules:

- **Readiness and order protection (both L1 and L2):** A successor Task never executes before every direct predecessor completes, eliminating premature execution on incomplete data when an earlier stage runs late.
- **Layer-specific timing behavior:** An **L1(TT) successor** still waits for its reserved TT slot even when predecessors finish early (preserving TT slot determinism and omitting execution only when data is not ready). An **L2(CBS) successor** becomes Runnable immediately upon `ALL` completion under its existing CBS budget, CPU, and Gap rules, so early predecessor completion can reduce waiting delay for CBS stages.
- **Preserved scheduling rules and data boundary:** Graph roles (`Source`/`Successor`) do not change a Task's L1/L2 layer, `Data-Ready` never bypasses TT slots or CBS budgets, and payload storage, transfer, and ownership remain the application's responsibility.

---

## 2. What Changes from the Existing Design? (Conflicts vs. Supplements)

Rather than rebuilding TIMPANI (`001`, `004`, `007`, `008`, `011`) from scratch, 009 **explicitly overrides only the assumptions that conflict with data pipelines (Conflicts / Overrides)** while **building additively on top of everything else (Supplements / Extensions)**. All items below are ordered from **highest to lowest importance and change volatility (1 → 7)**.

### Change Ranking at a Glance (Highest Importance & Volatility First)

| Rank | Type | Importance / Volatility | Area | Key Change vs. Existing Design |
|:-:|:--|:--:|:--|:--|
| **1** | **Conflict / Override** | Critical / High | Workload & Task classification (`001`, `007`, `008`) | Replaces single-layer-per-workload assumption with per-task L1/L2 mixing inside one chain; supersedes `0 = inherit` with `explicit 0 = L1, absent = inherit` |
| **2** | **Conflict / Override** | Critical / High | Runtime updates & state-storage location (`011`·`009`) | Rejects Pipeline-bearing runtime updates in Phase 0 and manages Pipeline state in a 009-specific SHM instead of appending it to 011 SHM |
| **3** | **Conflict / Override** | High / High | L1 slot ordering & `DATA_FLOW` model (`004`, `007`) | Replaces pure Deadline-Monotonic (DM) order on L1→L1 edges with per-occurrence DAG predecessor-after placement; fixes `DATA_FLOW` as unused/rejected in Phase 0 |
| **4** | **Conflict / Override** | High / Medium–High | L1 waiting, wakeups & permissions (`libttsched`, `Timer Master`) | An L1 successor still waits for its TT slot even when `Data-Ready` is present. A Producer that forwards completion needs 009-SHM write permission; only a terminal Consumer that never signals a successor may remain read-only |
| **5** | **Supplement / Extension** | High / Medium | Shared memory & application API | Stores 008 Event state in `/timpani_evt`, 011 TT state in `/timpani_ttsched`, and 009 Pipeline readiness in a separate `/timpani_data` (working name), leaving the 011 API and layout unchanged |
| **6** | **Supplement / Extension** | Medium / Low–Medium | Offline planning (`Timpani-O`) | Adds DAG validation with failure rollback, separates common dependency metadata from TT/CBS configs, and computes positive hyperperiods for CBS-only chains |
| **7** | **Supplement / Extension** | Medium / Low | Kernel scheduler (`scx_timpani`) & `008` Event boundary | Reuses kernel BPF TT/CBS paths with zero code changes; keeps `008` Event queues and `009` Data-Ready mutually exclusive per L2 Task in Phase 0 |

### 2.1 Parts That Conflict with and Override the Existing Design (Ranks 1–4)

Keeping these prior rules unchanged would make mixed pipelines impossible or introduce deadlocks and premature executions; 009 therefore explicitly supersedes them.

1. **[Rank 1] Single-Layer Workload Assumption → Per-Task L1/L2 Mixing & Replacing `0 = inherit`**
   - **Existing → 009 Change:** Prior designs assumed all Tasks in one workload share one temporal layer (all L1 or all L2), and `008`'s reserved placeholder treated Task class value `0` as "inherit workload default." 009 allows per-task optional overrides so L1(TT) and L2(CBS) Tasks can coexist inside one pipeline: an **explicit `0` (Periodic) selects L1**, while **only an absent field** inherits the workload default.
   - **Why 009 changes it:** Real sensor-fusion pipelines mix periodic sensing/control (L1 TT) with variable-cost processing (L2 CBS). If `0` meant "inherit," there would be no way to mark an L1 Task inside an L2-default workload.

2. **[Rank 2] Pipeline Update Restriction & Separate 008/011/009 State Ownership**
   - **Existing → 009 Change:** 011 `/timpani_ttsched` continues to hold TT-slot and TT-deadline information. 009 DAG readiness is not appended there; it is stored in a separate `/timpani_data` object. Startup first finalizes the 011 TT plan, then validates the 009 Pipeline state. A Pipeline Task may run only after the two objects are confirmed to reference the same schedule generation. Phase 0 rejects runtime updates that contain a Pipeline.
   - **Why 009 changes it:** Combining different features' state in one SHM couples the 011 legacy application ABI, permissions, and restart procedure to 009. Separate SHM ownership keeps each lifecycle independent and allows execution to fail closed when the 011 and 009 generations do not match.

3. **[Rank 3] Pure Deadline-Monotonic (DM) L1 Placement → Per-Occurrence DAG Ordering & Unused `DATA_FLOW`**
   - **Existing → 009 Change:** `Timpani-O` previously ordered all L1 TT slots purely by shortest deadline (DM), and the protocol enum contained an `ExecutionModel.DATA_FLOW` entry that looked like a separate scheduling layer. 009 orders L1→L1 edges by **DAG topological rank and places each successor occurrence after the matching predecessor occurrence completes** (leaving non-DAG L1 Tasks in pure DM order), and fixes `DATA_FLOW` as unused/rejected in Phase 0.
   - **Why 009 changes it:** Pure DM ordering can schedule a downstream L1 slot earlier than its predecessor in the same period, making same-period delivery impossible. Treating `DATA_FLOW` as a separate scheduling layer would break existing L1 TT and L2 CBS timing guarantees instead of reusing them.

4. **[Rank 4] Unconditional Periodic Waits → Readiness Checks & Role-Based Permissions**
   - **Existing → 009 Change:** L1 Sources and Successors wait without losing their required release point, and an L1 Successor wakes in its TT slot only when all predecessor data is ready. A Source or intermediate Producer that writes completion to 009 SHM needs write permission. A terminal Consumer that never signals another stage may use read-only access. Therefore, a Successor is not automatically classified as read-only.
   - **Why 009 changes it:** An unready L1 Task must not be woken, while an intermediate Task must still be able to publish its completion downstream. Assigning permissions by Task role avoids both unnecessary write authority and an architecture that cannot propagate completion through the chain.

### 2.2 Parts That Preserve and Supplement the Existing Design (Ranks 5–7)

These areas keep existing contracts intact and either extend them additively or reuse them directly.

5. **[Rank 5] 009-Specific Data-Driven SHM and Pipeline APIs**
   - **Existing → 009 Supplement:** The three state domains are kept separate: 008 Event state in `/timpani_evt`, 011 TT-slot state in `/timpani_ttsched`, and 009 predecessor completion and execution-sequence state in `/timpani_data` (working name). A 009 client validates the 011 and 009 mappings independently and proceeds only when both point to the same schedule generation.
   - **Why 009 supplements it:** 009 can add the readiness state it needs without changing the 008 and 011 ABIs or application APIs. A fault in `/timpani_data` also has a narrower failure boundary, so ordinary TT work can remain on the existing 011 path.

6. **[Rank 6] DAG Validation, Separated Common Metadata & CBS-Only Hyperperiod in `Timpani-O`**
   - **Existing → 009 Supplement:** Adds upfront DAG validation (rejecting cycles, self-references, and duplicate predecessors) with safe rollback on failure, emits dependency metadata separately from TT/CBS execution configs, and computes a positive hyperperiod (LCM of CBS periods) even for CBS-only pipelines.
   - **Why 009 supplements it:** Blocks invalid graphs before they ever reach real-time nodes and keeps `Timpani-N` focused on fast enforcement without recalculating DAGs or schedulability.

7. **[Rank 7] Zero-Change Kernel BPF (`scx_timpani`) Reuse & `008` Event Boundary**
   - **Existing → 009 Supplement:** Adds zero Data-Driven queues or dependency logic to kernel BPF (`scx_timpani`), reusing existing L1 TT and L2 CBS dispatch paths unchanged. In Phase 0, `008` Event queues and `009` Data-Ready waits are simply kept separate per L2 Task (unified in Phase 1).
   - **Why 009 keeps it unchanged:** Linux `sched_ext` BPF cannot directly wake sleeping threads and application containers must not require `CAP_BPF`. Handling readiness and wakeups in userspace SHM while letting BPF focus strictly on proven TT/CBS execution is the safest path with zero scheduler regression risk.

---

## 3. Core Principle: Separating `Data-Ready` from `Dispatch`

| Activation Model | When a Task Becomes a Candidate | What Grants Final Execution |
|:--|:--|:--|
| **Time-Triggered** | Reserved periodic time | L1 TT slot |
| **Event-Triggered (`008`)** | External event arrival | L2 CBS budget, CPU, and Gap |
| **Data-Triggered (`009`)** | All direct predecessors complete (`ALL`) | The Task's original L1 TT or L2 CBS rules |

### Representative Example: Camera + Lidar Sensor Fusion

```mermaid
flowchart LR
    CAM["Camera<br/>Source"] -->|"Complete"| FUSION["Sensor Fusion<br/>Successor"]
    LIDAR["Lidar<br/>Source"] -->|"Complete"| FUSION
    FUSION -->|"Complete"| PLAN["Collision Decision<br/>Successor / Sink"]
```

- When only the camera completes, sensor fusion continues waiting for lidar.
- Once both camera and lidar complete in the same execution cycle, sensor fusion becomes an **execution candidate**.
- If sensor fusion is L1, it runs in its next allowed TT slot; if L2, it runs under CBS budget and Gap rules.
- When sensor fusion finishes and signals completion, collision decision follows the same rule.

Phase 0 uses **`ALL`** (all direct predecessors required) as its sole trigger mode; `ANY` is reserved for future extension.

### Avoiding Time-Concept Confusion

| Term | Meaning |
|:--|:--|
| **Hyperperiod** | Repeating base period of the L1(TT) slot schedule |
| **Activation Window** | Allowed execution time interval for a Task (Phase 1 onward) |
| **Application Boundary** | Boundary instant where a runtime table update switches from old to new table ([DDR-011](DDR-011-runtime-table-update.md)) |
| **E2E deadline** | Total allowed latency from chain start (Source) to final completion (Sink) (Phase 1 onward) |

---

## 4. Phases (Phase 0 / 1 / 2) and Component Responsibilities

To manage complexity, Data-Driven support is staged across three phases:

| Phase | Core Objective | Key Scope |
|:--|:--|:--|
| **Phase 0 (Current Baseline)** | **Basic chain operation** | Single-node, fixed-table mixed L1/L2 `ALL` chains (`TT→TT`, `TT→CBS`, `CBS→TT`, `CBS→CBS`), pre-rejection of invalid graphs/signals, zero regression on existing TT/CBS and `011` ordinary TT updates |
| **Phase 1** | **Timing, periods & updates** | `Activation Window`, Harmonic multi-period chains, quantitative mixed-DAG `E2E`, runtime updates of Pipeline-containing tables, multi-sink completion ack, and `008` Event/Job integration |
| **Phase 2** | **Fault isolation & recovery** | Missing-input `SKIP`, root-cause `DATA_TIMEOUT`, Sink Fallback, and post-crash/restart state recovery |

### Component Responsibilities

```mermaid
flowchart LR
    P["Pullpiri / Input<br/>Declare DAG & task layers"] --> O["TIMPANI-O<br/>DAG validation & TT/CBS placement"]
    O --> N["TIMPANI-N<br/>Local checks, publication & L1 gate"]
    N --> APP["Application (libttsched)<br/>Write payload, signal & wait"]
    APP --> SCHED["Existing TT/CBS Scheduler (BPF)<br/>Final CPU dispatch"]
```

- **TIMPANI-O (Sole planner):** Rejects invalid graphs (cycles, self-references, duplicate predecessors, capacity violations) up front and deterministically generates TT slots (respecting L1 predecessor order) and CBS allocations. On failure, the committed model remains untouched.
- **TIMPANI-N (Enforcer):** Validates the plan produced by O and publishes 011 TT information and 009 Pipeline readiness information separately. Before opening an L1 execution gate, it confirms that both objects reference the same schedule generation. The 011 SHM is neither recreated nor layout-changed for 009.
- **Application (`libttsched`):** Stores result data in application-owned memory and signals completion through 009 `/timpani_data`. It reads TT-slot and deadline information from 011 `/timpani_ttsched`. Real-time paths contain no gRPC, daemon IPC, or file-system calls.
- **TT/CBS Scheduler (`scx_timpani`):** Reuses existing L1 TT and L2 CBS execution paths unchanged without adding a separate Data-Driven queue.

---

## 5. How Execution Flows Once Data Is Ready

```mermaid
sequenceDiagram
    participant CAM as Camera (Source)
    participant LIDAR as Lidar (Source)
    participant SHM as /timpani_data (009)
    participant TTSHM as /timpani_ttsched (011)
    participant FUSION as Sensor Fusion (Successor)
    participant PLAN as Collision Decision (Sink)
    participant SCHED as TT/CBS Scheduler

    CAM->>CAM: Write current-cycle result data
    CAM->>SHM: Mark camera result ready
    SHM-->>FUSION: Lidar not ready — continue waiting

    LIDAR->>LIDAR: Write current-cycle result data
    LIDAR->>SHM: Mark lidar result ready
    SHM-->>FUSION: All predecessors ready (ALL) — create one candidate
    FUSION->>TTSHM: If L1, validate 011 TT slot and deadline information
    FUSION->>SHM: Confirm 011 and 009 reference the same schedule generation
    FUSION->>SCHED: Check the L1 TT slot or L2 CBS budget and Gap
    SCHED-->>FUSION: Layer-specific execution permission
    FUSION->>FUSION: Process inputs & write result
    FUSION->>SHM: Mark fusion result ready
    SHM-->>PLAN: Create the next Task's execution candidate
```

Execution proceeds in four steps:

1. **Write data first:** A predecessor stores its result in application-owned memory. The shared-memory object carries only the “ready” state, not the payload.
2. **Signal readiness only:** After writing, the Task updates readiness in 009 `/timpani_data`. If multiple successors exist, the outgoing plan is validated first so an invalid path cannot leave partial notifications.
3. **Create one candidate after every predecessor is ready:** When all direct predecessors for the same cycle are complete, `ALL` creates one execution candidate. CPU execution is still not permitted at this point.
4. **Let the existing scheduler make the final decision:** An L1 Task executes in its TT slot; an L2 Task executes within its CBS budget and Gap constraints.

---

## 6. Core Safety Principles and Phase 0 Boundaries

### Core Safety Principles Guaranteed in Phase 0

- **Cycle Identity:** Each Source activation issues and consumes a unique cycle token (`job_token`) once, and `ALL` combines only completions from the same cycle. Duplicate, stale, and future signals are rejected without changing state.
- **Separate control signals from data completion:** A Task woken by table publication, daemon shutdown, or generation change is not mistaken for a Task whose data is ready.
- **Separate state ownership:** 008 Event, 011 TT, and 009 Data-Ready state stay in different SHM objects. A 009 fault or generation mismatch must not disturb ordinary 011 TT execution.
- **Keep the real-time path simple:** Completion signaling and waiting use no dynamic allocation, blocking lock, gRPC/IPC, or file-system call.
- **Preserve existing execution:** 009 adds only a readiness condition. Existing non-DAG TT/CBS behavior and ordinary 011 TT table updates keep their original paths.

### Explicit Phase 0 Exclusions (Not Guaranteed)

- **Payload Byte Integrity:** TIMPANI guarantees `token`, `ALL`, and `dispatch` ordering only. Payload location, format, and overwrite protection remain application contracts observed as PoC diagnostics.
- **Cooperative Execution Only:** Automatic rollback, retry, or quarantine after a Source process crashes mid-commit belongs to Phase 2 recovery.
- **No Late Attach:** Attaching mid-stream to an already active generation is explicitly rejected in Phase 0; chain-level resynchronization belongs to Phase 1/2.
- **Mixed-use restriction:** Phase 0 does not update a running table that contains a Pipeline. It also forbids using 008 Event queues and 009 Data-Ready together on the same L2 Task. Both combinations require a separate Phase 1 integration design.

---

## 7. Phase 0 Verification Objectives and Approval Status

### Verification Objectives

Using the 4-Task sensor-fusion chain (`Camera + Lidar → Sensor Fusion → Collision Decision`) with each node varied between L1(TT) and L2(CBS), Phase 0 verifies all four combinations—**`TT→TT`, `TT→CBS`, `CBS→TT`, and `CBS→CBS`**—against three criteria:

- **Correct Ordering:** Successors execute only after all predecessors complete, obeying their L1 TT or L2 CBS rules.
- **Zero False Execution:** Missing predecessors, duplicate/mismatched cycle tokens, invalid graphs, and control wakes cause `0` erroneous executions.
- **Regression & Determinism:** Existing TT/CBS and `011` ordinary TT updates have `0` regressions, and identical inputs produce identical plans regardless of submission order.

*(Host unit tests and Linux `sched_ext` target tests are reported separately.)*

### Design Approval Status (as of 2026-12-09)

| Decision Area | Status | Summary Direction |
|:--|:--|:--|
| **Declaration Interface (`OI-DD-01`)** | **Phase 0 Design Approved** | Preserves existing `008` field allocations while adding per-task execution-layer override and same-workload DAG predecessor declarations |
| **Shared Memory & API (`OI-DD-02`)** | **Separate Reapproval Required** | Keeps 011 unchanged and uses a 009-specific `/timpani_data` (working name). A 009 Task runs only when both SHM objects refer to the same schedule generation. Sources and intermediate Producers may write completion; a terminal Consumer may remain read-only. PR #87's `DeadlineMonitor` is limited to 008 Event Jobs and does not monitor 009 chains |
| **TT/CBS Execution Connection (`OI-DD-03`)** | **Phase 0 Design Approved** | Integrates with the `011` resident timer path for L1 slot gating and reuses BPF CBS gating for L2 while keeping `008` Event queues separate per Task in Phase 0 |
| **Follow-On Extensions (`OI-DD-04`–`08`)** | **Open (Phase 1/2)** | `Activation Window`, quantitative `E2E`, Pipeline runtime updates, `008` Event/Job integration, `SKIP`/`DATA_TIMEOUT`/recovery |

---

## 8. Detailed Document Guide

| Document | When to Read It |
|:--|:--|
| [REQ-009](REQ-009-data-driven-workload.md) | Overall objectives, Phase 0/1/2 scope, requirements, and acceptance criteria |
| [SRS-009](SRS-009-data-driven-workload.md) | Phase 0 software requirements, verification scenarios (`TC-DD-P0-001`–`006`), and boundary matrix |
| [DDR-009](DDR-009-data-driven-workload.md) | Core architecture decisions (`D-DD-P0-01`–`05`), alternatives, and rationale |
| [HLD-009](HLD-009-data-driven-workload.md) | Component responsibilities and end-to-end execution flow across O, N, App, and BPF |
| [LLD-009](LLD-009-data-driven-workload.md) | `.proto` schemas, the 009-specific SHM layout, 011·009 generation binding, CAS algorithms, and Timer Master integration details |
| [OVERVIEW-008](OVERVIEW-008-event-driven-workload-support.md) | Boundary comparison with the Event-Driven model |
| [REQ-011](REQ-011-runtime-table-update.md) / [DDR-011](DDR-011-runtime-table-update.md) | Runtime table update and shared-memory publication stability contracts |

**Recommended Reading Order:** Overview → REQ → DDR → HLD → SRS → LLD
