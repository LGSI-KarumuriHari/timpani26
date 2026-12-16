# SPDX-FileCopyrightText: Copyright 2026 LG Electronics Inc.
# SPDX-License-Identifier: MIT
"""
Black-box Pullpiri gRPC integration suite for REQ-011 Phase 0 Runtime Table Update.

Covers AddSchedInfo, EnforceRecoveryPolicy(RECOVERY_STOP), EP-01/02/05, BVA-04/05/06,
ST-01-I1 concurrent busy rejection, AC-P0-07 log correlation, and TC-P0-EDGE-02/03/05/06/07/09.
"""

import argparse
import os
import re
import struct
import subprocess
import sys
import time
import grpc


def read_file(path):
    try:
        with open(path, "r", errors="replace") as f:
            return f.read()
    except FileNotFoundError:
        return ""


def read_shm_header(shm_path):
    with open(shm_path, "rb") as f:
        data = f.read(16 + 32 * 24)
    magic, n_tasks, gen, ver = struct.unpack_from("<IIII", data, 0)
    names = []
    for i in range(min(n_tasks, 32)):
        off = 16 + i * 24
        raw_name = data[off : off + 16].split(b"\x00", 1)[0].decode("ascii", "replace")
        counter = struct.unpack_from("<I", data, off + 16)[0]
        names.append((raw_name, counter))
    return {"magic": magic, "n_tasks": n_tasks, "gen": gen, "ver": ver, "tasks": names}


def count_o_settled(log_text, node_id):
    pat = rf"\[RTU-P0\] node_id={re.escape(node_id)} table_id=rtu-p0-\d+ .*result=(confirmed|rejected)"
    return len(re.findall(pat, log_text))


def wait_o_settled(o_log, node_id, prev_count, timeout_s=8.0):
    pat = (
        rf"\[RTU-P0\] node_id={re.escape(node_id)} table_id=(rtu-p0-\d+) "
        r"op=(\S+) target_workloads=(\S*) result=(confirmed|rejected)(?: reason=(.*))?"
    )
    deadline = time.monotonic() + timeout_s
    while time.monotonic() < deadline:
        matches = re.findall(pat, read_file(o_log))
        if len(matches) > prev_count:
            return matches[-1]
        time.sleep(0.05)
    return None


def get_proc_policy_and_cpus(comm):
    out = subprocess.check_output(["ps", "-eo", "pid,comm,policy"], text=True)
    for line in out.splitlines():
        parts = line.split()
        if len(parts) >= 3 and parts[1] == comm:
            pid = parts[0]
            status = read_file(f"/proc/{pid}/status")
            m = re.search(r"Cpus_allowed_list:\s*(\S+)", status)
            return int(pid), parts[2], (m.group(1) if m else "?")
    return None, None, None


def main():
    parser = argparse.ArgumentParser(description="Phase 0 Pullpiri gRPC black-box test suite")
    parser.add_argument("--stubs-dir", required=True, help="Directory containing generated *_pb2*.py stubs")
    parser.add_argument("--o-log", required=True, help="Path to timpani-o stdout log")
    parser.add_argument("--n-log", required=True, help="Path to timpani-n stdout log")
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=50052)
    parser.add_argument("--node-id", default="node1")
    parser.add_argument("--shm-path", default="/dev/shm/timpani_ttsched")
    args = parser.parse_args()

    sys.path.insert(0, args.stubs_dir)
    import schedinfo_pb2 as pb  # noqa: E402
    import schedinfo_pb2_grpc as rpc  # noqa: E402

    results = []

    def record(tc_id, name, passed, detail=""):
        results.append((tc_id, name, passed, detail))
        print(f"[{'PASS' if passed else 'FAIL'}] {tc_id} ({name}): {detail}", flush=True)

    def make_task(name, period=10000, runtime=500, deadline=5000, node_id=args.node_id,
                  release_time=0, max_dmiss=3, priority=50, cpu_affinity=0):
        return pb.TaskInfo(
            name=name,
            priority=priority,
            policy=pb.FIFO,
            cpu_affinity=cpu_affinity,
            period=period,
            release_time=release_time,
            runtime=runtime,
            deadline=deadline,
            node_id=node_id,
            max_dmiss=max_dmiss,
        )

    ch = grpc.insecure_channel(f"{args.host}:{args.port}")
    sched_stub = rpc.SchedInfoServiceStub(ch)
    rec_stub = rpc.RecoveryServiceStub(ch)

    t0 = time.monotonic()
    while time.monotonic() - t0 < 15.0:
        if f"NodeReady from {args.node_id}" in read_file(args.o_log):
            break
        time.sleep(0.1)
    assert f"NodeReady from {args.node_id}" in read_file(args.o_log), "timpani-n did not connect"

    # 1. BL-02: Baseline ADD W1 (10ms)
    prev = count_o_settled(read_file(args.o_log), args.node_id)
    r1 = sched_stub.AddSchedInfo(pb.SchedInfo(
        workload_id="W1",
        temporal_class=pb.TEMPORAL_PERIODIC,
        tasks=[make_task("w1_fast", period=10000, runtime=1000, deadline=5000)],
    ))
    st1 = wait_o_settled(args.o_log, args.node_id, prev)
    record("BL-02a", "ADD baseline W1 (10ms)", r1.status == 0 and st1 and st1[3] == "confirmed",
           f"rpc={r1.status} settled={st1}")

    # 2. EP-02a: Reject period whose min_LCM does not divide confirmed H=10ms
    r_hchg = sched_stub.AddSchedInfo(pb.SchedInfo(
        workload_id="W_20ms",
        temporal_class=pb.TEMPORAL_PERIODIC,
        tasks=[make_task("w2_task", period=20000, runtime=1000, deadline=10000)],
    ))
    record("EP-02a", "Reject min_LCM=20ms not dividing H=10ms", r_hchg.status == -1, f"rpc={r_hchg.status}")

    # 3. EP-01: Reject L2 CBS (TEMPORAL_SPORADIC)
    r_cbs = sched_stub.AddSchedInfo(pb.SchedInfo(
        workload_id="W_cbs",
        temporal_class=pb.TEMPORAL_SPORADIC,
        tasks=[make_task("w3_task", period=10000, runtime=500, deadline=5000)],
    ))
    record("EP-01", "Reject L2 CBS (TEMPORAL_SPORADIC)", r_cbs.status == -1, f"rpc={r_cbs.status}")

    # 4. EP-02b: Reject non-harmonic period (3ms vs 10ms)
    r_nh = sched_stub.AddSchedInfo(pb.SchedInfo(
        workload_id="W_nonharm",
        temporal_class=pb.TEMPORAL_PERIODIC,
        tasks=[make_task("w3_task", period=3000, runtime=300, deadline=1500)],
    ))
    record("EP-02b", "Reject non-harmonic period (3ms vs 10ms)", r_nh.status == -1, f"rpc={r_nh.status}")

    # 5. BVA-04a: Invalid ID lengths, non-ASCII, wrong node_id
    id_checks = [
        sched_stub.AddSchedInfo(pb.SchedInfo(workload_id="", temporal_class=pb.TEMPORAL_PERIODIC, tasks=[make_task("w3_task")])),
        sched_stub.AddSchedInfo(pb.SchedInfo(workload_id="W_16_bytes_long!", temporal_class=pb.TEMPORAL_PERIODIC, tasks=[make_task("w3_task")])),
        sched_stub.AddSchedInfo(pb.SchedInfo(workload_id="W_tid16", temporal_class=pb.TEMPORAL_PERIODIC, tasks=[make_task("task_16_bytes_xx")])),
        sched_stub.AddSchedInfo(pb.SchedInfo(workload_id="W_ascii", temporal_class=pb.TEMPORAL_PERIODIC, tasks=[make_task("bad\u00e9")])),
        sched_stub.AddSchedInfo(pb.SchedInfo(workload_id="W_wn", temporal_class=pb.TEMPORAL_PERIODIC, tasks=[make_task("w3_task", node_id="node999")])),
    ]
    record("BVA-04a", "Reject invalid IDs (len=0,16,non-ASCII,wrong node)",
           all(r.status == -1 for r in id_checks), f"statuses={[r.status for r in id_checks]}")

    # 6. BVA-05: TaskInfo timing field boundaries
    bad_timings = [
        ("period=0", make_task("w3_task", period=0, runtime=100, deadline=100)),
        ("period=-1", make_task("w3_task", period=-1, runtime=100, deadline=100)),
        ("runtime=0", make_task("w3_task", period=10000, runtime=0, deadline=5000)),
        ("runtime=-1", make_task("w3_task", period=10000, runtime=-1, deadline=5000)),
        ("runtime>deadline", make_task("w3_task", period=10000, runtime=6000, deadline=5000)),
        ("deadline>period", make_task("w3_task", period=10000, runtime=1000, deadline=10001)),
        ("release_time=1", make_task("w3_task", period=10000, runtime=1000, deadline=5000, release_time=1)),
        ("max_dmiss=-1", make_task("w3_task", period=10000, runtime=1000, deadline=5000, max_dmiss=-1)),
    ]
    timing_res = [(lbl, sched_stub.AddSchedInfo(pb.SchedInfo(
        workload_id="W_badt", temporal_class=pb.TEMPORAL_PERIODIC, tasks=[t]
    )).status) for lbl, t in bad_timings]
    record("BVA-05", "Reject invalid TaskInfo timing boundaries",
           all(st == -1 for _, st in timing_res), f"results={timing_res}")

    # 7. BVA-06: Per-CPU utilization overload (effective TT cap is 0.78)
    r_ovl = sched_stub.AddSchedInfo(pb.SchedInfo(
        workload_id="W_ovl",
        temporal_class=pb.TEMPORAL_PERIODIC,
        tasks=[make_task("w3_task", period=10000, runtime=8000, deadline=10000)],
    ))
    record("BVA-06", "Reject utilization overload U=0.80 (> 0.78 TT cap)", r_ovl.status == -1, f"rpc={r_ovl.status}")

    # 8. EP-05: Duplicate existing workload_id via AddSchedInfo rejected
    # (retained-parameter MODIFY via Replace is covered by unit tests because
    # Phase 0 has no public Replace RPC)
    r_mod = sched_stub.AddSchedInfo(pb.SchedInfo(
        workload_id="W1",
        temporal_class=pb.TEMPORAL_PERIODIC,
        tasks=[make_task("w1_fast", period=10000, runtime=2000, deadline=5000)],
    ))
    record("EP-05", "Reject AddSchedInfo for existing workload_id W1 (duplicate/MODIFY)", r_mod.status == -1, f"rpc={r_mod.status}")

    # 9. TC-P0-EDGE-09: AddSchedInfo for existing W1 with changed non-Phase-0 priority
    # (also rejected at duplicate-ID check on AddSchedInfo)
    r_prio = sched_stub.AddSchedInfo(pb.SchedInfo(
        workload_id="W1",
        temporal_class=pb.TEMPORAL_PERIODIC,
        tasks=[make_task("w1_fast", period=10000, runtime=1000, deadline=5000, priority=99)],
    ))
    record("TC-P0-EDGE-09", "Reject duplicate W1 on AddSchedInfo with changed priority",
           r_prio.status == -1, f"rpc={r_prio.status}")

    # 10. TC-P0-EDGE-05 (#100 enhancement): Observe newline (0x0a) in task_id
    # DDR-011 currently defines identifiers as 1..15-byte ASCII (0x01..0x7f).
    prev = count_o_settled(read_file(args.o_log), args.node_id)
    r_nl = sched_stub.AddSchedInfo(pb.SchedInfo(
        workload_id="W_nl",
        temporal_class=pb.TEMPORAL_PERIODIC,
        tasks=[make_task("bad\nname", period=10000, runtime=500, deadline=5000)],
    ))
    if r_nl.status == 0:
        wait_o_settled(args.o_log, args.node_id, prev, timeout_s=3.0)
    print(f"[NOTE] TC-P0-EDGE-05 (Control char 0x0a in task_id, #100 enhancement): rpc={r_nl.status}", flush=True)

    # 11. ST-01-I1 & BL-02b: Concurrent AddSchedInfo & RECOVERY_STOP rejected while W2 is staged
    prev = count_o_settled(read_file(args.o_log), args.node_id)
    r_w2 = sched_stub.AddSchedInfo(pb.SchedInfo(
        workload_id="W2",
        temporal_class=pb.TEMPORAL_PERIODIC,
        tasks=[make_task("w2_task", period=10000, runtime=500, deadline=5000)],
    ))
    r_w3_busy = sched_stub.AddSchedInfo(pb.SchedInfo(
        workload_id="W3",
        temporal_class=pb.TEMPORAL_PERIODIC,
        tasks=[make_task("w3_task", period=10000, runtime=500, deadline=5000)],
    ))
    r_stop_busy = rec_stub.EnforceRecoveryPolicy(pb.RecoveryCommand(
        workload_id="W1", recovery_policy=pb.RECOVERY_STOP
    ))
    st_w2 = wait_o_settled(args.o_log, args.node_id, prev)
    record("ST-01-I1", "Reject concurrent AddSchedInfo & RECOVERY_STOP while staged",
           r_w2.status == 0 and r_w3_busy.status == -1 and r_stop_busy.status == -1
           and st_w2 and st_w2[3] == "confirmed",
           f"w2={r_w2.status} w3_busy={r_w3_busy.status} stop_busy={r_stop_busy.status} settled={st_w2}")

    # 12. BVA-04b: Valid exact 15-byte workload_id and task_id
    prev = count_o_settled(read_file(args.o_log), args.node_id)
    r_id15 = sched_stub.AddSchedInfo(pb.SchedInfo(
        workload_id="W_15_bytes_max!",
        temporal_class=pb.TEMPORAL_PERIODIC,
        tasks=[make_task("id_15_bytes_max", period=10000, runtime=500, deadline=5000)],
    ))
    st_id15 = wait_o_settled(args.o_log, args.node_id, prev) if r_id15.status == 0 else None
    record("BVA-04b", "Accept exact 15-byte workload_id & task_id",
           r_id15.status == 0 and st_id15 and st_id15[3] == "confirmed",
           f"rpc={r_id15.status} settled={st_id15}")

    # 13. TC-P0-EDGE-06: ADD with shorter harmonic period (5ms dividing H=10ms) and earlier lexical ID
    prev = count_o_settled(read_file(args.o_log), args.node_id)
    r_short = sched_stub.AddSchedInfo(pb.SchedInfo(
        workload_id="W3",
        temporal_class=pb.TEMPORAL_PERIODIC,
        tasks=[make_task("w3_task", period=5000, runtime=500, deadline=2500)],
    ))
    st_short = wait_o_settled(args.o_log, args.node_id, prev, timeout_s=3.0) if r_short.status == 0 else None
    record("TC-P0-EDGE-06", "ADD shorter harmonic period (5ms dividing H=10ms) without shifting retained slots",
           r_short.status == 0 and st_short and st_short[3] == "confirmed",
           f"rpc={r_short.status} settled={st_short}")

    # 14. BL-03: EnforceRecoveryPolicy(W2, RECOVERY_STOP) correlated ACK & OS policy/affinity invariance
    pid_b, pol_b, cpus_b = get_proc_policy_and_cpus("w2_task")
    prev = count_o_settled(read_file(args.o_log), args.node_id)
    t_start = time.monotonic()
    r_stop = rec_stub.EnforceRecoveryPolicy(pb.RecoveryCommand(
        workload_id="W2", recovery_policy=pb.RECOVERY_STOP
    ))
    dt_ms = (time.monotonic() - t_start) * 1000.0
    st_stop = wait_o_settled(args.o_log, args.node_id, prev, timeout_s=2.0)
    pid_a, pol_a, cpus_a = get_proc_policy_and_cpus("w2_task")
    shm_after = read_shm_header(args.shm_path)
    names_after = [n for n, _ in shm_after["tasks"]]
    n_txt = read_file(args.n_log)
    n_applied = bool(
        st_stop
        and re.search(
            rf"table_id={re.escape(st_stop[0])}\b[^\n]*\bresult=applied\b",
            n_txt,
        )
    )
    record("BL-03", "EnforceRecoveryPolicy(W2, RECOVERY_STOP) correlated ACK & cleanup",
           r_stop.status == 0 and st_stop and st_stop[3] == "confirmed" and n_applied
           and "w2_task" not in names_after and "w1_fast" in names_after
           and pid_b == pid_a and pol_b == pol_a and cpus_b == cpus_a,
           f"rpc={r_stop.status} dt={dt_ms:.1f}ms settled={st_stop} "
           f"pol={pol_b}->{pol_a} cpus={cpus_b}->{cpus_a} shm={names_after}")

    # 15. TC-P0-EDGE-07: Unsupported recovery policies (RECOVERY_RESTART, RECOVERY_TERMINATE)
    r_rest = rec_stub.EnforceRecoveryPolicy(pb.RecoveryCommand(workload_id="W1", recovery_policy=pb.RECOVERY_RESTART))
    r_term = rec_stub.EnforceRecoveryPolicy(pb.RecoveryCommand(workload_id="W1", recovery_policy=pb.RECOVERY_TERMINATE))
    record("TC-P0-EDGE-07", "Reject unsupported recovery policies in Phase 0",
           r_rest.status == -1 and r_term.status == -1,
           f"restart={r_rest.status} terminate={r_term.status} (expected -1, -1)")

    # 16. TC-P0-EDGE-02: Reuse removed task name 'w2_task' under new workload 'W_reuse'
    prev = count_o_settled(read_file(args.o_log), args.node_id)
    r_reuse = sched_stub.AddSchedInfo(pb.SchedInfo(
        workload_id="W_reuse",
        temporal_class=pb.TEMPORAL_PERIODIC,
        tasks=[make_task("w2_task", period=10000, runtime=500, deadline=5000)],
    ))
    st_reuse = wait_o_settled(args.o_log, args.node_id, prev, timeout_s=3.0) if r_reuse.status == 0 else None
    record("TC-P0-EDGE-02", "Reuse removed task name under new workload after RECOVERY_STOP",
           r_reuse.status == 0 and st_reuse and st_reuse[3] == "confirmed",
           f"rpc={r_reuse.status} settled={st_reuse}")

    # 17. TC-P0-EDGE-03: Multi-CPU placement policy (unused isolated CPUs first, SRS-011 F-003)
    o_txt = read_file(args.o_log)
    cpus_used = re.findall(r"TT workload '(\S+)' → CPU (\d+)", o_txt)
    unique_cpus = sorted(set(c for _, c in cpus_used))
    record("TC-P0-EDGE-03", "Assign new workloads to unused isolated CPUs first",
           len(unique_cpus) >= 2, f"unique_cpus={unique_cpus} assignments={cpus_used[:6]}")

    # 18. BL-08: Log correlation and planned/actual boundary timestamps (AC-P0-07)
    has_n_ts = bool(re.search(r"planned_boundary_ns=\d+ actual_apply_ns=\d+ commit_work_ns=\d+", n_txt))
    has_o_corr = bool(re.search(
        rf"\[RTU-P0\] node_id={re.escape(args.node_id)} table_id=rtu-p0-1 op=ADD target_workloads=W1 result=confirmed",
        o_txt,
    ))
    record("BL-08", "Log correlation & planned/actual boundary timestamps (AC-P0-07)",
           has_n_ts and has_o_corr, f"has_n_ts={has_n_ts} has_o_corr={has_o_corr}")

    failed = [r for r in results if not r[2]]
    print(f"\n=== PULLPIRI SUITE SUMMARY: {len(results) - len(failed)}/{len(results)} passed ===", flush=True)
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
