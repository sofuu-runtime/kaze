#!/usr/bin/env python3
"""Permanent regression suite for the Batch 1-4 audit fixes (Plan 28 ws 4.6).

Every case is executable and named after the bug it locks in:

  swarm_payload_safe_roger_cr   lib/swarm.kaze compared against "r", not CR
  swarm_auth_probe_ext         tests/regression/swarm_auth_probe_ext.kaze
                               (tampered/no-key/seq=0/NaN/foo:bar rejection)
  dap_expr_crlf                compiler/dap.kaze dap_trim CR + DAP evaluate
  wasm_size_max_overflow       dist/kaze_wasm.c SIZE_MAX alignment/carve wrap
  swarm_pending_at_nan_seq0    dist/kaze_swarm.c pending_at shift, NaN, seq=0
  pkg_inline_table_multi_field compiler/pkg.kaze multi-field { path, version }
  pkg_git_at_manifest          compiler/pkg.kaze git@ is a network dependency
  pkg_url_key_boundary         compiler/pkg.kaze url = vs curl =
  pkg_curl_key_not_url         compiler/pkg.kaze a "curl =" key is not a URL
  pkg_cli_quote_injection      dist/kaze_cli.c pkg add quote/newline/backslash
  pkg_cli_network_schemes      dist/kaze_cli.c pkg add git@/ssh:/ftp:
  try_fiber_and_labels          Plan 29 WS-A1: try in fiber refused, unique try labels
  tensor_try_error_scope       Plan 29 WS-A2: otherwise error scope + no tensor leak
  filter_verdict_paths         Plan 29 WS-B1: filters need explicit verdicts on every path
  pkg_transitive_symlink_escape Plan 29 WS-B2: realpath containment for transitive use
  strict_faults_taint_flags    Plan 29 WS-B3/B4: --strict-faults and --strict-taint
  embed_path_hook              Plan 29 WS-B2: kz_embed_set_path_resolver hook
  verified_bytecode_addon      Plan 30: verify-bc/asm/disasm/run-bc/sign-bc
  run_wasm_sandbox             Plan 30: run-wasm pure compute, fuel/memory/import caps

Usage:
  python3 tests/regression/run.py [case ...]

Exit status is 0 only when every case passed (SKIP counts as not-passed
unless --allow-skip is given). Failures keep their temporary directory and
print the config vector, stderr tail and a repro. No case sleeps:
subprocesses are waited on, sockets are waited on with select(), and the DAP
transcript is read on readiness.
"""
import argparse
import json
import os
import platform
import select
import shlex
import shutil
import subprocess
import sys
import tempfile
import time
import traceback
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
REG = Path(__file__).resolve().parent
KAZE = Path(os.environ.get("KAZE_BIN", str(ROOT / "bin" / "kaze")))
CC = os.environ.get("CC") or shutil.which("cc") or shutil.which("clang") or shutil.which("gcc")
PY = sys.executable


class Skip(Exception):
    """The host lacks a prerequisite; reported as SKIP, never PASS."""


class Fail(Exception):
    def __init__(self, reason, repro=None, out_tail=None, err_tail=None):
        super().__init__(reason)
        self.reason = reason
        self.repro = repro
        self.out_tail = out_tail
        self.err_tail = err_tail


class Ctx:
    def __init__(self, name, tmp):
        self.name = name
        self.tmp = tmp


def tail(text, lines=25):
    if not text:
        return ""
    rows = text.rstrip().splitlines()
    return "\n".join(rows[-lines:])


def shell(argv):
    return " ".join(shlex.quote(str(a)) for a in argv)


def run(argv, cwd=ROOT, env=None, timeout=180, input_text=None):
    """Run a command to completion (no sleeps; the process is waited on)."""
    full_env = dict(os.environ)
    if env:
        full_env.update(env)
    try:
        return subprocess.run(
            [str(a) for a in argv],
            cwd=str(cwd),
            env=full_env,
            input=input_text,
            capture_output=True,
            text=True,
            timeout=timeout,
        )
    except subprocess.TimeoutExpired as exc:
        raise Fail(
            "timed out after %ss" % timeout,
            repro=shell(argv),
            out_tail=tail((exc.stdout or "") if isinstance(exc.stdout, str) else ""),
            err_tail=tail((exc.stderr or "") if isinstance(exc.stderr, str) else ""),
        )


def must(cond, reason, **kwargs):
    if not cond:
        raise Fail(reason, **kwargs)


def must_run(argv, cwd=ROOT, env=None, timeout=180):
    r = run(argv, cwd=cwd, env=env, timeout=timeout)
    if r.returncode != 0:
        raise Fail(
            "command exited %d" % r.returncode,
            repro=shell(argv),
            out_tail=tail(r.stdout),
            err_tail=tail(r.stderr),
        )
    return r


# ---------------------------------------------------------------------------
# Kaze-level cases
# ---------------------------------------------------------------------------

def case_swarm_payload_safe_roger_cr(ctx):
    src = REG / "swarm_payload_safe.kaze"
    r = run([KAZE, "run", src], env={"TMPDIR": str(ctx.tmp)})
    must(r.returncode == 0, "swarm_payload_safe.kaze exited %d" % r.returncode,
         repro=shell([KAZE, "run", src]), out_tail=tail(r.stdout), err_tail=tail(r.stderr))
    must("OK swarm_payload_safe" in r.stdout,
         "fixture did not report OK", out_tail=tail(r.stdout), err_tail=tail(r.stderr))
    return "roger safe; CR, LF and pipe rejected"


def case_swarm_auth_probe_ext(ctx):
    probe = run([PY, "-c", "import cryptography"], cwd=ROOT)
    if probe.returncode != 0:
        raise Skip("python 'cryptography' is not installed")
    argv = [PY, str(ROOT / "scripts" / "phase19_auth.py")]
    r = run(argv, env={"TMPDIR": str(ctx.tmp)}, timeout=180)
    must(r.returncode == 0, "phase19_auth.py exited %d" % r.returncode,
         repro=shell(argv), out_tail=tail(r.stdout), err_tail=tail(r.stderr))
    must("phase19-auth: PASS" in r.stdout,
         "probe did not report PASS", out_tail=tail(r.stdout), err_tail=tail(r.stderr))
    return "authentic accepted; tampered/no-key/seq0/NaN/foo:bar checked"


# ---------------------------------------------------------------------------
# DAP evaluate
# ---------------------------------------------------------------------------

class Dap:
    def __init__(self, cwd, env):
        self.proc = subprocess.Popen(
            [str(KAZE), "lsp", "--dap"],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            cwd=str(cwd),
            env=env,
        )
        os.set_blocking(self.proc.stdout.fileno(), False)
        self.seq = 0
        self.buf = b""

    def send(self, command, arguments=None):
        self.seq += 1
        body = json.dumps(
            {"seq": self.seq, "type": "request", "command": command,
             "arguments": arguments or {}}
        ).encode()
        try:
            self.proc.stdin.write(b"Content-Length: %d\r\n\r\n" % len(body) + body)
            self.proc.stdin.flush()
        except (BrokenPipeError, OSError) as exc:
            raise Fail("debug adapter closed stdin: %r" % (exc,))
        return self.seq

    def read(self, timeout=20.0):
        deadline = time.monotonic() + timeout
        while True:
            if b"\r\n\r\n" in self.buf:
                hdr, rest = self.buf.split(b"\r\n\r\n", 1)
                length = None
                for line in hdr.decode("utf-8", "replace").split("\r\n"):
                    if line.lower().startswith("content-length:"):
                        length = int(line.split(":", 1)[1])
                if length is not None and len(rest) >= length:
                    body = rest[:length]
                    self.buf = rest[length:]
                    try:
                        return json.loads(body)
                    except json.JSONDecodeError:
                        raise Fail("debug adapter sent invalid JSON: %r" % body[:200])
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise Fail("timed out waiting for a DAP message")
            ready, _, _ = select.select([self.proc.stdout], [], [], min(remaining, 0.1))
            if not ready:
                if self.proc.poll() is not None:
                    raise Fail("debug adapter exited early (rc=%s)" % self.proc.poll())
                continue
            data = os.read(self.proc.stdout.fileno(), 65536)
            if not data:
                raise Fail("debug adapter closed stdout")
            self.buf += data

    def request(self, command, arguments=None, timeout=20.0):
        sent = self.send(command, arguments)
        deadline = time.monotonic() + timeout
        while True:
            msg = self.read(max(0.1, deadline - time.monotonic()))
            if msg.get("type") == "response" and msg.get("request_seq") == sent:
                return msg

    def wait_event(self, name, timeout=20.0):
        deadline = time.monotonic() + timeout
        while True:
            msg = self.read(max(0.1, deadline - time.monotonic()))
            if msg.get("type") == "event" and msg.get("event") == name:
                return msg

    def close(self):
        try:
            self.request("disconnect", {}, timeout=5.0)
        except Exception:
            pass
        try:
            self.proc.stdin.close()
        except Exception:
            pass
        try:
            self.proc.terminate()
            self.proc.wait(timeout=5)
        except Exception:
            try:
                self.proc.kill()
            except Exception:
                pass


def lldb_dap_path():
    found = shutil.which("lldb-dap")
    if found:
        return found
    if sys.platform == "darwin" and shutil.which("xcrun"):
        r = subprocess.run(["xcrun", "-f", "lldb-dap"], capture_output=True, text=True)
        if r.returncode == 0 and r.stdout.strip():
            return r.stdout.strip()
    return None


def case_dap_expr_crlf(ctx):
    if lldb_dap_path() is None:
        raise Skip("lldb-dap is not installed")
    source = REG / "dap_expr_fixture.kaze"
    lines = source.read_text().splitlines()
    bp_line = next((i for i, line in enumerate(lines, 1) if "total += n" in line), None)
    must(bp_line is not None, "fixture has no breakpoint line")
    env = dict(os.environ)
    env.setdefault("KAZE_STD_DIR", str(ROOT / "lib"))
    env["TMPDIR"] = str(ctx.tmp)
    dap = Dap(REG, env)
    try:
        init = dap.request("initialize", {
            "adapterID": "kaze", "linesStartAt1": True,
            "columnsStartAt1": True, "pathFormat": "path",
        })
        must(init.get("success") is True, "initialize failed",
             err_tail=tail(json.dumps(init)))
        launch = dap.request("launch", {
            "program": str(source), "args": [], "cwd": str(REG),
            "stopOnEntry": False,
        })
        must(launch.get("success") is True, "launch failed", err_tail=tail(json.dumps(launch)))
        dap.wait_event("initialized")
        bp = dap.request("setBreakpoints", {
            "source": {"path": str(source)},
            "breakpoints": [{"line": bp_line}],
        })
        bps = bp.get("body", {}).get("breakpoints", [])
        must(bp.get("success") is True and len(bps) == 1 and bps[0].get("verified") is True,
             "breakpoint on line %d was not verified" % bp_line,
             err_tail=tail(json.dumps(bp)))
        dap.request("configurationDone", {})
        stopped = dap.wait_event("stopped")
        must(stopped.get("body", {}).get("reason") == "breakpoint",
             "did not stop at the breakpoint")
        tid = stopped["body"]["threadId"]
        stack = dap.request("stackTrace", {"threadId": tid})
        frames = stack.get("body", {}).get("stackFrames", [])
        must(bool(frames), "stackTrace returned no frames")
        frame = frames[0]["id"]
        expressions = ["\t kaze_arena_used() \r\n", "\r\nkaze.fibers.live\t"]
        for expr in expressions:
            resp = dap.request("evaluate", {
                "expression": expr, "frameId": frame, "context": "repl",
            })
            result = resp.get("body", {}).get("result", "")
            must(resp.get("success") is True,
                 "evaluate %r failed" % expr, err_tail=tail(json.dumps(resp)))
            must("= " in result, "evaluate %r returned no value: %r" % (expr, result))
        dap.request("disconnect", {})
    finally:
        dap.close()
    return "CRLF/tab-wrapped telemetry expressions evaluate in a live DAP session"


# ---------------------------------------------------------------------------
# C-level harnesses
# ---------------------------------------------------------------------------

def _compile_and_run(ctx, source, extra, label):
    must(CC is not None, "no C compiler (cc/clang/gcc) on PATH")
    binary = ctx.tmp / label
    argv = [CC, "-std=c99", "-O2", "-I", str(ROOT / "dist"), str(source)] + extra + ["-lm", "-o", str(binary)]
    r = run(argv, timeout=180)
    must(r.returncode == 0, "harness did not compile",
         repro=shell(argv), out_tail=tail(r.stdout), err_tail=tail(r.stderr))
    r = run([binary], timeout=120)
    must(r.returncode == 0, "harness exited %d" % r.returncode,
         repro=shell([binary]), out_tail=tail(r.stdout), err_tail=tail(r.stderr))
    return r


def case_wasm_size_max_overflow(ctx):
    source = REG / "wasm_overflow_harness.c"
    r = _compile_and_run(ctx, source, [str(ROOT / "dist" / "kaze_rt.c"), "-DKAZE_NO_HEAP"], "wasm_overflow")
    must("wasm-overflow: PASS" in r.stdout, "harness did not report PASS",
         out_tail=tail(r.stdout), err_tail=tail(r.stderr))
    return "align8 and carve reject SIZE_MAX without wrapping"


def case_swarm_pending_at_nan_seq0(ctx):
    source = REG / "swarm_hardening_harness.c"
    r = _compile_and_run(ctx, source, [], "swarm_hardening")
    must("swarm-hardening: PASS" in r.stdout, "harness did not report PASS",
         out_tail=tail(r.stdout), err_tail=tail(r.stderr))
    checks = sum(1 for line in r.stdout.splitlines() if line.startswith("PASS "))
    return "%d runtime checks (pending_at shift, NaN, seq=0)" % checks


JSON_TRAP_PROBE = r'''
#include "kaze_rt.h"
#include <stdint.h>
#include <stdio.h>

static uint64_t storage[512];

int main(int argc, char **argv) {
    kaze_arena_t arena;
    void *a;
    void *b;
    int i;
    kaze_arena_init(&arena, storage, sizeof storage);
    a = kmalloc(&arena, 128);
    b = kmalloc(&arena, 256);
    if (a == NULL || b == NULL) return 3;
    printf("ARENA %zu %zu %zu\n", kaze_arena_used(&arena),
           kaze_arena_peak(&arena), kaze_arena_capacity(&arena));
    fflush(stdout);
    kaze_trace_reset();
    if (argc > 1 && argv[1][0] == 'w') {
        for (i = 0; i < 40; i++) kaze_trace_push("wrap_fn", i + 1, "wrap");
    } else {
        kaze_trace_push("outer_fn", 11, "entry");
        kaze_trace_push("inner_fn", 22, "capability");
    }
    kaze_trace_set_last_cap("memory", "read");
    (void)kaze_trap(KAZE_ERR_OOM, "simulated \"oom\"\nsecond line");
    return 70;
}
'''


def case_runtime_json_trap_diagnostics(ctx):
    must(CC is not None, "no C compiler (cc/clang/gcc) on PATH")
    probe_c = ctx.tmp / "json_trap_probe.c"
    probe_bin = ctx.tmp / "json_trap_probe"
    probe_c.write_text(JSON_TRAP_PROBE)
    build = [CC, "-std=c99", "-O2", "-w", "-I", str(ROOT / "dist"),
             str(probe_c), str(ROOT / "dist" / "kaze_rt.c"), "-lm",
             "-o", str(probe_bin)]
    r = run(build, timeout=180)
    must(r.returncode == 0, "json trap probe did not compile",
         repro=shell(build), err_tail=tail(r.stderr))

    # 1. Opt-in JSON on stderr: valid one-line JSON with code, phase, message,
    #    arena used/peak/cap, last capability and ordered trace ring.
    r = run([probe_bin], env={"KAZE_ERR_FORMAT": "json", "KAZE_TRAP_TRACE": "0"})
    must(r.returncode == 70, "probe exited %d, expected 70" % r.returncode)
    must(r.stderr.count("\n") == 1, "JSON trap was not one line: %r" % r.stderr,
         err_tail=tail(r.stderr))
    try:
        rec = json.loads(r.stderr)
    except json.JSONDecodeError as exc:
        raise Fail("trap stderr is not valid JSON: %s" % exc, err_tail=tail(r.stderr))
    must(rec.get("code") == "E_KAZE_OOM", "wrong JSON code: %r" % rec.get("code"))
    must(rec.get("phase") == "runtime", "wrong JSON phase: %r" % rec.get("phase"))
    must(rec.get("message") == "simulated \"oom\"\nsecond line",
         "JSON message escaping changed: %r" % rec.get("message"))
    must(rec.get("arena_used") == 384 and rec.get("arena_peak") == 384
         and rec.get("arena_cap") == 4096,
         "arena fields wrong: used=%r peak=%r cap=%r" % (
             rec.get("arena_used"), rec.get("arena_peak"), rec.get("arena_cap")))
    must(rec.get("last_cap") == "memory.read",
         "last_cap wrong: %r" % rec.get("last_cap"))
    trace = rec.get("trace")
    must(isinstance(trace, list) and len(trace) == 3,
         "trace should hold 2 frames + kaze_trap: %r" % (trace,))
    must(trace[0] == {"fn": "outer_fn", "line": 11}
         and trace[1] == {"fn": "inner_fn", "line": 22}
         and trace[2].get("fn") == "kaze_trap" and trace[2].get("line", 0) > 0,
         "trace order/content wrong: %r" % (trace,))

    # 2. Ring buffer wraps at exactly 32 slots, oldest first.
    r = run([probe_bin, "wrap"], env={"KAZE_ERR_FORMAT": "json"})
    must(r.returncode == 70, "wrap probe exited %d, expected 70" % r.returncode)
    rec = json.loads(r.stderr)
    trace = rec.get("trace", [])
    must(len(trace) == 32, "trace ring length %d, expected 32" % len(trace))
    must(trace[0] == {"fn": "wrap_fn", "line": 10}
         and trace[30] == {"fn": "wrap_fn", "line": 40}
         and trace[31].get("fn") == "kaze_trap",
         "trace ring did not wrap oldest-first: first=%r last=%r" % (
             trace[0], trace[-1]))

    # 3. Default human-readable output stays one CODE: message line (plus the
    #    message's own newline), with no JSON; KAZE_TRAP_TRACE=1 prints trace.
    r = run([probe_bin], env={"KAZE_ERR_FORMAT": "human", "KAZE_TRAP_TRACE": "0"})
    must(r.returncode == 70, "human probe exited %d, expected 70" % r.returncode)
    must(r.stderr.startswith('E_KAZE_OOM: simulated "oom"\nsecond line\n'),
         "default human trap output changed: %r" % r.stderr)
    must('{"code"' not in r.stderr, "human output unexpectedly contained JSON")
    r = run([probe_bin], env={"KAZE_ERR_FORMAT": "human", "KAZE_TRAP_TRACE": "1"})
    must(r.returncode == 70, "trace probe exited %d, expected 70" % r.returncode)
    must("  trace: outer_fn:11 (entry)" in r.stderr
         and "  trace: inner_fn:22 (capability)" in r.stderr
         and "  trace: kaze_trap:" in r.stderr,
         "KAZE_TRAP_TRACE=1 did not print the trace", err_tail=tail(r.stderr))

    # 4. End-to-end emitted program trap: KAZE_ERR_FORMAT=json on E_KAZE_DIV0.
    div0 = ROOT / "tests" / "neg" / "cases" / "div0.kaze"
    emit = run([KAZE, "emit-c", str(div0)])
    must(emit.returncode == 0, "emit-c div0 failed",
         err_tail=tail(emit.stderr))
    div0_c = ctx.tmp / "div0.c"
    div0_c.write_text(emit.stdout)
    div0_bin = ctx.tmp / "div0"
    build = [CC, "-std=c99", "-O2", "-w", "-I", str(ROOT / "dist"),
             str(div0_c), str(ROOT / "dist" / "kaze_kir_rt.c"),
             str(ROOT / "dist" / "kaze_rt.c"), "-lm",
             "-o", str(div0_bin)]
    r = run(build, timeout=180)
    must(r.returncode == 0, "div0 emit did not compile",
         repro=shell(build), err_tail=tail(r.stderr))
    r = run([div0_bin], env={"KAZE_ERR_FORMAT": "json", "KAZE_TRAP_TRACE": "0"})
    must(r.returncode == 70, "div0 json trap exited %d, expected 70" % r.returncode)
    rec = json.loads(r.stderr)
    must(rec.get("code") == "E_KAZE_DIV0" and rec.get("phase") == "runtime",
         "div0 JSON code/phase wrong: %r" % (rec,))
    must(isinstance(rec.get("message"), str) and rec.get("message"),
         "div0 JSON message empty")
    must(isinstance(rec.get("trace"), list) and rec["trace"]
         and rec["trace"][-1].get("fn") == "kaze_trap",
         "div0 JSON trace missing kaze_trap: %r" % (rec.get("trace"),))
    for key in ("arena_used", "arena_peak", "arena_cap"):
        must(isinstance(rec.get(key), int), "div0 JSON lacks integer %s" % key)
    r = run([div0_bin], env={"KAZE_ERR_FORMAT": "human", "KAZE_TRAP_TRACE": "0"})
    must(r.returncode == 70 and "E_KAZE_DIV0:" in r.stderr
         and '{"code"' not in r.stderr,
         "div0 default human trap output changed: rc=%d stderr=%r" % (
             r.returncode, r.stderr))
    return "JSON trap diagnostics, 32-slot trace ring, arena peak, human fallback"


# ---------------------------------------------------------------------------
# Package manifest / CLI cases
# ---------------------------------------------------------------------------

def write_project(tmp, deps_text, local_dirs=()):
    proj = tmp / "proj"
    (proj / "src").mkdir(parents=True, exist_ok=True)
    (proj / "src" / "main.kaze").write_text("action main() -> num:\n    return 0\n")
    for name in local_dirs:
        dep = proj / "vendor" / name / "src"
        dep.mkdir(parents=True, exist_ok=True)
        (dep / "lib.kaze").write_text(
            "action %s_ping() -> num:\n    return 1\n" % name.replace("-", "_")
        )
    (proj / "kaze.toml").write_text(
        "[package]\n"
        "name = \"regress\"\n"
        "version = \"0.1.0\"\n"
        "entry = \"src/main.kaze\"\n"
        "\n"
        "[dependencies]\n" + deps_text
    )
    return proj


def pkg_lock(proj, expect_ok=True):
    argv = [KAZE, "pkg", "lock", "--manifest", proj / "kaze.toml"]
    r = run(argv)
    if expect_ok:
        must(r.returncode == 0, "kaze pkg lock exited %d" % r.returncode,
             repro=shell(argv), out_tail=tail(r.stdout), err_tail=tail(r.stderr))
    return r


def case_pkg_inline_table_multi_field(ctx):
    proj = write_project(
        ctx.tmp,
        "rover = { path = \"vendor/rover\", version = \"0.1.0\" }\n"
        "trailer = { version = \"2.0\", path = \"vendor/trailer\" }\n",
        local_dirs=("rover", "trailer"),
    )
    pkg_lock(proj)
    lock = (proj / "kaze.lock").read_text()
    for want in ("vendor/rover/src/lib.kaze", "vendor/trailer/src/lib.kaze"):
        must(want in lock, "kaze.lock is missing %s" % want)
    argv = [KAZE, "pkg", "verify", "--manifest", proj / "kaze.toml"]
    r = must_run(argv)
    must("kaze pkg verify: ok" in r.stdout, "verify did not report ok",
         out_tail=tail(r.stdout), err_tail=tail(r.stderr))
    return "path is extracted from multi-field inline tables in either order"


def _expect_network_rejection(proj, dep_line):
    (proj / "kaze.toml").write_text(
        "[package]\nname = \"regress\"\nversion = \"0.1.0\"\nentry = \"src/main.kaze\"\n"
        "\n[dependencies]\n" + dep_line + "\n"
    )
    r = pkg_lock(proj, expect_ok=False)
    must(r.returncode != 0, "network dependency was accepted: %s" % dep_line,
         out_tail=tail(r.stdout), err_tail=tail(r.stderr))
    combined = (r.stdout or "") + (r.stderr or "")
    must("E_KAZE_PKG_UNVERIFIED" in combined,
         "missing E_KAZE_PKG_UNVERIFIED for %s" % dep_line,
         out_tail=tail(r.stdout), err_tail=tail(r.stderr))
    must("ambient network access" in combined,
         "dependency was not classified as network: %s" % dep_line,
         out_tail=tail(r.stdout), err_tail=tail(r.stderr))


def case_pkg_git_at_manifest(ctx):
    proj = write_project(ctx.tmp, "")
    _expect_network_rejection(proj, "gitdep = \"git@github.com:owner/repo.git\"")
    return "git@ manifest dependency is refused as ambient network access"


def case_pkg_url_key_boundary(ctx):
    proj = write_project(ctx.tmp, "")
    _expect_network_rejection(proj, "webdep = { url=\"https://example.com/x.tgz\" }")
    return "url= (no space) is still recognized as a URL key"


def case_pkg_curl_key_not_url(ctx):
    proj = write_project(
        ctx.tmp,
        "curldep = { path = \"vendor/curl\", curl = \"offline mirror\" }\n",
        local_dirs=("curl",),
    )
    pkg_lock(proj)
    lock = (proj / "kaze.lock").read_text()
    must("vendor/curl/src/lib.kaze" in lock, "curl dependency did not resolve locally")
    return "\"curl =\" is not mistaken for a \"url =\" key"


def case_pkg_cli_quote_injection(ctx):
    proj = write_project(ctx.tmp, "", local_dirs=("dep",))
    manifest = proj / "kaze.toml"
    before = manifest.read_text()
    bad = [
        ("evil\"name", "dep"),
        ("evil", "bad\npath"),
        ("evil", "bad\\path"),
    ]
    for name, dep in bad:
        argv = [KAZE, "pkg", "add", name, dep, "--manifest", manifest]
        r = run(argv)
        must(r.returncode != 0, "pkg add accepted %r %r" % (name, dep),
             out_tail=tail(r.stdout), err_tail=tail(r.stderr))
        must("disallowed characters" in r.stderr,
             "pkg add did not name the disallowed characters for %r" % (dep,),
             err_tail=tail(r.stderr))
        must(manifest.read_text() == before,
             "manifest changed after a rejected pkg add (%r)" % (dep,))
    argv = [KAZE, "pkg", "add", "good", "vendor/dep", "--manifest", manifest]
    must_run(argv)
    must("good = { path = \"vendor/dep\" }" in manifest.read_text(),
         "a valid pkg add did not append the dependency")
    return "quote, newline and backslash injection refused without writing"


def case_pkg_cli_network_schemes(ctx):
    proj = write_project(ctx.tmp, "", local_dirs=("dep",))
    manifest = proj / "kaze.toml"
    before = manifest.read_text()
    for dep in ("git@github.com:owner/repo.git", "ssh://host/repo", "ftp://host/repo"):
        argv = [KAZE, "pkg", "add", "netdep", dep, "--manifest", manifest]
        r = run(argv)
        must(r.returncode != 0, "pkg add accepted network dependency %s" % dep,
             out_tail=tail(r.stdout), err_tail=tail(r.stderr))
        must("ambient network access" in r.stderr,
             "pkg add did not classify %s as network" % dep, err_tail=tail(r.stderr))
        must(manifest.read_text() == before,
             "manifest changed after a rejected network add (%s)" % dep)
    return "git@, ssh: and ftp: dependencies are refused offline"


def case_pkg_lock_needs_tamper(ctx):
    proj = write_project(ctx.tmp, "kit = { path = \"vendor/kit\" }\n", local_dirs=("kit",))
    with open(proj / "kaze.toml", "a", encoding="utf-8") as fh:
        fh.write("\n[capabilities]\nallow = [\"log\"]\n")
    (proj / "vendor" / "kit" / "src" / "lib.kaze").write_text(
        "needs: log\n\naction kit_ping() -> num:\n    return 1\n")
    pkg_lock(proj)
    lock_path = proj / "kaze.lock"
    lock = lock_path.read_text()
    must('needs = ["log"]' in lock,
         "kaze.lock did not record the dependency needs list: %s" % lock)
    lock_path.write_text(lock.replace('needs = ["log"]', "needs = []", 1))
    argv = [KAZE, "pkg", "verify", "--manifest", proj / "kaze.toml"]
    r = run(argv)
    combined = (r.stdout or "") + (r.stderr or "")
    must(r.returncode != 0 and "E_KAZE_PKG_UNVERIFIED" in combined
         and "needs list in kaze.lock does not match" in combined,
         "a hand-edited needs list was accepted (rc=%d): %s" % (r.returncode, combined[-300:]),
         repro=shell(argv), out_tail=tail(r.stdout), err_tail=tail(r.stderr))
    return "hand-edited needs list refused (E_KAZE_PKG_UNVERIFIED)"


def case_pkg_symlink_escape(ctx):
    outside = ctx.tmp / "outside"
    (outside / "src").mkdir(parents=True)
    (outside / "src" / "lib.kaze").write_text(
        "action kit_ping() -> num:\n    return 1\n")
    proj = write_project(ctx.tmp, "kit = { path = \"vendor/link\" }\n", local_dirs=())
    (proj / "vendor").mkdir(exist_ok=True)
    (proj / "vendor" / "link").symlink_to(outside, target_is_directory=True)
    argv = [KAZE, "pkg", "lock", "--manifest", proj / "kaze.toml"]
    r = run(argv)
    combined = (r.stdout or "") + (r.stderr or "")
    must(r.returncode != 0 and "E_KAZE_PKG_UNVERIFIED" in combined
         and "outside the project root" in combined,
         "a symlinked dependency escaping the root was accepted (rc=%d): %s"
         % (r.returncode, combined[-300:]),
         repro=shell(argv), out_tail=tail(r.stdout), err_tail=tail(r.stderr))
    return "symlinked dependency escaping the project root refused"


def case_dap_launch_errors(ctx):
    import importlib.util
    spec = importlib.util.spec_from_file_location(
        "dap_transcript", ROOT / "scripts" / "phase20" / "dap_transcript.py")
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    bad = ctx.tmp / "bad.kaze"
    bad.write_text("action main(:\n    return 1\n")
    missing = ctx.tmp / "missing.kaze"
    for path, want in ((missing, "E_KAZE_IO"), (bad, "E_KAZE_PARSE")):
        adapter = mod.Adapter(str(KAZE), str(ctx.tmp))
        try:
            init = adapter.request("initialize", {
                "adapterID": "kaze", "linesStartAt1": True,
                "columnsStartAt1": True, "pathFormat": "path"}, timeout=10.0)
            must(init.get("success") is True, "initialize failed",
                 out_tail=tail(json.dumps(init)))
            launch = adapter.request("launch", {
                "program": str(path), "args": [], "cwd": str(ctx.tmp),
                "stopOnEntry": False}, timeout=10.0)
        except TimeoutError:
            raise Fail("DAP launch of %s timed out (no matching response)" % path.name)
        finally:
            adapter.close()
        must(launch.get("success") is False,
             "DAP launch of %s returned success=%r" % (path.name, launch.get("success")),
             out_tail=tail(json.dumps(launch)))
        must(launch.get("command") == "launch",
             "DAP error response lacked command=launch: %s" % launch,
             out_tail=tail(json.dumps(launch)))
        must(want in str(launch.get("message", "")),
             "DAP error response missing %s: %s" % (want, launch.get("message")),
             out_tail=tail(json.dumps(launch)))
    return "missing and syntax-error launches return structured E_KAZE_* errors"


def case_try_otherwise_parity(ctx):
    rec_src = (
        "needs: drone\n\n"
        "action main() -> num:\n"
        "    try:\n"
        "        arm drone\n"
        "        return 1\n"
        "    otherwise with err:\n"
        "        return 42\n"
    )
    unc_src = (
        "needs: sensor\n\n"
        "action main() -> num:\n"
        "    try:\n"
        "        let t = sensor.temperature()\n"
        "        return t\n"
        "    otherwise:\n"
        "        return 99\n"
    )
    rec = ctx.tmp / "try_recoverable.kaze"
    unc = ctx.tmp / "try_uncatchable.kaze"
    rec.write_text(rec_src)
    unc.write_text(unc_src)
    dist = ROOT / "dist"
    env_sitl = {"KAZE_SITL": "udp:missingport"}
    # C99: a catchable SITL error is recovered; an uncatchable cap read exits 70.
    r = must_run([KAZE, "emit-c", str(rec)])
    (ctx.tmp / "rec.c").write_text(r.stdout)
    must_run([CC, "-O0", "-std=c99", "-w", "-I", str(dist), "-DKAZE_SITL_LINK",
              str(ctx.tmp / "rec.c"), str(dist / "kaze_kir_rt.c"),
              str(dist / "kaze_mavlink.c"),
              str(dist / "kaze_rt.c"), "-lm", "-o", str(ctx.tmp / "rec")])
    rr = run([str(ctx.tmp / "rec")], env=env_sitl)
    must(rr.returncode == 0 and rr.stdout.strip() == "42",
         "C99 try recovery printed %r rc=%d" % (rr.stdout, rr.returncode),
         err_tail=tail(rr.stderr))
    u = must_run([KAZE, "emit-c", str(unc)])
    (ctx.tmp / "unc.c").write_text(u.stdout)
    must_run([CC, "-O0", "-std=c99", "-w", "-I", str(dist),
              str(ctx.tmp / "unc.c"), str(dist / "kaze_kir_rt.c"),
              str(dist / "kaze_rt.c"), "-lm",
              "-o", str(ctx.tmp / "unc")])
    ur = run([str(ctx.tmp / "unc")])
    must(ur.returncode == 70 and "E_CAP_MISSING" in (ur.stderr or "")
         and ur.stdout.strip() != "99",
         "C99 try swallowed an uncatchable cap read (rc=%d out=%r err=%r)"
         % (ur.returncode, ur.stdout, ur.stderr[-120:]))
    # ASan/UBSan: same recovery, no faults.
    must_run([CC, "-O0", "-std=c99", "-w", "-I", str(dist), "-DKAZE_SITL_LINK",
              "-fsanitize=address,undefined", str(ctx.tmp / "rec.c"),
              str(dist / "kaze_kir_rt.c"),
              str(dist / "kaze_mavlink.c"), str(dist / "kaze_rt.c"), "-lm",
              "-o", str(ctx.tmp / "rec_asan")])
    ar = run([str(ctx.tmp / "rec_asan")],
             env=dict(env_sitl, ASAN_OPTIONS="detect_leaks=0"))
    must(ar.returncode == 0 and ar.stdout.strip() == "42",
         "ASan try recovery printed %r rc=%d" % (ar.stdout, ar.returncode),
         err_tail=tail(ar.stderr))
    # VM: a host callback failure in the recovery set is caught; E_CAP_DENIED is not.
    must_run([CC, "-O1", "-std=c99", "-w", "-I", str(dist),
              str(REG / "try_vm_harness.c"), str(dist / "kaze_vm.c"),
              str(dist / "kaze_bc_verify.c"),
              str(dist / "kaze_rt.c"), "-lm", "-o", str(ctx.tmp / "vmprobe")])
    for src, mode, expect in ((rec, "recover", "value=42"),
                              (unc, "uncatchable", "err=E_CAP_DENIED")):
        c = must_run([KAZE, "compile", str(src)])
        hexp = ctx.tmp / (src.stem + ".hex")
        hexp.write_text(c.stdout)
        vr = run([str(ctx.tmp / "vmprobe"), str(hexp), mode])
        must(vr.returncode == 0 and expect in (vr.stdout or ""),
             "VM %s produced %r rc=%d" % (mode, vr.stdout + vr.stderr, vr.returncode))
    return "catchable recovery matches on C99, ASan/UBSan and VM; denials stay fatal"


def case_try_fiber_and_labels(ctx):
    # 1. try inside a fiber is refused with E_KAZE_FIBER_TRY at the fiber line.
    fib = ctx.tmp / "fiber_try.kaze"
    fib.write_text(
        "fiber worker():\n"
        "    try:\n"
        "        return 1\n"
        "    otherwise:\n"
        "        return 0\n"
        "\n"
        "action main():\n"
        "    spawn worker() as t\n"
        "    let r = join t\n"
        "    return r\n"
    )
    check_cmd = [KAZE, "check", "--json", str(fib)]
    cr = run(check_cmd)
    must(cr.returncode == 1 and "E_KAZE_FIBER_TRY" in (cr.stdout or "")
         and '"line":2' in (cr.stdout or "")
         and "a fiber may suspend across a yield" in (cr.stdout or ""),
         "try inside a fiber was not refused (rc=%d out=%r err=%r)"
         % (cr.returncode, cr.stdout, cr.stderr),
         repro=shell(check_cmd), out_tail=tail(cr.stdout), err_tail=tail(cr.stderr))
    # 2. emit-c never emits a legacy setjmp try frame inside a fiber step.
    em = must_run([KAZE, "emit-c", str(fib)])
    must("_kz_try_l" not in em.stdout and "setjmp" not in em.stdout,
         "emit-c emitted a legacy try frame inside a fiber step",
         repro=shell([KAZE, "emit-c", str(fib)]))
    # 3. Two try blocks on one line (single-line machine syntax) get distinct
    #    C labels and compile and run cleanly under -Wall -Wextra -Werror.
    one = ctx.tmp / "two_try_oneline.kaze"
    one.write_text(
        "(kaze 2 (action main () (try (let a 1) (otherwise (let a 2))) "
        "(try (let b 3) (otherwise (let b 4))) (return 1)))\n"
    )
    ec = must_run([KAZE, "emit-c", str(one)])
    (ctx.tmp / "two_try_oneline.c").write_text(ec.stdout)
    strict = [CC, "-std=c99", "-O2", "-Wall", "-Wextra", "-Werror",
              "-Wno-unused-parameter", "-Wno-unused-variable",
              "-Wno-unused-but-set-variable", "-Wno-unused-label",
              "-Wno-unused-function", "-I", str(ROOT / "dist"),
              str(ROOT / "dist" / "kaze_kir_rt.c"),
              str(ROOT / "dist" / "kaze_rt.c"), "-lm"]
    must_run(strict + [str(ctx.tmp / "two_try_oneline.c"),
                        "-o", str(ctx.tmp / "two_try_oneline")])
    rr = run([ctx.tmp / "two_try_oneline"])
    must(rr.returncode == 0 and rr.stdout.strip() == "1",
         "single-line two-try program printed %r rc=%d" % (rr.stdout, rr.returncode),
         out_tail=tail(rr.stdout), err_tail=tail(rr.stderr))
    # 4. Nested try blocks keep distinct labels and return the inner value.
    nested = ctx.tmp / "nested_try.kaze"
    nested.write_text(
        "action main():\n"
        "    try:\n"
        "        try:\n"
        "            return 7\n"
        "        otherwise:\n"
        "            return 8\n"
        "    otherwise:\n"
        "        return 9\n"
    )
    en = must_run([KAZE, "emit-c", str(nested)])
    (ctx.tmp / "nested_try.c").write_text(en.stdout)
    must_run(strict + [str(ctx.tmp / "nested_try.c"),
                        "-o", str(ctx.tmp / "nested_try")])
    nr = run([ctx.tmp / "nested_try"])
    must(nr.returncode == 0 and nr.stdout.strip() == "7",
         "nested try printed %r rc=%d" % (nr.stdout, nr.returncode),
         out_tail=tail(nr.stdout), err_tail=tail(nr.stderr))
    return "try in fiber refused (E_KAZE_FIBER_TRY), emit-c guard, unique try labels, nested try 7"


def case_tensor_try_error_scope(ctx):
    ok = ctx.tmp / "tensor_try_ok.kaze"
    ok.write_text(
        "action main(v: tensor<num, [4, 5]>):\n"
        "    try:\n"
        "        let v = zeros([2, 3])\n"
        "        let a = tensor_add(v, zeros([2, 3]))\n"
        "    otherwise with err:\n"
        "        let w = tensor_add(v, zeros([4, 5]))\n"
        "    return 0\n"
    )
    r = run([KAZE, "check", str(ok)])
    must(r.returncode == 0 and "check: ok" in (r.stdout or ""),
         "try-local tensor binding leaked into otherwise (rc=%d out=%r err=%r)"
         % (r.returncode, r.stdout, r.stderr),
         out_tail=tail(r.stdout), err_tail=tail(r.stderr))
    bad = ctx.tmp / "tensor_try_bad.kaze"
    bad.write_text(
        "action main(v: tensor<num, [4, 5]>):\n"
        "    try:\n"
        "        let w = tensor_add(v, zeros([3, 4]))\n"
        "    otherwise with err:\n"
        "        return 0\n"
        "    return 0\n"
    )
    rb = run([KAZE, "check", str(bad)])
    cb = (rb.stdout or "") + (rb.stderr or "")
    must(rb.returncode == 1 and "E_KAZE_SHAPE_MISMATCH" in cb,
         "a real shape error inside try was lost (rc=%d out=%r)" % (rb.returncode, cb))
    leak = ctx.tmp / "tensor_try_leak.kaze"
    leak.write_text(
        "action main():\n"
        "    try:\n"
        "        let v = zeros([2, 3])\n"
        "    otherwise with err:\n"
        "        let w = tensor_add(v, zeros([4, 5]))\n"
        "    return 0\n"
    )
    rl = run([KAZE, "check", str(leak)])
    cl = (rl.stdout or "") + (rl.stderr or "")
    must(rl.returncode == 1 and "E_KAZE_UNKNOWN_NAME" in cl
         and "E_KAZE_SHAPE_MISMATCH" not in cl,
         "try-local tensor leaked into otherwise (rc=%d out=%r)" % (rl.returncode, cl))
    err = ctx.tmp / "tensor_try_err.kaze"
    err.write_text(
        "action main():\n"
        "    try:\n"
        "        let x = err.code\n"
        "    otherwise with err:\n"
        "        return 0\n"
        "    return 0\n"
    )
    re_ = run([KAZE, "check", str(err)])
    ce = (re_.stdout or "") + (re_.stderr or "")
    must(re_.returncode == 1 and "E_KAZE_UNKNOWN_NAME" in ce and "'err'" in ce,
         "'err' was visible in the try body (rc=%d out=%r)" % (re_.returncode, ce))
    return "otherwise error var scoped to otherwise; try tensor bindings do not leak"


def case_verified_bytecode_addon(ctx):
    hello = ctx.tmp / "bc_hello.kaze"
    hello.write_text("action main() -> num:\n    return 2 + 3\n")
    comp = must_run([KAZE, "compile", str(hello)])
    hexpath = ctx.tmp / "bc_hello.hex"
    hexpath.write_text(comp.stdout)
    r = must_run([KAZE, "verify-bc", str(hexpath)])
    must("verify-bc: ok" in r.stdout, "verify-bc did not report ok")
    r = must_run([KAZE, "verify-bc", "--json", str(hexpath)])
    payload = json.loads(r.stdout)
    must(payload.get("ok") is True and payload.get("version") == 5
         and payload.get("needs") == [],
         "verify-bc --json shape: %r" % r.stdout)
    r = must_run([KAZE, "run-bc", str(hexpath)])
    must(r.stdout.strip() == "5", "run-bc printed %r" % r.stdout)
    dis = must_run([KAZE, "disasm", str(hexpath)])
    must("format 1" in dis.stdout and "action main():" in dis.stdout,
         "disasm missing format/item")
    asmpath = ctx.tmp / "bc_hello.kazeasm"
    asmpath.write_text(dis.stdout)
    rawpath = ctx.tmp / "bc_hello.kazebc"
    must_run([KAZE, "asm", str(asmpath), "-o", str(rawpath)])
    must_run([KAZE, "verify-bc", str(rawpath)])
    r = must_run([KAZE, "run-bc", str(rawpath)])
    must(r.stdout.strip() == "5", "asm roundtrip printed %r" % r.stdout)
    sample = ctx.tmp / "bc_log.kazeasm"
    sample.write_text(
        "format 1\n"
        "needs: log\n\n"
        "action main():\n"
        "    locals 1\n"
        "    Const 42\n"
        "    StoreLocal 0\n"
        "    LoadLocal 0\n"
        "    Const 10\n"
        "    CmpGt\n"
        "    JmpIfFalse @done\n"
        "    Const \"above ten\"\n"
        "    CallCap log.info 1\n"
        "    Pop\n"
        "@done:\n"
        "    LoadLocal 0\n"
        "    Ret\n")
    capbc = ctx.tmp / "bc_log.kazebc"
    must_run([KAZE, "asm", str(sample), "-o", str(capbc)])
    r = must_run([KAZE, "verify-bc", "--json", str(capbc)])
    payload = json.loads(r.stdout)
    must(payload.get("ok") is True and payload.get("needs") == ["log"],
         "verify-bc --json needs list: %r" % r.stdout)
    r = run([KAZE, "verify-bc", "--strict-caps", "--json", str(capbc)])
    must(r.returncode == 1 and "E_KAZE_CAP_DENIED" in (r.stdout or ""),
         "verify-bc --strict-caps did not deny: rc=%d out=%r" % (r.returncode, r.stdout))
    r = run([KAZE, "run-bc", str(capbc)])
    must(r.returncode == 1 and "E_KAZE_CAP_DENIED" in ((r.stdout or "") + (r.stderr or "")),
         "run-bc without --cap log did not deny: rc=%d err=%r" % (r.returncode, r.stderr))
    r = must_run([KAZE, "run-bc", "--cap", "log", str(capbc)])
    must(r.stdout.strip() == "[info] above ten\n42", "run-bc log output %r" % r.stdout)
    bad = ctx.tmp / "bc_bad.kazeasm"
    bad.write_text("format 1\naction main():\n    BogusOp\n")
    never = ctx.tmp / "never.kazebc"
    r = run([KAZE, "asm", str(bad), "-o", str(never), "--json"])
    must(r.returncode == 1 and "E_KAZE_BADCODE" in (r.stdout or "") and not never.exists(),
         "bad asm did not fail cleanly: rc=%d out=%r" % (r.returncode, r.stdout))
    # A malformed module whose valid prefix calls log.info: static verification
    # must reject it before opcode 0 runs (no "[info] side effect" output).
    def _u32(n):
        return int(n).to_bytes(4, "little")
    def _txt(t):
        b = t.encode("utf-8")
        return _u32(len(b)) + b
    words = [0, 0, 22 | (1 << 8), 0, 6, 0, 99, 6, 25]
    side_effect = (
        b"KAZEBC1\x00" + (5).to_bytes(2, "little") + _txt("")
        + _u32(1) + _txt("log")
        + _u32(1) + b"\x01" + _txt("side effect")
        + _u32(1) + _txt("log") + _txt("info") + b"\x01"
        + _u32(1)
        + b"\x00" + b"\x00" * 8 + _u32(0) + b"\x00" + b"\x00\x00"
        + _txt("main") + _txt("")
        + _u32(0)
        + _u32(len(words)) + b"".join(_u32(w) for w in words))
    badmod = ctx.tmp / "bc_side_effect.kazebc"
    badmod.write_bytes(side_effect)
    r = run([KAZE, "run-bc", "--cap", "log", str(badmod), "--json-err"])
    must(r.returncode == 1 and r.stdout == ""
         and "constant index out of range" in (r.stderr or ""),
         "malformed module ran or did not fail before opcode 0: rc=%d out=%r err=%r"
         % (r.returncode, r.stdout, r.stderr))
    seed = "19eb2e20e649f1885c50be66bd6b84278f4cf1da37a719bfe21bcd11128d2c1a"
    pub = "b631f75195a339fd90599c0ca1c0185e5753358820b2f31260e99b8755a137df"
    sig = ctx.tmp / "bc_hello.sig"
    must_run([KAZE, "sign-bc", str(rawpath), "--key", seed, "-o", str(sig)])
    r = must_run([KAZE, "run-bc", str(sig), "--require-sig", pub])
    must(r.stdout.strip() == "5", "signed run-bc printed %r" % r.stdout)
    tampered = bytearray(sig.read_bytes())
    tampered[-1] ^= 1
    tamp = ctx.tmp / "bc_hello_tamp.sig"
    tamp.write_bytes(bytes(tampered))
    r = run([KAZE, "run-bc", str(tamp), "--require-sig", pub])
    must(r.returncode == 1 and "E_KAZE_BADCODE" in (r.stderr or ""),
         "tampered envelope accepted: rc=%d err=%r" % (r.returncode, r.stderr))
    wrong = run([KAZE, "run-bc", str(sig), "--require-sig", "00" * 32])
    must(wrong.returncode == 1 and "E_KAZE_BADCODE" in (wrong.stderr or ""),
         "wrong key accepted: rc=%d err=%r" % (wrong.returncode, wrong.stderr))
    # a correctly signed envelope around invalid inner bytecode is still refused
    badpay = ctx.tmp / "bc_hello_bad.kazebc"
    badpay.write_bytes(rawpath.read_bytes() + b"\x00")
    badsig = ctx.tmp / "bc_hello_bad.sig"
    must_run([KAZE, "sign-bc", str(badpay), "--key", seed, "-o", str(badsig)])
    r = run([KAZE, "run-bc", str(badsig), "--require-sig", pub, "--json-err"])
    must(r.returncode == 1 and "E_KAZE_BADCODE" in (r.stderr or "")
         and "trailing" in (r.stderr or ""),
         "signed invalid inner bytecode accepted: rc=%d err=%r" % (r.returncode, r.stderr))
    return "verify-bc/asm/disasm/run-bc/sign-bc round-trip and fail-closed checks pass"


def case_run_wasm_sandbox(ctx):
    engine = os.environ.get("KAZE_WASMTIME") or shutil.which("wasmtime")
    if not engine:
        raise Skip("wasmtime is not installed")
    wasm = ROOT / "tests" / "native" / "wasm"
    # pure compute modules run
    must_run([KAZE, "run-wasm", wasm / "hello.wasm"])
    must_run([KAZE, "run-wasm", wasm / "compute.wasm", "--fuel", "10000"])
    # fuel cap stops an infinite loop
    r = run([KAZE, "run-wasm", wasm / "loop.wasm", "--fuel", "1000"])
    must(r.returncode != 0 and "fuel" in ((r.stdout or "") + (r.stderr or "")),
         "fuel exhaustion not reported: rc=%d out=%r err=%r" % (r.returncode, r.stdout, r.stderr))
    # linear-memory cap rejects an oversized initial memory
    r = run([KAZE, "run-wasm", wasm / "mem8mb.wasm", "--max-mem-mb", "1"])
    must(r.returncode != 0 and "memory" in ((r.stdout or "") + (r.stderr or "")),
         "memory cap not enforced: rc=%d err=%r" % (r.returncode, r.stderr))
    # unknown host import and WASI imports are refused (cli=n)
    for name in ("import_foo.wasm", "import_wasi.wasm"):
        r = run([KAZE, "run-wasm", wasm / name])
        must(r.returncode != 0 and "unknown import" in ((r.stdout or "") + (r.stderr or "")),
             "%s was not refused: rc=%d err=%r" % (name, r.returncode, r.stderr))
    # non-wasm input is rejected before invoking the engine
    r = run([KAZE, "run-wasm", wasm / "not_wasm.wasm"])
    must(r.returncode == 1 and "E_KAZE_BADCODE" in (r.stderr or ""),
         "non-wasm input not rejected: rc=%d err=%r" % (r.returncode, r.stderr))
    # missing engine fails cleanly with a diagnostic instead of falling back
    r = run([KAZE, "run-wasm", wasm / "hello.wasm"],
            env={"KAZE_WASMTIME": str(ctx.tmp / "no-such-wasmtime")})
    must(r.returncode == 127 and "E_KAZE_HOST" in (r.stderr or ""),
         "missing engine diagnostic: rc=%d err=%r" % (r.returncode, r.stderr))
    return "pure compute runs; fuel/memory caps and import refusal enforced; missing engine diagnosed"


def _kaze_check(ctx, label, source, flags=(), env=None):
    path = ctx.tmp / label
    path.write_text(source)
    argv = [KAZE, "check"] + list(flags) + [str(path)]
    r = run(argv, env=env)
    return r, (r.stdout or "") + (r.stderr or ""), argv


def case_filter_verdict_paths(ctx):
    positives = [
        ("branching", "needs policy\nfilter f(x):\n    if x > 0:\n        return policy.allow(x)\n    otherwise:\n        return policy.reject(\"negative\")\n"),
        ("statement_allow", "needs policy\nfilter f(x):\n    policy.allow(x)\n"),
        ("branching_stmt", "needs policy\nfilter f(x):\n    if x > 0:\n        policy.allow(x)\n    otherwise:\n        policy.reject(\"negative\")\n"),
    ]
    for label, src in positives:
        r, text, argv = _kaze_check(ctx, "filter_ok_%s.kaze" % label, src)
        must(r.returncode == 0 and "check: ok" in text,
             "positive filter %s failed: rc=%d out=%r" % (label, r.returncode, text),
             repro=shell(argv))
    for cand in (ROOT / "examples" / "guardrail.kaze", ROOT / "lib" / "guardrail.kaze",
                  ROOT / "tests" / "coverage" / "guardrail.kaze"):
        argv = [KAZE, "check", str(cand)]
        r = run(argv)
        must(r.returncode == 0 and "check: ok" in (r.stdout or ""),
             "%s should pass: rc=%d out=%r err=%r"
             % (cand, r.returncode, r.stdout, r.stderr), repro=shell(argv))
    negatives = [
        ("bare", 3, "E_KAZE_FILTER_VERDICT",
         "needs policy\nfilter f(x):\n    return 1\n"),
        ("early", 4, "E_KAZE_FILTER_VERDICT",
         "needs policy\nfilter f(x):\n    if x > 0:\n        return 1\n    return policy.allow(x)\n"),
        ("try_fallthrough", 2, "E_KAZE_FILTER_FALLTHROUGH",
         "needs policy\nfilter f(x):\n    try:\n        return policy.allow(x)\n    otherwise with err:\n        let y = 1\n"),
        ("otherwise_return", 6, "E_KAZE_FILTER_VERDICT",
         "needs policy\nfilter f(x):\n    try:\n        return policy.allow(x)\n    otherwise with err:\n        return 0\n"),
    ]
    for label, line, code, src in negatives:
        r, text, argv = _kaze_check(ctx, "filter_bad_%s.kaze" % label, src)
        want = "%s at line %d" % (code, line)
        must(r.returncode == 1 and want in text,
             "%s filter case expected %r, got rc=%d out=%r"
             % (label, want, r.returncode, text), repro=shell(argv))
    return "filters reject bare/early/try/otherwise non-verdict returns; guardrail examples pass"


def _pkg_project(base, name, main_src):
    proj = base / name
    (proj / "src").mkdir(parents=True, exist_ok=True)
    (proj / "kaze.toml").write_text(
        "[package]\nname = \"%s\"\nversion = \"0.1.0\"\nentry = \"src/main.kaze\"\n" % name)
    (proj / "src" / "main.kaze").write_text(main_src)
    return proj


def case_pkg_transitive_symlink_escape(ctx):
    outside = ctx.tmp / "outside"
    (outside / "outside_dir").mkdir(parents=True)
    (outside / "evil.kaze").write_text("action evil() -> num:\n    return 1\n")
    (outside / "outside_dir" / "mod.kaze").write_text("action evil() -> num:\n    return 1\n")
    proj1 = _pkg_project(ctx.tmp, "proj1",
                          "use \"./evil.kaze\"\naction main() -> num:\n    return 1\n")
    (proj1 / "src" / "evil.kaze").symlink_to(outside / "evil.kaze")
    proj2 = _pkg_project(ctx.tmp, "proj2",
                          "use \"./sub/mod.kaze\"\naction main() -> num:\n    return 1\n")
    (proj2 / "src" / "sub").symlink_to(outside / "outside_dir", target_is_directory=True)
    for proj in (proj1, proj2):
        for argv in ([KAZE, "check", str(proj / "src" / "main.kaze")],
                      [KAZE, "pkg", "verify", "--manifest", str(proj / "kaze.toml")]):
            r = run(argv)
            text = (r.stdout or "") + (r.stderr or "")
            must(r.returncode != 0 and "E_KAZE_PKG_UNVERIFIED" in text,
                 "%s accepted a transitive symlink escape: rc=%d out=%r"
                 % (proj.name, r.returncode, text), repro=shell(argv))
    okproj = _pkg_project(ctx.tmp, "proj_ok",
                           "use \"./lib/helper.kaze\"\naction main() -> num:\n    return helper()\n")
    (okproj / "src" / "lib").mkdir()
    (okproj / "src" / "lib" / "helper.kaze").write_text("action helper() -> num:\n    return 3\n")
    r = run([KAZE, "check", str(okproj / "src" / "main.kaze")])
    must(r.returncode == 0 and "check: ok" in (r.stdout or ""),
         "legit relative import failed check: rc=%d out=%r err=%r"
         % (r.returncode, r.stdout, r.stderr))
    pkg_lock(okproj)
    r = run([KAZE, "pkg", "verify", "--manifest", str(okproj / "kaze.toml")])
    must(r.returncode == 0 and "kaze pkg verify: ok" in (r.stdout or ""),
         "legit project failed pkg verify: rc=%d out=%r err=%r"
         % (r.returncode, r.stdout, r.stderr))
    return "symlink escapes through use refused by check and pkg verify; legit relative import passes"


def case_strict_faults_taint_flags(ctx):
    bad_fault = ("needs drone, sensor\n"
                  "action main() -> num:\n"
                  "    let t = sensor.temperature() otherwise 0\n"
                  "    return t\n")
    r, text, argv = _kaze_check(ctx, "strict_fault_bad.kaze", bad_fault)
    must(r.returncode == 0 and "check: ok" in text,
         "default check changed for a sensor fallback: rc=%d out=%r" % (r.returncode, text))
    r, text, argv = _kaze_check(ctx, "strict_fault_bad.kaze", bad_fault,
                                 flags=["--strict-faults"])
    must(r.returncode == 1 and "E_KAZE_MASKED_FAULT at line 3" in text,
         "--strict-faults did not flag a bare zero fallback: rc=%d out=%r" % (r.returncode, text),
         repro=shell(argv))
    safe_fault = ("needs drone, sensor\n"
                   "action main() -> num:\n"
                   "    try:\n"
                   "        let t = sensor.temperature()\n"
                   "        return t\n"
                   "    otherwise with err:\n"
                   "        return 0\n")
    r, text, argv = _kaze_check(ctx, "strict_fault_safe.kaze", safe_fault,
                                 flags=["--strict-faults"])
    must(r.returncode == 0 and "check: ok" in text,
         "safe try/otherwise route failed --strict-faults: rc=%d out=%r" % (r.returncode, text),
         repro=shell(argv))
    sensor_only = ("needs sensor\n"
                    "action main() -> num:\n"
                    "    let t = sensor.temperature() otherwise 0\n"
                    "    return t\n")
    r, text, argv = _kaze_check(ctx, "strict_fault_sensor.kaze", sensor_only,
                                 flags=["--strict-faults"])
    must(r.returncode == 0 and "check: ok" in text,
         "sensor-only routine should not be flagged by --strict-faults: rc=%d out=%r"
         % (r.returncode, text), repro=shell(argv))

    bad_taint = ("needs drone, swarm\n"
                  "action main() -> num:\n"
                  "    let cmd = swarm.wait(10)\n"
                  "    drone.goto(cmd)\n"
                  "    return 0\n")
    r, text, argv = _kaze_check(ctx, "strict_taint_bad.kaze", bad_taint)
    must(r.returncode == 0 and "check: ok" in text,
         "default check changed for swarm.wait data: rc=%d out=%r" % (r.returncode, text))
    r, text, argv = _kaze_check(ctx, "strict_taint_bad.kaze", bad_taint,
                                 flags=["--strict-taint"])
    must(r.returncode == 1 and "E_KAZE_TAINT_FLOW at line 4" in text,
         "--strict-taint did not flag tainted swarm.wait into drone.goto: rc=%d out=%r"
         % (r.returncode, text), repro=shell(argv))
    good_taint = ("needs drone, swarm, policy\n"
                   "filter clean(x):\n"
                   "    return policy.allow(x)\n"
                   "action main() -> num:\n"
                   "    let raw = swarm.wait(10)\n"
                   "    let safe = clean(raw)\n"
                   "    drone.goto(safe)\n"
                   "    return 0\n")
    r, text, argv = _kaze_check(ctx, "strict_taint_good.kaze", good_taint,
                                 flags=["--strict-taint"])
    must(r.returncode == 0 and "check: ok" in text,
         "filter-cleared taint still failed --strict-taint: rc=%d out=%r" % (r.returncode, text),
         repro=shell(argv))
    env_taint = ("needs device\n"
                  "action main() -> num:\n"
                  "    let name = env_text(\"NAME\", \"fan\")\n"
                  "    device.set_relay(name, true)\n"
                  "    return 0\n")
    r, text, argv = _kaze_check(ctx, "strict_taint_env.kaze", env_taint,
                                 flags=["--strict-taint"])
    must(r.returncode == 1 and "E_KAZE_TAINT_FLOW at line 4" in text,
         "--strict-taint did not flag env_text into device.set_relay: rc=%d out=%r"
         % (r.returncode, text), repro=shell(argv))
    param_taint = ("needs device\n"
                    "action main(pin: text) -> num:\n"
                    "    device.set_relay(pin, true)\n"
                    "    return 0\n")
    r, text, argv = _kaze_check(ctx, "strict_taint_param.kaze", param_taint,
                                 flags=["--strict-taint"])
    must(r.returncode == 1 and "E_KAZE_TAINT_FLOW at line 3" in text,
         "--strict-taint did not flag a main parameter into device.set_relay: rc=%d out=%r"
         % (r.returncode, text), repro=shell(argv))
    return "strict flags: default unchanged; --strict-faults and --strict-taint flag, safe routes pass"


def case_embed_path_hook(ctx):
    proj = ctx.tmp / "embed_proj"
    proj.mkdir()
    (proj / "dep.kaze").write_text("action helper() -> num:\n    return 1\n")
    main = proj / "main.kaze"
    main.write_text("use \"./dep.kaze\"\naction main() -> num:\n    return helper()\n")
    binary = ctx.tmp / "embed_path_hook"
    argv = [CC, "-std=c99", "-O1", "-I", str(ROOT / "dist"),
            str(REG / "embed_path_hook_harness.c"),
            str(ROOT / "dist" / "kaze_embed.c"),
            str(ROOT / "dist" / "kaze_kir_rt.c"),
            str(ROOT / "dist" / "kaze_vm.c"),
            str(ROOT / "dist" / "kaze_bc_verify.c"),
            str(ROOT / "dist" / "kaze_rt.c"),
            "-lm", "-o", str(binary)]
    r = run(argv, timeout=300)
    must(r.returncode == 0, "embed path hook harness did not compile",
         repro=shell(argv), out_tail=tail(r.stdout), err_tail=tail(r.stderr))
    r = run([str(binary), str(main)], timeout=120)
    must(r.returncode == 0 and "embed-path-hook: PASS" in (r.stdout or ""),
         "embed path hook harness failed rc=%d out=%r err=%r"
         % (r.returncode, r.stdout, r.stderr))
    return "embedded compiler path resolver hook allows, refuses with E_KAZE_PKG_UNVERIFIED, and clears"


CASES = [
    ("swarm_payload_safe_roger_cr", case_swarm_payload_safe_roger_cr),
    ("swarm_auth_probe_ext", case_swarm_auth_probe_ext),
    ("dap_expr_crlf", case_dap_expr_crlf),
    ("dap_launch_errors", case_dap_launch_errors),
    ("try_otherwise_parity", case_try_otherwise_parity),
    ("try_fiber_and_labels", case_try_fiber_and_labels),
    ("tensor_try_error_scope", case_tensor_try_error_scope),
    ("filter_verdict_paths", case_filter_verdict_paths),
    ("pkg_transitive_symlink_escape", case_pkg_transitive_symlink_escape),
    ("strict_faults_taint_flags", case_strict_faults_taint_flags),
    ("embed_path_hook", case_embed_path_hook),
    ("verified_bytecode_addon", case_verified_bytecode_addon),
    ("run_wasm_sandbox", case_run_wasm_sandbox),
    ("wasm_size_max_overflow", case_wasm_size_max_overflow),
    ("swarm_pending_at_nan_seq0", case_swarm_pending_at_nan_seq0),
    ("runtime_json_trap_diagnostics", case_runtime_json_trap_diagnostics),
    ("pkg_inline_table_multi_field", case_pkg_inline_table_multi_field),
    ("pkg_lock_needs_tamper", case_pkg_lock_needs_tamper),
    ("pkg_symlink_escape", case_pkg_symlink_escape),
    ("pkg_git_at_manifest", case_pkg_git_at_manifest),
    ("pkg_url_key_boundary", case_pkg_url_key_boundary),
    ("pkg_curl_key_not_url", case_pkg_curl_key_not_url),
    ("pkg_cli_quote_injection", case_pkg_cli_quote_injection),
    ("pkg_cli_network_schemes", case_pkg_cli_network_schemes),
]


def config_vector():
    kaze_env = {k: v for k, v in os.environ.items() if k.startswith("KAZE_")}
    return (
        "kaze=%s cc=%s python=%s platform=%s env=%s"
        % (KAZE, CC, platform.python_version(),
           platform.platform(aliased=True, terse=True),
           json.dumps(kaze_env, sort_keys=True) if kaze_env else "{}")
    )


def main(argv=None):
    parser = argparse.ArgumentParser(description="Kaze Batch 1-4 regression suite")
    parser.add_argument("cases", nargs="*", help="case names to run (default: all)")
    parser.add_argument("--list", action="store_true", help="list case names")
    parser.add_argument("--allow-skip", action="store_true",
                        help="exit 0 when cases were skipped for a missing host tool")
    args = parser.parse_args(argv)
    if args.list:
        for name, _ in CASES:
            print(name)
        return 0
    selected = [(n, f) for n, f in CASES if not args.cases or n in args.cases]
    unknown = set(args.cases) - {n for n, _ in CASES}
    if unknown:
        print("unknown case(s): %s" % ", ".join(sorted(unknown)))
        return 2
    if not KAZE.exists():
        print("kaze binary not found at %s" % KAZE)
        return 2

    print("kaze-regression: %s" % config_vector())
    passed = failed = skipped = 0
    failures = []
    started = time.monotonic()
    for name, fn in selected:
        tmp = Path(tempfile.mkdtemp(prefix="kaze-reg-%s-" % name))
        t0 = time.monotonic()
        status = "PASS"
        detail = ""
        failure = None
        try:
            detail = fn(Ctx(name, tmp)) or ""
        except Skip as exc:
            status = "SKIP"
            detail = str(exc)
            skipped += 1
        except Fail as exc:
            status = "FAIL"
            detail = exc.reason
            failure = exc
            failed += 1
        except Exception:
            status = "FAIL"
            detail = "unexpected exception: %s" % traceback.format_exc().splitlines()[-1]
            failure = Fail(detail, err_tail=tail(traceback.format_exc()))
            failed += 1
        elapsed = time.monotonic() - t0
        print("%-4s %-32s (%5.2fs) %s" % (status, name, elapsed, detail))
        if status == "PASS":
            passed += 1
            shutil.rmtree(tmp, ignore_errors=True)
        elif status == "SKIP":
            shutil.rmtree(tmp, ignore_errors=True)
        else:
            failures.append((name, tmp, failure))
    total = time.monotonic() - started
    print("\nSUMMARY %d passed, %d failed, %d skipped in %.2fs"
          % (passed, failed, skipped, total))
    if failures:
        for name, tmp, failure in failures:
            print("\n--- FAIL %s ---" % name)
            if failure is None:
                continue
            print("reason: %s" % failure.reason)
            print("temp:   %s" % tmp)
            print("config: %s" % config_vector())
            if failure.repro:
                print("repro:  %s" % failure.repro)
            if failure.out_tail:
                print("stdout tail:")
                for line in failure.out_tail.splitlines():
                    print("  " + line)
            if failure.err_tail:
                print("stderr tail:")
                for line in failure.err_tail.splitlines():
                    print("  " + line)
        print("\nkept %d failing temp director%s"
              % (len(failures), "y" if len(failures) == 1 else "ies"))
    if failed:
        return 1
    if skipped and not args.allow_skip:
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
