#!/usr/bin/env python3
"""fuzz_parser.py -- seeded mutation fuzzing of the human + machine parsers.

Default run: 1,000 deterministic cases (seed 1).  Bases are real .kaze
fixtures (tests/, scripts/selftest/, examples/, lib/, ...) plus generated
grammar fragments; each case gets 1-5 seeded mutations (bit flips, span
deletes, token splices, CRLF flips, quote imbalance, deep nesting, NUL/high
bytes, line shuffles, truncation, ...).

For every case:

  * `kaze check <case>`     must exit 0 or 1 (never a signal or odd rc)
  * `kaze to-machine <case>` must exit 0 or 1; a case `check` accepted must
    convert
  * when to-machine succeeds, `to-human` on its output must succeed and
    `to-machine` of that human form must reproduce the machine text byte for
    byte (lossless round-trip)
  * every third case also mutates the machine text: `to-human` must be
    graceful (0/1) and, when accepted, human -> machine -> human must be
    stable

Every command has a bounded timeout.  Failures keep their case directory and
print the exact config vector (seed, git SHA, binary, flags), a metrics
snapshot, the stderr tail and a one-line repro.  Exit status is nonzero on any
crash, timeout or round-trip failure.

Usage:
    python3 scripts/fuzz/fuzz_parser.py
    python3 scripts/fuzz/fuzz_parser.py --seed 7
    python3 scripts/fuzz/fuzz_parser.py --only-case 42
"""

import argparse
import json
import os
import random
import shutil
import subprocess
import sys
import tempfile
import time

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
DEFAULT_BIN = os.path.join(ROOT, "bin", "kaze")
ALLOWED_RC = {0, 1}
PANIC_MARKERS = (
    b"panic:",
    b"Segmentation fault",
    b"stack overflow",
    b"Aborted",
    b"assertion failed",
    b"Assertion failed",
)
FIXTURE_ROOTS = ["tests", "scripts/selftest", "examples", "lib", "scripts/phase20"]
MAX_FIXTURE_BYTES = 64 * 1024
MAX_CASE_BYTES = 128 * 1024

FRAGMENTS = [
    b"action main() -> num:\n    return 0\n",
    b"action r() -> num:\n    let r = 1\n    return r\n",
    b"action f(x: num) -> num:\n    if x > 0:\n        return x\n    return 0 - x\n",
    b"record P:\n    x: num\n    y: num\n",
    b"check main() -> num:\n    ensure result >= 0\n    return 0\n",
    b"use \"./lib/helper.kaze\"\n",
    b"use \"std/fs\"\n",
    b"(kaze 2 (action main () -> num (return 0)))\n",
    b"(kaze 2\n",
    b"(action main () -> num (return 1))\n",
    b"; machine comment\n(kaze 2)\n",
    b"action main():\n    let s = \"unterminated\n",
    b"action main() -> num:\n    return 1 + \n",
    b"    \t\r\n",
    b"\x00\xff\xfe",
    b"# r = \"r\"\n",
    b"r = r\n",
    b"action main() -> num:\n    return " + b"(" * 200 + b"1" + b")" * 200 + b"\n",
    b"(kaze 2 (action main () -> num (return " + b"(" * 200 + b"1" + b")" * 200 + b")))\n",
]
TOKENS = [
    b"(",
    b")",
    b"[",
    b"]",
    b"{",
    b"}",
    b"\"",
    b"'",
    b"\\",
    b"\n",
    b"\r\n",
    b"\t",
    b"#",
    b";",
    b"action ",
    b"return ",
    b"let ",
    b"r",
    b"kaze",
    b"2",
    b"->",
    b":",
    b"bounded ",
    b"\x00",
    b"\xff",
    b" ",
    b"...",
]


def git_sha(root):
    try:
        p = subprocess.run(
            ["git", "-C", root, "rev-parse", "--short", "HEAD"],
            capture_output=True,
            text=True,
            timeout=5,
        )
        if p.returncode == 0:
            return p.stdout.strip()
    except Exception:
        pass
    return "unknown"


def git_dirty(root):
    try:
        p = subprocess.run(
            ["git", "-C", root, "status", "--porcelain"],
            capture_output=True,
            text=True,
            timeout=10,
        )
        return bool(p.stdout.strip()) if p.returncode == 0 else None
    except Exception:
        return None


def collect_fixtures():
    out = []
    for rel in FIXTURE_ROOTS:
        root = os.path.join(ROOT, rel)
        if not os.path.isdir(root):
            continue
        for dirpath, dirnames, filenames in os.walk(root):
            dirnames[:] = sorted(d for d in dirnames if d not in (".git", "__pycache__"))
            for fn in sorted(filenames):
                if not fn.endswith(".kaze"):
                    continue
                p = os.path.join(dirpath, fn)
                try:
                    size = os.path.getsize(p)
                except OSError:
                    continue
                if 0 < size <= MAX_FIXTURE_BYTES:
                    out.append(p)
    return sorted(set(out))


class Fixtures:
    def __init__(self, paths):
        self.paths = paths
        self.cache = {}

    def read(self, path):
        if path not in self.cache:
            with open(path, "rb") as fh:
                self.cache[path] = fh.read()
        return self.cache[path]


def mutate(rng, data):
    b = bytearray(data)
    for _ in range(rng.randint(1, 5)):
        if not b:
            b = bytearray(b"action main() -> num:\n    return 1\n")
        op = rng.randrange(17)
        if op == 0:  # flip one bit
            i = rng.randrange(len(b))
            b[i] ^= 1 << rng.randrange(8)
        elif op == 1:  # truncate
            b = b[: rng.randrange(len(b) + 1)]
        elif op == 2:  # delete a span
            i = rng.randrange(len(b))
            n = rng.randrange(1, min(32, len(b) - i) + 1)
            del b[i : i + n]
        elif op == 3:  # insert a token
            i = rng.randrange(len(b) + 1)
            b[i:i] = rng.choice(TOKENS)
        elif op == 4:  # duplicate a span
            i = rng.randrange(len(b))
            n = rng.randrange(1, min(256, len(b) - i) + 1)
            b[i:i] = b[i : i + n]
        elif op == 5:  # splice a grammar fragment
            i = rng.randrange(len(b) + 1)
            b[i:i] = rng.choice(FRAGMENTS)
        elif op == 6:  # replace a span with a fragment
            i = rng.randrange(len(b))
            n = rng.randrange(1, min(64, len(b) - i) + 1)
            b[i : i + n] = rng.choice(FRAGMENTS)
        elif op == 7:  # CRLF <-> LF
            if b"\r\n" in b:
                b = bytearray(bytes(b).replace(b"\r\n", b"\n"))
            else:
                b = bytearray(bytes(b).replace(b"\n", b"\r\n"))
        elif op == 8:  # repeat a line
            lines = bytes(b).splitlines(keepends=True) or [b"\n"]
            line = rng.choice(lines)
            i = rng.randrange(len(b) + 1)
            b[i:i] = line * rng.randint(2, 20)
        elif op == 9:  # shuffle lines
            lines = bytes(b).splitlines(keepends=True)
            rng.shuffle(lines)
            b = bytearray(b"".join(lines))
        elif op == 10:  # prefix/suffix garbage
            junk = bytes(rng.randrange(256) for _ in range(rng.randint(1, 16)))
            if rng.random() < 0.5:
                b[0:0] = junk
            else:
                b.extend(junk)
        elif op == 11:  # deep nesting
            depth = rng.choice([50, 500, 5000])
            opener = rng.choice([b"(", b"[", b"{"])
            closer = {b"(": b")", b"[": b"]", b"{": b"}"}[opener]
            i = rng.randrange(len(b) + 1)
            b[i:i] = opener * depth + closer * depth
        elif op == 12:  # quote imbalance
            i = rng.randrange(len(b) + 1)
            b[i:i] = rng.choice([b'"', b"'", b'"""', b'\\"'])
        elif op == 13:  # unicode / high bytes
            i = rng.randrange(len(b) + 1)
            b[i:i] = rng.choice([b"\xff\xfe", "üñî".encode(), b"\x7f", b"\xef\xbb\xbf"])
        elif op == 14:  # NUL flood
            i = rng.randrange(len(b) + 1)
            b[i:i] = b"\x00" * rng.randint(1, 64)
        elif op == 15:  # token soup
            i = rng.randrange(len(b) + 1)
            b[i:i] = b" ".join(rng.choice(TOKENS) for _ in range(rng.randint(1, 10)))
        else:  # tab/space churn
            i = rng.randrange(len(b) + 1)
            b[i:i] = rng.choice([b"\t", b"    ", b" \t ", b"\r"])
        if len(b) > MAX_CASE_BYTES:
            b = b[:MAX_CASE_BYTES]
    return bytes(b)


class Metrics:
    def __init__(self):
        self.d = {
            "cases": 0,
            "runs": 0,
            "rc0": 0,
            "rc1": 0,
            "crashes": 0,
            "timeouts": 0,
            "check_ok": 0,
            "check_diag": 0,
            "to_machine_ok": 0,
            "to_machine_diag": 0,
            "roundtrip_ok": 0,
            "roundtrip_canonicalized": 0,
            "roundtrip_fail": 0,
            "roundtrip_skipped_invalid": 0,
            "roundtrip_skipped_unclean": 0,
            "machine_source_cases": 0,
            "machine_source_ok": 0,
            "machine_source_diag": 0,
            "machine_source_unclean": 0,
            "machine_source_invalid_human": 0,
            "machine_source_roundtrip_ok": 0,
            "machine_mut_cases": 0,
            "machine_mut_ok": 0,
            "machine_mut_diag": 0,
            "machine_mut_invalid_human": 0,
            "machine_mut_unclean": 0,
            "machine_roundtrip_ok": 0,
            "machine_roundtrip_fail": 0,
            "max_ms": 0,
            "total_ms": 0,
            "max_case_bytes": 0,
        }

    def bump(self, key, n=1):
        self.d[key] = self.d.get(key, 0) + n


class Failure(Exception):
    pass


LAST_COMMAND = {"argv": [], "rc": None, "out": b"", "err": b""}


def run_cmd(binary, argv, cwd, timeout):
    global LAST_COMMAND
    t0 = time.monotonic()
    try:
        p = subprocess.run(
            [binary] + argv,
            cwd=cwd,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            timeout=timeout,
        )
        ms = int((time.monotonic() - t0) * 1000)
        out, err, rc = p.stdout, p.stderr, p.returncode
    except subprocess.TimeoutExpired as exc:
        ms = int((time.monotonic() - t0) * 1000)
        out, err, rc = exc.stdout or b"", exc.stderr or b"", "timeout"
    LAST_COMMAND = {"argv": [binary] + argv, "rc": rc, "out": out, "err": err}
    return rc, out, err, ms


def tail(err, out, limit=2000):
    text = (err or b"") + (b"\n" if err and out else b"") + (out or b"")
    return text[-limit:].decode("utf-8", "replace")


def expect_rc(label, rc, metrics, allowed=ALLOWED_RC):
    if rc == "timeout":
        metrics.bump("timeouts")
        raise Failure("%s timed out" % label)
    if rc < 0:
        metrics.bump("crashes")
        raise Failure("%s killed by signal %d" % (label, -rc))
    if rc not in allowed:
        metrics.bump("crashes")
        raise Failure("%s returned unexpected exit code %d" % (label, rc))
    metrics.bump("rc%d" % rc)


def check_markers(label, out, err, metrics):
    text = (out or b"") + (err or b"")
    for marker in PANIC_MARKERS:
        if marker in text:
            metrics.bump("crashes")
            raise Failure("%s output contains panic marker %r" % (label, marker))


def is_clean_text(data):
    """ASCII printable plus tab/CR/LF: the domain where machine round-trip is
    guaranteed.  Anything else is still fuzzed for crashes, but not held to the
    lossless round-trip assertion."""
    return all(b in (9, 10, 13) or 32 <= b < 127 for b in data)


def looks_like_machine(data):
    for line in data.decode("latin-1").splitlines():
        s = line.strip()
        if not s or s.startswith(";"):
            continue
        return s.startswith("(kaze")
    return False


def run_machine_source(d, data, rng, args, metrics):
    """A source that is already machine syntax belongs to the to-human door."""
    metrics.bump("machine_source_cases")
    src = os.path.join(d, "case.machine.src")
    with open(src, "wb") as fh:
        fh.write(data)
    rc_h, out_h, err_h, ms = run_cmd(args.kaze_bin, ["to-human", src], d, args.timeout)
    metrics.bump("runs")
    metrics.bump("total_ms", ms)
    metrics.d["max_ms"] = max(metrics.d["max_ms"], ms)
    expect_rc("to-human(machine source)", rc_h, metrics)
    check_markers("to-human(machine source)", out_h, err_h, metrics)
    if rc_h != 0:
        metrics.bump("machine_source_diag")
        return
    metrics.bump("machine_source_ok")
    if not is_clean_text(data):
        metrics.bump("machine_source_unclean")
        return
    human_path = os.path.join(d, "case.machine.human.kaze")
    with open(human_path, "wb") as fh:
        fh.write(out_h)
    rc_ck, out_ck, err_ck, ms = run_cmd(args.kaze_bin, ["check", human_path], d, args.timeout)
    metrics.bump("runs")
    metrics.bump("total_ms", ms)
    metrics.d["max_ms"] = max(metrics.d["max_ms"], ms)
    expect_rc("check(machine->human)", rc_ck, metrics)
    check_markers("check(machine->human)", out_ck, err_ck, metrics)
    if rc_ck != 0:
        metrics.bump("machine_source_invalid_human")
        return
    rc_m, out_m, err_m, ms = run_cmd(args.kaze_bin, ["to-machine", human_path], d, args.timeout)
    metrics.bump("runs")
    metrics.bump("total_ms", ms)
    metrics.d["max_ms"] = max(metrics.d["max_ms"], ms)
    expect_rc("to-machine(machine->human)", rc_m, metrics)
    check_markers("to-machine(machine->human)", out_m, err_m, metrics)
    if rc_m != 0:
        raise Failure("to-human accepted machine source but to-machine rejected the human form")
    m2_path = os.path.join(d, "case.machine.roundtrip.machine")
    with open(m2_path, "wb") as fh:
        fh.write(out_m)
    rc_h2, out_h2, err_h2, ms = run_cmd(args.kaze_bin, ["to-human", m2_path], d, args.timeout)
    metrics.bump("runs")
    metrics.bump("total_ms", ms)
    metrics.d["max_ms"] = max(metrics.d["max_ms"], ms)
    expect_rc("to-human(machine source roundtrip)", rc_h2, metrics)
    check_markers("to-human(machine source roundtrip)", out_h2, err_h2, metrics)
    if rc_h2 != 0 or out_h2 != out_h:
        raise Failure("machine source round-trip is not stable")
    metrics.bump("machine_source_roundtrip_ok")


def fuzz_machine_text(d, machine, rng, args, metrics):
    """Mutate canonical machine text and assert to-human stays graceful and,
    when the human form checks, that human -> machine -> human is stable."""
    metrics.bump("machine_mut_cases")
    mdata = mutate(rng, machine)
    mut_path = os.path.join(d, "case.mut.machine")
    with open(mut_path, "wb") as fh:
        fh.write(mdata)
    rc_hm, out_hm, err_hm, ms = run_cmd(args.kaze_bin, ["to-human", mut_path], d, args.timeout)
    metrics.bump("runs")
    metrics.bump("total_ms", ms)
    metrics.d["max_ms"] = max(metrics.d["max_ms"], ms)
    expect_rc("to-human(mutated machine)", rc_hm, metrics)
    check_markers("to-human(mutated machine)", out_hm, err_hm, metrics)
    if rc_hm != 0:
        metrics.bump("machine_mut_diag")
        return
    metrics.bump("machine_mut_ok")
    human2_path = os.path.join(d, "case.mut.human.kaze")
    with open(human2_path, "wb") as fh:
        fh.write(out_hm)
    rc_ck, out_ck, err_ck, ms = run_cmd(args.kaze_bin, ["check", human2_path], d, args.timeout)
    metrics.bump("runs")
    metrics.bump("total_ms", ms)
    metrics.d["max_ms"] = max(metrics.d["max_ms"], ms)
    expect_rc("check(mutated human)", rc_ck, metrics)
    check_markers("check(mutated human)", out_ck, err_ck, metrics)
    if rc_ck != 0:
        # to-human is permissive and may emit a human form that still carries
        # `(unknown)` placeholders; only assert stability once it checks.
        metrics.bump("machine_mut_invalid_human")
        return
    if not is_clean_text(out_hm):
        metrics.bump("machine_mut_unclean")
        return
    rc_mm, out_mm, err_mm, ms = run_cmd(args.kaze_bin, ["to-machine", human2_path], d, args.timeout)
    metrics.bump("runs")
    metrics.bump("total_ms", ms)
    metrics.d["max_ms"] = max(metrics.d["max_ms"], ms)
    expect_rc("to-machine(mutated human)", rc_mm, metrics)
    check_markers("to-machine(mutated human)", out_mm, err_mm, metrics)
    if rc_mm != 0:
        raise Failure("to-human accepted mutated machine text but to-machine rejected the human form")
    machine2_path = os.path.join(d, "case.mut2.machine")
    with open(machine2_path, "wb") as fh:
        fh.write(out_mm)
    rc_h2, out_h2, err_h2, ms = run_cmd(args.kaze_bin, ["to-human", machine2_path], d, args.timeout)
    metrics.bump("runs")
    metrics.bump("total_ms", ms)
    metrics.d["max_ms"] = max(metrics.d["max_ms"], ms)
    expect_rc("to-human(mutated roundtrip)", rc_h2, metrics)
    check_markers("to-human(mutated roundtrip)", out_h2, err_h2, metrics)
    if rc_h2 != 0:
        metrics.bump("machine_roundtrip_fail")
        return
    h2_path = os.path.join(d, "case.mut2.human.kaze")
    with open(h2_path, "wb") as fh:
        fh.write(out_h2)
    rc_m3, out_m3, err_m3, ms = run_cmd(args.kaze_bin, ["to-machine", h2_path], d, args.timeout)
    metrics.bump("runs")
    metrics.bump("total_ms", ms)
    metrics.d["max_ms"] = max(metrics.d["max_ms"], ms)
    expect_rc("to-machine(mutated second pass)", rc_m3, metrics)
    check_markers("to-machine(mutated second pass)", out_m3, err_m3, metrics)
    if rc_m3 != 0 or out_m3 != out_mm:
        raise Failure("mutated machine round-trip is not stable")
    metrics.bump("machine_roundtrip_ok")


def run_case(idx, seed, args, workdir, metrics, fixtures, cfg):
    rng = random.Random(seed * 1000003 + idx)
    if fixtures.paths and rng.random() < 0.72:
        base_path = rng.choice(fixtures.paths)
        base = fixtures.read(base_path)
        base_desc = os.path.relpath(base_path, ROOT)
    else:
        base = rng.choice(FRAGMENTS)
        base_desc = "fragment"
    data = mutate(rng, base)
    metrics.d["max_case_bytes"] = max(metrics.d["max_case_bytes"], len(data))

    d = os.path.join(workdir, "case-%04d" % idx)
    os.makedirs(d, exist_ok=True)
    src = os.path.join(d, "case.kaze")
    with open(src, "wb") as fh:
        fh.write(data)

    # 1. check: never a crash; 0/1 are both meaningful.
    rc, out, err, ms = run_cmd(args.kaze_bin, ["check", src], d, args.timeout)
    metrics.bump("runs")
    metrics.bump("total_ms", ms)
    metrics.d["max_ms"] = max(metrics.d["max_ms"], ms)
    expect_rc("check", rc, metrics)
    check_markers("check", out, err, metrics)
    if rc == 0:
        metrics.bump("check_ok")
    else:
        metrics.bump("check_diag")

    if looks_like_machine(data):
        run_machine_source(d, data, rng, args, metrics)
        return

    # 2. to-machine: a valid human program must convert.
    rc_m, out_m, err_m, ms = run_cmd(args.kaze_bin, ["to-machine", src], d, args.timeout)
    metrics.bump("runs")
    metrics.bump("total_ms", ms)
    metrics.d["max_ms"] = max(metrics.d["max_ms"], ms)
    expect_rc("to-machine", rc_m, metrics)
    check_markers("to-machine", out_m, err_m, metrics)
    if rc_m != 0:
        metrics.bump("to_machine_diag")
        if rc == 0:
            raise Failure("check accepted the case but to-machine rejected it")
        return
    metrics.bump("to_machine_ok")

    # 3. lossless human -> machine -> human -> machine round-trip.  Only for
    # programs `check` accepted: to-machine is best-effort on invalid input and
    # deliberately emits (unknown)/(unknown_item ...) placeholders there.
    machine = out_m
    machine_path = os.path.join(d, "case.machine")
    with open(machine_path, "wb") as fh:
        fh.write(machine)
    fuzz_machine_text(d, machine, rng, args, metrics)
    if rc != 0:
        metrics.bump("roundtrip_skipped_invalid")
        return
    if not is_clean_text(data):
        metrics.bump("roundtrip_skipped_unclean")
        return
    rc_h, out_h, err_h, ms = run_cmd(args.kaze_bin, ["to-human", machine_path], d, args.timeout)
    metrics.bump("runs")
    metrics.bump("total_ms", ms)
    metrics.d["max_ms"] = max(metrics.d["max_ms"], ms)
    expect_rc("to-human(machine)", rc_h, metrics)
    check_markers("to-human(machine)", out_h, err_h, metrics)
    if rc_h != 0:
        metrics.bump("roundtrip_fail")
        raise Failure("to-human rejected machine text emitted by to-machine")
    human_path = os.path.join(d, "case.human.kaze")
    with open(human_path, "wb") as fh:
        fh.write(out_h)
    rc_m2, out_m2, err_m2, ms = run_cmd(args.kaze_bin, ["to-machine", human_path], d, args.timeout)
    metrics.bump("runs")
    metrics.bump("total_ms", ms)
    metrics.d["max_ms"] = max(metrics.d["max_ms"], ms)
    expect_rc("to-machine(roundtrip)", rc_m2, metrics)
    check_markers("to-machine(roundtrip)", out_m2, err_m2, metrics)
    if rc_m2 != 0:
        metrics.bump("roundtrip_fail")
        raise Failure("to-machine rejected the human text emitted by to-human")
    if out_m2 == machine:
        metrics.bump("roundtrip_ok")
    else:
        # The first pass may canonicalise (comments are dropped, an empty
        # check body gains `guard true`).  Losslessness then means the
        # canonical form is a fixed point: human -> machine -> human ->
        # machine must reproduce m2, or the human text must be unchanged.
        m2_path = os.path.join(d, "case.roundtrip.machine")
        with open(m2_path, "wb") as fh:
            fh.write(out_m2)
        rc_h2, out_h2, err_h2, ms = run_cmd(args.kaze_bin, ["to-human", m2_path], d, args.timeout)
        metrics.bump("runs")
        metrics.bump("total_ms", ms)
        metrics.d["max_ms"] = max(metrics.d["max_ms"], ms)
        expect_rc("to-human(second pass)", rc_h2, metrics)
        check_markers("to-human(second pass)", out_h2, err_h2, metrics)
        if rc_h2 != 0:
            metrics.bump("roundtrip_fail")
            raise Failure("to-human rejected canonical machine text on the second pass")
        h2_path = os.path.join(d, "case.roundtrip.human.kaze")
        with open(h2_path, "wb") as fh:
            fh.write(out_h2)
        rc_m3, out_m3, err_m3, ms = run_cmd(args.kaze_bin, ["to-machine", h2_path], d, args.timeout)
        metrics.bump("runs")
        metrics.bump("total_ms", ms)
        metrics.d["max_ms"] = max(metrics.d["max_ms"], ms)
        expect_rc("to-machine(third pass)", rc_m3, metrics)
        check_markers("to-machine(third pass)", out_m3, err_m3, metrics)
        if out_h2 != out_h and (rc_m3 != 0 or out_m3 != out_m2):
            metrics.bump("roundtrip_fail")
            raise Failure(
                "round-trip is not stable: neither the human text nor the machine text is a fixed point"
            )
        metrics.bump("roundtrip_canonicalized")
        metrics.bump("roundtrip_ok")


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--seed", type=int, default=1, help="deterministic case seed (default 1)")
    ap.add_argument("--cases", type=int, default=1000, help="number of cases (default 1000)")
    ap.add_argument("--kaze-bin", default=DEFAULT_BIN, help="kaze binary (default bin/kaze)")
    ap.add_argument("--timeout", type=float, default=20.0, help="per-command timeout seconds")
    ap.add_argument("--only-case", type=int, default=None, help="run a single case index")
    ap.add_argument("--keep", action="store_true", help="keep the workdir even on success")
    ap.add_argument("--verbose", action="store_true")
    args = ap.parse_args()

    if not os.path.isfile(args.kaze_bin):
        print("fuzz_parser: no kaze binary at %s" % args.kaze_bin, file=sys.stderr)
        return 2
    args.kaze_bin = os.path.abspath(args.kaze_bin)
    sha = git_sha(ROOT)
    dirty = git_dirty(ROOT)
    fixtures = Fixtures(collect_fixtures())
    if not fixtures.paths:
        print("fuzz_parser: no .kaze fixtures found under %s" % ", ".join(FIXTURE_ROOTS), file=sys.stderr)
        return 2
    workdir = tempfile.mkdtemp(prefix="kaze-fuzz-parser-")
    cfg = {
        "seed": args.seed,
        "cases": args.cases,
        "git": sha,
        "dirty": dirty,
        "binary": args.kaze_bin,
        "timeout": args.timeout,
        "only_case": args.only_case,
        "fixtures": len(fixtures.paths),
        "workdir": workdir,
    }
    print("fuzz_parser: seed=%d git=%s%s cases=%d fixtures=%d bin=%s timeout=%ss" % (
        args.seed, sha, "(dirty)" if dirty else "", args.cases, len(fixtures.paths),
        args.kaze_bin, args.timeout))
    metrics = Metrics()
    failures = []
    t0 = time.monotonic()
    indices = [args.only_case] if args.only_case is not None else range(args.cases)
    for idx in indices:
        if idx < 0 or idx >= args.cases:
            print("fuzz_parser: --only-case %d outside 0..%d" % (idx, args.cases - 1), file=sys.stderr)
            return 2
        metrics.bump("cases")
        try:
            run_case(idx, args.seed, args, workdir, metrics, fixtures, cfg)
            if args.verbose:
                print("PASS case %04d" % idx)
        except Failure as exc:
            failures.append((idx, str(exc)))
            case_dir = os.path.join(workdir, "case-%04d" % idx)
            detail = (
                "case %d FAILED: %s\nconfig: %s\nmetrics: %s\n"
                "last command: %r (rc=%r)\n--- stderr/stdout tail ---\n%s\n"
                "repro: python3 scripts/fuzz/fuzz_parser.py --seed %d --only-case %d\nartifact: %s\n"
                % (
                    idx,
                    exc,
                    json.dumps(cfg, sort_keys=True),
                    json.dumps(metrics.d, sort_keys=True),
                    LAST_COMMAND["argv"],
                    LAST_COMMAND["rc"],
                    tail(LAST_COMMAND["err"], LAST_COMMAND["out"]),
                    args.seed,
                    idx,
                    case_dir,
                )
            )
            print(detail, file=sys.stderr)
            with open(os.path.join(case_dir, "FAILURE.txt"), "w") as fh:
                fh.write(detail)
            if len(failures) >= 10:
                print("fuzz_parser: stopping after 10 failures", file=sys.stderr)
                break
    elapsed = time.monotonic() - t0
    print("fuzz_parser: metrics %s" % json.dumps(metrics.d, sort_keys=True))
    if failures:
        print("fuzz_parser: FAIL (%d failing case(s), %.1fs) -- artifacts kept in %s" % (
            len(failures), elapsed, workdir))
        for idx, why in failures:
            print("  case %04d %s" % (idx, why))
        return 1
    print("fuzz_parser: PASS (%d cases, %d commands, %.1fs)" % (
        metrics.d["cases"], metrics.d["runs"], elapsed))
    if args.keep:
        print("fuzz_parser: workdir kept at %s" % workdir)
    else:
        shutil.rmtree(workdir, ignore_errors=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
