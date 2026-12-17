# Running the FCW example (L1 TT + L2 CBS) with TIMPANI

Step-by-step flow for running `mock_radar_producer` (L1 TT) and `fcw_consumer` (L2 CBS) under
timpani-o / timpani-n, plus the commands to inject every anomaly.

The run guide `doc/docs/run-guide-008-event-driven.md` has the same flow for `evttask` and this
sample, with the log lines of target runs to compare against.

`fcw_consumer` uses the Event API of `libtimpani_evt` (`sample-apps/src/timpani_evt.h`), the same
contract as `sample-apps/src/evttask.c`: the SOME/IP receive handler posts one Event per alert
(`timpani_evt_post`), and the worker `cbs_task` runs one Job per Event (`timpani_evt_wait`, work,
`timpani_evt_done`). `libtimpani_rt` is only the TT wrapper of the producer.

Rules for a real-time job (the TT job of `tt_task`, the Job of `cbs_task`):
- No blocking call (no lock, no sleep, no wait other than the TIMPANI wait call).
- No output (no `printf`, no `std::cout`, no log write).
- No network call (the SOME/IP send of the producer runs in the helper thread `radar_tx`).
- Hand results over through the fixed-size ring `include/spsc_ring.h`; a normal-policy helper
  thread (`radar_tx`, `fcw_log`) sends and prints them.

Replace `<path-to-timpani>` with the location of your TIMPANI checkout:

```bash
export TIMPANI_ROOT=<path-to-timpani>
```

Terminals used below: **T1** consumer, **T2** producer, **T3** timpani-o, **T4** timpani-n,
**T5** pullpiri mock.

---

## 1. Prerequisites & Build

### 1.1 Build `examples/someip`, `timpani-o`, and `timpani-n`

```bash
# Build the SOME/IP FCW example
cd $TIMPANI_ROOT/examples/someip
mkdir -p build && cd build
cmake ..
make -j$(nproc)

# Build timpani-o
cd $TIMPANI_ROOT/timpani-o
mkdir -p build && cd build
cmake ..
make -j$(nproc)

# Build timpani-n
cd $TIMPANI_ROOT/timpani-n
mkdir -p build && cd build
cmake ..
make -j$(nproc)
```

### 1.2 Set up the Python virtual environment (for `mock_pullpiri.py`)

Create and enable the virtual environment in `$TIMPANI_ROOT/scripts/.venv` and install the
dependencies from `scripts/requirements.txt`:

```bash
cd $TIMPANI_ROOT/scripts
python3 -m venv .venv
source .venv/bin/activate
pip install -r requirements.txt
```

### 1.3 Isolated CPU cgroup (`/sys/fs/cgroup/rt-isolated`)

TIMPANI's `sched_ext` BPF scheduler (`scx_timpani`) only schedules tasks that are placed inside
the isolated-CPU cgroup (`/sys/fs/cgroup/rt-isolated`). Tasks that are **not** in this isolated
cpuset run on non-isolated CPUs under the normal priority class and are handled by the standard
Linux kernel scheduler instead of `scx_timpani` (meaning TIMPANI cannot enforce TT slots or CBS
budgets on them).

You can run the FCW applications either by **migrating your host shells** into
`/sys/fs/cgroup/rt-isolated` (Option A in Section 4) or by **running them inside Podman
containers** attached to `/rt-isolated` (Option B in Section 4, recommended).

---

## 2. Workload definition

`$TIMPANI_ROOT/scripts/mock_pullpiri.yaml` is what the pullpiri mock sends:

```yaml
# SPDX-FileCopyrightText: Copyright 2026 LG Electronics Inc.
# SPDX-License-Identifier: MIT

workloads:
  - workload_id: fcw_producer_tt
    temporal_class: TEMPORAL_PERIODIC
    tasks:
      - name: tt_task
        priority: 20
        policy: FIFO
        cpu_affinity: 0x1
        period: 20000
        runtime: 2000
        deadline: 20000
        release_time: 0
        max_dmiss: 2

  - workload_id: verify_wl_cbs
    temporal_class: TEMPORAL_SPORADIC
    tasks:
      - name: cbs_task
        priority: 18
        policy: FIFO
        cpu_affinity: 0x1
        period: 18000
        runtime: 2000
        deadline: 5000
        release_time: 0
        max_dmiss: 2
```

- `name` must equal the thread name of the task: `tt_task` is the producer's publishing thread,
  `cbs_task` is the consumer's worker thread (maximum 15 characters).
- `max_dmiss` is the number of deadline misses tolerated before the fault is forwarded to timpani-o.
- The CPU is chosen by timpani-o from `available_cpus` (next section); `policy` and `cpu_affinity`
  are not used for placement.

---

## 3. Node configuration (timpani-o)

`$TIMPANI_ROOT/timpani-o/examples/node_configurations.yaml` lists the CPUs timpani-o may use on
each node:

```yaml
# TTRT Global Scheduler - Node Configuration File
# Hardware description of each node

nodes:
  <node-id>:                      # must match the node id of timpani-n (hostname, or the -n option)
    available_cpus: [2]
    max_memory_mb: 4096
    architecture: "aarch64"
    location: "front_sensor_unit"
    description: "Autonomous driving perception and sensor fusion node"
```

`available_cpus` must list the **isolated** CPUs, for example `[2, 3]`.
`[2]` is used here on purpose so that both tasks are scheduled on the same CPU for testing.

---

## 4. Execution order

Start the applications first: the task threads must already exist when timpani-n applies the table.

Before running `T1` and `T2`, choose one of the two ways below to place the applications in the
isolated cpuset (`/sys/fs/cgroup/rt-isolated`):

- **Option A (Host shell migration):** Move each application's terminal into
  `/sys/fs/cgroup/rt-isolated/cgroup.procs` so the launched process and its threads inherit the
  isolated cpuset and can be scheduled by `scx_timpani`. Without this step, the tasks run on
  non-isolated CPUs in the normal priority class and are scheduled by the standard Linux kernel
  scheduler instead of `scx_timpani`.
- **Option B (Podman containers — recommended):** TIMPANI is designed for containerized
  workloads. Running `fcw_consumer` and `mock_radar_producer` in Podman with
  `--cgroup-parent=/rt-isolated` places them directly into the isolated cgroup.

### Option A: Run directly on the host (shell migration)

**T1 - consumer**
```bash
echo $$ | sudo tee /sys/fs/cgroup/rt-isolated/cgroup.procs
cd $TIMPANI_ROOT/examples/someip/build
LD_LIBRARY_PATH=. ./radar_based_fcw/fcw_consumer
```

**T2 - producer**
```bash
echo $$ | sudo tee /sys/fs/cgroup/rt-isolated/cgroup.procs
cd $TIMPANI_ROOT/examples/someip/build
LD_LIBRARY_PATH=. ./radar_based_fcw/mock_radar_producer
```

### Option B: Run in Podman containers (recommended)

**Container prerequisites:**
- `podman` installed on the host.
- Cgroup v2 with `/sys/fs/cgroup/rt-isolated` configured as an `isolated` cpuset partition
  (matching `available_cpus` in `node_configurations.yaml`, e.g. `2` or `2-3`).
- `examples/someip` built on the host (`$TIMPANI_ROOT/examples/someip/build` contains the
  compiled binaries and `libtimpani_rt.so`).
- `--ipc=host` and `-v /dev/shm:/dev/shm` so the containers share `/timpani_ttsched` and
  `/timpani_evt` POSIX shared memory with `timpani-n` on the host.
- `--network=host` so `mock_radar_producer` and `fcw_consumer` can communicate over SOME/IP.

**T1 - consumer (container)**
```bash
sudo podman rm -f fcw_consumer
sudo podman run -d \
  --cgroup-manager=cgroupfs \
  --cgroup-parent=/rt-isolated \
  --cpuset-cpus=2 \
  --ipc=host \
  --network=host \
  -v /dev/shm:/dev/shm \
  -v $TIMPANI_ROOT/examples/someip/build:/app:ro \
  -w /app \
  -e LD_LIBRARY_PATH=/app \
  --name fcw_consumer ubuntu:22.04 \
  ./radar_based_fcw/fcw_consumer
```

**T2 - producer (container)**
```bash
sudo podman rm -f fcw_producer
sudo podman run -d \
  --cgroup-manager=cgroupfs \
  --cgroup-parent=/rt-isolated \
  --cpuset-cpus=2 \
  --ipc=host \
  --network=host \
  -v /dev/shm:/dev/shm \
  -v $TIMPANI_ROOT/examples/someip/build:/app:ro \
  -w /app \
  -e LD_LIBRARY_PATH=/app \
  --name fcw_producer ubuntu:22.04 \
  ./radar_based_fcw/mock_radar_producer
```

To follow live logs from the containers:
```bash
sudo podman logs -f fcw_consumer
sudo podman logs -f fcw_producer
```

Both applications now wait: the producer for the futex wake-up from timpani-n, the consumer for events.

**T3 - timpani-o**
```bash
cd $TIMPANI_ROOT/timpani-o/build
sudo ./timpani-o -c ../examples/node_configurations.yaml
```

**T4 - timpani-n**
```bash
cd $TIMPANI_ROOT/timpani-n/build
sudo ./timpani-n            # add -g to record the scheduling slices (<node-id>.gpdata)
```

**T5 - pullpiri mock (last)**

Ensure the virtual environment from Section 1.2 is installed and activated before running:
```bash
cd $TIMPANI_ROOT/scripts
source .venv/bin/activate
python mock_pullpiri.py --config mock_pullpiri.yaml
```

Expected timpani-n output after T5:
```
[main] Registered task in BPF: tt_task pid=<tid> type=TT ...
[main] Applied SCHED_EXT to tt_task pid=<tid>
[main] Applied SCHED_EXT to CBS cbs_task pid=<tid>
[main] Registered CBS task in BPF: cbs_task ... budget=2000us period=18000us
```
The producer then runs every 20 ms. Frames are published once the target is closer than 15 m, and the
consumer logs `[fcw] frame ...`. The frame lines are printed by the helper threads, so they appear
up to a few milliseconds after the job ends.

---

## 5. Simulating anomalies

Restart T1 and T2 for each case. A restarted application has new thread ids, so also **restart T4
(timpani-n)**: when it reconnects, timpani-o replays the stored table and the new threads are
registered. Run the commands from `$TIMPANI_ROOT/examples/someip/build` with
`export LD_LIBRARY_PATH=.`.

| Case | T1 (consumer) | T2 (producer) | Evidence |
|---|---|---|---|
| Normal | `./radar_based_fcw/fcw_consumer` | `./radar_based_fcw/mock_radar_producer` | no anomalies |
| MIT violation | normal | `./radar_based_fcw/mock_radar_producer --burst-ms 5` | timpani-n log: `[main] L2 fault: MIT_VIOLATION task=cbs_task` |
| Late post | `./radar_based_fcw/fcw_consumer --wakeup-delay-ms 5` | normal | timpani-n log: `L2 dmiss: task=cbs_task`, then `[main] L2 fault: DMISS` |
| Budget exceeded | `./radar_based_fcw/fcw_consumer --overrun-ms 10` | normal | `FAULT_BUDGET_EXCEED` in the timpani-n log |
| TT deadline miss | normal | `./radar_based_fcw/mock_radar_producer --tt-overrun-ms 25` | `Dmiss` lines for `tt_task`, fault to timpani-o |
| CBS deadline miss | `./radar_based_fcw/fcw_consumer --overrun-ms 10` | normal | timpani-n log: `L2 dmiss: task=cbs_task`, then `[main] L2 fault: DMISS` |

Notes:
- `--burst-ms` replaces the timpani-n wake-up with a local timer, so use it only for the MIT case.
- Budget exceeded and the CBS deadline miss occur together: an overrun that is throttled also takes
  longer than the 5 ms deadline.
- All faults are detected by timpani-n, not by the application: Event deadline misses and MIT
  violations by its Event monitor, budget overruns by the BPF scheduler. Read them in the timpani-n
  log and, once forwarded, in the timpani-o log (`Notifying Pullpiri`). The consumer flags
  (`OVER_BUDGET`, `DEADLINE_MISS`) are its own view only.
- The deadline-miss fault is forwarded to timpani-o only after `max_dmiss` (2) is exceeded; expect a
  few `Dmiss` counts for `tt_task` right after start-up.
- The MIT of `cbs_task` is its `period` in the workload: 18000 leaves 2 ms of margin under the
  20 ms producer (20000 would report a MIT violation for any early frame).
  `scripts/mock_pullpiri.yaml` must carry the same value.
- With `--overrun-ms` the Event queue (8 Events) fills up: further posts are rejected and those frames
  are never processed (timpani-n log: `L2 queue overflow: task=cbs_task`).
