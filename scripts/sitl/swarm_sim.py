#!/usr/bin/env python3
"""swarm_sim.py -- multi-instance SITL: four authenticated Kaze drones in one mesh.

This orchestrates the Phase 19 swarm acceptance gate:

  * one mission binary (scripts/selftest/phase19/formation_survey.kaze) built
    with -DKAZE_SITL_LINK and -DKAZE_SWARM_LINK, launched as four processes.
    Each process owns one slot (KAZE_MISSION_SLOT 0..3), one digital-twin
    MAVLink port (KAZE_SITL) and one Ed25519 identity (KAZE_SWARM_ID 1..4,
    KAZE_SWARM_KEY_<n> public keys, KAZE_SWARM_SK_<n> seeds);
  * four scripts/sitl/kaze_sitl.py twins, one per slot, each homed at that
    slot's formation point so the four pads form a ring;
  * one UDP multicast group joined on loopback (KAZE_SWARM_IF=127.0.0.1), so
    every node receives every other node's signed frames without a broker.

Modes:
  formation  no fault; every drone surveys the ring, reports its measured
             minimum separation against live peers, and returns to launch
  fault      --fault motor-cutout|packet-loss injected into --fault-node's twin
             at --fault-at sim seconds; the faulted vehicle failsafe-RTLs,
             the rest complete their legs and land
  partition  three nodes are stopped mid-flight; the surviving node must lose
             quorum and command an emergency return to launch

The report is one JSON object on stdout (and --out PATH). Every process's
exit, stderr and twin report is included so a gate can assert on evidence
instead of on a summary line.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import math
import os
import pathlib
import shutil
import socket
import subprocess
import sys
import tempfile
import time

from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey

ROOT = pathlib.Path(__file__).resolve().parents[2]
KAZE = ROOT / "bin" / "kaze"
DIST = ROOT / "dist"
TWIN = ROOT / "scripts" / "sitl" / "kaze_sitl.py"


def free_udp_port() -> int:
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    return port


def slot_position(slot: int, count: int, center_lat: float, center_lon: float,
                  radius_m: float) -> tuple[float, float]:
    """The same ring arithmetic as drone.formation_slot (and lib/swarm.kaze)."""
    pi = 3.14159265358979323846
    rad = pi / 180.0
    step = (2.0 * pi) / max(1, count)
    angle = step * slot
    denom = 6371008.8 * math.cos(center_lat * rad)
    if denom == 0.0 or rad == 0.0:
        return center_lat, center_lon
    dlat = ((radius_m * math.cos(angle)) / 6371008.8) / rad
    dlon = ((radius_m * math.sin(angle)) / denom) / rad
    return center_lat + dlat, center_lon + dlon


def node_keypair(seed: int, node: int) -> tuple[str, str]:
    """Deterministic per-seed Ed25519 identity: returns (public_hex, seed_hex)."""
    seed_bytes = hashlib.sha256(("kaze-swarm-%d-node-%d" % (seed, node)).encode()).digest()
    sk = Ed25519PrivateKey.from_private_bytes(seed_bytes)
    pk = sk.public_key().public_bytes_raw()
    return pk.hex(), seed_bytes.hex()


def build_mission(source: pathlib.Path, out_dir: pathlib.Path) -> tuple[pathlib.Path, str]:
    out_dir.mkdir(parents=True, exist_ok=True)
    c_file = out_dir / (source.stem + ".c")
    binary = out_dir / (source.stem + ".swarm.bin")
    with open(c_file, "wb") as fh:
        emit = subprocess.run([str(KAZE), "emit-c", str(source)], stdout=fh, stderr=subprocess.PIPE)
    if emit.returncode != 0 or c_file.stat().st_size == 0:
        return binary, "emit-c failed: " + emit.stderr.decode("utf-8", "replace")[:400]
    cmd = ["cc", "-std=c99", "-pedantic", "-Wall", "-Wextra", "-Werror", "-O2",
           "-I", str(DIST), "-DKAZE_SITL_LINK", "-DKAZE_SWARM_LINK",
           str(c_file), str(DIST / "kaze_mavlink.c"), str(DIST / "kaze_rt.c"),
           "-lm", "-o", str(binary)]
    cc = subprocess.run(cmd, capture_output=True)
    if cc.returncode != 0:
        return binary, "cc failed: " + cc.stderr.decode("utf-8", "replace")[:800]
    return binary, ""


def _wait_log_line(path: pathlib.Path, needle: str, timeout: float) -> bool:
    deadline = time.time() + timeout
    while time.time() < deadline:
        try:
            if needle in path.read_text(encoding="utf-8", errors="replace"):
                return True
        except FileNotFoundError:
            pass
        time.sleep(0.02)
    return False


def run_swarm(mission: pathlib.Path, mode: str = "formation", seed: int = 7,
              fault: str = "none", fault_node: int = 0, fault_at: float = 12.0,
              nodes: int = 4, center_lat: float = 47.6, center_lon: float = 8.5,
              radius_m: float = 35.0, legs: int = 4, hold_rounds: int = 20, square_m: float = 30.0,
              speed: float = 30.0, timeout: float = 90.0, binary: pathlib.Path | None = None,
              quorum: int = 2, lease_ms: int = 2500, partition_after: float = 1.5,
              work: pathlib.Path | None = None, keep: bool = False) -> dict:
    started = time.time()
    work = work or pathlib.Path(tempfile.mkdtemp(prefix="kaze-swarm-"))
    build_log = ""
    if binary is None:
        binary, build_log = build_mission(mission, work)
    if build_log:
        return {"mode": mode, "seed": seed, "build_ok": False, "build_log": build_log,
                "seconds": round(time.time() - started, 2)}
    if fault_node < 1 or fault_node > nodes:
        fault_node = (seed % nodes) + 1

    group = "239.255.42.99"
    swarm_port = free_udp_port()
    twin_ports = [free_udp_port() for _ in range(nodes)]
    keys = [node_keypair(seed, n + 1) for n in range(nodes)]
    homes = [slot_position(i, nodes, center_lat, center_lon, radius_m) for i in range(nodes)]

    twins: list[subprocess.Popen] = []
    twin_logs: list[pathlib.Path] = []
    twin_reports: list[pathlib.Path] = []
    try:
        for i in range(nodes):
            lat, lon = homes[i]
            report_path = work / ("twin-%d-%d.json" % (swarm_port, i + 1))
            log_path = work / ("twin-%d-%d.log" % (swarm_port, i + 1))
            if report_path.exists():
                report_path.unlink()
            cmd = [sys.executable, str(TWIN), "--port", str(twin_ports[i]),
                   "--sysid", str(i + 1), "--home-lat", "%.7f" % lat, "--home-lon", "%.7f" % lon,
                   "--seed", str(seed + i), "--scenario", mission.stem,
                   "--speed", str(speed), "--real-timeout", str(max(30.0, timeout)),
                   "--duration", "1200", "--idle-exit", "60", "--report", str(report_path)]
            if mode == "fault" and (i + 1) == fault_node:
                if fault == "motor-cutout":
                    cmd += ["--motor-cutout-at", str(fault_at)]
                elif fault == "packet-loss":
                    cmd += ["--link-loss-at", str(fault_at), "--link-loss-for", "6"]
            with open(log_path, "wb") as fh:
                twins.append(subprocess.Popen(cmd, stdout=fh, stderr=subprocess.STDOUT))
            twin_logs.append(log_path)
            twin_reports.append(report_path)

        twins_up = all(_wait_log_line(twin_logs[i], "listening on", 10.0) for i in range(nodes))

        procs: list[subprocess.Popen] = []
        outs: list[pathlib.Path] = []
        errs: list[pathlib.Path] = []
        envs = []
        for i in range(nodes):
            node = i + 1
            env = dict(os.environ)
            env["KAZE_SITL"] = "udp:127.0.0.1:%d" % twin_ports[i]
            env["KAZE_SITL_TIMEOUT_MS"] = str(int(timeout * 1000))
            env["KAZE_SWARM"] = "1"
            env["KAZE_SWARM_ID"] = str(node)
            env["KAZE_SWARM_PORT"] = str(swarm_port)
            env["KAZE_SWARM_GROUP"] = group
            env["KAZE_SWARM_IF"] = "127.0.0.1"
            env["KAZE_SWARM_QUORUM"] = str(quorum)
            env["KAZE_SWARM_LEASE_MS"] = str(lease_ms)
            env["KAZE_SWARM_BOOT"] = "1"
            env["KAZE_SWARM_POS"] = "%.7f,%.7f,15" % homes[i]
            if os.environ.get("KAZE_SWARM_DEBUG") or mode == "partition":
                env["KAZE_SWARM_DEBUG"] = os.environ.get("KAZE_SWARM_DEBUG", "1")
            for n, (pk_hex, seed_hex) in enumerate(keys):
                env["KAZE_SWARM_KEY_%d" % (n + 1)] = pk_hex
                env["KAZE_SWARM_SK_%d" % (n + 1)] = seed_hex
            env["KAZE_MISSION_SLOT"] = str(i)
            env["KAZE_MISSION_COUNT"] = str(nodes)
            env["KAZE_MISSION_CENTER_LAT"] = str(center_lat)
            env["KAZE_MISSION_CENTER_LON"] = str(center_lon)
            env["KAZE_MISSION_RADIUS_M"] = str(radius_m)
            env["KAZE_MISSION_LEGS"] = str(legs)
            env["KAZE_MISSION_HOLD_ROUNDS"] = str(hold_rounds)
            env["KAZE_MISSION_SQUARE_M"] = str(square_m)
            envs.append(env)
            out_path = work / ("mission-%d-%d.out" % (swarm_port, node))
            err_path = work / ("mission-%d-%d.err" % (swarm_port, node))
            outs.append(out_path)
            errs.append(err_path)

        def spawn(i: int) -> subprocess.Popen:
            with open(outs[i], "wb") as fo, open(errs[i], "wb") as fe:
                return subprocess.Popen([str(binary)], stdout=fo, stderr=fe, env=envs[i])

        for i in range(nodes):
            procs.append(spawn(i))

        if mode == "partition" and partition_after >= 0:
            # Let the group assemble, then stop every node but one. Kaze's
            # stdout is block-buffered when redirected to a file, so the
            # unbuffered swarm debug line is the readiness signal: wait until
            # the survivor has authenticated a frame from every peer. The old
            # fixed sleep raced slow hosts and killed the peers before they
            # had even started, which turned a partition test into a false
            # quorum-loss failure at startup.
            for peer_id in range(2, nodes + 1):
                _wait_log_line(errs[0], "from %d" % peer_id, max(5.0, partition_after + 10.0))
            for i in range(1, nodes):
                if procs[i].poll() is None:
                    procs[i].kill()

        exits: list[int | None] = [None] * nodes
        deadline = time.time() + timeout
        while time.time() < deadline:
            done = True
            for i in range(nodes):
                if exits[i] is None:
                    rc = procs[i].poll()
                    if rc is not None:
                        exits[i] = rc
                    elif mode == "partition" and i != 0:
                        exits[i] = -9
                    else:
                        done = False
            if done:
                break
            time.sleep(0.05)
        for i in range(nodes):
            if exits[i] is None:
                procs[i].kill()
                exits[i] = -9

        # In partition mode the twins of the killed nodes no longer have a
        # mission talking to them; stop them so the run ends when the surviving
        # vehicle has landed instead of waiting out the twin timeout.
        if mode == "partition":
            for i in range(1, nodes):
                if twins[i].poll() is None:
                    twins[i].kill()
        twin_deadline = time.time() + max(20.0, timeout)
        alive = [p for p in twins if p.poll() is None]
        while alive and time.time() < twin_deadline:
            time.sleep(0.05)
            alive = [p for p in twins if p.poll() is None]
        for p in twins:
            if p.poll() is None:
                p.kill()
            p.wait(timeout=5)

        results = []
        for i in range(nodes):
            report = None
            if twin_reports[i].exists():
                try:
                    report = json.loads(twin_reports[i].read_text(encoding="utf-8"))
                except json.JSONDecodeError:
                    report = None
            stdout = outs[i].read_text(encoding="utf-8", errors="replace") if outs[i].exists() else ""
            stderr = errs[i].read_text(encoding="utf-8", errors="replace") if errs[i].exists() else ""
            results.append({
                "node": i + 1,
                "slot": i,
                "exit": exits[i],
                "stdout": stdout.strip().splitlines(),
                "stderr": stderr.strip().splitlines(),
                "report": report,
                "twin_log_tail": (twin_logs[i].read_text(encoding="utf-8", errors="replace").strip().splitlines()[-2:] if twin_logs[i].exists() else []),
            })

        summary = summarize(results, nodes)
        summary.update({
            "mode": mode, "seed": seed, "fault": fault, "fault_node": fault_node,
            "fault_at": fault_at, "build_ok": True, "twins_up": twins_up,
            "swarm_port": swarm_port, "homes": [[round(a, 7), round(b, 7)] for a, b in homes],
            "seconds": round(time.time() - started, 2),
        })
        if not keep:
            shutil.rmtree(work, ignore_errors=True)
        return summary
    finally:
        for p in twins:
            if p.poll() is None:
                try:
                    p.kill()
                    p.wait(timeout=3)
                except Exception:
                    pass


def summarize(results: list[dict], nodes: int) -> dict:
    """Aggregate per-node evidence without hiding any node's failure."""
    sep_values: list[float] = []
    sep_warnings = 0
    quorum_lost: list[int] = []
    rtl_fired = 0
    landed_safe = 0
    violations: list[str] = []
    for r in results:
        for line in r["stdout"]:
            if "SEP OK" in line:
                try:
                    sep_values.append(float(line.rsplit("SEP OK", 1)[1].strip()))
                except ValueError:
                    pass
            if "SEP VIOLATION" in line:
                sep_warnings += 1
            if "QUORUM LOST" in line:
                quorum_lost.append(r["node"])
        rep = r.get("report") or {}
        if rep.get("rtl_fired"):
            rtl_fired += 1
        landing = rep.get("landing_error_m")
        if rep.get("disarmed_at_s") is not None and landing is not None and landing <= 0.5:
            landed_safe += 1
        for v in rep.get("violations") or []:
            # Phase 15 records an injected failsafe itself in `violations`; that
            # is the fault firing, not a flight violation. Keep the rest.
            if str(v) == "real-timeout" and r.get("exit") == -9:
                continue
            if not str(v).startswith("failsafe:"):
                violations.append("node%d:%s" % (r["node"], v))
    return {
        "results": results,
        "nodes": nodes,
        "separation_samples": len(sep_values),
        "separation_min_m": round(min(sep_values), 3) if sep_values else None,
        "separation_warnings": sep_warnings,
        "quorum_lost_nodes": quorum_lost,
        "rtl_fired_nodes": rtl_fired,
        "landed_safe_nodes": landed_safe,
        "violations": violations,
        "all_exit": [r["exit"] for r in results],
    }


def main(argv: list[str]) -> int:
    ap = argparse.ArgumentParser(description="Kaze multi-instance swarm SITL")
    ap.add_argument("--mission", default=str(ROOT / "scripts" / "selftest" / "phase19" / "formation_survey.kaze"))
    ap.add_argument("--mode", default="formation", choices=["formation", "fault", "partition"])
    ap.add_argument("--seed", type=int, default=7)
    ap.add_argument("--fault", default="none", choices=["none", "motor-cutout", "packet-loss"])
    ap.add_argument("--fault-node", type=int, default=0)
    ap.add_argument("--fault-at", type=float, default=12.0)
    ap.add_argument("--nodes", type=int, default=4)
    ap.add_argument("--center-lat", type=float, default=47.6)
    ap.add_argument("--center-lon", type=float, default=8.5)
    ap.add_argument("--radius", type=float, default=35.0)
    ap.add_argument("--legs", type=int, default=4)
    ap.add_argument("--hold-rounds", type=int, default=20)
    ap.add_argument("--square", type=float, default=30.0)
    ap.add_argument("--speed", type=float, default=30.0)
    ap.add_argument("--timeout", type=float, default=90.0)
    ap.add_argument("--quorum", type=int, default=2)
    ap.add_argument("--lease-ms", type=int, default=2500)
    ap.add_argument("--partition-after", type=float, default=1.0)
    ap.add_argument("--work", default="")
    ap.add_argument("--keep", action="store_true")
    ap.add_argument("--out", default="")
    ap.add_argument("--brief", action="store_true")
    a = ap.parse_args(argv)
    work = pathlib.Path(a.work) if a.work else None
    out = run_swarm(pathlib.Path(a.mission), mode=a.mode, seed=a.seed, fault=a.fault,
                    fault_node=a.fault_node, fault_at=a.fault_at, nodes=a.nodes,
                    center_lat=a.center_lat, center_lon=a.center_lon, radius_m=a.radius,
                    legs=a.legs, hold_rounds=a.hold_rounds, square_m=a.square, speed=a.speed, timeout=a.timeout,
                    quorum=a.quorum, lease_ms=a.lease_ms, partition_after=a.partition_after,
                    work=work, keep=a.keep)
    if a.brief:
        brief = {k: v for k, v in out.items() if k != "results"}
        brief["exits"] = out.get("all_exit")
        brief["stderr_tail"] = [r["stderr"][-2:] for r in out.get("results", [])]
        text = json.dumps(brief, sort_keys=True)
    else:
        text = json.dumps(out, sort_keys=True)
    if a.out:
        pathlib.Path(a.out).write_text(text + "\n", encoding="utf-8")
    print(text)
    return 0 if out.get("build_ok") else 2


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
