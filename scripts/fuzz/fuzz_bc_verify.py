#!/usr/bin/env python3
"""fuzz_bc_verify.py -- Plan 30 adversarial fuzzing of dist/kaze_bc_verify.c.

Starts from valid `.kazebc` modules (the frozen bytecode goldens plus modules
produced by `kaze compile` for examples/) and mutates them byte-wise:
bit flips, byte overwrites, truncation, trailing garbage, splices, table
count corruption and random garbage. Every case is sent to a persistent C
driver (tests/native/bc_verify_driver.c) linked with the real verifier, often
with a granted capability list.

A case fails if the driver crashes (signal/nonzero exit), emits a status other
than OK/INVALID, emits an INVALID diagnostic with an empty code or message, or
if any seed module is rejected. Run with --asan to build the driver with
AddressSanitizer + UndefinedBehaviorSanitizer and detect memory errors.

    python3 scripts/fuzz/fuzz_bc_verify.py                    # 50000 cases
    python3 scripts/fuzz/fuzz_bc_verify.py --cases 1000 --seed 7
    python3 scripts/fuzz/fuzz_bc_verify.py --asan
"""
import argparse
import glob
import os
import pathlib
import random
import shutil
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parents[2]
DIST = ROOT / "dist"
DEFAULT_BIN = ROOT / "bin" / "kaze"
ALLOWED_CODES = {"E_KAZE_BADCODE", "E_KAZE_CAP_DENIED"}
CAPS = ["log", "drone", "rover", "sensor", "device", "memory", "policy", "ai", "tool", "swarm", "regs"]


IMM_OPS = {0, 20, 21, 22, 26, 27, 29, 31, 32, 44, 46, 47}
ALIASES = {
    "tools": "tool", "agent": "ai", "model": "ai", "llm": "ai",
    "lidar": "sensor", "camera": "sensor", "thermostat": "sensor", "probe": "sensor",
    "fan": "device", "mister": "device", "pump": "device", "relay": "device",
    "valve": "device", "motor": "device", "light": "device",
}
FAMILIES = {"drone", "rover", "sensor", "device", "memory", "policy", "log",
             "alert", "ai", "tool", "swarm", "regs", "host"}


def canon_family(w: str) -> str:
    if w in FAMILIES:
        return w
    if w in ALIASES:
        return ALIASES[w]
    return "device"


def parse_module(data: bytes):
    """Independent format 1/2/4/5 parser used to cross-check accepted fuzz cases."""
    if len(data) < 10 or data[:8] != b"KAZEBC1\x00":
        raise ValueError("bad magic/length")
    pos = 8

    def u8():
        nonlocal pos
        if pos + 1 > len(data):
            raise ValueError("truncated u8")
        v = data[pos]
        pos += 1
        return v

    def u16():
        nonlocal pos
        if pos + 2 > len(data):
            raise ValueError("truncated u16")
        v = int.from_bytes(data[pos:pos + 2], "little")
        pos += 2
        return v

    def u32():
        nonlocal pos
        if pos + 4 > len(data):
            raise ValueError("truncated u32")
        v = int.from_bytes(data[pos:pos + 4], "little")
        pos += 4
        return v

    def text():
        nonlocal pos
        n = u32()
        if n > len(data) - pos:
            raise ValueError("truncated text")
        v = data[pos:pos + n].decode("utf-8", "replace")
        pos += n
        return v

    version = u16()
    if version not in (1, 2, 4, 5):
        raise ValueError("bad version")
    if version >= 4:
        text()
    nneeds = u32()
    if nneeds > 65536:
        raise ValueError("too many needs")
    needs = [text() for _ in range(nneeds)]
    nconsts = u32()
    if nconsts > 1000000:
        raise ValueError("too many consts")
    for _ in range(nconsts):
        k = u8()
        if k == 0:
            if pos + 8 > len(data):
                raise ValueError("truncated f64")
            pos += 8
        elif k == 1:
            text()
        elif k == 2:
            if u8() > 1:
                raise ValueError("bad bool const")
        else:
            raise ValueError("bad const kind")
    ncaps = u32()
    if ncaps > 1000000:
        raise ValueError("too many caps")
    caps = []
    for _ in range(ncaps):
        fam = text()
        op = text()
        argc = u8()
        caps.append((fam, op, argc))
    nitems = u32()
    if nitems > 1000000:
        raise ValueError("too many items")
    codes = []
    for _ in range(nitems):
        tag = u8()
        if tag > 4:
            raise ValueError("bad tag")
        if pos + 8 + 4 + 1 > len(data):
            raise ValueError("truncated item")
        pos += 13
        if version >= 5:
            u16()
        text()
        if version >= 4:
            text()
        nparams = u32()
        if nparams > 255:
            raise ValueError("too many params")
        for _ in range(nparams):
            text()
        ncode = u32()
        if ncode > len(data) // 4 + 1 or pos + ncode * 4 > len(data):
            raise ValueError("truncated code")
        code = [int.from_bytes(data[pos + i * 4:pos + i * 4 + 4], "little")
                for i in range(ncode)]
        pos += ncode * 4
        if version == 2:
            nlm = u32()
            if nlm not in (0, ncode) or pos + nlm * 4 > len(data):
                raise ValueError("bad line map")
            pos += nlm * 4
        codes.append(code)
    if pos != len(data):
        raise ValueError("trailing bytes")
    return version, needs, caps, codes


def independent_verdict(data: bytes, capspec: str):
    """Return None when the verifier's acceptance is consistent with a simple
    independent model, else a reason string."""
    try:
        _version, needs, caps, codes = parse_module(data)
    except Exception as exc:
        return "independent parser rejected an accepted module: %s" % exc
    needed = {canon_family(w) for w in needs}
    for code in codes:
        pc = 0
        while pc < len(code):
            w = code[pc]
            op = w & 0xff
            if op > 71:
                return "accepted module has opcode %d" % op
            if op == 22:
                if pc + 1 >= len(code):
                    return "accepted module has a truncated CallCap"
                imm = code[pc + 1]
                if imm >= len(caps):
                    return "accepted module has CallCap index %d out of range" % imm
                fam = caps[imm][0]
                if fam != "host" and fam not in needed:
                    return "accepted module calls undeclared capability family %s" % fam
            pc += 2 if op in IMM_OPS else 1
    if capspec != "-":
        granted = [] if capspec in ("", "=") else [canon_family(x) for x in capspec.split(",")]
        for f in needed:
            if f not in granted:
                return "accepted module uses ungranted capability family %s" % f
    return None


def read_seed_bytes(path: pathlib.Path) -> bytes:
    raw = path.read_bytes()
    if raw[:8] == b"KAZEBC1\x00":
        return raw
    text = "".join(raw.decode("utf-8", "replace").split())
    try:
        return bytes.fromhex(text)
    except ValueError:
        return b""


def collect_seeds(kaze_bin: pathlib.Path):
    seeds = []
    for p in sorted((ROOT / "scripts" / "selftest" / "bytecode").glob("*.kazebc")):
        b = read_seed_bytes(p)
        if b:
            seeds.append((p.name, b))
    if kaze_bin.is_file():
        for src in sorted((ROOT / "examples").glob("*.kaze"))[:6]:
            r = subprocess.run([str(kaze_bin), "compile", str(src)],
                                capture_output=True, text=True)
            if r.returncode != 0:
                continue
            try:
                b = bytes.fromhex("".join(r.stdout.split()))
            except ValueError:
                continue
            if b:
                seeds.append((src.name, b))
    return seeds


def mutate(rng: random.Random, data: bytes) -> bytes:
    b = bytearray(data)
    kind = rng.randrange(12)
    if kind == 0 and b:
        # bit flip
        for _ in range(rng.randint(1, 4)):
            i = rng.randrange(len(b))
            b[i] ^= 1 << rng.randrange(8)
    elif kind == 1 and b:
        # overwrite bytes
        for _ in range(rng.randint(1, 8)):
            b[rng.randrange(len(b))] = rng.randrange(256)
    elif kind == 2 and b:
        # truncate
        b = b[:rng.randrange(len(b) + 1)]
    elif kind == 3:
        # append garbage
        b += bytes(rng.randrange(256) for _ in range(rng.randint(1, 32)))
    elif kind == 4 and len(b) > 16:
        # splice two regions
        i = rng.randrange(len(b))
        j = rng.randrange(len(b))
        n = rng.randint(1, min(32, len(b) - max(i, j)))
        if n > 0:
            b[i:i + n] = b[j:j + n]
    elif kind == 5 and b:
        # corrupt the header version (bytes 8..9)
        if len(b) >= 10:
            b[8] = rng.randrange(256)
            b[9] = rng.randrange(4)
    elif kind == 6 and len(b) >= 22:
        # corrupt one of the early table counts
        off = rng.choice([10, 14, 18, 22, 26, 30, 34, 38])
        if off + 4 <= len(b):
            b[off:off + 4] = rng.randrange(0, 1 << 20).to_bytes(4, "little")
    elif kind == 7 and b:
        # zero a slice
        i = rng.randrange(len(b))
        n = rng.randint(1, min(16, len(b) - i))
        b[i:i + n] = b"\x00" * n
    elif kind == 8 and b:
        # delete a slice
        i = rng.randrange(len(b))
        n = rng.randint(1, min(16, len(b) - i))
        del b[i:i + n]
    elif kind == 9 and b:
        # insert random bytes
        i = rng.randrange(len(b) + 1)
        b[i:i] = bytes(rng.randrange(256) for _ in range(rng.randint(1, 16)))
    elif kind == 10 and b:
        # overwrite the tail (item code/table) with 0xff
        i = max(0, len(b) - rng.randint(1, min(32, len(b))))
        b[i:] = b"\xff" * (len(b) - i)
    else:
        # pure random garbage, sometimes with a valid magic prefix
        n = rng.randint(0, 256)
        b = bytearray(rng.randrange(256) for _ in range(n))
        if rng.randrange(2) == 0:
            b[:8] = b"KAZEBC1\x00"
            if len(b) < 10:
                b += bytes(10 - len(b))
    return bytes(b)


def pick_caps(rng: random.Random) -> str:
    k = rng.randrange(5)
    if k == 0:
        return "-"
    if k == 1:
        return "="
    n = rng.randint(1, 4)
    return ",".join(rng.sample(CAPS, n))


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--cases", type=int, default=50000)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--kaze-bin", default=str(DEFAULT_BIN))
    ap.add_argument("--asan", action="store_true")
    ap.add_argument("--keep", action="store_true")
    a = ap.parse_args()

    kaze_bin = pathlib.Path(a.kaze_bin)
    seeds = collect_seeds(kaze_bin)
    if not seeds:
        print("fuzz_bc_verify: no seed modules found", file=sys.stderr)
        return 1
    tmp = pathlib.Path(tempfile.mkdtemp(prefix="kaze-fuzz-bc-"))
    driver = tmp / "bc_verify_driver"
    cc = os.environ.get("CC", "cc")
    cmd = [cc, "-std=c99", "-O1", "-I", str(DIST),
           str(ROOT / "tests" / "native" / "bc_verify_driver.c"),
           str(DIST / "kaze_bc_verify.c"), str(DIST / "kaze_rt.c"),
           "-lm", "-o", str(driver)]
    if a.asan:
        cmd[3:3] = ["-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-g"]
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode != 0:
        print("fuzz_bc_verify: driver build failed:\n" + r.stderr, file=sys.stderr)
        shutil.rmtree(tmp, ignore_errors=True)
        return 1

    env = dict(os.environ)
    # LeakSanitizer is not available on macOS; on other hosts leaks fail the run.
    env["ASAN_OPTIONS"] = ("detect_leaks=0" if sys.platform == "darwin" else "detect_leaks=1") + ":abort_on_error=1"
    env["UBSAN_OPTIONS"] = "halt_on_error=1:print_stacktrace=1"
    proc = subprocess.Popen([str(driver)], stdin=subprocess.PIPE,
                             stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                             text=True, bufsize=1, env=env)

    def ask(capspec: str, data: bytes):
        proc.stdin.write(capspec + " " + data.hex() + "\n")
        proc.stdin.flush()
        line = proc.stdout.readline()
        if line == "":
            return None
        return line.rstrip("\n")

    # 1. every seed must verify cleanly
    for name, data in seeds:
        ans = ask("-", data)
        if ans is None or not ans.startswith("OK "):
            print("fuzz_bc_verify: seed %s rejected: %r" % (name, ans), file=sys.stderr)
            proc.kill()
            shutil.rmtree(tmp, ignore_errors=True)
            return 1
    print("fuzz_bc_verify: %d seed module(s) accepted" % len(seeds))

    rng = random.Random(a.seed)
    valid = invalid = 0
    for i in range(a.cases):
        name, base = rng.choice(seeds)
        data = mutate(rng, base)
        capspec = pick_caps(rng)
        ans = ask(capspec, data)
        if ans is None:
            err = proc.stderr.read() if proc.stderr is not None else ""
            print("fuzz_bc_verify: FAIL driver crashed at case %d (seed %s)\n%s"
                  % (i, name, err[-1000:]), file=sys.stderr)
            bad = tmp / ("crash-%d.hex" % i)
            bad.write_bytes(data)
            print("fuzz_bc_verify: saved %s" % bad, file=sys.stderr)
            return 1
        if ans.startswith("OK "):
            problem = independent_verdict(data, capspec)
            if problem is not None:
                print("fuzz_bc_verify: FAIL accepted case %d disagrees with independent check: %s"
                      % (i, problem), file=sys.stderr)
                bad = tmp / ("case-%d.hex" % i)
                bad.write_bytes(data)
                print("fuzz_bc_verify: saved %s (caps=%s)" % (bad, capspec), file=sys.stderr)
                proc.kill()
                return 1
            valid += 1
            continue
        if not ans.startswith("INVALID "):
            print("fuzz_bc_verify: FAIL unexpected driver answer at case %d: %r" % (i, ans), file=sys.stderr)
            proc.kill()
            return 1
        parts = ans.split(" ", 6)
        code = parts[1] if len(parts) > 1 else ""
        message = parts[6] if len(parts) > 6 else ""
        if code not in ALLOWED_CODES or message.strip() == "":
            print("fuzz_bc_verify: FAIL bad diagnostic at case %d: %r" % (i, ans), file=sys.stderr)
            proc.kill()
            return 1
        invalid += 1
    proc.stdin.close()
    rc = proc.wait(timeout=60)
    if rc != 0:
        print("fuzz_bc_verify: FAIL driver exited %d\n%s" % (rc, proc.stderr.read()[-1000:]), file=sys.stderr)
        return 1
    if a.keep:
        print("fuzz_bc_verify: kept %s" % tmp)
    else:
        shutil.rmtree(tmp, ignore_errors=True)
    print("fuzz_bc_verify: PASS (%d cases, %d accepted, %d rejected, %d seeds, seed=%d, asan=%s)"
          % (a.cases, valid, invalid, len(seeds), a.seed, "1" if a.asan else "0"))
    return 0


if __name__ == "__main__":
    sys.exit(main())
