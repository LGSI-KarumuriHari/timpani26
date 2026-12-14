<!--
SPDX-FileCopyrightText: Copyright 2026 LG Electronics Inc.
SPDX-License-Identifier: MIT
-->

# DDR-009 Data-Driven Sample Apps 실행 가이드

| 항목 | 내용 |
|:--|:--|
| 대상 | 009 Data-Driven Workload를 검증하는 `sample-apps` 사용자와 target 시험 담당자 |
| 설계 기준 | DDR-009 설계 단일 커밋 `073df6b` |
| 구현 기준 | 009 sample-apps 구현 계획과 008 PR #87 (`581bb2e`) 후속 baseline |
| 적용 범위 | `datatask` PoC 실행, 011/009 SHM 확인, TT/CBS 4개 체인 검증, 실패 원인 분리 |

> **현재 상태:** 이 가이드는 009 sample-apps 구현 계획에 따라 추가될 `datatask`와 009 client API의 실행 방법을 먼저 정의한다. 현재 작업 트리의 `sample-apps`에 `datatask`가 아직 없다면 구현 PR과 008 final baseline이 반영된 후 아래 명령을 사용한다.

> 009는 011 `/timpani_ttsched`를 확장하지 않는다. 008 `/timpani_evt`, 011 `/timpani_ttsched`, 009 `/timpani_data`는 서로 다른 POSIX SHM object다. `datatask`는 세 object를 서로 대체하거나 병합하지 않는다.

## 1. 무엇을 검증하는가?

`datatask`는 다음 네 Task 그래프를 이용해 Data-Driven 실행 준비와 기존 TT/CBS 실행 허가가 분리되어 동작하는지 확인한다.

```text
Camera(Source) + Lidar(Source) → SensorFusion(ALL) → CollisionDecision(Sink)
```

검증 조합은 다음과 같다.

| 조합 | 의미 |
|:--|:--|
| `TT→TT` | TT 선행 완료가 TT 후행의 다음 허용 슬롯을 여는지 확인 |
| `TT→CBS` | TT 선행 완료 후 CBS 후행이 기존 budget/Gap 조건 안에서 실행되는지 확인 |
| `CBS→TT` | CBS 선행 완료가 TT 후행의 다음 허용 슬롯까지 기다리는지 확인 |
| `CBS→CBS` | CBS 체인에서 `ALL` ready 뒤 기존 CBS queue/budget path로 실행되는지 확인 |

`Data-Ready`는 실행 후보를 만들 뿐이다. 실제 CPU 실행은 Task 본래의 TT slot 또는 CBS budget/Gap 규칙이 결정한다.

## 2. 구성요소와 SHM 역할

| 구성요소 | SHM 또는 API | 역할 |
|:--|:--|:--|
| 011 TT client | `/timpani_ttsched` | TT counter, release, deadline |
| 008 Event client | `/timpani_evt` | Event/Job queue와 Event absolute deadline |
| 009 Data client | `/timpani_data` | Pipeline ready state, job token, dispatch counter |

009 client는 finalized LLD 기준으로 다음 API를 사용한다.

```c
int ttsched_release_source(const char* task_name, uint32_t job_token);
int ttsched_current_job_token(uint32_t* job_token);
int ttsched_signal_ready(uint32_t job_token);
int ttsched_wait_data(uint32_t* job_token);
```

`ttsched_init()` 및 `ttsched_wait_next_period()`의 011 ABI는 유지한다. 009 Task는 011 stable generation과 009 `schedule_generation`이 같은 경우에만 진행한다.

## 3. 실행 전 조건

### 3.1 구현·승인 기준

다음을 확인하기 전에는 target 결과를 009 성공으로 판정하지 않는다.

- 008 PR #87 또는 동등한 최종 008 baseline이 `develop_1.0`에 반영되었다.
- 009 `OI-DD-02`의 `/timpani_data` 이름, ABI version, API namespace, ACL이 승인되었다.
- 009 sample build에 `datatask`가 등록되었다.
- Timpani-O/N이 Pipeline table과 `PipelineTaskConfig`를 지원하는 구현과 함께 배포되었다.
- Timpani-N이 `/timpani_data` owner로서 create/publish/retire를 담당한다.
- 011 `/timpani_ttsched` layout은 1296 B `version=2` baseline을 유지한다.

### 3.2 target 환경

최소 환경:

- Linux `sched_ext` 및 target BTF/API 호환 kernel
- PREEMPT_RT가 적용된 검증 kernel
- isolated CPU와 cgroup v2
- Timpani-N에 필요한 root/CAP_BPF 권한
- 008 PR #87의 CBS queue/replenisher 설정
- 동일 IPC namespace에서 011/009 SHM 접근
- `CLOCK_TAI` offset 및 target clock 설정 기록

container를 사용할 때는 `timpani-n`과 `datatask`가 POSIX SHM object를 공유하도록 `--ipc=host` 또는 승인된 shared IPC namespace를 사용한다. image 내부에 `/timpani_data`를 미리 만들지 않는다. object의 creator는 Timpani-N이다.

## 4. 빌드

### 4.1 native build

```bash
cd sample-apps
cmake -S . -B build -DBUILD_TESTS=ON
cmake --build build -j
ctest --test-dir build --output-on-failure
```

구현 후 다음 결과가 있어야 한다.

```text
build/libttsched.so
build/datatask
build/tests/...
```

기존 target도 계속 빌드되어야 한다.

```text
sample_apps
cbstask
libttsched
```

008 baseline이 반영된 checkout에서는 다음 target도 유지되어야 한다.

```text
timpani_evt
evttask
```

### 4.2 container build

```bash
cd sample-apps
VERSION=$(cat ../VERSION)
GIT_HASH=$(git rev-parse --short HEAD)

podman build \
  --build-arg VERSION="$VERSION" \
  --build-arg GIT_COMMIT_HASH="$GIT_HASH" \
  -t sample-apps:$VERSION .
```

runtime image에는 `datatask`와 009 API가 포함된 `libttsched.so`가 있어야 한다. `datatask`는 기존 `sample_apps` ENTRYPOINT와 별도 command/service로 실행한다.

## 5. 권한과 SHM 확인

### 5.1 object 확인

Timpani-N 게시 후 다음 object를 확인한다.

```bash
ls -l /dev/shm/timpani_ttsched
ls -l /dev/shm/timpani_data
```

008 Event workload를 동시에 검증할 때만 `/dev/shm/timpani_evt`도 확인한다.

```bash
ls -l /dev/shm/timpani_evt
```

각 object가 서로 다른 파일인지 확인한다. `/timpani_data`가 `/timpani_ttsched`의 확장 영역으로 구현되어 있으면 009 결과로 판정하지 않는다.

### 5.2 권한 모델

| 역할 | 009 권한 |
|:--|:--|
| Source | `/timpani_data` 읽기/쓰기, token claim 및 release |
| 중간 Producer | `/timpani_data` 읽기/쓰기, `wait` 후 downstream `signal_ready` |
| terminal Sink | 기본 읽기 전용; writer API는 `EACCES` |
| Timpani-N | object create/publish/retire owner |

권장 group 예시:

```text
timpani-data-pub  # Source/중간 Producer
timpani-data-sub  # terminal read-only Consumer
```

`/timpani_data`의 RW 권한이 `/timpani_evt` 또는 `/timpani_ttsched` write 권한을 자동으로 부여하지 않아야 한다.

## 6. `datatask` 실행 방식

아래 option은 구현된 009 sample interface다.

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
--payload-producer <numeric-id>          # 반복 가능, 전 process 동일 순서
--expect-payload-source <numeric-id>      # Consumer 직속 선행마다 반복
--startup-timeout-s <n>
--stats-interval-ms <n>
--fault-mode <none|duplicate|stale|future|late-ready>
```

`--expect-class`와 `--expect-deadline-us`는 scheduler class나 DAG를 설정하는 옵션이 아니다. O/N이 게시한 metadata와 CLI 기대값이 일치하는지 검사하는 assertion이다. `datatask`가 class, predecessor, SHM metadata를 직접 생성하거나 주입해서는 안 된다.

payload는 009 ABI에 추가하지 않는다. Source와 중간 Producer가 `--payload-name`의 application-owned POSIX SHM에 `(producer_id, token)` record를 기록하며 terminal Sink는 읽기만 한다. 기본 object 이름은 `/timpani_data_payload`다. 체인의 모든 process는 같은 payload 이름, token history depth, 순서가 같은 producer catalog를 사용해야 한다. `--expect-payload-source`는 해당 Consumer의 모든 직속 선행을 나열하며, 각 record가 모두 존재해야 검증이 성공한다. `--startup-timeout-s`는 schedule publication과 payload object 준비를 기다리는 유한 시간이며 `--duration-s`는 이 준비 완료 후부터 측정된다. schedule attachment는 payload retry 중 다시 초기화하지 않는다. TT Source와 Consumer 모두 `--duration-s` deadline으로 bounded wait하며, 009 pair는 100 ms마다 재검증한다. `ttsched_wait_next_period()`의 기존 untimed API는 그대로 유지되고, sample은 별도 bounded wrapper를 사용한다.

## 7. 기본 4-Task 실행 예시

각 Task는 O/N이 게시한 schedule의 `name`과 동일한 thread name으로 실행한다. 아래는 CLI 형태 예시다.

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

실제 Task class와 배치는 Timpani-O가 생성한 schedule table에서 확인한다. CLI의 `--expect-class`가 schedule과 다르면 `datatask`는 시작하지 않고 configuration mismatch로 종료해야 한다.

## 8. TT/CBS 4개 조합 실행

각 조합은 별도 workload 또는 별도 schedule generation으로 실행한다.

```text
A. TT → TT
B. TT → CBS
C. CBS → TT
D. CBS → CBS
```

권장 판정:

- TT 후행: `ALL`이 완료되어도 자신의 TT slot 전에는 실행 `0`
- CBS 후행: `ALL` 뒤 기존 CBS budget/Gap 조건을 통과할 때 실행
- 011 `releases[idx].counter == token + 1` 관계와 009 dispatch token이 matching occurrence인지 확인
- same Task에 008 Event와 009 Data-Ready가 함께 attach되면 거절

## 9. L1/L2 Source 실행 순서

### L1 Source

1. Timpani-N TimerMaster가 011 slot에서 009 `FREE → PUBLISHED(k)`를 stamp한다.
2. 기존 011 release/deadline을 게시하고 011 TT wake를 수행한다.
3. app은 `ttsched_wait_next_period()`로 activation을 받는다.
4. app은 009 token을 claim하고 payload를 기록한다.
5. `ttsched_signal_ready(token)`을 호출한다.

### L2 Source

1. adapter/transport wake 직전에 `ttsched_release_source(name,k)`를 호출한다.
2. 기존 L2 transport/enqueue wake를 수행한다.
3. app은 `ttsched_current_job_token()`으로 token을 claim한다.
4. payload를 기록한 뒤 `ttsched_signal_ready(token)`을 호출한다.
5. 실제 CPU dispatch는 기존 CBS queue/budget/Gap/replenisher 경로가 결정한다.

009 release API를 wake 이후에 호출하지 않는다. 이것은 transport wake 전에 Data-Ready token을 stamp하기 위한 규칙이다.

## 10. 중간 Producer와 terminal Sink

### 중간 Producer

중간 Producer는 `wait` 후 다시 downstream으로 완료를 전달하므로 O_RDWR capability가 필요하다.

```text
wait(token) → payload read → process → payload publish → signal_ready(token)
```

### terminal Sink

terminal Sink는 outgoing edge가 없으므로 읽기 전용으로 실행할 수 있다.

- 정상 `wait`와 payload validation 성공
- O_RDONLY `signal_ready`는 `EACCES`
- 별도 O_RDWR Sink fixture는 identity/token 검증 후 no-op `0`

## 11. 정상 결과 확인

종료 summary에서 최소 다음 값을 확인한다.

```text
role class posted accepted claimed signaled waited completed
order_errors stale duplicate future overflow
pair_valid pair_mismatch late_attach
payload_errors unexpected unfinished
min_us p50_us p95_us p99_us max_us
errno
```

정상 판정:

- token order error `0`
- duplicate/stale/future execution `0`
- pair mismatch에서 009 execution `0`
- `claimed = signaled = waited` 관계가 시나리오에 맞음
- O/N schedule generation과 009 `schedule_generation` 일치
- 011 release counter와 009 consumed token pairing 일치

## 12. fault mode 실행 예시

```bash
sudo ./datatask \
  --name fusion \
  --role successor \
  --expect-class cbs \
  --fault-mode duplicate \
  --count 1000
```

fault mode는 target 기본 success run에서 끈다. fault별 owner는 다음과 같다.

| Fault | 주입 주체 | sample app 판정 |
|:--|:--|:--|
| duplicate/stale/future/backlog | `datatask` 또는 host library fixture | API errno 및 mutation `0` |
| pair mismatch, old instance, retire/recreate | Timpani-N integration fixture 또는 host SHM publisher | `ESTALE` 및 execution `0` |
| 009 object missing | deployment/Timpani-N fixture | init/reattach error |
| release-before-transport-wake | Timpani-N/L2 adapter fixture | sample app은 evidence만 기록 |
| class/DAG mismatch | Timpani-O/N fixture | `datatask` expectation failure |
| terminal Sink writer denial | ACL/sample library fixture | `EACCES` 또는 O_RDWR no-op `0` |

sample app이 Timpani-N owner, scheduler, DAG injector 역할을 대신 구현하지 않는다.

## 13. 008 Event와의 coexistence 시험

009와 008은 다른 Task에서 동시에 실행할 수 있다.

```bash
# 008 Event Task: PR #87 baseline
sudo ./evttask --name cbs_evt --count 1000 ...

# 009 Data Task: 다른 task_id와 role
sudo ./datatask --name fusion --role successor --expect-class cbs ...
```

판정:

- `/timpani_evt`와 `/timpani_data` counter/state가 서로 변하지 않음
- Event Job `(gen,seq)`와 009 `job_token`을 같은 identity로 해석하지 않음
- PR #87 Event `DeadlineMonitor` fault를 009 deadline fault로 사용하지 않음

반대로 다음은 negative test다.

```text
same Task에서 timpani_evt_wait() + ttsched_wait_data()
```

Phase 0에서는 attach/open 단계 또는 N registration에서 거절해야 한다.

## 14. container/shared IPC 예시

개념적 `podman-compose` 설정 예시:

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

실제 service 이름, image tag, Timpani-N command는 target deployment에 맞춘다. `depends_on`은 편의용이며 SHM pair validation을 대신하지 않는다.

## 15. 문제 판정 순서

실패가 발생하면 아래 순서로 원인을 분리한다.

1. **구동 전제:** Timpani-N, Pipeline table, target kernel, isolated CPU가 준비됐는가?
2. **SHM:** `/timpani_ttsched`와 `/timpani_data`가 모두 존재하고 접근 권한이 맞는가?
3. **세대:** 011 generation과 009 `schedule_generation`이 같은가?
4. **Task binding:** thread name, Task key, TT/CBS class가 schedule과 같은가?
5. **009 protocol:** duplicate/stale/overflow/late attach errno가 기대와 같은가?
6. **011 release:** L1 token에 대응하는 011 release counter/deadline이 존재하는가?
7. **scheduler:** CBS budget/Gap/replenisher 또는 TT slot에서 실행이 지연됐는가?
8. **008 baseline:** #53/#84/#82/#86 risk와 연관된 기존 scheduler 현상인가?

`datatask`의 Data-Ready protocol이 정상이더라도 008 scheduler baseline이 미결이면 TT/CBS isolation pass를 독립적으로 선언하지 않는다.

## 16. 완료 판정

sample-apps 009 검증은 다음을 모두 충족할 때 완료한다.

- [ ] `datatask`와 009 API가 `ttsched` target에서 빌드
- [ ] 011 1296 B ABI/public API regression `0`
- [ ] 008 `evttask`/Event library regression `0`
- [ ] 3개 SHM object coexistence
- [ ] 011/009 generation pair test
- [ ] Source/중간 Producer RW, terminal Sink RO + O_RDWR Sink no-op test
- [ ] 011 release counter/deadline ↔ 009 token correlation
- [ ] `TT→TT`, `TT→CBS`, `CBS→TT`, `CBS→CBS` target pass
- [ ] duplicate/stale/future/overflow/late attach/missing/restart test pass
- [ ] CMake/CTest, native, container/shared IPC 실행
- [ ] 008/009 same Task mixed attach reject
- [ ] 008 Event DeadlineMonitor를 009 result로 오인하지 않음
- [ ] 008 scheduler risk와 009 Data-Ready result를 별도 보고
