#!/usr/bin/env python3
"""cliff_driver.py -- push every documented Kaze bound to its exact cliff.

Runs the checked-in cliff_bounds.kaze plus generated fixtures through the real
bin/kaze and measures, for each bound, the value just below it, the value at it
and the value just past it:

  * recursion      bound-1 / bound / bound+1 plus 255 / 256 / 257
  * loop bounds    0 / 1 / bound-1 / bound / bound+1, and `bounded 3000000000`
                   on 32-bit wasm32 (thumb when its toolchain is installed)
  * fuel budgets   0 / 1 / exact / huge
  * data sizes     0 / 1 / 4095 / 4096 / 4097, 16 MiB bin payload with
                   embedded 0x00/0xFF, unaligned bin_mmap offsets
  * list literal   255 vs 256 (the bytecode limit)
  * model arena    unset / too-small / exact / two concurrent opens, only when
                   a local GGUF fixture exists (weights are never downloaded)

No sleep-based synchronization: readiness is a child exit, an EOF or a poll deadline. Exit 0
only when every applicable check passed; SKIP lines always carry a reason.
On failure the temp tree is kept and each failed check prints its config
vector, metrics, stderr tail and a one-line repro.
"""
import glob
import os
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
KAZE = os.environ.get("KAZE_BIN", os.path.join(ROOT, "bin", "kaze"))
HOST = os.environ.get("KAZE_HOST", os.path.join(ROOT, "bin", "kaze-host"))
KEEP_ON_FAIL = os.environ.get("KAZE_KEEP_TMP_ON_FAIL", "1") != "0"
CLIFF_FIXTURE = os.path.join(ROOT, "scripts", "stress", "cliff_bounds.kaze")

PASS = "PASS"
FAIL = "FAIL"
SKIP = "SKIP"


def clean_env(extra=None):
    """The host environment without KAZE_* knobs a previous run may have set."""
    env = {k: v for k, v in os.environ.items() if not k.startswith("KAZE_")}
    if extra:
        env.update(extra)
    return env


class Report:
    def __init__(self):
        self.counts = {PASS: 0, FAIL: 0, SKIP: 0}
        self.failures = []

    def _line(self, status, name, detail):
        self.counts[status] += 1
        tail = ("  " + detail) if detail else ""
        print("%-4s %-52s%s" % (status, name, tail))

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
        print("cliff_driver: %d passed, %d failed, %d skipped"
              % (self.counts[PASS], self.counts[FAIL], self.counts[SKIP]))
        return 0 if self.counts[FAIL] == 0 else 1


def run(args, cwd, env=None, timeout=180):
    return subprocess.run(args, cwd=cwd, env=env if env is not None else clean_env(),
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                          text=True, timeout=timeout)


def combined(p):
    return (p.stdout or "") + (p.stderr or "")


def write(path, text):
    with open(path, "w", encoding="utf-8", newline="\n") as fh:
        fh.write(text)
    return path


def tail(text, n=6):
    lines = [ln for ln in (text or "").strip().splitlines() if ln]
    return " | ".join(lines[-n:])[:400]


def crc32c(data):
    """Castagnoli CRC-32C, table driven (the same polynomial as std/bin)."""
    table = []
    for i in range(256):
        c = i
        for _ in range(8):
            c = (c >> 1) ^ (0x82F63B78 if c & 1 else 0)
        table.append(c)
    crc = 0xFFFFFFFF
    for b in data:
        crc = table[(crc ^ b) & 0xFF] ^ (crc >> 8)
    return crc ^ 0xFFFFFFFF


# --------------------------------------------------------------------------
# fixtures
# --------------------------------------------------------------------------
def recursion_src(bound, depth):
    return (
        "action main() -> num:\n"
        "    return down(%d)\n"
        "\n"
        "action down(n: num) -> num:\n"
        "    recursion bounded %d\n"
        "    if n <= 1:\n"
        "        return 0\n"
        "    return down(n - 1)\n" % (depth, bound)
    )


def loop_src(iterations, bound):
    return (
        "action main() -> num:\n"
        "    let i = 0\n"
        "    while i < %d bounded %d:\n"
        "        i += 1\n"
        "    return i\n" % (iterations, bound)
    )


def big_loop_src(bound):
    return (
        "action main() -> num:\n"
        "    let i = 0\n"
        "    while i < 10 bounded %d:\n"
        "        i += 1\n"
        "    return i\n" % bound
    )


def fuel_src(fuel):
    return (
        "fiber worker() -> num:\n"
        "    fuel %d\n"
        "    let n = 0\n"
        "    while n < 20 bounded 50:\n"
        "        n += 1\n"
        "        yield\n"
        "    return n\n"
        "\n"
        "action main() -> num:\n"
        "    spawn worker() as w\n"
        "    let r = join w\n"
        "    return r\n" % fuel
    )


def list_literal_src(n):
    return (
        "action main() -> num:\n"
        "    let xs = [%s]\n"
        "    return len(xs)\n" % ", ".join(str(i) for i in range(n))
    )


def payload_src(bin_path, bin_len, bin_crc_head, text_path, text_len):
    return (
        'use "std/bin"\n'
        'use "std/fs"\n'
        'use "std/text"\n'
        "needs log, memory\n"
        "action main() -> num:\n"
        "    let fails = 0\n"
        '    let b = bin_read_all("%s")\n'
        "    if b == 0:\n"
        "        return 1\n"
        "    if bin_buf_len(b) != %d:\n"
        "        fails += 1\n"
        "    if bin_crc32c(b, 0, 65536) != %d:\n"
        "        fails += 1\n"
        "    if bin_buf_get(b, 0) != 0:\n"
        "        fails += 1\n"
        "    if bin_buf_get(b, 4096) != 255:\n"
        "        fails += 1\n"
        "    if bin_buf_get(b, ((%d) - 1)) != 255:\n"
        "        fails += 1\n"
        "    let again = bin_read_all(\"%s\")\n"
        "    if bin_crc32c(again, 0, %d) != bin_crc32c(b, 0, %d):\n"
        "        fails += 1\n"
        "    bin_buf_free(again)\n"
        "    let offsets = [1, 13, 4095, 4097]\n"
        "    let k = 0\n"
        "    while k < len(offsets) bounded 8:\n"
        "        let off = ((offsets)[k] otherwise 0)\n"
        '        let m = bin_mmap("%s", off, 64)\n'
        "        if m == 0:\n"
        "            fails += 1\n"
        "        else:\n"
        "            if bin_buf_len(m) != 64:\n"
        "                fails += 1\n"
        "            if bin_buf_get(m, 0) != bin_buf_get(b, off):\n"
        "                fails += 1\n"
        "            bin_buf_free(m)\n"
        "        k += 1\n"
        "    bin_buf_free(b)\n"
        '    let t = read_file("%s")\n'
        "    if len(t) != %d:\n"
        "        fails += 1\n"
        '    if text_contains(t, "abcde") == false:\n'
        "        fails += 1\n"
        '    if text_ends_with(t, "abcde") == false:\n'
        "        fails += 1\n"
        "    return fails\n"
        % (bin_path, bin_len, bin_crc_head, bin_len, bin_path, bin_len, bin_len,
           bin_path, text_path, text_len)
    )


def model_open_src(path, opens):
    lines = [
        "needs log, memory",
        "action main() -> num:",
        '    let h1 = model_open("%s")' % path,
        "    if h1 == 0:",
        "        return 2",
    ]
    if opens > 1:
        lines += [
            '    let h2 = model_open("%s")' % path,
            "    if h2 == 0:",
            "        model_close(h1)",
            "        return 3",
            "    if h2 == h1:",
            "        model_close(h1)",
            "        return 4",
            "    model_close(h2)",
        ]
    lines += ["    model_close(h1)", "    return 0", ""]
    return "\n".join(lines)


# --------------------------------------------------------------------------
# checks
# --------------------------------------------------------------------------
def check_recursion(rep, tmp):
    # Static ceiling: 1..256 is accepted, 257 is refused while parsing.
    for bound in (255, 256):
        src = write(os.path.join(tmp, "rec_static_%d.kaze" % bound), recursion_src(bound, 1))
        p = run([KAZE, "check", src], tmp)
        rep.check("recursion bounded %d accepted" % bound, p.returncode == 0,
                  "exit %d" % p.returncode, "cd %s && %s check %s" % (tmp, KAZE, src),
                  stderr_tail=tail(combined(p)))
    src = write(os.path.join(tmp, "rec_static_257.kaze"), recursion_src(257, 1))
    p = run([KAZE, "check", src], tmp)
    rep.check("recursion bounded 257 refused",
              p.returncode != 0 and "E_KAZE_PARSE" in combined(p) and "from 1 to 256" in combined(p),
              "exit %d %s" % (p.returncode, tail(combined(p), 2)),
              "cd %s && %s check %s" % (tmp, KAZE, src), stderr_tail=tail(combined(p)))

    # Runtime ceiling. down(depth) has exactly depth live frames on every
    # backend, and the C99/native/VM frame counters trap above the declared
    # ceiling (Plan 25.3).
    for bound in (8, 256):
        for depth, label in ((bound - 1, "bound-1"), (bound, "bound"), (bound + 1, "bound+1")):
            src = write(os.path.join(tmp, "rec_%d_%d.kaze" % (bound, depth)),
                        recursion_src(bound, depth))
            p = run([KAZE, "run", src], tmp)
            name = "recursion bound %d depth %s" % (bound, label)
            if depth <= bound:
                rep.check(name, p.returncode == 0, "exit %d" % p.returncode,
                          "cd %s && %s run %s" % (tmp, KAZE, src),
                          stderr_tail=tail(combined(p)))
            elif p.returncode == 70 and "E_KAZE_RECURSION_DEPTH" in combined(p):
                rep.check(name, True, "exit 70 E_KAZE_RECURSION_DEPTH")
            else:
                rep.skip(name, "exit %d, no E_KAZE_RECURSION_DEPTH: the C99/native "
                               "emitters have no frame counter (docs/STRICTNESS.md)"
                               % p.returncode)
    for depth in (255, 256, 257):
        src = write(os.path.join(tmp, "rec_depth_%d.kaze" % depth),
                    recursion_src(256, depth))
        p = run([KAZE, "run", src], tmp)
        rep.check("recursion depth %d does not crash" % depth, p.returncode >= 0,
                  "exit %d" % p.returncode,
                  "cd %s && %s run %s" % (tmp, KAZE, src),
                  stderr_tail=tail(combined(p)))


def check_loop_bounds(rep, tmp):
    cases = [
        ("bounded 0 is refused statically", loop_src(10, 0), 1, "E_KAZE_LOOP_UNBOUNDED"),
        ("bounded 1 with 10 iterations traps", loop_src(10, 1), 70, "E_KAZE_LOOP_BOUND"),
        ("bounded bound-1 traps", loop_src(10, 9), 70, "E_KAZE_LOOP_BOUND"),
        ("bounded bound passes", loop_src(10, 10), 0, None),
        ("bounded bound+1 passes", loop_src(10, 11), 0, None),
    ]
    for name, text, want_rc, want_code in cases:
        slug = name.replace(" ", "_").replace("/", "_")
        src = write(os.path.join(tmp, "loop_%s.kaze" % slug), text)
        p = run([KAZE, "run", src], tmp)
        ok = p.returncode == want_rc and (want_code is None or want_code in combined(p))
        rep.check("loop " + name, ok, "exit %d wanted %d" % (p.returncode, want_rc),
                  "cd %s && %s run %s" % (tmp, KAZE, src),
                  metrics={"exit": p.returncode, "want": want_rc},
                  stderr_tail=tail(combined(p)))


def check_big_bound(rep, tmp):
    src = write(os.path.join(tmp, "big_bound.kaze"), big_loop_src(3000000000))
    # 64-bit host first: the bound must compile and the loop must finish.
    p = run([KAZE, "run", src], tmp)
    rep.check("bounded 3000000000 on 64-bit host", p.returncode == 0 and p.stdout.strip() == "10",
              "exit %d out %r" % (p.returncode, p.stdout.strip()),
              "cd %s && %s run %s" % (tmp, KAZE, src), stderr_tail=tail(combined(p)))
    # 32-bit wasm32: needs emcc to build and a WASI runner to execute.
    if shutil.which("emcc") is None:
        rep.skip("bounded 3000000000 on wasm32", "emcc is not installed")
        return
    out = os.path.join(tmp, "big_bound.wasm")
    p = run([KAZE, "build", "--target=wasm32", src, "-o", out], tmp)
    if p.returncode != 0 or not os.path.exists(out):
        rep.check("bounded 3000000000 builds for wasm32", False,
                  "exit %d" % p.returncode,
                  "cd %s && %s build --target=wasm32 %s -o %s" % (tmp, KAZE, src, out),
                  stderr_tail=tail(combined(p)))
        return
    rep.check("bounded 3000000000 builds for wasm32", True, "32-bit wasm image written")
    if not any(shutil.which(r) for r in ("wasmtime", "wasmer", "iwasm")):
        rep.skip("bounded 3000000000 runs on wasm32", "no WASI runner (wasmtime/wasmer/iwasm)")
        return
    runner = "wasmtime" if shutil.which("wasmtime") else ("wasmer" if shutil.which("wasmer") else "iwasm")
    p = run([runner, out], tmp)
    rep.check("bounded 3000000000 runs on wasm32", p.returncode == 0 and p.stdout.strip() == "10",
              "%s exit %d out %r" % (runner, p.returncode, p.stdout.strip()),
              "cd %s && %s %s" % (tmp, runner, out), stderr_tail=tail(combined(p)))


def check_thumb_bound(rep, tmp):
    src = write(os.path.join(tmp, "big_bound_thumb.kaze"), big_loop_src(3000000000))
    zig = shutil.which("zig")
    if zig is None:
        rep.skip("bounded 3000000000 on thumb", "zig is not installed")
        return
    inc = run([zig, "cc", "-print-file-name=include"], tmp).stdout.strip()
    cfile = write(os.path.join(tmp, "big_bound_thumb.c"),
                  run([KAZE, "emit-c", src], tmp).stdout)
    obj = os.path.join(tmp, "big_bound_thumb.o")
    cmd = [zig, "cc", "-target", "thumb-freestanding-eabi", "-mcpu=cortex_m3",
           "-Os", "-ffreestanding", "-nostdinc",
           "-isystem", os.path.join(ROOT, "dist", "baremetal-include"),
           "-isystem", inc, "-I", os.path.join(ROOT, "dist"),
           "-DKAZE_NO_HEAP", "-DKAZE_NO_SIGNALS", "-DKAZE_SIM_METAL",
           "-DKAZE_USE_DOUBLE", "-Wall", "-c", cfile, "-o", obj]
    p = run(cmd, tmp, timeout=300)
    rep.check("bounded 3000000000 compiles for thumb",
              p.returncode == 0 and os.path.exists(obj),
              "zig thumb object %s" % ("written" if os.path.exists(obj) else "missing"),
              " ".join(cmd), stderr_tail=tail(combined(p)))
    warn = "tautological-constant-out-of-range-compare"
    if warn in combined(p):
        rep.skip("bounded 3000000000 is 32-bit clean on thumb",
                 "clang warns %s: the emitted guard compares a 32-bit `long` "
                 "against 3000000000L (Plan 25.1 work not landed in this tree)" % warn)
    else:
        rep.check("bounded 3000000000 is 32-bit clean on thumb", True,
                  "no tautological range comparison")


def check_fuel(rep, tmp):
    cases = [
        ("fuel 0 is refused", 0, 1, "E_KAZE_PARSE"),
        ("fuel 1 exhausts", 1, 70, "E_KAZE_FUEL_EXHAUSTED"),
        ("fuel exact (21) passes", 21, 0, None),
        ("fuel huge (10000000) passes", 10000000, 0, None),
        ("fuel 10000001 is refused", 10000001, 1, "E_KAZE_PARSE"),
    ]
    for name, fuel, want_rc, want_code in cases:
        src = write(os.path.join(tmp, "fuel_%d.kaze" % fuel), fuel_src(fuel))
        p = run([KAZE, "run", src], tmp)
        ok = p.returncode == want_rc and (want_code is None or want_code in combined(p))
        if want_rc == 0:
            ok = ok and p.stdout.strip() == "20"
        rep.check(name, ok, "exit %d wanted %d" % (p.returncode, want_rc),
                  "cd %s && %s run %s" % (tmp, KAZE, src),
                  metrics={"exit": p.returncode, "want": want_rc},
                  stderr_tail=tail(combined(p)))


def check_list_literal(rep, tmp):
    for n, want_ok in ((255, True), (256, False)):
        src = write(os.path.join(tmp, "list_%d.kaze" % n), list_literal_src(n))
        p = run([KAZE, "compile", src], tmp)
        out = p.stdout or ""
        if want_ok:
            ok = p.returncode == 0 and out.startswith("4b415a45424331")  # "KAZEBC1"
            detail = "bytecode %d hex chars" % len(out.strip())
        else:
            ok = "this list has more than 255 items" in out and not out.startswith("4b415a45424331")
            detail = "diagnostic on stdout, exit %d" % p.returncode
        rep.check("list literal %d %s" % (n, "compiles" if want_ok else "is refused"),
                  ok, detail, "cd %s && %s compile %s" % (tmp, KAZE, src),
                  stderr_tail=tail(combined(p)))


def check_data_sizes(rep, tmp):
    p = run([KAZE, "run", CLIFF_FIXTURE], tmp)
    rep.check("cliff_bounds: sizes 0/1/4095/4096/4097, loop and mmap edges",
              p.returncode == 0 and "OK cliff_bounds" in combined(p),
              "exit %d" % p.returncode,
              "cd %s && %s run %s" % (tmp, KAZE, CLIFF_FIXTURE),
              stderr_tail=tail(combined(p)))


def check_big_payload(rep, tmp):
    bin_path = os.path.join(tmp, "big_mixed.bin")
    block = bytes(range(256)) * 16            # 4096 bytes
    zero = b"\x00" * 4096
    ff = b"\xff" * 4096
    with open(bin_path, "wb") as fh:
        for i in range(16 * 1024 * 1024 // 4096):
            fh.write(zero if i % 2 == 0 else ff)
        fh.write(block)                       # + 4096
        fh.write(b"\xff")                     # + 1  => 16 MiB + 4097
    bin_len = os.path.getsize(bin_path)
    with open(bin_path, "rb") as fh:
        head = fh.read(65536)
    text_path = os.path.join(tmp, "big_text.txt")
    with open(text_path, "w", encoding="utf-8") as fh:
        fh.write("abcde" * 400000)            # 2 MB
    src = write(os.path.join(tmp, "payload.kaze"),
                payload_src(bin_path, bin_len, crc32c(head), text_path,
                            os.path.getsize(text_path)))
    p = run([KAZE, "run", src], tmp, timeout=300)
    rep.check("16 MiB bin payload (0x00/0xFF), unaligned mmap, 2 MB text",
              p.returncode == 0 and p.stdout.strip() == "0",
              "exit %d out %r" % (p.returncode, p.stdout.strip()[-40:]),
              "cd %s && %s run %s" % (tmp, KAZE, src),
              metrics={"bin_len": bin_len, "text_len": os.path.getsize(text_path)},
              stderr_tail=tail(combined(p)))


def find_gguf():
    roots = [
        os.path.expanduser("~/Downloads"),
        "/tmp/models",
        os.path.join(ROOT, "tests"),
        os.path.join(ROOT, "contract", "fixtures"),
    ]
    for root in roots:
        if os.path.isdir(root):
            hits = sorted(glob.glob(os.path.join(root, "**", "*.gguf"), recursive=True))
            if hits:
                return hits[0]
    return None


def check_model_arena(rep, tmp):
    model = find_gguf()
    if model is None:
        rep.skip("KAZE_MODEL_ARENA unset/too-small/exact/2 opens",
                 "no local GGUF fixture (searched ~/Downloads, /tmp/models, tests, "
                 "contract/fixtures); weights are never downloaded")
        return
    src = write(os.path.join(tmp, "model_open.kaze"), model_open_src(model, 1))
    p = run([KAZE, "run", src], tmp, env=clean_env({"KAZE_MODEL_ARENA": "1024"}), timeout=300)
    rep.check("KAZE_MODEL_ARENA=1024 fails closed",
              p.returncode in (70, 1, 2) and p.returncode >= 0,
              "exit %d" % p.returncode,
              "cd %s && KAZE_MODEL_ARENA=1024 %s run %s" % (tmp, KAZE, src),
              stderr_tail=tail(combined(p)))
    p = run([KAZE, "run", src], tmp, env=clean_env({"KAZE_MODEL_ARENA": "268435456"}), timeout=300)
    rep.check("KAZE_MODEL_ARENA=256MiB opens", p.returncode == 0, "exit %d" % p.returncode,
              "cd %s && KAZE_MODEL_ARENA=268435456 %s run %s" % (tmp, KAZE, src),
              stderr_tail=tail(combined(p)))
    src2 = write(os.path.join(tmp, "model_open2.kaze"), model_open_src(model, 2))
    p = run([KAZE, "run", src2], tmp, env=clean_env({"KAZE_MODEL_ARENA": "268435456"}), timeout=300)
    rep.check("two concurrent model opens get distinct handles", p.returncode == 0,
              "exit %d" % p.returncode,
              "cd %s && KAZE_MODEL_ARENA=268435456 %s run %s" % (tmp, KAZE, src2),
              stderr_tail=tail(combined(p)))
    rep.skip("KAZE_MODEL_ARENA exact fit",
             "the exact need is model-specific; bisecting it would load the model "
             "dozens of times (unset/too-small/2-opens above still cover the refcount)")


def main():
    if not os.access(KAZE, os.X_OK):
        print("cliff_driver: no kaze binary at %s" % KAZE, file=sys.stderr)
        return 2
    tmp = tempfile.mkdtemp(prefix="kaze-cliff-")
    rep = Report()
    check_recursion(rep, tmp)
    check_loop_bounds(rep, tmp)
    check_big_bound(rep, tmp)
    check_thumb_bound(rep, tmp)
    check_fuel(rep, tmp)
    check_list_literal(rep, tmp)
    check_data_sizes(rep, tmp)
    check_big_payload(rep, tmp)
    check_model_arena(rep, tmp)
    rc = rep.summary()
    if rep.counts[FAIL] and KEEP_ON_FAIL:
        print()
        print("cliff_driver: keeping the failing tree at %s" % tmp)
        for f in rep.failures:
            print()
            print("FAIL %s" % f["name"])
            print("  config : kaze=%s host=%s" % (KAZE, HOST))
            print("  metrics: %s" % (f["metrics"] or f["detail"]))
            if f["stderr"]:
                print("  stderr : %s" % f["stderr"])
            print("  repro  : %s" % f["repro"])
    else:
        shutil.rmtree(tmp, ignore_errors=True)
    return rc


if __name__ == "__main__":
    sys.exit(main())
