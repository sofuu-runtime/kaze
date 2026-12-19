#!/usr/bin/env python3
"""phase19_auth.py -- prove the swarm mesh rejects unauthenticated frames.

Starts a compiled Kaze swarm_auth_probe as node 1 on loopback multicast, then
injects, in order:

  1. a valid Ed25519-signed position frame from node 2 (must be accepted);
  2. the same frame with one bit flipped in its signature (must be rejected
     with E_KAZE_SWARM_AUTH);
  3. a frame claiming node 4, for whom node 1 has no public key (rejected);
  4. 16 bytes of random junk (rejected as a short frame).

Asserts the probe observed exactly one peer, that the distance to that peer is
the authentic position (not the tampered/nearby one), and that both rejection
reasons appear on stderr.
"""
import hashlib
import os
import pathlib
import socket
import struct
import subprocess
import sys
import tempfile
import time
from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey

ROOT = pathlib.Path(__file__).resolve().parents[1]
KAZE = ROOT / "bin" / "kaze"
DIST = ROOT / "dist"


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
    src = ROOT / "scripts" / "selftest" / "phase19" / "swarm_auth_probe.kaze"
    cfile = work / "probe.c"
    binary = work / "probe.swarm.bin"
    with open(cfile, "wb") as fh:
        emit = subprocess.run([str(KAZE), "emit-c", str(src)], stdout=fh, stderr=subprocess.PIPE)
    if emit.returncode != 0:
        raise SystemExit("emit-c failed: " + emit.stderr.decode())
    cc = subprocess.run(["cc", "-std=c99", "-O2", "-I", str(DIST), "-DKAZE_SWARM_LINK",
                         str(cfile), str(DIST / "kaze_rt.c"), "-lm", "-o", str(binary)],
                        capture_output=True)
    if cc.returncode != 0:
        raise SystemExit("cc failed: " + cc.stderr.decode())
    return binary


def frame(sk: Ed25519PrivateKey, node: int, seq: int, lat: float, lon: float, alt: float) -> bytes:
    payload = b"PROBE"
    head = struct.pack(">4sBBBB", b"KZSM", 1, 2, node, 1)
    head += struct.pack(">I", seq)
    head += struct.pack(">Q", 1000 + seq)
    head += struct.pack(">ddd", lat, lon, alt)
    head += struct.pack(">H", len(payload))
    body = head + payload
    return body + sk.sign(body)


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
    proc = subprocess.Popen([str(binary)], stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=env)
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_TTL, 1)
    sock.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_LOOP, 1)
    sock.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_IF, socket.inet_aton(iface))
    dst = (group, port)
    try:
        time.sleep(0.6)
        good = frame(keys[2][0], 2, 1, 47.70, 8.60, 15.0)   # ~11 km away from probe point
        sock.sendto(good, dst)
        time.sleep(0.15)
        bad = bytearray(good)
        bad[46 + 4] ^= 0x01                                  # tamper with payload, keep sig
        bad = bytes(bad[:46] + b"PROBf" + bytes(bad[51:]))
        sock.sendto(bad, dst)
        time.sleep(0.15)
        no_key = frame(keys[3][0], 4, 1, 47.6001, 8.5001, 15.0)
        sock.sendto(no_key, dst)
        time.sleep(0.15)
        sock.sendto(os.urandom(16), dst)
        time.sleep(0.2)
    finally:
        out, err = proc.communicate(timeout=30)
        sock.close()
    text_out = out.decode("utf-8", "replace")
    text_err = err.decode("utf-8", "replace")
    print("probe exit:", proc.returncode)
    print(text_out.strip())
    print(text_err.strip())
    ok = True
    if proc.returncode != 0:
        print("FAIL: probe exited %d" % proc.returncode)
        ok = False
    if "AUTH PROBE peers 1 " not in text_out:
        print("FAIL: expected exactly one authenticated peer accepted")
        ok = False
    # Distance from probe point (0.0001 deg east/north of centre) to (47.70, 8.60)
    # is about 13 km, not the ~10 m the rejected no-key frame claimed.
    line = next((l for l in text_out.splitlines() if "AUTH PROBE" in l), "")
    near = 0.0
    if " near " in line:
        try:
            near = float(line.rsplit(" near ", 1)[1])
        except ValueError:
            pass
    if near < 1000.0:
        print("FAIL: an unauthenticated position was applied (near=%r)" % near)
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
