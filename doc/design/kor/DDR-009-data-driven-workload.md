<!--
SPDX-FileCopyrightText: Copyright 2026 LG Electronics Inc.
SPDX-License-Identifier: MIT
-->

# DDR-009: Data-Driven Workload — Phase 0 설계 결정 기록

**작성일:** 2026-10-27
**최종 수정:** 2026-12-09 (009 별도-SHM 재기준)
**상태:** Phase 0 설계 승인 (2026-12-02) — Project Leader가 `OI-DD-01`/`03`, 008 field-allocation 기준과 Phase 0 범위를 승인함; 독립 009 SHM 설계는 기존 011 extension 결정을 대체하므로 별도 PL 재승인이 필요하다.  구현 및 타깃 검증은 미완료.
**상위 기준:** [REQ-009](REQ-009-data-driven-workload.md) §1.5, §7.1, §9, [SRS-009](SRS-009-data-driven-workload.md)
**연계 설계:** [HLD-009](HLD-009-data-driven-workload.md), [LLD-009](LLD-009-data-driven-workload.md), [DDR-011](DDR-011-runtime-table-update.md)

---

## 1. 결정 범위 및 전제

단일 노드·고정 `Epoch`/`Hyperperiod`의 Phase 0 기본 Data-Driven 체인을 대상으로 한다. Task의 실행 계층은 입력 `TemporalClass`에 따라 L1 TT 또는 L2 CBS로 유지하며, DAG의 Source/Successor 역할로 결정하지 않는다.

| 전제 | 본 DDR과의 관계 |
|:---|:---|
| DAG 역할과 실행 계층은 독립 | `Source`/`Successor`는 공통 DAG 메타로만 표현한다. TT/CBS 스케줄링 표현은 기존 방식대로 유지한다 |
| O 생성 전담 / N 비재계산 | O는 DAG 검증과 TT/CBS 배치 모두 수행하고, N은 수신한 표현과 공통 ready 상태만 집행한다 |
| RT 경로 규율 | SHM 원자 연산과 계층별 adapter는 할당·블로킹·gRPC 없이 동작한다 |
| 011 안정 SHM 게시 | 공통 Pipeline 상태는 안정 세대에서만 갱신하고 제어 wake와 Data-Ready를 구분한다 |

---

## 2. D-DD-P0-01 (결정 9A) — 011과 독립된 `/timpani_data` + `futex` 및 `scx_timpani` 재사용

- **결정**:
  - `Data-Ready` 그래프 상태는 008과 같은 object 분리 원칙에 따라 Timpani-N 소유의
    별도 009 POSIX SHM object(작업명 `/timpani_data`)에 둔다. 011
    `struct timpani_ttsched_shm`의 1296 B layout, offset, magic, `version = 2U`,
    `tasks[]`/`releases[]`, publication protocol은 변경하지 않는다.
  - 009 object는 독립 `magic`, `abi_version`, `abi_size`, `instance_id`,
    `publication_generation`, `schedule_generation`, capacity/count와
    `pipeline[]`를 가진다. Source는 64-bit `ready_state`를 `{FREE, PUBLISHED,
    CLAIMED}` CAS로, Successor는 predecessor mask + ready sequence를 단일 CAS로
    갱신한다. 009 `dispatch_counter`만 futex wait/wake word다.
  - 009 Task는 hash key와 활성 011 schedule generation에 결속된다. 011/009 object의
    generation pair가 일치하지 않으면 009 wait/signal/release는 `ESTALE`로
    fail-closed한다.
  - L1 execution permission은 011 TT slot, L2 execution permission은 기존 CBS CPU/
    budget/Gap gate가 계속 소유한다. 009는 이 gate를 우회하지 않으며, 011 release
    deadline 사본을 009 object에 복제하지 않는다.
  - publication order는 **011 stable publish → 009 valid publish → Pipeline role
    enable**로 고정한다. 011-only ordinary TT는 011 구간에서 기존 동작을 유지하되,
    Pipeline Task는 pair validation 완료 전 실행되지 않는다.
- **이유**:
  1. 008처럼 feature별 object ownership을 분리하면 ABI, version, ACL, restart,
     retirement이 서로 독립되고 011 legacy client 회귀 면적이 줄어든다.
  2. 두 POSIX SHM object는 단일 원자 transaction으로 교체할 수 없으므로 generation
     binding과 ordered publication이 extension ABI보다 명시적이고 검증하기 쉽다.
  3. Data-Ready는 TT/CBS gate 앞의 논리 조건이며 별도 scheduler나 DSQ를 대체하지 않는다.
- **조건**: Phase 0 구현 전에 009 object 이름/API namespace, header layout,
  permission, instance/publication/schedule generation, pair publication/retire,
  mismatch errno, source late-attach, exact ABI size를 별도 PL 승인한다. 011
  `/timpani_ttsched` layout이나 011 public API를 009 때문에 변경하지 않는다.
- **권한 경계**: `/timpani_data` `O_RDWR`는 008 `/timpani_evt`와 011
  `/timpani_ttsched` write 권한을 부여하지 않는다. Source writer와 reader ACL은
  object별로 분리한다. 동일 writer group의 악의적 corruption isolation은 별도 과제다.
- **비채택**: 011 prefix 뒤 009 extension 추가, 3,640 B combined ABI, 008 SHM v2와의
  physical ABI 통합, 009 release/deadline의 011 사본 저장, BPF에서 DAG 계산.
- **추적**: `REQ-DD-P0-F-006`, `F-007`, `N-001`, `N-002`, `N-004`; `OI-DD-02`.

---

## 3. D-DD-P0-02 (결정 9B) — `ready_state` 선행 비트 + ready sequence의 단일 CAS 갱신

- **결정**:
  - Successor의 각 직속 선행에는 서로 다른 bit를 정확히 하나씩 배정한다. 전체 incoming-edge OR-union은 해당 Successor의 `required_mask`와 같고 incoming-edge 수는 `popcount(required_mask)`이며 zero mask에는 incoming edge가 없다. O는 이 인코딩을 결정적으로 생성하고 N은 bit alias, 누락 required bit, 여분 incoming bit가 있으면 게시 전에 거절한다.
  - `signal_ready(job_token)`는 어떤 destination도 변경하기 전에 호출자 토큰 소유권을 강제한다: Source는 `CLAIMED(job_token)`를 검증하고(`PUBLISHED`→`EAGAIN`, 기타→`ESTALE`), 중간 Successor(`required_mask != 0 && num_out_edges > 0`)는 `job_token`이 직전 성공적인 `ttsched_wait_data()`에서 소비한 토큰과 일치하며 실제 dispatch되었는지 검증한다(`!g_has_consumed_token`→`EAGAIN`, `job_token != g_consumed_token || !counter_ahead(src->dispatch_counter, job_token)`→`ESTALE`, 미수신·미래 토큰을 첫 fan-out 변경 전에 거절; Sink `num_out_edges == 0`은 검증 후 no-op `0` 유지). 이후 `job_token == ready_sequence`이고 해당 선행 비트가 미설정일 때만 destination을 변경한다. 중복 `ttsched_release_source(k)` 또는 유효한 `CLAIMED`·소비-토큰 Successor 상태에서 이미 설정된 활성 선행 비트의 중복 신호는 `EALREADY`를 반환하고, 이미 `CLAIMED(k) -> FREE(k)`로 완료된 Source의 반복 `signal_ready(k)`나 낡은·미래 token은 `ESTALE`을 반환하며 둘 다 상태를 바꾸지 않는다.
  - Source는 첫 destination CAS 전에 전체 outgoing-edge plan을 검증·preflight한다. edge 수, index, self/중복 destination, required-bit 소속, trigger mode, execution model, 각 destination의 token/중복 상태를 확인하며 preflight 실패는 전체 fan-out에 mutation이 없다. 이 보장은 첫 CAS 이전의 validation atomicity이며, 여러 destination CAS 사이의 process crash를 rollback하는 transaction은 아니다. 한 Source만으로는 다른 선행까지 포함한 global union을 증명할 수 없으므로 runtime preflight는 게시 시 global bijection 검사를 신뢰한다. CAS 재시도 중 동시 동일 호출이 bit/sequence를 먼저 완료하면 늦은 실패가 아니라 수렴 완료로 본다.
  - 첫 destination CAS 이후 Source process가 종료되면 일부 destination bit만 남을 수 있다. Phase 0은 이 상황을 성공으로 복구하지 않으며 해당 chain run을 실패·시험 전제 이탈로 기록한다. crash 중 commit marker, idempotent retry, quarantine은 Phase 2 recovery 계약에서 결정한다.
  - `ALL` CAS는 `ready_state`의 ready mask를 0으로 만들고 활성 token/ready sequence를 1 증가시키는 단일 lock-free 64비트 CAS다. CAS 실패 때마다 token과 bit 검사를 반복한다. 모든 outgoing-edge CAS가 끝난 뒤 CBS `dispatch_counter` 갱신/futex wake를 수행하며 이 연산들은 publication guard 안에서 게시 세대 전환과 직렬화한다.
  - `ttsched_init()`은 엄격한 Phase 0 attach admission을 적용한다. 009 `/timpani_data`가 아직 미게시이거나 011/009 pair binding이 없고 슬롯이 없는 정상 기동 경로에서는 `g_attached_before_publish = 1`을 기록해 최초 유효 세대 진입 시 cursor `0`에서 시작한다(`/proc` 선행 기동 순서와 정합). 이미 안정 pair-published된 009 object 부착은 미활성(`dispatch_counter == 0 && ready_state == 0`, Source `HAS_TOKEN == 0`) 상태에서만 허용하며, 활성 세대 late attach는 Phase 0에서 `ENOTSUP`으로 거절한다(chain-level resync는 Phase 1/2 이관). `ttsched_wait_data()`는 **FIFO 순차 소비(`token = g_last_dispatch_counter++`)**하며 `cur - token > 1U`는 명시적 Phase 0 전제 이탈/fail-stop 진단으로 판정한다. L1 Successor 대상 `signal_ready()` preflight는 `counter_ahead(ready_sequence, dispatch_counter)`이면 `EOVERFLOW`로 거절한다(terminal `O_RDONLY` consumer의 read-only 계약과 중간 Producer의 `O_RDWR` write capability를 모두 깨지 않는 `pending <= 1` 강제). CBS adapter는 같은 guard 안에서 `dispatch_counter`를 증가시키고, TT adapter는 `Timer Master`(`Phase0RtPort::fire()`)가 허용 slot에서 pending ready가 있을 때만 증가시킨다. cooperative 실행에서 같은 token을 두 번 dispatch하지 않는다.
- **이유**:
  - mask 자체에는 주기 신원이 없다. 선행 비트를 반복 OR하면 cycle `N`은 유지하면서 다른 선행의 cycle `N+1` 신호가 나중에 도착해 서로 다른 payload를 섞은 `ALL`이 만들어질 수 있다.
  - 정확 token 일치와 중복 비트 거절은 SHM 필드 추가 없이 논리 instance를 구분한다. mask reset과 sequence 증가를 한 CAS에 넣어 중간 상태의 관측을 차단한다. `dispatch_counter`가 유일한 wake word이므로 ready만 충족된 L1 Task를 TT slot 전에 깨우지 않는다.
  - 세대 확인 후 CAS만으로는 게시-소비 TOCTOU를 막지 못하므로 guard로 전체 commit을 직렬화한다.
  - edge를 검증하자마자 변경하면 뒤쪽 edge 오류 시 앞쪽 Successor에 부분 알림이 남는다. 전체 plan 사전검증과 wake 지연은 **validation/preflight 실패로 인한** 부분 fan-out을 막고 edge별 CAS가 동시 선행 갱신은 계속 처리하게 한다. 이는 process crash atomicity를 뜻하지 않는다.
  - Phase 1/2 Window·SKIP 상태 기계는 미리 구현하지 않는다.
- **비채택**: edge별 검증과 변경을 한 번에 하는 방식, token 없는 선행 비트 OR, incoming 선행 간 bit alias, 대응 edge 없는 required-mask bit, 단순 잔여 카운터 감소, Phase 0에서의 `Timer Master` 주기 경계 상태 리셋 개입.
- **추적**: `REQ-DD-P0-F-005`, `REQ-DD-P0-N-001`.

---

## 4. D-DD-P0-03 — 실행 계층 독립 DAG 및 TT/CBS 실행 어댑터

- **결정**:
  - `SchedInfo.temporal_class`는 workload 기본값으로 유지한다. `TaskInfo.temporal_class`는 `optional`이며 Task 값이 있으면 이를 사용하고 필드가 없을 때만 workload 기본값을 상속한다. 따라서 명시적 `TEMPORAL_PERIODIC = 0`은 L1을 선택한다. 이 presence 기반 규칙은 008 P2 placeholder `0 = inherit`를 대체하며 의미 변경 채택은 `CON-DD-05` 승인 대상이다. DAG 역할로 계층을 추론하지 않는다. workload는 생명주기·기본 분류를 묶고 Task override는 각 Task의 TT/CBS 실행 계층을 정하는 009 확장이다.
  - 선행은 `TaskReference(workload_id, task_id)`로 전달한다. 빈 `workload_id`는 현재 workload를 뜻하며 Phase 0에는 같은 workload 내부 참조만 허용한다. `predecessors`와 `trigger_mode=ALL`은 실행 계층을 결정하지 않는다.
  - O는 resolved class에 따라 기존 `TtSlot` 또는 `CbsConfig`를 생성한다. 공통 DAG 메타는 실행 표현과 분리해 `PipelineTaskKey(workload_id_hash, task_id_hash)` 쌍으로 O→N에 전달한다. `node_control.proto`의 기존 `ExecutionModel.DATA_FLOW = 2`는 와이어 호환 보존을 위해 enum에 유지하되 Phase 0에서는 미사용(O 미발행, N 수신 시 `EINVAL` 거절)으로 고정한다.
  - Source도 L1 TT 또는 L2 CBS일 수 있다. L1 Source는 `Timer Master`가 `start()` 시점에 모든 CPU 스레드가 공유하는 단일 `base_cycle_start`를 확정하고 ordinal 상태를 반복 TT occurrence `slot_idx`가 아니라 논리 SHM Task index별로 보관한다. 따라서 `period < H`인 Task의 모든 발화가 같은 `k = 0, 1, 2, ...` stream을 진행한 뒤 기존 `tasks[i].counter` wake를 수행한다. L2 CBS Source는 `Timpani-N`에 별도 L2 release 데몬/IPC를 신설하지 않고, `O_RDWR`(`timpani-pub`) 권한의 이벤트 어댑터/시험 생성기가 `ttsched_release_source(task_name, k)`(`execution_model == TIMPANI_EXEC_CBS` 강제 검증)로 `k`를 stamp한 뒤 기존 이벤트 경로로 Task를 깨운다. 두 Source 모두 활성화 직후 `ttsched_current_job_token(&token)`으로 stamp된 `k`를 고정하고 완료 시 동일 `ttsched_signal_ready(k)` API를 호출한다.
  - `origin_epoch_ns`와 `hyperperiod_us`는 게시 전 검증되는 schedule/diagnostic 메타데이터이며 `job_token` 산출 원천이 아니다. Source token authority는 L1의 `Timer Master`와 L2의 `ttsched_release_source()` 호출 주체다.
  - `Phase0RtPort::fire()`의 경량 `tm_pipeline_commit_enter()` commit 안에서 L1 Timer Master는 Source `ready_state`를 64비트 CAS(`FREE -> PUBLISHED(k)`)로 전이하고 `src_ordinal[shm_idx]++`, `update_current_slot()`, `ttsched_shm_publish_release()`(`releases[]` deadline 보존 및 `tasks[i].counter` release-store), `tasks[i].counter` futex wake를 수행하며 획득 성공 시에만 `pipeline_commit_exit()`로 해제한다. Source 슬롯이 아직 `PUBLISHED`/`CLAIMED`이면 덮어쓰지 않고 overrun/backlog 전제 이탈을 기록하며 해당 주기 stamp를 생략한다. 획득 실패 시 caller release와 wake를 모두 생략한다. `ttsched_init()` 이후 첫 `ttsched_wait_next_period()` 호출 전에 첫 release(`PUBLISHED(0)`, `tasks[i].counter: 0 -> 1`)가 먼저 발생해 L1 Source가 영구 교착(stall)에 빠지는 것을 막기 위해, `ttsched_wait_next_period()`는 기존 공개 시그니처와 일반 비-Pipeline TT 경로를 그대로 유지하되 L1 Pipeline Source에는 **영구 커서 기반 release-aware 대기 프로토콜**(`ttsched_init()`에서 초기화·pre-activation 바인딩되는 `g_last_task_counter`/`g_task_counter_synced`, `counter_ahead(cur, g_last_task_counter)`·`gap == 1U`·`PUBLISHED` 상태·`releases[idx]` deadline 검증 후 `g_last_task_counter` 진행, 그리고 retired 객체의 영구 보존 `tasks[i].counter += 1` control kick과 결합한 무-timeout `FUTEX_WAIT(&tasks[idx].counter, cur, NULL)`)을 적용한다.
  - Payload는 애플리케이션 소유이며 `Data-Ready`는 payload 전송 및 payload byte 무결성 보증이 아니다. Producer는 payload publish 후 `signal_ready(k)`를 호출하고 ready/CAS 및 dispatch release-acquire 순서가 visibility edge가 된다. payload generation/overwrite 검증은 시스템 수용 기준(`AC-DD-P0-01`)이 아니라 PoC 애플리케이션 전제 진단(`BM-DD-P0-04`)으로 분리한다.
  - Successor의 `ALL`은 ready sequence만 만든다. 실제 dispatch gate는 계층별로 연다.
    - **L1 TT adapter (`Phase0RtPort::fire()`):** 011 scheduled slot 시각에 011/009 pair guard를 얻고 009 `ready_sequence > dispatch_counter` pending을 확인한다. 성공 + pending이면 011 `update_current_slot()`과 `ttsched_shm_publish_release(tt_shm, ...)`로 release/deadline을 기존 011 object에 게시한 뒤, 009 `pipeline[idx].dispatch_counter`만 release-store하고 009 futex를 wake한다. 009가 011 `releases[]` 사본을 저장하지 않으며, pair mismatch·011 publish 실패 시 009 dispatch increment는 `0`회다. pending=false이면 011 release와 009 wake 없이 guard를 해제한다.
    - **L2 CBS adapter:** Source 호출의 모든 outgoing-edge CAS가 완료된 뒤 `ALL` destination의 `dispatch_counter`를 1 증가시키고 futex wake한다. 실제 CPU dispatch는 wake된 Task가 Runnable이 된 뒤 기존 `scx_timpani` CBS DSQ·budget·Gap gate가 결정한다. Phase 0에서 동일 L2 Task가 `008` Event 큐(`ttsched_evt_wait()`)와 `009` `ttsched_wait_data()`를 혼용하는 것을 금지하며(`(event_seq, job_token)` 1:1 통합은 Phase 1), 008 PR #87 기준을 반영한다: 008 Event-only `DeadlineMonitor`는 009 chain/TT deadline을 감시하지 않으며, BPF/CBS 쪽은 `BUDGET_EXCEED`와 entry validation(`budget_us > 0`, `period_us > 0`)을 유지한다. 공통 TT/EVT/DAG monitor는 #59, #84/#53 isolation risk는 008 disposition에 종속된다.
  - N은 DAG나 스케줄 가능성을 다시 계산하지 않고 수신한 metadata와 계층별 gate만 적용한다. BPF에 Data-Ready 의존성 계산이나 별도 Data-Driven DSQ를 추가하지 않는다.
- **이유**: ready와 실제 실행 허가를 분리하면 L1의 조기 wake를 막으면서 L2의 기존 CBS admission·budget·Gap 경로를 그대로 재사용할 수 있다. Timer Master가 TT slot을 소유하고 BPF가 runnable Task의 CBS 집행을 소유하므로 책임 중복이 없다.
- **비채택**: `predecessors` 유무로 Task class를 추론하는 방식, 모든 Successor를 CBS/TT 중 하나로 강제하는 방식, L1 Successor를 기존 `tasks[i].counter`로 조기 wake하는 방식, L2 Successor에 별도 Data-Driven DSQ를 만드는 방식.
- **Phase 0 시험 전제**: 정상 시험은 L1 Successor의 `ALL` ready가 해당 TT slot 전에 1회 충족되는 경우다. slot에 ready가 없으면 wake `0`; slot 후 도착한 ready는 다음 TT slot까지 pending으로 유지한다. pending이 2개 이상인 backlog는 Phase 0 정상 수용 조건이 아니다. cross-workload 참조, `Activation Window`, slot miss 만료, `SKIP`은 Phase 1/2로 이관한다.
- **추적**: `REQ-DD-P0-F-001`..`F-004`, `F-007`, `N-003` (상위 `REQ-DD-001`..`009`, `013`); `OI-DD-01`, `OI-DD-03` *(Phase 1 이관: `OI-DD-05`)*.

---

## 5. D-DD-P0-04 — 011 안정 게시 준수 + 독립 009 object publication/retirement

- **결정**:
  - 기존 011 client는 `void ttsched_init(void)`와 `ttsched_wait_next_period()`를
    `/timpani_ttsched`에만 사용한다. 009 API는 011 mapping과 독립된 009 mapping/TLS
    cursor를 열고 정리한다. 009 object 미존재·skew가 011-only client를 깨지 않는다.
  - 각 009 RT call은 011 stable generation과 009 `schedule_generation` pair, 009
    object magic/ABI/instance/even publication generation을 원자적으로 확인한다.
  - publication order는 **011 stable → 009 valid → Pipeline role enable**이다. 009
    object `publication_guard`는 009 Source/Successor commit과 object publication만
    직렬화하며 011 `tt_handover_gate`/BPF bank handover를 대체하지 않는다.
  - active commit drain 후 Safe Abandonment는 009 magic과 publication generation을
    invalidate하고 009 dispatch counter를 kick한 뒤 `/timpani_data`만 unlink한다.
    011 `tasks[i].counter`는 이 절차에서 증가시키지 않는다.
  - `ttsched_wait_data()`는 009 object에 쓰지 않는 read-only seqlock이며, 009
    `dispatch_counter`만 futex wait/wake word로 사용한다. 011 release/deadline은 011
    mapping에서 읽는다.
  - 011 generation이 009 binding보다 새로 바뀌면 Pipeline Task 실행·signal·wait는
    전부 `0`회이고 `ESTALE`이다. 009 object가 invalid여도 non-Pipeline TT는 기존
    011 path로 유지된다.
  - Phase 0 runtime Pipeline update는 계속 거절한다. live 009 handover,
    wake_epoch/non-resetting sequence, recovery owner reclaim은 Phase 1/2다.
- **비채택**: 011 `pipeline_header` extension, 011/009 combined generation,
  009 writer의 011 object update, 009 retire에서 011 task counter kick,
  old/new object auto-adoption.
- **시험**: 011-only 784/1296 B client 회귀 `0`, 009 exact ABI mismatch `ENOTSUP/INVAL`,
  generation mismatch stale 실행 `0`, 011/009 중간 publication execution `0`,
  009 restart/late attach, ACL separation, old-object wake leak `0`.
- **추적**: `REQ-DD-P0-F-004`..`F-008`, `REQ-DD-015`; `OI-DD-02`, `OI-DD-03`.

---

## 6. D-DD-P0-05 — 실행 계층별 배치 정책 유지

- **Phase 0 결정**: DAG 역할은 CPU/slot 계층을 강제하지 않는다. L1 Task는 기존 TT slot 배치, L2 Task는 기존 CBS admission/CPU 배치를 따른다. L1/L2 어느 쪽에도 `Source/Successor`라는 이유로 별도 계층이나 CPU 규칙을 만들지 않는다. 단, Phase 0의 `L1 → L1` 슬롯 배치에서는 `period < H` 반복 발화에서도 동일 주기 내 선행 완료(`ASM-DD-03`)가 깨지지 않도록 정렬 키 `(topo_rank, deadline_us, workload_id, task_id)`와 매칭 occurrence `k`별 선행 하한 `min_start(k) = max(frame_start(k), max_placed_l1_pred_end(k))`(`offset(succ, k) >= offset(pred, k) + duration(pred, k)`)을 적용한다(비-DAG 태스크는 `topo_rank == 0`으로 기존 DM 정렬과 동일). CBS-only 파이프라인에서는 CBS 주기 LCM으로 `hyperperiod_us > 0`을 보장한다.
- **CBS 보강 가능성**: 기존 CBS worst-fit 정책으로 저부하 CPU를 선택할 수 있으나 이는 CBS 배치 정책이며 모든 Successor에 적용하는 Data-Driven 규칙은 아니다.
- **Phase 1**: 혼합 DAG의 E2E 분석에 계층별 slot/Window/Gap, TT 선점, CBS 간섭을 포함한다.
- **Phase 2**: 실행 중 자동 마이그레이션은 하지 않는다. CPU/slot 변경은 O의 새 테이블 적용에서만 수행한다.
- **추적**: `REQ-DD-P0-F-002`, `F-007`, `N-003` (상위 `REQ-DD-008`, `REQ-DD-009`), `AC-DD-P0-05`; `OI-DD-03` *(Phase 1 이관: `AC-DD-01`, `OI-DD-05`)*.

---

## 7. 이관 및 설계 검토 게이트

- **Phase 1**: `Activation Window`, Harmonic 주기, L1/L2 혼합 DAG `E2E` 분석, 정상 갱신, SHM 버전 관리.
- **Phase 2**: `SKIP`, 최초 원인 `DATA_TIMEOUT`, Sink Fallback, 계층 공통 복구 상태 초기화.
- **Phase 0 검토 게이트**:
  1. Project Leader가 2026-12-02에 `OI-DD-01`, `OI-DD-02`, `OI-DD-03` Phase 0
     설계를 승인함; 코드 병합 전 구현 및 타깃 검증 시험 통과 필수
  2. Source/Successor와 L1/L2를 독립적으로 표현해 별도 009 SHM 그래프에 연결
  3. L1 Successor가 TT gate, L2 Successor가 CBS gate를 준수
  4. TT→TT, TT→CBS, CBS→TT, CBS→CBS 최소 조합 검증
  5. 중복·낡은·미래 token 거절 시 ready/dispatch 상태 불변 및 cycle 혼합 실행 `0`건 검증
  6. O→N End-to-End 및 기존 TT/CBS 회귀 확인
