<!--
SPDX-FileCopyrightText: Copyright 2026 LG Electronics Inc.
SPDX-License-Identifier: MIT
-->

# STATUS-008: Event-Driven Workload Support — P1 구현 및 검증 상태

**날짜:** 2026-12-14
**상태:** 수시 갱신 기록, v1.1
**작성:** Human + AI
**상위 문서:** [REQ-008](REQ-008-event-driven-workload-support.md), [SRS-008](SRS-008-event-driven-workload-support.md), [DDR-008](DDR-008-event-driven-workload-support.md)

> 본 문서는 범위가 아니라 상태를 기록한다. 각 항목의 범위(Phase)는 [REQ-008](REQ-008-event-driven-workload-support.md) 0.1절과 [DDR-008](DDR-008-event-driven-workload-support.md) 결정 D-26이 정한다.
> 기준선: `cc3f5ec`의 develop_1.0 (PR #87 병합됨), 그리고 열린 PR #104 (`50cbfd7`)와 PR #105 (`69f4460`). 트리 `6d81e41`은 둘을 모두 담고 있으며 실행 T-5의 트리이다.
> 방법: 코드 읽기와 [Issue #53](https://github.com/eclipse-timpani/timpani26/issues/53)에 보고된 타깃 실행. 타깃(Target) 열이 실행을 가리키지 않는 행은 시험 결과가 아니다.
> 본 문서는 행을 바꾸는 각 PR이 갱신한다.

---

## 요약

- SRS-008 Phase별 개수: P1 57, `P1*` 34, P2 27, 철회 4 (122 ID).
- 122개 ID의 State: 병합됨 60, 일부 32, 미구현 15, 미확인 6, PR #104 4, PR #105 1, n/a (철회) 4. 각 일부 행의 비고(Note)에 빠진 부분이 적혀 있다.
- 열린 P1 격차 (상세는 4절): CPU affinity 검사가 없다; 데몬 시작 시 이전 Event 객체를 닫지 않는다 (FR-N-029, AC-008-15); 예산을 넘은 단독 CBS 태스크는 wake-up당 최대 한 번 throttle된다 (#84, AC-008-03); 워크로드별 DMISS 게이트, late binding, 고장 식별은 열린 PR #104에 있다; Event API를 쓰는 FCW 샘플은 열린 PR #105에 있다. 수용 판정 공식, Pullpiri로 가는 보고의 고장 시각 (DDR-008 D-29), Job 기록, `DETECTED_LATE`와 `LATE_COMPLETION` 플래그, trace 기록은 P2이므로 (SRS-008 1.6절; Job 기록과 `LATE_COMPLETION`은 REQ-008 5.1절) P1 격차로 적지 않는다.
- 알려진 문제: #84 (예산을 넘은 단독 CBS 태스크는 wake-up당 최대 한 번 throttle된다), #86 (TT runnable 계수 누수), #88 (CBS 태스크 뒤에서 멈춘 TT Job, T-2에서 관측).

---

## 1. 범례

| 열 | 값 |
|:--|:--|
| Phase | P1; `P1*` (기본 부분은 P1, 나머지는 P2; 경계는 SRS-008 1.6절); P2; 철회. |
| State | 병합됨 (develop_1.0에, PR #87); PR #104; PR #105 (그 열린 PR에만 있음); 일부 (비고에 빠진 부분이 적혀 있음); 미구현; 미확인 (이 검토에서 확인하지 않음); n/a (철회). `P1*` 행의 State는 P1 부분에 관한 것이다. |
| 위치 | 저장소 루트 기준 파일 경로, 줄 번호 없음. "(PR #104)" 또는 "(PR #105)"는 그 열린 PR에만 있는 파일이라는 뜻이다. |
| 타깃 | 타깃에서 행을 보여 주는 실행 (아래 실행 참조). "-"는 어떤 실행도 보여 주지 않는다는 뜻이다. |

타깃 실행 (Issue #53에 보고됨, 세 장치: x86 RT, Ubuntu를 쓰는 Raspberry Pi 5, Pi OS를 쓰는 Raspberry Pi 5):

| 실행 | 범위 | 판정 |
|:--|:--|:--|
| T-1 | 소스 `1678138`의 Event 핵심: 정상 경우, 마감 놓침, MIT 버스트, 큐 가득 참, 정지; 단위 시험 프로그램 12개 중 12개 통과. | [7507603965](https://github.com/eclipse-timpani/timpani26/issues/53#issuecomment-7507603965) (이전 판정 7505747691) |
| T-2 | #87 head `581bb2e`에 대한 3라운드 P1 실행 검증; 81회 실행. CBS 태스크 뒤의 TT 정지를 찾았다 (issue #88). | [7540824664](https://github.com/eclipse-timpani/timpani26/issues/53#issuecomment-7540824664) |
| T-3 | 후속 트리 `e15c350`의 첫 실행: 잘못된 L2 입력 5개가 사유와 함께 거부됨, 저장된 워크로드 유지, 마지막 시작 후 0.21~0.33 s에 late binding, 고장 줄은 태스크와 노드 시각을 적음. | [7686896750](https://github.com/eclipse-timpani/timpani26/issues/53#issuecomment-7686896750) |
| T-4 | 재실행: TT 없이 Event-Driven 태스크 단독이 테이블 CPU에 배치, 등록, 실행된다; FCW 샘플의 RT 스레드는 write, send, 소켓 호출을 하지 않는다. | [7690852393](https://github.com/eclipse-timpani/timpani26/issues/53#issuecomment-7690852393) |
| T-5 | `6d81e41`에 대한 확인 실행: 단위 시험 프로그램 18개 중 18개; FCW 정상 경우와 초과 경우; BUDGET_EXCEED가 TIMPANI-O에 전달됨; 장치마다 DMISS 보고 1건. | [7696042560](https://github.com/eclipse-timpani/timpani26/issues/53#issuecomment-7696042560) |

어떤 타깃에도 나타나지 않는 항목: 두 번째 보고를 거부하는 워크로드별 DMISS 게이트; NO_CPU와 NON_HARMONIC 거부; 정량 결과 전부 (지연, jitter, 초과 또는 히스토그램 상한).

---

## 2. 요구사항 (SRS-008)

### 2.1 공통 (FR-G)

| ID | Phase | State | 위치 (코드, 시험) | 타깃 | 비고 |
|:--|:--|:--|:--|:--|:--|
| FR-G-001 | P1 | 병합됨 | timpani-o/src, timpani-o/proto, timpani-n/src | - | grep 검토만: 미들웨어 식별자는 없다. |
| FR-G-002 | P1 | 병합됨 | sample-apps/CMakeLists.txt, timpani-n/src/evt_shm_owner.h, timpani-n/tests/test_evt_runtime.cpp | T-1 | 병합된 트리에 `ttsched_evt` 식별자가 없다. |
| FR-G-003 | P1 | 병합됨 | timpani-n/src/bpf/timpani.bpf.c, timpani-n/src/evt_fault_poller.cpp | - | Event 없는 L2 태스크의 실행은 어떤 장치에서도 보이지 않았다. |

### 2.2 TIMPANI-O (FR-O)

| ID | Phase | State | 위치 (코드, 시험) | 타깃 | 비고 |
|:--|:--|:--|:--|:--|:--|
| FR-O-001 | P1 | 병합됨 | timpani-o/proto/schedinfo.proto, timpani-o/src/schedinfo_service.cpp | T-3 | TaskInfo에 MIT 필드가 없다; 태스크 주기가 MIT다 (DDR-008 D-29). 전용 MIT 필드는 P2이다. |
| FR-O-002 | P2 | 미구현 | - | - | 모든 태스크가 하나의 시간 수준을 공유한다. |
| FR-O-003 | P1 | PR #104 | timpani-o/src/schedinfo_service.cpp (PR #104) | T-3 | L2 파라미터 검사(이름, MIT, runtime, deadline)는 PR #104에만 있다. |
| FR-O-004 | P1* | 일부 | timpani-o/src/global_scheduler.h | T-3 | 거부 사유 코드(PARAM_INVALID, UTIL_EXCEEDED, NO_CPU, NON_HARMONIC)는 열린 PR #104에만 있다; T-3은 잘못된 입력 5개가 사유와 함께 거부됨을 보인다. DEADLINE_INFEASIBLE은 P2이다. |
| FR-O-005 | P1 | PR #104 | timpani-o/src/schedinfo_service.cpp | T-3 | develop_1.0에서는 실패한 갱신이 저장된 워크로드를 제거한다. 열린 PR #104는 저장된 워크로드를 되돌려 놓는다; T-3은 거부된 요청 뒤에도 저장된 워크로드가 유지됨을 보인다. |
| FR-O-010 | P1 | 병합됨 | timpani-o/src/schedinfo_service.cpp, timpani-o/src/global_scheduler.cpp | T-4, T-5 | runtime은 CBS 예산에 대응한다; deadline은 기본값으로 주기다. |
| FR-O-011 | P1 | 병합됨 | timpani-o/src/global_scheduler.cpp, timpani-o/src/global_scheduler.h | - | CPU별 이용률 검사는 코드에 있다; 어떤 타깃 실행도 이를 가리키지 않는다. |
| FR-O-012 | P2 | 미구현 | - | - | 윈도우 최댓값이나 B_tt 함수가 없다. |
| FR-O-013 | P1* | PR #104 | timpani-o/src/schedinfo_service.cpp (PR #104) | - | D <= MIT 검사는 열린 PR #104에 있다. 수용 판정 공식과 DEADLINE_INFEASIBLE (P2)은 미구현이다. |
| FR-O-014 | P1 | 일부 | timpani-o/src/global_scheduler.cpp, timpani-o/src/global_scheduler.h (상한은 PR #104) | - | CPU별 검사를 포함한 worst-fit 배치; CPU당 L2 태스크 16개 상한은 PR #104에 있다. |
| FR-O-015 | P1 | 일부 | timpani-o/src/global_scheduler.cpp, timpani-o/src/phase0_runtime.cpp | - | 하이퍼주기는 TT 주기에서만 얻는다; 테이블 값은 타깃에서 읽지 않았다. |
| FR-O-016 | P1* | 병합됨 | timpani-o/src/global_scheduler.cpp, timpani-o/proto/node_control.proto | - | L2 항목은 예산, 주기, 마감, `current_limit`와 함께 `CbsConfig`로 게시된다. 별도의 EVENT_DRIVEN layer와 MIT 필드, CPU 필드 (P2)는 미구현이다; 모든 layer가 TIME_TRIGGERED이다. 테이블 값은 타깃에서 읽지 않았다. |
| FR-O-017 | P2 | 미구현 | - | - | L2만 바뀐 변경이 새 generation을 시작하는지 추적하지 않았다. |
| FR-O-018 | P2 | 미구현 | - | - | L2 변경의 게시 단계를 추적하지 않았다. |
| FR-O-020 | P1 | 병합됨 | timpani-o/src/fault_type_map.h, timpani-o/src/orchestrator_service.cpp | T-1, T-5 | 명시적 고장 유형 맵; 기본값은 UNKNOWN이다. |
| FR-O-021 | P2 | 병합됨 | timpani-o/src/fault_client.cpp, timpani-o/src/fault_client.h | - | 재시도 큐는 1024 항목; 비차단 수신은 확인하지 않았다. |
| FR-O-022 | P1 | 병합됨 | timpani-o/src/global_scheduler.cpp | T-4 | CBS 배치는 노드 설정의 CPU를 쓴다; TT는 필요 없다. |

### 2.3 TIMPANI-N (FR-N)

| ID | Phase | State | 위치 (코드, 시험) | 타깃 | 비고 |
|:--|:--|:--|:--|:--|:--|
| FR-N-001 | P2 | 미확인 | - | - | 증분 diff 로직을 찾지 못했다. |
| FR-N-002 | P1 | 병합됨 | timpani-n/src/bpf_loader.cpp, timpani-n/tests/test_evt_runtime.cpp | T-4 | Event-Driven 태스크가 테이블 CPU에 배치되고 실행된다. |
| FR-N-003 | P1 | 일부 | timpani-n/src/evt_shm_owner.h, timpani-n/src/late_binding.h (PR #104) | T-3 | generation 카운터는 develop_1.0에 있다; 미해결 목록과 재식별은 PR #104에 있다. |
| FR-N-004 | P2 | 일부 | timpani-n/src/evt_shm_owner.h | - | generation은 인스턴스와 바인드 카운터이다; 사라지는 스레드를 검사하지 않는다. |
| FR-N-005 | P1* | 일부 | timpani-n/src/evt_runtime.cpp, timpani-n/src/main.cpp | T-1 | 정지하면 source가 비활성화된다 (T-1); 제거 시 CBS 상태 초기화는 추적하지 않았다. |
| FR-N-006 | P2 | 미확인 | - | - | timer master와 테이블 적용 경로에서 확인하지 않았다. |
| FR-N-025 | P2 | 미확인 | - | - | 확인하지 않았다. |
| FR-N-007 | P1 | 병합됨 | timpani-n/src/task_registry.h, timpani-n/test/test_task_registry.cpp | - | 태스크 식별은 /proc comm과 TID에서 얻는다; 단위 시험만 있다. |
| FR-N-029 | P1* | 일부 | timpani-n/src/evt_shm_owner.cpp, sample-apps/src/timpani_evt_shm_proto.h | T-1 | 활성화, 제거 시와 STOP 시의 닫기, generation 검사는 구현되었다. 미구현 (P1): 이전 객체의 시작 시 처리; 데몬 시작 시 기존 `/timpani_evt` 객체는 무효화, 닫기 sweep, wake-up 없이 unlink된다 (HLD-008과 LLD-008의 다른 점 표). DETECTED_LATE (P2)는 미구현이다. |
| FR-N-033 | P1 | 미구현 | - | - | 두 트리 어디에도 CPU affinity 검사가 없다. |
| FR-N-010 | P1 | 병합됨 | timpani-n/src/replenisher.h, timpani-n/src/replenish_kicker.cpp | - | Replenisher는 SCHED_FIFO 우선순위 98로 실행된다; 어떤 타깃 실행도 이를 가리키지 않는다. |
| FR-N-011 | P1 | 일부 | timpani-n/src/replenisher.h, timpani-n/src/timer_master.cpp | - | replenisher 우선순위 98, timer master 99; heap 금지와 I/O 금지 규칙은 확인하지 않았다. |
| FR-N-027 | P1* | 병합됨 | timpani-n/src/deadline_monitor.h, timpani-n/src/deadline_monitor.cpp | T-1, T-5 | 스캔 스레드가 놓침을 감지하고 각각을 한 번씩 계수한다; 놓침 기록 경로 (P2)는 확인하지 않았다. |
| FR-N-028 | P1 | 일부 | sample-apps/src/timpani_evt_shm_proto.h, timpani-n/src/deadline_monitor.cpp | T-1 | MISSED의 compare-and-swap과 worker 종료 경로는 `timpani_evt_shm_proto.h`에 있다; 네 갈래 검사는 추적하지 않았고, LATE_COMPLETION (P2)은 미구현이다. |
| FR-N-012 | P1* | 일부 | timpani-n/src/evt_fault_poller.cpp, timpani-n/src/dmiss_report_gate.h (PR #104) | T-1, T-5 | T-5에서 장치당 DMISS 보고 1건 (열린 PR #104를 포함하는 `6d81e41`에서 실행); 워크로드별 게이트는 PR #104에 있고 두 번째 보고의 거부는 타깃에서 나타나지 않는다. |
| FR-N-013 | P1 | 병합됨 | timpani-n/src/bpf/timpani.bpf.c, timpani-n/test/test_fault_monitor.cpp | T-5 | BUDGET_EXCEED는 throttle 에피소드당 한 번 발생한다; 전달은 T-5에서 보인다. |
| FR-N-014 | P1 | 병합됨 | timpani-n/src/evt_fault_poller.cpp, sample-apps/src/timpani_evt_shm.h | T-1 | MIT 위반은 윈도우마다 계수되고 보고된다. |
| FR-N-031 | P1* | 병합됨 | timpani-n/src/evt_fault_poller.cpp, timpani-n/src/evt_fault_poller.h | T-1, T-3, T-5 | 계수 경로와 현재 등록 규칙은 구현되었다. 상세 경로, 그 drop 카운트, 플래그 (P2)는 미구현이다. 고장 식별은 FR-N-015이다 (PR #104). |
| FR-N-032 | P1 | 일부 | timpani-n/src/main.cpp | T-4 | Replenisher와 Event 런타임은 테이블과 무관하게 시작한다; 완전한 독립성은 추적하지 않았다. |
| FR-N-015 | P1 | 일부 | timpani-n/src/main.cpp, timpani-n/src/fault_identity.h (PR #104) | T-3 | 태스크 식별은 develop_1.0에 설정되어 있다; 노드 식별과 시각은 PR #104에 들어 있다. 시각은 TIMPANI-N에서 TIMPANI-O로 가는 보고에만 있다; Pullpiri로 가는 보고에는 시각 필드가 없다 (DDR-008 D-29). |
| FR-N-020 | P1* | 병합됨 | sample-apps/src/timpani_evt_shm.h | T-1, T-5 | source별 DMISS·MIT 위반 카운터가 슬롯에 있다; BUDGET_EXCEED는 횟수와 함께 보고된다. 실행 구간별 예산 사용(P2)은 미구현이다. |
| FR-N-021 | P2 | 일부 | sample-apps/src/timpani_evt_shm.h | - | 최악 응답 시간 값만 있다; 히스토그램은 없다. |
| FR-N-022 | P2 | 미구현 | - | - | trace 채널이 없다. |
| FR-N-023 | P2 | 미확인 | - | - | NodeStatus는 timpani-o에 있다; L2 요약 내용은 확인하지 않았다. |
| FR-N-024 | P2 | 일부 | timpani-n/src/timer_master.cpp | - | jitter 통계는 stdout으로 나간다; trace 출력은 없다. |
| FR-N-026 | P1* | 병합됨 | sample-apps/src/timpani_evt_shm.h | T-1 | 누적 카운터는 유지된다; trace 채널의 주기 스냅샷(P2)은 미구현이다. |
| FR-N-030 | P1* | 병합됨 | sample-apps/src/timpani_evt_shm.h, timpani-n/src/evt_shm_owner.h | T-1 | 카운터와 기준값은 유지된다. 읽는 쪽의 `pending` clamp (FR-N-030(d))는 찾지 못했다; 이는 SRS-008 1.6절의 P1 부분에 없다. |

### 2.4 BPF 스케줄러 (FR-B)

| ID | Phase | State | 위치 (코드, 시험) | 타깃 | 비고 |
|:--|:--|:--|:--|:--|:--|
| FR-B-001 | P1 | 병합됨 | timpani-n/src/bpf/job_fsm.h, timpani-n/src/bpf/maps.h | - | Job의 대기 및 활성 상태; 단위 시험만 있다. |
| FR-B-002 | P1 | 병합됨 | timpani-n/src/bpf/job_fsm.h, timpani-n/src/bpf/timpani.bpf.c | - | 단위 시험만 있다. |
| FR-B-003 | P1* | 병합됨 | timpani-n/src/bpf/timpani.bpf.c, timpani-n/src/bpf/job_fsm.h | - | sleep이 구간을 닫는다 (단위 시험만); t_sleep 기록 (P2)은 미구현이다. |
| FR-B-004 | P1 | 병합됨 | timpani-n/src/bpf/timpani.bpf.c, timpani-n/src/bpf/job_fsm.h | - | 구간 경계는 스케줄러 이벤트에서만 온다; 단위 시험만 있다. |
| FR-B-005 | P1 | 병합됨 | timpani-n/src/bpf/job_fsm.h, timpani-n/src/bpf/timpani.bpf.c | - | 단위 시험만 있다. |
| FR-B-006 | 철회 | n/a | - | - | 철회; MIT 고장 유형은 폐기되었고 발생하지 않는다. |
| FR-B-024 | P1* | 병합됨 | timpani-n/src/bpf/timpani.bpf.c | - | BPF는 DMISS나 MIT 판정을 하지 않는다 (FAULT_DMISS는 TT 전용이다); 구간 trace 기록 (P2)은 미구현이다. |
| FR-B-010 | P1 | 일부 | timpani-n/src/bpf/timpani.bpf.c, timpani-n/src/bpf/l2_queue.h | T-4 | CPU별 큐를 쓴다; 서버가 없거나, CPU가 격리되지 않았거나, 그곳으로 옮길 수 없으면 태스크는 전역 큐로 간다. |
| FR-B-011 | P1 | 병합됨 | timpani-n/src/bpf/timpani.bpf.c | - | CPU의 TT 태스크는 CBS 디스패치를 막는다. T-2에서 본 CBS 태스크 뒤의 TT 정지는 issue #88이며 이 게이트의 탓으로 보지 않는다. |
| FR-B-012 | P1* | 병합됨 | timpani-n/src/bpf/job_fsm.h | - | 차지(charge)는 나노초 carry를 쓴다 (단위 시험); 초과 상한은 측정하지 않았다. |
| FR-B-013 | P1 | 일부 | timpani-n/src/bpf/job_fsm.h, timpani-n/src/bpf/timpani.bpf.c | T-5 | 예산 소진 시 throttle은 구현되었다; 단독 CBS 태스크는 wake-up당 최대 한 번 throttle된다 (issue #84; 옵션 `TIMPANI_SCX_ENQ_LAST`는 기본값 OFF). |
| FR-B-014 | P1* | 병합됨 | timpani-n/src/bpf/job_fsm.h, timpani-n/src/bpf/maps.h | - | 보충 규칙은 `CBS_ACT_TOL_US` 50으로 구현되었다; 소비 상한은 측정하지 않았다. |
| FR-B-015 | P1 | 병합됨 | timpani-n/src/bpf/timpani.bpf.c, timpani-n/src/replenish_kicker.cpp | - | throttle된 서버는 윈도우 끝에 승격된다; 단위 시험만 있다. |
| FR-B-016 | P1* | 병합됨 | timpani-n/src/bpf/timpani.bpf.c, timpani-n/src/bpf/job_fsm.h | - | 재큐잉은 태스크를 뒤에 붙인다(FIFO). 선점을 거친 활성화 순서 유지와 EDF 순서(P2)는 미구현이다. |
| FR-B-017 | P1* | 병합됨 | timpani-n/src/bpf/job_fsm.h | - | 조기 활성화는 남은 예산을 유지하고 CARRYOVER를 설정한다; 단위 시험만 있다. |
| FR-B-025 | P1 | 병합됨 | timpani-n/src/bpf/timpani.bpf.c, timpani-n/tests/test_l2_queue.cpp | T-4 | TT 없이 Event-Driven 태스크 단독이 자기 CPU에서 실행된다. |
| FR-B-020 | 철회 | n/a | - | - | 철회; BPF는 DMISS를 발생시키지 않는다. |
| FR-B-021 | 철회 | n/a | - | - | 철회; deadline 감지는 사용자 공간에 있다. |
| FR-B-022 | P1 | 병합됨 | timpani-n/src/bpf/maps.h, timpani-n/src/main.cpp | T-5 | 고장 유형 0과 1은 사용, 2는 폐기, 3과 4는 예약; BUDGET_EXCEED 전달됨 (T-5). |
| FR-B-023 | P1 | 일부 | timpani-n/src/bpf/timpani.bpf.c | - | `fault_drop_count`는 BPF에 유지된다; 사용자 공간 판독기는 찾지 못했다. |

### 2.5 응용 라이브러리 (FR-L)

| ID | Phase | State | 위치 (코드, 시험) | 타깃 | 비고 |
|:--|:--|:--|:--|:--|:--|
| FR-L-001 | P1 | 병합됨 | sample-apps/src/timpani_evt.h, sample-apps/src/libtimpani_evt.c | T-1, T-5 | `libtimpani_evt`가 L2 인터페이스이다; `ttsched_evt` 심볼은 남아 있지 않다. |
| FR-L-002 | P1 | 병합됨 | sample-apps/src/libtimpani_evt.c, sample-apps/src/timpani_evt.h | T-1 | post는 락을 잡지 않는다; T-1에서 accepted는 received와 같다. |
| FR-L-003 | P1 | 일부 | timpani-n/src/main.cpp | - | 연결된 것만이 아니라 모든 CBS 항목의 이름을 모은다. |
| FR-L-004 | P1* | 일부 | sample-apps/src/libtimpani_evt.c | - | post 경로에 heap과 mutex가 없다; wait 경로와 done 경로는 확인하지 않았다. 호출당 비용(P2)은 측정하지 않았다. |
| FR-L-005 | P1 | 병합됨 | sample-apps/src/libtimpani_evt.c, timpani-n/tests/test_evt_shm_owner.cpp | T-1 | 전용 객체 `/timpani_evt`; worker는 E_INACTIVE 후 `timpani_evt_init()`을 다시 호출한다. |
| FR-L-006 | P1 | PR #105 | examples/someip/radar_based_fcw/fcw_consumer.cpp, examples/someip/src/libtimpani_rt.cpp | T-4 | 열린 PR #105: FCW 샘플이 Event API를 쓰고, `libtimpani_rt`는 TT 어댑터로 줄어든다(L2 함수와 자체 SHM 헤더 제거). develop_1.0은 아직 기존 `timpani_rt` API를 쓴다. |
| FR-L-007 | P1 | 병합됨 | sample-apps/src/timpani_evt_shm_proto.h, timpani-n/src/evt_fault_poller.cpp | T-1 | MIT 위반은 도착 시 계수되고 보고된다. |
| FR-L-008 | P1 | 병합됨 | sample-apps/src/timpani_evt.h, sample-apps/src/libtimpani_evt.c | T-1 | 등록 전 post는 inactive를 돌려준다. |
| FR-L-009 | P1 | 병합됨 | sample-apps/src/timpani_evt.h, sample-apps/src/libtimpani_evt.c | T-1 | 큐가 가득 찬 post는 거부되고 계수된다. |
| FR-L-010 | P1 | 병합됨 | sample-apps/src/timpani_evt.h, sample-apps/src/libtimpani_evt.c | T-1 | 정상 경우: accepted는 received와 같다. |
| FR-L-011 | P1 | 병합됨 | sample-apps/src/timpani_evt_shm_proto.h, sample-apps/src/timpani_evt.h | T-1 | 마감 놓침은 한 번만 계수된다 (compare-and-swap); DMISS 보고 1건. |
| FR-L-012 | P1 | 병합됨 | sample-apps/src/timpani_evt_shm.h, timpani-n/src/evt_shm_owner.cpp | - | generation은 인스턴스와 바인드 카운터이다; 단위 시험만 있다. |

### 2.6 인터페이스 (IF-PO, IF-ON, IF-L, IF-V)

| ID | Phase | State | 위치 (코드, 시험) | 타깃 | 비고 |
|:--|:--|:--|:--|:--|:--|
| IF-PO-001 | P2 | 미구현 | - | - | TaskInfo에 MIT 필드가 없다. |
| IF-PO-002 | P2 | 미구현 | - | - | TaskInfo에 시간 클래스 필드가 없다. |
| IF-PO-003 | P2 | 미구현 | - | - | 응답에는 상태만 있다; 사유는 로그에 있다 (T-3). |
| IF-PO-004 | P1 | 병합됨 | timpani-o/proto/schedinfo.proto, timpani-o/proto/node_control.proto | T-1, T-5 | 고장 유형 값은 두 proto 모두에 있다. |
| IF-PO-005 | P1* | 병합됨 | timpani-o/proto/schedinfo.proto | T-3 | `count`는 병합되었다 (필드 7). schedinfo FaultInfo에는 `timestamp_ns`도 플래그도 없으므로 (P2, DDR-008 D-29), P1에서 고장 시각은 Pullpiri에 도달하지 않는다. |
| IF-PO-006 | P1 | 병합됨 | timpani-o/proto/schedinfo.proto | - | 기존 필드를 유지한다. |
| IF-ON-001 | P2 | 미구현 | - | - | 모든 layer가 TIME_TRIGGERED이다; EVENT_DRIVEN은 Phase 0 시험에만 나온다. |
| IF-ON-002 | P2 | 미구현 | - | - | CbsConfig에 MIT 필드가 없다; `period_us`를 MIT로 쓴다. |
| IF-ON-003 | P1* | 병합됨 | timpani-o/proto/node_control.proto, timpani-n/src/main.cpp | - | CbsConfig에 CPU 필드가 없다 (P2); CPU는 파티션 cpuset에서 온다 (DDR-008 D-29). |
| IF-ON-004 | P1* | 일부 | timpani-o/proto/node_control.proto, timpani-n/tests/test_evt_fault_poller.cpp | T-1, T-5 | MIT_VIOLATION과 `count`는 병합되었다; `timestamp_ns`는 PR #104에 들어 있다; 플래그, `job_seq`, `job_gen`은 없다. |
| IF-ON-005 | P2 | 미구현 | - | - | NodeStatus에는 필드 4개가 있다. |
| IF-ON-006 | P2 | 미구현 | - | - | 테이블 버전 이름은 `table_v1`로 고정되어 있다. |
| IF-L-001 | P1 | 병합됨 | timpani-n/src/evt_shm_owner.cpp, sample-apps/src/timpani_evt_shm.h | - | 슬롯 32개; source는 이름으로 첫 빈 슬롯에 고정된다. |
| IF-L-002 | P1 | 일부 | sample-apps/src/timpani_evt_shm.h | - | 슬롯 레이아웃은 DDR-008 D-25와 같고 kind 필드는 없다; 단위 시험의 케이스 대응은 확인하지 않았다. |
| IF-L-003 | P1 | 병합됨 | sample-apps/src/timpani_evt.h | T-1 | 호출과 반환 코드는 DDR-008 D-25와 같다; 단위 시험 프로그램 12개 중 12개 통과 (T-1). |
| IF-L-004 | P1* | 병합됨 | sample-apps/src/timpani_evt_shm.h | - | Event 기록 레이아웃은 구현되었다; 워커의 Job 로그(P2)는 미구현이다. |
| IF-V-001 | P2 | 미구현 | - | - | Job 기록이나 실행 구간 기록이 없다. |
| IF-V-002 | P1* | 병합됨 | sample-apps/src/timpani_evt_shm.h | - | 카운터는 공유 객체에 유지된다; trace 채널이 없으므로 그 런타임 토글(P2)은 미구현이다. |
| IF-V-003 | P1 | 일부 | sample-apps/src/libtimpani_evt.c | - | 라이브러리는 CLOCK_MONOTONIC을 쓴다; BPF와 TIMPANI-N의 시간 원천은 확인하지 않았다. |
| IF-V-004 | P1* | 병합됨 | sample-apps/src/timpani_evt_shm.h, timpani-n/src/evt_fault_poller.cpp | T-1, T-5 | 카운터는 슬롯에 유지되고 읽혀 보고된다; 내보내는 통계 기록(P2)은 미구현이다. |

### 2.7 타이밍과 결정성 (TMG)

| ID | Phase | State | 위치 (코드, 시험) | 타깃 | 비고 |
|:--|:--|:--|:--|:--|:--|
| TMG-001 | P2 | 일부 | timpani-n/src/bpf/timpani.bpf.c | - | 승격 경로는 있다; 실행 구간 히스토그램은 없다. |
| TMG-002 | P2 | 미구현 | - | - | 실행 구간 기록이나 B_tt 비교가 없다. |
| TMG-003 | P1* | 병합됨 | timpani-n/src/replenisher.cpp, timpani-n/src/bpf/timpani.bpf.c | - | 승격 통계는 유지된다; 100 us 상한은 측정하지 않았다. |
| TMG-004 | P1* | 일부 | timpani-n/src/fault_monitor.h, timpani-n/src/main.cpp | T-5 | 에피소드당 BUDGET_EXCEED 1건이 전달된다 (T-5). throttle에는 FR-B-013의 단독 태스크 격차가 있다 (issue #84). 초과 상한 (P2)은 측정하지 않았다. |
| TMG-005 | 철회 | n/a | - | - | 철회. |
| TMG-006 | P1* | 병합됨 | timpani-n/src/fault_monitor.cpp, timpani-n/src/main.cpp | T-5 | TIMPANI-O까지 고장 경로; 지연은 측정하지 않았다. |
| TMG-007 | P1* | PR #104 | timpani-n/src/late_binding.h (PR #104), timpani-n/src/main.cpp | T-3 | late binding은 PR #104에 있다; T-3은 마지막 시작 후 0.21~0.33 s를 측정했다. |
| TMG-008 | P2 | 일부 | timpani-n/src/timer_master.cpp | - | TT jitter 통계는 출력된다; L2가 있는 실행은 보이지 않는다. |
| TMG-009 | P1* | 병합됨 | sample-apps/src/timpani_evt_shm.h, timpani-n/tests/test_timpani_evt_shm.cpp | T-1 | 도착 카운터와 거부 건수는 계수된다; 100,000 post 실행은 보이지 않는다. |
| TMG-010 | P2 | 일부 | timpani-n/src/bpf/schedstat.bpf.c | - | 일반 스케줄러 통계 probe만 있다; L2 CPU 체류 검사는 없다. |
| TMG-011 | P2 | 미확인 | - | - | 확인하지 않았다. |
| TMG-012 | P1 | 병합됨 | timpani-n/src/fault_monitor.h, timpani-n/src/fault_monitor.cpp | T-5 | BUDGET_EXCEED는 에피소드당 한 번; 다른 고장은 항상 보고된다. 폭주 발생률 시험은 없다. |
| TMG-013 | P1* | 일부 | timpani-n/src/replenish_kicker.h, timpani-n/tests/test_replenish_kicker.cpp | - | 제거 후 kick은 구현되었다; 실행 중 추가와 제거는 타깃에서 보이지 않는다. 제거 시 CBS 상태 초기화는 FR-N-005이다 (미추적). |
| TMG-014 | P1* | 병합됨 | timpani-n/src/deadline_monitor.h, timpani-n/src/deadline_monitor.cpp | T-1 | 스캔 주기는 1 ms이다; 2 ms 상한은 측정하지 않았다. |
| TMG-015 | P1* | 병합됨 | timpani-n/src/evt_fault_poller.h | T-1, T-5 | DMISS 보고가 TIMPANI-O에 도달한다. 200 ms 상한 (P2)은 측정하지 않았다. 워크로드당 한 번 게이트는 FR-N-012이다 (PR #104). |
| TMG-016 | P1* | 병합됨 | sample-apps/src/libtimpani_evt.c | - | 도착 시각은 post에서 얻는다; 정량 실행은 없다. |

### 2.8 비기능 (NFR)

| ID | Phase | State | 위치 (코드, 시험) | 타깃 | 비고 |
|:--|:--|:--|:--|:--|:--|
| NFR-001 | P1 | 일부 | sample-apps/src/timpani_evt_shm.h, timpani-n/src/evt_shm_owner.h | - | `/timpani_evt`의 슬롯 32개; TT 슬롯 수와 CPU별 상한은 확인하지 않았다. |
| NFR-002 | P1 | 일부 | sample-apps/src/libtimpani_evt.c, timpani-n/src/deadline_monitor.cpp | T-4 | 라이브러리 호출은 락을 잡지 않는다; FCW 샘플의 쓰기 금지 규칙은 PR #105에 있다 (T-4). |
| NFR-003 | P1* | 병합됨 | sample-apps/src/libttsched.h | - | `libttsched`는 Event 작업으로 바뀌지 않았다; TT jitter 차이는 측정하지 않았다. |
| NFR-004 | P2 | 일부 | timpani-n/src/deadline_monitor.cpp | - | OS별 sleep에 호스트 대체 경로가 있다; 분리는 검토하지 않았다. |
| NFR-005 | P1 | 미확인 | - | - | 확인하지 않았다. |
| NFR-006 | P1 | 일부 | timpani-n/tests/test_job_fsm.cpp, timpani-n/tests/test_deadline_monitor.cpp, timpani-o/tests/test_global_scheduler.cpp | T-1, T-5 | 단위 시험 프로그램 12개 중 12개 (T-1)와 18개 중 18개 (T-5) 통과. |
| NFR-007 | P1 | 일부 | .github/workflows/run-timpani-o-ci.yml, scripts/cpp/test.sh | - | CI는 timpani-o 시험을 실행한다; timpani-n C++ 작업은 찾지 못했다. |

---

## 3. 인수 기준 (REQ-008 5절)

| ID | Phase | P1 부분 표시 | 근거 |
|:--|:--|:--|:--|
| AC-008-01 | P1* | P1 부분에 대해 예, Event 상태와 슬롯 카운터 기준 (evttask): 수락된 각 Event는 한 번 끝나고 거부 건수가 맞는다. 표준 경로는 태스크 단독으로 나타난다. Job 기록 건수와 100,000 post 실행은 P2이다. | T-1, T-4 |
| AC-008-02 | P2 | 아니오. 시간 격리 보장. | 보이지 않음 |
| AC-008-03 | P1* | 일부: throttle과 CARRYOVER는 구현되었다; 단독 CBS 태스크는 wake-up당 최대 한 번 throttle된다 (issue #84). | 단위 시험 |
| AC-008-04 | P1* | 일부: T-5에서 장치당 DMISS 보고 1건 (열린 PR #104를 포함하는 `6d81e41`에서 실행); 두 번째 보고의 거부는 보이지 않는다. | T-1, T-5 |
| AC-008-05 | P2 | 아니오. 정량 지연. | 보이지 않음 |
| AC-008-06 | P1* | CPU별 큐는 있다; 태스크가 배정 CPU에만 머무는지 보인 실행 검사는 없다. | 보이지 않음 |
| AC-008-07 | P1* | P1 부분에 대해 예: MIT 계수와 보고가 보인다. MIT_RELATED (P2)는 미구현이다. | T-1 |
| AC-008-08 | P1* | 일부: develop_1.0에는 CPU별 상한이 있다; 주기와 D <= 주기 검사, NO_CPU, NON_HARMONIC은 PR #104에 있다; 공식 (P2)은 미구현이다. | T-3 |
| AC-008-09 | P1* | 보이지 않음: 재시작 없는 실행 중 추가와 제거는 T-1~T-5에 없다. | 보이지 않음 |
| AC-008-10 | P1* | 일부: late binding은 PR #104에 있다; T-3은 마지막 시작 후 0.21~0.33 s를 보인다. | T-3 |
| AC-008-11 | P1 | 예. 고장 유형 매핑과 에피소드당 한 번의 BUDGET_EXCEED가 코드에 있다; 모의 Pullpiri 로그는 확인하지 않았다. | T-1, T-5 |
| AC-008-12 | P1 | TIMPANI-O, TIMPANI-N, BPF에 대해 예 (grep 검토); libttsched는 확인하지 않았다. | 보이지 않음 (grep 검토만) |
| AC-008-13 | P1* | 타깃에서 보이지 않음; 단위 시험은 있다. $t_{begin}$과 $t_{end}$를 가진 Job 기록 두 건은 P2이다. | 단위 시험 |
| AC-008-14 | P1* | 일부: Job당 한 번의 계수가 보인다 (T-1); 감지와 완료의 경합, 늦은 수집 경우는 타깃에서 보이지 않는다 (단위 시험은 있다). DETECTED_LATE와 LATE_COMPLETION (P2 플래그)은 미구현이다. | T-1, 단위 시험 |
| AC-008-15 | P1 | 단위 시험은 있다; 주입 실행은 보이지 않는다. 재시작 경우는 FR-N-029의 시작 시 처리에 달려 있으며, 이는 미구현이다. | 단위 시험 |
| AC-008-16 | P1* | 보이지 않음: 두 번째 L2 태스크의 거부는 PR #104에 달려 있다; 격리는 측정하지 않았다. | 보이지 않음 |
| AC-008-17 | P1* | 일부: TT 없이 단독인 event-driven 태스크가 테이블 CPU에 배치, 등록되고 실행된다 (T-4); 그 실행의 Event 카운터 (첫 Event의 수락과 종료)는 인용하지 않았다. (a)의 Job 기록과 (b)~(d)의 상한은 P2이다. | T-4 |
| AC-008-18 | P2 | 보이지 않음. | 보이지 않음 |
| AC-008-19 | P1* | 미구현: 코드에 cpuset이나 affinity 오류 경로가 없다. | 보이지 않음 |

---

## 4. P1 미결 항목

아래 행은 P1 부분이 병합되지 않은 P1 또는 `P1*` 행이다.

### 열린 PR에 있음

- PR #104: FR-O-003 (L2 파라미터 검사), FR-O-004 (NO_CPU, NON_HARMONIC), FR-O-005 (갱신이 실패해도 저장된 워크로드 유지), FR-O-013 (D <= MIT 검사), FR-O-014 (CPU당 L2 태스크 16개 상한), FR-N-003과 TMG-007 (late binding), FR-N-012 (워크로드별 DMISS 게이트), FR-N-015 (고장 식별: TIMPANI-O로 가는 보고의 노드와 시각), IF-ON-004 (`timestamp_ns` 채움).
- PR #105: FR-L-006 (Event API를 쓰는 FCW 샘플; RT 스레드에서 쓰기나 전송 없음; `libtimpani_rt`는 TT 어댑터로 축소).

### develop_1.0에서 미구현 또는 일부 구현

- 수명 주기와 감지: FR-N-005와 TMG-013 (제거 시 CBS 상태 초기화 미추적; 실행 중 추가와 제거는 타깃에서 보이지 않음); FR-N-028 (네 갈래 MISSED 검사를 끝에서 끝까지 추적하지 않음); FR-N-029 (이전 Event 객체의 시작 시 처리가 미구현이다: 기존 객체는 무효화, 닫기 sweep, wake-up 없이 unlink된다; 이는 AC-008-15의 재시작 경우이다); FR-N-033 (CPU affinity 검사 미구현); FR-N-032 (독립성 미추적).
- 카운터: IF-V-003 (시간 원천 미확인).
- BPF 스케줄링: FR-B-010 (전역 큐 대체); FR-B-013과 TMG-004 (단독 CBS 태스크, issue #84); FR-B-023 (drop 카운터 미판독).
- 기타: FR-L-004 (wait 경로와 done 경로 미확인); FR-O-015 (테이블 값 타깃 미판독); FR-N-011 (우선순위와 heap 금지 규칙); FR-L-003 (연결된 이름만 쓰는지 미추적); IF-L-002 (케이스 대응 미확인); NFR-001, NFR-002, NFR-005 (미확인), NFR-006, NFR-007.

### 알려진 문제

- #84: 예산을 넘은 단독 CBS 태스크는 wake-up당 최대 한 번 throttle된다; `TIMPANI_SCX_ENQ_LAST`는 기본값 OFF다 (FR-B-013, AC-008-03).
- #86: TT runnable 계수 누수; 검토에서 발견, 미수정 (2절의 행과 연결되지 않음).
- #88: CBS 태스크 뒤에서 멈춘 TT Job, T-2에서 관측; 원인은 Job 안의 쓰기 또는 전송이다 (DDR-008 D-28; FR-B-011).

---

## 5. 개정 이력

| 버전 | 날짜 | 변경 |
|:--|:--|:--|
| v1 | 2026-12-14 | 첫 판. 코드 읽기와 타깃 실행 T-1~T-5로 얻은 각 SRS-008 ID의 State; 인수 기준 상태; 열린 P1 항목. |
| v1.1 | 2026-12-15 | PR #106 검토. 고장 시각은 TIMPANI-O까지만 도달한다 (FR-N-015, IF-PO-005; DDR-008 D-29). Job 기록은 P2이다 (AC-008-01, AC-008-13, AC-008-14, AC-008-17). 이전 Event 객체의 시작 시 처리는 열린 P1 항목이다 (FR-N-029, AC-008-15). `P1*` 행의 State는 그 P1 부분을 따른다 (FR-O-013, FR-O-016, FR-N-030, FR-N-031, IF-PO-005, TMG-004, TMG-013, TMG-015). |
