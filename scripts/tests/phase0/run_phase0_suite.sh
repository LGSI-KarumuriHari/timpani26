#!/usr/bin/env bash
# SPDX-FileCopyrightText: Copyright 2026 LG Electronics Inc.
# SPDX-License-Identifier: MIT
#
# Runner for REQ-011 Phase 0 Runtime Table Update test suites.
# Default behavior executes all unit and integration tests in one run.
# Optional split: --suite unit | --suite integration | --suite all (default).
# Integration tests require root / CAP_BPF and isolated cgroup v2 (/sys/fs/cgroup/rt-isolated).
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"

SUITE="all"
BUILD_O="${BUILD_O:-$REPO_ROOT/build-o}"
BUILD_N="${BUILD_N:-$REPO_ROOT/build-n}"
BUILD_APPS="${BUILD_APPS:-$REPO_ROOT/build-apps}"
PYTHON_BIN="${PYTHON_BIN:-$REPO_ROOT/scripts/.venv/bin/python}"
CGROUP_PROCS="${CGROUP_PROCS:-/sys/fs/cgroup/rt-isolated/cgroup.procs}"
LOG_DIR="${LOG_DIR:-$REPO_ROOT/qa_logs}"
STUBS_DIR="${STUBS_DIR:-$LOG_DIR/stubs}"
NODE_CONFIG="${NODE_CONFIG:-$REPO_ROOT/timpani-o/examples/phase0_node_two_cpu.yaml}"
NODE_ID="${NODE_ID:-node1}"

while [[ $# -gt 0 ]]; do
  case "$1" in
    --suite) SUITE="$2"; shift 2 ;;
    --unit) SUITE="unit"; shift ;;
    --integration) SUITE="integration"; shift ;;
    --build-o) BUILD_O="$2"; shift 2 ;;
    --build-n) BUILD_N="$2"; shift 2 ;;
    --build-apps) BUILD_APPS="$2"; shift 2 ;;
    --python) PYTHON_BIN="$2"; shift 2 ;;
    --log-dir) LOG_DIR="$2"; STUBS_DIR="$LOG_DIR/stubs"; shift 2 ;;
    --node-config) NODE_CONFIG="$2"; shift 2 ;;
    -h|--help)
      echo "Usage: $0 [--suite all|unit|integration] [--unit] [--integration] [--build-o DIR] [--build-n DIR] [--build-apps DIR] [--python BIN] [--log-dir DIR] [--node-config YAML]"
      exit 0 ;;
    *) echo "Unknown arg: $1" >&2; exit 2 ;;
  esac
done

mkdir -p "$LOG_DIR" "$STUBS_DIR"

ensure_stubs() {
  if [[ ! -f "$STUBS_DIR/node_control_pb2_grpc.py" || ! -f "$STUBS_DIR/schedinfo_pb2_grpc.py" ]]; then
    local plugin
    plugin="$(command -v grpc_python_plugin || true)"
    if [[ -n "$plugin" ]] && command -v protoc >/dev/null 2>&1; then
      protoc -I"$REPO_ROOT/timpani-o/proto" \
        --python_out="$STUBS_DIR" --grpc_out="$STUBS_DIR" \
        --plugin="protoc-gen-grpc=$plugin" \
        "$REPO_ROOT/timpani-o/proto/schedinfo.proto" \
        "$REPO_ROOT/timpani-o/proto/node_control.proto"
    else
      "$PYTHON_BIN" -m grpc_tools.protoc -I"$REPO_ROOT/timpani-o/proto" \
        --python_out="$STUBS_DIR" --grpc_python_out="$STUBS_DIR" \
        "$REPO_ROOT/timpani-o/proto/schedinfo.proto" \
        "$REPO_ROOT/timpani-o/proto/node_control.proto"
    fi
  fi
}

ACTIVE_PIDS=()

kill_pids() {
  for p in "$@"; do kill -TERM "$p" 2>/dev/null || true; done
  if [[ $# -gt 0 ]]; then
    sleep 1
    for p in "$@"; do kill -KILL "$p" 2>/dev/null || true; done
  fi
}

cleanup_active() {
  if [[ ${#ACTIVE_PIDS[@]} -gt 0 ]]; then
    kill_pids "${ACTIVE_PIDS[@]}"
    ACTIVE_PIDS=()
  fi
}

trap cleanup_active EXIT INT TERM

run_unit_tests() {
  echo "=== UNIT TESTS: timpani-o & timpani-n Phase 0 Suites ==="
  ctest --test-dir "$BUILD_O" -LE target_e2e --output-on-failure
  ctest --test-dir "$BUILD_N" \
    -R '^(Phase0PrepareTest|BpfLoaderBankTest|TtschedShmTest|Phase0HandoverTest|Phase0AttemptTest)$' \
    --output-on-failure
}

run_integration_e2e() {
  echo "=== INTEGRATION [1/4]: Live Target E2E (test_phase0_e2e) ==="
  ACTIVE_PIDS=()
  rm -f /dev/shm/timpani_ttsched
  "$BUILD_N/timpani-n" -n "$NODE_ID" -p 50060 --runtime-table-update-phase0 > "$LOG_DIR/e2e_n.log" 2>&1 &
  ACTIVE_PIDS+=($!)
  sleep 1
  for t in w1_fast w1_anchor w2_task w3_task; do
    (
      echo "$BASHPID" > "$CGROUP_PROCS"
      exec env LD_LIBRARY_PATH="$BUILD_APPS" "$BUILD_APPS/sample_apps" -p 20 -d 18 -r 200 -a 3 --bpf "$t"
    ) > "$LOG_DIR/e2e_${t}.log" 2>&1 &
    ACTIVE_PIDS+=($!)
  done
  sleep 1
  set +e
  TIMPANI_P0_E2E=1 TIMPANI_P0_E2E_NODE_CONFIG="$NODE_CONFIG" TIMPANI_P0_E2E_ROUNDS=3 \
    TIMPANI_P0_E2E_ACK_TIMEOUT_S=10 TIMPANI_P0_E2E_CONNECT_S=20 \
    "$BUILD_O/tests/test_phase0_e2e"
  local rc=$?
  set -e
  cleanup_active
  return $rc
}

run_integration_pullpiri() {
  echo "=== INTEGRATION [2/4]: Pullpiri Black-Box gRPC Suite ==="
  ensure_stubs
  ACTIVE_PIDS=()
  rm -f /dev/shm/timpani_ttsched "$LOG_DIR/pullpiri_o.log" "$LOG_DIR/pullpiri_n.log"
  "$BUILD_O/timpani-o" -c "$NODE_CONFIG" --runtime-table-update-phase0 > "$LOG_DIR/pullpiri_o.log" 2>&1 &
  ACTIVE_PIDS+=($!)
  sleep 1
  "$BUILD_N/timpani-n" -n "$NODE_ID" -p 50060 --runtime-table-update-phase0 > "$LOG_DIR/pullpiri_n.log" 2>&1 &
  ACTIVE_PIDS+=($!)
  sleep 1
  for t in w1_fast w2_task w3_task id_15_bytes_max; do
    (
      echo "$BASHPID" > "$CGROUP_PROCS"
      exec env LD_LIBRARY_PATH="$BUILD_APPS" "$BUILD_APPS/sample_apps" -p 20 -d 18 -r 200 -a 3 --bpf "$t"
    ) > "$LOG_DIR/pullpiri_${t}.log" 2>&1 &
    ACTIVE_PIDS+=($!)
  done
  sleep 1
  set +e
  "$PYTHON_BIN" "$SCRIPT_DIR/phase0_pullpiri_suite.py" \
    --stubs-dir "$STUBS_DIR" --o-log "$LOG_DIR/pullpiri_o.log" --n-log "$LOG_DIR/pullpiri_n.log" --node-id "$NODE_ID"
  local rc=$?
  set -e
  cleanup_active
  return $rc
}

run_integration_node_validation() {
  echo "=== INTEGRATION [3/4]: Direct Timpani-N Validation Suite ==="
  ensure_stubs
  ACTIVE_PIDS=()
  rm -f /dev/shm/timpani_ttsched "$LOG_DIR/node_val_n.log"
  "$BUILD_N/timpani-n" -n "$NODE_ID" -p 50060 --runtime-table-update-phase0 > "$LOG_DIR/node_val_n.log" 2>&1 &
  ACTIVE_PIDS+=($!)
  sleep 1
  for t in w1_fast w2_task w3_task; do
    (
      echo "$BASHPID" > "$CGROUP_PROCS"
      exec env LD_LIBRARY_PATH="$BUILD_APPS" "$BUILD_APPS/sample_apps" -p 20 -d 18 -r 200 -a 3 --bpf "$t"
    ) > "$LOG_DIR/node_val_${t}.log" 2>&1 &
    ACTIVE_PIDS+=($!)
  done
  sleep 1
  set +e
  "$PYTHON_BIN" "$SCRIPT_DIR/phase0_node_validation_suite.py" \
    --stubs-dir "$STUBS_DIR" --node-id "$NODE_ID"
  local rc=$?
  set -e
  cleanup_active
  return $rc
}

run_integration_robustness() {
  echo "=== INTEGRATION [4/4]: Scalability, Robustness & Continuity Suite ==="
  ensure_stubs
  "$PYTHON_BIN" "$SCRIPT_DIR/phase0_robustness_suite.py" \
    --stubs-dir "$STUBS_DIR" \
    --timpani-o "$BUILD_O/timpani-o" \
    --timpani-n "$BUILD_N/timpani-n" \
    --sample-apps "$BUILD_APPS/sample_apps" \
    --lib-dir "$BUILD_APPS" \
    --node-config "$NODE_CONFIG" \
    --log-dir "$LOG_DIR" \
    --cgroup-procs "$CGROUP_PROCS" \
    --node-id "$NODE_ID"
}

run_integration_tests() {
  local rc=0
  run_integration_e2e || rc=1
  run_integration_pullpiri || rc=1
  run_integration_node_validation || rc=1
  run_integration_robustness || rc=1
  return $rc
}

case "$SUITE" in
  unit) run_unit_tests ;;
  integration) run_integration_tests ;;
  all)
    rc=0
    run_unit_tests || rc=1
    run_integration_tests || rc=1
    exit $rc ;;
  *) echo "Unknown suite: $SUITE (expected: all|unit|integration)" >&2; exit 2 ;;
esac
