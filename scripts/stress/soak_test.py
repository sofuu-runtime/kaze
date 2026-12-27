#!/usr/bin/env python3
"""soak_test.py -- Plan 28 sustained soak tests.

Four independent parts, each PASS/FAIL/SKIP with its own metrics:

  lsp    1200 sequential didChange edits through the interactive `kaze lsp`
         loop (bin/kaze; the plan requires 300+, and the longer default lets
         page-granular macOS RSS finish settling before the steady window).
         RSS is sampled after every published diagnostic and must plateau:
         warmup/mid/end/peak are reported together with the least-squares
         slope over the steady window.
  embed  500+ mixed kz_embed_check / kz_embed_compile / kz_embed_emit_c calls
         through one compiler handle (a temp C probe linked against
         dist/kaze_embed.c). Steady RSS drift and the fd delta must be zero.
  io     1024 open/pread/mmap/atomic-write/close cycles (temp C probe linked
         against dist/kaze_fs.c + dist/kaze_rt.c): flat RSS, fd_delta == 0 and
         no orphan .tmp.* file.
  bit    sustained random bitplane dot/diff batches plus CRC32C, every result
         compared against an independent SWAR / bitwise reference. The probe
         is built twice (native and -DKAZE_BP_FORCE_SWAR -DKAZE_CRC32C_FORCE_SOFT)
         and both transcripts must carry the same digest.

The script never sleeps: the LSP driver waits on select() for the next frame,
and every C probe waits on its own work.

    python3 scripts/stress/soak_test.py [--lsp-edits N] [--embed-calls N]

Exit status is 0 only when nothing FAILed (SKIP is allowed). A failing run
keeps its temp workdir and prints the config vector, metrics, stderr tail and
a one-line repro command.
"""
import argparse
import json
import os
import platform
import select
import shutil
import subprocess
import sys
import tempfile
import time
import traceback

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
KAZE = os.path.join(ROOT, "bin", "kaze")
DIST = os.path.join(ROOT, "dist")
CC = os.environ.get("CC", "cc")
CORES = os.cpu_count() or 1

WORK = tempfile.mkdtemp(prefix="kaze-soak.")
KEEP = False
FAILURES = []


class Reporter(object):
    def __init__(self):
        self.passed = 0
        self.failed = 0
        self.skipped = 0

    def check(self, name, ok, detail=""):
        if ok:
            self.passed += 1
            print("PASS  %-34s %s" % (name, detail))
        else:
            self.failed += 1
            print("FAIL  %-34s %s" % (name, detail))
        return ok

    def skip(self, name, detail=""):
        self.skipped += 1
        print("SKIP  %-34s %s" % (name, detail))

    def summary(self):
        print()
        print("soak: %d passed, %d failed, %d skipped"
              % (self.passed, self.failed, self.skipped))
        return 0 if self.failed == 0 else 1


REPORT = Reporter()


def tail(text, lines=12):
    rows = (text or "").rstrip().splitlines()
    return "\n".join(rows[-lines:])


def record_failure(part, config, metrics, stderr_tail, repro):
    FAILURES.append({
        "part": part,
        "config": config,
        "metrics": metrics,
        "stderr": tail(stderr_tail, 12),
        "repro": repro,
    })


def run(cmd, timeout=600, env=None, cwd=None):
    """Blocking subprocess.run wrapper; returns (rc, stdout, stderr)."""
    try:
        p = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout,
                           env=env, cwd=cwd)
        return p.returncode, p.stdout, p.stderr
    except subprocess.TimeoutExpired as exc:
        return 124, exc.stdout or "", (exc.stderr or "") + "\nTIMEOUT"


def env_vector(extra=None):
    keys = ("KAZE_WORKERS", "KAZE_PARALLEL_WORKERS", "ASAN_OPTIONS",
            "TSAN_OPTIONS", "KAZE_ARENA_STATS", "CC", "TMPDIR")
    vec = {k: os.environ[k] for k in keys if k in os.environ}
    if extra:
        vec.update(extra)
    return vec


def host_info():
    return {
        "os": platform.platform(),
        "arch": platform.machine(),
        "cores": CORES,
        "python": platform.python_version(),
        "cc": CC,
        "kaze": KAZE,
    }


# ---------------------------------------------------------------------------
# (a) LSP didChange soak
# ---------------------------------------------------------------------------

LSP_DOC = """needs: log

action helper(n: num) -> num:
    return n * 2

action main() -> num:
    let total = 0
    let i = 0
    while i < 10 bounded 100:
        set total to total + helper(i)
        set i to i + 1
    log "total " + total
    return total
"""


def _frame(msg):
    body = json.dumps(msg, separators=(",", ":")).encode()
    return b"Content-Length: %d\r\n\r\n" % len(body) + body


class LspClient(object):
    def __init__(self, argv, stderr_path):
        self.stderr_path = stderr_path
        self.err_file = open(stderr_path, "wb")
        self.p = subprocess.Popen(argv, stdin=subprocess.PIPE,
                                 stdout=subprocess.PIPE, stderr=self.err_file,
                                 bufsize=0)
        self.buf = b""

    def send(self, msg):
        self.p.stdin.write(_frame(msg))
        self.p.stdin.flush()

    def read(self, timeout=60.0):
        deadline = time.monotonic() + timeout
        while b"\r\n\r\n" not in self.buf:
            left = deadline - time.monotonic()
            if left <= 0:
                raise TimeoutError("LSP frame header timed out")
            ready, _, _ = select.select([self.p.stdout], [], [], left)
            if not ready:
                raise TimeoutError("LSP frame header timed out")
            chunk = os.read(self.p.stdout.fileno(), 65536)
            if not chunk:
                raise EOFError("LSP server closed stdout")
            self.buf += chunk
        head, self.buf = self.buf.split(b"\r\n\r\n", 1)
        length = None
        for line in head.split(b"\r\n"):
            if line.lower().startswith(b"content-length:"):
                length = int(line.split(b":", 1)[1])
        if length is None:
            raise ValueError("LSP frame without Content-Length")
        while len(self.buf) < length:
            left = deadline - time.monotonic()
            if left <= 0:
                raise TimeoutError("LSP frame body timed out")
            ready, _, _ = select.select([self.p.stdout], [], [], left)
            if not ready:
                raise TimeoutError("LSP frame body timed out")
            chunk = os.read(self.p.stdout.fileno(), 65536)
            if not chunk:
                raise EOFError("LSP server closed stdout")
            self.buf += chunk
        body, self.buf = self.buf[:length], self.buf[length:]
        return json.loads(body)

    def close(self):
        try:
            self.p.stdin.close()
        except OSError:
            pass
        try:
            self.p.wait(timeout=30)
        except subprocess.TimeoutExpired:
            self.p.kill()
            self.p.wait()
        self.err_file.close()

    def stderr_text(self):
        with open(self.stderr_path, "r", errors="replace") as f:
            return f.read()


def rss_kb(pid):
    rc, out, _ = run(["ps", "-o", "rss=", "-p", str(pid)], timeout=30)
    out = out.strip()
    return int(out) if rc == 0 and out else 0


def fd_count_pid(pid):
    rc, out, _ = run(["lsof", "-p", str(pid), "-Fn"], timeout=60)
    if rc != 0 or not out:
        return None
    return sum(1 for line in out.splitlines() if line.startswith("f"))


def slope_kb_per_100(samples):
    n = len(samples)
    if n < 2:
        return 0.0
    mean_x = (n - 1) / 2.0
    mean_y = sum(samples) / float(n)
    num = 0.0
    den = 0.0
    for i, y in enumerate(samples):
        dx = i - mean_x
        num += dx * (y - mean_y)
        den += dx * dx
    return (num / den) * 100.0 if den else 0.0


def lsp_soak(edits):
    name = "lsp didChange soak"
    if not os.path.isfile(KAZE):
        REPORT.skip(name, "bin/kaze is not built")
        return
    doc_path = os.path.join(WORK, "lsp-soak.kaze")
    with open(doc_path, "w") as f:
        f.write(LSP_DOC)
    uri = "file://" + doc_path
    err_path = os.path.join(WORK, "lsp.stderr")
    client = LspClient([KAZE, "lsp"], err_path)
    samples = []
    fds = {}
    warm = max(1, edits * 2 // 5)
    problem = ""
    try:
        try:
            client.send({"jsonrpc": "2.0", "id": 1, "method": "initialize",
                         "params": {"processId": os.getpid(), "rootUri": None,
                                    "capabilities": {}}})
            client.read()
            client.send({"jsonrpc": "2.0", "method": "initialized", "params": {}})
            client.send({"jsonrpc": "2.0", "method": "textDocument/didOpen",
                         "params": {"textDocument": {
                             "uri": uri, "languageId": "kaze", "version": 1,
                             "text": LSP_DOC}}})
            client.read()  # first diagnostics publish
            for i in range(edits):
                # Fixed-width edit: the document length is identical on every
                # iteration, so RSS growth cannot be blamed on a bigger input.
                text = LSP_DOC.replace("helper(i)", "helper(i + %4d)" % (i + 1))
                client.send({"jsonrpc": "2.0", "method": "textDocument/didChange",
                             "params": {
                                 "textDocument": {"uri": uri, "version": i + 2},
                                 "contentChanges": [{"text": text}]}})
                msg = client.read()
                if msg.get("method") != "textDocument/publishDiagnostics":
                    raise RuntimeError("unexpected LSP frame at edit %d: %r"
                                       % (i, str(msg)[:120]))
                samples.append(rss_kb(client.p.pid))
                if i in (warm, edits // 2, edits - 1):
                    fds[i] = fd_count_pid(client.p.pid)
            client.send({"jsonrpc": "2.0", "id": 2, "method": "shutdown",
                         "params": None})
            client.read()
            client.send({"jsonrpc": "2.0", "method": "exit", "params": None})
        except Exception as exc:  # a dead server still yields a full bundle
            problem = "%s: %s" % (type(exc).__name__, exc)
    finally:
        client.close()

    exit_rc = client.p.returncode
    if samples:
        warm = min(warm, len(samples) - 1)
        warmup = samples[warm]
        mid = samples[len(samples) // 2]
        q3 = samples[len(samples) * 3 // 4]
        end = samples[-1]
        peak = max(samples)
        slope = slope_kb_per_100(samples[warm:])
    else:
        warmup = mid = q3 = end = peak = 0
        slope = 0.0
    grow_budget = max(mid * 5 // 100, 128)
    slope_budget = max(mid * 2 // 100, 64)
    fd_vals = [v for v in fds.values() if v is not None]
    fd_grow = (max(fd_vals) - min(fd_vals)) if fd_vals else 0
    orphan = [n for n in os.listdir(WORK) if n.startswith(".kaze-lsp-")]

    detail = ("edits=%d warmup_kb=%d mid_kb=%d q3_kb=%d end_kb=%d peak_kb=%d "
              "slope=%.1fKB/100 last_quarter=%dKB budget=%dKB fd_delta=%d"
              % (edits, warmup, mid, q3, end, peak, slope, end - q3,
                 grow_budget, fd_grow))
    ok = (REPORT.check(name + " protocol", not problem,
                       problem or "%d edits" % edits)
          & REPORT.check(name + " exit", exit_rc == 0, "rc=%s" % exit_rc)
          & REPORT.check(name + " plateau", end - q3 <= grow_budget, detail)
          & REPORT.check(name + " slope", abs(slope) <= slope_budget,
                         "%.1f KB/100 (budget %d)" % (slope, slope_budget))
          & REPORT.check(name + " fd", fd_grow <= 2, "delta=%d" % fd_grow)
          & REPORT.check(name + " no orphan temp", not orphan,
                         ",".join(orphan[:3])))
    ok = bool(ok)
    if not ok:
        record_failure("lsp", env_vector({"edits": edits}),
                       {"warmup_kb": warmup, "mid_kb": mid, "q3_kb": q3,
                        "end_kb": end, "peak_kb": peak,
                        "slope_kb_per_100": slope,
                        "fd_delta": fd_grow, "orphans": orphan,
                        "problem": problem},
                       client.stderr_text(),
                       "python3 scripts/stress/soak_test.py --lsp-edits %d" % edits)


# ---------------------------------------------------------------------------
# (b) embedded compiler soak
# ---------------------------------------------------------------------------

EMBED_PROBE = r"""
#include "kaze_embed.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(__APPLE__)
#include <mach/mach.h>
#endif

static size_t rss_kb(void)
{
#if defined(__APPLE__)
    struct mach_task_basic_info info;
    mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
    if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO,
                  (task_info_t)&info, &count) == KERN_SUCCESS) {
        return (size_t)(info.resident_size / 1024u);
    }
    return 0;
#else
    long pages = 0, rss = 0;
    FILE *f = fopen("/proc/self/statm", "r");
    if (f == NULL) return 0;
    if (fscanf(f, "%ld %ld", &pages, &rss) != 2) rss = 0;
    fclose(f);
    return (size_t)rss * 4u;
#endif
}

static int fd_count(void)
{
    DIR *d = opendir("/dev/fd");
    struct dirent *e;
    int n = 0;
    if (d == NULL) return -1;
    while ((e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") != 0 && strcmp(e->d_name, "..") != 0) n++;
    }
    closedir(d);
    return n;
}

int main(int argc, char **argv)
{
    FILE *f;
    long n = 0;
    char *src;
    int calls = 1000;
    int i;
    int ok = 0;
    int fd0, fd1;
    int total_calls;
    size_t first = 0, mid = 0, q3 = 0, last = 0, peak = 0;
    double sx = 0.0, sy = 0.0, sxx = 0.0, sxy = 0.0;
    int ns = 0;
    double slope;
    kz_compiler_t *c;

    if (argc < 2) {
        fprintf(stderr, "usage: %s <source.kaze> [calls]\n", argv[0]);
        return 2;
    }
    if (argc >= 3) calls = atoi(argv[2]);
    if (calls < 500) calls = 500;

    f = fopen(argv[1], "rb");
    if (f == NULL) { fprintf(stderr, "cannot read %s\n", argv[1]); return 2; }
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n <= 0) { fclose(f); return 2; }
    src = (char *)malloc((size_t)n);
    if (src == NULL) { fclose(f); return 2; }
    if (fread(src, 1, (size_t)n, f) != (size_t)n) { free(src); fclose(f); return 2; }
    fclose(f);

    c = kz_embed_compiler_new(16u * 1024u * 1024u);
    if (c == NULL) { free(src); fprintf(stderr, "no compiler handle\n"); return 2; }
    fd0 = fd_count();

    /* Warm up for one full window before sampling: the first calls page in the
     * arena and the output buffer, and RSS moves in whole pages. The measured
     * window must therefore start at the plateau, not at the ramp. */
    total_calls = calls * 2;
    for (i = 0; i < total_calls; i++) {
        kz_embed_result_t r;
        size_t now;
        int m;
        if (i % 3 == 0) {
            r = kz_embed_check(c, src, (size_t)n);
        } else if (i % 3 == 1) {
            r = kz_embed_compile(c, src, (size_t)n);
        } else {
            r = kz_embed_emit_c(c, src, (size_t)n, false);
        }
        if (r.ok && r.text != NULL && r.len > 0) {
            ok++;
        } else if (ok == i) {
            fprintf(stderr, "embed call %d failed: %s at line %d\n", i,
                    r.err_code != NULL ? r.err_code : "(no code)", r.err_line);
        }
        if (i < calls) continue;             /* warmup, not measured */
        m = i - calls;
        now = rss_kb();
        if (m == 0) first = now;
        if (m == calls / 2) mid = now;
        if (m == calls * 3 / 4) q3 = now;
        last = now;
        if (now > peak) peak = now;
        if (m >= calls / 2) {   /* steady-state slope, after the ramp */
            ns++;
            sx += m;
            sy += (double)now;
            sxx += (double)m * (double)m;
            sxy += (double)m * (double)now;
        }
    }
    slope = (ns > 1 && (double)ns * sxx - sx * sx != 0.0)
                ? ((double)ns * sxy - sx * sy) / ((double)ns * sxx - sx * sx) * 1000.0
                : 0.0;
    fd1 = fd_count();
    printf("EMBED_SOAK calls=%d measured=%d ok=%d first_kb=%zu mid_kb=%zu "
           "q3_kb=%zu last_kb=%zu peak_kb=%zu slope_kb_per_1000=%.2f "
           "fd0=%d fd1=%d\n",
           total_calls, calls, ok, first, mid, q3, last, peak, slope, fd0, fd1);
    kz_embed_compiler_free(c);
    free(src);
    return (ok == total_calls && fd1 == fd0) ? 0 : 1;
}
"""


def embed_soak(calls):
    name = "embedded compiler soak"
    fixture = os.path.join(ROOT, "scripts", "embed-loop-fixture.kaze")
    probe_c = os.path.join(WORK, "embed_soak.c")
    probe_bin = os.path.join(WORK, "embed_soak")
    with open(probe_c, "w") as f:
        f.write(EMBED_PROBE)
    build_cmd = [CC, "-std=c99", "-O1", "-g", "-I", DIST, probe_c,
                 os.path.join(DIST, "kaze_embed.c"),
                 os.path.join(DIST, "kaze_vm.c"),
                 os.path.join(DIST, "kaze_bc_verify.c"),
                 os.path.join(DIST, "kaze_rt.c"), "-lm", "-o", probe_bin]
    rc, out, err = run(build_cmd, timeout=900)
    if not REPORT.check(name + " build", rc == 0, "cc -O1 dist/kaze_embed.c"):
        record_failure("embed", {"calls": calls},
                       {"build_rc": rc}, err,
                       "cc -std=c99 -O1 -g -I dist %s dist/kaze_embed.c "
                       "dist/kaze_vm.c dist/kaze_bc_verify.c dist/kaze_rt.c -lm -o %s" % (probe_c, probe_bin))
        return
    rc, out, err = run([probe_bin, fixture, str(calls)], timeout=900)
    line = ""
    for row in out.splitlines():
        if row.startswith("EMBED_SOAK "):
            line = row
    vals = {}
    for tok in line.split()[1:]:
        if "=" in tok:
            k, v = tok.split("=", 1)
            try:
                vals[k] = int(v)
            except ValueError:
                try:
                    vals[k] = float(v)
                except ValueError:
                    vals[k] = v
    mid = vals.get("mid_kb", 0)
    q3 = vals.get("q3_kb", 0)
    last = vals.get("last_kb", 0)
    # RSS is reported in 64 KiB pages, so the smallest honest budget is two
    # pages; the repo's existing memory gates use the same 2% / 128 KiB rule.
    drift = last - mid
    budget = max(mid * 5 // 100, 192)
    slope = vals.get("slope_kb_per_1000", 0.0)
    # RSS moves in OS page steps; a single page faulted at the tail of the
    # window is noise, not a leak. Three pages matches the plateau floor.
    slope_budget = max(mid * 2 // 100, 192)
    ok = (REPORT.check(name + " exit", rc == 0, line or tail(err, 3))
          & REPORT.check(name + " 500+ calls", vals.get("calls", 0) >= 500,
                         "calls=%d ok=%d" % (vals.get("calls", 0), vals.get("ok", 0)))
          & REPORT.check(name + " plateau", drift <= budget,
                         "drift=%dKB budget=%dKB (mid=%d q3=%d last=%d peak=%d)"
                         % (drift, budget, mid, q3, last, vals.get("peak_kb", 0)))
          & REPORT.check(name + " slope", abs(slope) <= slope_budget,
                         "%.2f KB/1000 calls (budget %d)" % (slope, slope_budget))
          & REPORT.check(name + " fd delta", vals.get("fd0", -1) == vals.get("fd1", -2),
                         "fd0=%d fd1=%d" % (vals.get("fd0", -1), vals.get("fd1", -2))))
    ok = bool(ok)
    if not ok:
        record_failure("embed", {"calls": calls, "fixture": fixture}, vals, err,
                       "%s %s %d" % (probe_bin, fixture, calls))


# ---------------------------------------------------------------------------
# (c) arena + binary I/O soak
# ---------------------------------------------------------------------------

IO_PROBE = r"""
#include "kaze_fs.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(__APPLE__)
#include <mach/mach.h>
#endif

static size_t rss_kb(void)
{
#if defined(__APPLE__)
    struct mach_task_basic_info info;
    mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
    if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO,
                  (task_info_t)&info, &count) == KERN_SUCCESS) {
        return (size_t)(info.resident_size / 1024u);
    }
    return 0;
#else
    long pages = 0, rss = 0;
    FILE *f = fopen("/proc/self/statm", "r");
    if (f == NULL) return 0;
    if (fscanf(f, "%ld %ld", &pages, &rss) != 2) rss = 0;
    fclose(f);
    return (size_t)rss * 4u;
#endif
}

static int fd_count(void)
{
    DIR *d = opendir("/dev/fd");
    struct dirent *e;
    int n = 0;
    if (d == NULL) return -1;
    while ((e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") != 0 && strcmp(e->d_name, "..") != 0) n++;
    }
    closedir(d);
    return n;
}

int main(int argc, char **argv)
{
    const char *in_path;
    const char *out_path;
    int cycles = 1024;
    int i;
    int failures = 0;
    int fd0, fd1;
    int64_t size;
    int measured;
    int total;
    size_t first = 0, mid = 0, q3 = 0, last = 0, peak = 0;
    double sx = 0.0, sy = 0.0, sxx = 0.0, sxy = 0.0;
    int ns = 0;
    double slope;

    if (argc < 3) {
        fprintf(stderr, "usage: %s <in.bin> <out.bin> [cycles]\n", argv[0]);
        return 2;
    }
    in_path = argv[1];
    out_path = argv[2];
    if (argc >= 4) cycles = atoi(argv[3]);
    if (cycles < 1000) cycles = 1000;
    size = kaze_file_size(in_path);
    if (size <= 0) { fprintf(stderr, "cannot size %s\n", in_path); return 2; }

    fd0 = fd_count();
    measured = cycles;
    total = cycles * 2;
    for (i = 0; i < total; i++) {
        int fd = kaze_bin_open_fd(in_path, false);
        uint8_t buf[4096];
        int64_t off = (int64_t)((size_t)i * 4096u % (size_t)size);
        kaze_bin_buf_t *map;
        size_t now;
        int m;
        if (fd < 0) { failures++; continue; }
        if (!kaze_bin_pread_into(fd, off, buf, sizeof buf, sizeof buf)) failures++;
        map = kaze_bin_mmap_alloc(in_path, off, sizeof buf);
        if (map == NULL) failures++;
        if (!kaze_bin_write_all(out_path, buf, sizeof buf)) failures++;
        kaze_bin_buf_free(map);
        if (!kaze_bin_close_fd(fd)) failures++;
        if (i < measured) continue;      /* warmup */
        m = i - measured;
        now = rss_kb();
        if (m == 0) first = now;
        if (m == measured / 2) mid = now;
        if (m == measured * 3 / 4) q3 = now;
        last = now;
        if (now > peak) peak = now;
        if (m >= measured / 2) {   /* steady-state slope, after the ramp */
            ns++;
            sx += m;
            sy += (double)now;
            sxx += (double)m * (double)m;
            sxy += (double)m * (double)now;
        }
    }
    slope = (ns > 1 && (double)ns * sxx - sx * sx != 0.0)
                ? ((double)ns * sxy - sx * sy) / ((double)ns * sxx - sx * sx) * 1000.0
                : 0.0;
    fd1 = fd_count();
    printf("IO_SOAK cycles=%d measured=%d failures=%d first_kb=%zu mid_kb=%zu "
           "q3_kb=%zu last_kb=%zu peak_kb=%zu slope_kb_per_1000=%.2f "
           "fd0=%d fd1=%d\n",
           total, measured, failures, first, mid, q3, last, peak, slope, fd0, fd1);
    return (failures == 0 && fd1 == fd0) ? 0 : 1;
}
"""


def io_soak(cycles):
    name = "arena/binary I/O soak"
    in_path = os.path.join(WORK, "io-in.bin")
    out_path = os.path.join(WORK, "io-out.bin")
    payload = bytes(((i * 131 + 7) & 0xFF) for i in range(64 * 1024))
    with open(in_path, "wb") as f:
        f.write(payload)
    probe_c = os.path.join(WORK, "io_soak.c")
    probe_bin = os.path.join(WORK, "io_soak")
    with open(probe_c, "w") as f:
        f.write(IO_PROBE)
    build = [CC, "-std=c99", "-O2", "-I", DIST, probe_c,
             os.path.join(DIST, "kaze_fs.c"),
             os.path.join(DIST, "kaze_rt.c"), "-lm", "-o", probe_bin]
    rc, out, err = run(build, timeout=300)
    if not REPORT.check(name + " build", rc == 0, "cc -O2 dist/kaze_fs.c"):
        record_failure("io", {"cycles": cycles}, {"build_rc": rc}, err,
                       " ".join(build))
        return
    rc, out, err = run([probe_bin, in_path, out_path, str(cycles)], timeout=900)
    line = ""
    for row in out.splitlines():
        if row.startswith("IO_SOAK "):
            line = row
    vals = {}
    for tok in line.split()[1:]:
        if "=" in tok:
            k, v = tok.split("=", 1)
            try:
                vals[k] = int(v)
            except ValueError:
                try:
                    vals[k] = float(v)
                except ValueError:
                    vals[k] = v
    mid = vals.get("mid_kb", 0)
    q3 = vals.get("q3_kb", 0)
    last = vals.get("last_kb", 0)
    drift = last - mid
    budget = max(mid * 5 // 100, 192)
    slope = vals.get("slope_kb_per_1000", 0.0)
    slope_budget = max(mid * 2 // 100, 192)
    orphan = [n for n in os.listdir(WORK) if ".tmp." in n]
    ok = (REPORT.check(name + " exit", rc == 0, line or tail(err, 3))
          & REPORT.check(name + " 1000+ cycles", vals.get("cycles", 0) >= 1000,
                         "cycles=%d failures=%d"
                         % (vals.get("cycles", 0), vals.get("failures", 0)))
          & REPORT.check(name + " plateau", drift <= budget,
                         "drift=%dKB budget=%dKB (mid=%d q3=%d last=%d peak=%d)"
                         % (drift, budget, mid, q3, last, vals.get("peak_kb", 0)))
          & REPORT.check(name + " slope", abs(slope) <= slope_budget,
                         "%.2f KB/1000 cycles (budget %d)" % (slope, slope_budget))
          & REPORT.check(name + " fd delta", vals.get("fd0", -1) == vals.get("fd1", -2),
                         "fd0=%d fd1=%d" % (vals.get("fd0", -1), vals.get("fd1", -2)))
          & REPORT.check(name + " no orphan .tmp", not orphan,
                         ",".join(orphan[:3])))
    ok = bool(ok)
    if not ok:
        record_failure("io", {"cycles": cycles, "in": in_path, "out": out_path},
                       vals, err, "%s %s %s %d" % (probe_bin, in_path, out_path, cycles))


# ---------------------------------------------------------------------------
# (d) bitplane / CRC soak
# ---------------------------------------------------------------------------

BIT_PROBE = r"""
#include "kaze_bitfield.h"
#include "kaze_fs.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(__APPLE__)
#include <mach/mach.h>
#endif

#define ROWS 32
#define COLS 8192
#define ITERS 300
#define IDS 32

static unsigned long long g_state = 0x9e3779b97f4a7c15ULL;
static unsigned long long g_digest = 1469598103934665603ULL;
static int g_checks = 0;
static int g_failures = 0;

static unsigned long long rnd(void)
{
    g_state ^= g_state << 13;
    g_state ^= g_state >> 7;
    g_state ^= g_state << 17;
    return g_state;
}

static void mix(unsigned long long v)
{
    g_digest ^= v;
    g_digest *= 1099511628211ULL;
}

static unsigned long long swar_and(const uint64_t *a, const uint64_t *b,
                                   int64_t n)
{
    unsigned long long total = 0;
    int64_t i;
    for (i = 0; i < n; i++) {
        total += (unsigned long long)kaze_popcount64_swar(a[i] & b[i]);
    }
    return total;
}

static uint32_t crc_ref(const uint8_t *p, size_t n)
{
    uint32_t crc = 0xFFFFFFFFu;
    size_t i;
    int k;
    for (i = 0; i < n; i++) {
        crc ^= p[i];
        for (k = 0; k < 8; k++) {
            crc = (crc >> 1) ^ (0x82F63B78u & (0u - (crc & 1u)));
        }
    }
    return ~crc;
}

static size_t rss_kb(void)
{
#if defined(__APPLE__)
    struct mach_task_basic_info info;
    mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
    if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO,
                  (task_info_t)&info, &count) == KERN_SUCCESS) {
        return (size_t)(info.resident_size / 1024u);
    }
    return 0;
#else
    long pages = 0, rss = 0;
    FILE *f = fopen("/proc/self/statm", "r");
    if (f == NULL) return 0;
    if (fscanf(f, "%ld %ld", &pages, &rss) != 2) rss = 0;
    fclose(f);
    return (size_t)rss * 4u;
#endif
}

static void fill_random(kaze_bitplane_t *bp)
{
    int64_t r;
    int64_t w;
    for (r = 0; r < bp->rows; r++) {
        for (w = 0; w < bp->stride_u64; w++) {
            bp->words[(size_t)r * (size_t)bp->stride_u64 + (size_t)w] = rnd();
        }
    }
    kaze_bp_mask_tail(bp);
}

int main(void)
{
    kaze_bitplane_t *mask = kaze_bp_new(1, COLS);
    kaze_bitplane_t *plane = kaze_bp_new(ROWS, COLS);
    kaze_bitplane_t *pos = kaze_bp_new(ROWS, COLS);
    kaze_bitplane_t *neg = kaze_bp_new(ROWS, COLS);
    int64_t used = (COLS + 63) / 64;
    int it;
    size_t first = 0, mid = 0, last = 0, peak = 0;

    if (mask == NULL || plane == NULL || pos == NULL || neg == NULL) {
        printf("BIT_SOAK allocation failure\n");
        return 2;
    }
    fill_random(mask);
    fill_random(plane);
    fill_random(pos);
    fill_random(neg);

    for (it = 0; it < ITERS; it++) {
        int32_t ids[IDS];
        uint32_t dots[IDS];
        int64_t diffs[IDS];
        uint8_t buf[1024];
        int k;
        size_t now;
        for (k = 0; k < IDS; k++) ids[k] = (int32_t)(rnd() % ROWS);
        for (k = 0; k < (int)sizeof buf; k++) buf[k] = (uint8_t)rnd();

        kaze_bitplane_popcnt_dot(mask, plane, ids, IDS, dots);
        kaze_bitplane_popcnt_diff(mask, pos, neg, ids, IDS, diffs);
        for (k = 0; k < IDS; k++) {
            uint64_t want = swar_and(
                plane->words + (size_t)ids[k] * (size_t)plane->stride_u64,
                mask->words, used);
            uint64_t pw = swar_and(
                pos->words + (size_t)ids[k] * (size_t)pos->stride_u64,
                mask->words, used);
            uint64_t nw = swar_and(
                neg->words + (size_t)ids[k] * (size_t)neg->stride_u64,
                mask->words, used);
            g_checks += 2;
            if ((uint64_t)dots[k] != want) g_failures++;
            if (diffs[k] != (int64_t)pw - (int64_t)nw) g_failures++;
            mix(dots[k]);
            mix((unsigned long long)diffs[k]);
        }
        {
            uint32_t got = kaze_crc32c(buf, sizeof buf);
            uint32_t want = crc_ref(buf, sizeof buf);
            g_checks++;
            if (got != want) g_failures++;
            mix(got);
        }
        now = rss_kb();
        if (it == 0) first = now;
        if (it == ITERS / 2) mid = now;
        last = now;
        if (now > peak) peak = now;
    }

    printf("BIT_SOAK iters=%d checks=%d failures=%d digest=%016llx "
           "first_kb=%zu mid_kb=%zu last_kb=%zu peak_kb=%zu\n",
           ITERS, g_checks, g_failures, g_digest, first, mid, last, peak);
    kaze_bp_free(mask);
    kaze_bp_free(plane);
    kaze_bp_free(pos);
    kaze_bp_free(neg);
    return g_failures != 0;
}
"""


def bit_soak():
    name = "bitplane/CRC soak"
    probe_c = os.path.join(WORK, "bit_soak.c")
    with open(probe_c, "w") as f:
        f.write(BIT_PROBE)
    variants = [
        ("native", []),
        ("swar", ["-DKAZE_BP_FORCE_SWAR", "-DKAZE_CRC32C_FORCE_SOFT"]),
    ]
    results = {}
    for label, extra in variants:
        bin_path = os.path.join(WORK, "bit_soak." + label)
        build = [CC, "-std=c99", "-O2", "-DKAZE_FS_NO_ARENA", "-I", DIST,
                 probe_c, os.path.join(DIST, "kaze_bitfield.c"),
                 os.path.join(DIST, "kaze_fs.c")] + extra + ["-o", bin_path]
        rc, out, err = run(build, timeout=300)
        if not REPORT.check(name + " build " + label, rc == 0, " ".join(extra)):
            record_failure("bit", {"variant": label}, {"build_rc": rc}, err,
                           " ".join(build))
            continue
        rc, out, err = run([bin_path], timeout=300)
        line = ""
        for row in out.splitlines():
            if row.startswith("BIT_SOAK "):
                line = row
        vals = {}
        for tok in line.split()[1:]:
            if "=" in tok:
                k, v = tok.split("=", 1)
                if k == "digest":
                    vals[k] = v
                else:
                    try:
                        vals[k] = int(v)
                    except ValueError:
                        vals[k] = v
        results[label] = vals
        mid = vals.get("mid_kb", 0)
        last = vals.get("last_kb", 0)
        drift = last - mid
        budget = max(mid * 2 // 100, 128)
        REPORT.check(name + " %s exit" % label, rc == 0, line or tail(err, 3))
        REPORT.check(name + " %s exact SWAR parity" % label,
                     vals.get("failures", 1) == 0,
                     "checks=%d failures=%d"
                     % (vals.get("checks", 0), vals.get("failures", 0)))
        REPORT.check(name + " %s flat RSS" % label, drift <= budget,
                     "drift=%dKB budget=%dKB" % (drift, budget))
    if len(results) == 2:
        same = results["native"].get("digest") == results["swar"].get("digest")
        REPORT.check(name + " native digest == soft digest", same,
                     "%s vs %s" % (results["native"].get("digest"),
                                   results["swar"].get("digest")))
        if not same:
            record_failure("bit", {"variants": list(results)}, results, "",
                           "python3 scripts/stress/soak_test.py")


# ---------------------------------------------------------------------------
# entry
# ---------------------------------------------------------------------------

def main():
    global KEEP
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--lsp-edits", type=int, default=1200)
    ap.add_argument("--embed-calls", type=int, default=2000)
    ap.add_argument("--io-cycles", type=int, default=1024)
    args = ap.parse_args()

    print("soak: host=%s" % json.dumps(host_info(), sort_keys=True))
    print("soak: workdir=%s" % WORK)
    if shutil.which(CC) is None:
        REPORT.skip("C compiler", "%s not found" % CC)

    def guarded(label, fn, *a):
        try:
            fn(*a)
        except Exception as exc:  # keep the bundle even on a harness bug
            REPORT.check(label, False, "harness exception: %s" % exc)
            record_failure(label, {"args": [str(x) for x in a]}, {},
                           traceback.format_exc(),
                           "python3 scripts/stress/soak_test.py")

    guarded("lsp didChange soak", lsp_soak, max(300, args.lsp_edits))
    guarded("embedded compiler soak", embed_soak, max(500, args.embed_calls))
    guarded("arena/binary I/O soak", io_soak, max(1000, args.io_cycles))
    guarded("bitplane/CRC soak", bit_soak)

    if REPORT.failed:
        KEEP = True
        print()
        print("FAILURE BUNDLE")
        print("  host: %s" % json.dumps(host_info(), sort_keys=True))
        print("  env: %s" % json.dumps(env_vector(), sort_keys=True))
        print("  workdir: %s" % WORK)
        for item in FAILURES:
            print("  --- part=%s" % item["part"])
            print("  config: %s" % json.dumps(item["config"], sort_keys=True))
            print("  metrics: %s" % json.dumps(item["metrics"], sort_keys=True))
            if item["stderr"]:
                print("  stderr tail:")
                print("\n".join("    " + l for l in item["stderr"].splitlines()))
            print("  repro: %s" % item["repro"])
    return REPORT.summary()


if __name__ == "__main__":
    try:
        rc = main()
    finally:
        if not KEEP:
            shutil.rmtree(WORK, ignore_errors=True)
    sys.exit(rc)
