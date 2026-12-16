
<!--
* SPDX-FileCopyrightText: Copyright 2026 LG Electronics Inc.
* SPDX-License-Identifier: MIT
-->

# Run guide: event-driven samples (feature 008, P1)

How to run the two event-driven samples by hand on one Linux node: `evttask` (no SOME/IP) and the
radar FCW sample (`mock_radar_producer`, `fcw_consumer`). Each sample has a normal case and fault
cases, with the log lines to look for.

- Event: one `timpani_evt_post()` call. Job: one run of the event-driven task `cbs_task` for one Event.
- `cbs_task`: period T 18,000 us (also the MIT), runtime C 2,000 us, deadline D 5,000 us,
  `max_dmiss` 2. The time-triggered task `tt_task` of the FCW producer runs every 20 ms.
- The quoted lines are from target runs in December 2026 (x86, 6.12 RT), unless a source file is
  named. `<...>` marks a value that changes per run. `node1` stands for the node name.
- The numbers of the `evttask` fault cases (deadline miss, MIT violation, queue full) are from an
  earlier run of the Event core (source `1678138`, 2026-12-08, three devices). The later trees were
  run with the normal `evttask` cases only.
- The sections "Late start" and "Rejected workload", the task name and `node_time_ns` in the
  TIMPANI-O fault lines, the once-per-workload rule for deadline misses, and the period 18000 in
  `scripts/mock_pullpiri.yaml` need the TIMPANI-O and TIMPANI-N changes of branch
  `feat/53-p1-basic-o-n`.

## 1. Prerequisites and build

- Linux with sched_ext (`/sys/kernel/sched_ext/state`) and BTF at `/sys/kernel/btf/vmlinux`.
  Run on: 6.12 RT (x86, Raspberry Pi 5) and 6.18 RT (Raspberry Pi 5).
- Isolated CPUs (`/sys/fs/cgroup/cpuset.cpus.isolated`); `available_cpus` in the node file lists
  only those. The application threads must be allowed to run on the CPU that TIMPANI-O assigns. In
  the target runs each application was put into the cgroup of the isolated CPUs and its affinity
  was set to them before it started.
- Clone with `git clone --recurse-submodules` (libbpf is a submodule) and install the build
  dependencies named in `timpani-n/README.md` (bpftool, clang, libelf, zlib, gRPC, protobuf) and
  in the TIMPANI-O README.
- TIMPANI-N runs as root. In the target runs every program was started as root. `<venv>` below is a Python environment with `scripts/requirements.txt`.

From the repository root. `TIMPANI_SCX_ENQ_LAST` is `OFF` by default; `ON` makes the BPF scheduler
throttle a CBS task that is alone on its CPU. `ON` is a test option (see the option text in
`timpani-n/CMakeLists.txt`). Each case names the build it uses.

```bash
cmake -S timpani-o -B build/o && cmake --build build/o -j"$(nproc)"
```

```bash
cmake -S timpani-n -B build/n-off -DTIMPANI_SCX_ENQ_LAST:BOOL=OFF && cmake --build build/n-off -j"$(nproc)"
```

```bash
cmake -S timpani-n -B build/n-on -DTIMPANI_SCX_ENQ_LAST:BOOL=ON && cmake --build build/n-on -j"$(nproc)"
```

```bash
cmake -S examples/someip -B build/ex && cmake --build build/ex -j"$(nproc)"
```

```bash
cmake -S sample-apps -B build/sa && cmake --build build/sa --target evttask -j"$(nproc)"
```

## 2. Configuration

Node file for TIMPANI-O. The key is the node name of TIMPANI-N (`-n`, default: host name):

```yaml
nodes:
  node1:
    available_cpus: [3, 2]     # one-CPU variant: [3]
```

Workload: `scripts/mock_pullpiri.yaml` (`fcw_producer_tt`/`tt_task`, `verify_wl_cbs`/`cbs_task`).
A task without `node_id` gets the host name of the machine that runs `mock_pullpiri.py`; add
`node_id: node1` when the node name differs.

```yaml
  - workload_id: verify_wl_cbs
    temporal_class: TEMPORAL_SPORADIC
    tasks:
      - name: cbs_task          # = thread name of the worker
        priority: 18
        policy: FIFO
        cpu_affinity: 0x1
        period: 18000           # also the MIT in P1
        runtime: 2000
        deadline: 5000
        release_time: 0
        max_dmiss: 2
        node_id: node1
```

## 3. Start order

Applications first (all cases except "Late start"):

| Step | Command (repository root unless `cd` is shown) | Check |
|:--|:--|:--|
| 1. TIMPANI-O | `build/o/timpani-o -c <node file>` | `OrchestratorServer listening on port 50060` |
| 2. Application | `cd build/sa && LD_LIBRARY_PATH=. ./evttask ...`, or `cd build/ex && LD_LIBRARY_PATH=. ./radar_based_fcw/fcw_consumer` and `./radar_based_fcw/mock_radar_producer` | FCW consumer: `[fcw] Event source opened: cbs_task (libtimpani_evt)`; producer: `[radar] Using ttsched futex wakeup (/timpani_ttsched SHM)...`; `evttask` prints nothing before it ends |
| 3. TIMPANI-N | `sudo build/n-on/timpani-n -n node1 127.0.0.1` | `[EvtShmOwner] shm /timpani_evt created, instance_id <n>`; TIMPANI-O: `[Orchestrator] Node connected: node1` |
| 4. Workload | `<venv>/bin/python3 -u scripts/mock_pullpiri.py --host 127.0.0.1 --port 50052 --config <workload file>` | `[mock_pullpiri] ✓ Success for 'verify_wl_cbs' (status=0)`; TIMPANI-O: `[Orchestrator] TableApplied from node1 table=table_v1 success=1` |

- After step 3: `/sys/kernel/sched_ext/state` is `enabled`, `/sys/kernel/sched_ext/root/ops` is `timpani`.
- After step 4, TIMPANI-N: `[main] Activated L2 Event source cbs_task` and
  `[main] Registered CBS task in BPF: cbs_task tid=<tid> cpu=<cpu> budget=2000us period=18000us hash=0x<hash>`.
- Faults: TIMPANI-O prints `Notifying Pullpiri - ...` when it sends a fault. The target runs had a
  receiver for the fault service of Pullpiri (`-f <host> -p <port>`, default port 50053). Without
  one each send fails (`NotifyFault failed: ...`, `Fault queued for retry. queue_size=<n>`) and is
  tried again before the next fault, so the same `Notifying Pullpiri` line repeats (source
  `fault_client.cpp`). Count reports then with the TIMPANI-N lines (`L2 fault:`,
  `Fault threshold exceeded!`) or the TIMPANI-O lines `[Orchestrator] Fault from` and
  `DMISS limit reached`, which are printed once per report.

**Late start (late binding).** Order 1, 3, 4, then 2. TIMPANI-N applies the table with the tasks
missing and scans for them once per second:

```text
[main] CBS task not found in /proc: cbs_task
[main] Task not found in /proc: tt_task
[main] Table applied with unresolved task(s): cbs_task,tt_task
[main] Late binding: found cbs_task,tt_task; applying the stored table again
[main] Late binding done: unresolved=-
```

Expected: one `TableApplied ... success=1` line in TIMPANI-O (no second one), `Late binding done:
unresolved=-` within a few seconds of the last application start (measured 0.2 to 0.4 s), no
`Late binding apply error` line.

**Stop.** `SIGINT` to `evttask` first (it prints its summary line). About a second later (TIMPANI-N
then has logged the last counts) `SIGINT` to TIMPANI-N; wait
until `/sys/kernel/sched_ext/state` is `disabled`. Then `SIGINT` to the FCW applications and
`SIGTERM` to TIMPANI-O. Afterwards no `/dev/shm/timpani_*` file is left.

## 4. `evttask` (no SOME/IP)

Build `build/n-on`, two-CPU node file, both workloads (the target runs also started
`mock_radar_producer` for `tt_task`). Every case starts `./evttask --name cbs_task --drain-ms 5000` plus:

| Case | Extra options | What it does |
|:--|:--|:--|
| Normal | `--period-us 25000 --work-us 500` | one Event every 25 ms, 0.5 ms work |
| Deadline miss | normal, plus `--slow-every 10 --slow-work-us 8000` | every 10th Job takes 8 ms CPU (> D 5 ms) |
| MIT violation | `--period-us 40000 --work-us 500 --burst 3 --burst-gap-us 1000` | 3 Events 1 ms apart (< MIT 18 ms) |
| Queue full | `--period-us 40000 --work-us 10000 --burst 12 --burst-gap-us 0` | 12 Events at once; the queue holds 8 |

`evttask` ends on `SIGINT` with one summary line. **Normal** (posts before the table is applied
count as `rejected_inactive`):

```text
EVTTASK name=cbs_task posted=1766 accepted=1714 rejected_inactive=52 rejected_full=0 rejected_inval=0 received=1714 done=1714 done_inactive=0 late=0 order_errors=0 pending=0 unfinished=0 unexpected=0 poster_skipped=0 result=PASS
```

Expected: `result=PASS` (each accepted Event became one Job, in order; exit code 0), `late=0`, no
`L2 fault:` line in TIMPANI-N, no `[Orchestrator] Fault from` line in TIMPANI-O.

**Deadline miss.** TIMPANI-N counts each late Job and reports once, when the count exceeds `max_dmiss`:

```text
[EvtFaultPoller] L2 dmiss: task=cbs_task dmiss=2/2 within limit
[EvtFaultPoller] L2 dmiss: task=cbs_task dmiss=3/2 limit exceeded, reported
[main] L2 fault: DMISS task=cbs_task count=3. Forwarding fault to Timpani-O.
[EvtFaultPoller] L2 dmiss: task=cbs_task dmiss=<n>/2 already reported
```

TIMPANI-O: `[Orchestrator] DMISS limit reached: workload=verify_wl_cbs task=cbs_task dmiss_count=3 current_limit=2`
and `Notifying Pullpiri - Workload: verify_wl_cbs, Node: node1, Task: cbs_task, Fault Type: DMISS, Count: 3`.
Expected: exactly one DMISS report, `late=` above 0 (measured: 173 late of 1714 Jobs), `result=PASS`.
The 8 ms Jobs also exceed the budget, so a few BUDGET_EXCEED reports appear (measured: 4, 12 and 24 on the three devices).

**MIT violation.** A post closer than the MIT is counted and still accepted. TIMPANI-N collects the
violations in a window of at least one period and reports each closed window (it checks every
100 ms). There is no report-once rule for this fault.

```text
[main] L2 fault: MIT_VIOLATION task=cbs_task count=<n>. Forwarding fault to Timpani-O.
[Orchestrator] Fault from node1 task=cbs_task type=4 count=<n> dmiss_count=0 current_limit=0 node_time_ns=<ns>
Notifying Pullpiri - Workload: verify_wl_cbs, Node: node1, Task: cbs_task, Fault Type: MIT_VIOLATION, Count: <n>
```

Expected: the counts add up to two of every three accepted Events (measured: 431 reports with counts
2 to 6, sum 2148 for 3222 accepted Events), `rejected_full=0`, `late=0`, `result=PASS`.

**Queue full.** A post to a full queue returns `TIMPANI_EVT_E_FULL` and creates no Job. TIMPANI-N
logs the overflow and sends no fault report for it:

```text
[EvtFaultPoller] L2 queue overflow: task=cbs_task overflow +<d>, total <n>
```

Expected: `rejected_full=` above 0 and equal to the `total` of the last overflow line, `result=PASS`.
The 10 ms Jobs and the 0 ms gap also give one DMISS report, MIT_VIOLATION reports and BUDGET_EXCEED
reports.

**Event-driven task alone.** Send only `verify_wl_cbs`, start no producer. TIMPANI-N:
`[main] Received table: table_v1 hyperperiod=0us partitions=1`. Expected as in the normal case.

## 5. SOME/IP FCW sample on the Event API

`fcw_consumer` posts one Event per received frame; its worker `cbs_task` runs one Job per Event.
`examples/someip/README.md` describes the sample and the fault options `--burst-ms`,
`--wakeup-delay-ms` and `--tt-overrun-ms`.

**Normal.** `build/n-on`, two-CPU node file, both workloads, no options. Frame lines have no flags:

```text
[fcw] frame    30 | 14.50 m | ALERT | wait  0.01 ms | cpu  0.18 ms | resp   0.18 ms
```

Expected: no `L2 fault:` and no `Fault threshold exceeded!` line in TIMPANI-N, no
`[Orchestrator] Fault from` line in TIMPANI-O. Measured: every received frame processed (1032 of 1032) on three devices.

**Budget overrun.** `build/n-off`, one-CPU node file (both tasks on one CPU; see section 7 for a
CBS task alone on its CPU), `./radar_based_fcw/fcw_consumer --overrun-ms 25` (25 ms CPU per Job):

```text
[fcw] Overrun: every event burns 25 ms CPU (budget 2 ms)
[fcw] frame    31 | 14.00 m | ALERT | wait  5.11 ms | cpu 25.00 ms | resp  30.30 ms | INJECTED | OVER_BUDGET | DEADLINE_MISS
```

TIMPANI-N (one `Fault threshold exceeded!` line per budget fault, the DMISS report once), then TIMPANI-O:

```text
[main] Fault threshold exceeded! Forwarding fault to Timpani-O. workload_hash=0x<hash> task_hash=0x<hash> dmiss_count=0
[EvtFaultPoller] L2 dmiss: task=cbs_task dmiss=6/2 limit exceeded, reported
[main] L2 fault: DMISS task=cbs_task count=6. Forwarding fault to Timpani-O.
[EvtFaultPoller] L2 dmiss: task=cbs_task dmiss=11/2 already reported
[EvtFaultPoller] L2 queue overflow: task=cbs_task overflow +1, total 88

[Orchestrator] Fault from node1 task=cbs_task type=2 count=1 dmiss_count=0 current_limit=0 node_time_ns=<ns>
Notifying Pullpiri - Workload: verify_wl_cbs, Node: node1, Task: cbs_task, Fault Type: BUDGET_EXCEED, Count: 1
[Orchestrator] DMISS limit reached: workload=verify_wl_cbs task=cbs_task dmiss_count=6 current_limit=2
Notifying Pullpiri - Workload: verify_wl_cbs, Node: node1, Task: cbs_task, Fault Type: DMISS, Count: 6
```

Expected: many BUDGET_EXCEED reports (1489 in about 70 s on x86), exactly one DMISS report, every
TIMPANI-O fault line names the task. Frames refused by the full queue are not processed; their
number equals the `total` of the last overflow line.

**Rejected workload.** TIMPANI-O checks the event-driven task before it builds a table and logs one
line per reject; the sender gets status -1 (`[mock_pullpiri] ✗ Failed for 'verify_wl_cbs' (status=-1)`).
Send these changed copies of `verify_wl_cbs` with step 4 (TIMPANI-N is not needed):

| Input (rest as in section 2) | TIMPANI-O line |
|:--|:--|
| `deadline: 20000` (> period 18000) | `Workload rejected: reason=PARAM_INVALID workload=verify_wl_cbs node=node1 task=cbs_task detail=deadline must not exceed period (MIT)` |
| `runtime: 17000`, `deadline: 18000` (U = 0.94) | `Workload rejected: reason=UTIL_EXCEEDED workload=verify_wl_cbs node=node1 task=cbs_task detail=node 'node1': No CPU can accommodate CBS task 'cbs_task' (U_s=0.944444)` |
| `cbs_task` under another `workload_id` while `verify_wl_cbs` is stored | `Workload rejected: reason=PARAM_INVALID workload=<new id> node=node1 task=cbs_task detail=task name already used by workload 'verify_wl_cbs' on this node` |

Other PARAM_INVALID details of an event-driven task (`schedinfo_service.cpp`): `task name must be 1..15 bytes`, `period (MIT) must be > 0`,
`runtime must be > 0`, `deadline and max_dmiss must be >= 0`, `runtime must not exceed deadline`, `task name used twice`.
A rejected update keeps the stored workload.

**Late start.** Normal case with the start order of section 3 "Late start". Measured: every frame
processed (1044 of 1044 on x86), no DMISS, no BUDGET_EXCEED.

## 6. Faults at a glance

| Fault | Detected by | Reported | Log line |
|:--|:--|:--|:--|
| Deadline miss (event-driven) | TIMPANI-N (deadline monitor, fault poller) | to TIMPANI-O and Pullpiri once per workload, when the count of a task exceeds its `max_dmiss` | N: `[main] L2 fault: DMISS task=<t> count=<n>. ...`; O: `DMISS limit reached: ...` |
| MIT violation | `libtimpani_evt` at post (counter), TIMPANI-N fault poller | each closed window, to TIMPANI-O and Pullpiri | N: `[main] L2 fault: MIT_VIOLATION task=<t> count=<n>. ...` |
| Budget overrun | BPF scheduler of TIMPANI-N | each fault, to TIMPANI-O and Pullpiri | N: `[main] Fault threshold exceeded! ... dmiss_count=0`; O: `Fault Type: BUDGET_EXCEED` |
| Queue full | `libtimpani_evt` at post (`TIMPANI_EVT_E_FULL`) | TIMPANI-N log only | N: `[EvtFaultPoller] L2 queue overflow: task=<t> overflow +<d>, total <n>` |
| Source not active | `libtimpani_evt` at post (`TIMPANI_EVT_E_INACTIVE`) | application only | `evttask`: `rejected_inactive=<n>` |
| Invalid or too large workload | TIMPANI-O at admission | TIMPANI-O log; status -1 to the sender | O: `Workload rejected: reason=<CODE> ...` |

## 7. Known limits (P1)

- The MIT is the period of the task; there is no separate MIT field. The FCW sample has 2 ms margin
  (MIT 18 ms, frames 20 ms): a frame that arrives more than 2 ms early gives a MIT violation. One
  such report was seen in a late-start run without an injected fault.
- With the default build (`TIMPANI_SCX_ENQ_LAST` OFF) a CBS task alone on its CPU is neither
  throttled nor reported while it overruns. With ON it can still use more than its budget share
  (issue #84), and BUDGET_EXCEED is reported per throttle, not per over-budget Job.
- DMISS is reported once per workload, for time-triggered and event-driven tasks together. Applying
  a table resets the time-triggered counters and the per-workload record; an event-driven task that
  the new table keeps registered does not report again. Later misses are logged on the node only (`already reported`, or
  `L2 DMISS not reported: task=<t> count=<n>: workload <id> already reported a deadline miss`).
- Queue overflow is not sent to TIMPANI-O.
- A CBS task that is not allowed to run on its assigned CPU runs without its budget; the per-CPU
  queues of event-driven tasks are FIFO, not priority ordered.
- After a TIMPANI-N restart an application must call `timpani_evt_init()` again; until then it posts
  into the old object, which nobody monitors.
- Deactivation of an Event source by a recovery STOP is implemented; this guide has no case for it
  because the tree has no sender for that request.
- There is no Job log in P1; `evttask` checks Events and Jobs itself.
