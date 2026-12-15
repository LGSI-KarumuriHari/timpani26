<!--
SPDX-FileCopyrightText: Copyright 2026 LG Electronics Inc.
SPDX-License-Identifier: MIT
-->

# Event-Driven Workload Support — App Developer Guide

| Item | Content |
|:--|:--|
| Status | P1 implemented in PR #87 (merged 2026-12-11) and run on three target devices (reports on issue #53). This guide was updated 2026-12-14 to the implemented names, and 2026-12-15 to the 008 documents of PR #106 (open, not merged) |
| Date | 2026-11-26. 2026-12-08: added to §8.2 the subsection [What the TIMPANI-N daemon does for the app (P1 as implemented)](#what-the-timpani-n-daemon-does-for-the-app-p1-as-implemented). 2026-12-14: updated to the implemented names and markers. 2026-12-15: aligned with the 008 documents of PR #106 (DDR-008 D-25 to D-29, the P1 and P2 phases, STATUS-008) |
| Author | Seokhee Han |
| Target readers | Application developers who write L2 (Event-driven) sample apps on TIMPANI. Assumes that the reader has not read the 008 design chain |
| Baseline documents | REQ-008 v5.4, SRS-008 v4.4, DDR-008 v3.5, HLD-008 v5.6, LLD-008 v5.4, STATUS-008 v1.1. These are the 008 documents of PR #106, which is open and not merged. HLD-008 and LLD-008 keep the proposal names in their body. See the note below |

> **Status of This Document**
> - This guide describes P1 as implemented in PR #87 (merged, commit `cc3f5ec`). The names and the code blocks follow the code.
> - The design baseline is the 008 documents of PR #106 (open, not merged). HLD-008 and LLD-008 keep the proposal names in their body (`ttsched_evt_X`, "SHM v2 in `/timpani_ttsched`"); each has a section "P1 as Implemented: Differences from This Document" with the name mapping to `timpani_evt_X` and `/timpani_evt`. The bodies of DDR-008 D-01 to D-24 are also unchanged and keep these names (for example D-03 and D-18); their state is in DDR-008 §2.0. The decisions are DDR-008 D-25 (separate library `libtimpani_evt` with its own object `/timpani_evt`), D-26 (P1 scope is basic event-driven operation, the rest is P2), D-27 (a deadline miss is judged per task and reported once per workload), D-28 (no network or write work in a real-time job) and D-29 (P1 protobuf scope; the MIT of an L2 task is its `period`, no MIT field). P1 and P2 are defined in [REQ-008 §0.1](REQ-008-event-driven-workload-support.md). What is built and verified per requirement is in [STATUS-008](STATUS-008-event-driven-workload-support.md).
> - Markers: the markers describe the code, and where a marker and STATUS-008 differ, STATUS-008 is the authority. **[Current]** = in the `develop_1.0` branch (PR #87 merged, commit `cc3f5ec`). **[PR #104]** and **[PR #105]** = only in that open pull request, not merged; `develop_1.0` does not contain them. **[Not implemented]** = designed in the 008 documents but not in the code; with "P1, open (STATUS-008 §4)" it is an open P1 item, and without that note this guide does not state its phase there (the heading of Section 7.4 keeps the marker; the flags are P2, as its first paragraph says). **[P2]** = not in the code, and P2 by the 008 documents of PR #106 (DDR-008 D-26, SRS-008 §1.6). Anything without a marker is a description or a design rule.
> - The figures in the body (C, D, MIT, T, queue depth, latency targets) are **candidates**. They are not fixed by measurement. The quantitative bounds and their measurement are P2 (DDR-008 D-26). The queue depth of 8 and the 32 slots are approved P1 build values and can still change after measurement (DDR-008 D-25).
> - Bracketed numbers (for example, [A-08], [H-8]) are design trace IDs. Everything needed for development is in the body.

## Summary

- An L2 task is a workload that runs only when an external input arrives. One input is an **Event**, and the processing of one Event is a **Job**.
- The app writes two parts. The **input adapter** records `t_arr` at the arrival point and posts. The **worker** repeats Event wait (`timpani_evt_wait`) and done (`timpani_evt_done`).
- The deadline is `t_dl = t_arr + D`. It is counted from the arrival time. All delay from arrival to posting counts against D.
- Budget exhaustion and throttling are different. If the budget is 0 and the server remains runnable, it is throttled. If it exhausts the budget exactly and sleeps, it is not throttled.
  However, if it wakes again before the replenishment window ends, the remaining budget is 0, so it is throttled. If the time remaining until the window ends is at most the tolerance `tol` *(candidate: 50 µs)*, the window is treated as ended, and the budget is filled to C.
- The Event API is in the separate library `libtimpani_evt` (functions `timpani_evt_*`, header `timpani_evt.h`) [Current] (DDR-008 D-25). `libttsched` stays TT-only. The FCW example still uses `libtimpani_rt` [Current]. Its move to the Event API is in [PR #105].
- Where and what to call is in Section 1.1, the development procedure is in Chapter 4, return codes and fault interpretation are in Chapter 7, and the radar -> FCW example is in Chapter 8.
- Undecided items such as the dedicated MIT field (open; P2 unless the Project Leader decides otherwise, DDR-008 D-29), numerical measurement, and the `t_arr` basis at rebinding are in Chapter 12.

**What can be done now (based on `develop_1.0`).**

| Item | Possible now? | Note |
|:--|:--|:--|
| Event API (`timpani_evt_*`) | Yes [Current] | Library target `timpani_evt` in `sample-apps/CMakeLists.txt`. The test app `evttask` links it |
| Workload YAML and `scripts/mock_pullpiri.py` | Yes [Current] | Only the current keys. There is no MIT key: MIT is `period` (Chapter 2; DDR-008 D-29). The protobuf stubs are current |
| Running the FCW example and fault injection | Conditional | Chapter 8. It uses `libtimpani_rt` [Current]. The Event API version is [PR #105]. Requires Linux and isolated CPUs |
| Measuring C and MIT | Partly | `budget_used_us` exists in the timpani-n BPF map but is not exposed to the app: [P2] (SRS-008 IF-V-001, §1.6 FR-N-020). Preliminary measurement is in Chapter 4, step 3 |
| Admission formula calculation | By hand | P1 admission is the per-CPU utilization bound [Current] plus the parameter checks [PR #104]. The deadline condition with the blocking terms (the formula of Chapter 4) is [P2] (DDR-008 D-26; SRS-008 §1.6 FR-O-013, formula 1) |
| Viewing faults and Job records | Partly | The timpani-n log shows DMISS, MIT_VIOLATION, and overflow lines [Current] (Section 7.3). Job records and DMISS flags are [P2] (DDR-008 D-26) |

## 1. At a Glance

### 1.1 Where and What to Call [Current]

The FCW consumer (`fcw_consumer`) is used as the example. The calls are [Current]. The FCW source in `develop_1.0` does not use them yet (Section 8.1). The code below is a sketch. The migrated source is in [PR #105] (Section 8.3) and differs from the sketch in detail (it has one poster and no post lock, and it prints from a separate thread, DDR-008 D-28). The numbers in the table match the numbers in the comments of the code and declarations below. The numbers point to code locations and are not an execution order. The processing order of one Event is in the diagram in Section 1.2, and the explanation for each number follows the 'Details' column of the table. The process startup order is in Section 8.2.

| | Where | What | When | Details |
|:--|:--|:--|:--|:--|
| ① | `main()` | Gets the source handle with `timpani_evt_open("cbs_task")` | Once at startup. It may run before the worker is registered | Chapter 5 |
| ② | L2 worker thread | Renames the thread to `cbs_task`, then `timpani_evt_init()` | Once when the worker starts, and again after `TIMPANI_EVT_E_INACTIVE` | Chapter 4, step 5 |
| ③ | Input callback | Reads `t_arr` in the first statement, then `timpani_evt_post()` | For each input | Chapter 4, steps 2 and 6 |
| ④ | L2 worker thread | `timpani_evt_wait()` → processing → `timpani_evt_done()` | Repeated for each Event | Chapter 4, step 5 |
| ⑤ | Workload declaration (YAML) | `runtime`, `deadline`, `period` (`period` is also the MIT) | At deployment | Chapter 4, steps 3 and 4 |

`cbs_task` is the `task_id` of this worker. The thread name, the `timpani_evt_open()` argument, and the YAML `name` must all be the same (1 to 15 bytes). The library does not check uniqueness within the node. The duplicate check is [PR #104].

```cpp
// Sketch of the FCW consumer on the Event API (not the source in develop_1.0, not compile-verified). Full error handling is in Chapter 4, steps 5 and 6, and in Chapter 7.
// handle_post_error and run_collision_check are app functions.
#include "timpani_evt.h"

static timpani_evt_t g_src = -1;
static std::mutex g_post_mtx;   // If there may be several input threads (H-8), lock only the post call

// ③ Input callback (vsomeip receive thread)
void on_obstacle_alert_received(const std::shared_ptr<vsomeip::message>& msg) {
    const uint64_t t_arr = clock_ns(CLOCK_MONOTONIC);   // Reads the arrival time in the first statement
    /* payload check and RadarTarget (16 bytes) parsing: same as before */
    std::lock_guard<std::mutex> lk(g_post_mtx);
    const int rc = timpani_evt_post(g_src, t_arr, target, sizeof(*target), nullptr);
    if (rc < 0) handle_post_error(rc);                   // No Event was created (Section 7.1)
}

// ②④ L2 worker: one Event is one Job
void cbs_worker_loop() {
    pthread_setname_np(pthread_self(), "cbs_task");      // ② name = task_id, set before init
    timpani_evt_init();
    for (;;) {
        struct timpani_evt_event ev;
        const int rc = timpani_evt_wait(&ev);            // ④ Receives one Event and starts a Job
        if (rc == TIMPANI_EVT_E_INACTIVE) { timpani_evt_init(); continue; }  // Returns after the back-off
        if (rc < 0) abort();                             // E_STATE: a missing done call is a bug
        run_collision_check(*reinterpret_cast<const RadarTarget*>(ev.payload));  // No blocking and no logging
        timpani_evt_done(TIMPANI_EVT_COMPLETED);         // Always call this
    }
}

// ① main: starts in the order open, worker, middleware
int main() {
    g_src = timpani_evt_open("cbs_task");
    if (g_src < 0) return EXIT_FAILURE;
    std::thread(cbs_worker_loop).detach();
    /* vsomeip initialization, register_message_handler, subscribe, app->start(): same as before */
}
```

```yaml
# ⑤ FCW consumer declaration (excerpt from scripts/mock_pullpiri.yaml in develop_1.0).
#   priority, policy, cpu_affinity, and release_time are left out here.
workloads:
  - workload_id: verify_wl_cbs
    temporal_class: TEMPORAL_SPORADIC   # L2 (CBS)
    tasks:
      - name: cbs_task                  # Same as the worker thread name
        runtime: 2000                   # C: declared worst-case execution time of one Job (µs, candidate)
        deadline: 5000                  # D: from arrival to completion (µs, candidate)
        period: 20000                   # T and MIT (µs). [PR #104] changes this to 18000
        max_dmiss: 2                    # Number of DMISS allowed before it is reported
```

A worker that does not call the Event API still gets CBS budget enforcement when its thread name matches the declaration [Current]. With the default build (`TIMPANI_SCX_ENQ_LAST` OFF in `timpani-n/CMakeLists.txt`), a CBS task that is alone on its CPU is not held for the whole time it is over budget [Current]. On the target devices it was throttled at most once per wake-up, it used more CPU than its budget, and only some of the overruns gave a BUDGET_EXCEED report (issue #84; P1, open: STATUS-008 §4). You do not get per-Event deadline monitoring or Event-based fault counts without the Event API (Chapter 11, Q2).

### 1.2 Path of One Event

The diagram below shows the case where the worker first calls `timpani_evt_wait` and sleeps because no Event is available. When the input adapter stamps the arrival time and posts, the Event and its deadline are recorded in the common queue, and post wakes the worker. When the kernel and BPF run the worker, wait starts the Job and hands over the Event ([HLD-008 §4.2]). The Event becomes visible (QUEUED) before the Job starts (RUNNING), but the return order of post and wait is not guaranteed. If an Event is already waiting, wait returns without sleeping. DeadlineMonitor monitors deadlines independently of worker completion [Current].

```mermaid
sequenceDiagram
  participant SRC as sender
  participant IA as input adapter
  participant LIB as libtimpani_evt post and wait
  participant Q as shared memory queue
  participant W as worker
  participant DM as DeadlineMonitor
  W->>LIB: call timpani_evt_wait
  Note over W: No Event is waiting, so the worker sleeps (futex wait)
  SRC->>IA: input arrives
  Note over IA: records t_arr at the declared boundary
  IA->>LIB: call timpani_evt_post
  LIB->>Q: accepts, assigns gen and seq, t_dl = t_arr + D (QUEUED)
  par post completion
    LIB-->>W: futex wake-up request (inside post)
    LIB-->>IA: 0 accepted
  and worker processing
    Note over W: If waiting, runs after the wake-up. If it already sees the queue, it can proceed sooner
    Note over W: The kernel and BPF put the worker on a CPU (budget and TT conditions)
    W->>Q: inside wait, QUEUED to RUNNING by compare-and-swap (the worker keeps its own copy of gen, seq, t_arr, t_dl)
    Note over W: wait returns, one Event is handed over
    Note over W: processes without blocking
    W->>LIB: timpani_evt_done COMPLETED
    LIB->>Q: records the terminal state (the clock is read for the late check and the response-time maximum, no Job record is kept [P2])
    W->>LIB: call the next timpani_evt_wait
    Note over W: If an Event is waiting, does not sleep and starts the next Job
  and independent deadline monitoring
    DM->>Q: periodic scan, checks whether now has passed t_dl
    Note over DM: A deadline miss is marked without waiting for completion
  end
```

**Job states.** The worker keeps no `t_begin`. `t_end` is the clock reading that `timpani_evt_done` takes just before it records the end. It is used for the late check and for the response-time maximum. No per-Job `t_end` is stored (Job records are [P2], DDR-008 D-26). `now` is the clock that DeadlineMonitor reads.

| State | Meaning |
|:--|:--|
| QUEUED | The post accepted the Event, and the worker has not taken it yet |
| RUNNING | wait handed it over |
| COMPLETED, DISCARDED | Ended by done |
| CANCELLED, ABANDONED | Closed by TIMPANI. CANCELLED before the start, ABANDONED during execution |
| REVOKED | The post was rolled back. It is never an Event and is not counted as accepted |

**Difference between TT and event-driven.** TT (Time-Triggered) task (L1) runs periodically on predetermined slots.
In the current code, TIMPANI-N wakes the wait in `ttsched_wait_next_period()` [Current].
L2 (CBS) tasks run when an external input arrives.
Because the arrival time cannot be known in advance, TIMPANI enforces the CPU budget with a CBS server. Per-Event deadline monitoring (DeadlineMonitor) is [Current].
The two kinds can be placed on the same CPU.
In that case, they must also pass admission (the admission check in Chapter 4).

## 2. Terms You Need to Know

The canonical definitions of terms are in [REQ-008 §2](REQ-008-event-driven-workload-support.md). This table summarizes only the meanings needed for development.

| Term | Meaning | Note |
|:--|:--|:--|
| Event | One accepted arrival. The identifier is `(gen, seq)` | A rejected post is not an Event. `seq` is a 32-bit counter that wraps around. `gen` changes at each activation of the source (bind or rebind), so the pair is unique across activations |
| Job | Processing of one Event. Starts at wait and ends at done | One-to-one with Events. Several Events are not merged |
| arrival (`t_arr`) | The time, in `CLOCK_MONOTONIC`, when the input adapter first recognizes the input at its declared boundary | Delay before the boundary is not included in D. If the boundary is placed late, the deadline determination becomes looser by that amount |
| post | The call `timpani_evt_post` in which the adapter puts an Event into the queue | Returns the result: accepted or rejected |
| Event wait (wait) | The call `timpani_evt_wait` in which the worker receives one Event and starts a Job | An open Job must not exist. If there is no Event, it sleeps |
| done | The call `timpani_evt_done` in which the worker ends an open Job | Cannot be omitted |
| deadline (`t_dl`) | `t_dl = t_arr + D`. Set once at acceptance and does not change | A value obtained by adding D to the activation time is not the deadline |
| MIT (minimum inter-arrival time) | Minimum interval between consecutive arrivals from the same source, measured by arrival time | **In P1, MIT = the task `period`** (DDR-008 D-29). A separate MIT input (`min_inter_arrival_us`) is designed but not added in P1: [P2] unless the Project Leader decides otherwise, because it needs a protobuf approval (DDR-008 D-29) |
| admission | Pre-check in which TIMPANI-O checks the L2 tasks placed on a CPU | It is a different concept from Project Leader approval. `develop_1.0` checks per-CPU utilization [Current]. The parameter checks are [PR #104]. The deadline condition is [P2] (DDR-008 D-26; Chapter 4) |
| budget replenishment (replenishment) | Operation that fills the server budget to C when a replenishment window opens | Starting a Job alone does not grant budget |
| throttle (throttling) | Operation that blocks further execution of a runnable server whose budget is 0 | It is not the case merely because the budget was used and the server went to sleep. When it wakes with remaining budget 0 and the replenishment window has not ended, it is throttled (if the remaining time is at most `tol`, the window is treated as ended) |
| producer | The party that creates the input to be posted to a source | It can be the same as the poster or different from it. In the FCW example it is `mock_radar_producer`, which plays the role of the radar |
| poster | The thread or process that calls post for a source | Only one posting context posts to the same source at a time (REQ-008 C-08). In the FCW example the vsomeip receive thread of `fcw_consumer` becomes the poster [PR #105] |
| reference poster configuration | Configuration in which the poster thread is not preempted from the recording of the arrival time until post returns (REQ-008 A-10) | Outside this configuration, the upper bound of L_post and the guarantee of the admission formula do not hold |
| D | Relative deadline from arrival to completion | All delay after arrival counts against D. The daemon publishes D for the source (`deadline` in YAML). The app does not pass it |
| C | Declared worst-case execution time of one Job under normal conditions (`runtime`) | Declare it larger than the measured maximum CPU time of one Job. The server gives this value as budget in each replenishment window. It is not refilled for each Job |
| T | CBS server period (`period`) | In P1, T = MIT = `period` |
| source | One input source. One per L2 task | The origin of the Event |
| jitter (release variation) | The width by which a periodic producer deviates from its period (send time, delivery latency) | Subtracted when MIT is set |
| activation (`t_act`) | Time when the worker thread wakes from sleep and becomes runnable | It is not the basis of the deadline. It is the basis of the budget replenishment window |
| Binding and rebinding | Attaching a worker thread to an L2 server, and attaching it again | The `t_arr` basis at rebinding is H-20 in Chapter 12 |
| replenishment window | Interval of length T (`period`). When it opens, the budget is filled to C | A new Job alone does not replenish it |
| TT (L1), CBS (L2) | Periodic task on predetermined slots (L1), and Event-driven CBS server task (L2) | The two kinds can share the same CPU |
| SHM | Memory shared by the app and TIMPANI-N | The object is `/timpani_evt`: a 64-byte header and 32 source slots. Each slot has an 8-record ring and counters. It is separate from `/timpani_ttsched` (DDR-008 D-25) |
| sched_ext | Kernel scheduler extension (BPF) | This is where TIMPANI-N enforces the CBS server budget |

## 3. App Structure and Responsibility Split

One L2 task consists of one source and one worker thread. The input adapter only posts on the thread that receives the input. The worker runs only the wait, processing, and done loop.
The app does not create a separate common queue. If there are several input threads, only the post calls are serialized with a lock on the poster side. The worker does not take a lock.

| Actor | What it does | What It Does Not Do | Status |
|:--|:--|:--|:--|
| App input adapter | Records `t_arr` at the boundary, calls `timpani_evt_post`, handles return codes | Queue management, deadline calculation, MIT determination | Call [Current]. The FCW example calls it in [PR #105] |
| App worker | `timpani_evt_wait`, processing, `timpani_evt_done` (COMPLETED or DISCARDED) | Its own queue, blocking I/O, setting SCHED_EXT or priority | [Current] |
| libtimpani_evt (linked into the app) | Post, wait, and done. SHM writes and counting of accepted and rejected posts. The MIT check at post | Interpreting message content | [Current] |
| libttsched (TT only) | `ttsched_init()` and `ttsched_wait_next_period()` | Event handling | [Current], unchanged |
| Shared memory (`/timpani_evt`) | Per-source slots, fixed-size queue, counters | Interpreting payload. Job records | Queue and counters [Current]. Job records [P2] (DDR-008 D-26) |
| TIMPANI-N BPF (sched_ext) | L2 server budget deduction, throttling, budget replenishment, per-interval observation | Interpreting Event content | [Current]. The app-visible exposure of `budget_used_us` is [P2] (SRS-008 IF-V-001, §1.6 FR-N-020) |
| TIMPANI-N userspace | Worker binding, DeadlineMonitor (deadline monitoring), fault counting and reporting | Judging message meaning | [Current]. The DMISS report-once rule per workload is [PR #104] (DDR-008 D-27) |
| TIMPANI-O | CPU placement, utilization admission | Runtime Event handling | CPU placement and utilization check [Current]. Parameter validation (ParamInvalid) is [PR #104]. The deadline condition with the blocking terms is [P2] (DDR-008 D-26) |

## 4. Development Procedure

Follow the order below. The output of each step is the input of the next step. The worker loop and input adapter code use the implemented names.

1. **Define the Event and the payload.** Keep the payload at 64 bytes or less (`TIMPANI_EVT_PAYLOAD_MAX`, 64, part of the ABI [Current]). Put the value itself into it.
   Do not put a pointer or reference to large data. P1 has no release notification.
   Example: The `RadarTarget` of FCW is 16 bytes.

2. **Define the arrival boundary and the `t_arr` point.** The first statement of the receive callback, or the point just after the datagram read finishes, is appropriate. Record the boundary by file and function name. If the Event cannot be posted at the boundary, D shrinks by that difference ([A-08], REQ-008).

3. **Define C, D, MIT, and T.** The rules are as follows.
   - Keep $0 < C \le D \le MIT$. $T \le MIT$ holds by definition in P1, because T = MIT = `period`. The code does not check these rules [Current]. TIMPANI-O checks $0 < C \le D \le MIT$ in [PR #104] (step 4).
   - **MIT** is the minimum interval observed at the arrival point. In P1, MIT is the task `period` (Chapter 2). The periodic producer subtracts the send jitter and the delivery jitter from its period.
     Example: if the production period is 20 ms and the jitter is 2 ms, the MIT is 18 ms. If there is additional wake-up jitter and delivery jitter, it is 17 ms or less ([HLD-008 §8.4]).
     If there is no specification, subtract a margin from the measured minimum interval. The tolerance is *(candidate: 0; `TIMPANI_EVT_MIT_TOL_NS` in the code)*. An optimistic MIT raises MIT_VIOLATION even in normal operation.
   - **C** is declared larger than the measured maximum CPU time per Job. The measurement order is as follows.
     (1) Widen the Event interval so that one execution interval contains one Job, and measure `budget_used_us`. This field is in the timpani-n BPF map and is not exposed to the app: [P2] (SRS-008 IF-V-001, §1.6 FR-N-020).
     (2) Look at the maximum for each input type.
     (3) Add the first Job after idle, bursts, and interference conditions.
     (4) Add a margin to the maximum and declare the result. The margin ratio is undecided (H-19).
     (5) Verify with normal operation and anomaly injection.
     (6) Observe during operation.
     Do not use a percentile criterion, because BUDGET_EXCEED can occur even in normal operation ([HLD-008 §8.2]).
     Caution: `budget_used_us` is counted per execution interval, not per Job. If several Jobs are in one interval, they are summed. If a Job sleeps in the middle, one Job is split into several intervals.
     Wall-clock time of a Job is not used for measuring C.
     The current example has no `budget_used_us`. As a preliminary measurement, you can log the difference in `CLOCK_THREAD_CPUTIME_ID` over the processing interval. This value is not a P1 measurement.
   - **D** is the relative deadline from arrival to completion. The daemon publishes it for the source.
   - **T** is the CBS server period. In P1, T = MIT = `period`.
   - The starting values for FCW are C 2 ms, D 5 ms, T 18 ms, and MIT 18 ms. All of them are candidates. The YAML in `develop_1.0` has 20 ms; 18 ms is set in [PR #104]. Under the calculation basis of HLD-008 §8.4, the MIT is 17 ms or less, so 18 ms is only a starting value. Fix the value below the minimum measured in normal operation.

4. **Declare the workload.**
   - [Current] `scripts/mock_pullpiri.yaml` uses `workload_id`, `temporal_class`, and `tasks`.
     The task items are `name`, `priority`, `policy`, `cpu_affinity`, `period`, `release_time`, `runtime`, `deadline`, `node_id` (optional), and `max_dmiss`. Unknown keys are rejected.
     `max_dmiss` is the number of DMISS allowed before it is reported (PRT-002). `cpu_affinity` is not used for placement (8.1).
     L2 uses `temporal_class: TEMPORAL_SPORADIC`. `name` must be the same as the worker thread comm. `runtime` is C, `deadline` is D, and `period` is T and the MIT.
   - [P2] There is no separate MIT key (Chapter 2): in P1 the MIT is `period`, and a dedicated MIT field is P2 unless the Project Leader decides otherwise (DDR-008 D-29). `mock_pullpiri.py` rejects a YAML key `min_inter_arrival_us` as an unknown key.
   - [PR #104] TIMPANI-O rejects a workload that has a `period` (MIT) or a `runtime` of 0 or less, a `deadline` above `period`, a `runtime` above `deadline`, a task name that is empty or longer than 15 bytes, or a duplicate name. `develop_1.0` has none of these checks.
   - The FCW example must change `period` from 20000 to 18000. `period` is also the MIT, and the candidate MIT of FCW is 18 ms (step 3). With 20000, a normal arrival that comes less than 20 ms after the previous one is counted as an MIT violation. This change is in [PR #104] ([HLD-008 §8.4]). `develop_1.0` still has 20000.

5. **Write the worker loop.** Set the thread comm to the `task_id`, call `timpani_evt_init()` after that, and then repeat wait, processing, and done. Avoid blocking calls during processing.
   `timpani_evt_wait` sleeps until an Event arrives. `TIMPANI_EVT_E_INACTIVE` returns after the back-off.

   ```c
   /* Required headers: <pthread.h>, <stdint.h>, <stdlib.h>, "timpani_evt.h".
    * pthread_setname_np is Linux-only, and _GNU_SOURCE must be defined before the headers.
    * log_error and process_event are app functions. */
   #define WORKER_TASK_ID "cbs_task"        /* Unique task_id within the node. Same as the worker comm */

   static void *worker_main(void *arg) {
       (void)arg;
       pthread_setname_np(pthread_self(), WORKER_TASK_ID);   /* The name must be set before init: it selects the slot */
       timpani_evt_init();
       for (;;) {
           struct timpani_evt_event ev;
           const int rc = timpani_evt_wait(&ev);
           if (rc == TIMPANI_EVT_E_INACTIVE) {  /* Returns after back-off. Attaches again */
               timpani_evt_init();
               continue;
           }
           if (rc < 0) {                        /* E_STATE is a bug from a missing done. Do not hide it */
               log_error("timpani_evt_wait", rc);
               abort();
           }
           process_event(&ev);                  /* Uses only ev.len (64 or less). No blocking calls */
           const int done_rc = timpani_evt_done(TIMPANI_EVT_COMPLETED);  /* Required. A policy discard is TIMPANI_EVT_DISCARDED */
           if (done_rc < 0) {
               log_error("timpani_evt_done", done_rc);   /* E_INACTIVE is a late done, after TIMPANI already closed the Job */
           }
       }
   }
   ```

6. **Write the input adapter.** Read `t_arr` in the first statement at the boundary and post immediately. The default is one input thread (before H-8 is confirmed).
   If several threads post, the app serializes only the post calls. The worker does not take a lock.
   Lock waiting is delay after `t_arr`, so it counts against D. If a later `t_arr` is posted first while a thread waits for the lock, E_INVAL can occur. With several threads, it can conflict with the A-10 configuration, so confirm it by measurement.

   ```c
   static timpani_evt_t g_src = -1;   /* Obtained once with timpani_evt_open("cbs_task"). If negative, do not post */
   static pthread_mutex_t g_post_mtx = PTHREAD_MUTEX_INITIALIZER;   /* Used only when there are several input threads */

   /* Declared boundary: the point where the input first appears in the app code. Needs <time.h> in addition to the headers of step 5 */
   void on_input_received(const uint8_t *msg, uint32_t len) {
       struct timespec ts;
       clock_gettime(CLOCK_MONOTONIC, &ts);
       const uint64_t t_arr = (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;

       pthread_mutex_lock(&g_post_mtx);   /* Only one post context per source at a time */
       struct timpani_evt_id id;
       const int rc = timpani_evt_post(g_src, t_arr, msg, len, &id);
       pthread_mutex_unlock(&g_post_mtx);

       if (rc == 0) {
           return;                        /* Accepted: (gen, seq) was created and the deadline is t_arr + D */
       }
       handle_post_error(rc);             /* App function. Count as in the table in Section 7.1 */
   }
   ```

7. **Handle the return codes.** 0 means accepted. E_FULL and E_INACTIVE mean that no Event was created. The table is in Section 7.1.
   After E_INACTIVE, whether to call `timpani_evt_init()` and retry or to discard is an app policy. The default is undecided.
   When retrying, the app prevents the same input from being accepted twice. E_INVAL is an app bug, so log it.

8. **Configure the poster thread.** The thread that calls post must satisfy the reference poster configuration (REQ-008 A-10).
   - From the recording of the arrival time to the return of post, the thread must not be preempted by other threads. The candidate is a real-time policy thread pinned to an idle or dedicated CPU. The value is fixed by measurement.
   - The deployment owner sets the real-time policy. In P1, TIMPANI does not manage the policy of the input thread ([DDR-008](DDR-008-event-driven-workload-support.md) D-24). SCHED_EXT enforcement for the registered worker is handled by TIMPANI-N.
   - If this configuration is left, the L_post upper bound of TIM-011 and the guarantee of the admission formula do not hold. Verify the configuration at deployment.

9. **Run and check.** Check the following in normal operation. Interpret faults as described in Chapter 7.
   There must be zero faults. If MIT_VIOLATION appears, the MIT is optimistic.
   `overflow` must be 0. The per-source counters in `/timpani_evt` (`arrivals`, `accepted`, `overflow`, `revoked`, `started`, `completed`, `discarded`, `cancelled`, `abandoned`, `missed`, `mit_viol`) are the place to compare counts. Reading them from outside the process is [P2] (SRS-008 §1.6 FR-N-026 and IF-V-004: the periodic snapshot and the exported statistics record on the trace channel).
   The check per Job, $t_{end} - t_{arr} \le D$, needs Job records, which P1 does not keep: [P2] (DDR-008 D-26). A late end is counted as `missed`.
   The sample test app `evttask` checks that each accepted Event reaches the worker once and in order [Current]. The commands and expected log lines for each case are in the run guide `doc/docs/run-guide-008-event-driven.md` [PR #105]. The execution method is in Chapter 8.

**Admission formula (design material; the deadline condition is [P2] and is not computed by the code).** For every L2 task $i$ placed on the same CPU, the design checks the following. P1 admission is the per-CPU utilization bound [Current] (SRS-008 FR-O-011) plus the parameter checks [PR #104] (SRS-008 FR-O-003; step 4). The first condition below, the deadline condition with the blocking terms, is P2 (DDR-008 D-26; SRS-008 §1.6 FR-O-013, formula 1; REQ-008 CBS-004). It is a sufficient condition. The code does not compute it.

$C_i + B_{tt}(k, D_i) + L_{del}^{max} + \sum_{j \ne i}(C_j + \delta_{ovr}) \le D_i$, $D_i \le MIT_i$, $T_i \le MIT_i$

- $C_i$ is the budget of task $i$, $D_i$ is the relative deadline, and $MIT_i$ is the minimum arrival interval. In P1, $T_i = MIT_i$ (DDR-008 D-29), so the last condition holds by definition.
- $B_{tt}(k, D_i)$ is the maximum TT occupancy of CPU $k$ in an interval of length $D_i$. $L_{del}^{max}$ is the upper bound from arrival to the first execution of the worker. $\delta_{ovr}$ is the upper bound of budget overrun before throttling.
- The candidate values are $L_{del}^{max}$ 100 µs and $\delta_{ovr}$ 1 ms ([HLD-008 §10 H-9]). Before measurement, they are not pass criteria.
- This formula is not a proof. If the premises are broken (arrivals keep the MIT, each Job ends before the next arrival so that the worker sleeps, and posting happens right after arrival), there is no guarantee.

## 5. API Summary (P1 as implemented)

The API is implemented in `sample-apps/src/timpani_evt.h` and `libtimpani_evt.c`, built as the CMake target `timpani_evt` [Current]. The proposal in [LLD-008 §6.1] used the names `ttsched_evt_*` in `libttsched`. The separate library is DDR-008 D-25, and the name mapping is in the section "P1 as Implemented" of LLD-008. The functions and types below are the same design under the implemented names.

```c
/* Excerpt of sample-apps/src/timpani_evt.h (library target timpani_evt) [Current]. An app writes only #include "timpani_evt.h" and does not repeat these lines. */
#include <stdint.h>

#define TIMPANI_EVT_PAYLOAD_MAX 64U              /* inline payload bytes per Event. Part of the ABI */

#define TIMPANI_EVT_E_INACTIVE (-1)              /* source not active, worker not bound, removed, daemon down, object missing, or Job closed by TIMPANI */
#define TIMPANI_EVT_E_FULL     (-2)              /* queue full (counted as overflow), or the handle table is full (open) */
#define TIMPANI_EVT_E_INVAL    (-3)              /* bad argument: len > 64, t_arr in the future or earlier than the previous arrival, bad task_id or handle, bad outcome */
#define TIMPANI_EVT_E_STATE    (-4)              /* wait while a Job is open, or done with no open Job */

enum { TIMPANI_EVT_COMPLETED = 0, TIMPANI_EVT_DISCARDED = 1 };

typedef int timpani_evt_t;                        /* source handle: >= 0 on success, < 0 (an error code) on failure */
struct timpani_evt_id    { uint64_t gen; uint32_t seq; };
struct timpani_evt_event { uint64_t gen; uint32_t seq; uint32_t len;
                           uint64_t t_arr_ns; uint64_t t_deadline_ns;
                           uint8_t payload[TIMPANI_EVT_PAYLOAD_MAX]; };   /* 96 bytes */

void          timpani_evt_init(void);             /* attach; call after the thread name is set, and again after E_INACTIVE */
timpani_evt_t timpani_evt_open(const char* task_id);
int           timpani_evt_post(timpani_evt_t src, uint64_t t_arr_ns, const void* payload,
                               uint32_t len, struct timpani_evt_id* id_out);
int           timpani_evt_wait(struct timpani_evt_event* ev);
int           timpani_evt_done(int outcome);
```

```c
/* sample-apps/src/libttsched.h: TT only, unchanged [Current] */
void ttsched_init(void);
int  ttsched_wait_next_period(void);
```

| Call | Caller | Arguments | Return | Rules |
|:--|:--|:--|:--|:--|
| `timpani_evt_open` | input adapter, worker initialization | `task_id` (1 to 15 bytes) | Handle (0 or greater). Negative: E_INVAL (bad id), E_FULL (table of 16 full) | Non-RT. May be called before registration. The same `task_id` returns the same handle. A post before the source is active returns E_INACTIVE |
| `timpani_evt_init` | worker (after naming its thread), and again after E_INACTIVE | None | None | Non-RT. Reads the calling thread name at call time. Attaches to `/timpani_evt`. If the object is missing, nothing is mapped |
| `timpani_evt_post` | input adapter | Handle, `t_arr_ns` (0 means now), payload, `len`, `id_out` (NULL allowed) | 0 accepted, negative creates nothing | One posting context per source at a time |
| `timpani_evt_wait` | worker | `ev` buffer | 0 Job started. E_INACTIVE after back-off. E_STATE if a Job is open. E_INVAL if `ev` is NULL | Sleeps if there is no Event |
| `timpani_evt_done` | worker | `outcome` | 0 recorded. E_STATE with no open Job. E_INACTIVE if TIMPANI already closed the Job. E_INVAL for a bad outcome (the Job ends as DISCARDED) | Required for every Job. There is no automatic completion |
| `ttsched_init`, `ttsched_wait_next_period` | TT tasks | None | `ttsched_init`: none. `ttsched_wait_next_period`: 0 when the slot of the task fired, -1 otherwise (skip the workload and call again) | libttsched, TT only |

**Calling rules.**
- If you pass `t_arr_ns`, it must be a CLOCK_MONOTONIC value. A future value, or a value earlier than the previous arrival of the same source, is E_INVAL.
- A value earlier than the current time is accepted as is. That delay counts against D ([A-08]).
- An arrival closer to the previous one than the MIT is counted as `mit_viol` and still accepted. It is not rejected.
- post, wait, and done take no lock. init and open take a process-wide mutex. Posts for the same source must be one context at a time. If there are several input threads, the app serializes the post calls. If this rule is broken, only the queue of that source can be corrupted. Multi-poster posting at the library level is P2 ([F-13]).
- `timpani_evt_wait` and `timpani_evt_done` are called only on the same worker thread. The open Job is per thread: done on another thread returns E_STATE. Calling them from another thread is a contract violation.
- Post, wait, and done do not allocate or take a lock. If there is no mapping, post and wait return E_INACTIVE and do not map by themselves. Mapping is done by `timpani_evt_init`.
- No API wakes a waiting worker without an Event. A waiting worker returns with E_INACTIVE when the daemon deactivates its source, and then calls `timpani_evt_init` again ([L-8], Chapter 12).

## 6. Rules Checklist

**Do**
- [ ] Read `t_arr` in the first statement at the input boundary. The delay after the boundary consumes D.
- [ ] Set the worker thread comm to `task_id` before `timpani_evt_init()`. There is one worker per source. Call wait and done only on that thread.
- [ ] End every Job with `timpani_evt_done()`. End an Event that is decided not to be processed as `TIMPANI_EVT_DISCARDED`. It is not success.
- [ ] Make each Job end before the next arrival so that the worker sleeps. Consecutive Jobs, or resumption after blocking, do not receive new budget and share the remaining budget of the same replenishment window.
- [ ] Handle every return code of post. Count E_FULL and E_INACTIVE as app statistics.
- [ ] The payload is an inline value of 64 bytes or less. Do not put a pointer in it.
- [ ] Check $0 < C \le D \le MIT$ and $T \le MIT$. Declare C larger than the measured maximum.
- [ ] Measure the thread used by the input adapter under the reference poster configuration.
- [ ] Write logs outside the Job. Do not place log output inside a Job (DDR-008 D-28: no print, log write or network send inside a Job).
- [ ] After normal-operation verification, fix MIT (= `period`) and C.

**Do not**
- Do not receive Events through a structure in which the worker reads a socket or timer directly. That structure still gets CBS budget enforcement, but it does not get the Event arrival time, per-Event deadline monitoring, or the Event-based fault counts ([HLD-008 §8.3] table, [REQ-008 §2.7]).
- Do not use a lock with contention, blocking I/O, `sleep`, or synchronous calls inside a Job. Blocking is allowed, but it is outside the guarantee of the admission formula, and the deadline is monitored ([A-06]).
- Do not set SCHED_EXT, priority, or affinity directly in the worker.
- Do not place an MIT determination or a deadline determination in the app. The post path counts MIT violations, and TIMPANI-N reports them.
- Do not post the same input again at a rebinding boundary. A re-post becomes a separate Event with a new `seq`. `gen` changes only at activation (bind or rebind). Preventing duplicate processing is the responsibility of the app.
- Do not place several workers on one source. A worker pool is not supported in P1.
- Do not use the L2 functions of `timpani_rt.h` (`timpani_evt_register`, `timpani_evt_mark_arrival`, `timpani_cbs_*`) in new code. They belong to `libtimpani_rt`, not to `libtimpani_evt`, although two of them have the same `timpani_evt_` prefix. The FCW example still uses them, and its move to the Event API is in [PR #105]. The library is slated for retirement ([REQ-008 §12]).

## 7. Errors and Diagnosis

### 7.1 Post Return Codes

| Code | Value | Meaning | What the app should do |
|:--|:--|:--|:--|
| 0 | - | Accepted. The Event `(gen, seq)` is created and the deadline is `t_arr + D` | No additional work |
| `TIMPANI_EVT_E_INACTIVE` | -1 | The source is not active, or the worker is not bound. Not registered, removal, daemon stop, and object missing are included here. A short interval just after binding, before the source is turned on, is also included (open issue L-14) | No Event is created. After `timpani_evt_init()`, decide whether to retry or discard. Prevent duplicate acceptance on retry |
| `TIMPANI_EVT_E_FULL` | -2 | The queue is full. This is an overflow. It is also returned when the handle table is full (open) | Not an Event. Count the number of discarded posts. The backlog of the worker is read as `accepted - started - cancelled` (accurate only in the quiescent state) |
| `TIMPANI_EVT_E_INVAL` | -3 | `len` above 64, `t_arr` in the future or earlier than the previous one, invalid handle (for example the negative result of a failed `timpani_evt_open`), NULL payload with `len` > 0 | App bug. Log it |

**[Current]** E_FULL occurs when the 8-record queue of the source (`TIMPANI_EVT_QDEPTH` 8) has no free record. Records that the worker has not yet passed count as occupied. So E_FULL can occur with fewer than 8 live Events ([HLD-008 §4.9]).
Overflow is counted as `overflow`. A post that returns E_FULL, or E_INACTIVE after its arrival was counted, is counted in `arrivals`. E_INVAL is not counted. So `arrivals - accepted` equals `overflow + revoked` in the normal path. When the queue is full, the later Jobs are late.

### 7.2 Wait and Done Return Codes

| Call | Return | Meaning | What the app should do |
|:--|:--|:--|:--|
| wait | E_INACTIVE | Cannot wait now. Returns after the 10 ms back-off [Current] | After `timpani_evt_init()`, wait again |
| wait | E_STATE | wait was called while a Job is open | Programming error. Find the missing done call |
| done | E_STATE | done was called while no Job is open | Programming error. Check that each done pairs with a preceding wait |
| done | E_INACTIVE | TIMPANI has already closed the Job (ABANDONED). Only the open flag is cleared | This is a late done. Go on to the next wait |
| done | E_INVAL | `outcome` is invalid. The Job ends as DISCARDED | App bug. Check the value |

**Job result.** Only COMPLETED is a successful end.

| Result | Ended by | Meaning |
|:--|:--|:--|
| COMPLETED | Worker (`timpani_evt_done(TIMPANI_EVT_COMPLETED)`) | Processing finished. If the end is after `t_dl`, it is a miss and is counted in `missed`. The end is the clock reading just before done (H-10) |
| DISCARDED | Worker (`timpani_evt_done(TIMPANI_EVT_DISCARDED)`) | Discarded by app policy. Not a success. If before the deadline, it is not a failure. If after the deadline, it is a failure (DMISS) |
| CANCELLED | TIMPANI | Closed before start (deactivation, re-registration, daemon cleanup). **[Current]** the code counts a miss when `now > t_dl` at close. Whether this is the final rule is undecided ([H-11, OI-21]) |
| ABANDONED | TIMPANI | Closed during execution, at re-activation only (a table with a new D, period, or worker). A deactivation (removal from the table, recovery STOP, clean daemon stop) keeps the running Job, and its `done()` still records the end. **[Current]** the same close rule as for CANCELLED applies. Whether this is the final rule is undecided ([H-11, OI-21]) |

### 7.3 Fault Types

The classification is in [REQ-008 PRT-005] and [LLD-008 §2.1]. The lines below are the current log strings of the code.

| Item | Where to see it | Status |
|:--|:--|:--|
| deadline miss (DMISS), L2 | `[EvtFaultPoller] L2 dmiss: task=<name> dmiss=<n>` and `[main] L2 fault: DMISS task=<name> count=<n>. Forwarding fault to Timpani-O.` in the timpani-n log | [Current] |
| deadline miss (DMISS), TT | `[FaultMonitor] Dmiss within limit: task_hash=0x<hex> dmiss=<n>/<limit>` (stdout) | [Current], TT only |
| budget overrun (BUDGET_EXCEED) | `[main] Fault threshold exceeded! Forwarding fault to Timpani-O. ... dmiss_count=0` in the timpani-n log | [Current] |
| MIT violation | `[main] L2 fault: MIT_VIOLATION task=<name> count=<n>. Forwarding fault to Timpani-O.` in the timpani-n log | [Current]. The count is per window of length `period` |
| overflow | `[EvtFaultPoller] L2 queue overflow: task=<name> overflow +<d>, total <n>` in the timpani-n log | [Current]. Log line only; no fault is forwarded |

**Meaning and reporting rule of each fault.**

| Fault | Meaning | Reporting rule | Check first |
|:--|:--|:--|:--|
| DMISS | The Job of an Event passed `t_dl`. It was still open when `t_dl` passed, or it ended after `t_dl`. Even if COMPLETED, it is a failure if `t_end > t_dl`. Once per Job in the counter | **[Current]** L2: reported once per source registration, when the count passes a nonzero `max_dmiss`. With 0, only a log line (`(no limit configured)`). **[PR #104]** once per workload, TT and CBS together (DDR-008 D-27). The count is kept in statistics regardless | The miss counter and the Job timing. Flags are [P2] (DDR-008 D-26; 7.4) |
| BUDGET_EXCEED | Actually entered throttling. It is an informational value. It does not mean a positive excess of execution | Counted once per throttle episode ([Current]). With the default build (`TIMPANI_SCX_ENQ_LAST` OFF) a CBS task that is alone on its CPU is throttled at most once per wake-up and can run past its budget, so not every overrun gives a report (issue #84; P1, open: STATUS-008 §4) | C declaration, arrival interval, consecutive Jobs, budget replenishment state |
| MIT_VIOLATION | The arrival interval is shorter than the MIT (= `period`). A violating arrival is also accepted and placed in the queue | **[Current]** at most one report per window of length `period`, when the window ends | Sender period and bursts, the `period` value |
| WATCHDOG | Reserved (P2) | - | - |

**Current wording.** The current example README and the log strings differ. The budget overrun line is not printed as `FAULT_BUDGET_EXCEED`, and the consumer prints `[libtimpani_rt] FAULT MIT_VIOLATION` only while the example uses `libtimpani_rt` (table in 8.4; removed in [PR #105]). The source is [examples/someip/README.md](../../examples/someip/README.md).
**Name correspondence.** L2 DMISS = `L2 dmiss` (poller) and `L2 fault: DMISS` (main). TT DMISS = `Dmiss` (fault monitor). The producer output `DEADLINE_MISS` is an example marker only. BUDGET_EXCEED = `Fault threshold exceeded!` with `dmiss_count=0`. The same line with a nonzero `dmiss_count` is a TT DMISS report. Overflow = `overflow` (E_FULL).
`accepted`, `arrivals`, `started`, and `missed` are SHM counter names [Current]. Reading them from outside the process is [P2] (SRS-008 §1.6 FR-N-026 and IF-V-004: the periodic snapshot and the exported statistics record on the trace channel).

### 7.4 DMISS Flags [Not implemented]

The flags below are designed. They are P2 (DDR-008 D-26; REQ-008 PRT-007) and are not in the code. Neither `FaultInfo` in the protos has a flags field. The code has two other kinds of bits: the SHM word bit `TIMPANI_EVT_W_MISSED` (bit 8, set once per Job) and the BPF job flags `JOB_FLAG_THROTTLED` and `JOB_FLAG_CARRYOVER`. Flags are not included in reports. Only the count is reported (PRT-007).

| Bit | Name | Meaning | Set by |
|:--|:--|:--|:--|
| 0x1 | MIT_RELATED | An MIT violation from the same source occurred after `t_arr - T_s` of the deadline-miss Job. It is a temporal-proximity flag, not a cause determination. Cause classification is P2 | FaultMonitor |
| 0x2 | THROTTLED | The server was in the throttled state at the detection time. It has a value only on the detection path | DeadlineMonitor |
| 0x4 | NOT_STARTED | The Event was still QUEUED at the detection time. The worker could not start it | DeadlineMonitor |
| 0x8 | LATE_COMPLETION | The deadline miss was set at the worker's end transition (`t_end > t_dl`) | Worker |
| 0x10 | DETECTED_LATE | Set during the close procedure (startup cleanup, deactivation, re-registration). It is a failure confirmed late, after a daemon outage | TIMPANI-N close procedure |

### 7.5 Check Order

Until the flags exist, use the counters and the log lines of 7.3.

1. **DMISS.** The designed flags are checked first [P2] (DDR-008 D-26):
   - NOT_STARTED: Check whether the worker was waiting in wait. Look at binding and CPU interference (TT, other L2).
   - THROTTLED: Check whether C is small and whether arrivals are consecutive. Check whether the budget was insufficient.
   - LATE_COMPLETION: Look at the processing time of the Job. Find blocking inside the Job.
   - MIT_RELATED: Check the MIT violations that are close in time first. Then look at the rest.
   With the current code, a rising `missed` count and the `L2 dmiss` line point to the same Jobs.
2. **BUDGET_EXCEED.** If it appears in normal operation, check the C declaration, arrival interval, and consecutive Jobs again. BUDGET_EXCEED is not evidence of underestimated C alone ([HLD-008 §8.2] ⑥).
3. **MIT_VIOLATION.** If it is not 0, the MIT is optimistic. Violating arrivals pile up in the queue and delay the later Jobs. It does not block them and only reports them.
4. **Count mismatch.** Look at the difference between `accepted` and the number of completions. Check in order: Jobs still open, `cancelled`, and `overflow`.

## 8. radar -> FCW Example

### 8.1 Current Structure [Current]

The current FCW example runs as two processes. The L1 TT task handles the periodic radar scan, and the L2 CBS worker handles the alarm determination. The Event API version is in [PR #105].

| Process / thread | Role | Class | API used in the current code |
|:--|:--|:--|:--|
| `mock_radar_producer` / `tt_task` | 20 ms periodic scan, alarm emission | L1 TT | `timpani_rt_init`, `timpani_tt_register`, `ttsched_wait_next_period` |
| `fcw_consumer` / vsomeip receive thread (`on_obstacle_alert_received`) | SOME/IP alarm reception, enqueuing | App input boundary | `timpani_evt_mark_arrival` (libtimpani_rt) |
| `fcw_consumer` / `cbs_task` (`cbs_worker_loop`) | Processes one collision determination | L2 CBS | `timpani_cbs_bind_thread`, `timpani_cbs_unbind_thread`, condition-variable queue |
| timpani-o | CPU placement and workload validation | Management | Outside the scope of this guide |
| timpani-n | BPF enforcement (TT wake-up, L2 budget), fault reporting | Node execution | Outside the scope of this guide |
| `scripts/mock_pullpiri.py` | Sends YAML to timpani-o | Test tool | `--host`, `--port`, `--config` |

The current parameters are as follows.
- `tt_task`: period 20000, runtime 2000, deadline 20000 (YAML).
- `cbs_task`: period 20000, runtime 2000, deadline 5000 (YAML). The MIT in the code is the `timpani_evt_register(..., 18000)` call of `libtimpani_rt`.
- The `cpu_affinity` in YAML is not used for placement. timpani-o chooses the placement from `available_cpus`.

The current API of [examples/someip/include/timpani_rt.h](../../examples/someip/include/timpani_rt.h) has eight APIs.
`timpani_rt_init`, `timpani_tt_register`, `timpani_tt_wait_period`, `timpani_evt_register`,
`timpani_evt_mark_arrival`, `timpani_cbs_bind_thread`, `timpani_cbs_unbind_thread`,
`timpani_cbs_register_socket` (legacy).
In [PR #105], this header keeps only the three TT functions (`timpani_rt_init`, `timpani_tt_register`, `timpani_tt_wait_period`). The other five are removed ([HLD-008 §8.4] (2)).

The current code calls `timpani_cbs_bind_thread` and `timpani_cbs_unbind_thread` for each Event (`fcw_consumer.cpp`). TIMPANI does the binding by thread name [Current]. The example stops calling bind and unbind in [PR #105].

### 8.2 Execution Environment and Startup Order

[examples/someip/README.md](../../examples/someip/README.md) organizes the current execution procedure. Only a summary is given here.

**Prerequisites [Current]**
- The kernel must support sched_ext and BTF (`/sys/kernel/btf/vmlinux`). Mainline 6.12 has the legacy API, and from 6.13 it has the DSQ API.
  Building requires clang, libelf, and linux-tools ([timpani-n/README.md](../../timpani-n/README.md)).
- Build the example with CMake (`examples/someip`). Build timpani-o and timpani-n. The example and the library are Linux-only (futex, prctl).
  The real vsomeip is not required. The mock headers in the repository (`examples/someip/mock_include`) replace it with 127.0.0.1 UDP.
- Python environment: the packages are listed in `scripts/requirements.txt` (grpcio, grpcio-tools, protobuf, PyYAML; pytest for the tests).
  The virtual environment path differs by script. `mock_pullpiri.py` and `verify_pipeline.sh` use `$TIMPANI_ROOT/.venv`, and the example README uses `scripts/.venv`. Install into both paths until the paths are unified.
- Put **isolated CPUs** (CPUs separated from general work) in `available_cpus` of `node_configurations`. The README example is `[2]`. The node ID must be the same as the node ID of timpani-n.
- timpani-n requires root privilege (`sudo`). Both apps run in a shell inside the isolated CPU cgroup. This README has no cgroup setup procedure. Placement is the responsibility of the system ([A-09]).

**Notes and known issues [Current]** (confirmed by reading the source; not confirmed by running it)
- The protobuf stubs `scripts/schedinfo_pb2.py` and `scripts/schedinfo_pb2_grpc.py` match the current proto, including `temporal_class`. After any proto change, regenerate them with `scripts/gen_proto_stubs.sh`.
- `mock_pullpiri.py` stops with an error if the stubs have no `temporal_class` field, and if the YAML has a key that it does not know. It does not skip them silently. A workload without the `temporal_class` key is sent as `TEMPORAL_PERIODIC` (TT), without an error.
- If timpani-n cannot find an isolated CPU, it prints FATAL and ends. The repository documentation has no procedure for creating isolated CPUs and cgroups.
- The workload IDs in the app code (`radar_workload`, `fcw_workload`) differ from the `workload_id` in YAML.
  Binding is done by thread name (`tt_task`, `cbs_task`), so it does not affect behavior.
- The example compiles `libttsched.c` separately inside `timpani_rt`. Changing only `libttsched.so` does not affect the example. Rebuild the example.

**Current startup order [Current]**
1. Start the consumer (`fcw_consumer`) first.
2. Start the producer (`mock_radar_producer`). It waits for the wake-up signal.
3. Start timpani-o.
4. Start timpani-n. If necessary, pass the recording option.
5. Run `mock_pullpiri.py --config mock_pullpiri.yaml` last.

**Why the apps start first [Current]** The daemon looks up each worker once, when it applies a workload table. A worker that does not exist yet at that time is reported as "CBS task not found" and is looked up again only at the next table. A post before the worker is bound returns E_INACTIVE. Late binding of a worker that starts after the table is [PR #104] ([HLD-008 §8.4] (3)).

Part of the README is outdated.
`LD_LIBRARY_PATH=.` is still needed now, because the current build creates `timpani_rt` as a shared library (`examples/someip/CMakeLists.txt` line 17). Do not remove the instruction until the build changes to static linking.
The "section 5.3" reference in the body points to a section that does not exist ([HLD-008 §8.4] (2)). The MIT and wake-up rows of the anomaly injection table are logs of `libtimpani_rt`. In [PR #105], these determinations are removed.

#### What the TIMPANI-N daemon does for the app (P1 as implemented)

> **Status of This Subsection**
> - It describes P1 as implemented in PR #87 (merged 2026-12-11): a separate library `libtimpani_evt` (`timpani_evt.h`, `timpani_evt_init/open/post/wait/done`) with its own shared-memory object `/timpani_evt` (DDR-008 D-25). libttsched and `/timpani_ttsched` stay TT-only.
> - It is verified by host tests and by the three target devices of issue #53 (reports on the issue). Items marked [PR #104] are not in `develop_1.0`.
> - The rest of this guide uses the implemented names. HLD-008 and LLD-008 keep the proposal names in their body and give the name mapping in their section "P1 as Implemented" (see the header note).

- The daemon creates `/timpani_evt` when it starts and removes it when it stops. When the object is missing, `timpani_evt_init()` maps nothing, and later calls return `E_INACTIVE`.
- The daemon looks up the worker by name (= `task_id`) once per table apply: a process name first, then a thread name. So the worker thread must exist with its name set when the table is applied, and it calls `timpani_evt_init()` after setting its name. If it does not exist, the apply error is "CBS task not found", the worker is looked up again only at the next table, and a source that was active is deactivated.
- The source becomes active only after the worker is switched to `SCHED_EXT`, with D = `deadline_us` (TIMPANI-O uses the period when Pullpiri gives 0). Until then `post` returns `E_INACTIVE`.
- A table with a new D, period or worker (a restarted worker included) re-activates the source: queued Events are cancelled, and `done()` of a running Job returns `E_INACTIVE` because the Job is abandoned.
- After the source is removed from the table, after a recovery STOP, or after a clean daemon stop, `post` returns `E_INACTIVE`, and `wait` returns `E_INACTIVE` after a 10 ms back-off. Call `timpani_evt_init()` and retry. A RUNNING Job can still end with `done()`.
- The bullet above covers a clean daemon stop and restart. After the daemon was killed, the old slots stay active: a process that has not called `timpani_evt_init()` again keeps posting into the old object, nothing is monitored or reported, and the return codes do not show it.
- For an L2 source the daemon reports `DMISS` once per source registration, when the miss count passes a nonzero `max_dmiss`. With 0, there is only a log line ([Current]). [PR #104] changes this to once per workload, TT and CBS together (DDR-008 D-27). At most one `MIT_VIOLATION` is reported per window of length `period`, when the window ends ([Current]). The miss count rises once per Job: by DeadlineMonitor, by a late `done()`, or at close (deactivation or re-activation). Queue overflow is only a timpani-n log line. `BUDGET_EXCEED` comes from the BPF fault path.
- The full list by moment is in [OVERVIEW-008 §3](OVERVIEW-008-event-driven-workload-support.md#role-of-the-timpani-n-daemon-in-the-event-path-p1-as-implemented).

### 8.3 P1 Changes (Before and After)

The columns are `develop_1.0` and the open pull request [PR #105].

| Item | Current | [PR #105] | Rationale |
|:--|:--|:--|:--|
| Library | `libtimpani_rt` (`timpani_rt.h`, `/timpani_rt` SHM) | `timpani_evt.h` through the static library `timpani_evt_static`. `timpani_rt.h` keeps the three TT functions. `timpani_rt_shm.h` is deleted | [HLD-008 §8.4] (2) |
| Workload MIT | `timpani_evt_register(..., 18000)` in code | None. MIT is `period` (Chapter 2). The register call is removed | [LLD-008 §7.2] |
| Arrival point | `timpani_evt_mark_arrival(svc, inst, evt, seq)` | `timpani_evt_post(event_source, t_arr_ns, payload->get_data(), sizeof(RadarTarget), nullptr)` in the vsomeip rx handler. `t_arr_ns` is read in the first statement of the handler | [LLD-008 §7.2] |
| Queue and locks | `std::queue`, `std::mutex`, `std::condition_variable` | No input queue and no lock. The worker takes Events with `timpani_evt_wait`. A single-producer ring (`spsc_ring.h`) hands each Job result to the log thread `fcw_log`, which prints outside the Job | [HLD-008 §8.4] (2), DDR-008 D-28 |
| Worker loop | Condition variable wait, processing of one item, binding and sleep | `timpani_evt_wait`, processing, `timpani_evt_done` | [LLD-008 §7.2] |
| Binding | bind and unbind for each Event | Removed. TIMPANI does the binding by thread name | [LLD-008 §7.2] |
| Workload period | `period` 20000 | `period` 18000 in [PR #104]. The [PR #105] YAML still has 20000 | [HLD-008 §8.4] (2) |
| Local determination | `OVER_BUDGET`, `DEADLINE_MISS` strings | Consumer log only. The determinations are the timpani-n faults | [HLD-008 §8.4] (2) |
| Delay injection | `--wakeup-delay-ms`: sleep before binding | A delay in the rx handler before post. Delay after arrival consumes D | [LLD-008 §7.2] |
| Termination | Condition variable `notify_all`, worker `join` | Worker detached, left to process exit | [LLD-008 §7.2] |

The detailed list of FCW source code changes is in [HLD-008 §8.4] (2). The verification criteria after the changes are in the same section (3).

### 8.4 Current Anomaly-Injection Method [Current]

The options below are in the current code (`fcw_consumer.cpp`, `mock_radar_producer.cpp`). The commands and the expected log lines of each case for the Event API version are in the run guide `doc/docs/run-guide-008-event-driven.md` [PR #105]. This guide does not repeat them.

| Run | Consumer (fcw_consumer) | Producer (mock_radar_producer) | Where to check (current) |
|:--|:--|:--|:--|
| Normal | Default | Default | No anomaly |
| MIT violation | Default | `--burst-ms 5` | `FAULT MIT_VIOLATION` line in the consumer log (`libtimpani_rt`) |
| Wake-up delay | `--wakeup-delay-ms 5` | Default | `FAULT E2E_LATENCY_EXCEEDED` line in the consumer log (`libtimpani_rt`). Limit 3 ms |
| Budget overrun | `--overrun-ms 10` or `-be [N]` | Default | `Fault threshold exceeded!` line in the timpani-n log. The string `FAULT_BUDGET_EXCEED` is not printed |
| TT deadline miss | Default | `--tt-overrun-ms 25` | The `DEADLINE_MISS` marker in the producer output line (`mock_radar_producer.cpp` line 213). The `[FaultMonitor] Dmiss ...` line in timpani-n is printed with a hash. timpani-o forwards it only after `max_dmiss` is exceeded |
| CBS deadline miss | `--overrun-ms 10` | Default | The `DEADLINE_MISS` marker in the consumer output line (`fcw_consumer.cpp` line 126, when the response time exceeds 5 ms). The current example gives no L2 DMISS line in timpani-n. The L2 line `[EvtFaultPoller] L2 dmiss` appears with the Event API version ([PR #105]) |

**Note.** `--burst-ms` changes the producer's wake-up to a local timer. It tests only the MIT path. The brackets in `-be [N]` denote an optional argument. If omitted, N is 30, and that Job uses 3 ms. The budget is 2 ms.

**Expected results of the same experiment in P1 (design arithmetic, not measured)** [HLD-008 §8.4] (3). The timeline below is the case of `-be [N]`. It is the sequence in which one Job that uses 3 ms passes through a budget of 2 ms and a replenishment window of 18 ms. The window is 18 ms only with `period` 18000 ([PR #104]); the YAML in `develop_1.0` gives 20 ms. The timeline assumes that the server is throttled. With the default build that needs another runnable task on the same CPU, or a build with `TIMPANI_SCX_ENQ_LAST` ON (not verified on a target). The times are in ms, with the arrival time `t_arr` set to 0, and assume that the activation equals the arrival because the worker is sleeping.

| Time (ms) | Occurrence |
|:--|:--|
| 0~2 | After the 2 ms budget is fully used, work remains and the server is still runnable, so it enters throttling. BUDGET_EXCEED once |
| 5 | DeadlineMonitor detects that the deadline has elapsed before completion. DMISS (the THROTTLED flag is [P2], SRS-008 §1.6 FR-N-027) |
| 18 | The replenishment window ends, and the 2 ms budget is filled. The throttled server resumes (promotion) |
| 19 | Uses the remaining 1 ms and completes. `t_end` = 19 ms |

This expectation has not been confirmed by measurement.
- `--overrun-ms 10`: Each Job uses 10 ms, so one Job spans several windows (2 ms per window). Each Job is expected to produce DMISS. If arrivals (20 ms) pile up faster than processing and the queue fills, E_FULL occurs. Accepted Events are either processed or recorded as deadline misses.
- `--burst-ms 6`: MIT_VIOLATION is counted. This mode is not a test of L1 protection.

## 9. Inputs other than SOME/IP (evttask)

**Status [Current].** `sample-apps/src/evttask.c` is a test app for the Event API. It is built as the target `evttask` and links `timpani_evt` (`sample-apps/CMakeLists.txt`). It has no socket input. A Unix datagram source (`AF_UNIX`, `SOCK_DGRAM`) with a receive thread is a design in [LLD-008 §7.1] and [HLD-008 §8.5] and is [Not implemented].

The app has two threads. A poster thread (`evt_poster`) calls `timpani_evt_post` with a 16-byte payload (a running number and its complement) on a period. A worker thread, named by `--name` (default `cbs_task`), takes each Event, burns CPU time, and ends the Job. There is no Job log in P1 (the Job log is P2, SRS-008 §1.6 IF-L-004). So the app checks that every accepted Event reaches the worker once and in order, and prints one line `EVTTASK name=... result=PASS|FAIL|NONE`. Exit codes: 0 PASS, 1 FAIL, 2 usage error, 3 NONE (no Event accepted).

**Options [Current].** `--name ID` (default `cbs_task`), `--period-us N` (default 10000, the poster period), `--work-us N` (default 1000, CPU burn per Job), `--slow-every N` with `--slow-work-us N`, `--burst N` (default 1), `--burst-gap-us N`, `--count N`, `--duration-s N`, `--drain-ms N` (default 2000), and `--help`.

| Item | FCW (`cbs_task`) | evttask (`--name`, default `cbs_task`) |
|:--|:--|:--|
| Source and input adapter | ObstacleAlert, vsomeip handler | Poster thread calling `timpani_evt_post` |
| C | 2000 µs | `runtime` in YAML (2000 µs for `cbs_task`). The work per Job is `--work-us` (default 1000 µs; the run guide of [PR #105] uses 500 µs) |
| D | 5000 µs (daemon-published, `deadline` in YAML) | Same mechanism, from the YAML `deadline` |
| D (combination b) | 6000 µs | 6000 µs |
| T | 18000 µs in [PR #104] (20000 in `develop_1.0`) | `period` in YAML |
| MIT | = `period` | = `period` |
| Assigned CPU | CPU 0 | Placement from `available_cpus` |

Assignment codes (design, not verified against code): (a) standalone placement, (b) the same CPU 0 with combined parameters (FCW's D 6 ms), (c) the same CPU 0 with the default FCW parameters and a second L2 task. In (b) and (c) the two tasks run on one node, so start evttask with a `--name` other than `cbs_task` and declare that name in the YAML.

Design arithmetic (candidate values; not a measurement, and the sum is not computed by the code). The sum is the deadline condition, which is P2 (DDR-008 D-26; SRS-008 §1.6 FR-O-013, formula 1). P1 admission is the per-CPU utilization bound [Current] plus the parameter checks [PR #104]:
- (a) Different isolated CPUs: FCW gives 2000 + 2000 + 100 = 4100 ≤ 5000. evttask (C 500 µs) gives 500 + 0 + 100 = 600 ≤ 5000. The two checks are independent for each CPU.
- (b) Same CPU 0, combined parameters: FCW raises D to 6000. 2000 + 2000 + 100 + (500 + 1000) = 5600 ≤ 6000. evttask is also 5600 ≤ 6000. The margin is 400 µs.
- (c) A second L2 task on the same CPU with the default FCW parameters: 5600 > 5000, so it is rejected by the deadline condition, which is P2 (DDR-008 D-26). REQ-008 §5.1 puts the rejection of this case (AC-008-16 (c)) in the P1 part, and STATUS-008 §3 gives it as not shown. The rejection behavior of TIMPANI-O is a design statement and was not verified.

The test criteria are as follows. (a) The result of another app must not change even if one app runs away. (b) The runaway app shows BUDGET_EXCEED and its own deadline misses, and the other app has no deadline misses. (c) It must be rejected. In REQ-008 §5.1 (AC-008-16) the isolation comparisons (a) and (b) are the P2 part, and (c) is the P1 part.

## 10. P1 Limitations

| Limitation | Description | Source |
|:--|:--|:--|
| Posting context | One post context per source. The library takes no lock on post, so a violation can break that source's queue. The app serializes multiple input threads | [LLD-008 §6.4], [C-08] |
| Worker | One worker per source. The worker pool is not supported in P1 | [HLD-008 §8.3] |
| Number of sources | One source per L2 task. For several kinds, split the tasks | [REQ-008 §2.2], [OI-16] |
| payload | Only 64-byte inline is supported (`TIMPANI_EVT_PAYLOAD_MAX`). Large payloads are P2 | [F-13] |
| Daemon outage | While the daemon is down, deadlines are not monitored. A clean stop cancels the queued Events (a miss is counted when `now > t_dl` at that close, but nothing reports it) and removes the object. After a kill, the old object is dropped at the next start without a closing sweep: its Events are not closed, counted, or reported (Section 8.2). The startup cleanup is [Not implemented]: P1, open (STATUS-008 §4, FR-N-029). The `DETECTED_LATE` flag is [P2] (SRS-008 §1.6 FR-N-029). No deadline detection while the daemon is down is a recorded P1 limit (DDR-008 D-26) | [LLD-008 §6.4], DDR-008 D-26 |
| Blocking Job | Outside the guarantee of the admission formula. Deadlines are monitored | [A-06], [H-17] |
| Cancellation of wait | No API wakes a waiting worker without an Event | [L-8] |
| source activation gap | A post made after the worker is bound and before the source is turned on returns E_INACTIVE. This is an open issue | [L-14] |
| Re-registration boundary | One count can be attributed to the previous or the new registration. It does not affect the determination | [LLD-008 §9] |
| Poster death | If the poster dies after it published the Event and before it woke the worker, the Event is monitored for its deadline, and a waiting worker takes it at its next re-check (every 100 ms) or at the next post. One `accepted` count can be missing | [LLD-008 §6.4] (A8) |
| Trust | Every process that can write to SHM is trusted. Isolation is P2 | [C-09], [F-14] |
| Numbers | All numbers are candidates. Do not use them as pass criteria before measurement. The quantitative bounds and their measurement are P2 | [REQ-008 §4.6], DDR-008 D-26 |
| Admission formula | It is a sufficient condition. It is not a proof. Its deadline condition with the blocking terms is [P2], and the code does not compute it. P1 admission is the per-CPU utilization bound [Current] plus the parameter checks [PR #104]. The values of its terms are to be confirmed by measurement | [HLD-008 §3.6], DDR-008 D-26, SRS-008 §1.6 FR-O-013 |
| Existing TT apps | P1 does not change `libttsched` or `/timpani_ttsched`. TT apps need no change. Only an L2 app links `timpani_evt` | `sample-apps/CMakeLists.txt` |

## 11. Frequently Asked Questions

**Q1. Is one Event one Job? Can several Events be grouped and processed together?**
A. One Event is one Job. They are not grouped. An Event that arrives during processing accumulates as QUEUED and is received one at a time in the next wait ([REQ-008 §2.4] R2, R3).

**Q2. Is it wrong for the worker to read the socket directly?**
A. It can be run. CBS budget enforcement is still kept. However, it does not get the Event arrival time, MIT counting, or deadline monitoring based on Events. A structure that separates the receive thread and posts is recommended ([HLD-008 §8.2] decision table).

**Q3. If the budget is used up and the worker sleeps, is it throttled?**
A. Exhausting the budget exactly and then sleeping alone does not cause throttling. If it wakes for the next Event when the replenishment window has not ended and the remaining budget is 0,
it is throttled before a new Job starts. If it wakes after the window has ended, the budget is replenished to C. If it wakes when the time remaining until the window ends is at most the tolerance `tol`, it is also treated as ended ([REQ-008 PRT-001], [DDR-008 D-04]). In the code this tolerance (`CBS_ACT_TOL_US`, 50 µs) applies at activation only [Current]. At promotion no tolerance is applied. BUDGET_EXCEED is an informational value that signals actual entry into throttling.

**Q4. Is the deadline D after the activation time?**
A. No. The deadline is `t_arr + D`. Activation, budget replenishment, resumption, and worker delay do not move the deadline later ([REQ-008 PRT-008]). A value obtained by adding D to the activation time is not the deadline.

**Q5. What happens when the queue is full?**
A. The post returns E_FULL. The input is not an Event, so the app counts the discarded inputs and decides the processing policy. Accepted Events can also lose their counts or monitoring when the poster dies, when re-registration happens, or during a daemon outage (Chapter 10).

**Q6. Is it acceptable to write logs inside a Job?**
A. No. Log output can block. A full pipe or terminal output also blocks. Do not output logs inside a Job ([HLD-008 §8.1] item 6). DDR-008 D-28 records it as a rule for applications, which TIMPANI does not enforce: a Job only computes, and print, log write and network send are done by a separate thread that is not a real-time task. The Job hands the values over through a lock-free ring.

**Q7. Can several workers be used to split the processing of Events?**
A. Not in P1. Only one worker per source is used. Multiple workers are subject to review in P2.

**Q8. How is C determined? What value do we start with?**
A. It is determined by measurement. The method is in Chapter 4, step 3, and in [HLD-008 §8.2]. `budget_used_us` is in the timpani-n BPF map but is not exposed to the app ([P2]: SRS-008 IF-V-001, §1.6 FR-N-020), so the CPU-time method of Chapter 4, step 3 is the practical one. The FCW starting value is C 2 ms. This value is a candidate.

**Q9. Must the app check the MIT directly?**
A. No. The app does not make its own MIT determination or deadline determination. The post path counts the arrivals and MIT violations in the shared counters, and TIMPANI-N reads and reports the MIT violations ([HLD-008 §8.1] item 12).

**Q10. What happens if the processing time exceeds D?**
A. It is a deadline miss (DMISS). It is counted once per Job in `missed`, either by DeadlineMonitor before completion or at a late `done`. Even if the worker finishes later, the Job is counted only once. The LATE_COMPLETION flag is [P2] (REQ-008 §5.1, AC-008-14; Sections 7.4 and 7.5).

**Q11. What happens to the Events in the queue when the daemon restarts?**
A. **[Current]** A clean stop deactivates every source (queued Events are cancelled, and a miss is counted if the deadline has passed, but nothing reports it) and removes the object. The restarted daemon creates a new object with a new `instance_id`, so every `gen` differs.
After the daemon was killed, the old object is dropped at the next start without a closing sweep: its Events are not closed, counted, or reported, and a process posts into it until it calls `timpani_evt_init()` again (Section 8.2). The cleanup of the old object ([REQ-008 AC-008-15] (d)) is [Not implemented]: P1, open (STATUS-008 §4, FR-N-029). The `DETECTED_LATE` flag is [P2] (SRS-008 §1.6 FR-N-029; Chapter 10). The daemon heartbeat and SHM isolation are undecided (H-16).

## 12. References and Undecided Items

**References**
- Requirements and terms: [REQ-008-event-driven-workload-support.md](REQ-008-event-driven-workload-support.md) (§0.1 defines P1 and P2; §5.1 gives the P1 part of the split acceptance criteria)
- System requirements: [SRS-008-event-driven-workload-support.md](SRS-008-event-driven-workload-support.md) (a Phase per ID; §1.6 gives the P1 part of the `P1*` items). Implementation and verification state per requirement and per acceptance criterion: [STATUS-008-event-driven-workload-support.md](STATUS-008-event-driven-workload-support.md) (§4 lists what is open in P1)
- Design decisions: [DDR-008-event-driven-workload-support.md](DDR-008-event-driven-workload-support.md) (the new decisions D-25 to D-29 are in §2, after D-24; §2.0 gives the state of D-01 to D-24, whose bodies are unchanged and keep the proposal names)
- High-level design: [HLD-008-event-driven-workload-support.md](HLD-008-event-driven-workload-support.md) (Chapter 8 is the app adoption procedure; the body keeps the proposal names, and the section "P1 as Implemented" has the name mapping and the "Not built" list)
- Detailed design: [LLD-008-event-driven-workload-support.md](LLD-008-event-driven-workload-support.md) (Chapter 6 API, Chapter 2 proto proposal, Chapter 9 failure modes; the body keeps the proposal names, and the section "P1 as Implemented" has the name mapping and the "Not built" list)
- Contract amendment agreement: [P1-008-event-job-contract-amendment.md](P1-008-event-job-contract-amendment.md)
- Overview: [OVERVIEW-008-event-driven-workload-support.md](OVERVIEW-008-event-driven-workload-support.md)
- Current example: [examples/someip/README.md](../../examples/someip/README.md)
- Current example source: [fcw_consumer.cpp](../../examples/someip/radar_based_fcw/fcw_consumer.cpp)
- Current example source: [mock_radar_producer.cpp](../../examples/someip/radar_based_fcw/mock_radar_producer.cpp)
- Current workload YAML: [scripts/mock_pullpiri.yaml](../../scripts/mock_pullpiri.yaml)
- Current sample apps: [sample-apps/README.md](../../sample-apps/README.md), [sample-apps/src/timpani_evt.h](../../sample-apps/src/timpani_evt.h), [sample-apps/src/libttsched.h](../../sample-apps/src/libttsched.h)

**Undecided items (items that can change this guide)**

| ID | Undecided content | Effect on this guide |
|:--|:--|:--|
| H-8 | Confirm that the vsomeip handler is called only from one thread | Chapter 4, step 6 post serialization, `t_arr` order, E_INVAL |
| H-10 | Definition of the completion time `t_end` and race tolerance. The definition is left as an interpretation, and the monitoring and race tolerance (OI-20) remain open | Section 1.2 Job states, Section 7.2 completion determination |
| H-11, OI-21 | Interpretation that Jobs closed by TIMPANI (CANCELLED, ABANDONED) are not counted as failures | Section 7.2 table for CANCELLED and ABANDONED |
| H-14, OI-18 | Measurement of posting cost, $L_{post}$, $L_{del}^{max}$, $\delta_{ovr}$, and the 400 µs margin. By DDR-008 D-26 the bounds and their measurement are P2 (SRS-008 §1.6 FR-L-004, TMG-004, TMG-016). The values stay candidates | Chapter 5 call rules and Chapter 9 admission arithmetic |
| H-15 | Approval of FCW example configuration changes (period 18 ms, combined D 6 ms) | Chapter 4, step 4 and the table in 8.3 |
| H-19, OI-23 | C measurement procedure and margin ratio rule | Chapter 4, step 3 |
| H-20, OI-24 | `t_arr` basis at rebinding (original arrival time or re-post time) | Chapter 4, step 6, and Section 7.1 |
| OI-19 | Decided in part: the Project Leader approved the public API, the `/timpani_evt` layout with 32 slots, and the minimum protobuf change on 2026-12-07 (DDR-008 D-25, D-29); they are implemented (Chapter 5). Still open (P2, each needs a protobuf approval; SRS-008 Summary, DDR-008 D-29): the dedicated MIT field, the fault time field of the schedinfo FaultInfo, and `flags`, `job_seq` and `job_gen`. The export of the counters is not an item of REQ-008 OI-19: it is the statistics record on the trace channel and is P2 (SRS-008 §1.6 FR-N-026, IF-V-004) | Chapter 4, step 4 and Section 7.3 |
| H-12, OI-22 | DeadlineMonitor scan cost and jitter PoC. The detection latency bound and its measurement are P2 (SRS-008 §1.6 TMG-014); the PoC stays open | 7.3 detection latency |
| H-16 | Daemon heartbeat and SHM isolation. No deadline detection while the daemon is down is a recorded P1 limit (DDR-008 D-26) | Chapter 10, daemon outage; Chapter 11, Q11 |
| H-17 | Method to guarantee blocking Jobs in P2 | Chapter 6, blocking rules |
| L-8, L-14 | Cancellation API for wait and handling of the source activation gap | Chapter 5, Chapter 10 |

This guide describes the implemented P1. It is revised when the numbers are measured, when [PR #104] and [PR #105] are merged, and when the 008 documents of PR #106 are merged or changed.
