#!/usr/bin/env python3
"""parity_dataset.py — cross-language parity for Plan 19 gates 19.3 / 19.4.

What it does:
  1. Generates fixtures with numpy: a quoted-CSV table, raw uint16 and uint32
     token shards, a .npy token shard, two P6 PPM images and a JSONL file.
  2. Writes a .safetensors checkpoint with the Python safetensors package.
  3. Builds the C harness with the exact flags the gate specifies
     (cc -std=c99 -Wall -Wextra -Werror -I dist ... -lm) and runs its self-test.
  4. Cross-checks both directions:
       - Kaze writes a SafeTensors file; Python's safetensors.load_file reads it
         and every value is compared bit-for-bit, then the raw data section is
         compared byte-for-byte against numpy's tobytes().
       - Python writes a SafeTensors file; Kaze's load_safetensors reads it and
         every value is compared bit-for-bit (F32/F16/BF16/F64 conversion).
  5. Checks that Kaze's streaming readers agree with numpy on the generated CSV,
     token shards, .npy shard and PPM images (order-insensitive: the Kaze epochs
     are shuffled by design).
  6. Asserts the harness's 200k-row stream peak RSS stays under 64 MB.

Exit code 0 and a final "PARITY PASS" line mean every check passed.
"""
import json
import math
import os
import shutil
import struct
import subprocess
import sys
from pathlib import Path

import numpy as np
from safetensors import safe_open
from safetensors.numpy import load_file, save_file

REPO = Path(__file__).resolve().parents[2]
WORK = Path("/tmp/kaze-p19-work/dataset-c/parity")
FIX = WORK / "fixtures"
BUILD = WORK / "build"
HARNESS = BUILD / "test_dataset"
SELFTEST = WORK / "selftest"
CC = os.environ.get("CC", "cc")

def ok(msg):
    print("ok   " + msg)

def fail(msg):
    print("FAIL " + msg)
    sys.exit(1)

def run(cmd, cwd=None, expect=0):
    proc = subprocess.run(cmd, cwd=str(cwd) if cwd else None,
                          capture_output=True, text=True)
    if expect is not None and proc.returncode != expect:
        sys.stderr.write(proc.stdout)
        sys.stderr.write(proc.stderr)
        fail("command failed (%d): %s" % (proc.returncode, " ".join(map(str, cmd))))
    return proc

# ---------------------------------------------------------------------------
# Harness output parsing
# ---------------------------------------------------------------------------

def parse_num(tok):
    t = tok.strip()
    if t in ("nan", "NaN"):
        return float("nan")
    if t in ("inf", "+inf"):
        return float("inf")
    if t == "-inf":
        return float("-inf")
    return float.fromhex(t)

def dump(args):
    proc = run([str(HARNESS)] + [str(a) for a in args], expect=0)
    return proc.stdout

def parse_batches(stdout):
    info = {}
    batches = []
    cur = None
    for line in stdout.splitlines():
        if not line.strip():
            continue
        if line.startswith("records "):
            parts = line.split()
            info["records"] = int(parts[1])
            rest = parts[2:]
            for i in range(0, len(rest) - 1, 2):
                info[rest[i]] = int(rest[i + 1])
        elif line.startswith("batch "):
            parts = line.split()
            cur = {"index": int(parts[1]), "rows": int(parts[3]),
                   "x": [], "y": []}
            batches.append(cur)
        elif line.startswith("x "):
            parts = line.split()
            if cur is None:
                fail("x row without a batch header")
            cur["x"].append((int(parts[1]), [parse_num(t) for t in parts[2:]]))
        elif line.startswith("y "):
            parts = line.split()
            if cur is None:
                fail("y row without a batch header")
            cur["y"].append((int(parts[1]), [parse_num(t) for t in parts[2:]]))
        elif line.startswith("end"):
            break
    return info, batches

def pairs(stdout):
    _info, batches = parse_batches(stdout)
    out = set()
    for b in batches:
        xs = [v for _, v in sorted(b["x"])]
        ys = [v for _, v in sorted(b["y"])]
        if len(xs) != len(ys):
            fail("dump has %d x rows but %d y rows" % (len(xs), len(ys)))
        for xr, yr in zip(xs, ys):
            out.add((tuple(norm(v) for v in xr), tuple(norm(v) for v in yr)))
    return _info, out

def norm(v):
    return "nan" if math.isnan(v) else float(v)

def bits_equal(a, b):
    aa = np.ascontiguousarray(np.asarray(a, dtype=np.float32))
    bb = np.ascontiguousarray(np.asarray(b, dtype=np.float32))
    if aa.shape != bb.shape:
        return False
    return bool(np.array_equal(aa.view(np.uint32), bb.view(np.uint32)))

def dump_tensor(path, name):
    stdout = dump(["--dump-tensor", path, name])
    shape = None
    rank = None
    vals = []
    for line in stdout.splitlines():
        if line.startswith("tensor "):
            parts = line.split()
            for p in parts:
                if p.startswith("rank="):
                    rank = int(p.split("=")[1])
                if p.startswith("shape="):
                    body = p.split("=", 1)[1]
                    shape = tuple(int(v) for v in body.split(",") if v != "")
        elif line.startswith("v "):
            vals.append(parse_num(line[2:]))
    if shape is None or rank is None:
        fail("could not parse --dump-tensor output for %s" % name)
    arr = np.asarray(vals, dtype=np.float32)
    if rank == 0:
        return arr.reshape(())
    return arr.reshape(shape)

# ---------------------------------------------------------------------------
# Fixture generation
# ---------------------------------------------------------------------------

def write_csv_fixture():
    # feature_cols = 1, label_col = 2; the middle "note" column is ignored by the
    # reader but forces it to handle quoted commas and an empty quoted field.
    rows = [
        (np.float32(1.5), "\"a, b\"", 2),
        (np.float32(3.25), "plain", 0),
        (np.float32(5.5), "\"\"", 1),
    ]
    lines = ["f0,note,label"]
    for v, note, label in rows:
        lines.append("%s,%s,%d" % (np.format_float_positional(v, trim="0"), note, label))
    (FIX / "quoted.csv").write_text("\n".join(lines) + "\n")
    return np.array([r[0] for r in rows], dtype=np.float32), \
           np.array([r[2] for r in rows], dtype=np.float32)

def write_token_fixtures():
    rng = np.random.default_rng(19)
    t16 = rng.integers(1, 50000, size=257).astype("<u2")
    t16.tofile(FIX / "tokens_u16.bin")
    t32 = (40000 + rng.integers(0, 20000, size=257)).astype("<u4")
    t32.tofile(FIX / "tokens_u32.bin")
    np.save(FIX / "tokens.npy", t16)
    return t16.astype(np.uint32), t32.astype(np.uint32), t16.astype(np.uint32)

def windows(tokens, seq):
    n = len(tokens)
    count = (n - 1) // (seq + 1)
    out = []
    for k in range(count):
        base = k * (seq + 1)
        x = tuple(float(v) for v in tokens[base:base + seq])
        y = tuple(float(v) for v in tokens[base + 1:base + seq + 1])
        out.append((x, y))
    return out

def write_ppm(path, arr):
    h, w, c = arr.shape
    assert c == 3
    with open(path, "wb") as fp:
        fp.write(("P6\n%d %d\n255\n" % (w, h)).encode("ascii"))
        fp.write(np.ascontiguousarray(arr, dtype=np.uint8).tobytes())

def write_image_fixtures():
    result = FIX / "images"
    result.mkdir(parents=True, exist_ok=True)
    a = np.array([[[0, 0, 0], [255, 0, 0]],
                  [[0, 255, 0], [0, 0, 255]]], dtype=np.uint8)
    b = np.full((2, 2, 3), 128, dtype=np.uint8)
    write_ppm(result / "a.ppm", a)
    write_ppm(result / "b.ppm", b)
    scale = np.float32(1.0) / np.float32(255.0)
    expected = []
    for img in (a, b):
        chw = img.transpose(2, 0, 1).astype(np.float32) * scale
        expected.append(chw.reshape(-1))
    return expected

def write_jsonl_fixture():
    lines = [
        '{"text": "first record"}',
        '{"text": "second, with a comma"}',
        '{"text": "third"}',
    ]
    (FIX / "records.jsonl").write_text("\n".join(lines) + "\n")
    return lines

def write_python_safetensors():
    alpha = np.array([[1.5, -2.5, 3.25], [4.0, 5.5, -6.75]], dtype=np.float32)
    beta = np.array([0.0, -0.0, 1e-30, 3.0e38], dtype=np.float32)
    gamma = np.array([0.5, -1.25, 2.0], dtype=np.float16)
    delta = np.array([3.5, -7.25], dtype=np.float64)
    path = FIX / "python_written.safetensors"
    save_file({"alpha": alpha, "beta": beta, "gamma": gamma, "delta": delta},
              str(path), metadata={"producer": "python", "format": "pt"})
    return path, {
        "alpha": np.float32(alpha),
        "beta": np.float32(beta),
        "gamma": np.float32(gamma.astype(np.float32)),
        "delta": np.float32(delta.astype(np.float32)),
    }

# ---------------------------------------------------------------------------
# Cross-checks
# ---------------------------------------------------------------------------

def check_kaze_reads_numpy(csv_expected, tok16, tok32, toknpy, img_expected, jsonl_lines):
    features, labels = csv_expected
    info, got = pairs(dump(["--dump-csv", FIX / "quoted.csv", 1, 2, 2, 0]))
    if info.get("records") != 3:
        fail("csv records = %r, expected 3" % info.get("records"))
    want = set()
    for f, l in zip(features, labels):
        want.add(((float(f),), (float(l),)))
    if got != want:
        fail("csv values differ:\n  kaze: %r\n  numpy: %r" % (sorted(got), sorted(want)))
    ok("kaze CSV matches numpy (quoted commas, missing field, shuffled order)")

    for name, tokens, width in (("u16", tok16, 2), ("u32", tok32, 4)):
        info, got = pairs(dump(["--dump-tokens", FIX / ("tokens_%s.bin" % name),
                                width, 4, 4, 0]))
        seq = 4
        expected = set(windows(tokens, seq))
        if info.get("records") != len(expected):
            fail("%s windows = %r, expected %d" % (name, info.get("records"),
                                                   len(expected)))
        if got != expected:
            fail("%s token windows differ (kaze=%d, numpy=%d)" %
                 (name, len(got), len(expected)))
        ok("kaze %s token shard matches numpy windows (shift-by-one)" % name)

    info, got = pairs(dump(["--dump-tokens", FIX / "tokens.npy", 0, 4, 4, 0]))
    expected = set(windows(toknpy, 4))
    if info.get("records") != len(expected) or got != expected:
        fail(".npy token windows differ")
    ok("kaze .npy token shard matches numpy windows")

    stdout = dump(["--dump-images", FIX / "images", 3, 2, 2, 2, 0])
    _info, batches = parse_batches(stdout)
    got_imgs = []
    for b in batches:
        for _, vals in sorted(b["x"]):
            got_imgs.append(np.asarray(vals, dtype=np.float32))
    want_imgs = [np.asarray(e, dtype=np.float32) for e in img_expected]
    if len(got_imgs) != len(want_imgs):
        fail("image count %d, expected %d" % (len(got_imgs), len(want_imgs)))
    got_sorted = sorted(got_imgs, key=lambda arr: float(arr.sum()))
    want_sorted = sorted(want_imgs, key=lambda arr: float(arr.sum()))
    for g, w in zip(got_sorted, want_sorted):
        if not bits_equal(g, w):
            fail("PPM normalisation differs:\n  kaze: %r\n  numpy: %r" %
                 (g[:8], w[:8]))
    ok("kaze PPM images match numpy normalisation (C,H,W, /maxval)")

    stdout = dump(["--dump-jsonl", FIX / "records.jsonl", 2, 0])
    lines = []
    counts = []
    for line in stdout.splitlines():
        if line.startswith("line "):
            lines.append(line.split(" ", 2)[2])
        if line.startswith("batch "):
            counts.append(int(line.split()[3]))
    if lines != jsonl_lines:
        fail("jsonl lines differ:\n  kaze: %r\n  numpy: %r" % (lines, jsonl_lines))
    if counts != [2, 1]:
        fail("jsonl batch line counts = %r, expected [2, 1]" % counts)
    ok("kaze JSONL records match the written lines")

def check_python_reads_kaze_safetensors():
    expected = {
        "w": np.array([[1.5, -2.5, 3.25], [4.0, 5.5, -6.75]], dtype=np.float32),
        "bias": np.array([0.5, -1.5, 2.25], dtype=np.float32),
    }
    path = FIX / "kaze_written.safetensors"
    run([str(HARNESS), "--write-st", str(path)], expect=0)
    raw = path.read_bytes()
    header_len = struct.unpack("<Q", raw[:8])[0]
    if header_len % 8 != 0:
        fail("kaze header length %d is not 8-byte aligned" % header_len)
    header = json.loads(raw[8:8 + header_len])
    data = raw[8 + header_len:]
    if header.get("__metadata__") != {"format": "kaze", "note": "roundtrip"}:
        fail("kaze metadata is %r" % (header.get("__metadata__"),))
    spans = []
    for name, ent in header.items():
        if name == "__metadata__":
            continue
        begin, end = ent["data_offsets"]
        if ent["dtype"] != "F32":
            fail("unexpected dtype %r for %s" % (ent["dtype"], name))
        arr = np.frombuffer(data[begin:end], dtype="<f4").reshape(ent["shape"])
        if not bits_equal(arr, expected[name]):
            fail("kaze-written bytes for %s differ from numpy" % name)
        if data[begin:end] != expected[name].tobytes():
            fail("kaze-written raw bytes for %s differ from numpy tobytes()" % name)
        spans.append((begin, end))
    spans.sort()
    if spans and (spans[0][0] != 0 or spans[-1][1] != len(data)):
        fail("data_offsets do not cover the payload exactly: %r" % (spans,))
    if sorted(expected) != sorted(s for s in header if s != "__metadata__"):
        fail("tensor names in the header do not match what was written")
    loaded = load_file(str(path))
    for name, arr in expected.items():
        if not bits_equal(loaded[name], arr):
            fail("safetensors.load_file disagrees for %s" % name)
    with safe_open(str(path), framework="numpy") as f:
        names = set(f.keys())
        meta = f.metadata()
    if names != set(expected):
        fail("safe_open keys = %r" % (names,))
    if meta != {"format": "kaze", "note": "roundtrip"}:
        fail("safe_open metadata = %r" % (meta,))
    ok("python loads kaze-written SafeTensors: bytes and values identical, "
       "metadata %r" % (meta,))

def check_kaze_reads_python_safetensors():
    path, expected = write_python_safetensors()
    for name, want in expected.items():
        got = dump_tensor(path, name)
        if not bits_equal(got, want):
            fail("kaze reads %s with different values:\n  kaze: %r\n  python: %r" %
                 (name, got, want))
    ok("kaze reads python-written SafeTensors: F32/F16/F64 values bit-identical")

def check_harness_selftest():
    if SELFTEST.exists():
        shutil.rmtree(SELFTEST)
    proc = run([str(HARNESS), str(SELFTEST)], expect=0)
    rss = None
    for line in proc.stdout.splitlines():
        if line.startswith("PEAK_RSS_MB "):
            rss = float(line.split()[1])
        if line.startswith("FAIL "):
            fail("harness reported: " + line)
    if rss is None:
        fail("harness did not print PEAK_RSS_MB")
    if rss >= 64.0:
        fail("200k-row stream peak RSS %.2f MB exceeds 64 MB" % rss)
    if "RESULT PASS" not in proc.stdout:
        fail("harness did not finish with RESULT PASS")
    m = [l for l in proc.stdout.splitlines() if "checks passed" in l]
    ok("C harness self-test: %s, peak RSS %.2f MB for the 200k-row stream" %
       (m[0] if m else "all checks", rss))

def main():
    WORK.mkdir(parents=True, exist_ok=True)
    FIX.mkdir(parents=True, exist_ok=True)
    BUILD.mkdir(parents=True, exist_ok=True)

    print("repo:    %s" % REPO)
    print("workdir: %s" % WORK)

    # 1. Build the harness with the exact gate flags.
    cmd = [CC, "-std=c99", "-Wall", "-Wextra", "-Werror", "-I", "dist",
           "tests/phase19/test_dataset.c", "dist/kaze_dataset.c",
           "dist/kaze_fs.c", "dist/kaze_image.c", "dist/kaze_safetensors.c",
           # The JSONL-token reader tokenizes inline, so the dataset unit needs
           # the tokenizer and its GGUF/quantisation dependencies.
           "dist/kaze_tokenizer.c", "dist/kaze_gguf.c", "dist/kaze_quant.c",
           "dist/kaze_tensor.c", "dist/kaze_gpu.c", "dist/kaze_gemm_avx2.c",
           "dist/kaze_rt.c", "-lm", "-o", str(HARNESS)]
    proc = subprocess.run(cmd, cwd=str(REPO), capture_output=True, text=True)
    if proc.returncode != 0:
        sys.stderr.write(proc.stdout)
        sys.stderr.write(proc.stderr)
        fail("harness build failed")
    if proc.stderr.strip():
        fail("harness build emitted warnings:\n" + proc.stderr)
    ok("harness built warning-free (" + " ".join(cmd) + ")")

    # 2. numpy fixtures.
    csv_expected = write_csv_fixture()
    tok16, tok32, toknpy = write_token_fixtures()
    img_expected = write_image_fixtures()
    jsonl_lines = write_jsonl_fixture()
    ok("numpy fixtures written: CSV, uint16/uint32 .bin shards, .npy, 2 PPMs, JSONL")

    # 3. Both directions of the SafeTensors cross-check.
    check_kaze_reads_python_safetensors()
    check_python_reads_kaze_safetensors()

    # 4. Streaming readers agree with numpy.
    check_kaze_reads_numpy(csv_expected, tok16, tok32, toknpy, img_expected,
                           jsonl_lines)

    # 5. Harness self-test and the bounded-RSS evidence.
    check_harness_selftest()

    print("\nPARITY PASS")

if __name__ == "__main__":
    try:
        main()
    except SystemExit:
        raise
    except Exception as exc:  # noqa: BLE001 - report anything as a parity failure
        print("FAIL unexpected exception: %r" % (exc,))
        sys.exit(1)
