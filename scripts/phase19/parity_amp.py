#!/usr/bin/env python3
"""Plan 19 gate 19.9b: bf16 AMP + gradient accumulation parity with PyTorch.

Runs tests/phase19/amp_accum.kaze and reproduces its two training loops in
torch:

  * the AMP loop keeps an f32 master, computes the forward with the bf16
    parameter widened back to f32, rounds the gradient to bf16, unscales it by
    64 and applies the same AdamW update as kaze_opt_adamw_amp;
  * the reference loop is plain f32 AdamW.

Both loops start from the same explicit weights, so the comparison is a real
numerical cross-check rather than a seed-dependent coincidence.  The gradient
accumulation check compares four micro-batch gradients scaled by 1/4 with the
full-batch gradient in both implementations.
"""
import re
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
K = ROOT / "bin" / "kaze"
PROG = ROOT / "tests/phase19/amp_accum.kaze"


def kaze_run():
    r = subprocess.run([str(K), "run", str(PROG)], capture_output=True,
                       text=True, cwd=str(ROOT))
    text = r.stdout + r.stderr
    wanted = {
        "first": r"amp first=([-\d.eE+]+)",
        "last": r"amp first=[-\d.eE]+\s+last=([-\d.eE+]+)",
        "f32": r"\bf32=([-\d.eE+]+)",
        "w0": r"amp w0=([-\d.eE+]+)",
        "w1": r"\bw1=([-\d.eE+]+)",
        "acc0": r"accum grad=([-\d.eE+]+),",
        "acc1": r"accum grad=[-\d.eE+]+,([-\d.eE+]+)",
        "full0": r"accum grad=[-\d.eE]+,.*full=([-\d.eE+]+),",
        "full1": r"accum grad=[-\d.eE]+,.*full=[-\d.eE]+,([-\d.eE+]+)",
    }
    out = {}
    for key, pat in wanted.items():
        m = re.search(pat, text)
        if not m:
            print("FAIL kaze run produced no %s value" % key)
            print(text[-1200:])
            sys.exit(1)
        out[key] = float(m.group(1))
    if "accum gap=0" not in text:
        print("FAIL kaze accumulation gap is not zero")
        print(text[-800:])
        sys.exit(1)
    return out


def torch_ref():
    import torch

    x = torch.tensor([[0.0, 1.0], [1.0, 0.0], [0.5, 0.5], [1.0, 1.0]],
                     dtype=torch.float32)
    y = torch.tensor([[1.0], [3.0], [2.0], [4.0]], dtype=torch.float32)

    def adamw(p, g, m, v, lr, step, b1=0.9, b2=0.999, eps=1e-8, wd=0.0):
        b1c = 1.0 - b1 ** step
        b2c = 1.0 - b2 ** step
        m.mul_(b1).add_(g, alpha=1.0 - b1)
        v.mul_(b2).addcmul_(g, g, value=1.0 - b2)
        update = m.div(b1c) / (v.div(b2c).sqrt() + eps) + wd * p
        p.add_(update, alpha=-lr)

    def mse_grad(pred):
        return (2.0 / pred.numel()) * (pred - y)

    # AMP loop: f32 master -> bf16 parameter -> f32 compute -> bf16 gradient.
    master = torch.tensor([[0.3], [-0.2]], dtype=torch.float32)
    lowp = master.to(torch.bfloat16).to(torch.float32)
    m_amp = torch.zeros_like(master)
    v_amp = torch.zeros_like(master)
    amp_last = 0.0
    for step in range(1, 501):
        pred = x @ lowp
        amp_last = float(((pred - y) ** 2).mean())
        g = x.t().mv(mse_grad(pred).squeeze(1)).unsqueeze(1)
        gb = g.to(torch.bfloat16).to(torch.float32) * (1.0 / 64.0)
        adamw(master, gb, m_amp, v_amp, 0.02, step)
        lowp = master.to(torch.bfloat16).to(torch.float32)

    # f32 reference loop with the same optimizer settings.
    w32 = torch.tensor([[0.3], [-0.2]], dtype=torch.float32)
    m32 = torch.zeros_like(w32)
    v32 = torch.zeros_like(w32)
    f32_last = 0.0
    for step in range(1, 501):
        pred = x @ w32
        f32_last = float(((pred - y) ** 2).mean())
        g = x.t().mv(mse_grad(pred).squeeze(1)).unsqueeze(1)
        adamw(w32, g, m32, v32, 0.02, step)

    # Accumulation: full batch vs four micro-batches at w = 0.
    zero = torch.zeros(2, 1)
    pred = x @ zero
    full = x.t().mv(mse_grad(pred).squeeze(1))
    acc = torch.zeros(2)
    for i in range(4):
        xm, ym = x[i:i + 1], y[i:i + 1]
        pm = xm @ zero
        acc += xm.t().mv((2.0 / pm.numel()) * (pm - ym).squeeze(1))
    acc *= 0.25

    return {
        "first": float(((x @ lowp) - y).pow(2).mean()),  # placeholder, replaced below
        "last": amp_last,
        "f32": f32_last,
        "w0": float(lowp[0, 0]),
        "w1": float(lowp[1, 0]),
        "acc0": float(acc[0]),
        "acc1": float(acc[1]),
        "full0": float(full[0]),
        "full1": float(full[1]),
    }


def torch_first_loss():
    import torch
    x = torch.tensor([[0.0, 1.0], [1.0, 0.0], [0.5, 0.5], [1.0, 1.0]],
                     dtype=torch.float32)
    y = torch.tensor([[1.0], [3.0], [2.0], [4.0]], dtype=torch.float32)
    w = torch.tensor([[0.3], [-0.2]], dtype=torch.float32)
    lowp = w.to(torch.bfloat16).to(torch.float32)
    return float(((x @ lowp) - y).pow(2).mean())


if __name__ == "__main__":
    k = kaze_run()
    t = torch_ref()
    t["first"] = torch_first_loss()
    tol = 1e-2
    print(f"{'metric':8} {'kaze':>16} {'torch':>16} {'abs diff':>12}  verdict")
    worst = 0.0
    failed = False
    for key in ("first", "last", "f32", "w0", "w1"):
        d = abs(k[key] - t[key])
        worst = max(worst, d)
        ok = d <= tol
        failed = failed or not ok
        print(f"{key:8} {k[key]:16.10f} {t[key]:16.10f} {d:12.3e}  {'PASS' if ok else 'FAIL'}")
    print()
    for key, tol in (("acc0", 1e-6), ("acc1", 1e-6), ("full0", 1e-6), ("full1", 1e-6)):
        d = abs(k[key] - t[key])
        worst = max(worst, d)
        ok = d <= tol
        failed = failed or not ok
        label = "accum " + key if key.startswith("acc") else "full  " + key
        print(f"{label:8} {k[key]:16.10f} {t[key]:16.10f} {d:12.3e}  {'PASS' if ok else 'FAIL'}")
    print(f"\n19.9b torch AMP parity: {'PASS' if not failed else 'FAIL'} "
          f"(worst {worst:.3e}, tol 1e-2 weights/loss, 1e-6 grads)")
    sys.exit(0 if not failed else 1)
