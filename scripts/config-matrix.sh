#!/usr/bin/env bash
# config-matrix.sh -- Plan 28 workstream 4.1 multi-config build / compiler /
# target matrix.
#
# Runs the real core + stdlib + runtime corpus through every configuration cell
# that is meaningful on this host:
#
#   * C compilers: cc (Apple clang), gcc (only when it is genuinely GNU gcc),
#     zig cc
#   * Optimization: -O0, -O2, -O3, -Os
#   * Standard: -std=c99 -pedantic -Werror on every Kaze runtime unit (no -w)
#   * Targets / word size: native arm64, wasm32 via emcc with KAZE_USE_DOUBLE,
#     thumb-freestanding-eabi (SKIP when the cross toolchain is absent)
#   * Heap mode: default heap arena and -DKAZE_NO_HEAP static pool
#   * Sanitizers: plain, ASan+UBSan, TSan
#   * Kernel fallbacks: native SIMD/hardware CRC, -DKAZE_BP_FORCE_SWAR,
#     -DKAZE_CRC32C_FORCE_SOFT
#   * GPU backends: KAZE_GPU=cpu + KAZE_GPU_CPU_FALLBACKS=0; metal/wgpu/vulkan
#     are reported SKIP on a machine without a full local GGUF model (never a
#     fabricated PASS; weights are never downloaded)
#
# Every cell writes one JSON line to <out>/matrix-results.jsonl:
#   {cell,status,exit_code,stdout_sha256,compile_ms,binary_bytes,run_ms,peak_rss_kb}
# Optional fields include config, reason, exit_codes and metrics.
#
# Observable output, exit codes and E_KAZE_* diagnostics must be byte-identical
# across every applicable cell. The first mismatch fails the gate immediately
# and prints the minimal diff between the two config vectors, keeps the failed
# $TMP (KAZE_KEEP_TMP_ON_FAIL defaults on), and prints the failure repro bundle.
#
#   bash scripts/config-matrix.sh [--out DIR] [--list]
set -u
ROOT=$(cd "$(dirname "$0")/.." && pwd)
cd "$ROOT" || exit 2
export KAZE_MATRIX_ROOT="$ROOT"
exec python3 - "$@" <<'PY'
from __future__ import annotations

import argparse
import difflib
import hashlib
import json
import os
import platform
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import time

ROOT = os.environ["KAZE_MATRIX_ROOT"]
sys.path.insert(0, os.path.join(ROOT, "scripts", "stress"))
try:
    import repro_bundle as repro
except Exception:
    repro = None


class ChildTimeout(Exception):
    pass


def _alarm(signum, frame):
    raise ChildTimeout()


def _child_maxrss_kb(ru_maxrss):
    if sys.platform == "darwin":
        return float(ru_maxrss) / 1024.0
    return float(ru_maxrss)


def run_measured(argv, *, cwd, env, timeout=180.0):
    """Fork/exec argv, capture stdout/stderr and exact child rusage.

    Uses fork + wait4 so peak RSS belongs to this child, not to an earlier
    sibling, and a real-time timer bounds a hung compiler.
    """
    counter = run_measured.counter = getattr(run_measured, "counter", 0) + 1
    base = tempfile.mktemp(prefix="io-%d-" % counter, dir=cwd)
    out_path = base + ".out"
    err_path = base + ".err"
    sys.stdout.flush()
    sys.stderr.flush()
    started = time.monotonic()
    pid = os.fork()
    if pid == 0:
        try:
            os.setpgrp()
            os.chdir(cwd)
            fo = os.open(out_path, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
            fe = os.open(err_path, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
            os.dup2(fo, 1)
            os.dup2(fe, 2)
            if fo > 2:
                os.close(fo)
            if fe > 2:
                os.close(fe)
            os.execvpe(argv[0], list(argv), env)
        except Exception as exc:  # pragma: no cover - child exec failure
            try:
                os.write(2, ("exec failed: %s\n" % exc).encode("utf-8", "replace"))
            except OSError:
                pass
            os._exit(127)
    old_handler = signal.signal(signal.SIGALRM, _alarm)
    timed_out = False
    status = None
    rusage = None
    try:
        signal.setitimer(signal.ITIMER_REAL, float(timeout))
        _, status, rusage = os.wait4(pid, 0)
    except ChildTimeout:
        timed_out = True
        try:
            os.killpg(pid, signal.SIGKILL)
        except OSError:
            try:
                os.kill(pid, signal.SIGKILL)
            except OSError:
                pass
        try:
            _, status, rusage = os.wait4(pid, 0)
        except ChildProcessError:
            pass
    finally:
        signal.setitimer(signal.ITIMER_REAL, 0.0)
        signal.signal(signal.SIGALRM, old_handler)
    elapsed_ms = (time.monotonic() - started) * 1000.0
    if timed_out:
        rc = 124
    elif status is not None and os.WIFEXITED(status):
        rc = os.WEXITSTATUS(status)
    elif status is not None and os.WIFSIGNALED(status):
        rc = -os.WTERMSIG(status)
    else:
        rc = 127
    try:
        out = open(out_path, "r", encoding="utf-8", errors="replace").read()
    except OSError:
        out = ""
    try:
        err = open(err_path, "r", encoding="utf-8", errors="replace").read()
    except OSError:
        err = ""
    for p in (out_path, err_path):
        try:
            os.unlink(p)
        except OSError:
            pass
    peak_kb = 0.0
    if rusage is not None:
        peak_kb = _child_maxrss_kb(rusage.ru_maxrss)
    return {
        "rc": rc, "stdout": out, "stderr": err,
        "wall_ms": elapsed_ms, "peak_rss_kb": peak_kb,
    }


def base_env():
    env = {
        k: v for k, v in os.environ.items()
        if not k.startswith("KAZE_") and not k.startswith("AGENT_")
    }
    env["LC_ALL"] = "C"
    env["LANG"] = "C"
    env["TZ"] = "UTC"
    return env


def sha256_text(text):
    return hashlib.sha256(text.encode("utf-8", "replace")).hexdigest()


def first_line(text):
    for line in (text or "").splitlines():
        if line.strip():
            return line.strip()
    return ""


def gcc_is_clang(path):
    try:
        p = subprocess.run([path, "--version"], capture_output=True, text=True, timeout=10)
    except Exception:
        return True
    text = (p.stdout or "") + (p.stderr or "")
    return "clang" in text.lower() and "free software foundation" not in text.lower()


def find_full_gguf():
    if os.environ.get("KAZE_GGUF") and os.path.isfile(os.environ["KAZE_GGUF"]):
        return os.environ["KAZE_GGUF"]
    for name in (
        "SmolLM2-360M-Instruct-Q8_0.gguf",
        "Qwen-3-0.6B-Claude-4.7-Opus-Distilled.i1-Q4_K_M.gguf",
        "Llama-3.2-1B-Instruct-Q8_0.gguf",
    ):
        cand = os.path.join(os.path.expanduser("~"), "Downloads", name)
        if os.path.isfile(cand):
            return cand
    return None


def cell_definitions():
    emcc = shutil.which("emcc")
    if not emcc:
        cand = os.path.join(os.path.expanduser("~"), "emsdk", "upstream", "emscripten", "emcc")
        if os.path.isfile(cand) and os.access(cand, os.X_OK):
            emcc = cand
    node = shutil.which("node")
    gcc = shutil.which("gcc")
    zig = shutil.which("zig")
    full_gguf = find_full_gguf()
    gpu_skip = None
    if not full_gguf:
        gpu_skip = (
            "no full local GGUF model on this host (only vocab-only GGUFs); "
            "GPU forward-parity corpus needs model weights and downloads are forbidden"
        )
    cells = [
        {"name": "clang-O2", "compiler": ["cc"], "flags": ["-O2"], "baseline": True},
        {"name": "clang-O0", "compiler": ["cc"], "flags": ["-O0"]},
        {"name": "clang-O3", "compiler": ["cc"], "flags": ["-O3"]},
        {"name": "clang-Os", "compiler": ["cc"], "flags": ["-Os"]},
        {
            "name": "clang-c99-pedantic",
            "compiler": ["cc"], "flags": ["-O2"], "strict_runtime": True,
            "notes": "runtime units built -std=c99 -pedantic -Werror without -w",
        },
    ]
    if gcc is None:
        cells.append({"name": "gcc-O2", "compiler": ["gcc"], "flags": ["-O2"],
                      "skip_reason": "gcc not installed"})
    elif gcc_is_clang(gcc):
        cells.append({"name": "gcc-O2", "compiler": ["gcc"], "flags": ["-O2"],
                      "skip_reason": "gcc on this host is an Apple clang alias, not GNU gcc"})
    else:
        cells.append({"name": "gcc-O2", "compiler": ["gcc"], "flags": ["-O2"]})
    if zig is None:
        cells.append({"name": "zig-cc-O2", "compiler": ["zig", "cc"], "flags": ["-O2"],
                      "skip_reason": "zig not installed"})
    else:
        cells.append({"name": "zig-cc-O2", "compiler": ["zig", "cc"], "flags": ["-O2"]})
    cells += [
        {
            "name": "asan-ubsan",
            "compiler": ["cc"],
            "flags": ["-O1", "-g", "-fsanitize=address,undefined", "-fno-omit-frame-pointer"],
            "env": {
                "ASAN_OPTIONS": "detect_leaks=0:abort_on_error=1",
                "UBSAN_OPTIONS": "halt_on_error=1:print_stacktrace=1",
            },
        },
        {
            "name": "tsan",
            "compiler": ["cc"],
            "flags": ["-O1", "-g", "-fsanitize=thread", "-fno-omit-frame-pointer"],
            "env": {"TSAN_OPTIONS": "halt_on_error=1"},
        },
    ]
    if not emcc or not node:
        cells.append({
            "name": "wasm32-emcc", "mode": "emcc", "compiler": ["emcc"],
            "flags": ["-Oz", "-DKAZE_USE_DOUBLE", "-DKAZE_NO_SIGNALS"],
            "skip_reason": "emcc or node not installed (wasm32 target unavailable)",
        })
    else:
        cells.append({
            "name": "wasm32-emcc", "mode": "emcc", "compiler": [emcc],
            "flags": ["-Oz", "-DKAZE_USE_DOUBLE", "-DKAZE_NO_SIGNALS"],
            "notes": "emcc 32-bit wasm32 with KAZE_USE_DOUBLE, executed under node",
        })
    arm_cc = shutil.which("arm-none-eabi-gcc")
    if not arm_cc:
        cells.append({
            "name": "thumb-freestanding-eabi", "compiler": ["arm-none-eabi-gcc"],
            "flags": ["-O2", "-mthumb", "-mcpu=cortex-m0plus", "-DKAZE_NO_HEAP"],
            "skip_reason": "arm-none-eabi-gcc / Cortex-M toolchain not installed",
        })
    else:
        cells.append({
            "name": "thumb-freestanding-eabi", "compiler": ["arm-none-eabi-gcc"],
            "flags": ["-O2", "-mthumb", "-mcpu=cortex-m0plus", "-DKAZE_NO_HEAP"],
            "skip_reason": "Cortex-M target cell has no board runner in this host matrix",
        })
    cells += [
        {
            "name": "no-heap-static-pool",
            "compiler": ["cc"],
            "flags": ["-O2", "-DKAZE_NO_HEAP", "-DKAZE_STATIC_POOL_BYTES=33554432",
                      "-DKAZE_NO_SIGNALS"],
            "link_extra": ["dist/kaze_wasm.c"],
            "notes": "static pool from dist/kaze_wasm.c, no malloc in kaze_rt.c",
        },
        {
            "name": "fallback-swar",
            "compiler": ["cc"],
            "flags": ["-O2", "-DKAZE_BP_FORCE_SWAR=1"],
            "notes": "portable SWAR bitplane kernel",
        },
        {
            "name": "fallback-soft-crc32c",
            "compiler": ["cc"],
            "flags": ["-O2", "-DKAZE_CRC32C_FORCE_SOFT=1"],
            "notes": "portable C99 CRC32C table",
        },
        {
            "name": "gpu-cpu-strict",
            "compiler": ["cc"],
            "flags": ["-O2"],
            "env": {"KAZE_GPU": "cpu", "KAZE_GPU_CPU_FALLBACKS": "0"},
            "notes": "KAZE_GPU=cpu with strict fallback mode",
        },
    ]
    for backend in ("metal", "wgpu", "vulkan"):
        reason = gpu_skip or "GPU backend model corpus driver not available"
        cells.append({
            "name": "gpu-" + backend,
            "compiler": ["cc"],
            "flags": ["-O2"],
            "env": {"KAZE_GPU": backend, "KAZE_GPU_CPU_FALLBACKS": "0"},
            "skip_reason": reason,
        })
    return cells


CORPUS = [
    ("arith", "tests/native/cases/arith.kaze", 0, None),
    ("control", "tests/native/cases/control.kaze", 0, None),
    ("bits", "tests/native/cases/bits.kaze", 0, None),
    ("floats", "tests/native/cases/floats.kaze", 0, None),
    ("matrix", "tests/stdlib/matrix_test.kaze", 0, None),
    ("crc", "tests/stdlib/crc_test.kaze", 0, None),
    ("base64", "tests/stdlib/base64_test.kaze", 0, None),
    ("hex", "tests/stdlib/hex_test.kaze", 0, None),
    ("div0", "tests/neg/cases/div0.kaze", 70, "E_KAZE_DIV0"),
]

RTPROBE_C = r'''
#include "kaze_rt.h"
#include "kaze_fs.h"
#include <stdio.h>
#include <stdint.h>
#include <string.h>
int main(void) {
    unsigned char buf[1024];
    kaze_arena_t a;
    kaze_arena_init(&a, buf, sizeof buf);
    void *p = kmalloc(&a, 64);
    void *q = kmalloc(&a, 128);
    size_t used = kaze_arena_used(&a);
    size_t peak = kaze_arena_peak(&a);
    kaze_arena_reset(&a);
    unsigned long long h = 1469598103934665603ULL;
    static const char *vecs[] = {"", "123456789", "kaze-bitplane-crc"};
    for (int i = 0; i < 3; i++) {
        uint32_t c = kaze_crc32c((const uint8_t *)vecs[i], strlen(vecs[i]));
        h ^= c;
        h *= 1099511628211ULL;
    }
    printf("rtprobe used=%zu peak=%zu reset=%zu crc=%016llx\n",
           used, peak, kaze_arena_used(&a), h);
    return (p != NULL && q != NULL && used >= 192 &&
            kaze_arena_used(&a) == 0 && h == 0x86417aa4c8621678ULL) ? 0 : 1;
}
'''


def compile_native_obj(cell, argv_prefix_extra, src, obj, *, runtime_unit):
    flags = list(cell.get("flags", []))
    compiler = list(cell["compiler"])
    argv = compiler + flags + list(argv_prefix_extra)
    if runtime_unit and cell.get("strict_runtime"):
        argv += ["-std=c99", "-pedantic", "-Werror", "-I", "dist"]
    else:
        argv += ["-std=c99", "-w", "-I", "dist"]
    argv += ["-c", src, "-o", obj]
    return argv


def compile_native_program(cell, csrc, obj, bin_path, runtime_objs):
    argv = list(cell["compiler"]) + list(cell.get("flags", [])) + [
        "-std=c99", "-w", "-I", "dist", "-c", csrc, "-o", obj,
    ]
    link = list(cell["compiler"]) + list(cell.get("flags", [])) + [
        obj,
    ] + list(runtime_objs) + ["-lm", "-o", bin_path]
    return argv, link


def compile_emcc_runtime(cell, src, obj):
    return list(cell["compiler"]) + list(cell["flags"]) + [
        "-w", "-I", "dist", "-c", src, "-o", obj,
    ]


def emcc_link_argv(cell, srcs, out):
    return list(cell["compiler"]) + list(cell["flags"]) + [
        "-w", "-I", "dist",
    ] + list(srcs) + [
        "-lm", "-sALLOW_MEMORY_GROWTH=1", "-sINITIAL_MEMORY=67108864",
        "-sSTACK_SIZE=1048576", "-sASSERTIONS=0", "-sENVIRONMENT=node",
        "-o", out,
    ]


def strip_sources(ref):
    return bool(ref)


def main(argv=None):
    parser = argparse.ArgumentParser(description="Plan 28 multi-config matrix")
    parser.add_argument("--out", default=os.environ.get(
        "KAZE_MATRIX_OUT", os.path.join(ROOT, "bin", "config-matrix")))
    parser.add_argument("--list", action="store_true")
    args = parser.parse_args(argv)

    cells = cell_definitions()
    if args.list:
        for c in cells:
            print("%s\t%s" % (c["name"], c.get("skip_reason", "RUN")))
        return 0

    kaze = os.path.join(ROOT, "bin", "kaze")
    if not os.path.isfile(kaze) or not os.access(kaze, os.X_OK):
        print("config-matrix: no compiler at %s (run scripts/build-cli.sh)" % kaze,
              file=sys.stderr)
        return 2

    outdir = os.path.abspath(args.out)
    work = os.path.join(outdir, "work")
    emitted_dir = os.path.join(outdir, "emitted")
    os.makedirs(outdir, exist_ok=True)
    if os.path.isdir(work):
        shutil.rmtree(work, ignore_errors=True)
    if os.path.isdir(emitted_dir):
        shutil.rmtree(emitted_dir, ignore_errors=True)
    os.makedirs(work, exist_ok=True)
    os.makedirs(emitted_dir, exist_ok=True)

    results_path = os.path.join(outdir, "matrix-results.jsonl")
    if os.path.exists(results_path):
        os.unlink(results_path)

    # Emit the corpus C once: the front-end is the same Python-free compiler
    # process for every C-compiler cell; the matrix axis is the C build/run.
    emit_env = base_env()
    emitted = {}
    for name, relpath, expect_rc, expect_code in CORPUS:
        src = os.path.join(ROOT, relpath)
        p = subprocess.run(
            [kaze, "emit-c", relpath], cwd=ROOT, env=emit_env,
            capture_output=True, text=True, timeout=120, check=False,
        )
        if p.returncode != 0 or not p.stdout:
            bundle = None
            if repro is not None:
                bundle = repro.failure_bundle(
                    tmp=outdir, config=repro.build_config_vector(root=ROOT),
                    metrics={"corpus": name, "exit_code": p.returncode},
                    stderr_text=p.stderr + p.stdout,
                    repro="cd %s && %s emit-c %s" % (ROOT, kaze, relpath),
                    reason="emit-c failed for corpus %s" % name,
                )
            print("config-matrix: FAIL corpus emit %s rc=%d" % (name, p.returncode),
                  file=sys.stderr)
            return 1
        cpath = os.path.join(emitted_dir, name + ".c")
        with open(cpath, "w", encoding="utf-8") as fh:
            fh.write(p.stdout)
        emitted[name] = cpath

    baseline_status = None
    baseline_record = None
    baseline_transcript = None
    baseline_config = None
    baseline_error = None
    any_fail = False
    failed_cell = None
    failed_bundle = None

    records = []
    for cell in cells:
        name = cell["name"]
        config = _config_vector(cell)
        if cell.get("skip_reason"):
            rec = {
                "cell": name, "status": "SKIP", "reason": cell["skip_reason"],
                "exit_code": None, "stdout_sha256": None,
                "compile_ms": None, "binary_bytes": None,
                "run_ms": None, "peak_rss_kb": None,
                "config": config,
            }
            with open(results_path, "a", encoding="utf-8") as fh:
                fh.write(json.dumps(rec, separators=(",", ":")) + "\n")
            print("%-26s SKIP  %s" % (name, cell["skip_reason"]))
            continue

        cell_dir = os.path.join(work, name)
        os.makedirs(cell_dir, exist_ok=True)
        try:
            rec, transcript = run_cell(cell, cell_dir, emitted, kaze)
        except CellFail as exc:
            any_fail = True
            failed_cell = name
            failed_bundle = exc
            rec = {
                "cell": name, "status": "FAIL", "reason": str(exc),
                "exit_code": exc.metrics.get("exit_code"),
                "stdout_sha256": None,
                "compile_ms": exc.metrics.get("compile_ms"),
                "binary_bytes": exc.metrics.get("binary_bytes"),
                "run_ms": exc.metrics.get("run_ms"),
                "peak_rss_kb": exc.metrics.get("peak_rss_kb"),
                "config": config,
            }
            with open(results_path, "a", encoding="utf-8") as fh:
                fh.write(json.dumps(rec, separators=(",", ":")) + "\n")
            print("%-26s FAIL  %s" % (name, str(exc)))
            break

        if cell.get("baseline") and baseline_transcript is None:
            baseline_transcript = transcript
            baseline_status = "PASS"
            baseline_config = config
            baseline_record = rec
        elif baseline_transcript is None:
            # Baseline cell precedes all others in CELLS; a skip/missing
            # baseline is a harness problem and fails closed.
            any_fail = True
            failed_cell = name
            failed_bundle = CellFail("baseline cell clang-O2 did not run before %s" % name)
            print("config-matrix: FAIL no baseline transcript for %s" % name,
                  file=sys.stderr)
            break

        if transcript != baseline_transcript:
            any_fail = True
            failed_cell = name
            contract_fail = ContractMismatch(
                "observable transcript differs from baseline clang-O2",
                transcript, baseline_transcript, config, baseline_config,
                rec.get("metrics", {}),
            )
            failed_bundle = contract_fail
            rec["status"] = "FAIL"
            with open(results_path, "a", encoding="utf-8") as fh:
                fh.write(json.dumps(rec, separators=(",", ":")) + "\n")
            print("%-26s FAIL  transcript mismatch vs clang-O2" % name)
            break

        rec["status"] = "PASS"
        rec["stdout_sha256"] = sha256_text(transcript)
        rec["exit_code"] = 0
        with open(results_path, "a", encoding="utf-8") as fh:
            fh.write(json.dumps(rec, separators=(",", ":")) + "\n")
        print("%-26s PASS  compile_ms=%.0f run_ms=%.0f bin=%s rss=%.0fKB" % (
            name, rec["compile_ms"], rec["run_ms"],
            rec["binary_bytes"], rec["peak_rss_kb"]))
        # Successful cells do not need their temp artifacts kept.
        shutil.rmtree(cell_dir, ignore_errors=True)

    if any_fail:
        print()
        print("config-matrix: FAIL at cell %s" % failed_cell)
        if isinstance(failed_bundle, ContractMismatch):
            print("--- minimal config vector diff (baseline vs failing cell) ---")
            for line in failed_bundle.diff_config_lines():
                print(line)
            print("--- observable transcript diff ---")
            for line in list(difflib.unified_diff(
                failed_bundle.baseline_transcript.splitlines(),
                failed_bundle.transcript.splitlines(),
                fromfile="baseline/clang-O2", tofile=failed_cell, lineterm="",
            ))[:60]:
                print(line)
            print("--- end diff ---")
        tmp_path = os.path.join(work, failed_cell)
        metrics = {}
        if isinstance(failed_bundle, CellFail):
            metrics = failed_bundle.metrics
        elif isinstance(failed_bundle, ContractMismatch):
            metrics = failed_bundle.metrics
        config = _config_vector(next(c for c in cells if c["name"] == failed_cell))
        stderr_tail = ""
        if isinstance(failed_bundle, CellFail):
            stderr_tail = failed_bundle.stderr_text
        elif isinstance(failed_bundle, ContractMismatch):
            stderr_tail = failed_bundle.stderr_text
        if repro is not None:
            repro.failure_bundle(
                tmp=tmp_path, config=config, metrics=metrics,
                stderr_text=stderr_tail,
                repro="bash scripts/config-matrix.sh --out %s" % outdir,
                reason="%s: %s" % (failed_cell, str(failed_bundle)),
            )
            if not repro.keep_tmp_on_fail():
                shutil.rmtree(tmp_path, ignore_errors=True)
        else:
            print("tmp: %s" % tmp_path)
        print("config-matrix: FAIL (matrix-results: %s)" % results_path)
        return 1

    if repro is not None:
        repro.cleanup_workdir(work, failed=False)
        repro.cleanup_workdir(emitted_dir, failed=False)
    else:
        shutil.rmtree(work, ignore_errors=True)
        shutil.rmtree(emitted_dir, ignore_errors=True)
    ran = sum(1 for r in _read_jsonl(results_path) if r.get("status") == "PASS")
    skipped = sum(1 for r in _read_jsonl(results_path) if r.get("status") == "SKIP")
    print("config-matrix: PASS %d cells identical, %d skipped (results: %s)" % (
        ran, skipped, results_path))
    return 0


class CellFail(Exception):
    def __init__(self, reason, *, metrics=None, stderr_text="", exit_code=None):
        super().__init__(reason)
        self.metrics = metrics or {}
        if exit_code is not None:
            self.metrics["exit_code"] = exit_code
        self.stderr_text = stderr_text


class ContractMismatch(Exception):
    def __init__(self, reason, transcript, baseline_transcript, config, baseline_config,
                 metrics):
        super().__init__(reason)
        self.transcript = transcript
        self.baseline_transcript = baseline_transcript
        self.config = config
        self.baseline_config = baseline_config
        self.metrics = metrics
        self.stderr_text = ""

    def diff_config_lines(self):
        return _flatten_diff(self.baseline_config, self.config)


def _flatten(obj, prefix=""):
    out = {}
    if isinstance(obj, dict):
        for k in sorted(obj):
            key = ("%s.%s" % (prefix, k)) if prefix else str(k)
            out.update(_flatten(obj[k], key))
    elif isinstance(obj, list):
        out[prefix] = json.dumps(obj, sort_keys=True)
    else:
        out[prefix] = obj
    return out


def _flatten_diff(a, b):
    fa, fb = _flatten(a), _flatten(b)
    lines = []
    for key in sorted(set(fa) | set(fb)):
        if fa.get(key) != fb.get(key):
            lines.append("- %s: %s" % (key, json.dumps(fa.get(key), sort_keys=True)))
            lines.append("+ %s: %s" % (key, json.dumps(fb.get(key), sort_keys=True)))
    if not lines:
        lines.append("(config vectors are identical; a nondeterministic cell output differed)")
    return lines


def _read_jsonl(path):
    out = []
    try:
        with open(path, "r", encoding="utf-8") as fh:
            for line in fh:
                line = line.strip()
                if line:
                    out.append(json.loads(line))
    except OSError:
        pass
    return out


def _config_vector(cell):
    flags = list(cell.get("flags", []))
    effective_env = base_env()
    if cell.get("env"):
        effective_env.update({str(k): str(v) for k, v in cell["env"].items()})
    if repro is not None:
        # Keep only the environment that can affect a cell, never the host's
        # complete environment (which can contain unrelated credentials).
        keep_env = {
            k: v for k, v in effective_env.items()
            if k.startswith("KAZE_") or k in ("CC", "CFLAGS", "LC_ALL", "LANG", "TZ")
        }
        vec = repro.build_config_vector(
            root=ROOT,
            cc=" ".join(cell.get("compiler", ["?"])),
            flags=flags,
            target=cell.get("mode", "native"),
            env=keep_env,
            extra={
                "cell": cell["name"],
                "compiler": list(cell.get("compiler", [])),
                "mode": cell.get("mode", "native"),
                "strict_runtime": bool(cell.get("strict_runtime")),
                "link_extra": list(cell.get("link_extra", [])),
                "skip_reason": cell.get("skip_reason"),
            },
        )
        return vec
    return {
        "cell": cell["name"], "compiler": cell.get("compiler", []),
        "flags": flags, "target": cell.get("mode", "native"),
        "env": {k: v for k, v in effective_env.items()
                if k in ("KAZE_GPU", "KAZE_GPU_CPU_FALLBACKS", "LC_ALL", "LANG", "TZ")},
        "os": platform.system().lower(),
        "arch": platform.machine(),
    }


def _expect_fail(name, reason, metrics, stderr_text, exit_code=None):
    raise CellFail(reason, metrics=metrics, stderr_text=stderr_text, exit_code=exit_code)


def run_cell(cell, cell_dir, emitted, kaze):
    name = cell["name"]
    mode = cell.get("mode", "native")
    env = base_env()
    if cell.get("env"):
        env.update({str(k): str(v) for k, v in cell["env"].items()})
    compile_ms = 0.0
    run_ms = 0.0
    peak_rss = 0.0
    binary_bytes = 0
    exit_codes = {}
    transcript_parts = []
    stderr_buffer = []
    metrics = {"cell": name, "compile_ms": 0.0, "run_ms": 0.0,
               "binary_bytes": 0, "peak_rss_kb": 0.0}

    def record_proc(proc, role, *, compile_time=False):
        nonlocal compile_ms, run_ms, peak_rss
        if compile_time:
            compile_ms += proc["wall_ms"]
        else:
            run_ms += proc["wall_ms"]
        if proc["peak_rss_kb"] > peak_rss:
            peak_rss = proc["peak_rss_kb"]
        if proc["stderr"]:
            stderr_buffer.append("[%s]\n%s" % (role, proc["stderr"]))

    def fail(reason, proc=None, extra_metrics=None, exit_code=None):
        if proc is not None:
            stderr_buffer.append(proc.get("stderr", ""))
        m = dict(metrics)
        m.update({
            "compile_ms": compile_ms, "run_ms": run_ms,
            "binary_bytes": binary_bytes, "peak_rss_kb": peak_rss,
        })
        if extra_metrics:
            m.update(extra_metrics)
        _expect_fail(name, reason, m, "\n".join(stderr_buffer), exit_code)

    # ---- static diagnostic parity: E_KAZE_CASING via check --json ----------
    check_proc = run_measured(
        [kaze, "check", "--json", "tests/neg/cases/casing.kaze"],
        cwd=ROOT, env=env, timeout=60,
    )
    record_proc(check_proc, "check casing")
    exit_codes["check_casing"] = check_proc["rc"]
    if check_proc["rc"] != 1:
        fail("check casing exit %d, expected 1" % check_proc["rc"], check_proc)
    if "E_KAZE_CASING" not in check_proc["stdout"] + check_proc["stderr"]:
        fail("check casing output lacks E_KAZE_CASING", check_proc)
    transcript_parts.append("=== check_casing rc=%d ===\n%s\n%s\n" % (
        check_proc["rc"], check_proc["stdout"], check_proc["stderr"]))

    # ---- Build runtime library objects for this cell -----------------------
    runtime_objs = []
    runtime_srcs = ["dist/kaze_rt.c", "dist/kaze_fs.c"]
    if "-DKAZE_NO_HEAP" in cell.get("flags", []):
        runtime_srcs.append("dist/kaze_wasm.c")
    if mode == "native":
        strict_srcs = list(runtime_srcs)
        if cell.get("strict_runtime"):
            for extra_src in ("dist/kaze_ioq.c", "dist/kaze_wasm.c"):
                if extra_src not in strict_srcs:
                    strict_srcs.append(extra_src)
        for src in runtime_srcs:
            obj = os.path.join(cell_dir, os.path.basename(src) + ".o")
            argv = compile_native_obj(cell, [], src, obj, runtime_unit=True)
            proc = run_measured(argv, cwd=ROOT, env=env, timeout=180)
            record_proc(proc, "runtime " + src, compile_time=True)
            if proc["rc"] != 0:
                fail("runtime compile failed for %s (rc=%d): %s" % (
                    src, proc["rc"], first_line(proc["stderr"])), proc)
            runtime_objs.append(obj)
        if cell.get("strict_runtime"):
            # Every C99 runtime unit must compile with -std=c99 -pedantic
            # -Werror and zero -w, even the units this cell does not link.
            for src in strict_srcs:
                if src in runtime_srcs:
                    continue
                obj = os.path.join(cell_dir, os.path.basename(src) + ".strict.o")
                argv = compile_native_obj(cell, [], src, obj, runtime_unit=True)
                proc = run_measured(argv, cwd=ROOT, env=env, timeout=180)
                record_proc(proc, "strict runtime " + src, compile_time=True)
                if proc["rc"] != 0:
                    fail("strict runtime compile failed for %s (rc=%d): %s" % (
                        src, proc["rc"], first_line(proc["stderr"])), proc)
    else:
        for src in runtime_srcs:
            obj = os.path.join(cell_dir, os.path.basename(src) + ".o")
            argv = compile_emcc_runtime(cell, src, obj)
            proc = run_measured(argv, cwd=ROOT, env=env, timeout=300)
            record_proc(proc, "runtime " + src, compile_time=True)
            if proc["rc"] != 0:
                fail("emcc runtime compile failed for %s (rc=%d): %s" % (
                    src, proc["rc"], first_line(proc["stderr"])), proc)
            runtime_objs.append(obj)

    # ---- Kaze core + stdlib corpus -----------------------------------------
    for cname, relpath, expect_rc, expect_code in CORPUS:
        csrc = emitted[cname]
        if mode == "native":
            obj = os.path.join(cell_dir, cname + ".o")
            binp = os.path.join(cell_dir, cname + ".bin")
            cargv, largv = compile_native_program(
                cell, csrc, obj, binp, runtime_objs)
            cproc = run_measured(cargv, cwd=ROOT, env=env, timeout=180)
            record_proc(cproc, "compile " + cname, compile_time=True)
            if cproc["rc"] != 0:
                fail("compile %s failed (rc=%d): %s" % (
                    cname, cproc["rc"], first_line(cproc["stderr"])), cproc)
            lproc = run_measured(largv, cwd=ROOT, env=env, timeout=180)
            record_proc(lproc, "link " + cname, compile_time=True)
            if lproc["rc"] != 0:
                fail("link %s failed (rc=%d): %s" % (
                    cname, lproc["rc"], first_line(lproc["stderr"])), lproc)
            if os.path.isfile(binp):
                binary_bytes += os.path.getsize(binp)
            rproc = run_measured([binp], cwd=cell_dir, env=env, timeout=120)
        else:
            js = os.path.join(cell_dir, cname + ".js")
            largv = emcc_link_argv(cell, [csrc] + runtime_objs, js)
            cproc = run_measured(largv, cwd=ROOT, env=env, timeout=300)
            record_proc(cproc, "emcc " + cname, compile_time=True)
            if cproc["rc"] != 0:
                fail("emcc build %s failed (rc=%d): %s" % (
                    cname, cproc["rc"], first_line(cproc["stderr"])), cproc)
            for suffix in (".js", ".wasm", ".data"):
                fp = js[:-3] + suffix
                if suffix == ".js":
                    fp = js
                if os.path.isfile(fp):
                    binary_bytes += os.path.getsize(fp)
            rproc = run_measured(["node", js], cwd=cell_dir, env=env, timeout=120)
        record_proc(rproc, "run " + cname)
        exit_codes[cname] = rproc["rc"]
        if rproc["rc"] != expect_rc:
            fail("corpus %s exit %d, expected %d (stdout=%r stderr=%r)" % (
                cname, rproc["rc"], expect_rc,
                rproc["stdout"][:120], rproc["stderr"][:200]), rproc)
        if expect_code and expect_code not in (rproc["stdout"] + rproc["stderr"]):
            fail("corpus %s output lacks %s" % (cname, expect_code), rproc)
        transcript_parts.append("=== %s rc=%d ===\nSTDOUT:\n%s\nSTDERR:\n%s\n" % (
            cname, rproc["rc"], rproc["stdout"], rproc["stderr"]))

    # ---- Runtime bitplane corpus (NEON/POPCNT vs SWAR parity) --------------
    bitbin = os.path.join(cell_dir, "bitfield.bin")
    if mode == "native":
        bit_csrc = "scripts/phase24/test_bitfield.c"
        bit_rt = "dist/kaze_bitfield.c"
        if cell.get("strict_runtime"):
            bit_obj = os.path.join(cell_dir, "kaze_bitfield.o")
            argv_obj = compile_native_obj(
                cell, [], bit_rt, bit_obj, runtime_unit=True)
            p = run_measured(argv_obj, cwd=ROOT, env=env, timeout=180)
            record_proc(p, "compile kaze_bitfield (strict)", compile_time=True)
            if p["rc"] != 0:
                fail("strict runtime compile kaze_bitfield.c failed: %s" %
                     first_line(p["stderr"]), p)
            obj = os.path.join(cell_dir, "test_bitfield.o")
            argv_c = list(cell["compiler"]) + list(cell["flags"]) + [
                "-std=c99", "-pedantic", "-w", "-I", "dist", "-c",
                bit_csrc, "-o", obj]
            p = run_measured(argv_c, cwd=ROOT, env=env, timeout=180)
            record_proc(p, "compile test_bitfield", compile_time=True)
            if p["rc"] != 0:
                fail("compile test_bitfield.c failed: %s" % first_line(p["stderr"]), p)
            largv = list(cell["compiler"]) + list(cell["flags"]) + [
                obj, bit_obj, "-lm", "-o", bitbin]
        else:
            largv = list(cell["compiler"]) + list(cell["flags"]) + [
                "-std=c99", "-w", "-I", "dist", bit_csrc, bit_rt,
                "-lm", "-o", bitbin]
            obj = None
        if cell.get("strict_runtime"):
            pass
        else:
            obj = None
        if not cell.get("strict_runtime"):
            lproc = run_measured(largv, cwd=ROOT, env=env, timeout=180)
            record_proc(lproc, "compile bitfield", compile_time=True)
            if lproc["rc"] != 0:
                fail("compile bitfield failed (rc=%d): %s" % (
                    lproc["rc"], first_line(lproc["stderr"])), lproc)
        else:
            lproc = run_measured(largv, cwd=ROOT, env=env, timeout=180)
            record_proc(lproc, "link bitfield", compile_time=True)
            if lproc["rc"] != 0:
                fail("link bitfield failed (rc=%d): %s" % (
                    lproc["rc"], first_line(lproc["stderr"])), lproc)
        if os.path.isfile(bitbin):
            binary_bytes += os.path.getsize(bitbin)
        bproc = run_measured([bitbin], cwd=cell_dir, env=env, timeout=120)
    else:
        bitjs = os.path.join(cell_dir, "bitfield.js")
        argv = emcc_link_argv(
            cell, ["scripts/phase24/test_bitfield.c", "dist/kaze_bitfield.c"],
            bitjs)
        p = run_measured(argv, cwd=ROOT, env=env, timeout=300)
        record_proc(p, "emcc bitfield", compile_time=True)
        if p["rc"] != 0:
            fail("emcc bitfield failed (rc=%d): %s" % (
                p["rc"], first_line(p["stderr"])), p)
        for suffix in (".js", ".wasm"):
            fp = bitjs[:-3] + suffix
            if suffix == ".js":
                fp = bitjs
            if os.path.isfile(fp):
                binary_bytes += os.path.getsize(fp)
        bproc = run_measured(["node", bitjs], cwd=cell_dir, env=env, timeout=120)
    record_proc(bproc, "run bitfield")
    exit_codes["runtime_bitfield"] = bproc["rc"]
    if bproc["rc"] != 0:
        fail("bitfield corpus exit %d" % bproc["rc"], bproc)
    if "failures=0" not in bproc["stdout"]:
        fail("bitfield corpus did not report failures=0", bproc)
    transcript_parts.append("=== runtime_bitfield rc=%d ===\nSTDOUT:\n%s\nSTDERR:\n%s\n" % (
        bproc["rc"], bproc["stdout"], bproc["stderr"]))

    # ---- Runtime probe (arena peak + CRC hardware/soft parity) ------------
    probe_c = os.path.join(cell_dir, "rtprobe.c")
    with open(probe_c, "w", encoding="utf-8") as fh:
        fh.write(RTPROBE_C)
    probebin = os.path.join(cell_dir, "rtprobe.bin")
    if mode == "native":
        probe_obj = os.path.join(cell_dir, "rtprobe.o")
        cargv = list(cell["compiler"]) + list(cell["flags"]) + [
            "-std=c99", "-w", "-I", "dist", "-c", probe_c, "-o", probe_obj]
        p = run_measured(cargv, cwd=ROOT, env=env, timeout=180)
        record_proc(p, "compile rtprobe", compile_time=True)
        if p["rc"] != 0:
            fail("compile rtprobe failed: %s" % first_line(p["stderr"]), p)
        largv = list(cell["compiler"]) + list(cell["flags"]) + [
            probe_obj] + list(runtime_objs) + ["-lm", "-o", probebin]
        p = run_measured(largv, cwd=ROOT, env=env, timeout=180)
        record_proc(p, "link rtprobe", compile_time=True)
        if p["rc"] != 0:
            fail("link rtprobe failed: %s" % first_line(p["stderr"]), p)
        if os.path.isfile(probebin):
            binary_bytes += os.path.getsize(probebin)
        pproc = run_measured([probebin], cwd=cell_dir, env=env, timeout=120)
    else:
        probejs = os.path.join(cell_dir, "rtprobe.js")
        largv = emcc_link_argv(cell, [probe_c] + runtime_objs, probejs)
        p = run_measured(largv, cwd=ROOT, env=env, timeout=300)
        record_proc(p, "emcc rtprobe", compile_time=True)
        if p["rc"] != 0:
            fail("emcc rtprobe failed: %s" % first_line(p["stderr"]), p)
        for suffix in (".js", ".wasm"):
            fp = probejs[:-3] + suffix
            if suffix == ".js":
                fp = probejs
            if os.path.isfile(fp):
                binary_bytes += os.path.getsize(fp)
        pproc = run_measured(["node", probejs], cwd=cell_dir, env=env, timeout=120)
    record_proc(pproc, "run rtprobe")
    exit_codes["runtime_probe"] = pproc["rc"]
    if pproc["rc"] != 0 or "rtprobe used=192 peak=192 reset=0 crc=" not in pproc["stdout"]:
        fail("rtprobe failed rc=%d stdout=%r" % (
            pproc["rc"], pproc["stdout"][:160]), pproc)
    transcript_parts.append("=== runtime_probe rc=%d ===\nSTDOUT:\n%s\nSTDERR:\n%s\n" % (
        pproc["rc"], pproc["stdout"], pproc["stderr"]))

    transcript = "".join(transcript_parts)
    metrics.update({
        "compile_ms": round(compile_ms, 3),
        "run_ms": round(run_ms, 3),
        "binary_bytes": int(binary_bytes),
        "peak_rss_kb": round(peak_rss, 1),
    })
    rec = {
        "cell": name,
        "status": "PASS",
        "exit_code": 0,
        "stdout_sha256": None,
        "compile_ms": metrics["compile_ms"],
        "binary_bytes": metrics["binary_bytes"],
        "run_ms": metrics["run_ms"],
        "peak_rss_kb": metrics["peak_rss_kb"],
        "exit_codes": exit_codes,
        "config": _config_vector(cell),
        "metrics": metrics,
    }
    return rec, transcript


if __name__ == "__main__":
    sys.exit(main())
PY
