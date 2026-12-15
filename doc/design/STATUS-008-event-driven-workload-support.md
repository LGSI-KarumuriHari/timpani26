<!--
SPDX-FileCopyrightText: Copyright 2026 LG Electronics Inc.
SPDX-License-Identifier: MIT
-->

# STATUS-008: Event-Driven Workload Support — P1 Implementation and Verification Status

**Date:** 2026-12-14
**Status:** Living record, v1.1
**Author:** Human + AI
**Parent documents:** [REQ-008](REQ-008-event-driven-workload-support.md), [SRS-008](SRS-008-event-driven-workload-support.md), [DDR-008](DDR-008-event-driven-workload-support.md)

> This file records state, not scope. The scope of each item (its phase) is set by [REQ-008](REQ-008-event-driven-workload-support.md) section 0.1 and [DDR-008](DDR-008-event-driven-workload-support.md) decision D-26.
> Baseline: develop_1.0 at `cc3f5ec` (PR #87 merged), plus the open PR #104 (`50cbfd7`) and PR #105 (`69f4460`). The tree `6d81e41` holds both and is the tree of run T-5.
> Method: code reading and the target runs reported on [Issue #53](https://github.com/eclipse-timpani/timpani26/issues/53). A row is not a test result unless its Target column names a run.
> This file is updated by each pull request that changes a row.

---

## Summary

- Phases in SRS-008: P1 57, `P1*` 34, P2 27, withdrawn 4 (122 IDs).
- State of the 122 IDs: Merged 60, Partly 32, Not built 15, Not checked 6, PR #104 4, PR #105 1, n/a (withdrawn) 4. The Note of each Partly row says what is missing.
- Open P1 gaps (detail in section 4): there is no CPU affinity check; the previous Event object is not closed at daemon start (FR-N-029, AC-008-15); a lone CBS task over budget is throttled at most once per wake-up (#84, AC-008-03); the per-workload DMISS gate, late binding and fault identity are in open PR #104; the FCW sample on the Event API is in open PR #105. The admission formula, the fault time in the report to Pullpiri (DDR-008 D-29), the Job record, the `DETECTED_LATE` and `LATE_COMPLETION` flags and the trace records are P2 (SRS-008 section 1.6; REQ-008 section 5.1 for the Job record and `LATE_COMPLETION`), so they are not listed as P1 gaps.
- Known issues: #84 (a lone CBS task over budget is throttled at most once per wake-up), #86 (TT runnable count leak), #88 (TT job stalled behind a CBS task, seen in T-2).

---

## 1. Legend

| Column | Values |
|:--|:--|
| Phase | P1; `P1*` (basic part in P1, rest in P2; the cut is in SRS-008 section 1.6); P2; withdrawn. |
| State | Merged (in develop_1.0, PR #87); PR #104; PR #105 (only in that open PR); Partly (the Note says what is missing); Not built; Not checked (not verified in this review); n/a (withdrawn). For a `P1*` row the State is about its P1 part. |
| Where | Files relative to the repository root, without line numbers. "(PR #104)" or "(PR #105)" means the file exists only in that open PR. |
| Target | The run that shows the row on a target (see the runs below). "-" means no run shows it. |

Target runs (reported on Issue #53, three devices: x86 RT, Raspberry Pi 5 with Ubuntu, Raspberry Pi 5 with Pi OS):

| Run | What it covers | Verdict |
|:--|:--|:--|
| T-1 | Event core on source `1678138`: normal case, deadline miss, MIT burst, queue full, stop; 12 of 12 unit-test programs pass. | [7507603965](https://github.com/eclipse-timpani/timpani26/issues/53#issuecomment-7507603965) (earlier verdict 7505747691) |
| T-2 | Three-round P1 run verification on the #87 head `581bb2e`; 81 runs. Found the TT stall behind a CBS task (issue #88). | [7540824664](https://github.com/eclipse-timpani/timpani26/issues/53#issuecomment-7540824664) |
| T-3 | First run of the follow-up tree `e15c350`: five wrong L2 inputs rejected with a reason, stored workload kept, late binding 0.21 to 0.33 s after the last start, fault lines name task and node time. | [7686896750](https://github.com/eclipse-timpani/timpani26/issues/53#issuecomment-7686896750) |
| T-4 | Re-run: an event-driven task alone (no TT) is placed, registered and run on its table CPU; RT threads of the FCW sample make no write, send or socket call. | [7690852393](https://github.com/eclipse-timpani/timpani26/issues/53#issuecomment-7690852393) |
| T-5 | Confirmation run on `6d81e41`: 18 of 18 unit-test programs; FCW normal case and overrun case; BUDGET_EXCEED delivered to TIMPANI-O; one DMISS report per device. | [7696042560](https://github.com/eclipse-timpani/timpani26/issues/53#issuecomment-7696042560) |

Not shown on any target: the per-workload DMISS gate refusing a second report; NO_CPU and NON_HARMONIC rejects; any quantitative result (latency, jitter, overrun or histogram bounds).

---

## 2. Requirements (SRS-008)

### 2.1 Common (FR-G)

| ID | Phase | State | Where (code, tests) | Target | Note |
|:--|:--|:--|:--|:--|:--|
| FR-G-001 | P1 | Merged | timpani-o/src, timpani-o/proto, timpani-n/src | - | Grep review only: no middleware identifiers found. |
| FR-G-002 | P1 | Merged | sample-apps/CMakeLists.txt, timpani-n/src/evt_shm_owner.h, timpani-n/tests/test_evt_runtime.cpp | T-1 | No `ttsched_evt` identifier in the merged trees. |
| FR-G-003 | P1 | Merged | timpani-n/src/bpf/timpani.bpf.c, timpani-n/src/evt_fault_poller.cpp | - | No run of an L2 task without Events is shown on a device. |

### 2.2 TIMPANI-O (FR-O)

| ID | Phase | State | Where (code, tests) | Target | Note |
|:--|:--|:--|:--|:--|:--|
| FR-O-001 | P1 | Merged | timpani-o/proto/schedinfo.proto, timpani-o/src/schedinfo_service.cpp | T-3 | TaskInfo has no MIT field; the task period is the MIT (DDR-008 D-29). A dedicated MIT field is P2. |
| FR-O-002 | P2 | Not built | - | - | All tasks share one temporal level. |
| FR-O-003 | P1 | PR #104 | timpani-o/src/schedinfo_service.cpp (PR #104) | T-3 | L2 parameter checks (name, MIT, runtime, deadline) are in PR #104 only. |
| FR-O-004 | P1* | Partly | timpani-o/src/global_scheduler.h | T-3 | The reject reason codes (PARAM_INVALID, UTIL_EXCEEDED, NO_CPU, NON_HARMONIC) are only in open PR #104; T-3 shows five wrong inputs rejected with a reason. DEADLINE_INFEASIBLE is P2. |
| FR-O-005 | P1 | PR #104 | timpani-o/src/schedinfo_service.cpp | T-3 | On develop_1.0 a failed update removes the stored workload. Open PR #104 puts the stored workload back; T-3 shows the stored workload kept after a rejected request. |
| FR-O-010 | P1 | Merged | timpani-o/src/schedinfo_service.cpp, timpani-o/src/global_scheduler.cpp | T-4, T-5 | Runtime maps to the CBS budget; deadline defaults to the period. |
| FR-O-011 | P1 | Merged | timpani-o/src/global_scheduler.cpp, timpani-o/src/global_scheduler.h | - | Per-CPU utilisation check is in code; no target run names it. |
| FR-O-012 | P2 | Not built | - | - | No window-maximum or B_tt function. |
| FR-O-013 | P1* | PR #104 | timpani-o/src/schedinfo_service.cpp (PR #104) | - | The D <= MIT check is in open PR #104. The admission formula and DEADLINE_INFEASIBLE (P2) are not built. |
| FR-O-014 | P1 | Partly | timpani-o/src/global_scheduler.cpp, timpani-o/src/global_scheduler.h (limit in PR #104) | - | Worst-fit placement with a per-CPU check; the limit of 16 L2 tasks per CPU is in PR #104. |
| FR-O-015 | P1 | Partly | timpani-o/src/global_scheduler.cpp, timpani-o/src/phase0_runtime.cpp | - | Hyperperiod is taken from TT periods only; the table value was not read on a target. |
| FR-O-016 | P1* | Merged | timpani-o/src/global_scheduler.cpp, timpani-o/proto/node_control.proto | - | L2 entries are published in `CbsConfig` with budget, period, deadline and `current_limit`. The separate EVENT_DRIVEN layer and the MIT and CPU fields (P2) are not built; every layer is TIME_TRIGGERED. The table values were not read on a target. |
| FR-O-017 | P2 | Not built | - | - | Whether an L2-only change starts a new generation is not traced. |
| FR-O-018 | P2 | Not built | - | - | Publish step for L2 changes was not traced. |
| FR-O-020 | P1 | Merged | timpani-o/src/fault_type_map.h, timpani-o/src/orchestrator_service.cpp | T-1, T-5 | Explicit fault type map; UNKNOWN is the default. |
| FR-O-021 | P2 | Merged | timpani-o/src/fault_client.cpp, timpani-o/src/fault_client.h | - | Retry queue of 1024 entries; non-blocking reception is not checked. |
| FR-O-022 | P1 | Merged | timpani-o/src/global_scheduler.cpp | T-4 | CBS placement uses the CPUs of the node config; TT is not needed. |

### 2.3 TIMPANI-N (FR-N)

| ID | Phase | State | Where (code, tests) | Target | Note |
|:--|:--|:--|:--|:--|:--|
| FR-N-001 | P2 | Not checked | - | - | Incremental diff logic not located. |
| FR-N-002 | P1 | Merged | timpani-n/src/bpf_loader.cpp, timpani-n/tests/test_evt_runtime.cpp | T-4 | Event-driven task is placed and run on its table CPU. |
| FR-N-003 | P1 | Partly | timpani-n/src/evt_shm_owner.h, timpani-n/src/late_binding.h (PR #104) | T-3 | Generation counter is on develop_1.0; the unresolved list and re-identification are in PR #104. |
| FR-N-004 | P2 | Partly | timpani-n/src/evt_shm_owner.h | - | Generation is instance and bind counter; no check for a thread that disappears. |
| FR-N-005 | P1* | Partly | timpani-n/src/evt_runtime.cpp, timpani-n/src/main.cpp | T-1 | Stop deactivates the source (T-1); clearing of CBS state on removal is not traced. |
| FR-N-006 | P2 | Not checked | - | - | Not checked in the timer master or table apply path. |
| FR-N-025 | P2 | Not checked | - | - | Not checked. |
| FR-N-007 | P1 | Merged | timpani-n/src/task_registry.h, timpani-n/test/test_task_registry.cpp | - | Task identity from /proc comm and TID; unit tests only. |
| FR-N-029 | P1* | Partly | timpani-n/src/evt_shm_owner.cpp, sample-apps/src/timpani_evt_shm_proto.h | T-1 | Activation, closing on removal and STOP, and the generation check are built. Not built (P1): the start-up handling of the previous object; at daemon start the old `/timpani_evt` object is unlinked without invalidation, closing sweep or wake-up (HLD-008 and LLD-008, differences tables). DETECTED_LATE (P2) is not built. |
| FR-N-033 | P1 | Not built | - | - | No CPU affinity check in either tree. |
| FR-N-010 | P1 | Merged | timpani-n/src/replenisher.h, timpani-n/src/replenish_kicker.cpp | - | Replenisher runs at SCHED_FIFO priority 98; no target run names it. |
| FR-N-011 | P1 | Partly | timpani-n/src/replenisher.h, timpani-n/src/timer_master.cpp | - | Priority 98 for the replenisher and 99 for the timer master; the no-heap and no-I/O rule is not checked. |
| FR-N-027 | P1* | Merged | timpani-n/src/deadline_monitor.h, timpani-n/src/deadline_monitor.cpp | T-1, T-5 | The scan thread detects misses and counts each once; the miss record path (P2) is not checked. |
| FR-N-028 | P1 | Partly | sample-apps/src/timpani_evt_shm_proto.h, timpani-n/src/deadline_monitor.cpp | T-1 | The compare-and-swap for MISSED and the worker-end path are in `timpani_evt_shm_proto.h`; the four-way check is not traced, and LATE_COMPLETION (P2) is not built. |
| FR-N-012 | P1* | Partly | timpani-n/src/evt_fault_poller.cpp, timpani-n/src/dmiss_report_gate.h (PR #104) | T-1, T-5 | One DMISS report per device in T-5 (run on `6d81e41`, which includes open PR #104); the per-workload gate is in PR #104 and its refusal of a second report is not shown on a target. |
| FR-N-013 | P1 | Merged | timpani-n/src/bpf/timpani.bpf.c, timpani-n/test/test_fault_monitor.cpp | T-5 | BUDGET_EXCEED is emitted once per throttle episode; delivery is shown (T-5). |
| FR-N-014 | P1 | Merged | timpani-n/src/evt_fault_poller.cpp, sample-apps/src/timpani_evt_shm.h | T-1 | MIT violations are counted per window and reported. |
| FR-N-031 | P1* | Merged | timpani-n/src/evt_fault_poller.cpp, timpani-n/src/evt_fault_poller.h | T-1, T-3, T-5 | The count path and the current-registration rule are built. The detail path, its drop count and the flags (P2) are not built. Fault identity is FR-N-015 (PR #104). |
| FR-N-032 | P1 | Partly | timpani-n/src/main.cpp | T-4 | Replenisher and Event runtime start independently of the table; full independence not traced. |
| FR-N-015 | P1 | Partly | timpani-n/src/main.cpp, timpani-n/src/fault_identity.h (PR #104) | T-3 | Task identity is set on develop_1.0; node identity and time come with PR #104. The time is in the report from TIMPANI-N to TIMPANI-O only; the report to Pullpiri has no time field (DDR-008 D-29). |
| FR-N-020 | P1* | Merged | sample-apps/src/timpani_evt_shm.h | T-1, T-5 | Per-source DMISS and MIT violation counters are in the slot; BUDGET_EXCEED is reported with a count. Budget use per execution interval (P2) is not built. |
| FR-N-021 | P2 | Partly | sample-apps/src/timpani_evt_shm.h | - | Only the worst response time value exists; no histogram. |
| FR-N-022 | P2 | Not built | - | - | No trace channel. |
| FR-N-023 | P2 | Not checked | - | - | NodeStatus exists in timpani-o; L2 summary content not checked. |
| FR-N-024 | P2 | Partly | timpani-n/src/timer_master.cpp | - | Jitter statistics go to stdout; no trace output. |
| FR-N-026 | P1* | Merged | sample-apps/src/timpani_evt_shm.h | T-1 | Cumulative counters are kept; the periodic snapshot on a trace channel (P2) is not built. |
| FR-N-030 | P1* | Merged | sample-apps/src/timpani_evt_shm.h, timpani-n/src/evt_shm_owner.h | T-1 | Counters and reference values are kept. The reader-side clamp of `pending` (FR-N-030(d)) is not found; it is not in the P1 part of SRS-008 section 1.6. |

### 2.4 BPF scheduler (FR-B)

| ID | Phase | State | Where (code, tests) | Target | Note |
|:--|:--|:--|:--|:--|:--|
| FR-B-001 | P1 | Merged | timpani-n/src/bpf/job_fsm.h, timpani-n/src/bpf/maps.h | - | Job waiting and active states; unit tests only. |
| FR-B-002 | P1 | Merged | timpani-n/src/bpf/job_fsm.h, timpani-n/src/bpf/timpani.bpf.c | - | Unit tests only. |
| FR-B-003 | P1* | Merged | timpani-n/src/bpf/timpani.bpf.c, timpani-n/src/bpf/job_fsm.h | - | Sleep closes the interval (unit tests only); the t_sleep record (P2) is not built. |
| FR-B-004 | P1 | Merged | timpani-n/src/bpf/timpani.bpf.c, timpani-n/src/bpf/job_fsm.h | - | Interval boundaries come from scheduler events only; unit tests only. |
| FR-B-005 | P1 | Merged | timpani-n/src/bpf/job_fsm.h, timpani-n/src/bpf/timpani.bpf.c | - | Unit tests only. |
| FR-B-006 | withdrawn | n/a | - | - | Withdrawn; the MIT fault type is retired and never emitted. |
| FR-B-024 | P1* | Merged | timpani-n/src/bpf/timpani.bpf.c | - | BPF makes no DMISS or MIT decision (FAULT_DMISS is TT only); the interval trace record (P2) is not built. |
| FR-B-010 | P1 | Partly | timpani-n/src/bpf/timpani.bpf.c, timpani-n/src/bpf/l2_queue.h | T-4 | Per-CPU queues are used; a task goes to the global queue when no server exists, its CPU is not isolated, or it cannot move there. |
| FR-B-011 | P1 | Merged | timpani-n/src/bpf/timpani.bpf.c | - | A TT task on the CPU blocks CBS dispatch. The TT stall behind a CBS task seen in T-2 is issue #88 and is not attributed to this gate. |
| FR-B-012 | P1* | Merged | timpani-n/src/bpf/job_fsm.h | - | Charge uses nanosecond carry (unit tests); the overrun bound is not measured. |
| FR-B-013 | P1 | Partly | timpani-n/src/bpf/job_fsm.h, timpani-n/src/bpf/timpani.bpf.c | T-5 | Throttle on exhaustion is built; a lone CBS task is throttled at most once per wake-up (issue #84; option `TIMPANI_SCX_ENQ_LAST` is OFF by default). |
| FR-B-014 | P1* | Merged | timpani-n/src/bpf/job_fsm.h, timpani-n/src/bpf/maps.h | - | Replenishment rules are built with `CBS_ACT_TOL_US` 50; the consumption bound is not measured. |
| FR-B-015 | P1 | Merged | timpani-n/src/bpf/timpani.bpf.c, timpani-n/src/replenish_kicker.cpp | - | Throttled server is promoted at window end; unit tests only. |
| FR-B-016 | P1* | Merged | timpani-n/src/bpf/timpani.bpf.c, timpani-n/src/bpf/job_fsm.h | - | Requeue appends the task (FIFO). Keeping the activation order across preemption and the EDF order (P2) are not built. |
| FR-B-017 | P1* | Merged | timpani-n/src/bpf/job_fsm.h | - | Early activation keeps the remaining budget and sets CARRYOVER; unit tests only. |
| FR-B-025 | P1 | Merged | timpani-n/src/bpf/timpani.bpf.c, timpani-n/tests/test_l2_queue.cpp | T-4 | Event-driven task alone (no TT) runs on its CPU. |
| FR-B-020 | withdrawn | n/a | - | - | Withdrawn; BPF does not emit DMISS. |
| FR-B-021 | withdrawn | n/a | - | - | Withdrawn; deadline detection is in user space. |
| FR-B-022 | P1 | Merged | timpani-n/src/bpf/maps.h, timpani-n/src/main.cpp | T-5 | Fault types 0 and 1 are used, 2 is retired, 3 and 4 are reserved; BUDGET_EXCEED delivered (T-5). |
| FR-B-023 | P1 | Partly | timpani-n/src/bpf/timpani.bpf.c | - | `fault_drop_count` is kept in BPF; no user-space reader found. |

### 2.5 Application library (FR-L)

| ID | Phase | State | Where (code, tests) | Target | Note |
|:--|:--|:--|:--|:--|:--|
| FR-L-001 | P1 | Merged | sample-apps/src/timpani_evt.h, sample-apps/src/libtimpani_evt.c | T-1, T-5 | `libtimpani_evt` is the L2 interface; no `ttsched_evt` symbol remains. |
| FR-L-002 | P1 | Merged | sample-apps/src/libtimpani_evt.c, sample-apps/src/timpani_evt.h | T-1 | Post takes no lock; accepted equals received in T-1. |
| FR-L-003 | P1 | Partly | timpani-n/src/main.cpp | - | Names of all CBS entries are collected, not only the connected ones. |
| FR-L-004 | P1* | Partly | sample-apps/src/libtimpani_evt.c | - | No heap and no mutex on the post path; the wait and done paths were not checked. The cost per call (P2) is not measured. |
| FR-L-005 | P1 | Merged | sample-apps/src/libtimpani_evt.c, timpani-n/tests/test_evt_shm_owner.cpp | T-1 | Own object `/timpani_evt`; the worker calls `timpani_evt_init()` again after E_INACTIVE. |
| FR-L-006 | P1 | PR #105 | examples/someip/radar_based_fcw/fcw_consumer.cpp, examples/someip/src/libtimpani_rt.cpp | T-4 | Open PR #105: the FCW sample uses the Event API, and `libtimpani_rt` is reduced to a TT adapter (its L2 functions and its own SHM header are removed). develop_1.0 still uses the old `timpani_rt` API. |
| FR-L-007 | P1 | Merged | sample-apps/src/timpani_evt_shm_proto.h, timpani-n/src/evt_fault_poller.cpp | T-1 | MIT violations are counted on arrival and reported. |
| FR-L-008 | P1 | Merged | sample-apps/src/timpani_evt.h, sample-apps/src/libtimpani_evt.c | T-1 | Post before registration returns inactive. |
| FR-L-009 | P1 | Merged | sample-apps/src/timpani_evt.h, sample-apps/src/libtimpani_evt.c | T-1 | Queue-full posts are rejected and counted. |
| FR-L-010 | P1 | Merged | sample-apps/src/timpani_evt.h, sample-apps/src/libtimpani_evt.c | T-1 | Normal case: accepted equals received. |
| FR-L-011 | P1 | Merged | sample-apps/src/timpani_evt_shm_proto.h, sample-apps/src/timpani_evt.h | T-1 | Deadline miss is counted once (compare-and-swap); one DMISS report. |
| FR-L-012 | P1 | Merged | sample-apps/src/timpani_evt_shm.h, timpani-n/src/evt_shm_owner.cpp | - | Generation is instance and bind counter; unit tests only. |

### 2.6 Interfaces (IF-PO, IF-ON, IF-L, IF-V)

| ID | Phase | State | Where (code, tests) | Target | Note |
|:--|:--|:--|:--|:--|:--|
| IF-PO-001 | P2 | Not built | - | - | No MIT field in TaskInfo. |
| IF-PO-002 | P2 | Not built | - | - | No time class field in TaskInfo. |
| IF-PO-003 | P2 | Not built | - | - | Response has a status only; reasons are in the log (T-3). |
| IF-PO-004 | P1 | Merged | timpani-o/proto/schedinfo.proto, timpani-o/proto/node_control.proto | T-1, T-5 | Fault type values are in both protos. |
| IF-PO-005 | P1* | Merged | timpani-o/proto/schedinfo.proto | T-3 | `count` is merged (field 7). The schedinfo FaultInfo has no `timestamp_ns` and no flags (P2, DDR-008 D-29), so the fault time does not reach Pullpiri in P1. |
| IF-PO-006 | P1 | Merged | timpani-o/proto/schedinfo.proto | - | Existing fields kept. |
| IF-ON-001 | P2 | Not built | - | - | All layers are TIME_TRIGGERED; EVENT_DRIVEN appears only in a Phase 0 test. |
| IF-ON-002 | P2 | Not built | - | - | CbsConfig has no MIT field; `period_us` is used as MIT. |
| IF-ON-003 | P1* | Merged | timpani-o/proto/node_control.proto, timpani-n/src/main.cpp | - | CbsConfig has no CPU field (P2); the CPU comes from the partition cpuset (DDR-008 D-29). |
| IF-ON-004 | P1* | Partly | timpani-o/proto/node_control.proto, timpani-n/tests/test_evt_fault_poller.cpp | T-1, T-5 | MIT_VIOLATION and `count` are merged; `timestamp_ns` comes with PR #104; no flags, `job_seq` or `job_gen`. |
| IF-ON-005 | P2 | Not built | - | - | NodeStatus has four fields. |
| IF-ON-006 | P2 | Not built | - | - | Table version name is fixed to `table_v1`. |
| IF-L-001 | P1 | Merged | timpani-n/src/evt_shm_owner.cpp, sample-apps/src/timpani_evt_shm.h | - | 32 slots; a source is pinned by name to the first free slot. |
| IF-L-002 | P1 | Partly | sample-apps/src/timpani_evt_shm.h | - | Slot layout as in DDR-008 D-25, with no kind field; the case mapping of the unit tests is not checked. |
| IF-L-003 | P1 | Merged | sample-apps/src/timpani_evt.h | T-1 | Calls and return codes as in DDR-008 D-25; 12 of 12 unit-test programs pass (T-1). |
| IF-L-004 | P1* | Merged | sample-apps/src/timpani_evt_shm.h | - | The Event record layout is built; the Job log of the worker (P2) is not built. |
| IF-V-001 | P2 | Not built | - | - | No Job record or execution-interval record. |
| IF-V-002 | P1* | Merged | sample-apps/src/timpani_evt_shm.h | - | Counters are kept in the shared object; there is no trace channel, so its run-time switch (P2) is not built. |
| IF-V-003 | P1 | Partly | sample-apps/src/libtimpani_evt.c | - | The library uses CLOCK_MONOTONIC; the BPF and TIMPANI-N time source is not checked. |
| IF-V-004 | P1* | Merged | sample-apps/src/timpani_evt_shm.h, timpani-n/src/evt_fault_poller.cpp | T-1, T-5 | Counters are kept in the slot, read and reported; the exported statistics record (P2) is not built. |

### 2.7 Timing and determinism (TMG)

| ID | Phase | State | Where (code, tests) | Target | Note |
|:--|:--|:--|:--|:--|:--|
| TMG-001 | P2 | Partly | timpani-n/src/bpf/timpani.bpf.c | - | Promotion path exists; no execution-interval histogram. |
| TMG-002 | P2 | Not built | - | - | No execution-interval records or B_tt comparison. |
| TMG-003 | P1* | Merged | timpani-n/src/replenisher.cpp, timpani-n/src/bpf/timpani.bpf.c | - | Promotion statistics are kept; the 100 us bound is not measured. |
| TMG-004 | P1* | Partly | timpani-n/src/fault_monitor.h, timpani-n/src/main.cpp | T-5 | One BUDGET_EXCEED per episode is delivered (T-5). The throttling has the lone-task gap of FR-B-013 (issue #84). The overrun bound (P2) is not measured. |
| TMG-005 | withdrawn | n/a | - | - | Withdrawn. |
| TMG-006 | P1* | Merged | timpani-n/src/fault_monitor.cpp, timpani-n/src/main.cpp | T-5 | Fault path to TIMPANI-O; latency not measured. |
| TMG-007 | P1* | PR #104 | timpani-n/src/late_binding.h (PR #104), timpani-n/src/main.cpp | T-3 | Late binding is in PR #104; T-3 measured 0.21 to 0.33 s after the last start. |
| TMG-008 | P2 | Partly | timpani-n/src/timer_master.cpp | - | TT jitter statistics are printed; no run with L2 is shown. |
| TMG-009 | P1* | Merged | sample-apps/src/timpani_evt_shm.h, timpani-n/tests/test_timpani_evt_shm.cpp | T-1 | Arrival counters and rejects are counted; the 100,000-post run is not shown. |
| TMG-010 | P2 | Partly | timpani-n/src/bpf/schedstat.bpf.c | - | Only a generic scheduler statistics probe exists; no L2 CPU residency check. |
| TMG-011 | P2 | Not checked | - | - | Not checked. |
| TMG-012 | P1 | Merged | timpani-n/src/fault_monitor.h, timpani-n/src/fault_monitor.cpp | T-5 | BUDGET_EXCEED once per episode; other faults are always reported. No runaway rate test. |
| TMG-013 | P1* | Partly | timpani-n/src/replenish_kicker.h, timpani-n/tests/test_replenish_kicker.cpp | - | Kick after removal is built; run-time add and remove is not shown on a target. Clearing of the CBS state on removal is FR-N-005 (not traced). |
| TMG-014 | P1* | Merged | timpani-n/src/deadline_monitor.h, timpani-n/src/deadline_monitor.cpp | T-1 | Scan period is 1 ms; the 2 ms bound is not measured. |
| TMG-015 | P1* | Merged | timpani-n/src/evt_fault_poller.h | T-1, T-5 | A DMISS report reaches TIMPANI-O. The 200 ms bound (P2) is not measured. The once-per-workload gate is FR-N-012 (PR #104). |
| TMG-016 | P1* | Merged | sample-apps/src/libtimpani_evt.c | - | Arrival time is taken at post; no quantitative run. |

### 2.8 Non-functional (NFR)

| ID | Phase | State | Where (code, tests) | Target | Note |
|:--|:--|:--|:--|:--|:--|
| NFR-001 | P1 | Partly | sample-apps/src/timpani_evt_shm.h, timpani-n/src/evt_shm_owner.h | - | 32 slots in `/timpani_evt`; the TT slot count and per-CPU limit are not checked. |
| NFR-002 | P1 | Partly | sample-apps/src/libtimpani_evt.c, timpani-n/src/deadline_monitor.cpp | T-4 | Library calls take no lock; the no-write rule for the FCW sample is in PR #105 (T-4). |
| NFR-003 | P1* | Merged | sample-apps/src/libttsched.h | - | `libttsched` is unchanged by the Event work; the TT jitter difference is not measured. |
| NFR-004 | P2 | Partly | timpani-n/src/deadline_monitor.cpp | - | OS-specific sleep with a host fallback; separation not reviewed. |
| NFR-005 | P1 | Not checked | - | - | Not checked. |
| NFR-006 | P1 | Partly | timpani-n/tests/test_job_fsm.cpp, timpani-n/tests/test_deadline_monitor.cpp, timpani-o/tests/test_global_scheduler.cpp | T-1, T-5 | 12 of 12 (T-1) and 18 of 18 (T-5) unit-test programs pass. |
| NFR-007 | P1 | Partly | .github/workflows/run-timpani-o-ci.yml, scripts/cpp/test.sh | - | CI runs the timpani-o tests; no timpani-n C++ job is found. |

---

## 3. Acceptance criteria (REQ-008 section 5)

| ID | Phase | P1 part shown | By |
|:--|:--|:--|:--|
| AC-008-01 | P1* | Yes for the P1 part, on the Event states and the slot counters (evttask): each accepted Event ends once and the rejection counts match. The standard path is shown as a task alone. The Job record count and the 100,000-post run are P2. | T-1, T-4 |
| AC-008-02 | P2 | No. Time-isolation guarantee. | not shown |
| AC-008-03 | P1* | Partly: throttle and CARRYOVER are built; a lone CBS task is throttled at most once per wake-up (issue #84). | unit tests |
| AC-008-04 | P1* | Partly: one DMISS report per device in T-5 (run on `6d81e41`, which includes open PR #104); the refusal of a second report is not shown. | T-1, T-5 |
| AC-008-05 | P2 | No. Quantitative latency. | not shown |
| AC-008-06 | P1* | Per-CPU queues exist; no run check shows that a task stays on its assigned CPU. | not shown |
| AC-008-07 | P1* | Yes for the P1 part: the MIT count and the report are shown. MIT_RELATED (P2) is not built. | T-1 |
| AC-008-08 | P1* | Partly: per-CPU bound on develop_1.0; the period and D <= period checks, NO_CPU and NON_HARMONIC are in PR #104; the formula (P2) is not built. | T-3 |
| AC-008-09 | P1* | Not shown: run-time add and remove without restart is not in T-1 to T-5. | not shown |
| AC-008-10 | P1* | Partly: late binding is in PR #104; T-3 shows 0.21 to 0.33 s after the last start. | T-3 |
| AC-008-11 | P1 | Yes: fault type mapping and once-per-episode BUDGET_EXCEED are in code; the mock Pullpiri log is not checked. | T-1, T-5 |
| AC-008-12 | P1 | Yes for TIMPANI-O, TIMPANI-N and BPF (grep review); libttsched not checked. | not shown (grep review only) |
| AC-008-13 | P1* | Not shown on a target; unit tests exist. The two Job records with $t_{begin}$ and $t_{end}$ are P2. | unit tests |
| AC-008-14 | P1* | Partly: the once-per-Job count is shown (T-1); the race between detection and completion and the late-collection case are not shown on a target (unit tests exist). DETECTED_LATE and LATE_COMPLETION (P2 flags) are not built. | T-1, unit tests |
| AC-008-15 | P1 | Unit tests exist; the injection run is not shown. The restart case depends on the start-up handling of FR-N-029, which is not built. | unit tests |
| AC-008-16 | P1* | Not shown: rejection of a second L2 task depends on PR #104; isolation not measured. | not shown |
| AC-008-17 | P1* | Partly: an event-driven task alone without TT is placed, registered and run on its table CPU (T-4); the Event counters of that run (first Event accepted and ended) are not cited. The Job record of (a) and the bounds of (b) to (d) are P2. | T-4 |
| AC-008-18 | P2 | Not shown. | not shown |
| AC-008-19 | P1* | Not built: no cpuset or affinity error path in the code. | not shown |

---

## 4. Open in P1

The rows below are the P1 or `P1*` rows whose P1 part is not Merged.

### In an open PR

- PR #104: FR-O-003 (L2 parameter checks), FR-O-004 (NO_CPU, NON_HARMONIC), FR-O-005 (a failed update keeps the stored workload), FR-O-013 (D <= MIT check), FR-O-014 (limit of 16 L2 tasks per CPU), FR-N-003 and TMG-007 (late binding), FR-N-012 (per-workload DMISS gate), FR-N-015 (fault identity: node and time in the report to TIMPANI-O), IF-ON-004 (`timestamp_ns` filled).
- PR #105: FR-L-006 (FCW sample on the Event API; no write or send in RT threads; `libtimpani_rt` reduced to a TT adapter).

### Not built or partly built in develop_1.0

- Lifecycle and detection: FR-N-005 and TMG-013 (CBS state clearing on removal not traced; run-time add and remove not shown on a target); FR-N-028 (the four-way MISSED check not traced end to end); FR-N-029 (the start-up handling of the previous Event object is not built: the old object is unlinked without invalidation, closing sweep or wake-up; this is the restart case of AC-008-15); FR-N-033 (CPU affinity check not built); FR-N-032 (independence not traced).
- Counters: IF-V-003 (time source not checked).
- BPF scheduling: FR-B-010 (global queue fallback); FR-B-013 and TMG-004 (lone CBS task, issue #84); FR-B-023 (drop counter not read).
- Other: FR-L-004 (wait and done paths not checked); FR-O-015 (table value not read on a target); FR-N-011 (priority and no-heap rule); FR-L-003 (only connected names used is not traced); IF-L-002 (case mapping not checked); NFR-001, NFR-002, NFR-005 (not checked), NFR-006, NFR-007.

### Known issues

- #84: a lone CBS task over budget is throttled at most once per wake-up; `TIMPANI_SCX_ENQ_LAST` is OFF by default (FR-B-013, AC-008-03).
- #86: TT runnable count leak, found in review, not fixed (not tied to a row in section 2).
- #88: a TT job stalled behind a CBS task, seen in T-2; the cause is a write or send inside the job (DDR-008 D-28; FR-B-011).

---

## 5. Revision history

| Version | Date | Change |
|:--|:--|:--|
| v1 | 2026-12-14 | First version. State of each SRS-008 ID from code reading and the target runs T-1 to T-5; acceptance criteria state; open P1 items. |
| v1.1 | 2026-12-15 | Review of PR #106. The fault time reaches TIMPANI-O only (FR-N-015, IF-PO-005; DDR-008 D-29). The Job record is P2 (AC-008-01, AC-008-13, AC-008-14, AC-008-17). The start-up handling of the previous Event object is an open P1 item (FR-N-029, AC-008-15). States of `P1*` rows follow their P1 part (FR-O-013, FR-O-016, FR-N-030, FR-N-031, IF-PO-005, TMG-004, TMG-013, TMG-015). |
