#!/usr/bin/env python3
"""wave5-runtime-check.py -- the runtime/dist half of Plan 21 Wave 5.

Ten findings (RT-F-9..23) touch the C99 runtime and hosts, not the compiler.
Some are observable in a running probe, some only in the source shape that made
them possible: this gate runs both kinds. Each probe compiles against the tree
it is run in, so the same script is red on the pre-fix worktree.

    python3 scripts/wave5-runtime-check.py
    KAZE_BIN=/path/to/bin/kaze python3 scripts/wave5-runtime-check.py
"""
import os
import shutil
import struct
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CC = os.environ.get("CC", "cc")
TMP = tempfile.mkdtemp(prefix="kaze-wave5-runtime.")
FAILED = 0
PASSED = 0


def expect(name, ok, detail=""):
    global FAILED, PASSED
    if ok:
        PASSED += 1
        print("PASS  %-32s %s" % (name, detail[:80] if detail else "ok"))
    else:
        FAILED += 1
        print("FAIL  %-32s %s" % (name, detail[:160]))


def run(args, timeout=30):
    return subprocess.run(args, capture_output=True, text=True, timeout=timeout)


def write(name, text):
    path = os.path.join(TMP, name)
    with open(path, "w") as f:
        f.write(text)
    return path


def build_and_run(name, sources, main_probe, run_timeout=30, cflags=None):
    """Compile sources[0] plus the probe against dist, link, run the probe."""
    c = os.path.join(TMP, name + ".c")
    exe = os.path.join(TMP, name)
    src = write(name + ".c", main_probe)
    flags = list(cflags or [])
    cmd = [CC, "-std=c99", "-O1", "-w", "-I", os.path.join(ROOT, "dist")] + flags + \
          [src] + [os.path.join(ROOT, "dist", s) for s in sources] + ["-lm", "-o", exe]
    r = run(cmd, timeout=120)
    if r.returncode != 0:
        detail = (r.stderr or r.stdout).strip().splitlines()
        return None, detail[-1] if detail else "compile failed"
    try:
        x = run([exe], timeout=run_timeout)
    except subprocess.TimeoutExpired:
        return None, "probe timed out"
    return x, (x.stdout + x.stderr).strip()


def read(rel):
    with open(os.path.join(ROOT, rel), encoding="utf-8", errors="replace") as f:
        return f.read()


# ---------------------------------------------------------------- RT-F-12 ---
TENSOR_PROBE = r'''
#include "kaze_tensor.h"
#include <string.h>
#include <unistd.h>
int main(void) {
    kaze_tensor_t t;
    int64_t n = -1;
    size_t b = 123;
    int bad = 0;
    memset(&t, 0, sizeof t);
    t.dtype = KAZE_DTYPE_F32;
    t.rank = 3;
    t.shape[0] = (int64_t)1 << 40;
    t.shape[1] = (int64_t)1 << 40;
    t.shape[2] = (int64_t)1 << 40;
    if (kaze_tensor_numel_checked(&t, &n) || n != -1) bad = 1;
    if (kaze_tensor_bytes_checked(&t, &b) || b != 123) bad = 1;
    if (kaze_tensor_numel(&t) != 0) bad = 1;
    if (kaze_tensor_bytes(&t) != 0) bad = 1;
    t.shape[0] = 4; t.shape[1] = 8; t.shape[2] = 1;
    if (!kaze_tensor_numel_checked(&t, &n) || n != 32) bad = 1;
    if (!kaze_tensor_bytes_checked(&t, &b) || b != 128) bad = 1;
    _exit(bad);
}
'''
x, detail = build_and_run("tensor", ["kaze_tensor.c", "kaze_gpu.c", "kaze_quant.c", "kaze_gemm_avx2.c", "kaze_rt.c"], TENSOR_PROBE)
expect("RT-F-12 checked tensor sizes", x is not None and x.returncode == 0, detail)

# ---------------------------------------------------------------- RT-F-13 ---
def gguf(depth):
    def s(text):
        raw = text.encode()
        return struct.pack("<Q", len(raw)) + raw

    def array(d):
        # elem type, count, then either a leaf u32 or one nested array
        if d == 0:
            return struct.pack("<IQ", 4, 1) + struct.pack("<I", 7)
        return struct.pack("<IQ", 9, 1) + array(d - 1)

    body = struct.pack("<I", 9) + array(depth)
    return (b"GGUF" + struct.pack("<IQQ", 3, 0, 1) + s("x") + body)


GGUF_PROBE = r'''
#include "kaze_tensor.h"
#include <string.h>
#include <unistd.h>
static unsigned char arena_bytes[65536];
int main(int argc, char **argv) {
    kaze_arena_t arena;
    kaze_gguf_t *g;
    int bad = 0;
    if (argc != 3) _exit(2);
    kaze_arena_init(&arena, arena_bytes, sizeof arena_bytes);
    g = kaze_gguf_open(&arena, argv[1]);   /* deep: must be refused */
    if (g != NULL) { bad = 1; kaze_gguf_close(g); }
    kaze_arena_reset(&arena);
    g = kaze_gguf_open(&arena, argv[2]);   /* shallow: must load */
    if (g == NULL) bad = 1;
    else kaze_gguf_close(g);
    _exit(bad);
}
'''
deep = os.path.join(TMP, "deep.gguf")
shallow = os.path.join(TMP, "shallow.gguf")
with open(deep, "wb") as f:
    f.write(gguf(300))
with open(shallow, "wb") as f:
    f.write(gguf(4))
x, detail = build_and_run("gguf", ["kaze_gguf.c", "kaze_quant.c", "kaze_gemm_avx2.c", "kaze_tensor.c", "kaze_gpu.c", "kaze_rt.c"], GGUF_PROBE)
ok = x is not None and x.returncode == 0 and \
     run([os.path.join(TMP, "gguf"), deep, shallow], timeout=30).returncode == 0
# build_and_run runs with no argv, which exits 2 by design; run it properly.
if x is not None:
    r = run([os.path.join(TMP, "gguf"), deep, shallow], timeout=30)
    ok = r.returncode == 0
    detail = "deep refused, shallow accepted" if ok else "rc=%d" % r.returncode
expect("RT-F-13 GGUF depth ceiling", ok, detail)

# ---------------------------------------------------------------- RT-F-16 ---
BOARD_PROBE = r'''
#include "kaze_board_sim.h"
#include <unistd.h>
int main(void) {
    unsigned i;
    int bad = 0;
    /* Fill the 1024-slot register file, then force one more insertion. The
     * old probe loop had no bound and never returned from the last write. */
    for (i = 0; i < 4096; i++) {
        kaze_board_mmio(0x30000000u + i * 4u, 4, 1, i);
    }
    /* A normal RAM access still round-trips. */
    kaze_board_mmio(SIM_RAM_BASE + SIM_RAM_SIZE - 4u, 4, 1, 0x12345678u);
    if (kaze_board_mmio(SIM_RAM_BASE + SIM_RAM_SIZE - 4u, 4, 0, 0) != 0x12345678u) bad = 1;
    _exit(bad);
}
'''
x, detail = build_and_run("board", ["kaze_board_sim.c"], BOARD_PROBE, run_timeout=15)
expect("RT-F-16 bounded register probe", x is not None and x.returncode == 0, detail)

sim = read("dist/kaze_board_sim.c")
expect("RT-F-17 RAM access fits",
       "(uint64_t)(addr - SIM_RAM_BASE) + (uint64_t)width <= (uint64_t)SIM_RAM_SIZE" in sim)

# ---------------------------------------------------------- RT-F-18/20 ---
BARE_PROBE = r'''
#include <stdarg.h>
#include <stddef.h>
/* The bare-metal include set has no unistd.h, so name the libc exit here. */
extern void _exit(int);
int snprintf(char *, size_t, const char *, ...);
int main(void) {
    char b[80];
    int bad = 0;
    snprintf(b, sizeof b, "%ll", 12LL);
    if (!(b[0] == '1' && b[1] == '2' && b[2] == 0)) bad = 1;
    snprintf(b, sizeof b, "%lld", 12LL);
    if (!(b[0] == '1' && b[1] == '2' && b[2] == 0)) bad = 1;
    snprintf(b, sizeof b, "x%lldy", 12LL);
    if (!(b[0] == 'x' && b[1] == '1' && b[2] == '2' && b[3] == 'y' && b[4] == 0)) bad = 1;
    snprintf(b, sizeof b, "%.0f", 1e19);
    if (!(b[0] == 'i' && b[1] == 'n' && b[2] == 'f')) bad = 2;
    snprintf(b, sizeof b, "%.0f", 42.0);
    if (!(b[0] == '4' && b[1] == '2' && b[2] == 0)) bad = 3;
    _exit(bad);
}
'''
x, detail = build_and_run(
    "baremetal", ["kaze_baremetal.c", "kaze_rt.c"], BARE_PROBE,
    cflags=["-DKAZE_NO_HEAP", "-DKAZE_NO_SIGNALS", "-I", os.path.join(ROOT, "dist", "baremetal-include"),
            "-ffreestanding"])
expect("RT-F-18/20 bare formatter", x is not None and x.returncode == 0,
       detail if x is None else "rc=%d" % x.returncode)

# ---------------------------------------------------------------- RT-F-21 ---
ADOPT_PROBE = r'''
#include "kaze_rt.h"
#include <string.h>
#include <unistd.h>
int main(void) {
    kaze_arena_t dst, src;
    unsigned char *src_base;
    void *after;
    int bad = 0;
    memset(&dst, 0, sizeof dst);
    kaze_arena_init_heap(&dst, 4096);
    kaze_arena_init_heap(&src, 4096);
    if (kmalloc(&src, 64) == NULL) bad = 1;
    src_base = src.base;
    kaze_arena_adopt(&dst, &src);
    after = kmalloc(&dst, 64);
    /* The adopted block is now the current block: the next object lands in it,
     * not in the block dst had before the splice. */
    if (after == NULL || (unsigned char *)after < src_base ||
        (unsigned char *)after >= src_base + 4096) bad = 1;
    kaze_arena_free(&dst);
    _exit(bad);
}
'''
x, detail = build_and_run("adopt", ["kaze_rt.c"], ADOPT_PROBE)
expect("RT-F-21 arena adopt rebinds", x is not None and x.returncode == 0, detail)

# ---------------------------------------------------------------- RT-F-9 ---
SAFE_PROBE = r'''
#include "kaze_safetensors.h"
#include <string.h>
#include <unistd.h>
int main(int argc, char **argv) {
    kaze_tensor_t t;
    float data[2] = {1.0f, 2.0f};
    const char *names[1] = {"w"};
    const kaze_tensor_t *ts[1] = {&t};
    if (argc != 2) _exit(2);
    memset(&t, 0, sizeof t);
    t.dtype = KAZE_DTYPE_F32;
    t.rank = 1;
    t.shape[0] = 2;
    t.strides[0] = 1;
    t.data = data;
    t.nbytes = sizeof data;
    _exit(save_safetensors(argv[1], names, ts, 1, NULL) ? 0 : 1);
}
'''
x, detail = build_and_run("safetensors", ["kaze_safetensors.c", "kaze_rt.c"], SAFE_PROBE)
if x is None:
    expect("RT-F-9 exclusive safetensors temp", False, detail)
else:
    d = os.path.join(TMP, "st")
    os.makedirs(d, exist_ok=True)
    out = os.path.join(d, "model.safetensors")
    victim = os.path.join(d, "victim")
    with open(victim, "w") as f:
        f.write("untouched")
    os.symlink(victim, out + ".tmp")
    r = run([os.path.join(TMP, "safetensors"), out])
    victim_text = open(victim, "rb").read()
    expect("RT-F-9 exclusive safetensors temp",
           r.returncode == 0 and victim_text == b"untouched" and os.path.getsize(out) > 8,
           "victim=%r rc=%d" % (victim_text[:20], r.returncode))

# ------------------------------------------------------- source-shape half ---
cli = read("dist/kaze_cli.c")
expect("RT-F-10 patch temp is exclusive",
       'xasprintf("%s.patch.XXXXXX", target)' in cli and "mkstemp(tmp)" in cli
       and "write_fd_all(tfd" in cli and '".patch.%ld.kaze"' not in cli)

expect("RT-F-11 mkstemp stays open",
       "lsp_src_fd = mkstemp(lsp_src_path)" in cli and "ftruncate(lsp_src_fd, 0)" in cli
       and "write_file_raw(lsp_src_path" not in cli and "write_fd_all(fd, sess.data" in cli
       and "lsp_src_fd = mkstemp(lsp_src_path)" in read("dist/kaze-host.c")
       and "write_all_fd(lsp_src_fd" in read("dist/kaze-host.c"))

host = read("dist/kaze-host.c")
expect("RT-F-14 native failure is fatal",
       "reported || compiler_status == 1 || native_bad" in host)
expect("RT-F-15 temp-dir rationale true",
       "named from the pid and created with mkdir" not in host and "mkdtemp is declared above" in host)

native = read("dist/kaze-native.c")
expect("RT-F-19 runtime object installed atomically",
       "mkdtemp(dir)" in native and "rename(obj, path)" in native
       and 'snprintf(obj, sizeof obj, "%s", path)' not in native)

metal = read("dist/kaze_metal.m")
mps = metal[metal.index("bool kaze_metal_matmul"):metal.index("Hand-written Metal Shading Language GEMM")]
expect("RT-F-22 MPS sizes checked",
       "kaze_metal_bytes_for2(m, k, sizeof(float), &bytes_a)" in mps
       and "kaze_metal_bytes_for2(k, n, sizeof(float), &bytes_b)" in mps
       and "kaze_metal_bytes_for2(m, n, sizeof(float), &bytes_c)" in mps
       and "(NSUInteger)bytes_a" in mps and "(NSUInteger)bytes_b" in mps
       and "(NSUInteger)bytes_c" in mps)
expect("RT-F-23 MPS buffers released",
       mps.count("kaze_metal_release_buffers(buf_a, buf_b, buf_c") >= 3
       and "memcpy(c, buf_c.contents, bytes_c)" in mps)

print()
if FAILED:
    print("wave5-runtime-check: %d of %d probes failed" % (FAILED, FAILED + PASSED))
    shutil.rmtree(TMP, ignore_errors=True)
    sys.exit(1)
print("wave5-runtime-check: %d of %d probes passed" % (PASSED, PASSED))
shutil.rmtree(TMP, ignore_errors=True)
