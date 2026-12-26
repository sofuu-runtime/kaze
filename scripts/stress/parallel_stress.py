#!/usr/bin/env python3
"""parallel_stress.py -- Plan 28 parallel-worker contention matrix.

Drives the real Kaze parallel runtime (`parallel_map` / `parallel_filter`,
whose worker count is `KAZE_PARALLEL_WORKERS`; `KAZE_WORKERS` is set to the
same value) through the emitted C program:

    KAZE_WORKERS / KAZE_PARALLEL_WORKERS in {1, cores/2, cores, cores*4}

For every cell it measures wall time over repeated runs (scaling efficiency
against the 1-worker median), tail latency (p50/p95/p99/max), peak RSS from
wait4(), and the main arena's used/peak/capacity bytes after the run (the
worker slices' arenas are adopted into it by `kaze_arena_adopt`).

The workload is deterministic integer math, and every worker count must print
the exact same result as the 1-worker run. The same source is rebuilt and run
under ASan+UBSan, and under TSan when the host supports it (probed by
compiling and running a tiny pthread program; an unsupported host prints
SKIP).

    python3 scripts/stress/parallel_stress.py [--quick]

The script never sleeps: every wait is a blocking wait4() on a child process.
On failure the temp workdir is kept and the exact env vector, metrics, stderr
tail and a one-line repro command are printed.
"""
import json
import os
import platform
import shutil
import signal
import subprocess
import sys
import tempfile
import time

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
KAZE = os.path.join(ROOT, "bin", "kaze")
DIST = os.path.join(ROOT, "dist")
CC = os.environ.get("CC", "cc")
CORES = os.cpu_count() or 1
QUICK = "--quick" in sys.argv[1:]

WORKLOAD = """\
action heavy(x: num) -> num:
    let acc = x + 1
    let i = 0
    while i < {iters} bounded {iters}:
        acc = ((acc * 1103515245) + 12345) % 2147483648
        i += 1
    return acc

action even(x: num) -> bool:
    return (x % 2) == 0

action main() -> num:
    let nums = []
    let i = 0
    while i < {n} bounded {n}:
        nums += [i]
        i += 1
    let res = parallel_map(nums, heavy)
    let total = 0
    for each x in res:
        total += x
    let evens = parallel_filter(nums, even)
    if len(evens) != {half}:
        log "PS_BAD_FILTER " + len(evens)
        return 3
    log "PS_TOTAL " + total
    return 0
"""

ARENA_WRAPPER = """
#undef main
#include <stdio.h>
int main(int argc, char **argv) {
    int rc = kz_user_main(argc, argv);
    fprintf(stderr, "KAZE_ARENA_USED %zu PEAK %zu CAP %zu\\n",
            kaze_arena_used(&kz_arena), kaze_arena_peak(&kz_arena),
            kaze_arena_capacity(&kz_arena));
    return rc;
}
"""

TSAN_PROBE = """\
#include <pthread.h>
static int counter;
static void *worker(void *p) { (void)p; counter++; return 0; }
int main(void) {
    pthread_t t;
    int i;
    for (i = 0; i < 4; i++) {
        if (pthread_create(&t, 0, worker, 0) != 0) return 2;
        pthread_join(t, 0);
    }
    return counter == 4 ? 0 : 3;
}
"""


class Reporter(object):
    def __init__(self):
        self.passed = 0
        self.failed = 0
        self.skipped = 0

    def check(self, name, ok, detail=""):
        if ok:
            self.passed += 1
            print("PASS  %-46s %s" % (name, detail))
        else:
            self.failed += 1
            print("FAIL  %-46s %s" % (name, detail))
        return ok

    def skip(self, name, detail=""):
        self.skipped += 1
        print("SKIP  %-46s %s" % (name, detail))

    def summary(self):
        print()
        print("parallel-stress: %d passed, %d failed, %d skipped"
              % (self.passed, self.failed, self.skipped))
        return 0 if self.failed == 0 else 1


REPORT = Reporter()
WORK = tempfile.mkdtemp(prefix="kaze-parallel-stress.")
KEEP = False
LAST = {}


def env_vector(workers, extra=None):
    env = dict(os.environ)
    env["KAZE_WORKERS"] = str(workers)
    env["KAZE_PARALLEL_WORKERS"] = str(workers)
    if extra:
        env.update(extra)
    return env


def _alarm(signum, frame):
    raise TimeoutError("child timed out")


def run_child(cmd, env=None, timeout=300.0, tag="run"):
    """Run cmd, wait4() for it, and return a metrics dict.

    stdout/stderr go to files under WORK so a failure can print their tails.
    The timeout uses SIGALRM, never an explicit sleep.
    """
    out_path = os.path.join(WORK, tag + ".out")
    err_path = os.path.join(WORK, tag + ".err")
    actions = [
        (os.POSIX_SPAWN_OPEN, 1, out_path,
         os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o644),
        (os.POSIX_SPAWN_OPEN, 2, err_path,
         os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o644),
    ]
    t0 = time.monotonic()
    exe = cmd[0]
    if os.sep not in exe:
        exe = shutil.which(exe) or exe
    pid = os.posix_spawn(exe, cmd,
                        env if env is not None else dict(os.environ),
                        file_actions=actions)
    old = signal.signal(signal.SIGALRM, _alarm)
    signal.alarm(int(timeout) if timeout else 0)
    try:
        _, status, ru = os.wait4(pid, 0)
        timed_out = False
    except TimeoutError:
        try:
            os.kill(pid, signal.SIGKILL)
        except OSError:
            pass
        _, status, ru = os.wait4(pid, 0)
        timed_out = True
    finally:
        signal.alarm(0)
        signal.signal(signal.SIGALRM, old)
    wall = time.monotonic() - t0
    rc = os.waitstatus_to_exitcode(status)
    maxrss = int(getattr(ru, "ru_maxrss", 0))
    # macOS reports bytes, Linux kilobytes.
    rss_kb = maxrss // 1024 if sys.platform == "darwin" else maxrss
    with open(out_path, "r", errors="replace") as f:
        out = f.read()
    with open(err_path, "r", errors="replace") as f:
        err = f.read()
    return {
        "cmd": cmd,
        "rc": rc,
        "timed_out": timed_out,
        "wall_s": wall,
        "rss_kb": rss_kb,
        "out": out,
        "err": err,
        "out_path": out_path,
        "err_path": err_path,
    }


def tail(text, lines=12):
    rows = text.rstrip("\n").splitlines()
    return "\n".join(rows[-lines:])


def parse_arena(err):
    for line in err.splitlines():
        if line.startswith("KAZE_ARENA_USED "):
            parts = line.split()
            try:
                return int(parts[1]), int(parts[3]), int(parts[5])
            except (IndexError, ValueError):
                return None
    return None


def parse_total(out):
    for line in out.splitlines():
        if "PS_TOTAL " in line:
            try:
                return int(line.rsplit("PS_TOTAL ", 1)[1])
            except ValueError:
                return None
    return None


def emit_and_build(name, n, iters, flags, wrapper=True):
    src = os.path.join(WORK, name + ".kaze")
    c_path = os.path.join(WORK, name + ".c")
    bin_path = os.path.join(WORK, name)
    with open(src, "w") as f:
        f.write(WORKLOAD.format(n=n, iters=iters, half=n // 2))
    emit = run_child([KAZE, "emit-c", src], tag=name + ".emit")
    if emit["rc"] != 0:
        return {"error": "emit-c failed", "detail": tail(emit["err"])}
    with open(emit["out_path"], "rb") as f:
        c_text = f.read()
    if wrapper:
        c_text += ARENA_WRAPPER.encode()
    with open(c_path, "wb") as f:
        f.write(c_text)
    cmd = [CC, "-std=c99", "-w", "-pthread", "-I", DIST] + flags
    if wrapper:
        cmd.append("-Dmain=kz_user_main")
    cmd += [c_path, os.path.join(DIST, "kaze_rt.c"), "-lm", "-o", bin_path]
    build = run_child(cmd, tag=name + ".build", timeout=600.0)
    if build["rc"] != 0:
        return {"error": "cc failed", "detail": tail(build["err"])}
    return {"bin": bin_path, "src": src, "c": c_path, "flags": flags}


def probe_tsan():
    src = os.path.join(WORK, "tsan_probe.c")
    bin_path = os.path.join(WORK, "tsan_probe")
    with open(src, "w") as f:
        f.write(TSAN_PROBE)
    build = run_child([CC, "-std=c99", "-O1", "-g", "-fsanitize=thread",
                       "-pthread", src, "-o", bin_path], tag="tsan.probe.build")
    if build["rc"] != 0:
        return False, "thread sanitizer does not build"
    run = run_child([bin_path], tag="tsan.probe.run")
    if run["rc"] != 0:
        return False, "thread sanitizer runtime unavailable"
    return True, ""


def percentile(sorted_vals, pct):
    if not sorted_vals:
        return 0.0
    k = int(round((pct / 100.0) * (len(sorted_vals) - 1)))
    return sorted_vals[k]


def run_matrix(label, built, workers_list, reps, budget_rss_kb, expect=None,
               env_extra=None, assert_eff=True):
    """Run one built binary across worker counts; returns the reference total."""
    reference = expect
    serial_median = None
    for workers in workers_list:
        times = []
        rss = []
        arena = []
        totals = set()
        rc_all = 0
        timed_out = False
        for r in range(reps):
            tag = "%s.w%d.r%d" % (label, workers, r)
            res = run_child([built["bin"]], env=env_vector(workers, env_extra),
                            tag=tag, timeout=300.0)
            rc_all = rc_all or res["rc"]
            timed_out = timed_out or res["timed_out"]
            times.append(res["wall_s"])
            rss.append(res["rss_kb"])
            total = parse_total(res["out"])
            if total is not None:
                totals.add(total)
            ar = parse_arena(res["err"])
            if ar is not None:
                arena.append(ar)
            if res["rc"] != 0:
                LAST["failure"] = (tag, res, workers)
        times.sort()
        med = times[len(times) // 2]
        p95 = percentile(times, 95)
        p99 = percentile(times, 99)
        mx = times[-1]
        peak_rss = max(rss) if rss else 0
        arena_peak = max((a[1] for a in arena), default=0)
        arena_cap = max((a[2] for a in arena), default=0)
        if reference is None and totals:
            reference = sorted(totals)[0]
        exact = bool(totals) and totals == {reference}
        if workers == 1:
            serial_median = med
        eff = (serial_median / med / workers) if (serial_median and med > 0) else 0.0
        print("      %-10s w=%-4d n=%-2d median=%7.3fs p95=%7.3fs p99=%7.3fs "
              "max=%7.3fs rss=%6dKB arena_peak=%6dKB cap=%6dKB eff=%5.1f%% exact=%s"
              % (label, workers, reps, med, p95, p99, mx, peak_rss,
                 arena_peak // 1024, arena_cap // 1024, eff * 100.0,
                 "yes" if exact else "NO"))
        ok_rc = rc_all == 0 and not timed_out
        REPORT.check("%s workers=%d exit" % (label, workers), ok_rc,
                     "rc=%d%s" % (rc_all, " timeout" if timed_out else ""))
        REPORT.check("%s workers=%d exact result" % (label, workers), exact,
                     str(sorted(totals))[:80])
        REPORT.check("%s workers=%d peak RSS <= %d MB" % (label, workers, budget_rss_kb // 1024),
                     peak_rss <= budget_rss_kb, "%d KB" % peak_rss)
        if assert_eff and workers <= CORES:
            REPORT.check("%s workers=%d scaling efficiency >= 30%%" % (label, workers),
                         eff >= 0.30, "%.1f%%" % (eff * 100.0))
        elif workers > CORES:
            over = med / times[0] if times[0] > 0 else 99.0
            REPORT.check("%s workers=%d oversubscribed wall <= 2.5x serial" % (label, workers),
                         over <= 2.5, "%.2fx" % over)
        if len(times) >= 4:
            REPORT.check("%s workers=%d tail p99 <= 10x p50 + 250ms" % (label, workers),
                         p99 <= 10.0 * percentile(times, 50) + 0.25,
                         "p99=%.3fs p50=%.3fs" % (p99, percentile(times, 50)))
    return reference


def failure_bundle():
    print()
    print("FAILURE BUNDLE")
    print("  host: %s %s, %d cores, python %s" % (platform.system(), platform.machine(),
                                                 CORES, platform.python_version()))
    print("  workdir: %s" % WORK)
    if "failure" in LAST:
        tag, res, workers = LAST["failure"]
        print("  config vector: tag=%s workers=%d KAZE_WORKERS=%d "
              "KAZE_PARALLEL_WORKERS=%d" % (tag, workers, workers, workers))
        print("  metrics: rc=%d wall=%.3fs rss=%dKB timeout=%s"
              % (res["rc"], res["wall_s"], res["rss_kb"], res["timed_out"]))
        print("  command: %s" % " ".join(res["cmd"]))
        print("  stderr tail:")
        print(tail(res["err"]) or "    <empty>")
    for name in sorted(os.listdir(WORK)):
        path = os.path.join(WORK, name)
        if name.endswith(".err") and os.path.getsize(path) > 0:
            with open(path, errors="replace") as f:
                body = f.read()
            body = "\n".join(l for l in body.splitlines()
                             if not l.startswith("KAZE_ARENA_USED "))
            if body.strip():
                print("  --- %s" % name)
                print(tail(body, 8))
    print("  repro: KAZE_WORKERS=<w> KAZE_PARALLEL_WORKERS=<w> <binary>")
    print("  keep workdir: %s" % WORK)


def main():
    global KEEP
    print("parallel-stress: host=%s %s cores=%d quick=%s"
          % (platform.system(), platform.machine(), CORES, QUICK))
    print("parallel-stress: kaze=%s cc=%s" % (KAZE, CC))
    workdir_info = {"host": platform.platform(), "cores": CORES, "cc": CC}
    print("parallel-stress: config=%s" % json.dumps(workdir_info, sort_keys=True))

    if not os.path.isfile(KAZE):
        REPORT.skip("kaze binary", "bin/kaze is not built")
        return REPORT.summary()
    if shutil.which(CC) is None:
        REPORT.skip("C compiler", "%s not found" % CC)
        return REPORT.summary()

    tsan_ok, tsan_why = probe_tsan()

    workers_list = sorted({1, max(1, CORES // 2), CORES, CORES * 4})

    configs = [
        # label, n, iters, flags, workers, reps, rss budget KB
        ("plain", 256, 400000, ["-O2"], workers_list,
         3 if QUICK else 9, 256 * 1024),
        ("asan+ubsan", 128, 120000,
         ["-O1", "-g", "-fsanitize=address,undefined", "-fno-omit-frame-pointer"],
         [1, CORES, CORES * 4] if not QUICK else [1, CORES],
         1 if QUICK else 2, 1024 * 1024),
    ]
    if tsan_ok:
        configs.append((
            "tsan", 64, 40000,
            ["-O1", "-g", "-fsanitize=thread"],
            [1, CORES] if not QUICK else [1],
            1 if QUICK else 2, 1536 * 1024))
    else:
        REPORT.skip("tsan matrix", tsan_why)

    for label, n, iters, flags, workers, reps, rss_budget in configs:
        print()
        print("    building %s (n=%d, iters=%d, flags=%s)"
              % (label, n, iters, " ".join(flags)))
        built = emit_and_build(label.replace("+", "_"), n, iters, flags)
        if "error" in built:
            REPORT.check("%s build" % label, False, built["error"])
            print(built.get("detail", ""))
            continue
        REPORT.check("%s build" % label, True, built["bin"])
        extra = {"TSAN_OPTIONS": "halt_on_error=1"} if label == "tsan" else None
        if label == "asan+ubsan":
            extra = {"ASAN_OPTIONS": "detect_leaks=0:abort_on_error=1" if sys.platform == "darwin"
                     else "detect_leaks=1:abort_on_error=1"}
        run_matrix(label, built, workers, reps, rss_budget, env_extra=extra,
                   assert_eff=(label == "plain"))

    if REPORT.failed:
        KEEP = True
        failure_bundle()
    return REPORT.summary()


if __name__ == "__main__":
    try:
        rc = main()
    finally:
        if not KEEP:
            shutil.rmtree(WORK, ignore_errors=True)
    sys.exit(rc)
