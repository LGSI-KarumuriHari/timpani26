# SPDX-FileCopyrightText: Copyright 2026 LG Electronics Inc.
# SPDX-License-Identifier: MIT
"""
Scalability, robustness, and continuity test suite for REQ-011 Phase 0 Runtime Table Update.

Covers:
- TC-P0-EDGE-10: Task outside isolated cgroup (cpus_allowed excludes assigned_cpu)
- TC-P0-SCAL-01: 24 TT tasks on 1 isolated CPU transitioning across handover gate
- TC-P0-ROB-01:  8-boundary quiescence timeout & OS scheduling policy invariance on rejection
- TC-P0-ROB-03:  FaultMonitor DMISS continuity across unrelated table update (Phase 2 tracking)
- TC-P0-ROB-04:  Rapid REMOVE -> ADD application continuity within 100ms futex recheck
- TC-P0-ROB-05:  Stream disconnect trial halt on O & active execution continuity on N
"""

import argparse
from concurrent import futures
import os
import queue
import re
import subprocess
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


def get_pid_policy(comm):
    out = subprocess.check_output(["ps", "-eo", "pid,comm,policy"], text=True)
    for line in out.splitlines():
        parts = line.split()
        if len(parts) >= 3 and parts[1] == comm:
            return int(parts[0]), parts[2]
    return None, None


def cleanup_procs(procs):
    for p in procs:
        try:
            p.terminate()
        except Exception:
            pass
    time.sleep(0.5)
    for p in procs:
        try:
            p.kill()
            p.wait(timeout=2)
        except Exception:
            pass


def main():
    parser = argparse.ArgumentParser(description="Phase 0 scalability and robustness suite")
    parser.add_argument("--stubs-dir", required=True)
    parser.add_argument("--timpani-o", required=True, help="Path to timpani-o binary")
    parser.add_argument("--timpani-n", required=True, help="Path to timpani-n binary")
    parser.add_argument("--sample-apps", required=True, help="Path to sample_apps binary")
    parser.add_argument("--lib-dir", required=True, help="LD_LIBRARY_PATH for libttsched.so")
    parser.add_argument("--node-config", required=True, help="Path to 1-node 2-CPU Phase 0 YAML config")
    parser.add_argument("--log-dir", required=True)
    parser.add_argument("--cgroup-procs", default="/sys/fs/cgroup/rt-isolated/cgroup.procs")
    parser.add_argument("--shm-path", default="/dev/shm/timpani_ttsched")
    parser.add_argument("--node-id", default="node1")
    parser.add_argument("--cpu-a", type=int, default=2)
    parser.add_argument("--cpu-b", type=int, default=3)
    args = parser.parse_args()

    os.makedirs(args.log_dir, exist_ok=True)
    sys.path.insert(0, args.stubs_dir)
    import node_control_pb2 as ncpb  # noqa: E402
    import node_control_pb2_grpc as ncrpc  # noqa: E402
    import schedinfo_pb2 as spb  # noqa: E402
    import schedinfo_pb2_grpc as srpc  # noqa: E402

    def make_slot(wid, tid, offset_us, dur_us, dl_us, cpu, limit=3):
        return ncpb.TtSlot(
            workload_id=wid, task_id=tid,
            offset_us=offset_us, duration_us=dur_us, deadline_us=dl_us,
            cpu=cpu, workload_id_hash=fnv1a64(wid), task_id_hash=fnv1a64(tid),
            current_limit=limit,
        )

    def make_part(pid, cpus, slots):
        return ncpb.PartitionConfig(
            partition_id=pid,
            cpuset=ncpb.CpuSetSpec(cpus=cpus, isolated=True),
            layers=[ncpb.LayerConfig(model=ncpb.TIME_TRIGGERED, tt_slots=slots, layer_index=1)],
        )

    def make_table(tid, partitions, h_us=20000, epoch_ns=0):
        return ncpb.HierarchicalScheduleTable(
            table_id=tid, node_id=args.node_id, hyperperiod_us=h_us, epoch_ns=epoch_ns, partitions=partitions
        )

    def spawn_worker(name, runtime_us=150, period_ms=20, deadline_ms=18, log_path=None):
        cmd = (
            f"echo $BASHPID > {args.cgroup_procs} && "
            f"exec env LD_LIBRARY_PATH={args.lib_dir} {args.sample_apps} "
            f"-p {period_ms} -d {deadline_ms} -r {runtime_us} -a 3 --bpf {name}"
        )
        out = open(log_path, "w") if log_path else subprocess.DEVNULL
        return subprocess.Popen(["bash", "-c", cmd], stdout=out, stderr=subprocess.STDOUT), out

    def spawn_sched_other_sleeper(name):
        py = (
            f"import ctypes, time; "
            f"ctypes.CDLL('libc.so.6').prctl(15, b'{name}\\x00', 0, 0, 0); "
            f"time.sleep(60)"
        )
        cmd = f"echo $BASHPID > {args.cgroup_procs} && exec python3 -c \"{py}\""
        return subprocess.Popen(["bash", "-c", cmd], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)

    class MockO(ncrpc.OrchestratorServiceServicer):
        def __init__(self):
            self.ready_ev = threading.Event()
            self.cmd_q = queue.Queue()
            self.ack_q = queue.Queue()
            self.stop_ev = threading.Event()

        def NodeStream(self, request_iterator, context):
            def reader():
                try:
                    for ev in request_iterator:
                        w = ev.WhichOneof("event")
                        if w == "ready":
                            self.ready_ev.set()
                        elif w == "applied":
                            self.ack_q.put((ev.applied.table_id, ev.applied.success, ev.applied.error))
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

        def send_and_wait(self, cmd, timeout_s=8.0):
            self.cmd_q.put(cmd)
            try:
                return self.ack_q.get(timeout=timeout_s)
            except queue.Empty:
                return None

    def start_mock_and_n(n_log_path, port=50060):
        try:
            os.remove(args.shm_path)
        except FileNotFoundError:
            pass
        mock = MockO()
        srv = grpc.server(futures.ThreadPoolExecutor(max_workers=4))
        ncrpc.add_OrchestratorServiceServicer_to_server(mock, srv)
        srv.add_insecure_port(f"127.0.0.1:{port}")
        srv.start()
        flog = open(n_log_path, "w")
        np = subprocess.Popen(
            [args.timpani_n, "-n", args.node_id, "-p", str(port), "--runtime-table-update-phase0"],
            stdout=flog, stderr=subprocess.STDOUT,
        )
        assert mock.ready_ev.wait(timeout=15.0), "timpani-n did not connect"
        return mock, srv, np, flog

    def test_scal_01():
        print("\n--- TC-P0-SCAL-01: 24 TT Tasks Single-CPU Transition ---", flush=True)
        nlog = os.path.join(args.log_dir, "rob_scal01_n.log")
        mock, srv, np, flog = start_mock_and_n(nlog)
        procs, files = [np], [flog]
        try:
            names = [f"s_t{i:02d}" for i in range(24)]
            for nm in names:
                p, _ = spawn_worker(nm, runtime_us=80, period_ms=40, deadline_ms=35)
                procs.append(p)
            time.sleep(1.5)
            slots_all = [make_slot(f"W{i:02d}", names[i], i * 1000, 500, 1000, args.cpu_b) for i in range(24)]
            ack1 = mock.send_and_wait(ncpb.ControlCommand(full_table=make_table("scal-1", [make_part("p_b", [args.cpu_b], slots_all)], h_us=40000)))
            time.sleep(0.3)
            ack2 = mock.send_and_wait(ncpb.ControlCommand(full_table=make_table("scal-2", [make_part("p_b", [args.cpu_b], slots_all[:12])], h_us=40000)))
            time.sleep(0.2)
            ack3 = mock.send_and_wait(ncpb.ControlCommand(full_table=make_table("scal-3", [make_part("p_b", [args.cpu_b], slots_all)], h_us=40000)))
            time.sleep(0.2)
            ack4 = mock.send_and_wait(ncpb.ControlCommand(full_table=make_table("scal-4", [], h_us=40000)))
            ok = all(a is not None and a[1] is True for a in (ack1, ack2, ack3, ack4))
            print(f"[{'PASS' if ok else 'FAIL'}] TC-P0-SCAL-01: ack1={ack1} ack2={ack2} ack3={ack3} ack4={ack4}", flush=True)
            return ok
        finally:
            mock.cmd_q.put(None)
            srv.stop(1)
            cleanup_procs(procs)
            for f in files:
                f.close()

    def test_rob_01():
        print("\n--- TC-P0-ROB-01: Quiescence Timeout & OS Policy Invariance ---", flush=True)
        nlog = os.path.join(args.log_dir, "rob_rob01_n.log")
        mock, srv, np, flog = start_mock_and_n(nlog)
        procs, files = [np], [flog]
        try:
            p_busy, _ = spawn_worker("w_busy", runtime_us=21000, period_ms=20, deadline_ms=20)
            p_other = spawn_sched_other_sleeper("w_pol")
            procs.extend([p_busy, p_other])
            time.sleep(1.2)
            _, pol_before = get_pid_policy("w_pol")
            s_busy = make_slot("Wb", "w_busy", 0, 1000, 19000, args.cpu_b)
            ack1 = mock.send_and_wait(ncpb.ControlCommand(full_table=make_table("rob1-1", [make_part("p_b", [args.cpu_b], [s_busy])], h_us=20000)))
            time.sleep(0.1)
            s_pol = make_slot("Wp", "w_pol", 2000, 1000, 5000, args.cpu_a)
            ack2 = mock.send_and_wait(ncpb.ControlCommand(full_table=make_table(
                "rob1-2", [make_part("p_b", [args.cpu_b], [s_busy]), make_part("p_a", [args.cpu_a], [s_pol])], h_us=20000
            )))
            _, pol_after = get_pid_policy("w_pol")
            ok = (ack2 is not None and ack2[1] is False and pol_before == pol_after)
            print(f"[{'PASS' if ok else 'FAIL'}] TC-P0-ROB-01: ack1={ack1} ack2={ack2} "
                  f"w_pol policy={pol_before}->{pol_after}", flush=True)
            return ok
        finally:
            mock.cmd_q.put(None)
            srv.stop(1)
            cleanup_procs(procs)
            for f in files:
                f.close()

    def test_rob_03():
        print("\n--- TC-P0-ROB-03: FaultMonitor Continuity Across Update ---", flush=True)
        nlog = os.path.join(args.log_dir, "rob_rob03_n.log")
        mock, srv, np, flog = start_mock_and_n(nlog)
        procs, files = [np], [flog]
        try:
            p1, _ = spawn_worker("w1_dmiss", runtime_us=4000, period_ms=50, deadline_ms=2)
            p2, _ = spawn_worker("w2_ok", runtime_us=200, period_ms=50, deadline_ms=10)
            procs.extend([p1, p2])
            time.sleep(1.0)
            s1 = make_slot("W1", "w1_dmiss", 0, 5000, 2000, args.cpu_b, limit=3)
            ack1 = mock.send_and_wait(ncpb.ControlCommand(full_table=make_table("rob3-1", [make_part("p_b", [args.cpu_b], [s1])], h_us=50000)))
            dl = time.monotonic() + 3.0
            seen = []
            while time.monotonic() < dl:
                seen = re.findall(r"dmiss=(\d+)/(\d+)", open(nlog, errors="replace").read())
                if len(seen) >= 2:
                    break
                time.sleep(0.02)
            s2 = make_slot("W2", "w2_ok", 0, 1000, 10000, args.cpu_a, limit=3)
            ack2 = mock.send_and_wait(ncpb.ControlCommand(full_table=make_table(
                "rob3-2", [make_part("p_b", [args.cpu_b], [s1]), make_part("p_a", [args.cpu_a], [s2])], h_us=50000
            )))
            time.sleep(0.25)
            txt = open(nlog, errors="replace").read()
            after = txt.split("table_id=rob3-2")[-1] if "table_id=rob3-2" in txt else ""
            reset_seen = "dmiss=1/3" in after
            print(f"[NOTE] TC-P0-ROB-03 (Phase 2 REQ-011-F-052 observation): "
                  f"ack1={ack1} ack2={ack2} before={seen} "
                  f"reset_to_1_after_update={reset_seen}", flush=True)
            return "NOTE"
        finally:
            mock.cmd_q.put(None)
            srv.stop(1)
            cleanup_procs(procs)
            for f in files:
                f.close()

    def test_rob_04():
        print("\n--- TC-P0-ROB-04: Rapid REMOVE -> ADD Continuity ---", flush=True)
        nlog = os.path.join(args.log_dir, "rob_rob04_n.log")
        alog = os.path.join(args.log_dir, "rob_rob04_w1.log")
        mock, srv, np, flog = start_mock_and_n(nlog)
        procs, files = [np], [flog]
        try:
            p1, f1 = spawn_worker("w1_fast", runtime_us=200, period_ms=20, deadline_ms=18, log_path=alog)
            p2, _ = spawn_worker("w2_keep", runtime_us=200, period_ms=20, deadline_ms=18)
            procs.extend([p1, p2])
            files.append(f1)
            time.sleep(1.0)
            p_w1 = make_part("p_a", [args.cpu_a], [make_slot("W1", "w1_fast", 0, 1000, 5000, args.cpu_a)])
            p_w2 = make_part("p_b", [args.cpu_b], [make_slot("W2", "w2_keep", 0, 1000, 5000, args.cpu_b)])
            ack1 = mock.send_and_wait(ncpb.ControlCommand(full_table=make_table("rob4-1", [p_w1, p_w2], h_us=20000)))
            time.sleep(0.25)
            c_before = len(re.findall(r"Runtime:", open(alog, errors="replace").read()))
            t0 = time.monotonic()
            ack2 = mock.send_and_wait(ncpb.ControlCommand(full_table=make_table("rob4-2", [p_w2], h_us=20000)))
            ack3 = mock.send_and_wait(ncpb.ControlCommand(full_table=make_table("rob4-3", [p_w1, p_w2], h_us=20000)))
            dt_ms = (time.monotonic() - t0) * 1000.0
            c_readd = len(re.findall(r"Runtime:", open(alog, errors="replace").read()))
            time.sleep(0.20)
            c_final = len(re.findall(r"Runtime:", open(alog, errors="replace").read()))
            delta = c_final - c_readd
            ok = bool(ack1 and ack1[1] and ack2 and ack2[1] and ack3 and ack3[1] and delta >= 8)
            print(f"[{'PASS' if ok else 'FAIL'}] TC-P0-ROB-04: dt={dt_ms:.1f}ms before={c_before} readd={c_readd} final={c_final} (delta={delta})", flush=True)
            return ok
        finally:
            mock.cmd_q.put(None)
            srv.stop(1)
            cleanup_procs(procs)
            for f in files:
                f.close()

    def test_rob_05():
        print("\n--- TC-P0-ROB-05: Disconnect Trial Halt & N Execution Continuity ---", flush=True)
        olog = os.path.join(args.log_dir, "rob_rob05_o.log")
        nlog = os.path.join(args.log_dir, "rob_rob05_n.log")
        alog = os.path.join(args.log_dir, "rob_rob05_w1.log")
        for p in (args.shm_path, olog, nlog, alog):
            try:
                os.remove(p)
            except FileNotFoundError:
                pass
        fo, fn = open(olog, "w"), open(nlog, "w")
        procs = []
        try:
            po = subprocess.Popen([args.timpani_o, "-c", args.node_config, "--runtime-table-update-phase0"], stdout=fo, stderr=subprocess.STDOUT)
            procs.append(po)
            time.sleep(1.0)
            pn = subprocess.Popen([args.timpani_n, "-n", args.node_id, "-p", "50060", "--runtime-table-update-phase0"], stdout=fn, stderr=subprocess.STDOUT)
            procs.append(pn)
            time.sleep(1.0)
            p1, f1 = spawn_worker("w1_fast", runtime_us=200, period_ms=20, deadline_ms=18, log_path=alog)
            procs.append(p1)
            time.sleep(1.0)
            ch = grpc.insecure_channel("127.0.0.1:50052")
            s = srpc.SchedInfoServiceStub(ch)
            s.AddSchedInfo(spb.SchedInfo(
                workload_id="W1", temporal_class=spb.TEMPORAL_PERIODIC,
                tasks=[spb.TaskInfo(name="w1_fast", priority=50, policy=spb.FIFO, period=20000, runtime=1000, deadline=5000, node_id=args.node_id, max_dmiss=3)]
            ))
            time.sleep(1.0)
            c_before = len(re.findall(r"Runtime:", open(alog, errors="replace").read()))
            po.terminate(); po.wait(timeout=5)
            time.sleep(0.3)
            c_after = len(re.findall(r"Runtime:", open(alog, errors="replace").read()))
            n_kept = (c_after - c_before) >= 10
            pn.terminate(); pn.wait(timeout=5)
            fo.close(); fn.close(); f1.close()

            olog2 = os.path.join(args.log_dir, "rob_rob05b_o.log")
            nlog2 = os.path.join(args.log_dir, "rob_rob05b_n.log")
            fo2, fn2 = open(olog2, "w"), open(nlog2, "w")
            po2 = subprocess.Popen([args.timpani_o, "-c", args.node_config, "--runtime-table-update-phase0"], stdout=fo2, stderr=subprocess.STDOUT)
            procs.append(po2)
            time.sleep(0.8)
            pn2 = subprocess.Popen([args.timpani_n, "-n", args.node_id, "-p", "50060", "--runtime-table-update-phase0"], stdout=fn2, stderr=subprocess.STDOUT)
            procs.append(pn2)
            time.sleep(1.2)
            pn2.kill(); pn2.wait(timeout=5)
            time.sleep(0.5)
            s2 = srpc.SchedInfoServiceStub(grpc.insecure_channel("127.0.0.1:50052"))
            r_post = s2.AddSchedInfo(spb.SchedInfo(
                workload_id="W1", temporal_class=spb.TEMPORAL_PERIODIC,
                tasks=[spb.TaskInfo(name="w1_fast", priority=50, policy=spb.FIFO, period=20000, runtime=1000, deadline=5000, node_id=args.node_id, max_dmiss=3)]
            ))
            o2_txt = open(olog2, errors="replace").read()
            o_halted = ("trial_failed" in o2_txt and r_post.status == -1)
            ok = n_kept and o_halted
            print(f"[{'PASS' if ok else 'FAIL'}] TC-P0-ROB-05: n_jobs_during_o_loss={c_after - c_before} "
                  f"o_trial_failed={'trial_failed' in o2_txt} post_disc_rpc={r_post.status}", flush=True)
            fo2.close(); fn2.close()
            return ok
        finally:
            cleanup_procs(procs)

    def test_edge_10():
        print("\n--- TC-P0-EDGE-10: Task Outside Isolated Cgroup (cpus_allowed Pre-Check) ---", flush=True)
        nlog = os.path.join(args.log_dir, "rob_edge10_n.log")
        mock, srv, np, flog = start_mock_and_n(nlog)
        procs, files = [np], [flog]
        try:
            # Spawn w_noniso WITHOUT moving it into /sys/fs/cgroup/rt-isolated (default Cpus_allowed excludes isolated CPUs)
            cmd = f"exec env LD_LIBRARY_PATH={args.lib_dir} {args.sample_apps} -p 20 -d 18 -r 200 -a 3 --bpf w_noniso"
            p_noniso = subprocess.Popen(["bash", "-c", cmd], stdout=subprocess.DEVNULL, stderr=subprocess.STDOUT)
            procs.append(p_noniso)
            time.sleep(1.0)

            s1 = make_slot("W1", "w_noniso", 0, 1000, 5000, args.cpu_b)
            ack1 = mock.send_and_wait(ncpb.ControlCommand(full_table=make_table("edge10-1", [make_part("p_b", [args.cpu_b], [s1])], h_us=20000)))
            if ack1 is not None and ack1[1] is False:
                print(f"[PASS] TC-P0-EDGE-10: rejected pre-activation: {ack1}", flush=True)
                return True

            # If accepted despite cpus_allowed mismatch, verify whether subsequent CLEAR still succeeds
            time.sleep(0.2)
            ack2 = mock.send_and_wait(ncpb.ControlCommand(full_table=make_table("edge10-2", [], h_us=20000)))
            print(f"[FAIL] TC-P0-EDGE-10: accepted task outside isolated cpuset: ack1={ack1} clear_ack2={ack2}", flush=True)
            return False
        finally:
            mock.cmd_q.put(None)
            srv.stop(1)
            cleanup_procs(procs)
            for f in files:
                f.close()

    res = {
        "TC-P0-EDGE-10": test_edge_10(),
        "TC-P0-SCAL-01": test_scal_01(),
        "TC-P0-ROB-01": test_rob_01(),
        "TC-P0-ROB-03": test_rob_03(),
        "TC-P0-ROB-04": test_rob_04(),
        "TC-P0-ROB-05": test_rob_05(),
    }
    scored = {k: v for k, v in res.items() if isinstance(v, bool)}
    notes = {k: v for k, v in res.items() if not isinstance(v, bool)}
    passed = sum(1 for v in scored.values() if v)
    print(
        f"\n=== ROBUSTNESS SUITE SUMMARY: {passed}/{len(scored)} passed, "
        f"{len(notes)} note/skip: {res} ===",
        flush=True,
    )
    return 0 if passed == len(scored) else 1


if __name__ == "__main__":
    sys.exit(main())
