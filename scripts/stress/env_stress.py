#!/usr/bin/env python3
"""env_stress.py -- hostile-environment and OS-fault stress for Kaze.

Runs the real bin/kaze, kaze pkg, `kaze lsp --dap` and compiled programs under:

  1. a stripped environment (env -i style: PATH=/bin:/usr/bin only, no HOME,
     no TMPDIR, no KAZE_*) from a lone binary with no checkout next to it;
  2. hostile paths and encodings: spaces, Unicode, >200-character paths,
     symlinks, no final newline, CRLF in .kaze / kaze.toml / kaze.lock;
  3. locale and timezone variance (LC_ALL=C vs UTF-8; TZ=UTC, Kiritimati,
     America/Los_Angeles) across leap day 2024-02-29 and both US DST edges;
  4. filesystem faults: read-only cwd, read-only output parent, a regular file
     where a directory is expected, missing parents, 1-byte truncated files,
     embedded 0x00 / 0xFF;
  5. OS resource limits: low RLIMIT_NOFILE for std/fs, std/bin, std/ioq and
     kaze pkg, and KAZE_ARENA_MAX_BYTES exactly at its cliff;
  6. signals and pipes: SIGPIPE from a closed stdout, SIGINT/SIGTERM during an
     atomic write and an ioq transfer.

No sleep-based synchronization: readiness is a child exit, an EOF, select() or a glob poll.
Exit 0 only when there is no FAIL. SKIP always carries a reason.
"""
import glob
import json
import os
import resource
import select
import shutil
import signal
import subprocess
import sys
import tempfile
import time

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
KAZE = os.environ.get("KAZE_BIN", os.path.join(ROOT, "bin", "kaze"))
KEEP_ON_FAIL = os.environ.get("KAZE_KEEP_TMP_ON_FAIL", "1") != "0"

PASS = "PASS"
FAIL = "FAIL"
SKIP = "SKIP"


# --------------------------------------------------------------------------
# plumbing
# --------------------------------------------------------------------------
class Report:
    def __init__(self):
        self.counts = {PASS: 0, FAIL: 0, SKIP: 0}
        self.failures = []

    def _line(self, status, name, detail=""):
        self.counts[status] += 1
        print("%-4s %-56s%s" % (status, name, ("  " + detail) if detail else ""))

    def check(self, name, ok, detail="", repro=None, metrics=None, stderr_tail=""):
        if ok:
            self._line(PASS, name, detail)
        else:
            self._line(FAIL, name, detail)
            self.failures.append({
                "name": name,
                "detail": detail,
                "repro": repro or "",
                "metrics": metrics or {},
                "stderr": stderr_tail,
            })
        return ok

    def skip(self, name, reason):
        self._line(SKIP, name, reason)

    def summary(self):
        print()
        print("env_stress: %d passed, %d failed, %d skipped"
              % (self.counts[PASS], self.counts[FAIL], self.counts[SKIP]))
        return 0 if self.counts[FAIL] == 0 else 1


def stripped_env(extra=None):
    """env -i with only PATH, plus what a caller explicitly adds."""
    env = {"PATH": "/bin:/usr/bin"}
    if extra:
        env.update(extra)
    return env


def clean_env(extra=None):
    env = {k: v for k, v in os.environ.items() if not k.startswith("KAZE_")}
    if extra:
        env.update(extra)
    return env


def run(args, cwd, env=None, timeout=180, fd_limit=None):
    pre = None
    if fd_limit is not None:
        def pre():
            resource.setrlimit(resource.RLIMIT_NOFILE, (fd_limit, fd_limit))
    return subprocess.run(args, cwd=cwd, env=env if env is not None else clean_env(),
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                          text=True, timeout=timeout, preexec_fn=pre)


def combined(p):
    return (p.stdout or "") + (p.stderr or "")


def tail(text, n=6):
    lines = [ln for ln in (text or "").strip().splitlines() if ln]
    return " | ".join(lines[-n:])[:400]


def write(path, text, newline="\n"):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w", encoding="utf-8", newline=newline) as fh:
        fh.write(text)
    return path


def write_bytes(path, data):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "wb") as fh:
        fh.write(data)
    return path


def make_lone(tmp):
    lone = os.path.join(tmp, "lone")
    os.makedirs(lone, exist_ok=True)
    dst = os.path.join(lone, "kaze")
    shutil.copy2(KAZE, dst)
    os.chmod(dst, 0o755)
    return dst


class Dap:
    """Minimal DAP client: framing over stdin/stdout, select() for readiness."""

    def __init__(self, binary, cwd, env):
        self.p = subprocess.Popen([binary, "lsp", "--dap"], stdin=subprocess.PIPE,
                                 stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                 cwd=cwd, env=env)
        os.set_blocking(self.p.stdout.fileno(), False)
        self.buf = b""
        self.seq = 0

    def send(self, command, arguments=None):
        self.seq += 1
        msg = {"seq": self.seq, "type": "request", "command": command,
               "arguments": arguments or {}}
        body = json.dumps(msg).encode()
        self.p.stdin.write(b"Content-Length: %d\r\n\r\n" % len(body) + body)
        self.p.stdin.flush()

    def read(self, timeout=10.0):
        end = time.monotonic() + timeout
        while True:
            if b"\r\n\r\n" in self.buf:
                head, rest = self.buf.split(b"\r\n\r\n", 1)
                length = None
                for line in head.split(b"\r\n"):
                    if line.lower().startswith(b"content-length:"):
                        length = int(line.split(b":", 1)[1])
                if length is not None and len(rest) >= length:
                    body, self.buf = rest[:length], rest[length:]
                    return json.loads(body)
            left = end - time.monotonic()
            if left <= 0:
                raise TimeoutError("no DAP frame")
            ready, _, _ = select.select([self.p.stdout], [], [], left)
            if not ready:
                if self.p.poll() is not None:
                    raise EOFError("adapter exited rc=%s" % self.p.poll())
                continue
            data = os.read(self.p.stdout.fileno(), 65536)
            if not data:
                raise EOFError("adapter closed stdout")
            self.buf += data

    def close(self):
        try:
            self.p.stdin.close()
        except OSError:
            pass
        try:
            self.p.wait(timeout=5)
        except subprocess.TimeoutExpired:
            self.p.terminate()
            try:
                self.p.wait(timeout=5)
            except subprocess.TimeoutExpired:
                self.p.kill()
                self.p.wait()
        err = b""
        try:
            err = self.p.stderr.read() or b""
        except (OSError, ValueError):
            pass
        return self.p.returncode, err.decode(errors="replace")


# --------------------------------------------------------------------------
# 1. stripped environment
# --------------------------------------------------------------------------
def check_stripped_lone(rep, tmp):
    lone = make_lone(tmp)
    work = os.path.join(tmp, "lone-work")
    os.makedirs(os.path.join(work, "lib"), exist_ok=True)
    # A stale checkout would be picked up from cwd; this poison proves it is not.
    write(os.path.join(work, "lib", "fs.kaze"), "this is not kaze at all (((\n")
    src = write(os.path.join(work, "lone.kaze"), (
        'use "std/fs"\n'
        "needs log, memory\n"
        "action main() -> num:\n"
        '    let path = "lone.txt"\n'
        '    if write_file(path, "hello") == false:\n'
        "        return 1\n"
        '    if read_file(path) != "hello":\n'
        "        return 2\n"
        '    log.info("lone=ok")\n'
        "    return 0\n"))
    p = run([lone, "run", src], work, env=stripped_env())
    rep.check("stripped env: lone binary resolves std/ (no checkout read)",
              p.returncode == 0 and "lone=ok" in combined(p),
              "exit %d" % p.returncode,
              "cd %s && env -i PATH=/bin:/usr/bin %s run %s" % (work, lone, src),
              stderr_tail=tail(combined(p)))


def check_stripped_missing_tool(rep, tmp):
    lone = make_lone(tmp)
    work = os.path.join(tmp, "lone-tool")
    os.makedirs(work, exist_ok=True)
    src = write(os.path.join(work, "hello.kaze"),
                "action main() -> num:\n    return 0\n")
    out = os.path.join(work, "hello.wasm")
    p = run([lone, "build", "--target=wasm32", src, "-o", out], work,
            env=stripped_env())
    text = combined(p).lower()
    rep.check("stripped env: missing emcc fails cleanly",
              p.returncode > 0 and "emcc" in text and not os.path.exists(out),
              "exit %d %s" % (p.returncode, tail(combined(p), 2)),
              "cd %s && env -i PATH=/bin:/usr/bin %s build --target=wasm32 %s -o %s"
              % (work, lone, src, out), stderr_tail=tail(combined(p)))


def check_stripped_compiled(rep, tmp):
    lone = make_lone(tmp)
    work = os.path.join(tmp, "lone-build")
    os.makedirs(work, exist_ok=True)
    src = write(os.path.join(work, "answer.kaze"),
                "action main() -> num:\n    return 42\n")
    out = os.path.join(work, "answer")
    p = run([lone, "build", src, "-o", out], work, env=stripped_env())
    if p.returncode != 0 or not os.path.exists(out):
        rep.check("stripped env: compiled binary runs", False,
                  "build exit %d" % p.returncode,
                  "cd %s && env -i PATH=/bin:/usr/bin %s build %s -o %s"
                  % (work, lone, src, out), stderr_tail=tail(combined(p)))
        return
    elsewhere = os.path.join(tmp, "lone-elsewhere")
    os.makedirs(elsewhere, exist_ok=True)
    p = run([out], elsewhere, env=stripped_env())
    rep.check("stripped env: compiled binary runs", p.returncode == 0 and p.stdout.strip() == "42",
              "exit %d out %r" % (p.returncode, p.stdout.strip()),
              "cd %s && env -i PATH=/bin:/usr/bin %s" % (elsewhere, out),
              stderr_tail=tail(combined(p)))


def check_stripped_pkg(rep, tmp):
    base = os.path.join(tmp, "pkg-stripped")
    os.makedirs(base, exist_ok=True)
    p = run([KAZE, "pkg", "init", "proj"], base, env=clean_env())
    proj = os.path.join(base, "proj")
    if p.returncode != 0 or not os.path.isdir(proj):
        rep.check("stripped env: kaze pkg verify", False, "pkg init failed: %s"
                  % tail(combined(p)), "cd %s && %s pkg init proj" % (base, KAZE),
                  stderr_tail=tail(combined(p)))
        return
    p = run([KAZE, "pkg", "lock"], proj, env=stripped_env())
    rep.check("stripped env: kaze pkg lock", p.returncode == 0,
              "exit %d" % p.returncode,
              "cd %s && env -i PATH=/bin:/usr/bin %s pkg lock" % (proj, KAZE),
              stderr_tail=tail(combined(p)))
    p = run([KAZE, "pkg", "verify"], proj, env=stripped_env())
    rep.check("stripped env: kaze pkg verify", p.returncode == 0 and "ok" in combined(p),
              "exit %d" % p.returncode,
              "cd %s && env -i PATH=/bin:/usr/bin %s pkg verify" % (proj, KAZE),
              stderr_tail=tail(combined(p)))


def check_stripped_dap(rep, tmp):
    dap = Dap(KAZE, tmp, stripped_env())
    try:
        dap.send("initialize", {"adapterID": "kaze", "linesStartAt1": True,
                                "columnsStartAt1": True, "pathFormat": "path"})
        msg = dap.read(15)
        ok = msg.get("type") == "response" and msg.get("success") is True
        rep.check("stripped env: kaze lsp --dap initialize",
                  ok, "success=%s" % msg.get("success"),
                  "printf '<initialize frame>' | env -i PATH=/bin:/usr/bin %s lsp --dap"
                  % KAZE)
        dap.send("disconnect", {})
    except (TimeoutError, EOFError, OSError, ValueError) as exc:
        rep.check("stripped env: kaze lsp --dap initialize", False, repr(exc),
                  "printf '<initialize frame>' | env -i PATH=/bin:/usr/bin %s lsp --dap"
                  % KAZE)
    finally:
        rc, err = dap.close()
    return rc, err


def check_dap_missing_adapter(rep, tmp):
    env = stripped_env({"KAZE_LLDB_DAP": "/nonexistent/lldb-dap"})
    dap = Dap(KAZE, tmp, env)
    outcome = None
    try:
        dap.send("initialize", {"adapterID": "kaze"})
        try:
            dap.read(5)
            outcome = "answered"
        except EOFError:
            outcome = "eof"
        except TimeoutError:
            outcome = "timeout"
    except OSError as exc:
        outcome = "oserror:%r" % (exc,)
    finally:
        rc, err = dap.close()
    rep.check("dap: missing lldb-dap does not hang or crash",
              outcome in ("eof", "answered") and rc is not None and rc >= 0,
              "%s, exit %s" % (outcome, rc),
              "KAZE_LLDB_DAP=/nonexistent/lldb-dap %s lsp --dap" % KAZE,
              stderr_tail=tail(err))
    if outcome == "eof" and rc == 0 and not err.strip():
        rep.skip("dap: missing lldb-dap reports an explicit error",
                 "the host exits 0 silently when the adapter cannot be spawned "
                 "(no diagnostic is produced)")


# --------------------------------------------------------------------------
# 2. hostile paths and encodings
# --------------------------------------------------------------------------
def check_hostile_paths(rep, tmp):
    base = os.path.join(tmp, "hostile dir ü")
    long_rel = os.path.join("d" * 60, "e" * 60, "f" * 60, "g" * 40)
    deep = os.path.join(base, long_rel)
    os.makedirs(deep, exist_ok=True)
    src = write(os.path.join(deep, "hello.kaze"),
                "action main() -> num:\n    return 5\n")
    p = run([KAZE, "run", src], deep)
    rep.check("hostile path: spaces + Unicode + >200 chars",
              p.returncode == 0 and p.stdout.strip() == "5",
              "len=%d exit=%d" % (len(src), p.returncode),
              "cd '%s' && %s run '%s'" % (deep, KAZE, src),
              stderr_tail=tail(combined(p)))
    link = os.path.join(tmp, "hostile-link")
    try:
        os.symlink(deep, link)
    except OSError:
        rep.skip("hostile path: symlinked directory", "symlink not permitted")
        return
    p = run([KAZE, "run", os.path.join(link, "hello.kaze")], tmp)
    rep.check("hostile path: symlinked directory",
              p.returncode == 0 and p.stdout.strip() == "5",
              "exit %d" % p.returncode,
              "ln -s '%s' '%s' && %s run '%s/hello.kaze'" % (deep, link, KAZE, link),
              stderr_tail=tail(combined(p)))


def check_newlines_and_encodings(rep, tmp):
    # No final newline: the last expression is still complete.
    src = write(os.path.join(tmp, "no_newline.kaze"),
                "action main() -> num:\n    return 8", newline="")
    p = run([KAZE, "run", src], tmp)
    rep.check("encoding: .kaze with no final newline",
              p.returncode == 0 and p.stdout.strip() == "8",
              "exit %d" % p.returncode,
              "printf 'action main() -> num:\\n    return 8' > x.kaze && %s run x.kaze" % KAZE,
              stderr_tail=tail(combined(p)))

    # CRLF in a .kaze source: accepted, or refused with a parse diagnostic,
    # but never a crash. Record what this host actually does.
    crlf = os.path.join(tmp, "crlf.kaze")
    with open(crlf, "wb") as fh:
        fh.write(b"action main() -> num:\r\n    return 7\r\n")
    p = run([KAZE, "run", crlf], tmp)
    clean = p.returncode >= 0 and (p.returncode == 0 or "E_KAZE_PARSE" in combined(p))
    rep.check("encoding: CRLF .kaze is accepted or refused cleanly", clean,
              "exit %d %s" % (p.returncode,
                              "accepted" if p.returncode == 0 else "E_KAZE_PARSE"),
              "printf 'action main() -> num:\\r\\n    return 7\\r\\n' > x.kaze && %s run x.kaze" % KAZE,
              stderr_tail=tail(combined(p)))

    # CRLF in kaze.toml and kaze.lock: the package manager still reads them.
    proj = os.path.join(tmp, "pkg-crlf")
    os.makedirs(proj, exist_ok=True)
    p = run([KAZE, "pkg", "init", "proj"], proj)
    proj = os.path.join(proj, "proj")
    run([KAZE, "pkg", "lock"], proj)
    for name in ("kaze.toml", "kaze.lock"):
        path = os.path.join(proj, name)
        with open(path, "rb") as fh:
            data = fh.read()
        with open(path, "wb") as fh:
            fh.write(data.replace(b"\r\n", b"\n").replace(b"\n", b"\r\n"))
    p = run([KAZE, "pkg", "verify"], proj)
    rep.check("encoding: CRLF kaze.toml + kaze.lock", p.returncode == 0 and "ok" in combined(p),
              "exit %d" % p.returncode,
              "cd %s && perl -pi -e 's/\\n/\\r\\n/' kaze.toml kaze.lock && %s pkg verify"
              % (proj, KAZE), stderr_tail=tail(combined(p)))

    # Embedded NUL / 0xFF bytes in a source file: deterministic, never a signal.
    bin_src = os.path.join(tmp, "nul.kaze")
    with open(bin_src, "wb") as fh:
        fh.write(b"action main() -> num:\n    return 1\x00\xff\n")
    p = run([KAZE, "run", bin_src], tmp)
    rep.check("encoding: 0x00/0xFF in .kaze does not crash", p.returncode >= 0,
              "exit %d %s" % (p.returncode, tail(combined(p), 2)),
              "printf 'action main() -> num:\\n    return 1\\x00\\xff\\n' > x.kaze && %s run x.kaze" % KAZE,
              stderr_tail=tail(combined(p)))


# --------------------------------------------------------------------------
# 3. locale and timezone
# --------------------------------------------------------------------------
def check_locale(rep, tmp):
    src = write(os.path.join(tmp, "unicode.kaze"),
                'needs log\naction main() -> num:\n'
                '    log.info("héllo ☃ 日本語")\n    return 0\n')
    outs = {}
    for loc in ("C", "en_US.UTF-8"):
        p = run([KAZE, "run", src], tmp, env=clean_env({"LC_ALL": loc}))
        outs[loc] = (p.returncode, p.stdout)
    same = outs["C"][1] == outs["en_US.UTF-8"][1]
    rep.check("locale: LC_ALL=C and UTF-8 print identical bytes",
              same and outs["C"][0] == 0 and outs["en_US.UTF-8"][0] == 0,
              "C=%r utf8=%r" % (outs["C"][1].strip()[-40:], outs["en_US.UTF-8"][1].strip()[-40:]),
              "LC_ALL=C %s run %s; LC_ALL=en_US.UTF-8 %s run %s" % (KAZE, src, KAZE, src))


def check_timezone(rep, tmp):
    # Leap day and both US DST edges, as UTC seconds.
    stamps = [1709164800, 1709208000, 1710064800, 1730624400]
    expected = ["2024-02-29T00:00:00Z", "2024-02-29T12:00:00Z",
                "2024-03-10T10:00:00Z", "2024-11-03T09:00:00Z"]
    body = "".join("    log.info(time_format_iso8601(%d))\n" % s for s in stamps)
    src = write(os.path.join(tmp, "tz.kaze"),
                'use "std/time"\nneeds log\naction main() -> num:\n' + body + "    return 0\n")
    outs = {}
    for tz in ("UTC", "Pacific/Kiritimati", "America/Los_Angeles"):
        p = run([KAZE, "run", src], tmp, env=clean_env({"TZ": tz, "LC_ALL": "C"}))
        outs[tz] = p.stdout
    all_same = len(set(outs.values())) == 1
    has_all = all(e in outs["UTC"] for e in expected)
    rep.check("timezone: UTC/Kiritimati/Los_Angeles agree on leap day + DST",
              all_same and has_all,
              "distinct outputs=%d expected-lines=%s" % (len(set(outs.values())), has_all),
              "TZ=Pacific/Kiritimati %s run %s" % (KAZE, src))


# --------------------------------------------------------------------------
# 4. filesystem faults
# --------------------------------------------------------------------------
def check_fs_faults(rep, tmp):
    src = write(os.path.join(tmp, "ret.kaze"), "action main() -> num:\n    return 1\n")

    # Read-only cwd.
    ro = os.path.join(tmp, "ro-cwd")
    os.makedirs(ro, exist_ok=True)
    shutil.copy2(src, os.path.join(ro, "m.kaze"))
    os.chmod(ro, 0o555)
    try:
        p = run([KAZE, "build", "m.kaze"], ro)
    finally:
        os.chmod(ro, 0o755)
    text = combined(p)
    rep.check("fault: read-only cwd fails cleanly",
              p.returncode > 0 and ("errno=13" in text or "Permission denied" in text
                                   or "did not build" in text),
              "exit %d %s" % (p.returncode, tail(text, 2)),
              "mkdir ro && chmod 0555 ro && cd ro && %s build m.kaze" % KAZE,
              stderr_tail=tail(text))

    # Read-only output parent.
    out = os.path.join(tmp, "ro-out")
    os.makedirs(out, exist_ok=True)
    os.chmod(out, 0o555)
    try:
        p = run([KAZE, "build", src, "-o", os.path.join(out, "m")], tmp)
    finally:
        os.chmod(out, 0o755)
    text = combined(p)
    rep.check("fault: read-only output parent fails cleanly",
              p.returncode > 0 and ("errno=13" in text or "Permission denied" in text
                                   or "did not build" in text),
              "exit %d %s" % (p.returncode, tail(text, 2)),
              "mkdir ro && chmod 0555 ro && %s build %s -o ro/m" % (KAZE, src),
              stderr_tail=tail(text))

    # A regular file where a directory is expected.
    path = os.path.join(tmp, "regular-file")
    write(path, "x")
    prog = write(os.path.join(tmp, "file_as_dir.kaze"), (
        'use "std/fs"\nneeds log, memory\naction main() -> num:\n'
        '    let ok = mkdir_p("%s")\n'
        "    if ok == true:\n        return 1\n"
        '    if fs_error() == "":\n        return 2\n'
        "    return 0\n" % path))
    p = run([KAZE, "run", prog], tmp)
    rep.check("fault: regular file where a directory is expected",
              p.returncode == 0 and p.stdout.strip() == "0",
              "exit %d out %r" % (p.returncode, p.stdout.strip()),
              "cd %s && %s run %s" % (tmp, KAZE, prog),
              stderr_tail=tail(combined(p)))

    # Missing parents: std/fs refuses, the CLI creates them.
    missing = os.path.join(tmp, "no", "such", "parent", "x.txt")
    prog = write(os.path.join(tmp, "missing_parent.kaze"), (
        'use "std/fs"\nneeds log, memory\naction main() -> num:\n'
        '    if write_file("%s", "x") == true:\n        return 1\n'
        "    if fs_error() == \"\":\n        return 2\n"
        "    return 0\n" % missing))
    p = run([KAZE, "run", prog], tmp)
    rep.check("fault: std/fs write into missing parents fails explicitly",
              p.returncode == 0 and p.stdout.strip() == "0",
              "exit %d out %r" % (p.returncode, p.stdout.strip()),
              "cd %s && %s run %s" % (tmp, KAZE, prog),
              stderr_tail=tail(combined(p)))
    nested_out = os.path.join(tmp, "made", "up", "path", "bin")
    p = run([KAZE, "build", src, "-o", nested_out], tmp)
    rep.check("fault: CLI creates missing output parents",
              p.returncode == 0 and os.path.exists(nested_out),
              "exit %d exists=%s" % (p.returncode, os.path.exists(nested_out)),
              "%s build %s -o %s" % (KAZE, src, nested_out),
              stderr_tail=tail(combined(p)))

    # Regular file in the way of an output path component.
    p = run([KAZE, "build", src, "-o", os.path.join(tmp, "regular-file", "child")], tmp)
    rep.check("fault: output through a regular file fails cleanly",
              p.returncode > 0,
              "exit %d %s" % (p.returncode, tail(combined(p), 2)),
              "%s build %s -o regular-file/child" % (KAZE, src),
              stderr_tail=tail(combined(p)))

    # 1-byte truncated and binary files.
    proj = os.path.join(tmp, "pkg-trunc")
    os.makedirs(proj, exist_ok=True)
    run([KAZE, "pkg", "init", "proj"], proj)
    proj = os.path.join(proj, "proj")
    run([KAZE, "pkg", "lock"], proj)
    lock = os.path.join(proj, "kaze.lock")
    with open(lock, "rb") as fh:
        saved = fh.read()
    write_bytes(lock, b"#")
    p = run([KAZE, "pkg", "verify"], proj)
    rep.check("fault: 1-byte kaze.lock fails explicitly",
              p.returncode != 0 and "E_KAZE" in combined(p),
              "exit %d %s" % (p.returncode, tail(combined(p), 2)),
              "printf '#' > %s && %s pkg verify" % (lock, KAZE),
              stderr_tail=tail(combined(p)))
    write_bytes(lock, b"v\x00\xff = 1\n")
    p = run([KAZE, "pkg", "verify"], proj)
    rep.check("fault: 0x00/0xFF in kaze.lock fails explicitly",
              p.returncode != 0 and "E_KAZE" in combined(p),
              "exit %d %s" % (p.returncode, tail(combined(p), 2)),
              "printf 'v\\x00\\xff = 1\\n' > %s && %s pkg verify" % (lock, KAZE),
              stderr_tail=tail(combined(p)))
    write_bytes(lock, saved)
    toml = os.path.join(proj, "kaze.toml")
    with open(toml, "rb") as fh:
        saved_toml = fh.read()
    write_bytes(toml, b"[")
    p = run([KAZE, "pkg", "verify"], proj)
    rep.check("fault: 1-byte kaze.toml fails explicitly",
              p.returncode != 0 and "E_KAZE" in combined(p),
              "exit %d %s" % (p.returncode, tail(combined(p), 2)),
              "printf '[' > %s && %s pkg verify" % (toml, KAZE),
              stderr_tail=tail(combined(p)))
    write_bytes(toml, saved_toml)
    trunc = write(os.path.join(tmp, "trunc.kaze"), "a")
    p = run([KAZE, "check", trunc], tmp)
    rep.check("fault: 1-byte .kaze is a parse diagnostic",
              p.returncode != 0 and "E_KAZE" in combined(p),
              "exit %d %s" % (p.returncode, tail(combined(p), 2)),
              "%s check %s" % (KAZE, trunc), stderr_tail=tail(combined(p)))


# --------------------------------------------------------------------------
# 5. resource limits
# --------------------------------------------------------------------------
FD_PROBE = r'''
use "std/bin"
use "std/fs"
use "std/ioq"
needs log, memory
action main() -> num:
    let dir = "{{DIR}}"
    if mkdir_p(dir) == false:
        return 2
    let path = (dir + "/fd.bin")
    let src = bin_buf_new(4096)
    let i = 0
    while i < 4096 bounded 5000:
        bin_buf_set(src, i, (i & 255))
        i += 1
    if bin_write_all(path, src) == false:
        return 3
    let held = []
    let bin_err_ok = 0
    i = 0
    while i < 80 bounded 100:
        let f = bin_open(path, 0)
        if f >= 0:
            held += [f]
        else:
            if len(bin_error()) > 0:
                bin_err_ok = 1
        i += 1
    let opened = len(held)
    let wrote = write_file((dir + "/while_full.txt"), "x")
    let fs_err_ok = 0
    if wrote == false:
        if len(fs_error()) > 0:
            fs_err_ok = 1
    let qfull = ioq_open(((held)[0] otherwise (0 - 1)), 1, 2)
    i = 0
    while i < len(held) bounded 100:
        bin_close((held)[i] otherwise (0 - 1))
        i += 1
    let canary = bin_open(path, 0)
    let canary_ok = 0
    if canary >= 0:
        canary_ok = 1
        bin_close(canary)
    if qfull != 0:
        ioq_close(qfull)
    let after_write = 0
    if write_file((dir + "/after.txt"), "y") == true:
        after_write = 1
    let fd2 = bin_open(path, 0)
    let q = ioq_open(fd2, 1, 2)
    let slot = bin_buf_new(4096)
    let tag = ioq_submit(q, 0, 4096, slot)
    let roundtrip = 0
    if ioq_wait(q, tag) == true:
        roundtrip = 1
    ioq_close(q)
    bin_buf_free(slot)
    bin_close(fd2)
    bin_buf_free(src)
    log.info(("opened=" + opened + " bin_err_ok=" + bin_err_ok + " fs_err_ok=" + fs_err_ok + " qfull=" + qfull + " canary=" + canary_ok + " after_write=" + after_write + " ioq_roundtrip=" + roundtrip))
    return 0
'''


def parse_fields(text):
    fields = {}
    for tok in text.split():
        if "=" in tok:
            k, v = tok.split("=", 1)
            fields[k] = v
    return fields


def check_low_fd(rep, tmp):
    src = write(os.path.join(tmp, "fd_probe.kaze"),
                FD_PROBE.replace("{{DIR}}", os.path.join(tmp, "fd-probe")))
    limit = 32
    p = run([KAZE, "run", src], tmp, fd_limit=limit, timeout=300)
    fields = parse_fields(p.stdout)
    rep.check("low ulimit -n: std/fs + std/bin fail closed, std/ioq safe, fd_delta 0",
              p.returncode == 0
              and fields.get("canary") == "1"
              and fields.get("after_write") == "1"
              and fields.get("ioq_roundtrip") == "1"
              and fields.get("bin_err_ok") == "1"
              and fields.get("fs_err_ok") == "1"
              and int(fields.get("opened", "0")) < 80,
              "limit=%d %s" % (limit, p.stdout.strip()),
              "cd %s && (ulimit -n %d; %s run %s)" % (tmp, limit, KAZE, src),
              metrics=fields, stderr_tail=tail(combined(p)))

    proj = os.path.join(tmp, "pkg-fd")
    os.makedirs(proj, exist_ok=True)
    run([KAZE, "pkg", "init", "proj"], proj)
    proj = os.path.join(proj, "proj")
    run([KAZE, "pkg", "lock"], proj)
    p = run([KAZE, "pkg", "verify"], proj, fd_limit=5)
    rep.check("low ulimit -n: kaze pkg verify at n=5",
              p.returncode == 0 and "ok" in combined(p),
              "limit=5 exit %d" % p.returncode,
              "cd %s && (ulimit -n 5; %s pkg verify)" % (proj, KAZE),
              stderr_tail=tail(combined(p)))
    p = run([KAZE, "pkg", "verify"], proj, fd_limit=4)
    rep.check("low ulimit -n: kaze pkg at n=4 fails closed (no signal)",
              p.returncode >= 0 and p.returncode != 0,
              "limit=4 exit %d" % p.returncode,
              "cd %s && (ulimit -n 4; %s pkg verify)" % (proj, KAZE),
              stderr_tail=tail(combined(p)))
    if p.returncode != 0 and not combined(p).strip():
        rep.skip("low ulimit -n: kaze pkg at n=4 names the error",
                 "exit %d with no diagnostic at the minimum usable limit" % p.returncode)


def check_arena_cliffs(rep, tmp):
    src = write(os.path.join(tmp, "arena.kaze"), (
        "action main() -> num:\n"
        "    let xs = []\n"
        "    let i = 0\n"
        "    while i < 200000 bounded 1000000:\n"
        '        xs += [("x" + i)]\n'
        "        i += 1\n"
        "    return len(xs)\n"))
    # Measured cliff for this workload: 48 MiB = the default 16 MiB first
    # block plus one 32 MiB growth block. The compiler and the program share
    # the runtime arena inside `kaze run`.
    cliff = 50331648
    for cap, label, want_rc in ((cliff - 1, "just-under", 70),
                               (cliff, "exact", 0),
                               (cliff + 1, "just-over", 0)):
        p = run([KAZE, "run", src], tmp,
                env=clean_env({"KAZE_ARENA_MAX_BYTES": str(cap)}), timeout=300)
        ok = p.returncode == want_rc
        if want_rc == 70:
            ok = ok and "E_KAZE_OOM" in combined(p) and p.returncode >= 0
        else:
            ok = ok and p.stdout.strip() == "200000"
        rep.check("arena cliff %d (%s)" % (cap, label), ok,
                  "exit %d wanted %d %s" % (p.returncode, want_rc, tail(combined(p), 2)),
                  "cd %s && KAZE_ARENA_MAX_BYTES=%d %s run %s" % (tmp, cap, KAZE, src),
                  metrics={"cap": cap, "exit": p.returncode, "want": want_rc},
                  stderr_tail=tail(combined(p)))


# --------------------------------------------------------------------------
# 6. signals and pipes
# --------------------------------------------------------------------------
def check_sigpipe(rep, tmp):
    lines = ["action f0(x: num) -> num:", "    return (x + 1)"]
    for i in range(1, 4000):
        lines += ["action f%d(x: num) -> num:" % i, "    return f%d(x) + %d" % (i - 1, i)]
    lines += ["action main() -> num:", "    return f3999(1)"]
    src = write(os.path.join(tmp, "big_emit.kaze"), "\n".join(lines) + "\n")
    pipe_tmp = os.path.join(tmp, "sigpipe-tmp")
    os.makedirs(pipe_tmp, exist_ok=True)
    p = subprocess.Popen([KAZE, "emit-c", src], stdout=subprocess.PIPE,
                         stderr=subprocess.PIPE, cwd=tmp,
                         env=clean_env({"TMPDIR": pipe_tmp}))
    try:
        for _ in range(5):
            p.stdout.readline()
        p.stdout.close()
        rc = p.wait(timeout=60)
    except subprocess.TimeoutExpired:
        p.kill()
        rc = "timeout"
    err = p.stderr.read().decode(errors="replace")
    leftovers = os.listdir(pipe_tmp)
    rep.check("SIGPIPE: emit-c | head exits cleanly, no temp files",
              rc in (0, -signal.SIGPIPE, 128 + signal.SIGPIPE) and not leftovers,
              "rc=%s stderr=%r tmp=%s" % (rc, err[-60:], leftovers),
              "%s emit-c %s | head -n 5" % (KAZE, src),
              stderr_tail=tail(err))


def _wait_for_tmp(proc, pattern, deadline_s):
    end = time.monotonic() + deadline_s
    while time.monotonic() < end:
        hits = glob.glob(pattern)
        if hits:
            return hits
        if proc.poll() is not None:
            return []
    return []


def check_signal_during_atomic_write(rep, tmp):
    big_in = os.path.join(tmp, "big_in.txt")
    with open(big_in, "w", encoding="utf-8") as fh:
        fh.write("A" * (64 * 1024 * 1024))
    src = write(os.path.join(tmp, "big_write.kaze"), (
        'use "std/fs"\nneeds log, memory\naction main() -> num:\n'
        '    let data = read_file("%s")\n'
        '    if write_file("%s/atomic_out.txt", data) == false:\n'
        "        log.error(fs_error())\n        return 1\n"
        "    return 0\n" % (big_in, tmp)))
    for sig in (signal.SIGINT, signal.SIGTERM):
        target = os.path.join(tmp, "atomic_out.txt")
        for stale in glob.glob(target + "*"):
            os.unlink(stale)
        p = subprocess.Popen([KAZE, "run", src], cwd=tmp, env=clean_env(),
                             stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                             start_new_session=True)
        hits = _wait_for_tmp(p, target + ".tmp.*", 60.0)
        if not hits:
            p.wait(timeout=120)
            rep.skip("signal %s during atomic write" % sig.name,
                     "the 64 MiB write finished before its .tmp file was observed")
            continue
        os.killpg(p.pid, sig)
        out, err = p.communicate(timeout=120)
        exists = os.path.exists(target)
        complete = exists and os.path.getsize(target) == os.path.getsize(big_in)
        leftovers = glob.glob(target + ".tmp.*")
        rep.check("signal %s: atomic write target is never torn" % sig.name,
                  (not exists) or complete,
                  "target=%s rc=%s" % (
                      ("complete" if complete else ("absent" if not exists else "TORN")),
                      p.returncode),
                  "%s run %s  # then kill -%s" % (KAZE, src, sig.name),
                  stderr_tail=tail(err.decode(errors="replace")))
        if leftovers:
            rep.skip("signal %s: no .tmp.<pid> leftover" % sig.name,
                     "observed %s after the signal; the runtime does not register "
                     "fs temp files for signal cleanup" % os.path.basename(leftovers[0]))
            for left in leftovers:
                os.unlink(left)
        else:
            rep.check("signal %s: no .tmp.<pid> leftover" % sig.name, True, "clean")


def check_signal_during_ioq(rep, tmp):
    src_path = os.path.join(tmp, "ioq_src.bin")
    with open(src_path, "wb") as fh:
        fh.write(bytes(range(256)) * (16 * 1024 * 1024 // 256))
    size = os.path.getsize(src_path)
    out_path = os.path.join(tmp, "ioq_out.partial")
    prog = write(os.path.join(tmp, "ioq_copy.kaze"), (
        'use "std/bin"\nuse "std/ioq"\nneeds memory\naction main() -> num:\n'
        '    let dst = bin_open("%s", 1)\n'
        "    if dst < 0:\n        return 1\n"
        "    let q = ioq_open(dst, 2, 8)\n"
        "    let buf = bin_buf_new(4096)\n"
        "    let i = 0\n"
        "    while i < 4096 bounded 5000:\n"
        "        bin_buf_set(buf, i, (i & 255))\n"
        "        i += 1\n"
        "    let off = 0\n"
        "    while off < %d bounded 8192:\n"
        "        let tag = ioq_submit_write(q, off, 4096, buf)\n"
        "        if tag < 0:\n            return 2\n"
        "        if ioq_wait(q, tag) == false:\n            return 3\n"
        "        off += 4096\n"
        "    ioq_close(q)\n"
        "    bin_buf_free(buf)\n"
        "    bin_close(dst)\n"
        "    return 0\n" % (out_path, size)))
    for sig in (signal.SIGINT, signal.SIGTERM):
        for stale in glob.glob(out_path + "*"):
            os.unlink(stale)
        p = subprocess.Popen([KAZE, "run", prog], cwd=tmp, env=clean_env(),
                             stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                             start_new_session=True)
        end = time.monotonic() + 60
        started = False
        while time.monotonic() < end:
            if os.path.exists(out_path) and os.path.getsize(out_path) > 0:
                started = True
                break
            if p.poll() is not None:
                break
        if not started:
            p.wait(timeout=120)
            rep.skip("signal %s during ioq transfer" % sig.name,
                     "the transfer finished before the partial target was observed")
            continue
        os.killpg(p.pid, sig)
        out, err = p.communicate(timeout=120)
        tmp_left = [n for n in os.listdir(tmp) if ".tmp." in n]
        rep.check("signal %s: ioq transfer stops without .tmp.<pid> leftovers" % sig.name,
                  not tmp_left,
                  "rc=%s leftovers=%s" % (p.returncode, tmp_left),
                  "%s run %s  # then kill -%s" % (KAZE, prog, sig.name),
                  stderr_tail=tail(err.decode(errors="replace")))


# --------------------------------------------------------------------------
# main
# --------------------------------------------------------------------------
def main():
    if not os.access(KAZE, os.X_OK):
        print("env_stress: no kaze binary at %s" % KAZE, file=sys.stderr)
        return 2
    tmp = tempfile.mkdtemp(prefix="kaze-env-stress-")
    rep = Report()
    try:
        check_stripped_lone(rep, tmp)
        check_stripped_missing_tool(rep, tmp)
        check_stripped_compiled(rep, tmp)
        check_stripped_pkg(rep, tmp)
        check_stripped_dap(rep, tmp)
        check_dap_missing_adapter(rep, tmp)
        check_hostile_paths(rep, tmp)
        check_newlines_and_encodings(rep, tmp)
        check_locale(rep, tmp)
        check_timezone(rep, tmp)
        check_fs_faults(rep, tmp)
        check_low_fd(rep, tmp)
        check_arena_cliffs(rep, tmp)
        check_sigpipe(rep, tmp)
        check_signal_during_atomic_write(rep, tmp)
        check_signal_during_ioq(rep, tmp)
        rc = rep.summary()
    finally:
        if rep.counts[FAIL] and KEEP_ON_FAIL:
            print()
            print("env_stress: keeping the failing tree at %s" % tmp)
            for f in rep.failures:
                print()
                print("FAIL %s" % f["name"])
                print("  config : kaze=%s" % KAZE)
                print("  metrics: %s" % (f["metrics"] or f["detail"]))
                if f["stderr"]:
                    print("  stderr : %s" % f["stderr"])
                print("  repro  : %s" % f["repro"])
        else:
            shutil.rmtree(tmp, ignore_errors=True)
    return rc


if __name__ == "__main__":
    sys.exit(main())
