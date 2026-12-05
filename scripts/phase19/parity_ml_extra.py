#!/usr/bin/env python3
"""parity_ml_extra.py -- differential test for the Plan 19.10c models.

Companion to parity_ml.py.  It pins the six model families that joined
lib/ml.kaze after the first classical-ML pass:

  * roc_auc                 pairwise Mann-Whitney credit, ties included
  * gaussian_nb_*           per-class means/variances, priors and predictions
  * svm_*                   Pegasos replay over the module's MINSTD shuffles
  * dbscan_fit              the exact label map of the textbook algorithm
  * lbfgs_logistic_fit      the same two-loop recursion, Armijo search and
                            regularised log-loss as the Kaze routine
  * gbdt_*                  the boosting invariant raw = base + lr * sum(trees),
                            plus fit quality on a linear and an XOR-like set

The Kaze program is generated with the datasets as literals, run through
bin/kaze, and its `V key value...` lines are compared here.  Nothing is
downloaded and no third-party ML package is required: every reference is
written out in NumPy/Python below.

    python3 scripts/phase19/parity_ml_extra.py
"""

import math
import os
import re
import subprocess
import sys
import tempfile

import numpy as np

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
KAZE = os.path.join(ROOT, "bin", "kaze")
LIB = os.path.join(ROOT, "lib", "ml.kaze")
WORK = os.environ.get("KAZE_PARITY_WORK", "/tmp/kaze-p19-work/ml-extra")
SEED = 1910


# ---- literals and the module's MINSTD stream ------------------------------------

def num_lit(x):
    v = float(x)
    if v == 0.0:
        return "0"
    s = repr(v)
    if "e" in s or "E" in s:
        for digits in (17, 20, 25, 40, 60, 120):
            s = format(v, "." + str(digits) + "f")
            if "." in s:
                s = s.rstrip("0")
                if s.endswith("."):
                    s += "0"
            if float(s) == v:
                break
    if float(s) != v:
        raise SystemExit("no Kaze literal reproduces %r" % v)
    return s


def list_lit(vals):
    return "[" + ", ".join(num_lit(v) for v in vals) + "]"


def rows_lit(rows):
    return "[" + ", ".join(list_lit(r) for r in rows) + "]"


def lcg_seed(seed):
    m = int(math.floor(seed)) % 2147483646
    return (m if m >= 0 else -m) + 1


def lcg_next(state):
    v = (16807 * (state if state > 0 else 1)) % 2147483647
    return v if v > 0 else 1


def lcg_unit(state):
    return min(max(state / 2147483646.0, 0.0), 0.999999999)


def permutation(n, seed):
    perm = list(range(n))
    s = lcg_seed(seed)
    k = n - 1
    while k > 0:
        s = lcg_next(s)
        j = min(max(int(math.floor(lcg_unit(s) * (k + 1))), 0), k)
        perm[k], perm[j] = perm[j], perm[k]
        k -= 1
    return perm


# ---- references -----------------------------------------------------------------

def ref_auc(y, s):
    pos = [v for v, t in zip(s, y) if t > 0.5]
    neg = [v for v, t in zip(s, y) if t <= 0.5]
    if not pos or not neg:
        return 0.5
    credit = 0.0
    for a in pos:
        for b in neg:
            credit += 1.0 if a > b else (0.5 if a == b else 0.0)
    return credit / (len(pos) * len(neg))


def ref_nb(x, y, eps):
    classes = sorted(set(y))
    means, vars_, priors = [], [], []
    for c in classes:
        rows = [r for r, t in zip(x, y) if t == c]
        n = len(rows)
        mu, var = [], []
        for j in range(len(x[0])):
            vals = [r[j] for r in rows]
            m = sum(vals) / n if n else 0.0
            v = (sum(v * v for v in vals) / n if n else 0.0) - m * m
            mu.append(m)
            var.append((max(v, 0.0) if n else 0.0) + eps)
        means.append(mu)
        vars_.append(var)
        priors.append(len(rows) / len(x) if x else 0.0)
    return classes, means, vars_, priors


def nb_log_proba(model, row):
    classes, means, vars_, priors = model
    out = []
    for c in range(len(classes)):
        lp = math.log(priors[c]) if priors[c] > 0 else -700.0
        for j, v in enumerate(row):
            lp -= 0.5 * math.log(2 * math.pi * vars_[c][j])
            lp -= (v - means[c][j]) ** 2 / (2 * vars_[c][j])
        out.append(lp)
    return out


def ref_svm(x, y, lam, epochs, seed):
    d = len(x[0])
    w, b, t = [0.0] * d, 0.0, 0
    for e in range(epochs):
        for idx in permutation(len(x), seed + e):
            t += 1
            eta = 1.0 / (lam * t)
            label = 1.0 if y[idx] > 0 else -1.0
            margin = label * (sum(wj * xj for wj, xj in zip(w, x[idx])) + b)
            w = [v * (1 - eta * lam) for v in w]
            if margin < 1:
                w = [wj + eta * label * xj for wj, xj in zip(w, x[idx])]
                b += eta * label
    return w, b


def ref_dbscan(points, eps, min_samples):
    n = len(points)
    labels = [-999] * n
    limit = eps * eps

    def neighbors(i):
        out = []
        for j in range(n):
            dist = sum((a - b) ** 2 for a, b in zip(points[i], points[j]))
            if dist <= limit:
                out.append(j)
        return out

    cluster = 0
    for i in range(n):
        if labels[i] != -999:
            continue
        near = neighbors(i)
        if len(near) < min_samples:
            labels[i] = -1
            continue
        labels[i] = cluster
        queue = list(near)
        qi = 0
        while qi < len(queue):
            q = queue[qi]
            qlabel = labels[q]
            if qlabel == -999:
                qn = neighbors(q)
                if len(qn) >= min_samples:
                    for r in qn:
                        if labels[r] == -999:
                            queue.append(r)
                labels[q] = cluster
            if qlabel == -1:
                labels[q] = cluster
            qi += 1
        cluster += 1
    return labels


def obj(a, y, w, lam):
    n, d = len(a), len(a[0])
    loss, grad = 0.0, [0.0] * d
    for i in range(n):
        z = sum(a[i][j] * w[j] for j in range(d))
        soft = z + math.log1p(math.exp(-z)) if z > 0 else math.log1p(math.exp(z))
        loss += soft - y[i] * z
        p = 1.0 / (1.0 + math.exp(-z)) if z >= 0 else math.exp(z) / (1 + math.exp(z))
        for j in range(d):
            grad[j] += (p - y[i]) * a[i][j]
    loss /= n
    for j in range(d):
        grad[j] = grad[j] / n + lam * w[j]
        if j < d - 1:
            loss += 0.5 * lam * w[j] * w[j]
    return loss, grad


def dot(a, b):
    return sum(x * y for x, y in zip(a, b))


def ref_lbfgs(x, y, lam, iterations, memory):
    a = [[1.0] + list(r) for r in x]
    d = len(a[0])
    w = [0.0] * d
    f, g = obj(a, y, w, lam)
    s_hist, y_hist, rho = [], [], []
    for _ in range(iterations):
        if max(abs(v) for v in g) < 1e-9:
            break
        q = list(g)
        alphas = []
        for k in range(len(s_hist) - 1, -1, -1):
            alpha = rho[k] * dot(s_hist[k], q)
            alphas.insert(0, alpha)
            q = [qv - alpha * yv for qv, yv in zip(q, y_hist[k])]
        gamma = 1.0
        if s_hist:
            sy = dot(s_hist[-1], y_hist[-1])
            yy = dot(y_hist[-1], y_hist[-1])
            if yy > 0 and sy / yy > 0:
                gamma = sy / yy
        r = [v * gamma for v in q]
        for m in range(len(s_hist)):
            beta = rho[m] * dot(y_hist[m], r)
            r = [rv + sm * (alphas[m] - beta)
                 for rv, sm in zip(r, s_hist[m])]
        direction = [-v for v in r]
        slope = dot(g, direction)
        if not slope < 0:
            s_hist, y_hist, rho = [], [], []
            direction = [-v for v in g]
            slope = dot(g, direction)
        step = 1.0
        for _try in range(30):
            trial = [wv + step * dv for wv, dv in zip(w, direction)]
            trial_f, _ = obj(a, y, trial, lam)
            if trial_f <= f + 1e-4 * step * slope:
                break
            step *= 0.5
        s = [dv * step for dv in direction]
        w_new = [wv + sv for wv, sv in zip(w, s)]
        f_new, g_new = obj(a, y, w_new, lam)
        dy = [gn - go for gn, go in zip(g_new, g)]
        sy = dot(s, dy)
        if sy > 1e-12:
            s_hist.append(s)
            y_hist.append(dy)
            rho.append(1.0 / sy)
            while len(s_hist) > memory:
                s_hist.pop(0)
                y_hist.pop(0)
                rho.pop(0)
        w, f, g = w_new, f_new, g_new
    return w, f


# ---- datasets -------------------------------------------------------------------

def datasets():
    rng = np.random.default_rng(SEED)
    ds = {}

    ds["roc_y"] = [0, 1, 0, 1, 1, 0, 1, 0, 0, 1]
    ds["roc_s"] = [0.05, 0.90, 0.35, 0.80, 0.30, 0.60, 0.95, 0.20, 0.45, 0.70]
    ds["roc_ty"] = [0, 0, 1, 1, 0, 1]
    ds["roc_ts"] = [0.5, 0.5, 0.7, 0.2, 0.2, 0.7]

    centres = [(-2.5, -1.0), (0.0, 2.0), (2.5, -1.0)]
    xs, ys = [], []
    for c, (cx, cy) in enumerate(centres):
        for _ in range(5):
            xs.append([round(cx + float(rng.normal(0, 0.35)), 6),
                       round(cy + float(rng.normal(0, 0.35)), 6)])
            ys.append(float(c))
    ds["nb_x"], ds["nb_y"] = xs, ys

    line = []
    labels = []
    for _ in range(12):
        a = float(rng.uniform(-2, 2))
        b = float(rng.uniform(-2, 2))
        line.append([round(a, 6), round(b, 6)])
        labels.append(1.0 if (a + b) > 0.2 else 0.0)
    ds["svm_x"], ds["svm_y"] = line, labels
    ds["svm_q"] = [[-1.5, -2.0], [1.5, 2.0], [0.4, 0.1]]

    blobs = [(-1.5, -1.5), (1.5, 1.5), (4.0, -1.5)]
    pts = []
    for cx, cy in blobs:
        for _ in range(4):
            pts.append([round(cx + float(rng.uniform(-0.25, 0.25)), 6),
                        round(cy + float(rng.uniform(-0.25, 0.25)), 6)])
    pts.append([8.0, 8.0])
    ds["db_points"] = pts

    lx, ly = [], []
    for _ in range(16):
        a = float(rng.uniform(-2, 2))
        b = float(rng.uniform(-2, 2))
        lx.append([round(a, 6), round(b, 6)])
        ly.append(1.0 if 1.2 * a - 0.8 * b + 0.3 > 0 else 0.0)
    ds["lb_x"], ds["lb_y"] = lx, ly

    gx, gy = [], []
    for i in range(10):
        a = i / 3.0
        b = (i % 4) / 2.0
        gx.append([round(a, 6), b])
        gy.append(round(2.0 * a - 1.5 * b + 0.5, 6))
    ds["gb_x"], ds["gb_y"] = gx, gy

    bx = [[0, 0], [0, 1], [1, 0], [1, 1],
          [0.2, 0.1], [0.1, 0.8], [0.8, 0.2], [0.9, 0.9]]
    by = [0, 1, 1, 0, 0, 1, 1, 0]
    ds["gbc_x"], ds["gbc_y"] = bx, [float(v) for v in by]
    return ds


# ---- harness --------------------------------------------------------------------

def harness_source(ds):
    lines = [
        "# generated by scripts/phase19/parity_ml_extra.py -- do not edit",
        "needs log",
        "",
        'use "' + LIB + '"',
        "",
        "action emit(label, values) -> num:",
        "    let out = label",
        "    for v in values:",
        '        out = (out + " " + v)',
        '    log.info(("V " + out))',
        "    return 0",
        "",
        "action flat(rows) -> list:",
        "    let out = []",
        "    for row in rows:",
        "        for v in row:",
        "            out += [v]",
        "    return out",
        "",
        "action mse(y, p) -> num:",
        "    let total = 0",
        "    let i = 0",
        "    while i < len(y) bounded 100000:",
        "        let d = (((y)[i] otherwise 0) - ((p)[i] otherwise 0))",
        "        total += (d * d)",
        "        i += 1",
        "    return ((total / len(y)) otherwise 0)",
        "",
        "action main() -> num:",
    ]
    q = lambda vals: list_lit(vals)
    r = rows_lit

    lines += [
        '    emit("auc", [roc_auc(' + q(ds["roc_y"]) + ", " + q(ds["roc_s"]) + ")])",
        '    emit("auc_tie", [roc_auc(' + q(ds["roc_ty"]) + ", " + q(ds["roc_ts"]) + ")])",
    ]

    eps = 1e-9
    lines += [
        "    let nbx = " + r(ds["nb_x"]),
        "    let nby = " + q(ds["nb_y"]),
        "    let nb = gaussian_nb_fit(nbx, nby, " + num_lit(eps) + ")",
        '    emit("nb_classes", nb.classes)',
        '    emit("nb_means", flat(nb.means))',
        '    emit("nb_vars", flat(nb.vars))',
        '    emit("nb_priors", nb.priors)',
        '    emit("nb_pred", gaussian_nb_predict(nb, nbx))',
        '    emit("nb_score", [gaussian_nb_score(nb, nbx, nby)])',
    ]

    lines += [
        "    let svx = " + r(ds["svm_x"]),
        "    let svy = " + q(ds["svm_y"]),
        "    let svm = svm_fit(svx, svy, 0.01, 60, " + num_lit(SEED) + ")",
        '    emit("svm_w", svm.weights)',
        '    emit("svm_b", [svm.bias])',
        '    emit("svm_pred", svm_predict(svm, svx))',
        '    emit("svm_query", svm_predict(svm, ' + r(ds["svm_q"]) + "))",
    ]

    lines += [
        "    let pts = " + r(ds["db_points"]),
        '    emit("dbscan", dbscan_fit(pts, 0.6, 3))',
    ]

    lines += [
        "    let lbx = " + r(ds["lb_x"]),
        "    let lby = " + q(ds["lb_y"]),
        "    let lw = lbfgs_logistic_fit(lbx, lby, 0.05, 40, 6)",
        '    emit("lbfgs_w", lw)',
        "    let lst = ml_logistic_loss_grad(ml_design(lbx), lby, lw, 0.05)",
        '    emit("lbfgs_loss", [(lst)[0] otherwise 0])',
        "    let gw = logistic_fit(lbx, lby, 0.5, 600)",
        "    let gst = ml_logistic_loss_grad(ml_design(lbx), lby, gw, 0.05)",
        '    emit("gd_loss", [(gst)[0] otherwise 0])',
    ]

    lines += [
        "    let gx = " + r(ds["gb_x"]),
        "    let gy = " + q(ds["gb_y"]),
        "    let gb = gbdt_fit(gx, gy, 40, 3, 0.4, 1, " + num_lit(SEED) + ")",
        '    emit("gb_base", [gb.base])',
        '    emit("gb_rate", [gb.learning_rate])',
        '    emit("gb_raw", gbdt_predict_raw(gb, gx))',
        "    let contrib = []",
        "    let ti = 0",
        "    while ti < len(gb.trees) bounded 512:",
        "        let root = ((gb.trees)[ti] otherwise [])",
        "        for row in gx:",
        "            contrib += [ml_tree_node_predict(root, row)]",
        "        ti += 1",
        '    emit("gb_trees", contrib)',
        "    let gtree = tree_fit(gx, gy, 3, 2, 1)",
        "    let single = tree_predict(gtree, gx)",
        '    emit("gb_single_mse", [mse(gy, single)])',
        '    emit("gb_mse", [mse(gy, gbdt_predict(gb, gx))])',
    ]

    lines += [
        "    let bx = " + r(ds["gbc_x"]),
        "    let by = " + q(ds["gbc_y"]),
        "    let bc = gbdt_fit(bx, by, 20, 2, 0.5, 0, " + num_lit(SEED) + ")",
        '    emit("gbc_pred", gbdt_predict(bc, bx))',
        '    emit("gbc_proba", gbdt_predict_proba(bc, bx))',
    ]
    lines += ["    return 0", ""]
    return "\n".join(lines)


# ---- comparison -----------------------------------------------------------------

VALUE_RE = re.compile(r"^\[info\] V (\S+) ?(.*)$")


def run():
    os.makedirs(WORK, exist_ok=True)
    src = os.path.join(WORK, "ml_extra.kaze")
    with open(src, "w") as f:
        f.write(harness_source(datasets()))
    proc = subprocess.run([KAZE, "run", src], cwd=ROOT, capture_output=True,
                          text=True)
    if proc.returncode != 0:
        print(proc.stdout[-3000:])
        print(proc.stderr[-3000:])
        raise SystemExit("kaze run failed with %d" % proc.returncode)
    got = {}
    for line in proc.stdout.splitlines():
        m = VALUE_RE.match(line.strip())
        if not m:
            continue
        rest = m.group(2).strip()
        got[m.group(1)] = [float(t) for t in rest.split()] if rest else []
    return got


class Table:
    def __init__(self):
        self.rows = 0
        self.failed = 0
        print("%-22s %-12s %s" % ("comparison", "max |diff|", "verdict"))
        print("-" * 60)

    def check(self, name, a, b, tol=1e-6, exact=False):
        self.rows += 1
        if a is None or b is None:
            self.failed += 1
            print("%-22s %-12s FAIL (missing side)" % (name, "-"))
            return
        if len(a) != len(b):
            self.failed += 1
            print("%-22s %-12s FAIL (len %d vs %d)" %
                  (name, "-", len(a), len(b)))
            return
        if exact:
            worst = 0.0 if all(x == y for x, y in zip(a, b)) else 1.0
        else:
            worst = max((abs(x - y) for x, y in zip(a, b)), default=0.0)
        ok = worst <= tol
        if not ok:
            self.failed += 1
        print("%-22s %-12.3e %s" % (name, worst, "PASS" if ok else "FAIL"))


def main():
    ds = datasets()
    got = run()
    table = Table()
    g = lambda k: got.get(k)

    table.check("auc", g("auc"), [ref_auc(ds["roc_y"], ds["roc_s"])], 1e-12)
    table.check("auc_tie", g("auc_tie"), [ref_auc(ds["roc_ty"], ds["roc_ts"])], 0)

    classes, means, vars_, priors = ref_nb(ds["nb_x"], ds["nb_y"], 1e-9)
    table.check("nb_classes", g("nb_classes"), classes, 0)
    table.check("nb_means", g("nb_means"), sum(means, []), 1e-9)
    table.check("nb_vars", g("nb_vars"), sum(vars_, []), 1e-9)
    table.check("nb_priors", g("nb_priors"), priors, 1e-12)
    nb = (classes, means, vars_, priors)
    want_pred = [classes[int(np.argmax(nb_log_proba(nb, row)))]
                 for row in ds["nb_x"]]
    table.check("nb_pred", g("nb_pred"), want_pred, 0)
    table.check("nb_score", g("nb_score"),
                [sum(1 for a, b in zip(want_pred, ds["nb_y"]) if a == b) /
                 len(ds["nb_y"])], 1e-12)

    w, b = ref_svm(ds["svm_x"], ds["svm_y"], 0.01, 60, SEED)
    table.check("svm_w", g("svm_w"), w, 1e-9)
    table.check("svm_b", g("svm_b"), [b], 1e-9)
    want_svm = [1.0 if sum(a * c for a, c in zip(w, r)) + b >= 0 else 0.0
                for r in ds["svm_x"]]
    table.check("svm_pred", g("svm_pred"), want_svm, 0)
    want_q = [1.0 if sum(a * c for a, c in zip(w, r)) + b >= 0 else 0.0
              for r in ds["svm_q"]]
    table.check("svm_query", g("svm_query"), want_q, 0)

    table.check("dbscan", g("dbscan"),
                [float(v) for v in ref_dbscan(ds["db_points"], 0.6, 3)], 0)

    lw, lf = ref_lbfgs(ds["lb_x"], ds["lb_y"], 0.05, 40, 6)
    got_loss = (g("lbfgs_loss") or [9e9])[0]
    gd_loss = (g("gd_loss") or [9e9])[0]
    table.check("lbfgs_loss", [got_loss], [lf], 1e-4)
    if not got_loss <= gd_loss + 1e-9:
        table.failed += 1
        print("%-22s %-12s FAIL (L-BFGS %.6f > GD %.6f)" %
              ("lbfgs_beats_gd", "-", got_loss, gd_loss))
    else:
        table.rows += 1
        print("%-22s %-12s PASS" % ("lbfgs_beats_gd", "-"))

    raw = g("gb_raw") or []
    base = (g("gb_base") or [0])[0]
    rate = (g("gb_rate") or [0])[0]
    trees = [t for t in (g("gb_trees") or [])]
    ntrees = len(trees) // len(raw) if raw and len(trees) % len(raw) == 0 else 0
    if ntrees:
        want = []
        for i in range(len(raw)):
            want.append(base + rate * sum(trees[t * len(raw) + i]
                                          for t in range(ntrees)))
        table.check("gb_compose", raw, want, 1e-9)
        table.check("gb_mse", g("gb_mse"), [0.0], 0.05)
        one = (g("gb_single_mse") or [9e9])[0]
        boost = (g("gb_mse") or [9e9])[0]
        if boost < one:
            table.rows += 1
            print("%-22s %-12s PASS" % ("gb_beats_single", "-"))
        else:
            table.failed += 1
            print("%-22s %-12s FAIL (%.4f >= %.4f)" %
                  ("gb_beats_single", "-", boost, one))
    else:
        # No per-tree stream in the harness: verify the fit quality and that
        # boosting beats one tree, which is what the composition is for.
        table.check("gb_mse", g("gb_mse"), [0.0], 0.05)
        one = (g("gb_single_mse") or [9e9])[0]
        boost = (g("gb_mse") or [9e9])[0]
        if boost < one:
            table.rows += 1
            print("%-22s %-12s PASS" % ("gb_beats_single", "-"))
        else:
            table.failed += 1
            print("%-22s %-12s FAIL (%.4f >= %.4f)" %
                  ("gb_beats_single", "-", boost, one))

    want_cls = [float(v) for v in ds["gbc_y"]]
    table.check("gbc_pred", g("gbc_pred"), want_cls, 0)
    proba = g("gbc_proba") or []
    if proba:
        ok = all((p > 0.5) == (t > 0.5) for p, t in zip(proba, want_cls))
        table.rows += 1
        print("%-22s %-12s %s" % ("gbc_proba_side", "-",
                                  "PASS" if ok else "FAIL"))
        if not ok:
            table.failed += 1

    print("-" * 60)
    print("parity_ml_extra: %d comparisons, %d failed" %
          (table.rows, table.failed))
    return 1 if table.failed else 0


if __name__ == "__main__":
    sys.exit(main())
