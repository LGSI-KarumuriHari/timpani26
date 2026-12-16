<!--
SPDX-FileCopyrightText: Copyright 2026 LG Electronics Inc.
SPDX-License-Identifier: MIT
-->

# TC-011: Runtime Schedule Table Update (Phase 0) — Black-Box Test Case Specification

- **Baseline Documents:** [REQ-011](../design/REQ-011-runtime-table-update.md), [SRS-011](../design/SRS-011-runtime-table-update.md), [HLD-011](../design/HLD-011-runtime-table-update.md), [DDR-011](../design/DDR-011-runtime-table-update.md), [LLD-011](../design/LLD-011-runtime-table-update.md)
- **Target Branch / Mode:** `develop_1.0` (`--runtime-table-update-phase0` enabled on both `timpani-o` and `timpani-n`)
- **Scope:** **Phase 0 ONLY** (single node, L1 TT workloads, fixed epoch `E` and hyperperiod `H`, isolated CPUs `0..63`, full-snapshot `ControlCommand.full_table`, single-flight updates). Phase 1 (`UPD-MODIFY`, CBS/L2, `E`/`H` change, isolated CPU reconfiguration, cross-core active migration, multi-node, queuing/merging, quantitative jitter/latency/FFI, persistent audit) and Phase 2 (activation rollback, `RESTORE_FAILED`, reconnect/restart resync, clock anomalies, fault-monitoring state preservation, multi-node partial failure) are out of scope except where Phase 0 must reject unsupported inputs or halt cleanly.
- **Test Design Techniques:** Acceptance Criteria Baseline (Given/When/Then), Equivalence Partitioning (EP), Boundary Value Analysis (BVA), Decision Tables (DT), State Transition Testing (ST), and Functional Edge-Case / Scalability / Robustness / RT-Path Verification.

---

## 1. Testability Scope & Black-Box Provisions

`REQ-011` intentionally leaves wire protocols, numeric capacities, field widths, and state enums unfixed (concretized in `SRS-011` and `LLD-011`). External black-box verification on target hardware uses the following standard harness provisions:

| # | Constraint | Reason | Test Provision |
|:-:|:--|:--|:--|
| **L-1** | **No public gRPC RPC for `REPLACE`, `CLEAR`, or general `REMOVE`** | Per `OI-17` / `DDR-011 D-P0-02`, external Pullpiri→O RPCs cover `AddSchedInfo` (`ADD`) and `EnforceRecoveryPolicy(RECOVERY_STOP)` (recovery `REMOVE`) only. | Exercise `REPLACE`, `CLEAR`, and general `REMOVE` via O-internal test driver (`test_phase0_e2e` / `SubmitPhase0Update`). |
| **L-2** | **N-side pre-activation checks (`AC-P0-04`) filtered by O** | `timpani-o` rejects invalid candidates (CBS, non-isolated CPU, `E`/`H` changes, >2048 slots, cross-core migration, wrong `node_id`) prior to transmission. | Use a mock `OrchestratorService` (`NodeStream` on port `50060`) in `scripts/tests/phase0/phase0_node_validation_suite.py` to deliver negative `ControlCommand` frames directly to `timpani-n` for N-side rejection tests only. |
| **L-3** | **Asynchronous `AddSchedInfo` confirmation** | `AddSchedInfo` returns `status=0` on staging (before the 500 ms push cycle). | Correlate outcomes via `[RTU-P0]` structured logs on O and N, `/dev/shm/timpani_ttsched`, `bpftool`, and `/proc/<pid>/sched`. |
| **L-4** | **Internal RT-path & DSQ invariants** | Proving zero RT heap allocations/locks/I/O (`F-023`, `N-006`) and internal queue invariants requires visibility beyond RPC replies. | Combine static code audit + kernel tracing + host component tests (`test_phase0_prepare/handover/attempt`, `test_bpf_loader`, `test_libttsched`). |
| **L-5** | **Target Linux HW & build configuration (`CON-01`)** | Real BPF/TT handover requires Linux 6.12+ with `CONFIG_SCHED_CLASS_EXT=y`, `PREEMPT_RT`, non-empty `/sys/fs/cgroup/cpuset.cpus.isolated`, and `CAP_BPF`/`CAP_SYS_ADMIN`. | Execute on target device with isolated cgroup v2 configured and build with `-DCONFIG_TRACE_BPF=ON -DBUILD_TESTS=ON`. |

---

## 2. Phase 0 Build Constants Reference (EP/BVA Oracle)

| Parameter | Phase 0 Value / Type | Source |
|:--|:--|:--|
| Node count | Exact `1` (`NodeConfigManager`) | `SRS-011` §2, `timpani-o/src/phase0_runtime.cpp` |
| Isolated CPU indices / mask | `0..63` (`uint64_t` bitmask, `kMaxCpus = 64`), `>= 1` CPU | `SRS-011` §2, `timpani-n/src/phase0_prepare.h` |
| Max unique TT tasks (`kMaxTasks`) | `32` (`min(task_meta_map 4096, TIMPANI_MAX_TASKS 32)`) | `timpani-o/src/phase0_runtime.cpp`, `sample-apps/src/libttsched.h` |
| Max TT slots per table (`kMaxTtSlots`) | `2048` (expanded over confirmed `H`) | `timpani-o/src/phase0_runtime.cpp`, `timpani-n/src/bpf/timpani.bpf.c` |
| Identifier (`workload_id`, `task_id`) | `1..15` bytes, ASCII `0x01..0x7f` (`kMaxIdBytes = 15`) | `timpani-n/src/phase0_prepare.h`, `sample-apps/src/libttsched.h` |
| `TaskInfo` timing fields (`schedinfo.proto`) | Signed `int32` µs: `period > 0`, `runtime > 0`, `deadline >= 0` (`0→period`), `runtime <= deadline <= period`, `release_time == 0`, `max_dmiss >= 0` | `timpani-o/proto/schedinfo.proto`, `timpani-o/src/phase0_runtime.cpp` |
| `HierarchicalScheduleTable` fields | `hyperperiod_us: uint32 > 0`, `epoch_ns: uint64` (`CLOCK_REALTIME`), `TtSlot.{offset,duration,deadline,cpu,current_limit}: uint32`, hashes: `uint64` (FNV-1a) | `timpani-o/proto/node_control.proto`, `timpani-o/src/global_scheduler.cpp` |
| Utilization bound per CPU | `U_tt + 0.02 <= 0.80 + 1e-6` (effective `U_tt <= 0.78 + 1e-6`) | `timpani-o/src/global_scheduler.h` |
| Handover timing constants | `kHandoverMarginNs = 1 ms`, `kMaxHandoverBoundaries = 8`, `kCoordinatorPollNs = 100 µs`, `kRtIdlePollNs = 500 µs`, `kCompletionTimeoutNs = 1 s` | `timpani-n/src/phase0_handover.h` |
| Drain / cleanup / push / stop timeouts | `drain_tt_held = 100 ms` (`PROMOTE_BUDGET = 16`), `old_bank_cleanup = 100 ms`, `PushPendingTables = 500 ms`, `RECOVERY_STOP` timeout = `clamp(500 + 8*ceil(H_ms) + 1500, 5000 ms, 60000 ms)` | `timpani-n/src/bpf_loader.cpp`, `timpani-n/src/phase0_attempt.h`, `timpani-o/src/phase0_runtime.cpp` |
| SHM ABI (`/timpani_ttsched`) | `magic = 0x54494D50`, `version = 2`, `generation: uint32` (even=valid, odd=publishing, reject `> UINT32_MAX-2`), `counter: uint32` (valid step `1..0x7fffffff`), `TTSCHED_WAIT_RECHECK_NS = 100 ms`, seqlock retries = `1000` | `sample-apps/src/libttsched.h`, `sample-apps/src/libttsched.c`, `sample-apps/src/ttsched_shm.h` |
| Table ID format | `"rtu-p0-" + uint64_t` (starts at `1`, rejects at `UINT64_MAX`) | `timpani-o/src/phase0_runtime.cpp` |

---

## 3. Master Traceability Matrix (Phase 0)

Maps **all 8** `AC-P0-01..08`, **all 35** Phase 0 `REQ-011` IDs (29 `F-*` + 6 `N-*`), **all 22** `SRS-011` `REQ-RTU-P0-*` IDs, **all 10** `SRS-011` `TC-P0-01..10`, `UC-01..04`, Phase 0 exceptions `E-01/04/05` (+ `E-02/03` halt checks), and Phase 0 Open Items (`OI-01, 05, 06, 10, 12, 15, 17`).

### 3.1 Acceptance Criteria → Requirements → Test Cases

| AC ID | REQ-011 Targets | SRS-011 `REQ-RTU-P0-*` | SRS `TC-P0` | UC / E / OI | Test Cases | Mode |
|:--|:--|:--|:--|:--|:--|:--|
| **AC-P0-01** | `F-001, F-002, F-013, F-014, F-016, F-021, F-051, N-001` | `F-001, F-003, F-008, F-009, F-010` | `TC-P0-01` | `UC-01, OI-01, OI-05` | `BL-01, EP-01, BVA-09, BVA-10, DT-04, ST-02, TC-P0-EDGE-01, TC-P0-EDGE-04, TC-P0-SCAL-01` | O-Peer + Target HW |
| **AC-P0-02** | `F-003, F-004, F-021, F-032, F-037, F-040, N-001` | `F-001, F-002, F-003, F-010, F-014` | `TC-P0-02, TC-P0-09` | `UC-02, UC-03, OI-17` | `BL-02, BL-03, BL-09, EP-02, BVA-07, DT-01, DT-02, ST-01, ST-03, TC-P0-EDGE-02, TC-P0-EDGE-03, TC-P0-EDGE-06, TC-P0-EDGE-07, TC-P0-EDGE-09, TC-P0-ROB-02, TC-P0-ROB-03` | Black-Box E2E + O-Peer + Target HW |
| **AC-P0-03** | `F-005, F-032, F-040` | `F-001, F-010, F-011, F-014` | `TC-P0-03, TC-P0-10` | `UC-04, OI-17` | `BL-04, BL-10, ST-01, ST-02, TC-P0-EDGE-01, TC-P0-EDGE-02` | O-Peer + Target HW |
| **AC-P0-04** | `F-011, F-024, F-025, F-026, F-050, N-004` | `F-003, F-004, F-005, F-006, F-008, F-016, N-003` | `TC-P0-04` | `E-01, E-05, OI-12, OI-15` | `BL-05, EP-01..05, BVA-01..12, DT-01, DT-03, ST-01, ST-02, TC-P0-EDGE-05, TC-P0-EDGE-08, TC-P0-EDGE-09, TC-P0-EDGE-10, TC-P0-ROB-01` | Black-Box E2E + Mock-O |
| **AC-P0-05** | `F-037, F-038, F-040, F-051` | `F-012, F-013, F-014` | `TC-P0-05` | `UC-01..04, OI-06` | `BL-06, BVA-11, DT-05, ST-04, TC-P0-ROB-04` | Target HW + App/SHM |
| **AC-P0-06** | `F-006, F-007, F-008, F-009, F-010, F-012, F-029` | `F-001, F-002, F-003, F-004, F-007, F-016` | `TC-P0-06` | `UC-01..04, E-04, OI-01, OI-17` | `BL-07, DT-01, DT-02, DT-03, ST-01, ST-02, TC-P0-EDGE-07, TC-P0-ROB-05` | Black-Box E2E + Mock-O |
| **AC-P0-07** | `F-033, F-042` | `F-004, F-015, F-016, F-017` | `TC-P0-07, TC-P0-09` | `OI-10` | `BL-08, BL-09, DT-02, ST-01, ST-02, TC-P0-ROB-02, TC-P0-ROB-03` | Black-Box E2E + Log Audit |
| **AC-P0-08** | `F-023, N-005, N-006, N-008, N-010` | `F-008, F-009, F-018, N-001, N-002, N-004` | `TC-P0-08` | `E-02, E-03, CON-01..07` | `BL-11, BL-12, DT-04, ST-02, TC-P0-EDGE-03, TC-P0-SCAL-01, TC-P0-ROB-01, TC-P0-ROB-05, TC-P0-RT-01` | Target HW + Static Audit |

### 3.2 Complete `REQ-011` Phase 0 ID Coverage (35/35 Covered)

| `REQ-011` ID | Phase | Phase 0 Obligation (§1.5.3) | Covered By |
|:--|:--|:--|:--|
| `REQ-011-F-001` | `0` | Runtime change without restarting O, N, or unaffected apps | `BL-01..04, BL-06` |
| `REQ-011-F-002` | `0/1` | `UPD-REPLACE` via full snapshot (fixed `H`) | `BL-01, ST-01` |
| `REQ-011-F-003` | `0` | `UPD-ADD` via full snapshot, retain existing | `BL-02, BL-10, TC-P0-EDGE-03, TC-P0-EDGE-06` |
| `REQ-011-F-004` | `0` | `UPD-REMOVE` + `RECOVERY_STOP` via full snapshot | `BL-03, BL-09, TC-P0-ROB-02` |
| `REQ-011-F-005` | `0` | `UPD-CLEAR` → empty valid table (keep `E/H`), resume on `ADD`/`REPLACE` | `BL-04, BL-10, ST-01` |
| `REQ-011-F-006` | `0` | Semantic ops via single `full_table` snapshot; reject delta | `BL-07, DT-03` |
| `REQ-011-F-007` | `0` | Single defined op per update; deterministic outcome | `BL-07, DT-01` |
| `REQ-011-F-008` | `0/1` | Only O generates/validates; N executes without recomputing schedulability | `BL-07, DT-03, TC-P0-EDGE-08` |
| `REQ-011-F-009` | `0/1/2` | Only authorized triggers (`AddSchedInfo`, `RECOVERY_STOP`, O test path) | `BL-07, DT-01, TC-P0-EDGE-07` |
| `REQ-011-F-010` | `0` | N never self-updates or evicts on fault/`RecoverySignal` alone | `BL-07, DT-03` |
| `REQ-011-F-011` | `0` | Reject wrong `node_id` without state change | `BL-05, EP-03, DT-03` |
| `REQ-011-F-012` | `0/1` | Unique `table_id` correlates request & ACK | `BL-07, BL-08, BVA-04, DT-02` |
| `REQ-011-F-013` | `0/2` | Atomic transition (no old/new table mixing on any isolated CPU) | `BL-01, DT-04, ST-02` |
| `REQ-011-F-014` | `0` | Switch strictly at fixed `T = E + kH` boundary | `BL-01, BVA-09, TC-P0-EDGE-04` |
| `REQ-011-F-016` | `0` | Never truncate already-started TT slot | `BL-01, DT-04, TC-P0-SCAL-01` |
| `REQ-011-F-021` | `0/1` | Pin retained TT tasks to same CPU; preserve slot/timing/CPU | `BL-01..03, BL-09, EP-05, DT-03, TC-P0-EDGE-06, TC-P0-EDGE-09` |
| `REQ-011-F-023` | `0` | No alloc, blocking, network I/O, unbounded work on RT path | `BL-12, TC-P0-RT-01` |
| `REQ-011-F-024` | `0/1` | O checks harmonicity, `min_LCM \| H`, pinning, schedulability; keep confirmed on reject | `BL-05, EP-01..05, BVA-01..08, DT-01` |
| `REQ-011-F-025` | `0/1` | N checks target, fields, isolated CPU, 1 CPU/task, pinning, PID, range, capacity | `BL-05, EP-01..05, BVA-01..10, DT-03, TC-P0-EDGE-05, TC-P0-EDGE-08, TC-P0-EDGE-10` |
| `REQ-011-F-026` | `0` | N rejection leaves active table unchanged & zero candidate residue | `BL-05, ST-02, TC-P0-ROB-01` |
| `REQ-011-F-029` | `0/1/2` | Single-flight per node; reject concurrent in-flight request immediately | `BL-07, DT-01, DT-03, ST-01, ST-02` |
| `REQ-011-F-032` | `0/1/2` | Clean up removed TT entries/regs/SHM; do NOT alter OS policy/affinity | `BL-03, BL-04, ST-03, TC-P0-EDGE-02, TC-P0-ROB-01` |
| `REQ-011-F-033` | `0/2` | N→O `TableApplied` after actual boundary switch + cleanup; `RECOVERY_STOP` waits for it | `BL-03, BL-08, DT-02, TC-P0-ROB-02` |
| `REQ-011-F-037` | `0/1` | TT app interprets valid old/new tables; control wake ≠ job wake; no restart | `BL-06, DT-05, ST-04, TC-P0-ROB-04` |
| `REQ-011-F-038` | `0` | App never reads torn/partial SHM state | `BL-06, BVA-11, DT-05, ST-04` |
| `REQ-011-F-040` | `0/1` | Removed task stops TT dispatch & observes withdrawal (`-1`) | `BL-03, BL-04, BL-06, DT-05, ST-04, TC-P0-ROB-04` |
| `REQ-011-F-042` | `0/1` | Test log records `table_id`, op, target, reason or planned/actual time, result | `BL-08, BL-09, TC-P0-EDGE-05` |
| `REQ-011-F-050` | `0/1` | Lossless representation O→transport→N; reject overflow/capacity/ID collisions | `BL-05, BVA-01..08, TC-P0-EDGE-05, TC-P0-EDGE-08` |
| `REQ-011-F-051` | `0/2` | Kernel bank & app SHM describe same table & boundary; control wake ≠ early job | `BL-01, BL-06, DT-04, DT-05, ST-04` |
| `REQ-011-N-001` | `0/1` | Zero daemon & unaffected workload restart across all 4 ops | `BL-01..04` |
| `REQ-011-N-004` | `0/1` | Record build capacity at start; reject excess pre-activation | `BL-05, BVA-01, BVA-02, TC-P0-SCAL-01` |
| `REQ-011-N-005` | `0/1` | Multi-isolated-CPU updates incl. same-offset slots across CPUs | `BL-01, BL-02, BL-11, TC-P0-EDGE-03` |
| `REQ-011-N-006` | `0/1` | RT path discipline: no alloc/blocking/locks across scheduling decisions | `BL-12, TC-P0-RT-01` |
| `REQ-011-N-008` | `0/1/2` | Automated, repeatable Phase 0 tests; abort & record on broken preconditions | `BL-11, BL-12, ST-01, ST-02, TC-P0-ROB-05` |
| `REQ-011-N-010` | `0/1` | Deterministic slot execution order (incl. same start time across CPUs) | `BL-11` |

---

## 4. Section A — Acceptance Criteria Baseline Tests (Given / When / Then)

| TC ID | AC / SRS | Given (Preconditions) | When (Trigger / Input) | Then (Expected Outcome & Oracle) |
|:--|:--|:--|:--|:--|
| **BL-01** | `AC-P0-01` / `TC-P0-01` | Node running active multi-CPU TT table `{W1(10ms, CPU_A), W2(20ms, CPU_B)}` with fixed `E`, `H=20ms`, live TT worker PIDs, `--runtime-table-update-phase0` on O & N. | Submit `UPD-REPLACE` via O test path to `{W1(10ms, CPU_A), W3(20ms, CPU_B)}`. | Full snapshot sent via `ControlCommand.full_table`; switch occurs at `actual_apply_ns >= planned_boundary_ns = E + kH`; active BPF bank flips (`0↔1`); in-progress `W2` slot finishes untruncated; no mixed `{W2, W3}` execution; `W1` keeps same PID & `CPU_A`; O & N PIDs unchanged; `TableApplied{success=true}` received after switch. |
| **BL-02** | `AC-P0-02` / `TC-P0-02` | Node running `{W1(10ms, CPU_A)}` with `H=20ms` and >=2 isolated CPUs (`CPU_A`, `CPU_B`). Live `W2` process running. | Call `AddSchedInfo(W2: 20ms)` via Pullpiri→O gRPC. | O generates full snapshot `{W1, W2}` keeping `W1`'s slots/timing/`CPU_A` identical; places `W2` on available isolated CPU; N applies at `E + kH`; `W1` runs uninterrupted without restart; `W2` begins TT dispatch on assigned isolated CPU; `TableApplied{success=true}` confirms O model. |
| **BL-03** | `AC-P0-02`, `AC-P0-07` / `TC-P0-02` | Node running `{W1(CPU_A), W2(CPU_B)}` with `H=20ms`. Record `W2`'s OS policy & CPU affinity before removal. | (a) Submit `UPD-REMOVE(W2)` via O test path, and (b) repeat using `EnforceRecoveryPolicy(W2, RECOVERY_STOP)`. | O sends full snapshot `{W1}` (NO `RecoverySignal`); N switches at `E + kH`; `W1` unchanged (same PID/CPU/slots); `W2` stops TT dispatch, removed from active BPF bank & SHM (`ttsched` returns `-1`), old bank cleared; `W2` OS sched policy & CPU affinity **unchanged**; in (b), `EnforceRecoveryPolicy` returns `status=0` **only after** correlated `TableApplied{success=true}`. |
| **BL-04** | `AC-P0-03` / `TC-P0-03` | Node running `{W1, W2}` with fixed `E`, `H=20ms`. | 1) Submit `UPD-CLEAR`. 2) Verify idle. 3) Submit `AddSchedInfo(W1)` (and repeat with `UPD-REPLACE`). | Step 1: O sends empty `full_table` keeping `E` and `H=20ms`; N switches at `E + kH`, stops all TT dispatch, clears active bank/SHM entries, keeps resident timer & `E/H/table_id`. Step 3: Subsequent `ADD` and `REPLACE` execute on the **same `E/H` grid** without daemon restart; `W1` resumes TT execution. |
| **BL-05** | `AC-P0-04` / `TC-P0-04` | Node running active baseline `{W1(CPU_A)}` with confirmed `E`, `H`. Record baseline O model, active BPF bank ID, and SHM generation. | Submit invalid candidates: (a) O-path unschedulable/non-harmonic/over-capacity/missing-PID; (b) Mock-O `full_table` with wrong `node_id`, missing field, non-isolated CPU, task on 2 CPUs, retained `W1` moved to `CPU_B`, out-of-range value, or `>kMaxTtSlots`/`>kMaxTasks`. | Every case rejected **before activation** with non-empty `error` reason; active BPF bank unchanged; O confirmed model unchanged; zero candidate residue in standby bank or SHM; subsequent valid update succeeds. |
| **BL-06** | `AC-P0-05` / `TC-P0-05` | Live `libttsched` worker processes for `W1` (retained) and `W2` (removed) attached to `/timpani_ttsched`. | Execute `UPD-REMOVE(W2)` (or `UPD-REPLACE` `{W1, W3}`). | During publication (`gen` odd, `magic=0`), apps never execute a job or read torn data; control wake (unchanged `counter`) does not trigger early job execution; `W1` transitions cleanly from even `gen_N` to even `gen_N+2` without restart; `W2` observes withdrawal (`-1`). |
| **BL-07** | `AC-P0-06` / `TC-P0-06` | Active O↔N Phase 0 session running `{W1}`. | 1) Verify all 4 ops emit `ControlCommand.full_table` with unique `table_id`; inject `ControlCommand.update` delta & `ControlCommand.recovery` via Mock-O. 2) Send a second update while first is in-flight. 3) After first settles, send valid follow-up. | 1) Delta rejected (`"delta update is outside Phase 0"`); `RecoverySignal` does not evict `W1`. 2) In-flight second request rejected immediately (busy) without holding/merging. 3) Follow-up after ACK succeeds with new unique `table_id`. |
| **BL-08** | `AC-P0-07` / `TC-P0-07` | Collect O & N `[RTU-P0]` logs across a valid update (`ADD`), a rejected update (`BL-05`), and a `RECOVERY_STOP`. | Parse log entries & correlate O/N timestamps and IDs. | Every attempt logs `node_id`, `table_id`, `operation`, `target`, `rejection reason` (on fail) OR distinct `planned_boundary_ns` and `actual_apply_ns` (on success), and `result`. `TableApplied{success=true}` strictly post-switch & post-cleanup; `RECOVERY_STOP` reply strictly post-ACK. |
| **BL-09** | `AC-P0-02`, `AC-P0-07` / `TC-P0-09` | Node running `{W1(10ms), W2(20ms)}` → confirmed `H=20ms`. | Remove `W2` (longest-period workload) via `UPD-REMOVE` / `RECOVERY_STOP`. | Candidate `min_LCM = 10ms` divides `H=20ms`; O retains `hyperperiod_us = 20000`; `W1` expanded to 2 identical slots over `H=20ms`; retained `W1` slots/CPU & `E` unchanged. |
| **BL-10** | `AC-P0-03` / `TC-P0-10` | Node after `UPD-CLEAR` from `H=20ms` baseline (`confirmed` empty, `E` and `H=20ms` retained). | Submit `AddSchedInfo(W3: period=5ms)` (shorter than `H`). | `min_LCM = 5ms` divides `H=20ms`; O retains `H=20ms` and `E`; `W3` expanded to 4 slots across `20ms`; N activates cleanly at `E + k * 20ms`. |
| **BL-11** | `AC-P0-08` / `TC-P0-08` | Multi-isolated-CPU config (`>=2` isolated CPUs) with tasks having identical `offset_us` on different CPUs. | Run automated cycle (`REPLACE → ADD → REMOVE → CLEAR → ADD` + rejections) `>= 3` consecutive times. | 100% repeatable pass; identical deterministic slot execution order `(offset_ns, cpu, workload_id_hash, task_id_hash, slot_idx)` on every run; build capacity recorded at startup. |
| **BL-12** | `AC-P0-08` / `TC-P0-08` | `TimerMaster::phase0_loop()` / `RtEngine` running on target; plus broken-precondition check (disconnect mid-update). | 1) Audit RT thread (`TC-P0-RT-01`). 2) Trigger disconnect during session (`TC-P0-ROB-05`). | 1) Zero heap allocation, blocking I/O, network I/O, or locks held across scheduling decisions on RT path. 2) Broken precondition halts trial (`stopped=true` / `kTrialFailed`), logs cause, never reports `PASS`. |

---

## 5. Section B — Equivalence Partitioning (EP) & Boundary Value Analysis (BVA)

### 5.1 Equivalence Partitions (`EP-01` .. `EP-05`)

| ID | Input Domain | Valid Equivalence Class(es) | Invalid Equivalence Class(es) (Expected: Pre-Activation Reject) |
|:--|:--|:--|:--|
| **EP-01** | **Workload & Scheduling Layer** | `L1` `TEMPORAL_PERIODIC` TT tasks; empty table (`CLEAR`) | `L2` CBS (`cbs_entries` non-empty); `TEMPORAL_SPORADIC`; non-TT `ExecutionModel`; CPU-less partition with CBS |
| **EP-02** | **Period / Harmonicity & Grid** | Single period `P \| H`; harmonic multi-period set `{P_i}` with `LCM \| H`; empty (`CLEAR`, `H` & `E` kept) | Non-harmonic periods across same or different CPUs (e.g. `10ms` + `15ms`); harmonic set whose `min_LCM ∤ H` (e.g. `20ms` when `H=10ms`); changed `E` or `H` |
| **EP-03** | **Addressing & Identifiers** | Matching `node_id`; non-empty run-unique `table_id`; unique `1..15`B printable ASCII `workload_id`/`task_id` | Wrong/empty `node_id`; empty `table_id`; non-ASCII (`>=0x80`), NUL (`0x00`), control chars (`\n`), or `>15`B ID; intra-table or active-table ID/hash collision; task in 2 workloads |
| **EP-04** | **CPU & Task Binding** | 1 isolated CPU in `0..63` per task; task `cpus_allowed` includes assigned CPU; retained task pinned to same CPU & PID; unique live `/proc` PID | CPU outside isolated mask; CPU `>=64`; 0 CPUs or >=2 CPUs per task/partition; slot CPU != partition CPU; task `cpus_allowed` excludes assigned CPU; retained task migrated to another CPU; absent/exited/ambiguous/restarted PID |
| **EP-05** | **Retained Workload Invariance** | Retained tasks keep exact `offset_us`, `duration_us`, `deadline_us`, `cpu`, `current_limit`, `layer_index`, occurrence count | `UPD-MODIFY` (period/runtime/deadline/max_dmiss changed); `ADD`/`REMOVE` causing retained slot shift; N-injected retained slot reorder/timing/limit/layer change |

### 5.2 Boundary Value Analysis (`BVA-01` .. `BVA-12`)

| BVA ID | Parameter & Valid Range | Test Points (Below / At / Above) | Target Layer | Expected Result |
|:--|:--|:--|:--|:--|
| **BVA-01** | Unique TT tasks `N_tasks ∈ [0, 32]` | `0` (`CLEAR`), `1`, `31`, `32`, **`33`** | O & Mock-O→N | `0..32` **PASS**; `33` **REJECT** pre-activation (`> kMaxTasks`) |
| **BVA-02** | Expanded TT slots `N_slots ∈ [0, 2048]` | `0`, `1`, `2047`, `2048`, **`2049`** (raw & harmonic expansion `r * slots`) | O & Mock-O→N | `<= 2048` **PASS**; `2049` **REJECT** pre-activation |
| **BVA-03** | Isolated CPU index `cpu ∈ [0, 63]` | Non-isolated `0`, isolated `2, 3`, `63` (if isolated), **`64`**, `UINT32_MAX` | O config & Mock-O→N | Isolated `∈ [0,63]` **PASS**; non-isolated or `>=64` **REJECT** |
| **BVA-04** | `workload_id` / `task_id` length `[1, 15]` & charset | Len **`0`**, `1`, `15`, **`16`**; chars `0x00`, `0x01`, `0x0a` (`\n`), `0x7f`, **`0x80`**; `table_id = ""`, `next_table_id = UINT64_MAX` | O & Mock-O→N | `0`, `16`, `0x00`, `0x80`, empty `table_id`, `UINT64_MAX` **REJECT**; `1..15` printable ASCII **PASS** |
| **BVA-05** | `TaskInfo` timing (`int32` µs) | `period ∈ {-1, 0, 1, INT32_MAX}`; `runtime ∈ {-1, 0, 1, deadline, deadline+1}`; `deadline ∈ {-1, 0, runtime-1, runtime, period, period+1}`; `release_time ∈ {-1, 0, 1}`; `max_dmiss ∈ {-1, 0, 1}` | O (`AddSchedInfo`) | Negative, `period<=0`, `runtime<=0`, `runtime>deadline`, `deadline>period`, `release_time!=0`, `max_dmiss<0` **REJECT**; valid boundaries **PASS** |
| **BVA-06** | Per-CPU Utilization `U_tt <= 0.78 + 1e-6` | `0.779`, `0.780`, `0.780001`, **`0.7801`**, `0.80` | O (`GlobalScheduler`) | `<= 0.78 + 1e-6` **PASS**; `> 0.78 + 1e-6` spills to next CPU or **REJECT** |
| **BVA-07** | Slot window `offset_us + duration_us <= hyperperiod_us` | `H-1`, `H`, **`H+1`**, `uint32` wrap (`UINT32_MAX-5 + 10`); `duration_us=0`, `deadline_us=0` | Mock-O→N | `<= H` with `duration>0, deadline>0` **PASS**; `H+1`, wrap, or `0` **REJECT** |
| **BVA-08** | `hyperperiod_us` & `epoch_ns` bounds | `hyperperiod_us ∈ {0, 1, H-1, H, H+1, UINT32_MAX}`; `epoch_ns ∈ {0, E-1, E, E+1, UINT64_MAX-H_ns, UINT64_MAX-H_ns+1}` | Mock-O→N | `H=0`, `H!=confirmed`, `E!=confirmed`, `epoch_ns > UINT64_MAX-H_ns` **REJECT** |
| **BVA-09** | TT-free commit margin `H - tt_free_offset_ns >= 1 ms` | `999 µs`, **`1000 µs`**, `1001 µs`, `5000 µs` (tested on both initial and subsequent tables) | O & Mock-O→N | `< 1000 µs` **REJECT** pre-activation; `>= 1000 µs` **PASS** |
| **BVA-10** | Quiescence deferral limit `kMaxHandoverBoundaries = 8` | Active TT across `1`, `7`, `8` boundaries vs **`9`** boundaries | Target N / Harness | `<= 8` defers then **PASS**; `9`th boundary **REJECT** cleanly without side effects |
| **BVA-11** | SHM `generation` & `counter` boundaries | `gen ∈ {0, 2, odd, UINT32_MAX-3, UINT32_MAX-1}`; `counter` step `∈ {0, 1, 0x7fffffff, 0x80000000}`; `version ∈ {1, 2, 3}`; `magic ∈ {0, 0x54494D50}` | App / SHM Harness | Odd `gen`, `magic=0`, `version!=2` → `NOT_READY(-1)`; `step=0` or `>=0x80000000` → `REWAIT`; `gen > UINT32_MAX-2` → N **REJECT** |
| **BVA-12** | Multi-task held-queue drain (`PROMOTE_BUDGET = 16`) | `1`, `15`, `16`, `17`, `24`, `32` TT tasks on 1 isolated CPU during handover | Target HW (`timpani.bpf.c`) | All tasks drain cleanly within `100 ms` across multiple promotion passes |

---

## 6. Section C — Decision Tables (`DT-01` .. `DT-05`)

### `DT-01`: Timpani-O Admission & Candidate Validation

| Rule | Trigger Authorized? | `stopped == false`? | No In-Flight `attempt`? | Valid Inputs / Harmonic / `min_LCM \| H` / Cap / Pinned? | Schedulable & Retained Slots Unchanged? | Expected Outcome |
|:-:|:--:|:--:|:--:|:--:|:--:|:--|
| **R1** | No (e.g., `RecoverySignal`) | — | — | — | — | Ignore / Reject; no table generated (`F-009, F-010`) |
| **R2** | Yes | **No** | — | — | — | Reject `"trial stopped; result/state is unverified"` |
| **R3** | Yes | Yes | **No** (Busy) | — | — | Immediate reject (busy); no queuing/merging (`F-029`) |
| **R4** | Yes | Yes | Yes | **No** | — | Reject with reason; `confirmed` model & active node unchanged (`F-024`) |
| **R5** | Yes | Yes | Yes | Yes | **No** | Reject (unschedulable or retained slot shifted); `confirmed` unchanged (`F-024, F-021`) |
| **R6** | Yes | Yes | Yes | Yes (Empty/`CLEAR`) | N/A | Stage empty `full_table` retaining `E/H`, assign `table_id`, send once (`F-005`) |
| **R7** | Yes | Yes | Yes | Yes (Non-empty) | Yes | Stage expanded `full_table` over `H`, assign `table_id`, send once; await ACK (`F-001..004`) |

### `DT-02`: Timpani-O ACK Correlation & `RECOVERY_STOP` Settlement

| Rule | `stopped == false`? | `attempt` Exists & `sent == true`? | `node_id` & `table_id` Match? | `TableApplied.success`? | Within `RECOVERY_STOP` Timeout? | Expected Outcome |
|:-:|:--:|:--:|:--:|:--:|:--:|:--|
| **R1** | No | — | — | — | — | Ignore ACK; remain `stopped=true` |
| **R2** | Yes | **No** (premature ACK) | — | — | — | Latch `stopped=true` (halt trial); do not promote `confirmed` |
| **R3** | Yes | Yes | **No** (wrong node / stale ID) | — | — | Latch `stopped=true` (log mismatch); do not promote (`F-012`) |
| **R4** | Yes | Yes | Yes | **No** (`false`) | Yes | Clear `attempt`, keep `confirmed`, return `-1` to `RECOVERY_STOP` (`F-024, F-033`) |
| **R5** | Yes | Yes | Yes | **Yes** (`true`) | Yes | Promote `candidate → confirmed`, clear `attempt`, return `0` to `RECOVERY_STOP` (`F-033`) |
| **R6** | Yes | Yes | — | *(No ACK)* | **No** (Timeout / Disconnect) | Latch `stopped=true`, return `-1` to `RECOVERY_STOP`, block late ACK |

### `DT-03`: Timpani-N Pre-Activation Applicability Check

| Rule | `ControlCommand` Type | N Busy? | `node_id` & `table_id` Valid? | `E`/`H` Unchanged (`>0`)? | TT-Only (No CBS)? | CPUs Isolated, 1/Task, Retained Pinned? | PIDs, IDs, Hashes, Ranges & Capacity OK? | Expected Outcome |
|:-:|:--:|:--:|:--:|:--:|:--:|:--:|:--:|:--|
| **R1** | `update` (Delta) | — | — | — | — | — | — | Reject `"delta update is outside Phase 0"` (`F-006`) |
| **R2** | `recovery` (`RecoverySignal`) | — | — | — | — | — | — | Ignore; no autonomous eviction (`F-010`) |
| **R3** | `full_table` | **Yes** | — | — | — | — | — | Immediate `TableApplied{false, "busy: update in progress"}` (`F-029`) |
| **R4** | `full_table` | No | **No** | — | — | — | — | Reject pre-activation; active bank/SHM untouched (`F-011, F-025, F-026`) |
| **R5** | `full_table` | No | Yes | **No** | — | — | — | Reject pre-activation; active bank/SHM untouched (`F-025`) |
| **R6** | `full_table` | No | Yes | Yes | **No** | — | — | Reject pre-activation; active bank/SHM untouched (`F-025`) |
| **R7** | `full_table` | No | Yes | Yes | Yes | **No** | — | Reject pre-activation; active bank/SHM untouched (`F-021, F-025`) |
| **R8** | `full_table` | No | Yes | Yes | Yes | Yes | **No** | Reject pre-activation; active bank/SHM untouched (`F-025, F-050, N-004`) |
| **R9** | `full_table` | No | Yes | Yes | Yes | Yes | Yes | Build immutable `NPrepared` + `ShmImage`, proceed to handover (`DT-04`) |

### `DT-04`: Timpani-N Handover Gate & Boundary Commit

| Rule | `H - tt_free >= 1 ms`? | `tt_idle()` Before & After Gate? | Within `<= 8` Boundaries? | Commit Prep Finishes Before `T`? | Post-`T` Verify + Drain + Old-Bank Clear OK? | Expected Outcome |
|:-:|:--:|:--:|:--:|:--:|:--:|:--|
| **R1** | **No** | — | — | — | — | `kRejected` (`TableApplied{false}`), discard standby, active unchanged |
| **R2** | Yes | **No** (task woke in `[G,T)`) | Yes (`< 8`) | — | — | Rollback `kCommitting → kIdle`, reopen gate, defer to `E + (k+1)H` |
| **R3** | Yes | **No** | **No** (`== 8` exhausted) | — | — | `kRejected` (`TableApplied{false}`), discard standby, zero side effects |
| **R4** | Yes | Yes | Yes | **No** (`kCommitting` at `T`) | — | Terminal `kFailed` / `kTrialFailed`: no ACK, disconnect, halt trial |
| **R5** | Yes | Yes | Yes | Yes (`kReady` at `T`) | **No** | Terminal `kTrialFailed`: no ACK, disconnect, halt trial |
| **R6** | Yes | Yes | Yes | Yes (`kReady` at `T`) | Yes | RT flips bank + opens gate at `T`; cleanup finishes; send `TableApplied{true}` |

### `DT-05`: Application `libttsched` SHM Read & Wake Classification

| Rule | `magic == 0x54494D50` & `version == 2`? | `generation` Even & Stable? | `idx >= 0` (Task in Table)? | `after.idx == before.idx`? | `step ∈ [1, 0x7fffffff]`? | Seqlock Release Ready? | Expected App Behavior |
|:-:|:--:|:--:|:--:|:--:|:--:|:--:|:--|
| **R1** | **No** | — | — | — | — | — | `NOT_READY`: unmap if `!magic`, backoff `1ms`, return `-1`, no job exec (`F-038`) |
| **R2** | Yes | **No** (odd / torn) | — | — | — | — | `NOT_READY`: no partial read, backoff, return `-1`, no job exec (`F-038`) |
| **R3** | Yes | Yes | **No** (`idx == -1`) | — | — | — | `REMOVED`: return `-1` (withdrawn) (`F-040`) |
| **R4** | Yes | Yes | Yes | **No** (slot moved) | — | — | `REWAIT`: update index, loop `FUTEX_WAIT`, no early job (`F-037, F-051`) |
| **R5** | Yes | Yes | Yes | Yes | **No** (`0` or `>=2^31`) | — | `REWAIT` (control wake or counter reset): no job exec (`F-037, F-051`) |
| **R6** | Yes | Yes | Yes | Yes | Yes | **No** (`RETRY`/`STALE`) | `RETRY` → return `-1`; `STALE` → re-read SHM (`REWAIT` or `REMOVED`) |
| **R7** | Yes | Yes | Yes | Yes | Yes | Yes (`READY`) | `JOB`: store `deadline_ns`, return `0`, execute job (`F-037`) |

---

## 7. Section D — State Transition Models & Illegal Jump Tests (`ST-01` .. `ST-04`)

### `ST-01`: Timpani-O Coordinator State Machine

```
[NoBaseline] --(valid ADD/REPLACE + ACK true)--> [Idle:Populated]
[Idle:Populated] <--(CLEAR + ACK true / ADD|REPLACE + ACK true)--> [Idle:Empty(E,H kept)]
[Idle:*] --(valid Submit)--> [Staged(sent=0)] --(PushPendingTables)--> [Sent(sent=1)]
[Sent] --(matching ACK true)--> [Idle:Promoted]
[Sent] --(matching ACK false)--> [Idle:PreviousConfirmed]
[Any] --(push fail / disconnect / mismatched ACK / premature ACK / STOP timeout)--> [Stopped (TERMINAL)]
```

| Test ID | Start State | Event / Trigger | Valid / Illegal? | Expected End State & Verification |
|:--|:--|:--|:--|:--|
| **ST-01-V1** | `NoBaseline` | `ADD(W1)` → `ACK(true)` → `CLEAR` → `ACK(true)` → `ADD(W2)` → `ACK(true)` | Valid | `NoBaseline → Populated → Empty(E,H kept) → Populated`; `E/H` identical across all 3 |
| **ST-01-V2** | `Idle:Populated` | `ADD(invalid)` at O; then `ADD(valid)` → `ACK(false)` at N | Valid (Reject) | Returns to `Idle:Populated` with identical `confirmed` model both times |
| **ST-01-V3** | `Idle:Empty` | `CLEAR` again (empty → empty) | Valid / Edge | Deterministic outcome keeping `E/H`, zero crash |
| **ST-01-I1** | `Staged(sent=0)` | Second `AddSchedInfo` or `RECOVERY_STOP` before 500 ms push | **Illegal Jump** | Rejected immediately (busy); first staged attempt unaffected |
| **ST-01-I2** | `Sent(sent=1)` | Second `AddSchedInfo` or `RECOVERY_STOP` while awaiting ACK | **Illegal Jump** | Rejected immediately (busy); no queue/merge |
| **ST-01-I3** | `Staged(sent=0)` | Premature `TableApplied` from N before `sent==true` | **Illegal Jump** | Transition to `Stopped` (terminal); `confirmed` not promoted |
| **ST-01-I4** | `Sent(sent=1)` | `TableApplied` with wrong `table_id` or wrong `node_id` | **Illegal Jump** | Transition to `Stopped` (terminal); `confirmed` not promoted |
| **ST-01-I5** | `Stopped` | Any new `AddSchedInfo`, `RECOVERY_STOP`, or late `TableApplied(true)` | **Illegal Jump** | All rejected (`"trial stopped"`) |

### `ST-02`: Timpani-N Attempt & Handover State Machine

```
[Idle] --(offer+prepare OK)--> [Staged] --(arm)--> [kCommitting] --(prep OK)--> [kReady]
[kCommitting] --(busy/late before T)--> [Idle] (defer to next E+kH, up to 8x)
[kReady] --(RT @ T)--> [kApplying] --(RT done)--> [kApplied] --(drain+cleanup)--> [Idle]
[kCommitting|kReady|kApplied] --(T overrun / 1s timeout / drain or bank-clear fail)--> [kFailed / kTrialFailed (TERMINAL)]
```

| Test ID | Start State | Event / Trigger | Valid / Illegal? | Expected End State & Verification |
|:--|:--|:--|:--|:--|
| **ST-02-V1** | `Idle` | Valid `full_table` → `Staged → kCommitting → kReady → kApplying → kApplied → Idle` | Valid | Bank flips `0↔1`, `actual_apply_ns >= planned_boundary_ns`, old bank cleared, `TableApplied{true}` post-cleanup |
| **ST-02-V2** | `kCommitting` | Task busy in `[G, T)` on attempt 1, idle on attempt 2 | Valid (Defer) | `kCommitting → Idle → kCommitting` at `E+(k+1)H` → `kReady → kApplied`; old table ran cleanly during deferred frame |
| **ST-02-I1** | `Staged` / `kCommitting` / `kReady` | Second `full_table` arrives while `AttemptSlot.busy == 1` | **Illegal Jump** | Immediate `TableApplied{false, "busy: update in progress"}`; active handover unaffected |
| **ST-02-I2** | `kCommitting` | Commit prep crosses `T` (RT sees `kCommitting` at `T`) | **Illegal Jump** | Terminal `kFailed` → `kTrialFailed`: no ACK, disconnect, halt trial |
| **ST-02-I3** | `kReady` | RT thread stalled past `T + 1s` (`kCompletionTimeoutNs`) | **Illegal Jump** | Terminal `kFailed` → `kTrialFailed`, disconnect, late RT blocked |
| **ST-02-I4** | `kFailed` | Next `full_table` or hyperperiod boundary arrives | **Illegal Jump** | Engine ignores future boundaries; node remains halted |

### `ST-03`: BPF Held-Task Lifecycle State Machine

| Test ID | Transition Tested | Valid / Illegal? | Verification |
|:--|:--|:--|:--|
| **ST-03-V1** | `Active → Held(DSQ_TT_HELD_BASE+cpu) → Released → Active` (retained task wakes in `[G,T)`) | Valid | Never placed in `SCX_DSQ_GLOBAL`; `tt_held_count` returns to `0`; resumes on assigned CPU after `T` |
| **ST-03-V2** | `Active → Held → Retired(0x80000000\|cpu) → Cleaned` (removed task wakes in `[G,T)`) | Valid | `tt_retired_count` drains to `0`; no further TT dispatch after `T` |
| **ST-03-I1** | Removed task stopped (`SIGSTOP`) while `Retired` before `running()`/`exit_task()` | **Negative / Fault** | Verifies bounded drain behavior (`100 ms` timeout → `kTrialFailed`) |

### `ST-04`: Application `libttsched` SHM View State Machine

| Test ID | Transition Tested | Valid / Illegal? | Verification |
|:--|:--|:--|:--|
| **ST-04-V1** | `Unmapped → Valid(Gen 2k) → Publishing(Gen 2k+1) → Valid(Gen 2k+2)` | Valid | App never reads partial table during odd gen; executes first new job at `Gen 2k+2` |
| **ST-04-V2** | `Valid(Gen 2k, idx=i) → Valid(Gen 2k+2, idx=-1)` (`REMOVE`/`CLEAR`) | Valid | App returns `-1` (withdrawn), zero spurious jobs |
| **ST-04-I1** | Persistent `Publishing(Gen 2k+1, magic=0)` | **Negative / Fault** | App executes zero jobs; test harness detects persistent unready SHM and halts (`OI-06`) |
| **ST-04-I2** | `Valid(idx=i, counter=C) → REMOVE → ADD(same task)` within 100 ms futex recheck | **Edge Transition** | Verifies clean resumption without dropped jobs (`TC-P0-ROB-04`) |

---

## 8. Section E — Functional Edge-Case, Scalability, Robustness & RT-Path Tests

| TC ID | Category & Traceability | Test Scenario | Expected Behavior |
|:--|:--|:--|:--|
| **TC-P0-EDGE-01** | Margin Boundary (`AC-P0-01`, `AC-P0-03`, `BVA-09`) | Submit candidate table with TT-free margin `< 1 ms` (`H=20000 µs`, last slot ends at `19100 µs` → `900 µs` margin), then attempt `UPD-CLEAR`. | Candidate with insufficient handover margin MUST be rejected pre-activation so subsequent `UPD-CLEAR` cannot be blocked. |
| **TC-P0-EDGE-02** | Task Identity Lifecycle (`AC-P0-02`, `AC-P0-03`, `F-032`) | `ADD(W2, task="w2_task")` → `RECOVERY_STOP(W2)` → `ADD(W3, task="w2_task")`. | Verify whether removed task identifier is cleanly released or intentionally locked for trial duration (`task_workloads`). |
| **TC-P0-EDGE-03** | Multi-CPU Placement Policy (`AC-P0-02`, `AC-P0-08`, `SRS-011 F-003`) | Configure 2 isolated CPUs (`[2, 3]`). Sequentially `ADD(W1: U=0.1)`, `ADD(W2: U=0.1)`, `ADD(W3: U=0.1)`. | Per `SRS-011 REQ-RTU-P0-F-003`, new workloads SHALL be assigned to unused isolated CPUs first, then least-loaded CPU (`CPU 2` and `CPU 3` both utilized). |
| **TC-P0-EDGE-04** | Initial Epoch Alignment (`AC-P0-01`, `F-014`) | Start fresh O + N in Phase 0 mode, submit initial `ADD(W1)`, inspect `epoch_ns` in transmitted `full_table` and `[RTU-P0]` logs. | `epoch_ns` aligns to defined common epoch grid and remains invariant across all subsequent updates. |
| **TC-P0-EDGE-05** | Identifier Control-Character Enhancement (`AC-P0-07`, `F-042`, `#100`) | Submit `AddSchedInfo` with newline (`0x0a`) inside `task_id` (`"bad\nname"`). | `DDR-011` currently defines identifiers as `1..15`-byte ASCII (`0x01..0x7f`); track control-character restriction as a spec-change enhancement (`#100`) to prevent `[RTU-P0]` log splitting. |
| **TC-P0-EDGE-06** | Incremental Addition Slot Stability (`AC-P0-02`, `F-003`, `F-021`) | Baseline `{W1(10ms), W_15_bytes_max!(10ms)}` on 1 isolated CPU. Test `ADD(W2, period=5ms)` (divides `H=10ms`) and `ADD(W3, period=10ms)` (`"W3" < "W_15_bytes_max!"`). | Both valid additions succeed without shifting retained workloads' slots. |
| **TC-P0-EDGE-07** | Unsupported Recovery Policies (`AC-P0-02`, `AC-P0-06`, `F-009`) | Invoke `EnforceRecoveryPolicy(W1, RECOVERY_RESTART)` and `EnforceRecoveryPolicy(W1, RECOVERY_TERMINATE)` in Phase 0 mode. | Unsupported recovery policies return deterministic rejection (`status=-1`), not silent `status=0`. |
| **TC-P0-EDGE-08** | N-Side Slot Integrity & Hash Validation (`AC-P0-04`, `F-025`, `F-050`) | Two separate Mock-O cases: (`08a`) `workload_id_hash=0, task_id_hash=0` with valid timings; (`08b`) valid FNV-1a hashes with `duration_us=5000 > deadline_us=1000`. | Both cases rejected pre-activation by `timpani-n` (`TableApplied{success=false}`). |
| **TC-P0-EDGE-09** | Retained Workload Parameter Comparison (`AC-P0-02`, `AC-P0-04`, `F-021`) | Baseline has `W1` (`priority=50`). Test (`a`) `AddSchedInfo(W1)` with `priority=99` (duplicate-ID check), and (`b`) `Replace` with retained `W2` and `priority=99` (`same_parameters()`). | `AddSchedInfo` rejects at duplicate-ID check; `Replace` rejects at `same_parameters()` (`retained workload parameters changed`). |
| **TC-P0-EDGE-10** | Task CPU Affinity / Cgroup Pre-Check (`AC-P0-04`, `F-025`, `F-013`) | Start `sample_apps --bpf` outside `/sys/fs/cgroup/rt-isolated` (`Cpus_allowed=0-1`), then deploy baseline assigning it to isolated CPU 3 followed by `UPD-REPLACE`. | `timpani-n` MUST reject tasks whose `cpus_allowed` excludes `assigned_cpu` pre-activation; L1 TT tasks MUST NOT execute on non-isolated CPUs or leak `tt_runnable_count_map`. |
| **TC-P0-SCAL-01** | High-Density Single-CPU Handover (`AC-P0-01`, `AC-P0-08`, `N-004`, `BVA-12`) | Schedule `24` live TT tasks on 1 isolated CPU (`H=40ms`), then transition `24 → 12 → 24 → 0` (`CLEAR`) across the handover gate. | All 4 transitions apply cleanly within bounded drain timeout (`PROMOTE_BUDGET=16`), zero `kTrialFailed`. |
| **TC-P0-ROB-01** | Quiescence Timeout & OS Policy Invariance (`AC-P0-04`, `AC-P0-08`, `F-026`, `F-032`) | Active task overruns (`21 ms` in `H=20ms`) across 8 hyperperiods. Offer candidate adding a `SCHED_OTHER` (`TS`) process `w_pol`. | Update rejected after 8 boundaries (`no quiescent TT-free window within 8 boundaries`), AND `w_pol` retains its original `SCHED_OTHER` (`TS`) policy with zero side effects. |
| **TC-P0-ROB-02** | Large-Hyperperiod `RECOVERY_STOP` Settlement (`AC-P0-02`, `AC-P0-07`, `F-033`) | Verify `EffectiveRecoveryStopAckTimeout` (`5s..60s` clamp) when `H` approaches or exceeds `60 s` (valid `int32` `period` up to `INT32_MAX`). | Timeout policy and maximum allowed Phase 0 hyperperiod must be consistent so valid schedules cannot guarantee `RECOVERY_STOP` timeout. |
| **TC-P0-ROB-03** | Fault-Monitor Continuity Across Update (`AC-P0-02`, `AC-P0-07`, `F-052` Phase 2 tracking) | Retained `W1` (`max_dmiss=3`) accumulates 2 deadline misses; perform unrelated `ADD(W2)` on another CPU; observe next miss on `W1`. | Informational observation (`SKIP / NOTE`): record whether accumulated `dmiss` continues (`3/3`) or resets (`1/3`, Phase 2 deferral `REQ-011-F-052`). |
| **TC-P0-ROB-04** | Rapid `REMOVE → ADD` Application Continuity (`AC-P0-05`, `F-037`, `F-040`) | With `w1_fast` sleeping in `FUTEX_WAIT` (`100 ms` recheck), execute `REMOVE(W1)` → ACK → `ADD(W1)` → ACK in `< 40 ms`, then measure job count over next `200 ms`. | `w1_fast` resumes cleanly on first post-`ADD` slot without dropped periods (`~10` jobs in `200 ms` at `H=20ms`). |
| **TC-P0-ROB-05** | Stream Disconnect Trial Halt & N Continuity (`AC-P0-06`, `AC-P0-08`, `N-008`) | (a) Terminate `timpani-o` while `W1` runs on `timpani-n`; (b) Terminate `timpani-n` while `timpani-o` is connected, then submit `AddSchedInfo`. | (a) `timpani-n` continues executing `W1` uninterrupted; (b) `timpani-o` logs `result=trial_failed` and rejects post-disconnect submissions (`status=-1`). |
| **TC-P0-RT-01** | RT-Path Purity Verification (`AC-P0-08`, `F-023`, `N-006`) | Static and runtime audit of `TimerMaster::phase0_loop()`, `Phase0RtPort`, `RtEngine`, and Phase 0 `timpani.bpf.c` callbacks. | Zero heap allocations, zero blocking/network/logging I/O, zero `bpf_map_update_elem` syscalls, and zero mutexes held across scheduling decisions on the RT thread. |

---

## 9. Test Execution & Defect Report

- **Target Hardware:** Raspberry Pi 5 (`aarch64`, `6.12.107-rt-timpani-rpi5`, `PREEMPT_RT`, `sched_ext` LEGACY API)
- **Isolated CPUs:** `/sys/fs/cgroup/cpuset.cpus.isolated = 2-3`, `/sys/fs/cgroup/rt-isolated/cpuset.cpus = 2-3`
- **Tested Revision:** `develop_1.0` @ `cc3f5ec` (*Merge pull request #87 from eclipse-timpani/feat/53-event-driven-p1*)
- **Test Runner & Suites:** [scripts/tests/phase0/](../../scripts/tests/phase0/)

### 9.1 Executive Summary

| Partition | Suite | Result | Key Metrics / Notes |
|:--|:--|:--|:--|
| **Unit Tests** | `timpani-o` + `timpani-n` Phase 0 `ctest` | **190/190 active PASS (5 `DISABLED_` bug regressions; 195 total)** | `timpani-o`: `RuntimeTableUpdateTest` 47 PASS / 2 `DISABLED_` (`#97`, `#98`), `RecoveryServiceTest` 6 PASS / 1 `DISABLED_` (`#101`), 6 other suites PASS; `timpani-n`: Prepare 55 PASS / 1 `DISABLED_` (`#99`), BpfLoader 11/11, TtschedShm 24/24, Handover 34 PASS / 1 `DISABLED_` (`#96`), Attempt 13/13. |
| **Integration Tests** | Live Target E2E (`test_phase0_e2e`, 3 rounds, 2 isolated CPUs, 4 `sample_apps --bpf` workers) | **PASS (28/28 transitions)** | 25 applied + 3 rejected; boundary accuracy **`2.5–4.9 µs`**, commit work **`1.9–3.1 µs`**, clean `0↔1` bank flip, strict `+2` `shm_gen`, zero restarts. |
| **Integration Tests** | Pullpiri Black-Box gRPC (`AddSchedInfo` + `EnforceRecoveryPolicy`) vs live `timpani-o` + `timpani-n` | **PARTIAL (Core PASS, 3 defects + 1 enhancement + 1 design note)** | Core `ADD`, `RECOVERY_STOP` (correlated ACK `438.2 ms`, OS policy/affinity intact), concurrent busy, `EP-01/02/05`, `BVA-04/05/06`, log correlation all **PASS**. Exposed `DEF-03` (`#97`), `DEF-04` (`#98`), `DEF-07` (`#101`), enhancement `DEF-06` (`#100`), and `DEF-09`. |
| **Integration Tests** | Direct Timpani-N Validation (`Mock-O` → live `timpani-n`, 28 checks) | **PARTIAL (24/24 baseline PASS, 2 defects found)** | True 2-CPU simultaneous `offset=0`, delta reject, `RecoverySignal` ignore, all 20 `AC-P0-04` rejections (`shm_gen` untouched, reason-checked), N-busy, `CLEAR → ADD` all **PASS**. Exposed `DEF-02` (`#96`) and `DEF-05` (`#99`). |
| **Integration Tests** | Scalability, Robustness & RT-Path Audit (`TC-P0-EDGE-10`, `TC-P0-SCAL-01`, `TC-P0-ROB-01/03/04/05`, `TC-P0-RT-01`) | **PARTIAL (3/5 live PASS, 1 SKIP/NOTE, 3 defects found)** | 24-task single-CPU transition (`24→12→24→0`), rapid `REMOVE→ADD` (`27.7 ms`, zero dropped jobs), disconnect halt & N continuity all **PASS**. Exposed `DEF-01` (`#95`), `DEF-08` (`#102`), `DEF-10` (`#103`); `TC-P0-ROB-03` recorded as `SKIP/NOTE` (`OBS-01`). |

**Findings Summary:** **8 confirmed Phase 0 bugs** (**2 Critical**: `#95`, `#96` N-side; **2 High**: `#97`, `#98`; **4 Medium**: `#99`, `#101`, `#102`, `#103`), **1 spec-change enhancement** (`DEF-06` / `#100`, plus O-side margin check on `#96`), **1 design note** (`DEF-09`), and **3 non-blocking observations** (`OBS-01..03`).

### 9.2 Unit & Component Test Results (`develop_1.0` @ `cc3f5ec` + TC-011 Unit Additions)

| Binary / Suite | Component | Active PASS | `DISABLED_` (Bug Ref) | Total | Notes |
|:--|:--|:-:|:-:|:-:|:--|
| `test_runtime_table_update` (`RuntimeTableUpdateTest`) | `timpani-o` | 47 | 2 (`#97`, `#98`) | 49 | 37 baseline + 10 new EP/BVA/DT/ST PASS; 2 regression tests disabled (`#97` single-CPU, `#98`) |
| `test_recovery_service` (`RecoveryServiceTest`) | `timpani-o` | 6 | 1 (`#101`) | 7 | 5 baseline + 1 new Phase 0 STOP PASS; 1 regression test disabled (`#101`) |
| `SchedInfoServiceTest`, `FaultServiceClientTest`, `GlobalSchedulerTest`, `PublicationCoordinatorTest`, `NodeConfigTest`, `OrchestratorServiceTest` | `timpani-o` | 6 / 6 suites | 0 | 6 suites | Baseline unchanged |
| `test_phase0_prepare` (`Phase0PrepareTest`) | `timpani-n` | 55 | 1 (`#99`) | 56 | 51 baseline + 4 new EP/BVA PASS; 1 regression test disabled (`#99`) |
| `test_bpf_loader` (`BpfLoaderBankTest`) | `timpani-n` | 11 | 0 | 11 | Baseline unchanged |
| `test_libttsched` (`TtschedShmTest`) | `timpani-n` / `libttsched` | 24 | 0 | 24 | Baseline unchanged |
| `test_phase0_handover` (`Phase0HandoverTest`) | `timpani-n` | 34 | 1 (`#96`) | 35 | 30 baseline + 4 new BVA/DT/ST PASS; 1 regression test disabled (`#96` N-side) |
| `test_phase0_attempt` (`Phase0AttemptTest`) | `timpani-n` | 13 | 0 | 13 | Baseline unchanged |
| **Phase 0 Unit Total** | **`timpani-o` + `timpani-n`** | **190** | **5** | **195** | **0 FAIL in CI; all 5 disabled tests compile and link to tracked bug issues** |

### 9.3 Integration & Black-Box Target Test Results

| TC ID | Description | Status | Observed Evidence on RPi5 | Issue / Ref |
|:--|:--|:--:|:--|:--|
| **BL-01** | `UPD-REPLACE` on live multi-workload table (3 rounds) | **PASS** | `test_phase0_e2e`: `rtu-p0-1..28`, `2.5–4.9 µs` boundary error, `active_bank 0↔1`, zero restarts | — |
| **BL-02** | `UPD-ADD` via `AddSchedInfo` gRPC | **PASS** (with caveat) | Works when appended alphabetically & same period; fails on shorter period / earlier ID | `DEF-03` (`#97`), `DEF-04` (`#98`) |
| **BL-03** | `UPD-REMOVE` & `EnforceRecoveryPolicy(RECOVERY_STOP)` | **PASS** | `rpc=0` in `438.2 ms` strictly after `rtu-p0-3` applied (`+2.6 µs`); `w2_task` removed from SHM; PID/policy (`#7`)/affinity (`2-3`) intact | — |
| **BL-04** | `UPD-CLEAR` → `UPD-ADD` / `UPD-REPLACE` resume | **PASS** | Empty table applied (`n_tasks=0`, `E/H` retained), immediate resume on next `ADD`/`REPLACE` | — |
| **BL-05** | Pre-activation rejections (`AC-P0-04`) | **PASS** (20/20 base) | All 20 invalid O/N cases rejected with expected reason & `shm_gen` unchanged; gaps in `#95/#96/#99` | `#95`, `#96`, `#99` |
| **BL-06** | App SHM integrity & withdrawal (`libttsched`) | **PASS** | Even `shm_gen` transitions (`4,6,8..52`), `w1_fast` 151 jobs / `w1_anchor` 75 / `w2_task` 58 / `w3_task` 5, zero restarts | — |
| **BL-07** | Full-snapshot only, `RecoverySignal` ignored, single-flight busy | **PASS** | Delta rejected (`delta update is outside Phase 0`); `RecoverySignal` ignored; O & N concurrent requests rejected with `busy: update in progress` | — |
| **BL-08** | `[RTU-P0]` log correlation & planned/actual timestamps | **PASS** | O & N logs correlate `node_id`, `table_id`, `op`, `target_workloads`, `planned_boundary_ns`, `actual_apply_ns`, `commit_work_ns`, `result` | `#100` (enhancement) |
| **BL-11** | Multi-CPU simultaneous `offset=0` & repeatability | **PASS** | `mock-1` (`w1_fast` CPU 2 + `w2_task` CPU 3 at `offset=0`) applied cleanly (`+3.8 µs`); 3-round `test_phase0_e2e` repeatable | — |
| **EP-01 / 02 / 05** | Reject CBS, non-harmonic / `min_LCM ∤ H`, duplicate-ID `Add` & `Replace` MODIFY | **PASS** | All returned `status=-1` / `TableApplied{false}` with expected reasons (`Replace` `same_parameters()` covered in unit tests) | — |
| **BVA-01..08** | Capacity (`33` tasks, `2049` slots), CPU (`0, 64`), ID (`0, 15, 16`, non-ASCII), `TaskInfo` timings, `U_tt > 0.78`, `offset+dur > H`, `E/H` bounds | **PASS** | Exact `15`-byte ID passed; every out-of-range boundary rejected pre-activation with expected reason | — |
| **ST-01-I1 / ST-02-I1** | Concurrent request rejection at O (staged) & N (in-flight) | **PASS** | Second request rejected immediately (`busy: update in progress`), first applied cleanly | — |
| **TC-P0-EDGE-01** | Margin boundary (`H - tt_free = 900 µs < 1 ms`) + `CLEAR` | **FAIL** | `mock-tight900` applied (`shm_gen=14`), then `mock-clear-after-lock` rejected permanently | **`DEF-02` (`#96`, Critical)** |
| **TC-P0-EDGE-02** | Reuse removed task name under new workload after `STOP` | **NOTE** | Rejected (`task identity belongs to another workload in this trial`) | `DEF-09` |
| **TC-P0-EDGE-03** | 2-CPU placement policy (unused-first / least-loaded) | **FAIL** | All workloads packed onto `CPU 3` (`partitions=1`), leaving `CPU 2` idle | **`DEF-04` (`#98`, High)** |
| **TC-P0-EDGE-05** | Newline (`0x0a`) in `task_id` | **NOTE (Enhancement)** | Accepted per current `DDR-011` (`0x01..0x7f`), splits `[RTU-P0]` log line (`reason=task not found: bad`) | **`DEF-06` (`#100`, Enhancement)** |
| **TC-P0-EDGE-06** | `UPD-ADD` with shorter harmonic period or earlier ID | **FAIL** | Both `ADD(W2, 5ms)` and `ADD(W3, 10ms)` rejected (`generated schedule moves retained workload slots`) | **`DEF-03` (`#97`, High)** |
| **TC-P0-EDGE-07** | `RECOVERY_RESTART` / `RECOVERY_TERMINATE` in Phase 0 | **FAIL** | Both silently returned `status=0` | **`DEF-07` (`#101`, Medium)** |
| **TC-P0-EDGE-08a/b** | (`08a`) Zero hashes (`0`); (`08b`) `duration_us > deadline_us` at N | **FAIL** | Accepted and applied instead of rejecting pre-activation | **`DEF-05` (`#99`, Medium)** |
| **TC-P0-EDGE-09** | Non-Phase-0 field (`priority=99`) changed on retained workload | **NOTE** | `AddSchedInfo(W1)` rejects at duplicate-ID check (`phase0_runtime.cpp:437`); `Replace` rejects at `same_parameters()` (`phase0_runtime.cpp:460`, unit-tested) | `DEF-09` |
| **TC-P0-EDGE-10** | TT worker outside `rt-isolated` (`Cpus_allowed=0-1`) | **FAIL** | Accepted; tasks ran on CPU 1; `tt_runnable_count_map[3]` leaked to `3`, blocking all future updates | **`DEF-01` (`#95`, Critical)** |
| **TC-P0-SCAL-01** | 24 TT tasks on 1 CPU transitioning `24 → 12 → 24 → 0` | **PASS** | All 4 transitions applied cleanly (`scal-1..4`, `success=True`) | — |
| **TC-P0-ROB-01** | 8-boundary quiescence timeout & OS policy invariance | **FAIL** | `rob1-2` rejected (`no quiescent TT-free window within 8 boundaries`), but `w_pol` policy mutated `TS → #7` (`SCHED_EXT`) | **`DEF-08` (`#102`, Medium)** |
| **TC-P0-ROB-03** | `FaultMonitor` DMISS continuity across unrelated update | **SKIP / NOTE (Ph 2)** | `dmiss` reached `2/3`, reset back to `1/3` after unrelated `ADD(W2)` (`REQ-011-F-052` deferred to Phase 2) | `OBS-01` |
| **TC-P0-ROB-04** | Rapid `REMOVE → ADD` within `100 ms` futex recheck | **PASS** | `dt=27.7 ms`, `w1_fast` executed `10` jobs in next `200 ms` (`H=20 ms`), zero dropped jobs | — |
| **TC-P0-ROB-05** | Disconnect trial halt (O) & execution continuity (N) | **PASS** | N ran `15` jobs during O termination; O logged `trial_failed` and returned `-1` post-disconnect | — |
| **TC-P0-RT-01** | RT-path purity (`phase0_loop`, `RtEngine`, BPF callbacks) | **FAIL** | Zero userspace allocs/mutexes/logging; **2 `bpf_map_update_elem` syscalls** on RT thread per slot fire | **`DEF-10` (`#103`, Medium)** |

### 9.4 Confirmed Defect & Enhancement Log

#### `DEF-01` [CRITICAL / BUG `#95`] — Missing TT `cpus_allowed` Pre-Check + `stopping()` CPU Mismatch Leaks `tt_runnable_count_map`
- **Traceability:** `TC-P0-EDGE-10`, `AC-P0-01`, `AC-P0-04`, `REQ-011-F-013`, `REQ-011-F-025`, `LLD-011:83` (Related: `#86`)
- **Location:** `timpani-n/src/bpf/timpani.bpf.c:913`, `timpani-n/src/bpf/timpani.bpf.c:1029-1030`, `timpani-n/src/phase0_prepare.cpp`
- **Observed:** When TT worker processes (`w1_fast`, `w1_anchor`, `w2_task`) start with `Cpus_allowed=0-1` (outside `/sys/fs/cgroup/rt-isolated`):
  1. `prepare_table()` accepts the table without verifying that each PID's `Cpus_allowed` permits `assigned_cpu` (CPU 3).
  2. Kernel `sched_ext` silently executes all 3 L1 TT tasks on non-isolated **CPU 1** (isolation breach).
  3. `enqueue()` increments `tt_runnable_count_map[meta->assigned_cpu]` (`[3]`), whereas `stopping()` calls `mark_tt_not_runnable(meta, bpf_get_smp_processor_id())` (`[1]`), failing decrement (`[1] == 0`), leaving `meta->tt_runnable = 1` and `tt_runnable_count_map[3] = 3` permanently (confirmed via `bpftool map dump`).
  4. Every subsequent update fails with `no quiescent TT-free window within 8 boundaries`.
- **Expected:** (a) `stopping()` MUST decrement `meta->assigned_cpu` (per `LLD-011:83`), and (b) `prepare_table()` MUST reject any TT task whose `/proc/<pid>/status` `Cpus_allowed` excludes its `assigned_cpu`.

#### `DEF-02` [CRITICAL / BUG `#96`] — N-Side Accepting Candidate Table with `< 1 ms` TT-Free Margin Locks Out All Future Updates (Including `UPD-CLEAR`)
- **Traceability:** `TC-P0-EDGE-01`, `BVA-09`, `AC-P0-01`, `AC-P0-03`, `REQ-011-F-005`, `REQ-011-F-025`
- **Location:** `timpani-n/src/phase0_handover.cpp:327-335`
- **Observed:** `mock-tight900` (`H=20000 µs`, slot `offset=18500, dur=600` → `900 µs` TT-free margin) was accepted and applied (`active_bank=0 shm_gen=14 result=applied`) because `arm_handover()` only checks `active->tt_free_offset_ns`, never the candidate's own margin (and skips the check entirely when `active == nullptr`). Immediately afterward, `mock-clear-after-lock` (`UPD-CLEAR`) was rejected with `TT-free window is shorter than the handover margin`.
- **Expected:** `timpani-n` MUST reject any candidate (including initial tables) whose `H - candidate.tt_free_offset_ns < kHandoverMarginNs` pre-activation.
- **Note (O-side):** `SRS-011 §2` currently treats the TT-free margin as a test-configuration precondition rather than an O validation rule; adding an O-side candidate margin check is tracked as a follow-up enhancement on `#96` pending `SRS-011` update.

#### `DEF-03` [HIGH / BUG `#97`] — `GlobalScheduler` Re-Sorting Shifts Retained Slots and Causes Valid `UPD-ADD` Requests to Fail
- **Traceability:** `TC-P0-EDGE-06`, `AC-P0-02`, `REQ-011-F-003`, `REQ-011-F-021`
- **Location:** `timpani-o/src/global_scheduler.cpp`, `timpani-o/src/phase0_runtime.cpp`
- **Observed:** With confirmed `{W1(10ms), W_15_bytes_max!(10ms)}` on a CPU:
  - `ADD(W2, period=5ms)` (harmonic divisor of `H=10ms`) failed: `reason=generated schedule moves retained workload slots`.
  - `ADD(W3, period=10ms)` (identical period, `"W3" < "W_15_bytes_max!"`) also failed with the same reason, while `ADD(W_busy, period=10ms)` (`"W_busy" > "W_15_bytes_max!"`) succeeded.
- **Expected:** Phase 0 `UPD-ADD` must preserve retained workloads' existing slots on the same CPU (by fixing retained slot offsets during placement).

#### `DEF-04` [HIGH / BUG `#98`] — CPU Placement Uses Descending First-Fit Instead of Unused-First / Least-Loaded Policy
- **Traceability:** `TC-P0-EDGE-03`, `AC-P0-02`, `AC-P0-08`, `SRS-011 REQ-RTU-P0-F-003`, `DDR-011 D-P0-02`
- **Location:** `timpani-o/src/global_scheduler.cpp:278-369`
- **Observed:** Across isolated CPUs `[2, 3]`, all workloads (`W1`, `W2`, `W3`, `W_15_bytes_max!`, `W_busy`, `W_reuse`) were packed onto `CPU 3` (`partitions=1`), leaving `CPU 2` completely unused.
- **Expected:** Assign new workloads to unused isolated CPUs first, then least-loaded isolated CPU.

#### `DEF-05` [MEDIUM / BUG `#99`] — `timpani-n` `prepare_table()` Accepts Zero Hashes and `duration_us > deadline_us`
- **Traceability:** `TC-P0-EDGE-08a`, `TC-P0-EDGE-08b`, `AC-P0-04`, `REQ-011-F-025`, `REQ-011-F-050`
- **Location:** `timpani-n/src/phase0_prepare.cpp:367-392`
- **Observed:** Tables carrying `workload_id_hash=0`/`task_id_hash=0` or `duration_us=5000 > deadline_us=1000` were accepted and activated (`active_bank=1 shm_gen=12 result=applied`).
- **Expected:** Reject `duration_us > deadline_us` and verify non-zero / valid FNV-1a hashes pre-activation.

#### `DEF-06` [ENHANCEMENT `#100`] — Restrict Control Characters (`< 0x20`, `0x7f`) in Identifiers to Prevent `[RTU-P0]` Log Splitting
- **Traceability:** `TC-P0-EDGE-05`, `AC-P0-07`, `REQ-011-F-042`, `DDR-011 §7`
- **Location:** `timpani-o/src/phase0_runtime.cpp:22`, `timpani-n/src/phase0_prepare.cpp:35`
- **Observed:** `AddSchedInfo(W_nl, task="bad\nname")` returned `status=0`, was staged and sent to `timpani-n`, and emitted split log entry `reason=task not found: bad` (with `name` on next line). Because `DDR-011` currently defines identifiers as *"unique ASCII of 1–15 bytes"* (`0x01..0x7f`), accepting `0x0a` follows the current spec.
- **Proposed Enhancement:** Update `DDR-011` and `valid_identifier()` to restrict identifiers to printable non-whitespace ASCII (`0x21..0x7e`) or reject control characters (`< 0x20`, `0x7f`).

#### `DEF-07` [MEDIUM / BUG `#101`] — Unsupported Recovery Policies (`RECOVERY_RESTART`, `RECOVERY_TERMINATE`) Silently Return `status=0`
- **Traceability:** `TC-P0-EDGE-07`, `AC-P0-06`, `REQ-011-F-009`
- **Location:** `timpani-o/src/recovery_service.cpp:24-69`
- **Observed:** Both `EnforceRecoveryPolicy(W1, RECOVERY_RESTART)` and `EnforceRecoveryPolicy(W1, RECOVERY_TERMINATE)` returned `status=0` in Phase 0 mode without rejecting or taking action.
- **Expected:** Reject unsupported recovery policies explicitly (`status=-1`) in Phase 0 mode.

#### `DEF-08` [MEDIUM / BUG `#102`] — `ensure_tasks_sched_ext()` Mutates Candidate OS Policy Before Handover and Leaks `SCHED_EXT` on Rejection
- **Traceability:** `TC-P0-ROB-01`, `AC-P0-04`, `AC-P0-08`, `REQ-011-F-026`, `REQ-011-F-032`
- **Location:** `timpani-n/src/bpf_loader.cpp:450-459`
- **Observed:** When `rob1-2` was rejected after 8 boundaries (`no quiescent TT-free window within 8 boundaries`), candidate task `w_pol` (originally `SCHED_OTHER` / `TS`) was left permanently mutated to `SCHED_EXT` (`#7`).
- **Expected:** Restore original scheduling policy on `discard_staged_bank()` (or switch only when commit succeeds) so rejected updates leave zero side effects.

#### `DEF-09` [LOW / DESIGN] — Permanent `task_workloads` Lock-In After Removal & `same_parameters()` Raw Proto Equality on `Replace`
- **Traceability:** `TC-P0-EDGE-02`, `TC-P0-EDGE-09`, `AC-P0-02`, `REQ-011-F-032`, `REQ-011-F-021`
- **Location:** `timpani-o/src/phase0_runtime.cpp:82-91`, `timpani-o/src/phase0_runtime.cpp:437`, `timpani-o/src/phase0_runtime.cpp:460`, `timpani-o/src/phase0_runtime.cpp:600-603`
- **Observed:** (a) After `RECOVERY_STOP(W2)`, reusing `"w2_task"` under `"W3"` failed (`task identity belongs to another workload in this trial`). (b) On `AddSchedInfo(W1)` with `priority=99`, rejection occurs at the duplicate-ID check (`phase0_runtime.cpp:437`, never reaching `same_parameters()`). On `Replace` (`Phase0TestPeer::Replace`, unit-tested), changing non-Phase-0 `priority=99` on a retained workload is rejected by `same_parameters()` (`phase0_runtime.cpp:460`) because it compares raw `SerializeAsString()`.
- **Note:** Confirm whether `task_workloads` trial lock-in is intentional and whether `same_parameters()` on `Replace` should compare only Phase 0-relevant fields if non-TT metadata may vary.

#### `DEF-10` [MEDIUM / BUG `#103`] — Two `bpf_map_update_elem` Syscalls Executed Per TT Slot Fire on Priority-99 RT Thread
- **Traceability:** `TC-P0-RT-01`, `AC-P0-08`, `REQ-011-F-023`, `REQ-011-N-006`, `LLD-011 §6`
- **Location:** `timpani-n/src/timer_master.cpp:75-79`, `timpani-n/src/bpf_loader.cpp:364-372`
- **Observed:** `Phase0RtPort::fire()` calls `bpf_.update_current_slot()` (`current_slot_map`, unused anywhere in `timpani.bpf.c`) and `bpf_.update_next_tt_start()` on every slot wakeup, executing `sys_bpf(BPF_MAP_UPDATE_ELEM)` (which allocates kernel `GFP_USER` temporary buffers) from the `SCHED_FIFO` prio-99 RT thread.
- **Expected:** Remove unused `update_current_slot()` and move `next_tt_start` publication off `sys_bpf` (e.g., mmap'd `.bss` array).

### 9.5 Non-Blocking Observations (Tracked for Later Phases)

- **`OBS-01` (`TC-P0-ROB-03`, Phase 2 `REQ-011-F-052`):** Confirmed live that `FaultMonitor::clear_state()` resets accumulated DMISS counts (`2/3 → 1/3`) for unaffected retained workloads on every update. Deferred to Phase 2 per `REQ-011` §5.4.
- **`OBS-02` (`TC-P0-EDGE-04`):** Initial Phase 0 table ships with `epoch_ns = 0` (Unix-epoch-aligned `k * H`), because Phase 0 bypasses `PublicationCoordinator`. Consistent across updates in single-node Phase 0; requires synchronized epoch in Phase 1 multi-node.
- **`OBS-03` (`TC-P0-ROB-02`):** `ValidatePhase0Workloads()` accepts `period` up to `INT32_MAX` (~35.7 min), while `EffectiveRecoveryStopAckTimeout()` caps at `60 s`; periods `> 60 s` will exceed the `RECOVERY_STOP` wait deadline if next boundary is `> 60 s` away.
