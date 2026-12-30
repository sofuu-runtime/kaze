#!/usr/bin/env python3
"""phase19_auth.py -- prove the swarm mesh rejects unauthenticated frames.

Starts a compiled Kaze swarm_auth_probe as node 1 on loopback multicast, waits
for its readiness line on stderr with a bounded select() (no fixed sleep), then
injects, in order:

  1. a valid Ed25519-signed position frame from node 2 (must be accepted);
  2. the same frame with one bit flipped in its payload (signature invalid;
     must be rejected with E_KAZE_SWARM_AUTH);
  3. a frame claiming node 4, for whom node 1 has no public key (rejected);
  4. 16 bytes of random junk (rejected as a short frame);
  5. a signed seq==0 frame from configured node 3 near the probe (rejected);
  6. a signed NaN-coordinate frame from node 3 (rejected);
  7. a signed frame from node 2 with a non-numeric "foo:bar" payload prefix
     (accepted as the same peer, and the payload must stay literal "foo:bar",
     not be misparsed as target 0 and stripped to "bar").

Asserts the probe observed exactly one peer, that the distance to that peer is
the authentic far position (not the nearby spoofed/near frames), that the
literal payload arrived, and that both rejection reasons appear on stderr.
"""
import hashlib
import math
import os
import pathlib
import select
import socket
import struct
import subprocess
import sys
import tempfile
import time
from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey

ROOT = pathlib.Path(__file__).resolve().parents[1]
KAZE = pathlib.Path(os.environ.get("KAZE_BIN", str(ROOT / "bin" / "kaze")))
DIST = ROOT / "dist"
PROBE_SRC = ROOT / "tests" / "regression" / "swarm_auth_probe_ext.kaze"
READY_TIMEOUT = 5.0


def keypair(seed: int, node: int):
    seed_bytes = hashlib.sha256(("kaze-swarm-%d-node-%d" % (seed, node)).encode()).digest()
    sk = Ed25519PrivateKey.from_private_bytes(seed_bytes)
    return sk, sk.public_key().public_bytes_raw()


def free_port() -> int:
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.bind(("127.0.0.1", 0))
    p = s.getsockname()[1]
    s.close()
    return p


def build(work: pathlib.Path) -> pathlib.Path:
    src = PROBE_SRC
    cfile = work / "probe.c"
    binary = work / "probe.swarm.bin"
    with open(cfile, "wb") as fh:
        emit = subprocess.run([str(KAZE), "emit-c", str(src)], stdout=fh, stderr=subprocess.PIPE)
    if emit.returncode != 0:
        raise SystemExit("emit-c failed: " + emit.stderr.decode())
    cc_name = os.environ.get("CC", "cc")
    cc_extra = os.environ.get("CFLAGS", "").split()
    cc = subprocess.run([cc_name, "-std=c99", "-O2", "-I", str(DIST), "-DKAZE_SWARM_LINK"]
                        + cc_extra +
                        [str(cfile), str(DIST / "kaze_kir_rt.c"), str(DIST / "kaze_rt.c"), "-lm", "-o", str(binary)],
                        capture_output=True)
    if cc.returncode != 0:
        raise SystemExit("cc failed: " + cc.stderr.decode())
    return binary


def frame(sk: Ed25519PrivateKey, node: int, seq: int, lat: float, lon: float, alt: float,
          payload: bytes = b"PROBE", boot: int = 1) -> bytes:
    head = struct.pack(">4sBBBB", b"KZSM", 1, 2, node, boot & 0xff)
    head += struct.pack(">I", seq)
    head += struct.pack(">Q", 1000 + seq)
    head += struct.pack(">ddd", lat, lon, alt)
    head += struct.pack(">H", len(payload))
    body = head + payload
    return body + sk.sign(body)


def wait_for_ready(proc: subprocess.Popen, needle: str, timeout: float):
    """Wait for `needle` on the process stderr with select(); return (ok, text)."""
    fd = proc.stderr.fileno()
    buf = b""
    deadline = time.monotonic() + timeout
    while True:
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            return False, buf.decode("utf-8", "replace")
        ready, _, _ = select.select([fd], [], [], remaining)
        if not ready:
            continue
        try:
            chunk = os.read(fd, 4096)
        except OSError:
            chunk = b""
        if not chunk:
            return False, buf.decode("utf-8", "replace")
        buf += chunk
        if needle.encode() in buf:
            return True, buf.decode("utf-8", "replace")


def drain_fd(fd: int) -> str:
    """Read whatever is left on a pipe after the writer exited (no sleep)."""
    chunks = []
    os.set_blocking(fd, False)
    while True:
        try:
            chunk = os.read(fd, 65536)
        except BlockingIOError:
            break
        if not chunk:
            break
        chunks.append(chunk)
    return b"".join(chunks).decode("utf-8", "replace")


def main() -> int:
    seed = 7
    work = pathlib.Path(tempfile.mkdtemp(prefix="kaze-auth-"))
    binary = build(work)
    port = free_port()
    group, iface = "239.255.42.99", "127.0.0.1"
    keys = {n: keypair(seed, n) for n in (1, 2, 3, 4)}
    env = dict(os.environ)
    env.update({
        "KAZE_SWARM_ID": "1", "KAZE_SWARM_PORT": str(port),
        "KAZE_SWARM_GROUP": group, "KAZE_SWARM_IF": iface,
        "KAZE_SWARM_QUORUM": "1", "KAZE_SWARM_DEBUG": "1",
        "KAZE_SWARM_KEY_1": keys[1][1].hex(),
        "KAZE_SWARM_KEY_2": keys[2][1].hex(),
        "KAZE_SWARM_KEY_3": keys[3][1].hex(),
        "KAZE_SWARM_SK_1": hashlib.sha256(("kaze-swarm-%d-node-1" % seed).encode()).hexdigest(),
    })
    proc = subprocess.Popen([str(binary)], stdin=subprocess.DEVNULL,
                            stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=env)
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_TTL, 1)
    sock.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_LOOP, 1)
    sock.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_IF, socket.inet_aton(iface))
    dst = (group, port)
    ok = True
    try:
        ready, err_text = wait_for_ready(proc, "kaze-swarm: node 1", READY_TIMEOUT)
        if not ready:
            print("FAIL: probe did not announce readiness on stderr within %.1fs" % READY_TIMEOUT)
            print(err_text.strip())
            ok = False
        else:
            good = frame(keys[2][0], 2, 1, 47.70, 8.60, 15.0, b"")  # ~11 km from probe point
            sock.sendto(good, dst)

            tampered = bytearray(good)
            tampered[46] ^= 0x01                                   # flip signature bit, keep body
            sock.sendto(bytes(tampered), dst)

            no_key = frame(keys[3][0], 4, 1, 47.6001, 8.5001, 15.0)
            sock.sendto(no_key, dst)

            sock.sendto(os.urandom(16), dst)

            # Signed seq==0 and NaN frames from a configured but unattacked node 3:
            # both must be rejected before touching the live peer table.
            sock.sendto(frame(keys[3][0], 3, 0, 47.6001, 8.5001, 15.0), dst)
            sock.sendto(frame(keys[3][0], 3, 1, float("nan"), 8.5001, 15.0), dst)

            # Same authenticated peer (node 2), newer seq, literal non-numeric prefix.
            sock.sendto(frame(keys[2][0], 2, 2, 47.70, 8.60, 15.0, b"foo:bar"), dst)

        if ready:
            try:
                proc.wait(timeout=30)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()
                print("FAIL: probe did not exit after the frame sequence")
                ok = False
        else:
            try:
                proc.kill()
                proc.wait(timeout=5)
            except Exception:
                pass
        out = drain_fd(proc.stdout.fileno())
        rest = drain_fd(proc.stderr.fileno())
        text_err = err_text + rest if ready else rest
    finally:
        sock.close()
    print("probe exit:", proc.returncode)
    print(out.strip())
    print(text_err.strip())
    if proc.returncode != 0:
        print("FAIL: probe exited %d" % proc.returncode)
        ok = False
    if "AUTH PROBE peers 1 " not in out:
        print("FAIL: expected exactly one authenticated peer accepted")
        ok = False
    # Distance from probe point (0.0001 deg east/north of centre) to (47.70, 8.60)
    # is about 13 km, not the ~10 m the rejected no-key/seq0/NaN frames claimed.
    line = next((l for l in out.splitlines() if "AUTH PROBE peers" in l), "")
    near = None
    if " near " in line:
        try:
            near = float(line.rsplit(" near ", 1)[1])
        except ValueError:
            near = None
    if near is None or not math.isfinite(near) or near < 1000.0:
        print("FAIL: an unauthenticated/seq0/NaN position was applied (near=%r)" % near)
        ok = False
    if "AUTH PROBE msg foo:bar" not in out:
        print("FAIL: non-numeric prefix payload was not preserved literally as 'foo:bar'")
        ok = False
    if "signature does not verify" not in text_err:
        print("FAIL: tampered frame was not rejected with a signature error")
        ok = False
    if "no configured public key" not in text_err:
        print("FAIL: unconfigured node key was not rejected")
        ok = False
    print("phase19-auth:", "PASS" if ok else "FAIL")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
