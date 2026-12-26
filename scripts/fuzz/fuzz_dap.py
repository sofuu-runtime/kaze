#!/usr/bin/env python3
"""fuzz_dap.py -- seeded adversarial fuzzing for `kaze lsp --dap` framing.

Default run: 200 deterministic cases (seed 1).  Each case feeds one payload to
`bin/kaze lsp --dap` on stdin and closes stdin, then waits with a bounded
timeout (subprocess.communicate; no sleeps or polling).  Payloads cover:

  * evaluate expressions: "rkaze_arena_used()", "kaze_arena_used()r",
    "kaze_arena_used()" with CRLF/tabs, embedded quotes, huge expressions
  * header abuse: lower-case/duplicate/negative/non-numeric/zero/huge
    Content-Length, LF-only framing, CR-only framing, NUL bytes, 512+ byte
    header lines, missing blank line, short and long bodies
  * malformed JSON bodies, non-object JSON, truncated JSON, deep nesting,
    embedded NUL/high bytes
  * oversized bodies (just under and over the 1 MiB frame cap)

The assertion is only that the adapter never crashes or hangs: the process
must exit with rc 0 (or rc 2 when lldb-dap cannot be started), never a signal,
within the timeout.  On a failing case the payload and a FAILURE.txt are kept
and the exact config vector, metrics snapshot, stderr tail and a one-line
repro are printed.

Usage:
    python3 scripts/fuzz/fuzz_dap.py
    python3 scripts/fuzz/fuzz_dap.py --seed 7
    python3 scripts/fuzz/fuzz_dap.py --only-case 42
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
ALLOWED_RC = {0, 2}
PANIC_MARKERS = (
    b"panic:",
    b"Segmentation fault",
    b"stack overflow",
    b"Aborted",
    b"assertion failed",
    b"Assertion failed",
)

INIT_BODY = json.dumps(
    {
        "seq": 1,
        "type": "request",
        "command": "initialize",
        "arguments": {"adapterID": "kaze", "linesStartAt1": True, "columnsStartAt1": True},
    },
    separators=(",", ":"),
).encode()

EVAL_EXPRESSIONS = [
    "rkaze_arena_used()",
    "kaze_arena_used()r",
    "kaze_arena_used()",
    "kaze_arena_used()\r\n",
    "kaze_arena_used()\t",
    "kaze_arena_used(\"",
    "kaze_arena_used()\\",
    "kaze.fibers.live",
    "kaze_arena_used() " * 2000,
    "a" * 100000,
    "\"quoted\"",
    "a\nb",
    "\x00\x01",
    "((((",
    "kz_dap_arena_used(",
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


def frame(body, header=b"Content-Length: %d\r\n\r\n"):
    if isinstance(body, str):
        body = body.encode()
    if b"%d" in header:
        return header % len(body) + body
    return header + body


def eval_body(expr, seq=2, frame_id=1):
    return json.dumps(
        {
            "seq": seq,
            "type": "request",
            "command": "evaluate",
            "arguments": {"expression": expr, "frameId": frame_id, "context": "repl"},
        },
        separators=(",", ":"),
        ensure_ascii=False,
    ).encode("utf-8", "replace")


def json_body(obj):
    return json.dumps(obj, separators=(",", ":")).encode()


def framing_variants(rng, body):
    n = len(body)
    variants = [
        frame(body),
        frame(body, b"content-length: %d\r\n\r\n"),
        frame(body, b"Content-Length:\t%d\r\n\r\n"),
        frame(body, b"Content-Length: %d\n\n"),
        frame(body, b"Content-Length: %d\r\r"),
        frame(body, b"Content-Type: application/vscode-jsonrpc; charset=utf-8\r\nContent-Length: %d\r\n\r\n"),
        b"Content-Length: %d\r\nContent-Length: %d\r\n\r\n" % (n, n) + body,
        b"Content-Length: %d\r\nContent-Length: 999999\r\n\r\n" % n + body,
        b"Content-Length: %d\r\nContent-Length: -1\r\n\r\n" % n + body,
        b"Content-Length: -%d\r\n\r\n" % n + body,
        b"Content-Length: abc\r\n\r\n" + body,
        b"Content-Length: 0\r\n\r\n" + body,
        b"Content-Length: +%d\r\n\r\n" % n + body,
        b"Content-Length: %d \r\n\r\n" % n + body,
        b"Content-Length : %d\r\n\r\n" % n + body,
        b"Content-Length: %d\r\n\r\n" % (n - 1) + body,
        b"Content-Length: %d\r\n\r\n" % (n + 5) + body,
        frame(body) + body,
        b"\r\n\r\n" + frame(body),
        b"X-Junk: 1\r\n" + frame(body),
        b"Content-Length: %d\x00\r\n\r\n" % n + body,
        b"Content-Length: " + b"9" * 600 + b"\r\n\r\n" + body,
        b"X" * 600 + b"\r\n" + frame(body),
        frame(body) + b"trailing garbage",
        frame(body, b"Content-Length: %d\r\n\r\n\r\n"),
    ]
    return rng.choice(variants)


def oversized_payloads(rng):
    cap = 1 << 20
    choice = rng.randrange(6)
    if choice == 0:  # just under the frame cap, real evaluate request
        expr = "x" * (cap - 200)
        body = eval_body(expr)
        return frame(body)
    if choice == 1:  # just over the frame cap: header is rejected, no read
        return b"Content-Length: %d\r\n\r\n" % (cap + 1) + b"{" * 64
    if choice == 2:  # 2 MiB declared
        return b"Content-Length: 2097152\r\n\r\n" + b"[" * 128
    if choice == 3:  # huge header line without a newline
        return b"Content-Length" + b" " * 5000
    if choice == 4:  # 512 KiB body of nested JSON
        depth = 20000
        body = b"[" * depth + b"]" * depth
        return frame(body)
    # 1 MiB of random-ish bytes behind a correct header
    body = bytes(rng.randrange(256) for _ in range(256)) * (cap // 256)
    return frame(body)


MALFORMED_BODIES = [
    b"",
    b"{",
    b"}",
    b"[]",
    b"null",
    b"true",
    b"\"a string\"",
    b"{\"seq\":}",
    b"{\"seq\":1,\"type\":\"request\"}",
    b"{\"seq\":1,\"command\":\"evaluate\",\"arguments\":{\"expression\":}}",
    b"{\"seq\":1,\"type\":\"request\",\"command\":\"evaluate\",\"arguments\":{\"expression\":\"a\\q\"}}",
    b"{\"seq\":1,\"type\":\"request\",\"command\":\"evaluate\",\"arguments\":{\"expression\":\"unterminated}}",
    b"{\"seq\":1,\"type\":\"request\",\"command\":\"evaluate\",\"arguments\":{\"expression\":\"\\u0000\"}}",
    b"{\"seq\":999999999999999999999999,\"type\":\"request\",\"command\":\"threads\"}",
    b"{\"seq\":-1,\"type\":\"request\",\"command\":\"threads\"}",
    b"{\"seq\":\"x\",\"type\":\"request\",\"command\":\"threads\"}",
    b"{\"seq\":1,\"type\":\"request\",\"command\":\"launch\",\"arguments\":{\"program\":\"/no/such/file.kaze\"}}",
    b"{\"seq\":1,\"type\":\"request\",\"command\":\"launch\",\"arguments\":{\"program\":\"\"}}",
    b"{\"seq\":1,\"type\":\"request\",\"command\":\"evaluate\",\"arguments\":{\"expression\":\"a\\u0000b\"}}",
    b"{\"seq\":1,\"type\":\"request\",\"command\":\"evaluate\",\"arguments\":{\"expression\":\"a\\\"b\"}}",
    b"{\"seq\":1,\"type\":\"request\",\"command\":\"evaluate\",\"arguments\":{\"expression\":\"" + b"\\\"" * 2000 + b"\"}}",
    b"{\"seq\":1,\"type\":\"request\",\"command\":\"setBreakpoints\",\"arguments\":{\"source\":{\"path\":\"../../etc/passwd\"},\"breakpoints\":[{\"line\":-1}]}}",
    b"{\"seq\":1,\"type\":\"request\",\"command\":\"variables\",\"arguments\":{\"variablesReference\":-1}}",
    b"{\"seq\":1,\"type\":\"request\",\"command\":\"stackTrace\",\"arguments\":{\"threadId\":99999999}}",
    b"{\"seq\":1,\"type\":\"request\",\"command\":\"kaze/telemetry\",\"arguments\":{\"frameId\":1}}",
    b"\x00\x01\x02\xff",
    b"\xff\xfe\xfd",
]


def make_case(seed, idx):
    rng = random.Random(seed * 1000003 + idx)
    kind = rng.choices(
        ["eval", "framing", "json", "oversized", "soup", "sequence"],
        weights=[20, 25, 20, 10, 15, 10],
    )[0]
    if kind == "eval":
        expr = rng.choice(EVAL_EXPRESSIONS)
        payload = frame(eval_body(expr))
        if rng.random() < 0.5:
            payload = frame(INIT_BODY) + payload
    elif kind == "framing":
        body = eval_body(rng.choice(EVAL_EXPRESSIONS))
        payload = framing_variants(rng, body)
        if rng.random() < 0.4:
            payload = frame(INIT_BODY) + payload
    elif kind == "json":
        body = rng.choice(MALFORMED_BODIES)
        if rng.random() < 0.5:
            payload = frame(body)
        else:
            payload = frame(INIT_BODY) + frame(body)
    elif kind == "oversized":
        payload = oversized_payloads(rng)
        if rng.random() < 0.5:
            payload = frame(INIT_BODY) + payload
    elif kind == "soup":
        n = rng.randrange(1, 300)
        payload = bytes(rng.randrange(256) for _ in range(n))
        if rng.random() < 0.5:
            payload = frame(INIT_BODY) + payload
    else:  # several frames back to back
        parts = [frame(INIT_BODY)]
        for _ in range(rng.randrange(2, 5)):
            choice = rng.randrange(3)
            if choice == 0:
                parts.append(frame(eval_body(rng.choice(EVAL_EXPRESSIONS), seq=rng.randrange(1, 9))))
            elif choice == 1:
                parts.append(framing_variants(rng, rng.choice(MALFORMED_BODIES)))
            else:
                parts.append(frame(json_body({"seq": rng.randrange(0, 5), "type": "request", "command": "threads"})))
        payload = b"".join(parts)
    return kind, payload


class Metrics:
    def __init__(self):
        self.d = {
            "cases": 0,
            "rc0": 0,
            "rc2": 0,
            "other_rc": 0,
            "crashes": 0,
            "timeouts": 0,
            "max_ms": 0,
            "total_ms": 0,
            "in_bytes": 0,
            "out_bytes": 0,
            "max_out": 0,
        }

    def bump(self, key, n=1):
        self.d[key] = self.d.get(key, 0) + n


def stderr_tail(err, out, limit=2000):
    text = (err or b"") + (b"\n" if err and out else b"") + (out or b"")
    return text[-limit:].decode("utf-8", "replace")


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--seed", type=int, default=1, help="deterministic case seed (default 1)")
    ap.add_argument("--cases", type=int, default=200, help="number of cases (default 200)")
    ap.add_argument("--kaze-bin", default=DEFAULT_BIN, help="kaze binary (default bin/kaze)")
    ap.add_argument("--timeout", type=float, default=15.0, help="per-case timeout seconds")
    ap.add_argument("--only-case", type=int, default=None, help="run a single case index")
    ap.add_argument("--keep", action="store_true", help="keep the workdir even on success")
    ap.add_argument("--verbose", action="store_true")
    args = ap.parse_args()

    if not os.path.isfile(args.kaze_bin):
        print("fuzz_dap: no kaze binary at %s" % args.kaze_bin, file=sys.stderr)
        return 2
    args.kaze_bin = os.path.abspath(args.kaze_bin)
    sha = git_sha(ROOT)
    dirty = git_dirty(ROOT)
    workdir = tempfile.mkdtemp(prefix="kaze-fuzz-dap-")
    cfg = {
        "seed": args.seed,
        "cases": args.cases,
        "git": sha,
        "dirty": dirty,
        "binary": args.kaze_bin,
        "timeout": args.timeout,
        "only_case": args.only_case,
        "workdir": workdir,
    }
    print("fuzz_dap: seed=%d git=%s%s cases=%d bin=%s timeout=%ss" % (
        args.seed, sha, "(dirty)" if dirty else "", args.cases, args.kaze_bin, args.timeout))
    metrics = Metrics()
    failures = []
    t0 = time.monotonic()
    indices = [args.only_case] if args.only_case is not None else range(args.cases)
    for idx in indices:
        if idx < 0 or idx >= args.cases:
            print("fuzz_dap: --only-case %d outside 0..%d" % (idx, args.cases - 1), file=sys.stderr)
            return 2
        kind, payload = make_case(args.seed, idx)
        metrics.bump("cases")
        metrics.bump("in_bytes", len(payload))
        t1 = time.monotonic()
        timed_out = False
        try:
            p = subprocess.run(
                [args.kaze_bin, "lsp", "--dap"],
                input=payload,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                timeout=args.timeout,
            )
            rc, out, err = p.returncode, p.stdout, p.stderr
        except subprocess.TimeoutExpired as exc:
            timed_out = True
            rc, out, err = "timeout", exc.stdout or b"", exc.stderr or b""
        ms = int((time.monotonic() - t1) * 1000)
        metrics.bump("total_ms", ms)
        metrics.d["max_ms"] = max(metrics.d["max_ms"], ms)
        metrics.bump("out_bytes", len(out or b""))
        metrics.d["max_out"] = max(metrics.d["max_out"], len(out or b""))
        why = None
        if timed_out:
            metrics.bump("timeouts")
            why = "timed out after %.1fs (payload %d bytes)" % (args.timeout, len(payload))
        elif rc < 0:
            metrics.bump("crashes")
            why = "killed by signal %d" % (-rc)
        elif rc not in ALLOWED_RC:
            metrics.bump("other_rc")
            why = "unexpected exit code %r" % (rc,)
        else:
            metrics.bump("rc%d" % rc)
            text = (err or b"") + (out or b"")
            for marker in PANIC_MARKERS:
                if marker in text:
                    metrics.bump("crashes")
                    why = "panic marker %r in output" % marker
                    break
        if why is None and (out or b"") and len(out) > 32 * 1024 * 1024:
            why = "stdout grew past 32 MiB (%d bytes)" % len(out)
        if why is None:
            if args.verbose:
                print("PASS case %04d (%s, rc=%s, %dms)" % (idx, kind, rc, ms))
            continue
        failures.append((idx, kind, why, rc, err, out))
        case_dir = os.path.join(workdir, "case-%04d" % idx)
        os.makedirs(case_dir, exist_ok=True)
        with open(os.path.join(case_dir, "payload.bin"), "wb") as fh:
            fh.write(payload)
        detail = (
            "case %d (%s) FAILED: %s\nconfig: %s\nmetrics: %s\nrc: %r\n"
            "--- stderr/stdout tail ---\n%s\n"
            "repro: python3 scripts/fuzz/fuzz_dap.py --seed %d --only-case %d\nartifact: %s\n"
            % (
                idx,
                kind,
                why,
                json.dumps(cfg, sort_keys=True),
                json.dumps(metrics.d, sort_keys=True),
                rc,
                stderr_tail(err, out),
                args.seed,
                idx,
                case_dir,
            )
        )
        print(detail, file=sys.stderr)
        with open(os.path.join(case_dir, "FAILURE.txt"), "w") as fh:
            fh.write(detail)
        if len(failures) >= 10:
            print("fuzz_dap: stopping after 10 failures", file=sys.stderr)
            break
    elapsed = time.monotonic() - t0
    print("fuzz_dap: metrics %s" % json.dumps(metrics.d, sort_keys=True))
    if failures:
        print("fuzz_dap: FAIL (%d failing case(s), %.1fs) -- artifacts kept in %s" % (
            len(failures), elapsed, workdir))
        for idx, kind, why, _rc, _err, _out in failures:
            print("  case %04d %-10s %s" % (idx, kind, why))
        return 1
    print("fuzz_dap: PASS (%d cases, %.1fs)" % (metrics.d["cases"], elapsed))
    if args.keep:
        print("fuzz_dap: workdir kept at %s" % workdir)
    else:
        shutil.rmtree(workdir, ignore_errors=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
