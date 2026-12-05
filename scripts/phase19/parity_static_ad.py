#!/usr/bin/env python3
"""Gate 19.12 -- compile-time symbolic AD against the tape and NumPy.

The Kaze test compiles two fixed-topology programs with static_grad and also
runs the same programs through the runtime tape.  This driver:

  1. checks that `kaze check` accepts the generated backward routines,
  2. runs both paths and requires the static-vs-tape gradients to agree to
     1e-6 while the static pass leaves the tape node counter at zero,
  3. compares the static gradients with an independent NumPy reference,
  4. runs the static-only mode under KAZE_ARENA_STATS=1 and requires no tape
     allocation site in the report,
  5. reads the emitted C and requires the generated `*_grad` functions to call
     only tensor kernels, never `kaze_tape_*`, and
  6. compiles a forward pass with an op that has no VJP and requires a clear
     E_KAZE_STATIC_GRAD refusal.
"""
import os
import subprocess
import sys
from pathlib import Path

import numpy as np

ROOT = Path(__file__).resolve().parents[2]
KAZE = str(ROOT / "bin/kaze")
TEST = "tests/phase19/static_ad_199.kaze"


def fail(msg):
    print("FAIL " + msg)
    sys.exit(1)


def run(args, env=None):
    merged = dict(os.environ)
    if env:
        merged.update(env)
    return subprocess.run([KAZE] + args, cwd=str(ROOT), capture_output=True,
                          text=True, env=merged)


def clean(line):
    line = line.strip()
    if line.startswith("[info]"):
        line = line[len("[info]"):].strip()
    return line


def metrics(out, tag):
    for raw in out.splitlines():
        line = clean(raw)
        if line.startswith(tag + " "):
            found = {}
            for part in line.split():
                if "=" in part:
                    key, value = part.split("=", 1)
                    found[key] = value
            if "static_nodes" in found:
                return found
    fail("missing %s counters in %r" % (tag, out))


def array(out, label):
    for raw in out.splitlines():
        line = clean(raw)
        if line.startswith(label + " "):
            return np.array([float(v) for v in line[len(label) + 1:].split()],
                            dtype=np.float64)
    fail("missing gradient dump %r" % label)


def relu(x):
    return np.maximum(x, 0.0)


def im2col(x, kh, kw, stride, pad):
    b, c, h, w = x.shape
    oh = (h + 2 * pad - kh) // stride + 1
    ow = (w + 2 * pad - kw) // stride + 1
    out = np.zeros((b * oh * ow, c * kh * kw), dtype=np.float64)
    for bi in range(b):
        for oi in range(oh):
            for oj in range(ow):
                row = (bi * oh + oi) * ow + oj
                for ci in range(c):
                    for ki in range(kh):
                        for kj in range(kw):
                            y = oi * stride + ki - pad
                            z = oj * stride + kj - pad
                            if 0 <= y < h and 0 <= z < w:
                                out[row, (ci * kh + ki) * kw + kj] = x[bi, ci, y, z]
    return out


def col2im(cols, like, kh, kw, stride, pad):
    b, c, h, w = like.shape
    oh = (h + 2 * pad - kh) // stride + 1
    ow = (w + 2 * pad - kw) // stride + 1
    out = np.zeros(like.shape, dtype=np.float64)
    for bi in range(b):
        for oi in range(oh):
            for oj in range(ow):
                row = (bi * oh + oi) * ow + oj
                for ci in range(c):
                    for ki in range(kh):
                        for kj in range(kw):
                            y = oi * stride + ki - pad
                            z = oj * stride + kj - pad
                            if 0 <= y < h and 0 <= z < w:
                                out[bi, ci, y, z] += cols[row, (ci * kh + ki) * kw + kj]
    return out


def mlp_reference():
    x = np.array([0.5, -1.0, 1.5, 0.25, -0.75, 2.0, 0.1, 0.9]).reshape(4, 2)
    y = np.array([1.0, -1.0, 0.5, 0.0]).reshape(4, 1)
    w1 = np.array([0.2, -0.3, 0.4, 0.6, 0.1, -0.5]).reshape(2, 3)
    b1 = np.array([0.05, -0.1, 0.2])
    w2 = np.array([0.7, -0.2, 0.3]).reshape(3, 1)
    b2 = np.array([-0.05])
    z1 = x @ w1 + b1
    h = relu(z1)
    p = h @ w2 + b2
    d = p - y
    dz = 2.0 * d
    dw2 = h.T @ dz
    db2 = dz.sum(axis=0)
    dh = dz @ w2.T
    dz1 = dh * (z1 > 0.0)
    dw1 = x.T @ dz1
    db1 = dz1.sum(axis=0)
    dx = dz1 @ w1.T
    dy = -dz
    return dx.reshape(-1), dy.reshape(-1), dw1.reshape(-1), db1, dw2.reshape(-1), db2


def cnn_reference():
    x = np.array([0.1, 0.2, 0.3, 0.4, -0.1, -0.2, -0.3, -0.4,
                  0.5, 0.6, 0.7, 0.8, -0.5, -0.6, -0.7, -0.8,
                  0.9, 1.0, 1.1, 1.2, -0.9, -1.0, -1.1, -1.2,
                  1.3, 1.4, 1.5, 1.6, -1.3, -1.4, -1.5, -1.6]).reshape(2, 1, 4, 4)
    y = np.array([0.1, -0.1, 0.2, -0.2, 0.3, -0.3, 0.4, -0.4,
                  -0.5, 0.5, -0.6, 0.6, -0.7, 0.7, -0.8, 0.8]).reshape(2, 2, 2, 2)
    w = np.array([0.11, -0.12, 0.13, -0.14, 0.15, -0.16, 0.17, -0.18, 0.19,
                  -0.21, 0.22, -0.23, 0.24, -0.25, 0.26, -0.27, 0.28, -0.29]).reshape(2, 1, 3, 3)
    b = np.array([0.02, -0.03])
    cols = im2col(x, 3, 3, 1, 0)
    flat = w.reshape(9, 2)
    z = cols @ flat + b
    a = relu(z)
    out = a.reshape(2, 2, 2, 2)
    d = out - y
    dz = 2.0 * d
    dz2 = dz.reshape(-1, 2) * (z > 0.0)
    dflat = cols.T @ dz2
    db = dz2.sum(axis=0)
    dcols = dz2 @ flat.T
    dx = col2im(dcols, x, 3, 3, 1, 0)
    dw = dflat.reshape(w.shape)
    dy = -dz
    return dx.reshape(-1), dy.reshape(-1), dw.reshape(-1), db


def numpy_worst(static, reference):
    worst = 0.0
    for got, want in zip(static, reference):
        got = np.asarray(got, dtype=np.float64).reshape(-1)
        want = np.asarray(want, dtype=np.float64).reshape(-1)
        if got.shape != want.shape:
            fail("gradient length %d != reference %d" % (got.size, want.size))
        worst = max(worst, float(np.max(np.abs(got - want))))
    return worst


r = run(["check", TEST])
if r.returncode != 0:
    fail("check: " + (r.stdout + r.stderr).strip())

r = run(["run", TEST])
if r.returncode != 0:
    fail("run: " + (r.stdout + r.stderr).strip())
out = r.stdout + r.stderr
if "PASS static AD gradients match the tape within 1e-6 with zero tape nodes" not in out:
    fail("the static/tape comparison did not pass: " + out.strip())

worst = 0.0
for tag in ("mlp", "cnn"):
    m = metrics(out, tag)
    if int(m["static_nodes"]) != 0:
        fail(tag + " static pass allocated tape nodes")
    if int(m["tape_nodes"]) <= 0:
        fail(tag + " tape pass recorded no nodes; the comparison is vacuous")
    if float(m["worst"]) > 1e-6:
        fail(tag + " static and tape gradients differ")
    worst = max(worst, float(m["worst"]))

for static_label, tape_label in (("mlp static w1", "mlp tape w1"),
                                 ("cnn static w", "cnn tape w")):
    a = array(out, static_label)
    b = array(out, tape_label)
    if a.size != b.size or a.size == 0:
        fail("gradient dumps %r and %r have different lengths" % (static_label, tape_label))
    worst = max(worst, float(np.max(np.abs(a - b))))

# The full static gradient set is not printed element by element; the NumPy
# reference re-derives every one, so collect them from the arrays the test
# prints and from a second static-only run below.
r = run(["run", TEST, "--arg", "mode=static"], env={"KAZE_ARENA_STATS": "1"})
combined = r.stdout + r.stderr
if r.returncode != 0:
    fail("static-only run: " + combined.strip())
if "PASS static-only run allocated zero tape nodes" not in combined:
    fail("static-only mode did not pass: " + combined.strip())
if "mlp static_nodes=0" not in combined or "cnn static_nodes=0" not in combined:
    fail("static-only node counters are not zero")
for line in combined.splitlines():
    if line.startswith("kaze-alloc:") and "tape_" in line:
        fail("KAZE_ARENA_STATS=1 shows a tape allocation in a static-only run: " + line)

# Every static gradient, not only the printed spot checks, against NumPy.
mlp_ref = mlp_reference()
cnn_ref = cnn_reference()
np_worst = numpy_worst([array(out, label) for label in
                        ("mlp static gx", "mlp static gy", "mlp static w1",
                         "mlp static b1", "mlp static w2", "mlp static b2")],
                       mlp_ref)
np_worst = max(np_worst,
               numpy_worst([array(out, label) for label in
                            ("cnn static gx", "cnn static gy", "cnn static w",
                             "cnn static b")], cnn_ref))
if np_worst > 1e-6:
    fail("static gradients differ from the NumPy reference by %.3g" % np_worst)

r = run(["emit-c", TEST])
if r.returncode != 0:
    fail("emit-c: " + r.stderr.strip())
text = r.stdout


def function_body(name):
    pos = 0
    while True:
        at = text.find(name, pos)
        if at < 0:
            return None
        brace = text.find("{", at)
        semi = text.find(";", at)
        if brace >= 0 and (semi < 0 or brace < semi):
            depth = 0
            i = brace
            while i < len(text):
                if text[i] == "{":
                    depth += 1
                elif text[i] == "}":
                    depth -= 1
                    if depth == 0:
                        return text[brace:i + 1]
                i += 1
            return None
        pos = at + len(name)


for name in ("mlp_loss_grad", "conv_loss_grad"):
    body = function_body(name)
    if body is None:
        fail("the compiler did not emit %s" % name)
    if "kaze_tape_" in body:
        fail("%s still calls the tape" % name)
    if "kaze_tensor_" not in body:
        fail("%s is not compiled tensor code" % name)
source = (ROOT / TEST).read_text()
if "mlp_loss_grad" in source or "conv_loss_grad" in source:
    fail("the generated backward routines are written in the source file")

probe = Path(os.environ.get("TMPDIR", "/tmp")) / "kaze-static-ad-refuse.kaze"
probe.write_text(
    "needs log\n"
    "action bad_forward(x: tensor<f32,[2,2]>) -> tensor<f32,[2,2]>:\n"
    "    let s = softmax(x)\n"
    "    return tensor_mul(s, s)\n"
    "action main() -> num:\n"
    "    let x = param_tensor([1.0, 2.0, 3.0, 4.0], [2, 2])\n"
    "    let gs = static_grad(bad_forward, x)\n"
    "    log.info(\"\" + gs.d_x)\n"
    "    return 0\n")
r = run(["check", str(probe)])
probe.unlink()
if r.returncode == 0:
    fail("an op without a VJP was not refused")
if "E_KAZE_STATIC_GRAD" not in (r.stdout + r.stderr):
    fail("the refusal did not name E_KAZE_STATIC_GRAD: " + (r.stdout + r.stderr).strip())

print("PASS static AD vs tape max|diff| %.2e, vs NumPy %.2e, 0 static tape nodes"
      % (worst, np_worst))
