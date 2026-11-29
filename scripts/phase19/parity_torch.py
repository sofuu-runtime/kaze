#!/usr/bin/env python3
"""Plan 19 gate 19.2: PyTorch numerical parity for the .kaze training loop.

Runs tests/phase19/mlp_train.kaze, parses its RESULT line, computes the same
300 AdamW steps in torch float32, and compares weights and loss.
"""
import json, re, subprocess, sys
from pathlib import Path
ROOT = Path(__file__).resolve().parents[2]
K = ROOT / "bin" / "kaze"
prog = ROOT / "tests/phase19/mlp_train.kaze"

def kaze_run():
    r = subprocess.run([str(K), "run", str(prog)], capture_output=True, text=True, cwd=str(ROOT))
    m = re.search(r"RESULT first=([-\d.e+]+) last=([-\d.e+]+) w=([-\d.e+]+) b=([-\d.e+]+)", r.stdout)
    if not m:
        print("FAIL kaze run produced no RESULT line")
        print(r.stdout[-800:], r.stderr[-800:])
        sys.exit(1)
    return {k: float(v) for k, v in zip(("first", "last", "w", "b"), m.groups())}

def torch_ref():
    import torch
    x = torch.tensor([[0.0], [1.0], [2.0], [3.0]], dtype=torch.float32)
    y = torch.tensor([[1.0], [3.0], [5.0], [7.0]], dtype=torch.float32)
    w = torch.zeros(1, 1, requires_grad=True)
    b = torch.zeros(1, requires_grad=True)
    opt = torch.optim.AdamW([w, b], lr=0.05, betas=(0.9, 0.999), eps=1e-8, weight_decay=0.0)
    first = last = 0.0
    for _ in range(300):
        opt.zero_grad()
        loss = (((x @ w + b) - y) ** 2).mean()
        loss.backward()
        opt.step()
        last = float(loss.item())
        if first == 0.0:
            first = last
    return {"first": first, "last": last, "w": float(w.item()), "b": float(b.item())}

if __name__ == "__main__":
    k = kaze_run(); t = torch_ref()
    print(f"{'metric':8} {'kaze':>16} {'torch':>16} {'abs diff':>12}  verdict")
    worst = 0.0; failed = False
    for key in ("first", "last", "w", "b"):
        d = abs(k[key] - t[key])
        worst = max(worst, d)
        ok = d <= 1e-4
        failed = failed or (not ok)
        print(f"{key:8} {k[key]:16.10f} {t[key]:16.10f} {d:12.3e}  {'PASS' if ok else 'FAIL'}")
    print(f"\n19.2 torch parity: {'PASS' if not failed else 'FAIL'} (worst {worst:.3e}, tol 1e-4)")
    sys.exit(0 if not failed else 1)
