<!--
SPDX-FileCopyrightText: Copyright 2026 LG Electronics Inc.
SPDX-License-Identifier: MIT
-->

# Phase 0 Runtime Table Update (`REQ-011`) Test Suites

This directory provides the single-entry runner and Python integration suites for Phase 0 (`--runtime-table-update-phase0`). By default, `run_phase0_suite.sh` executes all unit and integration tests together, with optional `--unit` and `--integration` partitioning.

## Test Suite Layout

| Partition | Suite | Code Location |
|:--|:--|:--|
| **Unit Tests** | `timpani-o` & `timpani-n` C++ Unit / Component Suites (195 Phase 0 tests: 190 active + 5 `DISABLED_` bug regressions, plus 6 general `timpani-o` suites) | `timpani-o/tests/test_runtime_table_update.cpp`, `timpani-o/tests/test_recovery_service.cpp`, `timpani-n/tests/test_phase0_{prepare,handover,attempt}.cpp`, `timpani-n/tests/test_bpf_loader.cpp`, `timpani-n/tests/test_libttsched.cpp` |
| **Integration Tests** | Live Target E2E (`REPLACE`, `ADD`, `REMOVE`, `CLEAR`, busy/invalid rejections, 3 rounds) | `timpani-o/tests/test_phase0_e2e.cpp` + `sample-apps/src/sample_apps.c` |
| **Integration Tests** | Pullpiri Black-Box gRPC Suite (`AddSchedInfo`, `EnforceRecoveryPolicy`, EP/BVA/ST/EDGE) | `scripts/tests/phase0/phase0_pullpiri_suite.py` |
| **Integration Tests** | Direct Timpani-N Pre-Activation & Handover Suite (mock `OrchestratorService.NodeStream`) | `scripts/tests/phase0/phase0_node_validation_suite.py` |
| **Integration Tests** | Scalability, Robustness, Continuity & Affinity Isolation Suite | `scripts/tests/phase0/phase0_robustness_suite.py` |

## Build Prerequisites (Target Linux 6.12+ with `sched_ext` & isolated cgroup v2)

```bash
git submodule update --init libbpf

cmake -S timpani-o -B build-o -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTS=ON
cmake --build build-o --parallel "$(nproc)"

cmake -S timpani-n -B build-n -DCMAKE_BUILD_TYPE=Release -DCONFIG_TRACE_BPF=ON -DBUILD_TESTS=ON
cmake --build build-n --target timpani-n \
  test_phase0_prepare test_bpf_loader test_libttsched \
  test_phase0_handover test_phase0_attempt --parallel "$(nproc)"

cmake -S sample-apps -B build-apps -DCMAKE_BUILD_TYPE=Release
cmake --build build-apps --parallel "$(nproc)"
```

## Run

```bash
# Default: run all unit and integration tests (requires root and /sys/fs/cgroup/rt-isolated)
sudo ./scripts/tests/phase0/run_phase0_suite.sh

# Optional partition: unit tests only (no root required)
./scripts/tests/phase0/run_phase0_suite.sh --unit

# Optional partition: integration tests only (requires root and /sys/fs/cgroup/rt-isolated)
sudo ./scripts/tests/phase0/run_phase0_suite.sh --integration
```

Specification and execution report:
- [doc/test/TC-011-phase0-runtime-table-update.md](../../../doc/test/TC-011-phase0-runtime-table-update.md)
