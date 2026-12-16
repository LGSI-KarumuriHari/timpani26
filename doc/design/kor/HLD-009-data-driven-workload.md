<!--
SPDX-FileCopyrightText: Copyright 2026 LG Electronics Inc.
SPDX-License-Identifier: MIT
-->

# HLD-009: Data-Driven Workload — Phase 0 상위 레벨 아키텍처 설계

**작성일:** 2026-10-27
**최종 수정:** 2026-12-09 (009 별도-SHM 재기준)
**상태:** Phase 0 설계 승인 (2026-12-02) — Project Leader가 `OI-DD-01`/`03`, 008 field-allocation 기준과 Phase 0 범위를 승인함; 독립 009 SHM 설계는 기존 011 extension 결정을 대체하므로 별도 PL 재승인이 필요하다.  현재 구현이 설계를 충족한다는 선언이 아니다.
**상위 기준:** [REQ-009](REQ-009-data-driven-workload.md) §1.5, §7.1, §8.2, [SRS-009](SRS-009-data-driven-workload.md)
**결정/상세:** [DDR-009](DDR-009-data-driven-workload.md), [LLD-009](LLD-009-data-driven-workload.md), [DDR-011](DDR-011-runtime-table-update.md)

---

## 1. 범위와 아키텍처 구조

본 문서는 단일 노드·고정 `Epoch`/`Hyperperiod`·기본 체인 조건에서 **Task의 기존 L1 TT/L2 CBS 계층과 독립적인 Data-Driven DAG** 흐름을 정의한다. Source/Successor 역할은 실행 계층을 결정하지 않는다. 계층별 정밀 Window/Gap, 다중 주기, 갱신, `SKIP`은 후속 단계로 이관한다.

```mermaid
flowchart LR
    subgraph ControlPlane["Control Plane (비RT)"]
        IN["Pullpiri / 시험 입력<br/>(Pipeline DAG 선언)"]
        TO["Timpani-O<br/>(DAG 검증 + 각 Task의 기존 TT/CBS 배치)"]
    end

    subgraph NodeUserspace["Timpani-N & Workload (userspace)"]
        TN_PREP["Timpani-N 비RT 준비<br/>(공통 DAG 확인 · TT/CBS 표현 등록 · SHM 게시)"]
        TM["Timer Master<br/>(L1 TT slot adapter)"]
        SHM11[("/timpani_ttsched<br/>(011 TT release)")]
        SHM09[("/timpani_data<br/>(009 Pipeline state)")]
        TASKS["Pipeline Tasks<br/>(L1 TT 또는 L2 CBS)"]
    end

    subgraph KernelSpace["Linux Kernel (sched_ext)"]
        BPF["scx_timpani<br/>(TT adapter + CBS adapter)"]
    end

    IN -->|"schedinfo.proto"| TO
    TO -->|"node_control.proto (full_table)"| TN_PREP
    TN_PREP --> TM
    TN_PREP -->|"TT/CBS BPF Maps"| BPF
    TN_PREP -->|"011 stable publish"| SHM11
    TN_PREP -->|"009 valid publish"| SHM09
    TM -->|"L1 TT release"| SHM11
    TM -->|"pair gate + 009 dispatch"| SHM09
    SHM09 -->|"ALL ready / dispatch wake"| TASKS
    TASKS -->|"pipeline[] CAS + signal_ready"| SHM09
    TASKS -->|"Runnable: Task class 유지"| BPF
    BPF -->|"TT slot 또는 CBS Gap dispatch"| TASKS
```

---

## 2. 컴포넌트 책임 분리 (RT / 비RT 및 O / N 경계)

| 구성 요소 | Phase 0 책임 | 하지 않는 일 |
|:---|:---|:---|
| **입력 / 시험기** | `Timpani-O` 입력 경로로 동일 주기(`100ms`) DAG 제출, 타임스탬프·오버헤드 증거 수집, 전제 이탈 시 시험 중단 | `Timpani-N`이나 SHM에 직접 테이블/그래프를 주입해 End-to-End 성공으로 판정, 제품 Fail-Safe를 대신 보장 |
| **`Timpani-O`** | DAG와 Task의 기존 `TemporalClass`를 독립 검증하고 TT/CBS 표현 및 공통 DAG 메타 생성 | DAG 역할로 계층 강제, N에 배치 판단 위임 |
| **`Timpani-N` 비RT** | 계층별 entry와 공통 `pipeline[]` 로컬 확인·게시 | DAG/TT/CBS 가능성 재계산 |
| **`Timer Master`** | `start()` 시 단일 `base_cycle_start`를 확정해 L1 Source의 파이프라인 주기 단위 release ordinal을 slot wake 전에 stamp하고, L1 Successor의 허용 slot에서 Data-Driven ready가 있으면 `update_current_slot()`과 `dispatch_counter++`/futex wake를 수행(CBS/Pipeline 태스크 SHM 게시 포함) | wall-clock 기반 token 생성, L2 release 담당, L1 ready가 없을 때 `update_current_slot()`/`SLOT_NONE` 덮어쓰기·wake 수행, userspace에서 `scx_bpf_kick_cpu()` 직접 호출 |
| **`libttsched` / 앱** | 클래스와 무관한 `ALL` CAS/ready 순번 갱신·신원 확인(원자 이름 비교), L2 CBS Source 이벤트 어댑터/시험 생성기의 `ttsched_release_source()` 호출. 앱은 token-addressed payload를 `signal_ready()` 전에 publish하고 Consumer 처리 완료 전 보존 | payload 저장소·복사·ack API 제공, 제어 wake 실행, 실행 계층 변경 |
| **`scx_timpani`** | wake로 Runnable이 된 L1은 TT slot에서, L2는 기존 CBS 예산/Gap 경로로 dispatch | 별도 Data-Driven 스케줄링 계층 신설 |
| **`Fault Monitor`** | 기존 시스템 감시 안전장치 유지 | Phase 0 신규 `DATA_TIMEOUT` 수집·보고 (Phase 2 이관) |

공통 DAG meta와 독립 009 SHM, 신규 API는 사전 승인 후 반영한다. 011 `/timpani_ttsched` ABI와 기존 TT/CBS entry·timing 정책은 보존한다.

`/timpani_data` `O_RDWR` 권한은 008 `/timpani_evt`와 011 `/timpani_ttsched` write 권한을 부여하지 않는다. outgoing edge producer(Source/중간 Task) writer와 terminal consumer read-only group을 009 capability별로 분리하고, 011/009 client mapping도 별도로 관리한다. 신원 검사는 우발적 오사용과 corruption 탐지용이며 악의적 writer integrity는 보장하지 않는다.

---

## 3. 상위 설계 영역 (H-DD-P0-01 ~ H-DD-P0-04)

### 3.1 H-DD-P0-01 — 오프라인 후보 검증과 결정적 위상 배치 (`Timpani-O`)

O는 `TaskInfo.temporal_class` 명시값을 우선하고, optional 필드가 없을 때만 `SchedInfo.temporal_class`를 상속해 각 Task의 실행 계층을 결정한다. 명시적 `TEMPORAL_PERIODIC = 0`은 L1을 선택하며, 이는 008 placeholder `0 = inherit`를 대체하므로 `CON-DD-05` 승인이 필요하다. `TaskReference(workload_id, task_id)` 선행 목록을 같은 workload의 정규화 Task 식별자로 변환하고 DAG를 검증한 뒤, `(workload_id_hash, task_id_hash)` key별 공통 의존성 메타를 만든다. 각 Task는 resolved class에 따라 기존 `TtSlot` 또는 `CbsConfig` 표현을 유지하며 `predecessors` 유무로 실행 계층을 추론하지 않는다.

Phase 0는 같은 workload 참조와 `ALL`만 허용하고 기존 TT slot/CBS admission 정책을 사용한다. Phase 1에는 cross-workload 참조, 혼합 DAG의 계층별 응답시간 합산, `E2E`, Window/Gap 조건을 확장한다. 실패 시 확정 모델은 유지한다.

### 3.2 H-DD-P0-02 — 노드 로컬 적합성 확인과 독립 SHM pair 게시 (`Timpani-N`)

N은 TT/CBS 실행 표현과 DAG meta를 각각 확인한다. `period < H` 반복 L1 Task는
하나의 논리 Pipeline slot에 결속하고 동일 Task의 TT+CBS 동시 소속을 거절한다.

Timpani-N은 서로 다른 두 mapping을 사용한다.

- 011 `/timpani_ttsched`: 기존 1296 B `tasks[]`/`releases[]`, magic/version 2,
  짝수 generation과 TT publication protocol을 유지한다.
- 009 `/timpani_data`: 009 header + `pipeline[]`, independent ABI version/size,
  `instance_id`, `publication_generation`, binding `schedule_generation`을 가진다.

publication은 **011 stable → 009 valid → Pipeline role enable** 순서다. 009 client의
첫 RT call은 011 stable generation, 009 stable publication, 009
`schedule_generation == 011 generation`, Task key, execution model을 함께 확인한다.
불일치 시 009 wait/signal/release는 `ESTALE`이고 실행 `0`회다. 009 object가 없거나
skew여도 ordinary non-Pipeline TT는 011 path를 유지한다. 011이 invalid이면 TT와
009 Pipeline 모두 실행하지 않는다.

기존 `ttsched_init()`은 011 mapping contract를 유지하고, 009 API는 별도 mapping/TLS
state를 lazy-open한다. 009 mapping은 exact own `abi_size`만 검증하며 011 784/1296 B
tier logic을 재사용하지 않는다. RT path는 VFS를 사용하지 않는다. outgoing edge를 가진 Source/중간 Producer의 009 `O_RDWR`, 후행 신호가 없는 terminal consumer의 `O_RDONLY`, 008/011 writer/reader ACL은 object와 capability별로 독립이다.

Phase 0는 Pipeline-bearing runtime table update를 거절한다. 009 retirement은 009
`publication_guard` drain 후 009 magic invalidation/kick/unlink만 수행하고 011
`tasks[i].counter`를 건드리지 않는다. 011 retirement은 DDR-011 owner가 기존
규약으로 수행한다. active Pipeline의 live handover는 Phase 1, crash/pending owner
복구는 Phase 2다.

### 3.3 H-DD-P0-03 — 공통 ready/dispatch 상태 전이와 제어 wake 분리

```mermaid
stateDiagram-v2
    [*] --> WAITING_DATA: 안정 게시 (활성 job token k, mask = 0)

    WAITING_DATA --> PARTIAL_READY: token k의 첫 선행 ready
    PARTIAL_READY --> PARTIAL_READY: token k의 다른 선행 추가
    PARTIAL_READY --> PARTIAL_READY: 같은 선행 token 중복 -> EALREADY
    WAITING_DATA --> WAITING_DATA: 비활성 token -> ESTALE
    PARTIAL_READY --> PARTIAL_READY: 비활성 token -> ESTALE

    WAITING_DATA --> DISPATCHING: token k 마지막 선행 -> ALL CAS
    PARTIAL_READY --> DISPATCHING: token k 마지막 선행 -> ALL CAS

    DISPATCHING --> RUNNING: L1 TT slot / L2 ALL commit에서 D++ 후 wake
    RUNNING --> WAITING_DATA: token k 처리 후 같은 token 전달
```

- 009 `/timpani_data`의 `ready_state` CAS와 predecessor bit/sequence 갱신은 009
  publication guard 안에서 수행한다. 008 Event queue와 state/counter를 공유하지
  않는다.
- 전체 fan-out은 첫 CAS 전 validation/preflight atomicity만 보장한다. process crash
  중 일부 edge commit은 Phase 0 성공으로 복구하지 않는다.
- `ALL`은 009 ready sequence만 만든다. L1 Successor는 011 scheduled slot과 011/009
  generation pair가 모두 유효할 때 011 release/deadline을 게시한 뒤 009
  `dispatch_counter`를 증가시킨다. L2 Successor는 009 ALL commit에서 009 counter를
  증가시키고 기존 CBS gate를 통과한 뒤 CPU dispatch한다.
- L1 slot에 pending이 없으면 011 release, 009 wake, `SLOT_NONE` overwrite를 모두
  생략한다. slot 후 ready는 다음 slot까지 pending이며 Phase 0 pending 상한은 1이다.
- 009 late attach는 active object에서 `ENOTSUP`이다. `ttsched_wait_data()`는 009
  exact ABI, 011/009 generation pair, FIFO token gap을 read-only seqlock으로 확인한다.
- 009 retirement은 009 dispatch counter control kick과 unlink만 수행한다. 011 Task
  counter는 DDR-011 path가 소유한다. old mapping은 pair mismatch를 먼저 확인해 `ESTALE`.
- 009 object skew/missing은 011 ordinary TT에 영향하지 않지만 Pipeline role을
  fail-closed한다. 011 object invalid는 TT와 009 dispatch를 모두 차단한다.

### 3.4 H-DD-P0-04 — 종단 간(E2E) 실행 시퀀스

#### (a) 정상 체인 시퀀스

```mermaid
sequenceDiagram
    autonumber
    participant P as Source A/B
    participant DSHM as /timpani_data (009)
    participant TSHM as /timpani_ttsched (011)
    participant D as Successor
    participant A as TT/CBS adapter
    participant BPF as scx_timpani

    Note over P: L1 Source ordinal은 Timer Master, L2 Source ordinal은 transport adapter가 stamp
    P->>DSHM: release_source(k) / current_job_token()
    P->>DSHM: signal_ready(k)
    DSHM->>DSHM: preflight + predecessor bit + ALL CAS
    alt D is L1 TT Successor
        A->>TSHM: 011 stable generation 확인
        A->>DSHM: schedule_generation pair + pending 확인
        A->>TSHM: 기존 release/deadline publish
        A->>DSHM: dispatch_counter++
        DSHM->>D: 009 futex dispatch wake
    else D is L2 CBS Successor
        DSHM->>DSHM: ALL commit 후 dispatch_counter++
        DSHM->>D: 009 futex CBS release wake
    end
    D->>TSHM: L1이면 release/deadline 읽기; L2이면 미사용
    D->>DSHM: wait_data(pair validation + FIFO token)
    D->>BPF: Runnable, 원래 Task class 유지
    BPF-->>D: TT slot 또는 CBS budget/Gap에 따라 실행
    D->>DSHM: 다음 Successor에 signal_ready(k)
```

`/timpani_data`에는 TT/CBS schedule table이나 011 release/deadline을 복제하지
않는다. 008 Event sequence와 009 job token은 correlation하지 않는다.

#### (b) 부분 입력 및 control wake

```mermaid
sequenceDiagram
    autonumber
    participant TM as Timer Master (RT)
    participant CAM as cam_100ms (Source)
    participant LIDAR as lidar_100ms (미완료)
    participant DSHM as /timpani_data (009)
    participant TSHM as /timpani_ttsched (011)
    participant FUSION as fusion_all (ALL)

    TM->>CAM: L1 Source slot 또는 L2 Source transport release
    CAM->>DSHM: Source claim -> signal_ready(k), predecessor bit=1
    Note over LIDAR: 다른 predecessor signal 없음
    Note over DSHM,FUSION: ALL 미충족; TT/CBS dispatch 0
    CAM->>DSHM: stale/duplicate signal -> ESTALE/EALREADY
    Note over TSHM,DSHM: 011 generation mismatch면 009 API 모두 ESTALE
    Note over FUSION: token-k ALL 미충족 -> 클래스와 무관하게 실행 0
```

---

---

## 4. 현재 코드와 Phase 0 설계의 차이

| 확인 대상 소스 | 현재 코드 관찰 및 Phase 0 설계에서 필요한 차이 |
|:---|:---|
| `timpani-o/src/schedinfo_service.{h,cpp}` | `TaskInfo.temporal_class` 명시 우선·상속 해석 및 후보 검증 실패 시 기존 워크로드 모델 안전 롤백 필요 |
| `timpani-o/src/global_scheduler.{h,cpp}` | DAG 검증·공통 메타 생성, CBS-only `hyperperiod_us > 0` 보장, `place_tt_slots()`의 `(topo_rank, deadline_us, ...)` + `min_start` L1→L1 순서 보장 필요 |
| `timpani-n/src/main.cpp` | TT/CBS entry별 등록, `ExecutionModel.DATA_FLOW` 거절, `phase0::NPrepared`·`TimerMaster` `enable_phase0()`로 Pipeline 메타 전달(Phase 0에서 활성 테이블 또는 후보 테이블 중 어느 한쪽이라도 Pipeline을 포함하는 런타임 갱신—제거·일반 TT 교체 포함—거절) 필요 |
| `timpani-n/src/timer_master.{h,cpp}` | DDR-011 상주 RT thread에서 011 slot/release를 유지하고 011/009 pair guard로 L1 Source `ready_state`와 Successor pending gate를 연다. L1 release는 011 object, ready/dispatch는 009 object에 분리되며 pair publication은 011 stable → 009 valid → enable이다. |
| `sample-apps/src/libttsched.{h,c}` | 011 1296 B ABI와 offset-12 `version = 2U`를 불변으로 유지하면서 009 `/timpani_data` 독립 mapping/TLS·exact `abi_size`·011/009 generation pair validation, Source CAS, late attach, read-only `wait_data`, `pipeline_commit_alive`를 추가 *(009 별도-SHM 설계 재승인 필요)* |
| `timpani-n/src/bpf/timpani.bpf.c` | 기존 `SCHED_TYPE_TT`/`CBS` dispatch 규칙을 변경 없이 재사용 (Data-Ready 인식 및 별도 Data-Driven DSQ 없음) |

위 표는 설계의 출발점이며 실제 코드 변경이나 승인 완료를 뜻하지 않는다.

---

## 5. SRS 추적 매트릭스

| HLD 영역 | 활성 SRS 요구사항 | 검증 시나리오 |
|:---|:---|:---|
| **H-DD-P0-01** | `REQ-DD-P0-F-001`, `REQ-DD-P0-F-002`, `REQ-DD-P0-N-003`, `REQ-DD-P0-N-004` | `TC-DD-P0-001`, `TC-DD-P0-003`, `TC-DD-P0-005`, `TC-DD-P0-006` |
| **H-DD-P0-02** | `REQ-DD-P0-F-003`, `REQ-DD-P0-F-004`, `REQ-DD-P0-F-006`, `REQ-DD-P0-N-004` | `TC-DD-P0-003`, `TC-DD-P0-004`, `TC-DD-P0-005` |
| **H-DD-P0-03** | `REQ-DD-P0-F-005`, `REQ-DD-P0-F-006`, `REQ-DD-P0-N-001`, `REQ-DD-P0-N-002` | `TC-DD-P0-001`, `TC-DD-P0-002`, `TC-DD-P0-004`, `TC-DD-P0-005` |
| **H-DD-P0-04** | `REQ-DD-P0-F-004`..`F-008`, `REQ-DD-P0-N-002` | `TC-DD-P0-001`, `TC-DD-P0-002`, `TC-DD-P0-004` |
