# SPDX-FileCopyrightText: Copyright 2026 LG Electronics Inc.
# SPDX-License-Identifier: MIT
"""
Unit tests for scripts/mock_pullpiri.py (request building only, no network).

Run from the TIMPANI root:
    .venv/bin/python -m pytest scripts/tests -v
"""

import os
import sys

import pytest

SCRIPTS_DIR = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, SCRIPTS_DIR)

import mock_pullpiri  # noqa: E402  (path set above)
import schedinfo_pb2  # noqa: E402
import schedinfo_pb2_grpc  # noqa: E402

NODE_ID = "node-under-test"


def make_task(**overrides) -> dict:
    task = {
        "name": "cbs_task",
        "priority": 50,
        "policy": "FIFO",
        "period": 20000,
        "runtime": 2000,
        "deadline": 5000,
    }
    return {**task, **overrides}


def make_workload(**overrides) -> dict:
    workload = {
        "workload_id": "wl_under_test",
        "temporal_class": "TEMPORAL_SPORADIC",
        "tasks": [make_task()],
    }
    return {**workload, **overrides}


def test_stub_has_temporal_class_field_of_current_proto() -> None:
    field_names = schedinfo_pb2.SchedInfo.DESCRIPTOR.fields_by_name

    assert "temporal_class" in field_names


def test_stub_has_recovery_service_of_current_proto() -> None:
    assert hasattr(schedinfo_pb2_grpc, "RecoveryServiceStub")


def test_sporadic_workload_is_sent_as_sporadic() -> None:
    workload = make_workload(temporal_class="TEMPORAL_SPORADIC")

    request = mock_pullpiri.build_request(workload, NODE_ID)

    assert request.temporal_class == schedinfo_pb2.TEMPORAL_SPORADIC


def test_missing_temporal_class_defaults_to_periodic() -> None:
    workload = {"workload_id": "wl_tt", "tasks": [make_task(name="tt_task")]}

    request = mock_pullpiri.build_request(workload, NODE_ID)

    assert request.temporal_class == schedinfo_pb2.TEMPORAL_PERIODIC


def test_task_fields_are_copied_and_node_id_defaults() -> None:
    workload = make_workload(tasks=[make_task(cpu_affinity="0x4", max_dmiss=2)])

    request = mock_pullpiri.build_request(workload, NODE_ID)

    task = request.tasks[0]
    assert (task.name, task.period, task.runtime, task.deadline) == (
        "cbs_task",
        20000,
        2000,
        5000,
    )
    assert (task.cpu_affinity, task.max_dmiss) == (4, 2)
    assert task.node_id == NODE_ID


def test_unknown_workload_key_is_rejected() -> None:
    workload = make_workload(temporal_clas="TEMPORAL_SPORADIC")

    with pytest.raises(ValueError, match="temporal_clas"):
        mock_pullpiri.build_request(workload, NODE_ID)


def test_unknown_task_key_is_rejected() -> None:
    workload = make_workload(tasks=[make_task(min_inter_arrival_us=18000)])

    with pytest.raises(ValueError, match="min_inter_arrival_us"):
        mock_pullpiri.build_request(workload, NODE_ID)


def test_unsupported_temporal_class_is_rejected() -> None:
    workload = make_workload(temporal_class="TEMPORAL_UNKNOWN")

    with pytest.raises(ValueError, match="TEMPORAL_UNKNOWN"):
        mock_pullpiri.build_request(workload, NODE_ID)


def test_stale_stub_fails_instead_of_skipping_the_field() -> None:
    class RequestWithoutTemporalClass:
        DESCRIPTOR = schedinfo_pb2.Response.DESCRIPTOR  # a message without the field

    with pytest.raises(ValueError, match="gen_proto_stubs.sh"):
        mock_pullpiri.require_stub_field(RequestWithoutTemporalClass(), "temporal_class")


def test_default_yaml_builds_one_periodic_and_one_sporadic_workload() -> None:
    config = mock_pullpiri.load_config(mock_pullpiri.DEFAULT_CONFIG_PATH)

    classes = [
        mock_pullpiri.build_request(workload, NODE_ID).temporal_class
        for workload in config["workloads"]
    ]

    assert sorted(classes) == [
        schedinfo_pb2.TEMPORAL_PERIODIC,
        schedinfo_pb2.TEMPORAL_SPORADIC,
    ]
