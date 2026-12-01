#!/usr/bin/env bash
# SPDX-FileCopyrightText: Copyright 2026 LG Electronics Inc.
# SPDX-License-Identifier: MIT
#
# Regenerate the Python gRPC stubs of the Pullpiri mock from the timpani-o proto.
# Run it after every change to timpani-o/proto/schedinfo.proto; a stale stub
# drops new fields without an error on the sending side.
#
# Usage (from anywhere):
#   scripts/gen_proto_stubs.sh
# Uses .venv/bin/python of the TIMPANI root by default; override with PYTHON=...

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
PROTO_DIR="${ROOT_DIR}/timpani-o/proto"
PROTO_FILE="${PROTO_DIR}/schedinfo.proto"
PYTHON="${PYTHON:-${ROOT_DIR}/.venv/bin/python}"

if [[ ! -x "${PYTHON}" ]]; then
    echo "error: ${PYTHON} not found." >&2
    echo "       Run: python3 -m venv .venv && .venv/bin/pip install -r scripts/requirements.txt" >&2
    exit 1
fi
if [[ ! -f "${PROTO_FILE}" ]]; then
    echo "error: ${PROTO_FILE} not found." >&2
    exit 1
fi
if ! "${PYTHON}" -c "import grpc_tools" 2>/dev/null; then
    echo "error: grpcio-tools is not installed for ${PYTHON}." >&2
    echo "       Run: ${PYTHON} -m pip install -r scripts/requirements.txt" >&2
    exit 1
fi

"${PYTHON}" -m grpc_tools.protoc \
    -I "${PROTO_DIR}" \
    --python_out="${SCRIPT_DIR}" \
    --grpc_python_out="${SCRIPT_DIR}" \
    "${PROTO_FILE}"

echo "Regenerated ${SCRIPT_DIR}/schedinfo_pb2.py and schedinfo_pb2_grpc.py"
