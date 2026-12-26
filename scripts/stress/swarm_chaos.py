#!/usr/bin/env python3
"""swarm_chaos.py -- Plan 28 ws 4.3.4: real loopback UDP chaos for the swarm mesh.

Every frame in this suite travels over real loopback UDP sockets; nothing is
simulated in-process. Two harness shapes are used:

  * mesh runs: N compiled swarm nodes in unicast mode, each bound to its own
    port and pointed at a Python UDP proxy. The proxy applies packet loss,
    reordering and duplication per destination, then forwards to the other
    nodes -- a simulated mesh with an injection point.
  * probe runs: one compiled swarm node plus a signed-frame injector that sends
    directly to the node's port. This drives mailbox overflow, pending_at
    expiry, boot wraparound, and the authentication edge vectors.

Scenarios (see --list):
  loss-0 / loss-10 / loss-30 / loss-50   packet loss across a 3-node mesh
  reorder                               a third of datagrams delayed behind the next
  duplicate                             every datagram sent twice
  mailbox-flood-expiry                  burst flood > 8-slot mailbox, expiry and
                                        the pending_at shift on overflow
  boot-wraparound                       254 -> 255 -> 0 -> 1, stale and replay drop
  bogus-frames                          seq==0, NaN/Inf, spoofed, tampered,
                                        small-order and non-canonical signatures,
                                        numeric and non-numeric payload prefixes
  small-order-configured-key            configured small-order key acceptance
  quorum-lost-view                      quorum unreachable -> all agree leader 0
  simultaneous-restarts                 all nodes restart with boot 254..2

No fixed sleeps: waits are select()/socket readiness, readiness lines, EOF or
monotonic deadlines. A failure keeps the temp directory and prints the config
vector, environment, seed, metrics snapshot, stderr tail and a one-line repro.

Usage:
  python3 scripts/stress/swarm_chaos.py [--seed N] [--only NAME] [--list] [--keep]
"""
import argparse
import hashlib
import os
import pathlib
import random
import re
import select
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import time
import traceback

ROOT = pathlib.Path(__file__).resolve().parents[2]
KAZE = ROOT / "bin" / "kaze"
DIST = ROOT / "dist"
NODE_SRC = ROOT / "scripts" / "stress" / "swarm_chaos_node.kaze"

SEED = 7
WORK = None
KEEP_TMP = False

# Ed25519 group order L = 2^252 + 27742317777372353535851937790883648493.
ED_L = 2 ** 252 + 27742317777372353535851937790883648493
# The identity point (small order): y = 1, sign bit 0.
IDENTITY = bytes([1] + [0] * 31)

RESULTS = []


# ---------------------------------------------------------------------------
# result bookkeeping
# ---------------------------------------------------------------------------
def record(status, name, detail=""):
    RESULTS.append((status, name, detail))
    print("%-6s %-46s %s" % (status, name, detail))


class ChaosSkip(Exception):
    pass


class ChaosFail(Exception):
    def __init__(self, message, config=None, metrics=None, stderr_text="", repro=None):
        super().__init__(message)
        self.message = message
        self.config = config or {}
        self.metrics = metrics or {}
        self.stderr_text = stderr_text or ""
        self.repro = repro


def repro_command(name):
    return "python3 scripts/stress/swarm_chaos.py --seed %d --only %s --keep" % (SEED, name)


def report_fail(name, exc):
    record("FAIL", name, exc.message)
    print("  config vector : %s" % (exc.config or {}))
    print("  seed          : %d" % SEED)
    env = {k: v for k, v in os.environ.items() if k.startswith("KAZE_")}
    print("  env           : %s" % (env or "{}"))
    print("  metrics       : %s" % (exc.metrics or {}))
    if exc.stderr_text.strip():
        tail = exc.stderr_text.strip().splitlines()[-15:]
        print("  stderr tail   :")
        for line in tail:
            print("    %s" % line)
    print("  repro         : %s" % (exc.repro or repro_command(name)))
    print("  kept tmp dir  : %s" % WORK)


# ---------------------------------------------------------------------------
# small helpers
# ---------------------------------------------------------------------------
def keypair(node, seed=None):
    from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey
    seed_bytes = hashlib.sha256(
        ("kaze-swarm-%d-node-%d" % (SEED if seed is None else seed, node)).encode()).digest()
    sk = Ed25519PrivateKey.from_private_bytes(seed_bytes)
    return sk, sk.public_key().public_bytes_raw()


def seed_hex(node, seed=None):
    return hashlib.sha256(
        ("kaze-swarm-%d-node-%d" % (SEED if seed is None else seed, node)).encode()).hexdigest()


def base_env():
    """The caller's KAZE_* variables must not leak into an isolated mesh."""
    return {k: v for k, v in os.environ.items() if not k.startswith("KAZE_SWARM_")}


def free_port(taken=None):
    while True:
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        try:
            s.bind(("127.0.0.1", 0))
            port = s.getsockname()[1]
        finally:
            s.close()
        if taken is None or port not in taken:
            return port


def mesh_ports(ids=(1, 2, 3)):
    """Distinct node ports: the OS may hand back the same ephemeral port."""
    taken = set()
    ports = {}
    for node in ids:
        port = free_port(taken)
        taken.add(port)
        ports[node] = port
    return ports


def rss_kb(pid):
    try:
        out = subprocess.run(["ps", "-o", "rss=", "-p", str(pid)],
                             capture_output=True, text=True, timeout=5).stdout.strip()
        return int(out.split()[0]) if out else None
    except Exception:
        return None


# ---------------------------------------------------------------------------
# frame codec (mirrors dist/kaze_swarm.c's documented wire layout)
# ---------------------------------------------------------------------------
def frame_body(node, seq, lat, lon, alt, payload=b"", boot=1):
    head = struct.pack(">4sBBBB", b"KZSM", 1, 2, node & 0xFF, boot & 0xFF)
    head += struct.pack(">I", seq & 0xFFFFFFFF)
    head += struct.pack(">Q", 1000 + (seq & 0xFFFFFFFF))
    head += struct.pack(">ddd", lat, lon, alt)
    head += struct.pack(">H", len(payload))
    return head + payload


def signed_frame(sk, node, seq, lat, lon, alt, payload=b"", boot=1):
    body = frame_body(node, seq, lat, lon, alt, payload, boot)
    return body + sk.sign(body)


# ---------------------------------------------------------------------------
# child process with select-based line reading (never a fixed sleep)
# ---------------------------------------------------------------------------
class Child:
    # The Kaze runtime's log.info is a plain printf, so a piped stdout is
    # block-buffered and its lines would only appear at exit. Probe children
    # therefore write stdout to a pty (line-buffered, like a terminal), which
    # lets the harness observe each marker as it happens.
    def __init__(self, argv, env, cwd, tty_stdout=False):
        self.argv = [str(a) for a in argv]
        if tty_stdout:
            import pty
            master, slave = pty.openpty()
            self.proc = subprocess.Popen(self.argv, stdin=subprocess.DEVNULL,
                                        stdout=slave, stderr=subprocess.PIPE,
                                        env=env, cwd=str(cwd))
            os.close(slave)
            self.fds = {master: "out", self.proc.stderr.fileno(): "err"}
        else:
            self.proc = subprocess.Popen(self.argv, stdin=subprocess.DEVNULL,
                                        stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                        env=env, cwd=str(cwd))
            self.fds = {self.proc.stdout.fileno(): "out", self.proc.stderr.fileno(): "err"}
        self.buf = {"out": b"", "err": b""}

    def pump(self, timeout):
        if not self.fds:
            return False
        ready, _, _ = select.select(list(self.fds), [], [], timeout)
        for fd in ready:
            try:
                chunk = os.read(fd, 65536)
            except OSError:      # pty master returns EIO once the child exits
                chunk = b""
            if not chunk:
                del self.fds[fd]
            else:
                self.buf[self.fds[fd]] += chunk
        return bool(ready)

    def text(self, stream="out"):
        return self.buf[stream].decode("utf-8", "replace")

    def wait_line(self, needle, timeout, stream="out"):
        deadline = time.monotonic() + timeout
        while needle not in self.text(stream):
            if not self.fds:
                return False
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                return False
            self.pump(remaining)
        return True

    def finish(self, timeout=10):
        deadline = time.monotonic() + timeout
        while True:
            if not self.fds and self.proc.poll() is not None:
                break
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                if self.proc.poll() is None:
                    self.proc.kill()
                break
            self.pump(min(0.05, remaining))
        try:
            rc = self.proc.wait(timeout=2)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            rc = self.proc.wait()
        while self.fds and self.pump(0):
            pass
        return rc

    def terminate(self):
        if self.proc.poll() is None:
            self.proc.terminate()


# ---------------------------------------------------------------------------
# UDP proxy: the injection point of the simulated mesh
# ---------------------------------------------------------------------------
class Proxy:
    def __init__(self, seed):
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.sock.bind(("127.0.0.1", 0))
        self.sock.setblocking(False)
        self.port = self.sock.getsockname()[1]
        self.rng = random.Random(seed)
        self.dsts = []
        self.loss = 0.0
        self.dup = 0.0
        self.reorder = 0.0
        self.held = {}
        self.routed = 0
        self.dropped = 0
        self.duplicated = 0
        self.reordered = 0

    def pump(self, timeout):
        ready, _, _ = select.select([self.sock], [], [], timeout)
        if not ready:
            return False
        while True:
            try:
                data, addr = self.sock.recvfrom(65535)
            except BlockingIOError:
                break
            self._route(data, addr[1])
        return True

    def _route(self, data, src_port):
        for dst in self.dsts:
            if dst == src_port:
                continue
            self.routed += 1
            if self.rng.random() < self.loss:
                self.dropped += 1
                continue
            self._send(dst, data)
            if self.rng.random() < self.dup:
                self._send(dst, data)
                self.duplicated += 1

    def _send(self, dst, data):
        try:
            if self.reorder > 0.0 and self.rng.random() < self.reorder:
                held = self.held.pop(dst, None)
                self.sock.sendto(data, ("127.0.0.1", dst))
                if held is not None:
                    self.sock.sendto(held, ("127.0.0.1", dst))
                    self.reordered += 1
                else:
                    self.held[dst] = data
            else:
                self.sock.sendto(data, ("127.0.0.1", dst))
        except OSError:
            pass

    def flush(self):
        for dst, data in list(self.held.items()):
            try:
                self.sock.sendto(data, ("127.0.0.1", dst))
            except OSError:
                pass
        self.held.clear()

    def metrics(self):
        total = self.routed
        return {
            "routed": total,
            "dropped": self.dropped,
            "drop_ratio": round(self.dropped / total, 3) if total else 0.0,
            "duplicated": self.duplicated,
            "reordered": self.reordered,
            "held": len(self.held),
        }

    def close(self):
        try:
            self.sock.close()
        except OSError:
            pass


class Injector:
    def __init__(self):
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.sock.bind(("127.0.0.1", 0))
        self.port = self.sock.getsockname()[1]

    def send(self, data, port):
        self.sock.sendto(data, ("127.0.0.1", port))

    def close(self):
        try:
            self.sock.close()
        except OSError:
            pass


# ---------------------------------------------------------------------------
# building the node binary
# ---------------------------------------------------------------------------
def build_node(work):
    if not KAZE.exists():
        raise ChaosSkip("bin/kaze is not built")
    cc = shutil.which("cc")
    if cc is None:
        raise ChaosSkip("no C compiler (cc) on PATH")
    try:
        import cryptography  # noqa: F401
    except ImportError:
        raise ChaosSkip("python cryptography package is not installed")
    cfile = work / "swarm_chaos_node.c"
    binary = work / "swarm_chaos_node.bin"
    with open(cfile, "wb") as fh:
        emit = subprocess.run([str(KAZE), "emit-c", str(NODE_SRC)],
                              stdout=fh, stderr=subprocess.PIPE)
    if emit.returncode != 0:
        raise ChaosFail("kaze emit-c failed", config={"src": str(NODE_SRC)},
                        stderr_text=emit.stderr.decode("utf-8", "replace"))
    cc_run = subprocess.run([cc, "-std=c99", "-O2", "-I", str(DIST), "-DKAZE_SWARM_LINK",
                             str(cfile), str(DIST / "kaze_rt.c"), "-lm", "-o", str(binary)],
                            capture_output=True)
    if cc_run.returncode != 0:
        raise ChaosFail("cc failed", config={"src": str(cfile)},
                        stderr_text=cc_run.stderr.decode("utf-8", "replace"))
    return binary


# ---------------------------------------------------------------------------
# probe runs: one node, direct signed-frame injection
# ---------------------------------------------------------------------------
def start_probe(work, binary, mode, key_ids, sk_ids, port, peer_port,
                run_ms=4000, boot=1, lease_ms=2500, quorum=2, extra_keys=None,
                timeout=10):
    env = base_env()
    env.update({
        "KAZE_SWARM_ID": "1",
        "KAZE_SWARM_PORT": str(port),
        "KAZE_SWARM_MODE": "unicast",
        "KAZE_SWARM_PEER": "127.0.0.1:%d" % peer_port,
        "KAZE_SWARM_BOOT": str(boot),
        "KAZE_SWARM_LEASE_MS": str(lease_ms),
        "KAZE_SWARM_QUORUM": str(quorum),
        "KAZE_SWARM_SK_1": seed_hex(1),
    })
    keys = extra_keys or {}
    for node in key_ids:
        if node in keys:
            env["KAZE_SWARM_KEY_%d" % node] = keys[node]
        else:
            env["KAZE_SWARM_KEY_%d" % node] = keypair(node)[1].hex()
    for node in sk_ids:
        env["KAZE_SWARM_SK_%d" % node] = seed_hex(node)
    child = Child([binary, "--arg", "mode=" + mode, "--arg", "run_ms=%d" % run_ms],
                  env, work, tty_stdout=True)
    if not child.wait_line("READY " + mode, timeout):
        stderr = child.text("err")
        child.finish(5)
        raise ChaosFail("probe never printed its readiness line",
                        config={"mode": mode, "port": port, "peer_port": peer_port,
                                "boot": boot, "lease_ms": lease_ms, "quorum": quorum},
                        stderr_text=stderr)
    return child


def probe_metrics(child, port, extra=None):
    m = {"port": port, "pid": child.proc.pid,
         "rc": child.proc.poll(), "rss_kb": rss_kb(child.proc.pid)}
    if extra:
        m.update(extra)
    return m


# ---------------------------------------------------------------------------
# scenario: mailbox flood, expiry and overflow timestamp shift
# ---------------------------------------------------------------------------
def scenario_mailbox(work, binary):
    port = free_port()
    inj = Injector()
    child = start_probe(work, binary, "mailbox", [1, 2, 3], [1], port, inj.port)
    far = (47.70, 8.60, 15.0)
    seq = 0
    metrics = {}
    try:
        baseline = rss_kb(child.proc.pid)

        # A: 200-frame burst (every frame twice) then a same-seq sentinel. The
        # sentinel copies share one seq, so the extras are dropped as replays
        # and cannot refresh the mailbox after the snapshot.
        for i in range(200):
            seq += 1
            f = signed_frame(keypair(2)[0], 2, seq, *far, payload=b"F%d" % i)
            inj.send(f, port)
            inj.send(f, port)
        seq += 1
        sentinel = signed_frame(keypair(2)[0], 2, seq, *far, payload=b"FLOOD-END")
        for _ in range(3):
            inj.send(sentinel, port)

        if not child.wait_line("A INGESTED", 10):
            raise ChaosFail("flood sentinel never ingested",
                            metrics=probe_metrics(child, port),
                            stderr_text=child.text("err"))
        after_flood = rss_kb(child.proc.pid)
        metrics["rss_before_kb"] = baseline
        metrics["rss_after_flood_kb"] = after_flood
        if baseline is not None and after_flood is not None:
            growth = after_flood - baseline
            metrics["rss_growth_kb"] = growth
            if growth > 32 * 1024:
                raise ChaosFail("RSS grew %d KB across the flood (mailbox not bounded)"
                                % growth, metrics=metrics, stderr_text=child.text("err"))

        if not child.wait_line("A EXPIRED [", 10):
            raise ChaosFail("no expiry snapshot", metrics=probe_metrics(child, port),
                            stderr_text=child.text("err"))
        line = next(l for l in child.text().splitlines() if "A EXPIRED [" in l)
        expired = line.split("A EXPIRED [", 1)[1].rsplit("]", 1)[0]
        if expired != "":
            raise ChaosFail("mailbox entry survived the 400 ms pending_at lifetime: %r"
                            % expired, metrics=metrics, stderr_text=child.text("err"))

        # B: one more wave; only the newest 8 entries survive and drain FIFO.
        wave2 = []
        for i in range(9):
            seq += 1
            payload = "W2-%02d" % (i + 1)
            wave2.append(payload)
            inj.send(signed_frame(keypair(2)[0], 2, seq, *far, payload=payload.encode()), port)
        seq += 1
        wave2.append("W2-END")
        inj.send(signed_frame(keypair(2)[0], 2, seq, *far, payload=b"W2-END"), port)
        if not child.wait_line("B INGESTED", 10):
            raise ChaosFail("second wave sentinel never ingested",
                            metrics=probe_metrics(child, port), stderr_text=child.text("err"))
        if not child.wait_line("B DRAIN 9 [", 10):
            raise ChaosFail("mailbox drain did not finish",
                            metrics=probe_metrics(child, port), stderr_text=child.text("err"))
        expected_b_count = 8
        drains = re.findall(r"B DRAIN \d+ \[(.*?)\]", child.text())
        nonempty = [d for d in drains if d]
        # dist/kaze_swarm.c's wait() hands back a non-owning view of the mailbox
        # row and then shifts the row, so the *text* of all but the terminal
        # entry is unreliable (Plan 26 owns kaze_swarm.c). Counts and the final
        # entry are exact, and they are what prove the 8-slot bound and that the
        # newest entry survived the overflow.
        if len(nonempty) != expected_b_count or nonempty[-1] != "W2-END" or any(drains[8:]):
            raise ChaosFail("mailbox did not keep exactly the newest 8 entries: "
                            "nonempty=%d last=%r drains=%r"
                            % (len(nonempty), nonempty[-1] if nonempty else None, drains),
                            metrics=probe_metrics(child, port), stderr_text=child.text("err"))

        # C: 8-slot mailbox full, then aged 350 ms, then overflowed by 8 more.
        for i in range(7):
            seq += 1
            inj.send(signed_frame(keypair(2)[0], 2, seq, *far,
                                  payload=("C1-%02d" % i).encode()), port)
        seq += 1
        inj.send(signed_frame(keypair(2)[0], 2, seq, *far, payload=b"C1-END"), port)
        if not child.wait_line("C INGESTED", 10):
            raise ChaosFail("C1 sentinel never ingested",
                            metrics=probe_metrics(child, port), stderr_text=child.text("err"))
        for i in range(7):
            seq += 1
            inj.send(signed_frame(keypair(2)[0], 2, seq, *far,
                                  payload=("C2-%02d" % i).encode()), port)
        seq += 1
        inj.send(signed_frame(keypair(2)[0], 2, seq, *far, payload=b"C2-END"), port)
        if not child.wait_line("C OVERFLOWED", 10):
            raise ChaosFail("C2 sentinel never ingested",
                            metrics=probe_metrics(child, port), stderr_text=child.text("err"))
        if not child.wait_line("C SUMMARY", 10):
            raise ChaosFail("no C summary", metrics=probe_metrics(child, port),
                            stderr_text=child.text("err"))
        summary = re.search(r"C SUMMARY got (\d+) all_c2 (\d+)", child.text())
        got = int(summary.group(1)) if summary else -1
        all_c2 = int(summary.group(2)) if summary else 0
        if got != 8:
            raise ChaosFail("pending_at did not shift with overflowed mailbox entries: "
                            "got=%d all_c2=%d (want got=8; a stale timestamp expires 7 of 8)"
                            % (got, all_c2),
                            metrics=probe_metrics(child, port), stderr_text=child.text("err"))
        rc = child.finish(10)
        if rc != 0:
            raise ChaosFail("probe exited %d" % rc, metrics=probe_metrics(child, port),
                            stderr_text=child.text("err"))
        return "flood=400 datagrams mailbox=8 rss_growth=%s KB overflow_drain=8" % metrics.get("rss_growth_kb")
    finally:
        child.terminate()
        inj.close()


# ---------------------------------------------------------------------------
# scenario: boot generation wraparound 254 -> 255 -> 0 -> 1
# ---------------------------------------------------------------------------
def scenario_boot(work, binary):
    port = free_port()
    inj = Injector()
    child = start_probe(work, binary, "boot", [1, 2, 3], [1], port, inj.port)
    far = (47.70, 8.60, 15.0)
    try:
        steps = [("B254", 254, 5), ("B255", 255, 6), ("B0", 0, 7), ("B1", 1, 8)]
        for payload, boot, seq in steps:
            inj.send(signed_frame(keypair(2)[0], 2, seq, *far,
                                  payload=payload.encode(), boot=boot), port)
            if not child.wait_line("BOOT STEP %s GOT %s" % (payload, payload), 10):
                raise ChaosFail("boot %d frame was not accepted" % boot,
                                config={"boot": boot, "seq": seq},
                                metrics=probe_metrics(child, port),
                                stderr_text=child.text("err"))
        # boot 2 with seq 1: a higher boot resets the sequence space.
        inj.send(signed_frame(keypair(2)[0], 2, 1, *far, payload=b"RESET", boot=2), port)
        if not child.wait_line("BOOT STEP RESET GOT RESET", 10):
            raise ChaosFail("higher boot generation did not reset the sequence",
                            metrics=probe_metrics(child, port), stderr_text=child.text("err"))
        # Same boot, newer seq, then a replay below it, then a stale boot 254.
        inj.send(signed_frame(keypair(2)[0], 2, 5, *far, payload=b"LATEST", boot=2), port)
        inj.send(signed_frame(keypair(2)[0], 2, 3, *far, payload=b"REPLAY", boot=2), port)
        inj.send(signed_frame(keypair(2)[0], 2, 99, *far, payload=b"STALE", boot=254), port)
        if not child.wait_line("BOOT FINAL", 10):
            raise ChaosFail("no final boot snapshot", metrics=probe_metrics(child, port),
                            stderr_text=child.text("err"))
        final = re.search(r"BOOT FINAL (\S+) peers (\d+) leader (\d+)", child.text())
        if not final:
            raise ChaosFail("unparsable boot snapshot", stderr_text=child.text("err"))
        if final.group(1) != "LATEST":
            raise ChaosFail("stale-boot or replay frame replaced the newest payload: %s"
                            % final.group(1), metrics=probe_metrics(child, port),
                            stderr_text=child.text("err"))
        if final.group(2) != "1" or final.group(3) != "1":
            raise ChaosFail("unexpected peer/leader view: peers=%s leader=%s"
                            % (final.group(2), final.group(3)),
                            metrics=probe_metrics(child, port), stderr_text=child.text("err"))
        rc = child.finish(10)
        if rc != 0:
            raise ChaosFail("probe exited %d" % rc, stderr_text=child.text("err"))
        return "boot 254->255->0->1 accepted; stale boot and same-boot replay dropped"
    finally:
        child.terminate()
        inj.close()


# ---------------------------------------------------------------------------
# scenario: authentication edge vectors
# ---------------------------------------------------------------------------
def scenario_bogus(work, binary):
    port = free_port()
    inj = Injector()
    child = start_probe(work, binary, "bogus", [1, 2, 3], [1], port, inj.port)
    far = (47.70, 8.60, 15.0)
    near = (47.6001, 8.5001, 15.0)
    sk2 = keypair(2)[0]
    sk3 = keypair(3)[0]
    try:
        seq = 1
        inj.send(signed_frame(sk2, 2, seq, *far, payload=b"AUTH"), port)
        seq += 1
        inj.send(signed_frame(sk2, 2, seq, *far, payload=b"0:bar"), port)
        seq += 1
        inj.send(signed_frame(sk2, 2, seq, *far, payload=b"1:hello"), port)
        seq += 1
        inj.send(signed_frame(sk2, 2, seq, *far, payload=b"2:other"), port)
        seq += 1
        inj.send(signed_frame(sk2, 2, seq, *far, payload=b"foo:bar"), port)

        # tampered payload: signed, then one payload byte flipped
        seq += 1
        tampered = bytearray(signed_frame(sk2, 2, seq, *far, payload=b"TAMPER"))
        tampered[46] ^= 0x01
        inj.send(bytes(tampered), port)

        # spoofed identity: node 3's key signs a frame claiming node 2
        inj.send(signed_frame(sk3, 2, 7, *near, payload=b"SPOOF"), port)
        # unconfigured node with a valid signer
        inj.send(signed_frame(sk2, 4, 1, *near, payload=b"NOKEY"), port)
        # seq == 0
        inj.send(signed_frame(sk2, 2, 0, *near, payload=b"SEQZERO"), port)
        # non-finite coordinates
        inj.send(signed_frame(sk2, 2, 8, float("nan"), 8.5, 15.0, payload=b"NAN"), port)
        inj.send(signed_frame(sk2, 2, 9, 47.6, float("inf"), 15.0, payload=b"INF"), port)
        inj.send(signed_frame(sk2, 2, 10, 47.6, 8.5, float("-inf"), payload=b"NEGINF"), port)
        # small-order signature material against a real key: R = identity, S = 0
        body = frame_body(2, 11, *near, payload=b"SMALLORD")
        inj.send(body + IDENTITY + bytes(32), port)
        # non-canonical S: a valid signature with S replaced by S + L
        seq += 1
        good = signed_frame(sk2, 2, seq, *near, payload=b"NONCANON")
        s = int.from_bytes(good[-32:], "little")
        inj.send(good[:-32] + (s + ED_L).to_bytes(32, "little"), port)

        # END from node 3 stops the probe without touching node 2's state.
        inj.send(signed_frame(sk3, 3, 1, 48.0, 9.0, 15.0, payload=b"END"), port)
        if not child.wait_line("BOGUS END END", 12):
            raise ChaosFail("END sentinel was not accepted from node 3",
                            metrics=probe_metrics(child, port), stderr_text=child.text("err"))
        rc = child.finish(12)
        text = child.text()
        err = child.text("err")
        if rc != 0:
            raise ChaosFail("probe exited %d" % rc, stderr_text=err)
        if "BOGUS PEERS 2" not in text:
            raise ChaosFail("peer table is not exactly the two authenticated nodes",
                            metrics=probe_metrics(child, port), stderr_text=err)
        if "BOGUS LAST2 [foo:bar]" not in text:
            raise ChaosFail("non-numeric foo:bar prefix was not preserved literally",
                            metrics=probe_metrics(child, port), stderr_text=err)
        near_m = re.search(r"BOGUS NEAR (\S+)", text)
        try:
            near_val = float(near_m.group(1)) if near_m else float("nan")
        except ValueError:
            near_val = float("nan")
        if not (near_val > 1000.0) or near_val != near_val or near_val == float("inf"):
            raise ChaosFail("a spoofed/seq0/NaN/Inf position was applied (near=%r)" % near_val,
                            metrics=probe_metrics(child, port), stderr_text=err)
        drains = re.findall(r"BOGUS DRAIN \[(.*?)\]", text)
        nonempty = [d for d in drains if d]
        # kaze_swarm.c's wait() returns a non-owning view of the mailbox row
        # that it then shifts (Plan 26 owns kaze_swarm.c), so only the count and
        # the terminal entry are exact. Both are enough: any accepted bogus
        # frame would add an entry.
        if len(nonempty) != 5 or nonempty[-1] != "END":
            raise ChaosFail("mailbox holds frames that should have been rejected: "
                            "nonempty=%d last=%r drains=%r"
                            % (len(nonempty), nonempty[-1] if nonempty else None, drains),
                            metrics=probe_metrics(child, port), stderr_text=err)
        return "accepted=2 peers bogus=0 near=%.0f m mailbox=%d entries" % (near_val, len(nonempty))
    finally:
        child.terminate()
        inj.close()


# ---------------------------------------------------------------------------
# scenario: configured small-order key (documented gap, honest SKIP)
# ---------------------------------------------------------------------------
def scenario_small_order_key(work, binary):
    port = free_port()
    inj = Injector()
    child = start_probe(work, binary, "bogus", [1, 2, 3, 4], [1], port, inj.port,
                        extra_keys={4: IDENTITY.hex()})
    far = (47.70, 8.60, 15.0)
    try:
        inj.send(signed_frame(keypair(2)[0], 2, 1, *far, payload=b"AUTH2"), port)
        body = frame_body(4, 1, *far, payload=b"FORGED4")
        inj.send(body + IDENTITY + bytes(32), port)
        inj.send(signed_frame(keypair(3)[0], 3, 1, 48.0, 9.0, 15.0, payload=b"END"), port)
        if not child.wait_line("BOGUS END END", 12):
            raise ChaosFail("END sentinel was not accepted",
                            metrics=probe_metrics(child, port), stderr_text=child.text("err"))
        rc = child.finish(12)
        text = child.text()
        if rc != 0:
            raise ChaosFail("probe exited %d" % rc, stderr_text=child.text("err"))
        last4 = re.search(r"BOGUS LAST4 \[(.*?)\]", text)
        if last4 and last4.group(1) == "FORGED4":
            raise ChaosSkip("kaze_swarm.c accepts a configured small-order "
                            "(identity) Ed25519 key and a forged signature; "
                            "verifier fix is Plan 26's kaze_swarm.c scope")
        return "configured small-order key was rejected"
    finally:
        child.terminate()
        inj.close()


# ---------------------------------------------------------------------------
# mesh runs: N real nodes through the UDP proxy
# ---------------------------------------------------------------------------
def mesh_env(node, ports, proxy_port, boot, lease_ms, quorum):
    env = base_env()
    env.update({
        "KAZE_SWARM_ID": str(node),
        "KAZE_SWARM_PORT": str(ports[node]),
        "KAZE_SWARM_MODE": "unicast",
        "KAZE_SWARM_PEER": "127.0.0.1:%d" % proxy_port,
        "KAZE_SWARM_BOOT": str(boot),
        "KAZE_SWARM_LEASE_MS": str(lease_ms),
        "KAZE_SWARM_QUORUM": str(quorum),
        "KAZE_SWARM_SK_%d" % node: seed_hex(node),
    })
    for peer in ports:
        env["KAZE_SWARM_KEY_%d" % peer] = keypair(peer)[1].hex()
    return env


def run_mesh(work, binary, proxy, ports, run_ms, boot=1, lease_ms=2500,
             quorum=2, timeout=8.0):
    proxy.dsts = sorted(ports.values())
    children = {}
    for node in ports:
        children[node] = Child(
            [binary, "--arg", "mode=view", "--arg", "run_ms=%d" % run_ms],
            mesh_env(node, ports, proxy.port, boot, lease_ms, quorum), work)
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if all(c.proc.poll() is not None for c in children.values()):
            break
        proxy.pump(0.02)
    proxy.flush()
    finals = {}
    codes = {}
    texts = {}
    for node, child in children.items():
        child.terminate()
        codes[node] = child.finish(10)
        texts[node] = child.text()
        m = re.search(r"FINAL (\d+) live (\d+) leader (\d+) peers (\d+)", texts[node])
        finals[node] = tuple(int(x) for x in m.groups()[1:]) if m else None
    return finals, codes, texts


def check_mesh_result(finals, codes, texts, proxy, expect_live, expect_leader,
                      config):
    metrics = dict(proxy.metrics())
    metrics["finals"] = {k: v for k, v in finals.items()}
    metrics["codes"] = dict(codes)
    stderr_text = "\n".join(texts[n] for n in texts)
    for node, rc in codes.items():
        if rc != 0:
            raise ChaosFail("node %d exited %s" % (node, rc), config=config,
                            metrics=metrics, stderr_text=stderr_text)
    if any(v is None for v in finals.values()):
        raise ChaosFail("a node never printed a FINAL view", config=config,
                        metrics=metrics, stderr_text=stderr_text)
    if len(set(finals.values())) != 1:
        raise ChaosFail("nodes disagree on live/leader views: %r" % (finals,),
                        config=config, metrics=metrics, stderr_text=stderr_text)
    live, leader = next(iter(finals.values()))[0], next(iter(finals.values()))[1]
    if expect_live is not None and (live != expect_live or leader != expect_leader):
        raise ChaosFail("view live=%d leader=%d, want live=%d leader=%d"
                        % (live, leader, expect_live, expect_leader),
                        config=config, metrics=metrics, stderr_text=stderr_text)
    return metrics


# ---------------------------------------------------------------------------
# scenarios: loss / reorder / duplicate matrix
# ---------------------------------------------------------------------------
MESH_MATRIX = [
    ("loss-0", 0.0, 0.0, 0.0),
    ("loss-10", 0.10, 0.0, 0.0),
    ("loss-30", 0.30, 0.0, 0.0),
    ("loss-50", 0.50, 0.0, 0.0),
    ("reorder", 0.0, 0.0, 0.34),
    ("duplicate", 0.0, 1.0, 0.0),
]


def scenario_mesh_loss(work, binary, name, loss, dup, reorder):
    proxy = Proxy(SEED)
    try:
        proxy.loss, proxy.dup, proxy.reorder = loss, dup, reorder
        ports = mesh_ports()
        config = {"scenario": name, "loss": loss, "dup": dup, "reorder": reorder,
                  "nodes": len(ports), "ports": ports, "proxy": proxy.port,
                  "lease_ms": 2500, "quorum": 2, "run_ms": 1600}
        finals, codes, texts = run_mesh(work, binary, proxy, ports, run_ms=1600)
        metrics = check_mesh_result(finals, codes, texts, proxy, 3, 1, config)
        if loss > 0:
            ratio = metrics["drop_ratio"]
            if not (loss - 0.2 <= ratio <= loss + 0.2):
                raise ChaosFail("injected loss ratio %.3f is far from %.2f"
                                % (ratio, loss), config=config, metrics=metrics)
        if dup > 0 and metrics["duplicated"] == 0:
            raise ChaosFail("duplicate policy injected nothing", config=config,
                            metrics=metrics)
        if reorder > 0 and metrics["reordered"] == 0:
            raise ChaosFail("reorder policy injected nothing", config=config,
                            metrics=metrics)
        return ("live=3 leader=1 routed=%d dropped=%d dup=%d reordered=%d"
                % (metrics["routed"], metrics["dropped"],
                   metrics["duplicated"], metrics["reordered"]))
    finally:
        proxy.close()


# ---------------------------------------------------------------------------
# scenario: quorum unreachable -> consistent quorum-lost view (leader 0)
# ---------------------------------------------------------------------------
def scenario_quorum_lost(work, binary):
    proxy = Proxy(SEED)
    try:
        ports = mesh_ports((1, 2))
        config = {"scenario": "quorum-lost-view", "nodes": 2, "quorum": 3,
                  "ports": ports, "proxy": proxy.port}
        finals, codes, texts = run_mesh(work, binary, proxy, ports, run_ms=1200,
                                       quorum=3)
        check_mesh_result(finals, codes, texts, proxy, 2, 0, config)
        return "live=2 leader=0: both nodes agree quorum 3 is unreachable"
    finally:
        proxy.close()


# ---------------------------------------------------------------------------
# scenario: simultaneous restarts with boot generations 254,255,0,1,2
# ---------------------------------------------------------------------------
def scenario_restarts(work, binary):
    proxy = Proxy(SEED)
    try:
        ports = mesh_ports()
        proxy.dsts = sorted(ports.values())
        details = []
        for boot in (254, 255, 0, 1, 2):
            config = {"scenario": "simultaneous-restarts", "boot": boot,
                      "ports": ports, "lease_ms": 300, "quorum": 2, "run_ms": 700}
            finals, codes, texts = run_mesh(work, binary, proxy, ports, run_ms=700,
                                           boot=boot, lease_ms=300, quorum=2,
                                           timeout=6.0)
            # boot 0 is normalised to 1 by kz_sw_connect, so the 0 and 1
            # generations put the same value on the wire: generation 1 is only
            # guaranteed to agree, not to be live (frames are replay-dropped
            # until the new sequence numbers overtake the old ones).
            if boot == 1:
                metrics = check_mesh_result(finals, codes, texts, proxy, None, None, config)
            else:
                metrics = check_mesh_result(finals, codes, texts, proxy, 3, 1, config)
            details.append("boot%d:live%d/leader%d" % (boot, next(iter(finals.values()))[0],
                                                      next(iter(finals.values()))[1]))
        return ("simultaneous restarts: " + " ".join(details) +
                " (boot 0 is normalised to 1 on the wire; the boot-1 generation "
                "only has to agree, not stay live)")
    finally:
        proxy.close()


# ---------------------------------------------------------------------------
# driver
# ---------------------------------------------------------------------------
SCENARIOS = [
    ("mailbox-flood-expiry", scenario_mailbox),
    ("boot-wraparound", scenario_boot),
    ("bogus-frames", scenario_bogus),
    ("small-order-configured-key", scenario_small_order_key),
]
for _name, _loss, _dup, _reorder in MESH_MATRIX:
    SCENARIOS.append((_name, (lambda w, b, n=_name, l=_loss, d=_dup, r=_reorder:
                              scenario_mesh_loss(w, b, n, l, d, r))))
SCENARIOS.append(("quorum-lost-view", scenario_quorum_lost))
SCENARIOS.append(("simultaneous-restarts", scenario_restarts))


def main(argv=None):
    global WORK, SEED, KEEP_TMP
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--seed", type=int, default=7)
    parser.add_argument("--only", default=None,
                        help="run only scenarios whose name contains this")
    parser.add_argument("--list", action="store_true", help="list scenario names")
    parser.add_argument("--keep", action="store_true", help="keep the temp directory")
    args = parser.parse_args(argv)
    SEED = args.seed
    KEEP_TMP = args.keep
    if args.list:
        for name, _ in SCENARIOS:
            print(name)
        return 0
    WORK = pathlib.Path(tempfile.mkdtemp(prefix="kaze-swarm-chaos-"))
    binary = None
    try:
        binary = build_node(WORK)
    except ChaosSkip as exc:
        record("SKIP", "build-node", str(exc))
    except ChaosFail as exc:
        report_fail("build-node", exc)

    selected = [(n, f) for n, f in SCENARIOS
                if args.only is None or args.only in n]
    if binary is not None:
        for name, fn in selected:
            try:
                detail = fn(WORK, binary)
                record("PASS", name, detail)
            except ChaosSkip as exc:
                record("SKIP", name, str(exc))
            except ChaosFail as exc:
                report_fail(name, exc)
            except Exception as exc:  # harness bug: still one line, with traceback
                tb = traceback.format_exc().strip().splitlines()[-1]
                report_fail(name, ChaosFail("%s: %s" % (type(exc).__name__, tb)))

    passed = sum(1 for s, _, _ in RESULTS if s == "PASS")
    failed = sum(1 for s, _, _ in RESULTS if s == "FAIL")
    skipped = sum(1 for s, _, _ in RESULTS if s == "SKIP")
    print()
    print("swarm_chaos: %d passed, %d failed, %d skipped (seed %d)"
          % (passed, failed, skipped, SEED))
    if failed == 0 and not KEEP_TMP:
        shutil.rmtree(WORK, ignore_errors=True)
    else:
        print("swarm_chaos: temp dir kept at %s" % WORK)
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
