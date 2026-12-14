<!--
SPDX-FileCopyrightText: Copyright 2026 LG Electronics Inc.
SPDX-License-Identifier: MIT
-->

# DDR-009 Data-Driven Sample Apps Guide

| Item | Details |
|:--|:--|
| Audience | `sample-apps` users and target-test engineers validating the 009 Data-Driven Workload |
| Design baseline | Single DDR-009 design commit `073df6b` |
| Implementation baseline | The 009 sample-apps implementation plan and the follow-up baseline from 008 PR #87 (`581bb2e`) |
| Scope | `datatask` PoC execution, 011/009 SHM checks, four TT/CBS chain combinations, and failure-cause isolation |

> **Current status:** This guide defines how to run the planned `datatask` and 009 client API before they are implemented. If `datatask` is not present in the current `sample-apps` tree, use the commands below only after the implementation PR and the final 008 baseline are available.

> 009 does not extend 011 `/timpani_ttsched`. The 008 `/timpani_evt`, 011 `/timpani_ttsched`, and 009 `/timpani_data` POSIX SHM objects are independent. `datatask` must not substitute or merge these objects.

## 1. What Is Being Validated?

`datatask` uses the following four-Task graph to verify that readiness for Data-Driven execution is separate from the existing TT/CBS execution permission:

```text
Camera(Source) + Lidar(Source) → SensorFusion(ALL) → CollisionDecision(Sink)
```

The supported validation combinations are:

| Combination | Meaning |
|:--|:--|
| `TT→TT` | Verify that TT predecessor completion opens the next permitted slot of the TT successor |
| `TT→CBS` | Verify that a CBS successor runs under its existing budget/Gap rules after the TT predecessor completes |
| `CBS→TT` | Verify that TT waits for its next permitted slot after CBS predecessor completion |
| `CBS→CBS` | Verify that a CBS chain uses the existing CBS queue/budget path after `ALL` becomes ready |

`Data-Ready` only creates an execution candidate. Actual CPU execution is still decided by the Task's original TT-slot or CBS-budget/Gap rules.

## 2. Components and SHM Roles

| Component | SHM or API | Responsibility |
|:--|:--|:--|
| 011 TT client | `/timpani_ttsched` | TT counter, release, and deadline |
| 008 Event client | `/timpani_evt` | Event/Job queue and the absolute Event deadline |
| 009 Data client | `/timpani_data` | Pipeline ready state, job token, and dispatch counter |

The finalized LLD specifies these 009 client APIs:

```c
int ttsched_release_source(const char* task_name, uint32_t job_token);
int ttsched_current_job_token(uint32_t* job_token);
int ttsched_signal_ready(uint32_t job_token);
int ttsched_wait_data(uint32_t* job_token);
```

The 011 ABI of `ttsched_init()` and `ttsched_wait_next_period()` remains unchanged. A 009 Task proceeds only when the stable 011 generation and the 009 `schedule_generation` are equal.

## 3. Preconditions

### 3.1 Implementation and Approval Baseline

Do not classify a target result as 009 success until all of the following are true:

- 008 PR #87 or an equivalent final 008 baseline has been incorporated into `develop_1.0`.
- The 009 `OI-DD-02` decision separately approves the `/timpani_data` name, ABI version, API namespace, and ACL model.
- The 009 sample build includes `datatask`.
- Timpani-O/N supports Pipeline tables and `PipelineTaskConfig` in the deployed implementation.
- Timpani-N owns `/timpani_data` creation, publication, and retirement.
- The 011 `/timpani_ttsched` layout remains at the 1296-byte `version=2` baseline.

### 3.2 Target Environment

Minimum requirements:

- A Linux kernel with `sched_ext` and target-compatible BTF/API support
- A PREEMPT_RT validation kernel
- Isolated CPUs and cgroup v2
- The root/CAP_BPF permissions required by Timpani-N
- The CBS queue/replenisher configuration from 008 PR #87
- Access to both 011 and 009 SHM from the same IPC namespace
- The target `CLOCK_TAI` offset and clock setup recorded with the run

For a container, use `--ipc=host` or an approved shared IPC namespace so Timpani-N and `datatask` can see the POSIX SHM objects. Do not pre-create `/timpani_data` inside the image. Timpani-N is the object creator.

## 4. Build

### 4.1 Native Build

```bash
cd sample-apps
cmake -S . -B build -DBUILD_TESTS=ON
cmake --build build -j
ctest --test-dir build --output-on-failure
```

After implementation, these outputs must exist:

```text
build/libttsched.so
build/datatask
build/tests/...
```

The existing targets must continue to build:

```text
sample_apps
cbstask
libttsched
```

In a checkout containing the 008 baseline, these targets must also remain available:

```text
timpani_evt
evttask
```

### 4.2 Container Build

```bash
cd sample-apps
VERSION=$(cat ../VERSION)
GIT_HASH=$(git rev-parse --short HEAD)

podman build \
  --build-arg VERSION="$VERSION" \
  --build-arg GIT_COMMIT_HASH="$GIT_HASH" \
  -t sample-apps:$VERSION .
```

The runtime image must contain `datatask` and a `libttsched.so` that includes the 009 APIs. Run `datatask` as a separate command or service rather than changing the existing `sample_apps` entrypoint.

## 5. Permissions and SHM Checks

### 5.1 Verify the Objects

After Timpani-N publishes the schedule, verify:

```bash
ls -l /dev/shm/timpani_ttsched
ls -l /dev/shm/timpani_data
```

When an 008 Event workload is tested at the same time, also verify:

```bash
ls -l /dev/shm/timpani_evt
```

Confirm that the objects are distinct files. A result must not be classified as 009 success if `/timpani_data` is implemented as an extension region of `/timpani_ttsched`.

### 5.2 Permission Model

| Role | 009 Permission |
|:--|:--|
| Source | Read/write `/timpani_data`, token claim, and release |
| Intermediate Producer | Read/write `/timpani_data`, followed by downstream `signal_ready` after `wait` |
| Terminal Sink | Read-only by default; writer APIs return `EACCES` |
| Timpani-N | Owner of object creation, publication, and retirement |

Recommended group names:

```text
timpani-data-pub  # Source/intermediate Producer
timpani-data-sub  # terminal read-only Consumer
```

Read/write permission on `/timpani_data` must not automatically grant write permission on `/timpani_evt` or `/timpani_ttsched`.

## 6. Running `datatask`

The following is the implemented sample-app interface.

```text
--name <task-name>
--role source|successor|sink
--expect-class tt|cbs
--period-us <n>
--work-us <n>
--expect-deadline-us <n>
--source-id <numeric>
--duration-s <n> | --count <n>
--payload-slots <n>
--payload-name <posix-shm-name>
--payload-producer <numeric-id>          # repeat; same order in every process
--expect-payload-source <numeric-id>      # repeat for every direct predecessor
--startup-timeout-s <n>
--stats-interval-ms <n>
--fault-mode <none|duplicate|stale|future|late-ready>
```

`--expect-class` and `--expect-deadline-us` do not configure the scheduler class or DAG. They are read-only assertions against metadata published by Timpani-O/N. `datatask` must not create or inject class, predecessor, or SHM metadata.

Payloads are not added to the 009 ABI. The Source and intermediate Producers write `(producer_id, token)` records to the application-owned POSIX SHM selected by `--payload-name`; the terminal Sink only reads them. The default object is `/timpani_data_payload`. Every process must use the same object name, token history depth, and identically ordered producer catalog. `--expect-payload-source` lists every direct predecessor of a Consumer, and validation succeeds only when every expected record is present. `--startup-timeout-s` bounds the wait for schedule publication and payload readiness; `--duration-s` starts after that startup phase. Payload retries do not reinitialize a successful schedule attachment. TT Sources and Consumers use bounded waits for `--duration-s`, while the existing untimed `ttsched_wait_next_period()` contract remains unchanged. The 009 pair is revalidated at least every 100 ms.

## 7. Basic Four-Task Run

Each Task must run with the same thread name as its `name` in the schedule published by Timpani-O/N. The following are CLI examples:

```bash
sudo ./datatask \
  --name camera \
  --role source \
  --expect-class tt \
  --period-us 100000 \
  --work-us 2000 \
  --source-id 1 \
  --payload-producer 1 --payload-producer 2 --payload-producer 10 \
  --duration-s 60

sudo ./datatask \
  --name lidar \
  --role source \
  --expect-class tt \
  --period-us 100000 \
  --work-us 3000 \
  --source-id 2 \
  --payload-producer 1 --payload-producer 2 --payload-producer 10 \
  --duration-s 60

sudo ./datatask \
  --name fusion \
  --role successor \
  --expect-class cbs \
  --work-us 5000 \
  --source-id 10 \
  --payload-producer 1 --payload-producer 2 --payload-producer 10 \
  --expect-payload-source 1 --expect-payload-source 2 \
  --duration-s 60

sudo ./datatask \
  --name decision \
  --role sink \
  --expect-class tt \
  --expect-deadline-us 20000 \
  --payload-producer 1 --payload-producer 2 --payload-producer 10 \
  --expect-payload-source 10 \
  --duration-s 60
```

Confirm the actual Task class and placement from the Timpani-O schedule table. If `--expect-class` does not match the schedule, `datatask` must exit without starting and report a configuration mismatch.

## 8. Four TT/CBS Combinations

Run each combination with a separate workload or schedule generation:

```text
A. TT → TT
B. TT → CBS
C. CBS → TT
D. CBS → CBS
```

Expected checks:

- A TT successor performs zero execution before its TT slot, even after `ALL` is ready.
- A CBS successor runs only after passing the existing CBS budget/Gap checks.
- Verify that the 011 `releases[idx].counter == token + 1` relationship matches the corresponding 009 dispatch token.
- Reject simultaneous 008 Event and 009 Data-Ready attachment on the same Task.

## 9. L1/L2 Source Ordering

### L1 Source

1. Timpani-N TimerMaster stamps 009 `FREE → PUBLISHED(k)` in the 011 slot.
2. It publishes the existing 011 release/deadline and performs the 011 TT wake.
3. The application receives activation through `ttsched_wait_next_period()`.
4. The application claims the 009 token and records its payload.
5. It calls `ttsched_signal_ready(token)`.

### L2 Source

1. Immediately before the adapter/transport wake, call `ttsched_release_source(name,k)`.
2. Perform the existing L2 transport/enqueue wake.
3. The application claims the token with `ttsched_current_job_token()`.
4. It records the payload and calls `ttsched_signal_ready(token)`.
5. Actual CPU dispatch is still controlled by the existing CBS queue/budget/Gap/replenisher path.

Do not call the 009 release API after the wake. The protocol requires the Data-Ready token to be stamped before the existing transport wake.

## 10. Intermediate Producer and Terminal Sink

### Intermediate Producer

An intermediate Producer must be read/write because it waits for input and then signals completion to downstream Tasks:

```text
wait(token) → read payload → process → publish payload → signal_ready(token)
```

### Terminal Sink

A terminal Sink has no outgoing edge and can run read-only:

- Normal `wait` and payload validation succeed.
- An O_RDONLY `signal_ready` is rejected with `EACCES`.
- A separate O_RDWR Sink fixture returns no-op `0` after valid identity/token checks.

## 11. Normal Result Checks

Print at least these `key=value` summary fields on exit:

```text
role class posted accepted claimed signaled waited completed
order_errors stale duplicate future overflow
pair_valid pair_mismatch late_attach
payload_errors unexpected unfinished
min_us p50_us p95_us p99_us max_us
errno
```

Normal criteria:

- Token-order error count is `0`.
- Duplicate, stale, and future execution counts are `0`.
- A pair mismatch produces zero 009 execution.
- `claimed = signaled = waited` where the scenario requires that relationship.
- The Timpani-O/N schedule generation matches 009 `schedule_generation`.
- The 011 release counter and the 009 consumed token represent the matching occurrence.

## 12. Fault-Mode Run Example

```bash
sudo ./datatask \
  --name fusion \
  --role successor \
  --expect-class cbs \
  --fault-mode duplicate \
  --count 1000
```

Disable fault modes for the default target success run. Fault ownership is explicit:

| Fault | Injector/Owner | Sample-App Judgment |
|:--|:--|:--|
| duplicate/stale/future/backlog | `datatask` or host library fixture | API errno and zero mutation |
| pair mismatch, old instance, retire/recreate | Timpani-N integration fixture or host SHM publisher | `ESTALE` and zero execution |
| missing 009 object | deployment/Timpani-N fixture | init/reattach error |
| release-before-transport-wake | Timpani-N/L2 adapter fixture | sample app records evidence only |
| class/DAG mismatch | Timpani-O/N fixture | `datatask` expectation failure |
| terminal Sink writer denial | ACL/sample library fixture | `EACCES` or O_RDWR no-op `0` |

The sample app must not implement a substitute Timpani-N owner, scheduler, or DAG injector.

## 13. 008 Event Coexistence Test

009 and 008 may run concurrently on different Tasks:

```bash
# 008 Event Task: PR #87 baseline
sudo ./evttask --name cbs_evt --count 1000 ...

# 009 Data Task: different task_id and role
sudo ./datatask --name fusion --role successor --expect-class cbs ...
```

Expected results:

- `/timpani_evt` and `/timpani_data` counter/state do not mutate each other.
- The Event Job identity `(gen,seq)` is not interpreted as the 009 `job_token`.
- A PR #87 Event `DeadlineMonitor` fault is not used as a 009 deadline result.

The following is a negative test:

```text
same Task calls timpani_evt_wait() + ttsched_wait_data()
```

Phase 0 must reject this at attach/open or N registration.

## 14. Container and Shared-IPC Example

A conceptual `podman-compose` layout is:

```yaml
services:
  timpani-n:
    ipc: host
    privileged: true

  datatask-camera:
    image: sample-apps:latest
    ipc: host
    privileged: true
    command:
      - /app/datatask
      - --name=camera
      - --role=source
      - --expect-class=tt

  datatask-lidar:
    image: sample-apps:latest
    ipc: host
    privileged: true
    command:
      - /app/datatask
      - --name=lidar
      - --role=source
      - --expect-class=tt
```

Use target-specific service names, image tags, and Timpani-N commands. `depends_on` is a convenience only; it does not replace SHM pair validation.

## 15. Failure Triage Order

When a run fails, isolate the cause in this order:

1. **Prerequisites:** Are Timpani-N, the Pipeline table, the target kernel, and isolated CPUs ready?
2. **SHM:** Do `/timpani_ttsched` and `/timpani_data` exist with the correct permissions?
3. **Generation:** Do the 011 generation and 009 `schedule_generation` match?
4. **Task binding:** Do the thread name, Task key, and TT/CBS class match the schedule?
5. **009 protocol:** Do duplicate/stale/overflow/late-attach errors match expectations?
6. **011 release:** Does the matching 011 release counter/deadline exist for the L1 token?
7. **Scheduler:** Was execution delayed by CBS budget/Gap/replenisher or the TT slot?
8. **008 baseline:** Is the behavior related to known #53/#84/#82/#86 scheduler risks?

Even when `datatask`'s Data-Ready protocol is correct, do not independently declare TT/CBS isolation success while the 008 scheduler baseline remains unresolved.

## 16. Completion Checklist

Sample-apps 009 validation is complete when all of the following are true:

- [ ] `datatask` and the 009 APIs build in the `ttsched` target.
- [ ] There are zero regressions in the 011 1296-byte ABI/public API.
- [ ] There are zero regressions in 008 `evttask` and Event library behavior.
- [ ] All three SHM objects coexist.
- [ ] The 011/009 generation-pair test passes.
- [ ] Source/intermediate Producer read-write and terminal Sink read-only behavior pass, including the O_RDWR Sink no-op case.
- [ ] The 011 release counter/deadline correlates with the 009 token.
- [ ] `TT→TT`, `TT→CBS`, `CBS→TT`, and `CBS→CBS` target tests pass.
- [ ] Duplicate/stale/future/overflow/late-attach/missing/restart tests pass.
- [ ] CMake/CTest, native, and container/shared-IPC execution pass.
- [ ] Same-Task 008/009 mixed attachment is rejected.
- [ ] The 008 Event DeadlineMonitor is not mistaken for a 009 result.
- [ ] 008 scheduler risks and 009 Data-Ready results are reported separately.
