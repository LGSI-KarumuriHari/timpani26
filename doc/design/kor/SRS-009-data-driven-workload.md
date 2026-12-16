<!--
SPDX-FileCopyrightText: Copyright 2026 LG Electronics Inc.
SPDX-License-Identifier: MIT
-->

# SRS-009: Data-Driven Workload — Phase 0 소프트웨어 요구사항 명세

**작성일:** 2026-10-27
**최종 수정:** 2026-12-09 (009 별도-SHM 재기준)
**상태:** Phase 0 설계 승인 (2026-12-02) — Project Leader가 `OI-DD-01`/`03`, 008 field-allocation 기준과 Phase 0 범위를 승인함; 독립 009 SHM 설계는 기존 011 extension 결정을 대체하므로 별도 PL 재승인이 필요하다.  구현 완료 또는 기능안전 운용 승인으로 보지 않는다.
**상위 기준:** [SRS-000](SRS-000-timpani-system.md) §5.1 `REQ-DD-001`, [REQ-009](REQ-009-data-driven-workload.md) §1.5, §6, §7.1, §8.2, §9

**연계 문서:** [HLD-009](HLD-009-data-driven-workload.md), [DDR-009](DDR-009-data-driven-workload.md), [LLD-009](LLD-009-data-driven-workload.md), [REQ-011](REQ-011-runtime-table-update.md), [DDR-011](DDR-011-runtime-table-update.md)

**용어 기준:** [REQ-009](REQ-009-data-driven-workload.md) §2 및 [DDR-012](DDR-012-fault-management.md) §2

---

## 1. 목적과 적용 규칙

본 문서는 [REQ-009](REQ-009-data-driven-workload.md)에 정의된 Data-Driven Workload의 **Phase 0(기본 체인 동작 확인)** 달성에 필요한 소프트웨어 요구사항만 명세한다. Phase 1(`Activation Window` 통제, 오프라인 E2E 검증, Pipeline 포함 테이블의 정상 런타임 갱신) 및 Phase 2(입력 누락 `SKIP`, `DATA_TIMEOUT` 보고, 비정상 상태 안전 초기화) 요구사항은 본 문서로 자동 승계하지 않는다.

요구사항 ID는 전체 단계 요구사항(`REQ-DD-###`)과 구분되도록 `REQ-DD-P0-F-###`(기능) 및 `REQ-DD-P0-N-###`(비기능) 접두어를 사용한다. 표의 모든 활성 항목은 Phase 0 범위에서 **SHALL**(필수)이다. 복합 단계 상위 요구사항(`REQ-DD-001`, `002`, `009`, `015`, `013`)에 대한 매핑은 **[REQ-009](REQ-009-data-driven-workload.md) §1.5.3의 Phase 0 적용 부분에만 한정**되며, 해당 상위 ID 전체의 완료를 뜻하지 않는다.

---

## 2. Phase 0 시험 경계

| 구분 | Phase 0 조건 |
|:---|:---|
| **실행 대상** | 단일 노드에서 원래 `TemporalClass`가 L1 TT 또는 L2 CBS인 Task를 동일 DAG에 연결. DAG 역할로 실행 계층을 변경하지 않음 |
| **체인 구성** | 동일 주기 기본 체인과 L1/L2 혼합 Task 조합을 사용. 각 Task는 기존 계층의 TT timing 또는 CBS timing을 갖는다 |
| **시간·상태 기준** | 고정 `E/H/table`. `ALL`은 공통 ready를 만든다. L1은 허용 TT slot에서, L2는 CBS release/gate에서 실행한다. ready 상태는 원자적으로 1회 소비한다 |
| **초기 attach 경계** | 정상 Phase 0 기동(`/proc` 탐색 후 SHM 게시 순서 포함)에서는 최초 dispatch 전에 모든 Successor가 `ttsched_init()`을 완료한다. SHM 미게시 시점 호출은 `g_attached_before_publish = 1`로 기록해 최초 유효 세대 진입 시 cursor `0`을 확보(token `0` 보존)하고, 이미 안정 게시된 `cur = N > 0` late attach는 해당 노드 자체의 `0..N-1` 비-replay 경계 시험으로 한정한다(다중 홉 하류 `ready_sequence` 재동기화는 Phase 2 `REQ-DD-014`). Source 깨움 지연은 `wake_delay < Source_period`를 전제한다 |
| **Payload 소유·수명** | payload는 애플리케이션 소유다. Producer는 token-addressed payload publish 완료 후에만 `signal_ready(token)`을 호출하고, Consumer 처리 완료 전 overwrite하지 않는다. 009는 payload 위치·구조·ack API를 정의·검증하지 않는다 |
| **SHM writer trust boundary** | 008 `/timpani_evt`, 011 `/timpani_ttsched`, 009 `/timpani_data`는 독립 object·writer/reader ACL을 가진다. 009 `O_RDWR`는 008/011 write 권한을 부여하지 않는다. outgoing edge가 있는 Source/중간 Producer는 RW, terminal Sink는 RO일 수 있다. |
| **런타임 갱신과의 경계** | 시험 중 **Pipeline 포함 테이블의 런타임 갱신(`UPD-REPLACE / ADD / REMOVE / CLEAR`)은 수행하지 않음**(Phase 1 이관). 단, `/timpani_ttsched` 안정 게시 확인·제어 wake 비실행([DDR-011](DDR-011-runtime-table-update.md) `D-P0-05`)과 Pipeline 미포함 일반 TT 테이블의 [REQ-011](REQ-011-runtime-table-update.md) Phase 0 정상 갱신 회귀 방지는 필수 |
| **입력 및 역할 분담** | `Timpani-O` 입력(또는 시험 입력 경로)으로 DAG를 제출하고 `Timpani-O`만 검증·생성하여 기존 `O → N` 경로로 전송. `Timpani-N`이나 SHM 직접 주입만으로 End-to-End 성공 판정 금지 |
| **인터페이스·승인 제약** | 기존 C++ 메서드와 011 `timpani_task_slot`/`void ttsched_init()` ABI를 보존한다. `.proto` 배정은 별도 정합한다. 009 독립 SHM object/header/mapping/API namespace와 011 generation binding은 별도 PL 재승인 후 구현한다. |

Harmonic 다중 주기, 계층별 정밀 시간 창, 정량 `E2E Feasibility`, `SKIP`, `DATA_TIMEOUT`은 Phase 0 범위에서 제외한다. Phase 0의 CPU/slot 배치는 기존 TT 또는 CBS scheduler 정책을 사용한다.

---

## 3. 기능 요구사항 (Phase 0 Functional Requirements)

### 3.1 입력·생성·사전 거절 (`Timpani-O` & `Timpani-N`)

| ID | 요구사항 명세 | 상위 REQ | REQ 수용 기준 |
|:---|:---|:---|:---|
| **REQ-DD-P0-F-001** | `Timpani-O`만이 `TaskReference(workload_id, task_id)` 형식의 선행 의존성을 해석·검증해야 한다(`TaskReference.task_id`는 `TaskInfo.name`(field 1)과 1:1 정확 일치). 빈 `workload_id`는 현재 workload로 정규화하고 다른 workload 참조는 Phase 0에서 거절한다. `task_id`는 SHM 이름 조회 호환을 위해 **노드 내 유일한 `1..15`바이트 ASCII**여야 한다. 순환, 자기 참조, 미존재 참조, 동일 Task의 `predecessors` 배열 내 중복 선행 선언(`[A, A]`), Task 쌍/노드 내 `task_id` 중복, `(workload_id_hash, task_id_hash)` 충돌, 선행 최대 `16`개·후행 간선 최대 `8`개 초과, incoming predecessor-bit 중복 배정 또는 incoming bit union과 `required_mask` 불일치 입력은 사유와 함께 거절하고 기존 확정 모델과 활성 테이블을 변경하지 않아야 한다(`SchedInfoServiceImpl` 실패 시 기존 워크로드 모델 롤백 보존). | REQ-DD-001 | AC-DD-P0-01, AC-DD-P0-04 |
| **REQ-DD-P0-F-002** | O는 각 Task의 `TaskInfo.temporal_class` 명시값을 사용하고, 필드가 없는 Task만 `SchedInfo.temporal_class`를 상속해야 한다(`proto3 optional`, `protoc >= 3.15`). 명시적인 `TEMPORAL_PERIODIC = 0`은 L1을 선택하며, 이 presence 기반 의미는 008 P2 placeholder `0 = inherit`를 대체하므로 `CON-DD-05` 승인이 필요하다. resolved class를 유지한 채 `TtSlot` 또는 `CbsConfig`를 만들고, DAG 역할과 별도 공통 메타를 `(workload_id_hash, task_id_hash)` 쌍으로 전달한다(기존 `ExecutionModel.DATA_FLOW = 2`는 미발행). Phase 0의 `L1 → L1` 슬롯 배치에는 `(topo_rank, deadline_us, workload_id, task_id)` 정렬 키와 선행 완료 시각 기준 `min_start` 및 `offset(succ) >= offset(pred) + duration(pred)` 검증을 적용하며(비-DAG 태스크는 `topo_rank == 0`으로 기존 DM 유지), CBS-only 파이프라인에서는 CBS 주기 LCM으로 `hyperperiod_us > 0`을 보장한다. | REQ-DD-002, 009 | AC-DD-P0-01, AC-DD-P0-05, AC-DD-P0-06 |
| **REQ-DD-P0-F-003** | N은 O→N wire와 local builder를 검증한 뒤 011 TT/CBS entry와 009 Pipeline slot을 별도 등록한다. `(workload_id_hash, task_id_hash)`와 011 Task slot index/model은 009 `pipeline[]`와 1:1 bind되며, Task name lookup은 011 `/timpani_ttsched`에서 얻은 index를 009 object에 사용한다. TT+CBS 혼합, DATA_FLOW=2, incoming-mask bijection 위반은 거절한다. | REQ-DD-001, 002, CON-DD-03 | AC-DD-P0-04 |

### 3.2 런타임 `Data-Ready` 동기화 및 스케줄링 집행 (`Timpani-N` & `libttsched`)

| ID | 요구사항 명세 | 상위 REQ | REQ 수용 기준 |
|:---|:---|:---|:---|
| **REQ-DD-P0-F-004** | L1 Source는 pair-valid 011 slot에서 009 `ready_state FREE -> PUBLISHED(k)`를 stamp한 뒤 기존 011 `ttsched_shm_publish_release(tt_shm, ...)`와 011 task counter wake를 수행한다. L2 Source는 transport wake 전 `/timpani_data`에만 `ttsched_release_source()`를 수행한다. app은 009 object에서 token을 destructive claim한다. 011/009 generation mismatch(#60 replacement/release interleaving)는 011 wake와 009 claim 모두 `0`회 `ESTALE`. 009 token과 008 Event `(gen,seq)`는 별도다. 동일 L2 Task의 `008` `ttsched_evt_wait()`와 `009` `ttsched_wait_data()` 혼용은 금지한다. | REQ-DD-002, 004, 005 | AC-DD-P0-01, AC-DD-P0-02 |
| **REQ-DD-P0-F-005** | Producer는 payload publish 후 009 `/timpani_data` `signal_ready(k)`를 호출한다. 첫 CAS 전에 009 mapping/ACL/late attach/Task name·pair generation·caller token·전체 fan-out을 preflight하고 실패 mutation `0`를 보장한다. Sink는 검증 후 no-op, Source는 `CLAIMED(k)->FREE(k)`, Successor token은 이전 `wait_data()` 소비와 일치해야 한다. duplicate `EALREADY`, stale/future `ESTALE`, unconsumed `EAGAIN`. 모든 edge CAS 후에만 L2 009 dispatch counter/wake를 commit한다. partial crash fan-out rollback은 Phase 2다. | REQ-DD-004, 005, 007 | AC-DD-P0-01, AC-DD-P0-02 |
| **REQ-DD-P0-F-006** | 011 `ttsched_init()/wait_next_period()` ABI와 1296 B mapping을 보존한다. 009 API는 `/timpani_data`를 독립 exact-size mapping하고 own TLS/cursor/error/permission/lifecycle을 관리한다. 011 stable generation과 009 `schedule_generation`, 009 magic/ABI/instance/publication generation을 pair 검증하며 mismatch는 `ESTALE/ENOTSUP/EINVAL` fail-closed한다. 009 `dispatch_counter`만 futex word다. 009 missing/skew는 011 ordinary TT에 영향하지 않는다. publication은 011 stable → 009 valid → Pipeline enable, retire는 009-only kick/unlink다. | REQ-DD-004, 015 | AC-DD-P0-03, AC-DD-P0-05 |
| **REQ-DD-P0-F-007** | Timer Master는 011/009 두 pointer를 사용한다. L1 Source/Successor는 011 scheduled slot과 011/009 pair guard가 모두 유효할 때만 동작한다. Successor pending이면 011 `update_current_slot()`/`ttsched_shm_publish_release(tt_shm, ...)`를 먼저 commit하고 009 dispatch counter/futex만 wake한다. pending/guard/pair 실패 시 011 release와 009 wake를 생략한다. L2 Successor는 009 ALL commit에서 009 counter를 wake하고 기존 CBS gate에 맡긴다. 일반 011-only update는 DDR-011을 유지하고 Pipeline-bearing update는 Phase 0에서 거절한다. | REQ-DD-002, 004, 007, 015 | AC-DD-P0-02, AC-DD-P0-05 |

### 3.3 시험 관측 및 전제 이탈 처리

| ID | 요구사항 명세 | 상위 REQ | REQ 수용 기준 |
|:---|:---|:---|:---|
| **REQ-DD-P0-F-008** | 시험 로그는 테이블 식별자, job token, payload generation/token, 태스크별 시작·완료 `CLOCK_MONOTONIC` 타임스탬프, `ttsched_signal_ready()` 소요 시간, 사전 거절 사유를 연결할 수 있어야 한다. 중복 token/token 불일치 거절은 `EALREADY`/`ESTALE`을 기록한다. 첫 CAS 후 Source process crash가 관측되면 부분 commit 가능 지점을 기록하고 chain run을 실패 처리해야 하며, 자동 rollback/retry 성공으로 판정해서는 안 된다. 연결 단절·시계 이상 등 Phase 0 시험 전제가 깨진 경우에도 성공으로 판정하지 않고 시험을 중단해 원인을 기록하며, 자동 복구나 타임아웃 `SKIP`이 동작한다고 가정해서는 안 된다. | REQ-DD-013 | AC-DD-P0-01..06 |

---

## 4. 비기능 요구사항 (Phase 0 Non-Functional Requirements)

| ID | 요구사항 명세 | 상위 REQ | REQ 수용 기준 |
|:---|:---|:---|:---|
| **REQ-DD-P0-N-001** | 변경한 RT critical path(`Timer Master` 루프, `libttsched` `release_source`/`signal_ready`/`wait_data`/`current_job_token` 경로, `scx_timpani` 콜백)에 동적 메모리 할당, 블로킹 IPC/gRPC, 데이터 파일/네트워크 I/O, **`shm_open`/`fstat`/`close` VFS/fd 시스템 콜**, 무한 busy-spin, L1 대기자의 주기적 타이머 깨움 또는 블로킹 lock을 추가해서는 안 된다. SHM 크기 `fstat()` 검증은 비RT `ttsched_init()`에서만 수행한다. `publication_guard` writer는 비대기 fetch-add/fetch-sub만 사용하고, 획득 후 실패 롤백을 포함한 모든 소유 해제 경로에서 `pipeline_commit_exit()`로 Lost Wakeup을 방지하며, 내부 rollback된 실패 획득에는 다시 release하지 않는다. 게시자는 active commit을 무한 대기하지 않고 정상 게시/갱신 시 `effective_pub_drain_timeout_us(H) = min(5 ms, H/4)` 초과 시 이연(Phase 1+ 최대 `2`회), 종료/교체 시 `TIMPANI_PUB_SHUTDOWN_DRAIN_MS`(`50 ms`) 초과 시 Safe Abandonment로 강제 무효화한다. `ttsched_wait_data()`(및 L1 Source 대기 경로)는 무-timeout `FUTEX_WAIT`와 retired-object 제어 kick(`tt_handover_gate = 1` 또는 post-stop hold 하에서 `magic=0` 후 `dispatch_counter++` / `tasks[].counter++` + `FUTEX_WAKE(..., INT_MAX)`)을 결합해 제어된 대기/인계/종료 시나리오에서 주기적 또는 슬롯 외 TT enqueue/kick을 `0`으로 유지하면서 기록된 제어 전이를 놓치지 않는다(`tt_handover_gate == 0` 중 비제어 `EINTR`/spurious wake는 신규 BPF 게이트 없이 사용자 공간 실행 `0`회 보장). `ready_state` 64비트 원자 연산은 대상 아키텍처에서 lock-free여야 하며, 워크로드 컨테이너는 `CAP_BPF` 특권 없이 동작해야 한다. | REQ-DD-007, CON-DD-04 | AC-DD-P0-06 |
| **REQ-DD-P0-N-002** | Isolated CPU + `PREEMPT_RT` 환경에서 워밍업 후 연속 `10,000`회 이상 표본을 측정할 때, 단일 간선(`num_out_edges = 1`) `ttsched_signal_ready()` 소요 시간은 **`p99 <= 5 µs`**, 최대 fan-out(`num_out_edges = 8`)은 **`p99 <= 10 µs`** 를 만족해야 한다(mean/`p99`/`p99.99`/max 및 경합 조건을 함께 기록). 또한 L1/L2 그래프 혼합이 각 계층의 기존 타이밍 기준을 악화시키지 않아야 한다. | REQ-DD-007, 008, 013 | AC-DD-P0-01, AC-DD-P0-05 |
| **REQ-DD-P0-N-003** | DAG 순서·공통 의존성 메타·계층별 TT/CBS 배치가 입력 순서와 무관해야 한다. 실행 계층은 `predecessors` 유무로 결정되지 않는다. | REQ-DD-001, 002, 009, CON-DD-04 | AC-DD-P0-05, AC-DD-P0-06 |
| **REQ-DD-P0-N-004** | 인터페이스 변경은 승인 후 반영하며 TT/CBS/SHM/간선 상한을 넘는 입력은 사전 거절한다. | REQ-DD-001, 015, CON-DD-05, CON-DD-06 | AC-DD-P0-04, AC-DD-P0-05 |

---

## 5. Phase 0 검증 시나리오

고정 `Epoch`/`Hyperperiod`(`100ms`)와 사전 지정 Isolated CPU에서 `Timpani-O` 생성 결과를 사용한다. host 단위 시험과 Linux 6.12+ `sched_ext` 목표 환경의 End-to-End 실행 증거를 구분하여 기록한다.

| 시험 ID | 입력·조작 | 관측 및 성공 판정 | REQ 수용 기준 |
|:---|:---|:---|:---|
| **TC-DD-P0-001** | 고정 DAG에서 명시/상속 class를 섞어 TT→TT, TT→CBS, CBS→TT, CBS→CBS를 반복한다. attach 경계는 (a) 미게시 `/timpani_data` 선행 attach 후 최초 011/009 pair publication, (b) stable pair의 미활성 slot attach 후 첫 wait 전 dispatch, (c) 활성 009 generation late attach `ENOTSUP`, (d) 011/009 schedule generation mismatch `ESTALE`, (e) 009-only missing/skew가 ordinary 011 TT에 영향 없음으로 시험한다. L1은 011 release/deadline + 009 pair-validated dispatch, L2는 009 ALL commit + 기존 CBS gate를 사용한다. 008 Event와 009 token namespace 분리, wrap/FIFO/backlog, Source claim, fan-out 1/8 overhead를 포함한다. | 실행 0/1, token·ALL·dispatch 순서 위반 0, 011 ordinary TT 회귀 0, 009 pair mismatch stale 실행 0, class 회귀 0, 단일 간선 p99 ≤ 5 µs/8 fan-out p99 ≤ 10 µs | AC-DD-P0-01 |
| **TC-DD-P0-002** | L1/L2 Successor 각각에 선행 A(Source A)만 token `k`로 유효 완료하고 destination을 관측한 뒤, B가 미신호인 동안 네 가지 오류 케이스를 구분해 시험한다: **(a)** claim이 이미 `CLAIMED(k) -> FREE(k)`로 종료된 Source A의 반복 `signal_ready(k)`, **(b)** 중복 `ttsched_release_source(k)` 및 소비한 token `k`를 보유한 중간 Successor(`B + D → C`) 또는 fault-injected 활성 bit의 활성 중복 predecessor bit, **(c)** `A → B → C`에서 중간 Successor B가 `wait_data()` 성공 전 `signal_ready(0)`을 호출하는 경우와 token `0` 전달(C의 `ready_sequence == 1`) 후 job `1`을 `wait_data()`로 수신하지 않고 `signal_ready(1)`을 호출하는 경우, **(d)** 미래 `A(k+1)`/`B(k+1)`, L1 slot, 게시/종료 제어 wake 및 상태 불변 spurious futex wake. 이어서 두 outgoing edge를 가진 Source의 뒤쪽 edge만 각각 손상(`num_out_edges`, index, `required_mask` 상위비트/소속, mode/model, 중복 destination)시키거나 그 destination을 `ESTALE`/`EALREADY` 상태로 만든 뒤 유효한 `B(k)`를 보낸다 | 유효 A 완료는 A의 predecessor bit만 정확히 설정하고 ready sequence·dispatch·wake·실행을 불변(`0`)으로 둔다. 완료된 Source A의 반복 `signal_ready(k)`는 `ESTALE`, 중복 `release_source(k)` 및 소비 토큰 `k` 보유 중간 Successor의 활성 중복 predecessor bit 제출은 `EALREADY`, `wait_data()` 이전 B의 `signal_ready(0)`은 `EAGAIN`, job `1` 미수신 상태의 `signal_ready(1)`은 `ESTALE`로 C를 완전 불변(mask·sequence·dispatch·wake 변경 `0`)으로 두고, 비활성 token은 `ESTALE`이다. 각 거절 preflight/CAS 호출 직전 snapshot을 기준으로 뒤쪽 edge validation 실패 시 전체 영향 fan-out이 불변이고 부분 알림은 `0`건이다. 각 CAS 사이·CAS 직후·first wake 전후 failpoint에서 Source를 종료시키면 Phase 0가 자동 rollback/retry를 약속하지 않으며, 부분 상태를 관측하고 chain run을 실패·전제 이탈로 판정한다. 이후 유효 `B(k)`가 token `k`의 `ALL`을 정확히 1회 완성하고, 유효 multi-edge CBS fan-out은 첫 wake 전에 모든 CAS를 끝내며, 게시/종료/세대 변경 제어 wake는 `ESTALE` 반환·상태 불변 spurious wake는 실행 `0`회 및 안전 재대기한다 | AC-DD-P0-02 |
| **TC-DD-P0-003** | **(a) O 및 O→N 와이어 검증:** `period < H`인 유효 L1 Task의 다수 TtSlot occurrence가 동일 CPU에서 하나의 논리 Pipeline entry로 등록되는 후보를 시험하고, 같은 논리 key가 TT와 CBS 양쪽에 나타나는 충돌 후보를 제출한다. 순환(`A → B → A`), 자기 참조, 미존재 참조, 다른 workload를 가리키는 Phase 0 참조, 동일 Task `predecessors` 중복(`[A, A]`), 노드 내 `task_id` 중복 또는 `1..15`B ASCII 위반, 중복 Pipeline key/hash 충돌, 용량·간선 상한 초과, `ExecutionModel.DATA_FLOW = 2` 수신 입력도 제출한다. **(b) N 내부 SHM 빌더 불변량 자가 검증(fault-injection 단위 시험):** 두 incoming predecessor의 동일 bit 배정, incoming edge 없는 required bit, `required_mask` 밖 또는 상위 16비트 오염(`0x10003`) incoming edge를 N 게시 전 빌더 검증에 주입 | 반복 TT 후보는 하나의 논리 Task로 등록되어 통과하고 TT+CBS 충돌과 모든 무효 후보는 활성화 전에 사유와 함께 거절한다(`DATA_FLOW`는 `EINVAL`). `Timpani-O` 확정 모델(실패 롤백 보존)과 `Timpani-N` 활성 테이블·SHM 상태는 불변이고 유효 후보는 exact union/equality를 만족해 통과한다 | AC-DD-P0-04 |
| **TC-DD-P0-004** | 3-object SHM 초기화·ABI·ACL·publication pair 시험: 011 1296 B exact layout/legacy client, 009 exact-size independent mapping, 009 missing/skew/ABI mismatch, 011↔009 generation mismatch, 011 stable/009 intermediate execution `0`, 008/009/011 ACL separation, 009 retire/late attach/old wake, 011 counter 불변 | 011-only TT 회귀 `0`, 009-only failure가 011 TT에 영향 `0`, pair mismatch/retire stale execution `0`와 승인된 errno, 009 retire가 011 counter를 변경하지 않음, 011/009 pair publication 실행 순서 일치 | AC-DD-P0-03 |
| **TC-DD-P0-005** | L1/L2 혼합 DAG와 기존 TT/CBS 회귀, DDR-011 ordinary non-Pipeline update를 함께 실행한다. TT는 011 release/deadline + 009 pair-valid dispatch, CBS는 runtime budget exhaustion 후 existing CBS gate를 시험한다. Pipeline-bearing active/candidate table update 양방향 거절, 008 Event/009 Data-Ready same-Task 혼용 거절을 시험한다. PR #87/#84/#53/#82/#86 baseline risk와 #59 Event-only monitor 경계를 기록한다. | 기존 TT/CBS 회귀 `0`; rejected update에서 active table/011 SHM/009 object 불변; 011 ordinary update `AC-P0-01..08` 통과; 008 Event monitor가 009 deadline으로 해석되지 않음; target isolation claim은 008 disposition에 종속 | AC-DD-P0-05 |
| **TC-DD-P0-006** | 제출 순서를 섞고 동일 DAG 반복 생성 | 위상 순서·공통 의존성 메타·계층별 배치 100% 일치 | AC-DD-P0-06 |

### 5.1 Phase 0 경계 검증 매트릭스

아래 `BM-DD-P0-*`는 독립 러너 ID가 아니라 기존 `TC-DD-P0-001/002/004`에 포함되어야 하는 필수 boundary/failure 조합이다. host 단위 시험과 Linux 6.12+ `sched_ext` 목표 시험에서 각각 실행 여부를 기록하며, 목표 환경 미실행 항목은 성공이 아니라 미검증으로 판정한다.

| ID | 기존 TC | 입력·관측 조건 | 합격 / 전제 이탈 판정 |
|:---|:---|:---|:---|
| **BM-DD-P0-01** | TC-001 | L1(`Phase0RtPort::fire()`)·L2(`ttsched_release_source`, L1 대상 `EINVAL`) Source 64비트 `{FREE, PUBLISHED, CLAIMED}` CAS: 중복 release(`EALREADY`), 역행·불연속(`ESTALE`), 미소비 덮어쓰기(`EAGAIN`), `current_job_token()` 중복 호출(`EAGAIN`), `period=10ms`/`H=100ms` L1 Task 10개 반복 TtSlot의 단일 논리 Task index ordinal(`0..9`), Hyperperiod 횡단 지연(`offset=80ms`→`105ms`), mocked `CLOCK_REALTIME` step, `0xFFFFFFFF→0` | ordinal 재사용 `0`, 중복 claim `0`, token/domain 불일치·wall-clock 조회 `0`건; 중복·역행·미소비 release가 상태 불변으로 거절; before-release `EAGAIN`, L1 대상 `release_source` `EINVAL` |
| **BM-DD-P0-02** | TC-001/004 | 011 task/release counter와 009 dispatch/ready counter·generation을 분리 기록한다. 011 `generation`, 009 `publication_generation`/`schedule_generation`/`instance_id`, preattach/late-attach flag, pair validation 결과, 009 old wake, 011 task counter 불변, 009 TLS reset/remap을 수집한다. | 009 publish/retire가 011 counter를 변경하지 않음; mismatch stale execution `0`; independent remap/ACL/reset 성공 |
| **BM-DD-P0-03** | TC-002 | 유효 A 부분 완료, 완료된 Source 반복(`ESTALE`)·중복 `release_source(k)`(`EALREADY`)·활성 중복 predecessor bit(`EALREADY`) 및 `A → B → C` 중간 Successor 호출자 토큰 검증(미소비 `signal_ready(0)`→`EAGAIN`, token `0`만 전달 후 job `1` 미수신 `signal_ready(1)`→`ESTALE`) 분리 검증, multi-edge preflight failpoint(L1 pending `EOVERFLOW` 포함), CAS 사이/직후, 첫 wake 전후 Source 종료; per-destination mask/sequence/dispatch 기록 | 유효 A 완료는 A의 mask bit만 변경하고 sequence/dispatch/wake 불변; 완료된 Source 반복은 `ESTALE`, 활성 중복 bit/중복 release는 `EALREADY`, 미소비·미래 중간 Successor 신호는 상태 변경 `0`으로 `EAGAIN`/`ESTALE`; preflight 오류(`EOVERFLOW` 포함)는 상태 변경 `0`; 첫 CAS 후 crash는 자동 복구 성공을 주장하지 않고 chain run 실패·부분 상태 관측(Phase 0 cooperative-only, 복구 Phase 2) |
| **BM-DD-P0-04** | TC-001/002 | *(시스템 `AC-DD-P0-01`과 분리된 PoC 애플리케이션 전제 진단)* token-addressed 최소 2-slot payload, generation marker/pattern, publish-before-signal, Consumer 처리 중 overwrite, `wait_data()` backlog 케이스(`cur = 2, cursor = 0` 및 wrap `cur = 1, cursor = 0xFFFFFFFF`, L1 Successor가 미보고 `g_job.deadline_ns != 0` 상태에서 `gap > 1U`를 만나는 경우 포함) | payload token/generation 일치와 overwrite 부재를 PoC 전제로 관측·기록; `wait_data()`는 진입 시 미보고 `g_job.deadline_ns`를 `TIMPANI_TT_COMPLETE_OP`로 보고 후 `0`으로 클리어하고, `(uint32_t)(cur - token) > 1U` 시 `g_last_dispatch_counter`·`*job_token`·SHM 및 진입 시 완료 보고 이후 상태(`g_job.deadline_ns == 0`, 새 deadline 미기록) 대비 `g_job` 불변으로 `-1` / `errno = EOVERFLOW` 거절·Phase 0 fail-stop 진단 분류 |
| **BM-DD-P0-05** | TC-004 | 008/011/009 object별 ACL manifest, outgoing edge Source/중간 Producer의 009 `O_RDWR`, terminal Sink의 `O_RDONLY`, 009 reader/writer separation과 008/011 권한 누수 `0`을 시험한다. | Source claim 1회 성공; 중간 Producer `wait_data` 후 downstream `signal_ready` 성공; terminal RO writer API는 `EACCES`; 009 RW가 008/011에 쓰지 못함; RW member의 같은 009 object arbitrary slot/header isolation은 Phase 0 비보장 |
| **BM-DD-P0-06** | TC-004 | 009 `WRITER_PENDING` normal drain, 011 generation만 앞서 변경된 intermediate state, 009 only generation/instance mismatch, 009 retire interleaving(`009 counter kick + wake + unlink`), 011 Task counter 불변, old 009 waiter `FUTEX_WAIT` 재개, Safe Abandonment에서 claim CAS 직전 pause, 009-only reattach를 fault-injection한다. | in-flight 009 commit/wake 완료 또는 pair `ESTALE` 종료; stale execution `0`; 011 `tasks[].counter` 009 retire에 의해 변경 `0`; old 009 API는 new object 접근 `0`; ordinary 011 TT dispatch 회귀 `0`; owner crash recovery는 Phase 2. |
| **BM-DD-P0-07** | TC-001/002/004 | `num_out_edges=8`, concurrent writer 경합, `tm_pipeline_commit_enter()` 실패 후 caller 정리, FUTEX wake/order, mean/p99/p99.99/max, timeout/`EAGAIN` count 기록 | signal latency 기준 유지; 실패 guard 획득은 `active_count` 불변이고 caller 추가 release `0`회; wake 중복/누락 `0`, 부분 CAS·control wake 실행 `0`, 측정 환경과 경합 수준 기록 |

공통 관측 필드는 `table_id`, SHM `generation`/`instance_id`, `task_id`, `job_token`, `dispatch_counter` 전후값, `payload_generation`, failpoint 이름, `errno`, 실행 시작/완료 시각, wake count다. 성공 판정 외의 결과는 **실패**와 **시험 전제 이탈(비보장 영역)**로 구분해 기록한다.

---

## 6. 미결·승인 항목의 Phase 0 처리

| REQ 항목 | Phase 0 결정 / 계약 | 상세 근거 |
|:---|:---|:---|
| **OI-DD-01** | `TaskInfo.temporal_class`는 optional(`protoc >= 3.15`) explicit-over-inherit 규칙(명시 `TEMPORAL_PERIODIC = 0` → L1, 부재 시 상속)을 따르며 008 P2 placeholder `0 = inherit`를 대체한다(`DDR-001`/`004`/`007`·`LLD-008` 보충 정합). `min_inter_arrival_us = 11`, `temporal_class = 12`, `predecessors = 13`, `HierarchicalScheduleTable.pipeline_tasks = 6`을 사용하고 동일 workload `TaskReference`·`(workload_id_hash, task_id_hash)`·`ExecutionModel.DATA_FLOW = 2` 거절(`EINVAL`)·`ALL` 전용을 적용한다(`E2E`는 Phase 1 `OI-DD-05`). **(승인 완료 — 2026-12-02 Project Leader Phase 0 설계 승인)** | DDR-009 `D-DD-P0-03` |
| **OI-DD-02** | 011 1296 B ABI를 불변으로 유지하고 009 별도 object/API namespace/header/layout/generation binding/pair publication/retirement/ACL/errno를 PL 재승인한다. 2026-12-02의 011 후방 확장 승인 기록은 independent-object 결정으로 대체한다. | DDR-009 `D-DD-P0-01`, `D-DD-P0-04` |
| **OI-DD-03** | DDR-011 상주 RT thread와 011 ABI를 유지한다. L1은 011 slot + 011/009 pair를 검증하고 011 release/deadline 게시 후 009 dispatch를 wake한다. L2는 009 ALL 뒤 counter를 wake하고 CBS를 따른다. 동일 Task의 008 Event와 009 Data-Ready 혼용을 금지한다. PR #87 DeadlineMonitor는 Event 전용이며 공통 deadline/anchor는 #59, target isolation은 008 #53/#84/#82/#86 판정에 종속한다. | DDR-009 `D-DD-P0-03`, `D-DD-P0-05` |

---

## 7. 추적성 및 후속 단계 이관

§3·§4의 모든 활성 요구사항은 상위 [REQ-009](REQ-009-data-driven-workload.md) ID와 `AC-DD-P0-01` ~ `06`을 인용하며, 역방향으로 `AC-DD-P0-01` ~ `06`은 §5의 `TC-DD-P0-001` ~ `006`에 대응한다. `BM-DD-P0-01`~`07`은 해당 TC의 필수 경계 조합이므로 별도 수용 기준을 추가하지 않고 기존 AC의 fail/pass 판정을 더 엄격히 구체화한다. [HLD-009](HLD-009-data-driven-workload.md)는 컴포넌트 책임과 흐름, [DDR-009](DDR-009-data-driven-workload.md)는 핵심 설계 결정, [LLD-009](LLD-009-data-driven-workload.md)는 내부 자료·동기화·검증 접점을 명세하며 본 SRS의 활성 ID를 인용한다.

| 후속 단계 | 이관 범위 (본 문서 비포함) |
|:---|:---|
| **Phase 1** | Window, Harmonic 주기, L1/L2 혼합 DAG의 `E2E Feasibility`, 계층별 CPU/slot/예산 간섭 정밀화, Pipeline 갱신 |
| **Phase 2** | `SKIP`, 최초 원인 `DATA_TIMEOUT`, Sink Fallback, writer-pending/활성 commit을 포함한 클래스 공통 복구 상태 초기화 |

이관 범위의 상태 플래그·타이머 훅·복구 상태 기계를 Phase 0에 선행 구현하지 않는다.
