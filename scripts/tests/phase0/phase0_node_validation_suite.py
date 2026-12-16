# SPDX-FileCopyrightText: Copyright 2026 LG Electronics Inc.
# SPDX-License-Identifier: MIT
"""
Direct Timpani-N pre-activation and handover validation suite for REQ-011 Phase 0.

Implements a mock timpani.node.v1.OrchestratorService.NodeStream server to verify
AC-P0-03, AC-P0-04, AC-P0-06, DT-03, BVA-01..09, ST-02-I1, BL-11 (2-CPU simultaneous
offset=0), TC-P0-EDGE-01, and TC-P0-EDGE-08 against a live timpani-n process.
"""

import argparse
from concurrent import futures
import queue
import struct
import sys
import threading
import time
import grpc


def fnv1a64(s: str) -> int:
    h = 14695981039346656037
    for b in s.encode("utf-8"):
        h ^= b
        h = (h * 1099511628211) & 0xFFFFFFFFFFFFFFFF
    return h


def read_shm(shm_path):
    with open(shm_path, "rb") as f:
        data = f.read(16 + 32 * 24)
    magic, n_tasks, gen, ver = struct.unpack_from("<IIII", data, 0)
    names = []
    for i in range(min(n_tasks, 32)):
        off = 16 + i * 24
        raw = data[off : off + 16].split(b"\x00", 1)[0].decode("ascii", "replace")
        cnt = struct.unpack_from("<I", data, off + 16)[0]
        names.append((raw, cnt))
    return {"magic": magic, "n_tasks": n_tasks, "gen": gen, "ver": ver, "tasks": names}


def main():
    parser = argparse.ArgumentParser(description="Phase 0 Timpani-N direct validation suite")
    parser.add_argument("--stubs-dir", required=True, help="Directory containing generated *_pb2*.py stubs")
    parser.add_argument("--port", type=int, default=50060)
    parser.add_argument("--node-id", default="node1")
    parser.add_argument("--cpu-a", type=int, default=2, help="First isolated CPU")
    parser.add_argument("--cpu-b", type=int, default=3, help="Second isolated CPU")
    parser.add_argument("--non-isolated-cpu", type=int, default=0)
    parser.add_argument("--shm-path", default="/dev/shm/timpani_ttsched")
    args = parser.parse_args()

    sys.path.insert(0, args.stubs_dir)
    import node_control_pb2 as ncpb  # noqa: E402
    import node_control_pb2_grpc as ncrpc  # noqa: E402

    h_us = 20000

    def make_slot(wid, tid, offset_us, dur_us, dl_us, cpu, whash=None, thash=None, limit=3):
        return ncpb.TtSlot(
            workload_id=wid,
            task_id=tid,
            offset_us=offset_us,
            duration_us=dur_us,
            deadline_us=dl_us,
            cpu=cpu,
            workload_id_hash=fnv1a64(wid) if whash is None else whash,
            task_id_hash=fnv1a64(tid) if thash is None else thash,
            current_limit=limit,
        )

    def make_part(pid, cpus, slots, isolated=True, model=ncpb.TIME_TRIGGERED, cbs=None, layer_idx=1):
        layer = ncpb.LayerConfig(
            model=model,
            tt_slots=slots,
            cbs_entries=cbs or [],
            layer_index=layer_idx,
        )
        return ncpb.PartitionConfig(
            partition_id=pid,
            cpuset=ncpb.CpuSetSpec(cpus=cpus, isolated=isolated),
            layers=[layer],
        )

    def make_table(tid, partitions, node_id=args.node_id, hyperperiod_us=h_us, epoch_ns=0):
        return ncpb.HierarchicalScheduleTable(
            table_id=tid,
            node_id=node_id,
            hyperperiod_us=hyperperiod_us,
            epoch_ns=epoch_ns,
            partitions=partitions,
        )

    class MockOrchestrator(ncrpc.OrchestratorServiceServicer):
        def __init__(self):
            self.ready_ev = threading.Event()
            self.cmd_q = queue.Queue()
            self.ack_q = queue.Queue()
            self.stop_ev = threading.Event()
            self.connected_node = None

        def NodeStream(self, request_iterator, context):
            def reader():
                try:
                    for ev in request_iterator:
                        which = ev.WhichOneof("event")
                        if which == "ready":
                            self.connected_node = ev.node_id
                            self.ready_ev.set()
                        elif which == "applied":
                            self.ack_q.put((ev.node_id, ev.applied.table_id, ev.applied.success, ev.applied.error))
                except Exception:
                    pass
                finally:
                    self.stop_ev.set()

            threading.Thread(target=reader, daemon=True).start()
            while not self.stop_ev.is_set() and context.is_active():
                try:
                    cmd = self.cmd_q.get(timeout=0.1)
                    if cmd is None:
                        break
                    yield cmd
                except queue.Empty:
                    continue

        def send_and_wait(self, cmd, timeout_s=5.0):
            self.cmd_q.put(cmd)
            try:
                return self.ack_q.get(timeout=timeout_s)
            except queue.Empty:
                return None

    servicer = MockOrchestrator()
    server = grpc.server(futures.ThreadPoolExecutor(max_workers=4))
    ncrpc.add_OrchestratorServiceServicer_to_server(servicer, server)
    server.add_insecure_port(f"127.0.0.1:{args.port}")
    server.start()
    print(f"[Mock-O] Listening on 127.0.0.1:{args.port}, waiting for timpani-n...", flush=True)

    assert servicer.ready_ev.wait(timeout=20.0), "timpani-n did not send NodeReady"
    print(f"[Mock-O] Connected node_id={servicer.connected_node}", flush=True)

    results = []

    def rec(tc, name, ok, detail):
        results.append((tc, name, ok, detail))
        print(f"[{'PASS' if ok else 'FAIL'}] {tc} ({name}): {detail}", flush=True)

    p_a = make_part("p_a", [args.cpu_a], [
        make_slot("W1", "w1_fast", 0, 1000, 5000, args.cpu_a),
        make_slot("W1", "w1_fast", 10000, 1000, 5000, args.cpu_a),
    ])
    p_b = make_part("p_b", [args.cpu_b], [
        make_slot("W2", "w2_task", 0, 1000, 5000, args.cpu_b),
    ])

    # 0. BVA-08d: Test epoch_ns uint64 overflow BEFORE baseline installation so
    # active.has_table is false and select_boundary() overflow check runs
    # instead of the active-epoch mismatch check.
    ack_ovf = servicer.send_and_wait(ncpb.ControlCommand(
        full_table=make_table("mock-eovf", [p_a], epoch_ns=(1 << 64) - 1000)
    ))
    rec("BVA-08d", "epoch_ns uint64 overflow",
        ack_ovf is not None and ack_ovf[2] is False and "uint64" in ack_ovf[3],
        f"ack={ack_ovf}")

    # 1. BL-11: Multi-CPU simultaneous offset=0 (w1_fast on cpu_a, w2_task on cpu_b)
    ack = servicer.send_and_wait(ncpb.ControlCommand(full_table=make_table("mock-1", [p_a, p_b])))
    shm0 = read_shm(args.shm_path)
    rec("BL-11-2CPU", "2-CPU simultaneous offset=0",
        ack is not None and ack[1] == "mock-1" and ack[2] is True
        and sorted(n for n, _ in shm0["tasks"]) == ["w1_fast", "w2_task"],
        f"ack={ack} shm_gen={shm0['gen']} tasks={[n for n, _ in shm0['tasks']]}")

    base_gen = shm0["gen"]

    # 2. DT-03-R1: Delta update rejected
    delta_cmd = ncpb.ControlCommand(update=ncpb.ScheduleTableUpdate(
        table_id="mock-delta",
        remove=ncpb.RemoveWorkloadUpdate(workload_ids=["W2"]),
    ))
    ack = servicer.send_and_wait(delta_cmd)
    rec("DT-03-R1", "Reject ControlCommand.update (delta)",
        ack is not None and ack[2] is False and "delta" in ack[3].lower()
        and read_shm(args.shm_path)["gen"] == base_gen,
        f"ack={ack}")

    # 3. DT-03-R2: RecoverySignal ignored (no autonomous eviction)
    servicer.cmd_q.put(ncpb.ControlCommand(recovery=ncpb.RecoverySignal(
        workload_id="W1", action=ncpb.RecoverySignal.ACTION_STOP
    )))
    time.sleep(0.3)
    shm_rec = read_shm(args.shm_path)
    rec("DT-03-R2", "Ignore RecoverySignal (no autonomous eviction)",
        shm_rec["gen"] == base_gen and "w1_fast" in [n for n, _ in shm_rec["tasks"]],
        f"shm_gen={shm_rec['gen']} tasks={[n for n, _ in shm_rec['tasks']]}")

    def expect_reject(tc, name, tbl, expected_substr):
        a = servicer.send_and_wait(ncpb.ControlCommand(full_table=tbl))
        s = read_shm(args.shm_path)
        ok = (
            a is not None
            and a[2] is False
            and expected_substr in a[3]
            and s["gen"] == base_gen
        )
        rec(tc, name, ok, f"ack={a} expected={expected_substr!r} shm_gen={s['gen']}")

    # 4. DT-03-R4: Wrong node_id & empty table_id
    expect_reject("DT-03-R4a", "Wrong node_id",
                  make_table("mock-wn", [p_a], node_id="wrong_node"),
                  "node_id mismatch")
    expect_reject("DT-03-R4b", "Empty table_id",
                  make_table("", [p_a]),
                  "empty table_id")

    # 5. DT-03-R5 / BVA-08: H=0, H changed, E changed
    expect_reject("BVA-08a", "hyperperiod_us=0",
                  make_table("mock-h0", [p_a], hyperperiod_us=0),
                  "hyperperiod_us must be positive")
    expect_reject("BVA-08b", "Changed hyperperiod_us (10000 != 20000)", make_table("mock-hchg", [
        make_part("p_a", [args.cpu_a], [make_slot("W1", "w1_fast", 0, 1000, 5000, args.cpu_a)])
    ], hyperperiod_us=10000), "hyperperiod_us differs")
    expect_reject("BVA-08c", "Changed epoch_ns (1000000 != 0)",
                  make_table("mock-echg", [p_a], epoch_ns=1000000),
                  "epoch_ns differs")

    # 6. DT-03-R6: CBS entries & EVENT_DRIVEN layer
    expect_reject("DT-03-R6a", "CBS entry present in Phase 0", make_table("mock-cbs", [
        p_a,
        make_part("p_cbs", [args.cpu_b], [], cbs=[ncpb.CbsConfig(
            workload_id="Wc", task_id="w2_task", budget_us=1000, period_us=20000, deadline_us=20000,
            workload_id_hash=fnv1a64("Wc"), task_id_hash=fnv1a64("w2_task"), current_limit=3
        )])
    ]), "CBS entries")
    expect_reject("DT-03-R6b", "EVENT_DRIVEN layer model", make_table("mock-evt", [
        p_a,
        make_part("p_evt", [args.cpu_b], [make_slot("W2", "w2_task", 0, 1000, 5000, args.cpu_b)], model=ncpb.EVENT_DRIVEN)
    ]), "non-TT layer")

    # 7. DT-03-R7 / BVA-03: Non-isolated CPU, CPU 64, multi-CPU task, retained task migration
    expect_reject("BVA-03a", f"Non-isolated CPU {args.non_isolated_cpu}", make_table("mock-cpu0", [
        p_a, make_part("p_noniso", [args.non_isolated_cpu], [make_slot("W3", "w3_task", 0, 1000, 5000, args.non_isolated_cpu)])
    ]), "not isolated")
    expect_reject("BVA-03b", "Out-of-mask CPU 64", make_table("mock-cpu64", [
        p_a, make_part("p_cpu64", [64], [make_slot("W3", "w3_task", 0, 1000, 5000, 64)])
    ]), "not isolated")
    expect_reject("EP-04a", "Single task distributed across 2 CPUs", make_table("mock-2cpu-task", [
        p_a, make_part("p_dup", [args.cpu_b], [make_slot("W1", "w1_fast", 2000, 1000, 5000, args.cpu_b)])
    ]), "moves between CPUs")
    expect_reject("EP-04b", "Retained task migrated to different CPU", make_table("mock-migrate", [
        make_part("p_mig", [args.cpu_b], [
            make_slot("W1", "w1_fast", 0, 1000, 5000, args.cpu_b),
            make_slot("W1", "w1_fast", 10000, 1000, 5000, args.cpu_b),
        ])
    ]), "retained task CPU changed")

    # 8. DT-03-R8 / BVA-01/02/04/07: slot bounds, capacity, ID length, hash collision
    expect_reject("BVA-07a", "offset_us + duration_us > H", make_table("mock-over", [
        p_a, make_part("p_over", [args.cpu_b], [make_slot("W3", "w3_task", 19500, 1000, 5000, args.cpu_b)])
    ]), "slot end exceeds hyperperiod")
    expect_reject("BVA-07b", "duration_us=0", make_table("mock-dur0", [
        p_a, make_part("p_d0", [args.cpu_b], [make_slot("W3", "w3_task", 0, 0, 5000, args.cpu_b)])
    ]), "duration/deadline must be > 0")
    expect_reject("BVA-07c", "deadline_us=0", make_table("mock-dl0", [
        p_a, make_part("p_dl0", [args.cpu_b], [make_slot("W3", "w3_task", 0, 1000, 0, args.cpu_b)])
    ]), "duration/deadline must be > 0")
    # 2049 strictly non-overlapping slots (max end = 2048 * 9 + 5 = 18437 < 20000)
    many_slots = [make_slot("W3", "w3_task", i * 9, 5, 100, args.cpu_b) for i in range(2049)]
    expect_reject("BVA-02", "2049 TT slots (> kMaxTtSlots=2048)", make_table("mock-2049", [
        make_part("p_many", [args.cpu_b], many_slots)
    ]), "capacity exceeds 2048")
    many_tasks = [make_slot(f"W{i}", f"t_{i}", i * 100, 50, 100, args.cpu_b) for i in range(33)]
    expect_reject("BVA-01", "33 unique TT tasks (> kMaxTasks=32)", make_table("mock-33t", [
        make_part("p_33t", [args.cpu_b], many_tasks)
    ]), "capacity exceeds 32")
    expect_reject("BVA-04", "task_id length 16 (> kMaxIdBytes=15)", make_table("mock-id16", [
        p_a, make_part("p_id16", [args.cpu_b], [make_slot("W3", "task_16_bytes_xx", 0, 1000, 5000, args.cpu_b)])
    ]), "1..15-byte ASCII")
    expect_reject("EP-03-coll", "Hash collision (distinct task_id, identical hash)", make_table("mock-hcoll", [
        p_a, make_part("p_hc", [args.cpu_b], [
            make_slot("W2", "w2_task", 0, 1000, 5000, args.cpu_b, thash=fnv1a64("w1_fast"))
        ])
    ]), "ID/hash conflict")

    # 9. ST-02-I1: Concurrent 2nd full_table rejected with busy
    p_b_w3 = make_part("p_b_w3", [args.cpu_b], [make_slot("W3", "w3_task", 0, 1000, 5000, args.cpu_b)])
    servicer.cmd_q.put(ncpb.ControlCommand(full_table=make_table("mock-conc-1", [p_a, p_b_w3])))
    servicer.cmd_q.put(ncpb.ControlCommand(full_table=make_table("mock-conc-2", [p_a])))
    acks = []
    for _ in range(2):
        try:
            acks.append(servicer.ack_q.get(timeout=5.0))
        except queue.Empty:
            break
    rec("ST-02-I1", "N rejects 2nd concurrent full_table with busy",
        any(a[1] == "mock-conc-1" and a[2] is True for a in acks)
        and any(a[2] is False and "busy" in a[3].lower() for a in acks),
        f"acks={acks}")

    # 10. AC-P0-03: UPD-CLEAR (empty table) -> UPD-ADD resume on same E/H
    ack_clr = servicer.send_and_wait(ncpb.ControlCommand(full_table=make_table("mock-clear", [])))
    shm_clr = read_shm(args.shm_path)
    ack_res = servicer.send_and_wait(ncpb.ControlCommand(full_table=make_table("mock-resume", [p_a])))
    shm_res = read_shm(args.shm_path)
    rec("AC-P0-03", "UPD-CLEAR (n_tasks=0) -> UPD-ADD resume without restart",
        ack_clr and ack_clr[2] and shm_clr["n_tasks"] == 0
        and ack_res and ack_res[2] and [n for n, _ in shm_res["tasks"]] == ["w1_fast"],
        f"clr={ack_clr} clr_n={shm_clr['n_tasks']} res={ack_res} res_tasks={[n for n, _ in shm_res['tasks']]}")

    # 11a. TC-P0-EDGE-08a (#99): Zero workload/task hashes rejected pre-activation
    p_zero_hash = make_part("p_zero_hash", [args.cpu_b], [
        make_slot("W3", "w3_task", 0, 1000, 5000, args.cpu_b, whash=0, thash=0)
    ])
    ack_edge8a = servicer.send_and_wait(ncpb.ControlCommand(full_table=make_table("mock-zero-hash", [p_a, p_zero_hash])))
    rec("TC-P0-EDGE-08a", "Reject zero workload/task hashes (#99)",
        ack_edge8a is not None and ack_edge8a[2] is False,
        f"ack={ack_edge8a}")

    # 11b. TC-P0-EDGE-08b (#99): duration_us > deadline_us rejected pre-activation
    p_dur_gt_dl = make_part("p_dur_gt_dl", [args.cpu_b], [
        make_slot("W3", "w3_task", 0, 5000, 1000, args.cpu_b)
    ])
    ack_edge8b = servicer.send_and_wait(ncpb.ControlCommand(full_table=make_table("mock-dur-gt-dl", [p_a, p_dur_gt_dl])))
    rec("TC-P0-EDGE-08b", "Reject duration_us > deadline_us (#99)",
        ack_edge8b is not None and ack_edge8b[2] is False,
        f"ack={ack_edge8b}")

    # 12. TC-P0-EDGE-01 / BVA-09 (#96): Candidate with H - tt_free = 900us (< 1ms handover margin) rejected
    p_tight = make_part("p_b_tight", [args.cpu_b], [
        make_slot("W2", "w2_task", 18500, 600, 1000, args.cpu_b),
    ])
    ack_tight = servicer.send_and_wait(ncpb.ControlCommand(full_table=make_table("mock-tight900", [p_a, p_tight])))
    rec("TC-P0-EDGE-01a", "Reject candidate with TT-free margin < 1ms (900us) (#96)",
        ack_tight is not None and ack_tight[2] is False,
        f"ack={ack_tight}")
    if ack_tight and ack_tight[2]:
        ack_clr2 = servicer.send_and_wait(ncpb.ControlCommand(full_table=make_table("mock-clear-after-tight", [])))
        rec("TC-P0-EDGE-01b", "UPD-CLEAR remains accepted after tight-margin table (#96)",
            ack_clr2 is not None and ack_clr2[2] is True,
            f"ack={ack_clr2}")

    servicer.cmd_q.put(None)
    server.stop(1)
    failed = [r for r in results if not r[2]]
    print(f"\n=== NODE VALIDATION SUMMARY: {len(results) - len(failed)}/{len(results)} passed ===", flush=True)
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
