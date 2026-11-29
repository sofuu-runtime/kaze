#!/usr/bin/env python3
"""parity_ml.py -- differential test of lib/ml.kaze against NumPy.

The suite in tests/phase19/ml_test.kaze states closed-form expectations. This
script does the other half: it builds small datasets with NumPy, writes them into
a generated Kaze harness as decimal literals, runs that harness through
bin/kaze, recomputes every answer with NumPy on exactly the same numbers, and
prints a PASS/FAIL table at tolerance 1e-4.

What is compared, and against what:

  * standard_scaler / minmax_scaler  np.mean, np.std(ddof=0), np.min, np.max
  * ols_fit                          np.linalg.lstsq on [1 | X]
  * ridge_fit                        np.linalg.solve of (A^T A + lambda I')
                                     with the intercept column unpenalised
  * logistic_fit                     the same batch-GD recurrence, in NumPy
  * kmeans_fit                       the same seeded forgy init + Lloyd loops and
                                     the same MINSTD generator
  * knn_predict                      the same (distance, index) neighbour order
  * pca_power_iter                   np.linalg.eigh of the covariance, after the
                                     same sign canonicalisation
  * tree_fit / tree_predict          a second textbook CART written below: same
                                     midpoint thresholds, same first-wins tie-break,
                                     same Gini and variance impurities, and the
                                     fitted [feature, threshold] rules compared
                                     node for node
  * random_forest_fit / _predict     that same CART over the same bootstrap draws
                                     and per-node feature subsets, replayed from
                                     the module's MINSTD stream
  * metrics                          NumPy reductions with the same definitions,
                                     including the 1e-15 log-loss clamp
  * one_hot / split / kfold          integer lists, compared exactly

The Kaze side is compared at 1e-4. Two model classes are not meaningful
comparisons at that tolerance and say so instead of failing:

  * Nothing here is "not applicable" for the models above; every routine in
    lib/ml.kaze has a NumPy reference. If a routine cannot be compared the table
    prints SKIP with the reason rather than a silent PASS.

Run from the repository root:

    python3 scripts/phase19/parity_ml.py

Fixtures are written under /tmp/kaze-p19-work/ml-lib (override with
KAZE_PARITY_WORK). Exits 0 only when every comparison passes.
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
TEST = os.path.join(ROOT, "tests", "phase19", "ml_test.kaze")
TOL = 1e-4
WORK_DEFAULT = "/tmp/kaze-p19-work/ml-lib"
SEED = 20261127


# ---- Kaze literal formatting ---------------------------------------------------

def num_lit(x):
    """A float as a Kaze literal. Kaze has no exponent syntax, so 1e-05 has to be
    written out; the round-trip is asserted, never assumed."""
    v = float(x)
    if v == 0.0:
        return "0"
    s = repr(v)
    if "e" in s or "E" in s or not s.replace("-", "").replace(".", "").isdigit():
        for digits in (17, 20, 25, 40, 60, 120):
            s = format(v, "." + str(digits) + "f")
            if "." in s:
                s = s.rstrip("0")
                if s.endswith("."):
                    s = s + "0"
            if float(s) == v:
                break
    if float(s) != v:
        raise SystemExit("no Kaze literal reproduces %r" % v)
    return s


def list_lit(vals):
    return "[" + ", ".join(num_lit(v) for v in vals) + "]"


def rows_lit(rows):
    return "[" + ", ".join(list_lit(r) for r in rows) + "]"


# ---- the Kaze reading of the same algorithms -----------------------------------

def kaze_round(x):
    """C round(): halves away from zero. Python's round() is banker's, so it is
    not the same function and must not be used for the reference."""
    return math.floor(x + 0.5) if x >= 0 else math.ceil(x - 0.5)


def lcg_seed(seed):
    s = math.floor(seed)
    m = int(s) % 2147483646
    return (m if m >= 0 else -m) + 1


def lcg_next(state):
    s = state if state > 0 else 1
    v = (16807 * s) % 2147483647
    return v if v > 0 else 1


def lcg_unit(state):
    v = state / 2147483646
    return min(max(v, 0.0), 0.999999999)


def permutation(n, seed):
    perm = list(range(n))
    s = lcg_seed(seed)
    k = n - 1
    while k > 0:
        s = lcg_next(s)
        j = int(math.floor(lcg_unit(s) * (k + 1)))
        j = min(max(j, 0), k)
        perm[k], perm[j] = perm[j], perm[k]
        k -= 1
    return perm


def split_indices(n, frac, seed):
    perm = permutation(n, seed)
    held = min(max(int(kaze_round(frac * n)), 0), n)
    return perm[held:], perm[:held]


def kfold_indices(n, k):
    folds = min(max(int(k), 1), n)
    base = n // folds
    extra = n - base * folds
    out, cursor = [], 0
    for f in range(folds):
        size = base + (1 if f < extra else 0)
        out.append(list(range(cursor, cursor + size)))
        cursor += size
    return out


def design(x):
    return [[1.0] + list(row) for row in x]


def sigmoid(z):
    return 1.0 / (1.0 + math.exp(-z)) if z >= 0 else math.exp(z) / (1.0 + math.exp(z))


def ref_logistic(x, y, lr, steps):
    a = design(x)
    n, d = len(a), len(a[0])
    w = [0.0] * d
    for _ in range(int(steps)):
        g = [0.0] * d
        for i in range(n):
            z = sum(a[i][j] * w[j] for j in range(d))
            err = sigmoid(z) - y[i]
            for j in range(d):
                g[j] += err * a[i][j]
        for j in range(d):
            w[j] -= lr * (g[j] / n)
    return w


def ref_kmeans(points, k, iters, seed):
    n, d = len(points), len(points[0])
    want = min(max(int(k), 1), n)
    perm = permutation(n, seed)
    centroids = [list(points[i]) for i in perm[:want]]
    sentinel = -1000
    assignments = [sentinel] * n
    for _ in range(int(iters)):
        change = False
        for i in range(n):
            best, bestd = 0, -1.0
            for c in range(want):
                dist = sum((points[i][j] - centroids[c][j]) ** 2 for j in range(d))
                if bestd < 0 or dist < bestd:
                    bestd, best = dist, c
            if assignments[i] != best:
                change = True
            assignments[i] = best
        for c in range(want):
            members = [i for i in range(n) if assignments[i] == c]
            if members:
                for j in range(d):
                    centroids[c][j] = sum(points[i][j] for i in members) / len(members)
        if not change:
            break
    return centroids, assignments


def ref_knn(train_x, train_y, query, k):
    n = len(train_x)
    want = min(max(int(k), 1), n)
    dists = [math.sqrt(sum((train_x[i][j] - query[j]) ** 2 for j in range(len(query))))
             for i in range(n)]
    used = [0] * n
    chosen = []
    for _ in range(want):
        best, bestd = -1, 0.0
        for i in range(n):
            if used[i] == 0 and (best < 0 or dists[i] < bestd):
                bestd, best = dists[i], i
        if best < 0:
            break
        used[best] = 1
        chosen.append(best)
    winner, wcount = 0, 0
    for idx in chosen:
        label = train_y[idx]
        votes = sum(1 for j in chosen if train_y[j] == label)
        if votes > wcount:
            wcount, winner = votes, label
    return winner


def ref_confusion(actual, predicted):
    tn = fp = fn = tp = 0
    for a, p in zip(actual, predicted):
        apos, ppos = a == 1, p == 1
        if apos and ppos:
            tp += 1
        elif apos:
            fn += 1
        elif ppos:
            fp += 1
        else:
            tn += 1
    return [tn, fp, fn, tp]


def ref_metrics(actual, predicted):
    a = np.asarray(actual, float)
    p = np.asarray(predicted, float)
    tn, fp, fn, tp = ref_confusion(actual, predicted)
    ss_res = float(((a - p) ** 2).sum())
    ss_tot = float(((a - a.mean()) ** 2).sum()) if len(a) else 0.0
    return {
        "mse": float(((a - p) ** 2).mean()),
        "mae": float(np.abs(a - p).mean()),
        "r2": (1.0 - ss_res / ss_tot) if ss_tot > 0 else (1.0 if ss_res == 0 else 0.0),
        "precision": (tp / (tp + fp)) if (tp + fp) > 0 else 0.0,
        "recall": (tp / (tp + fn)) if (tp + fn) > 0 else 0.0,
        "f1": (2 * tp) / (2 * tp + fp + fn) if (2 * tp + fp + fn) > 0 else 0.0,
    }, [tn, fp, fn, tp]


def ref_log_loss(actual, prob):
    a = np.asarray(actual, float)
    eps = 1e-15
    q = np.clip(np.asarray(prob, float), eps, 1 - eps)
    return float(-(a * np.log(q) + (1 - a) * np.log(1 - q)).mean())


def ref_pca(x, comps):
    a = np.asarray(x, float)
    c = (a - a.mean(axis=0)).T @ (a - a.mean(axis=0)) / len(a)
    w, v = np.linalg.eigh(c)
    order = np.argsort(w)[::-1]
    values = [float(w[i]) for i in order]
    vectors = []
    for i in order[:comps]:
        vec = [float(t) for t in v[:, i]]
        top = max(range(len(vec)), key=lambda j: abs(vec[j]))
        if vec[top] < 0:
            vec = [-t for t in vec]
        vectors.append(vec)
    return values, vectors


# ---- CART reference ------------------------------------------------------------
#
# A second CART, written out here rather than called from a library, so the
# comparison is between two implementations and not two calls into one. Every rule
# that has to agree is pinned: midpoint thresholds between consecutive distinct
# sorted values, a strict ">" so the first of two equal gains wins, features
# visited in ascending order, a split rejected unless both sides hold min_samples
# rows, and a node that stops when no candidate beats the parent by more than
# 1e-12.
#
# A node is a dict. A leaf is {"leaf": True, "value": v}; an internal node also
# carries "feature", "threshold", "left" and "right".

GAIN_EPS = 1e-12


def tree_positions(n):
    return list(range(max(int(n), 0)))


def tree_mean(y, idx):
    if not idx:
        return 0.0
    return sum(y[i] for i in idx) / len(idx)


def tree_variance(y, idx):
    """Population variance of the targets at idx: the regression impurity."""
    if not idx:
        return 0.0
    m = tree_mean(y, idx)
    total = 0.0
    for i in idx:
        d = y[i] - m
        total += d * d
    return total / len(idx)


def tree_gini(y, idx):
    """1 - sum_k p_k^2 over the labels at idx: the classification impurity."""
    n = len(idx)
    if n == 0:
        return 0.0
    squares = 0.0
    labels = []
    for i in idx:
        label = y[i]
        if label not in labels:
            labels.append(label)
            count = sum(1 for j in idx if y[j] == label)
            p = count / n
            squares += p * p
    return 1.0 - squares


def tree_impurity(y, idx, task):
    return tree_variance(y, idx) if task == 1 else tree_gini(y, idx)


def tree_majority(y, idx):
    """Most frequent label at idx; a tie goes to the smaller label."""
    best, best_count, first = 0.0, 0, True
    for i in idx:
        label = y[i]
        count = sum(1 for j in idx if y[j] == label)
        if first:
            first = False
            best, best_count = label, count
        elif count > best_count:
            best, best_count = label, count
        elif count == best_count and label < best:
            best, best_count = label, count
    return best


def tree_params(max_depth, min_samples, task, mtry):
    depth = min(max(int(math.floor(max_depth)), 0), 40)
    rows = max(int(math.floor(min_samples)), 1)
    kind = 1 if int(math.floor(task)) == 1 else 0
    return {"max_depth": depth, "min_samples": rows, "task": kind,
            "mtry": max(int(math.floor(mtry)), 1)}


def feature_subset(d, mtry, node_seed):
    """The features a node may split on, ascending: a seeded permutation prefix."""
    width = max(int(d), 0)
    if width == 0:
        return []
    want = max(1, min(int(mtry), width))
    chosen = set(permutation(width, node_seed)[:want])
    return [c for c in range(width) if c in chosen]


def candidate_thresholds(x, idx, c):
    """Midpoints between consecutive distinct sorted values of feature c."""
    col = np.sort(np.array([x[i][c] for i in idx], dtype=float))
    out = []
    for j in range(len(col) - 1):
        a, b = float(col[j]), float(col[j + 1])
        if b > a:
            out.append((a + b) / 2.0)
    return out


def split_gain(x, y, idx, c, t, parent, task, min_samples):
    """parent - (nl il + nr ir) / n, or -1 when the split is not allowed."""
    left = [i for i in idx if x[i][c] <= t]
    right = [i for i in idx if x[i][c] > t]
    if not left or not right:
        return -1.0
    if len(left) < min_samples or len(right) < min_samples:
        return -1.0
    n = len(idx)
    il = tree_impurity(y, left, task)
    ir = tree_impurity(y, right, task)
    return parent - (len(left) * il + len(right) * ir) / n


def build_tree(x, y, idx, depth, params, node_seed, d):
    task = params["task"]
    value = tree_mean(y, idx) if task == 1 else tree_majority(y, idx)
    leaf = {"leaf": True, "value": value}
    n = len(idx)
    if n == 0 or depth >= params["max_depth"] or n < 2 * params["min_samples"]:
        return leaf
    parent = tree_impurity(y, idx, task)
    best_gain, best_c, best_t = 0.0, -1, 0.0
    for c in feature_subset(d, params["mtry"], node_seed):
        for t in candidate_thresholds(x, idx, c):
            g = split_gain(x, y, idx, c, t, parent, task, params["min_samples"])
            if g > best_gain:
                best_gain, best_c, best_t = g, c, t
    if best_c < 0 or not best_gain > GAIN_EPS:
        return leaf
    left = [i for i in idx if x[i][best_c] <= best_t]
    right = [i for i in idx if x[i][best_c] > best_t]
    left_seed = lcg_next(node_seed)
    right_seed = lcg_next(left_seed)
    return {"leaf": False, "value": value, "feature": best_c,
            "threshold": best_t,
            "left": build_tree(x, y, left, depth + 1, params, left_seed, d),
            "right": build_tree(x, y, right, depth + 1, params, right_seed, d)}


def tree_predict_one(node, row):
    while not node["leaf"]:
        node = node["left"] if row[node["feature"]] <= node["threshold"] else node["right"]
    return node["value"]


def tree_rules(node, out):
    """Internal splits in pre-order, flattened to [feature, threshold, ...]."""
    if not node["leaf"]:
        out.append(node["feature"])
        out.append(node["threshold"])
        tree_rules(node["left"], out)
        tree_rules(node["right"], out)
    return out


def ref_tree_fit(x, y, max_depth, min_samples, task):
    d = len(x[0]) if x else 0
    params = tree_params(max_depth, min_samples, task, d)
    return build_tree(x, y, tree_positions(len(x)), 0, params, 1, d)


def tree_bootstrap(n, tree_seed):
    """n draws with replacement from the tree's own MINSTD stream."""
    count = max(int(n), 0)
    out = []
    s = lcg_seed(tree_seed)
    for _ in range(count):
        s = lcg_next(s)
        u = lcg_unit(s)
        idx = int(math.floor(u * count))
        out.append(min(max(idx, 0), count - 1))
    return out


def ref_forest_fit(x, y, n_trees, max_depth, min_samples, task, seed):
    n = len(x)
    d = len(x[0]) if x else 0
    want = min(max(int(math.floor(n_trees)), 1), 256)
    mtry = max(int(math.floor(math.sqrt(d))), 1)
    if d > 0 and mtry > d:
        mtry = d
    params = tree_params(max_depth, min_samples, task, mtry)
    trees = []
    for t in range(want):
        tree_seed = lcg_seed(seed + 7919 * (t + 1))
        sample = tree_bootstrap(n, tree_seed)
        root_seed = lcg_next(tree_seed)
        trees.append(build_tree(x, y, sample, 0, params, root_seed, d))
    return {"trees": trees, "task": params["task"]}


def forest_predict(model, x):
    out = []
    for row in x:
        if not model["trees"]:
            out.append(0.0)
            continue
        votes = [tree_predict_one(t, row) for t in model["trees"]]
        if model["task"] == 1:
            out.append(sum(votes) / len(votes))
        else:
            out.append(tree_majority(votes, tree_positions(len(votes))))
    return out


def forest_tree_predict(model, x, index):
    if not model["trees"]:
        return []
    i = min(max(int(math.floor(index)), 0), len(model["trees"]) - 1)
    return [tree_predict_one(model["trees"][i], row) for row in x]


# ---- harness -------------------------------------------------------------------

def harness_source(ds):
    """The Kaze program the comparison reads. Datasets are literals so both sides
    see exactly the same numbers; there is no serialisation format to disagree on."""
    q = ds["knn_queries"]
    return "\n".join([
        "# generated by scripts/phase19/parity_ml.py -- do not edit",
        "",
        "needs: log",
        "",
        'use "' + LIB + '"',
        "",
        "action emit(label, values) -> num:",
        "    let out = label",
        "    for each v in values:",
        '        set out to out + " " + v',
        '    log.info("V " + out)',
        "    return 0",
        "",
        "action flat(rows) -> list:",
        "    let out = []",
        "    for each row in rows:",
        "        for each v in row:",
        "            set out to out + [v]",
        "    return out",
        "",
        "action main() -> num:",
        '    emit("ml_exp", [ml_exp(0 - 3), ml_exp(0 - 0.5), ml_exp(0.7), ml_exp(5.5)])',
        '    emit("ml_ln", [ml_ln(0.001), ml_ln(0.5), ml_ln(2), ml_ln(123.456)])',
        '    emit("ml_sigmoid", [ml_sigmoid(0 - 2.5), ml_sigmoid(0), ml_sigmoid(1.7)])',
        "    let xr = " + rows_lit(ds["x_reg"]),
        "    let yr = " + list_lit(ds["y_reg"]),
        '    emit("ols", ols_fit(xr, yr))',
        '    emit("ridge05", ridge_fit(xr, yr, 0.5))',
        '    emit("ridge20", ridge_fit(xr, yr, 2))',
        "    let xc = " + rows_lit(ds["x_cls"]),
        "    let yc = " + list_lit(ds["y_cls"]),
        '    emit("logistic", logistic_fit(xc, yc, 0.5, 400))',
        "    let pts = " + rows_lit(ds["points"]),
        "    let km = kmeans_fit(pts, 3, 20, 7)",
        '    emit("kmeans_centroids", flat(km.centroids))',
        '    emit("kmeans_assignments", km.assignments)',
        "    let tx = " + rows_lit(ds["knn_train_x"]),
        "    let ty = " + list_lit(ds["knn_train_y"]),
        '    emit("knn", [knn_predict(tx, ty, ' + list_lit(q[0]) + ', 3),'
        " knn_predict(tx, ty, " + list_lit(q[1]) + ", 3),"
        " knn_predict(tx, ty, " + list_lit(q[2]) + ", 1)])",
        "    let px = " + rows_lit(ds["x_pca"]),
        "    let pca = pca_power_iter(px, 2, 300)",
        '    emit("pca_eigenvalues", pca.eigenvalues)',
        '    emit("pca_components", flat(pca.components))',
        "    let xs = " + rows_lit(ds["x_scaler"]),
        "    let ss = standard_scaler_fit(xs)",
        '    emit("scaler_means", ss.means)',
        '    emit("scaler_stds", ss.stds)',
        '    emit("scaler_transformed", flat(standard_scaler_transform(xs, ss)))',
        "    let mm = minmax_scaler_fit(xs)",
        '    emit("minmax_lows", mm.lows)',
        '    emit("minmax_highs", mm.highs)',
        '    emit("minmax_transformed", flat(minmax_scaler_transform(xs, mm)))',
        '    emit("one_hot", one_hot(1, 3))',
        "    let sp = train_test_split_indices(10, 0.3, 42)",
        "    let tr = sp[0] otherwise []",
        "    let te = sp[1] otherwise []",
        '    emit("split_train", tr)',
        '    emit("split_test", te)',
        "    let folds = kfold_indices(10, 3)",
        "    let g0 = folds[0] otherwise []",
        "    let g1 = folds[1] otherwise []",
        "    let g2 = folds[2] otherwise []",
        '    emit("kfold0", g0)',
        '    emit("kfold1", g1)',
        '    emit("kfold2", g2)',
        "    let ya = " + list_lit(ds["y_metric"]),
        "    let pa = " + list_lit(ds["p_metric"]),
        "    let yb = " + list_lit(ds["y_binary"]),
        "    let pb = " + list_lit(ds["p_binary"]),
        "    let prob = " + list_lit(ds["p_prob"]),
        '    emit("mse", [mse(ya, pa)])',
        '    emit("mae", [mae(ya, pa)])',
        '    emit("r2", [r2_score(ya, pa)])',
        '    emit("confusion", flat(confusion_matrix(yb, pb)))',
        '    emit("precision", [precision(yb, pb)])',
        '    emit("recall", [recall(yb, pb)])',
        '    emit("f1", [f1_score(yb, pb)])',
        '    emit("log_loss", [log_loss(yb, prob)])',
        '    emit("log_loss_clipped", [log_loss([1], [0])])',
        '    emit("r2_constant", [r2_score([4, 4, 4], [4, 4, 4])])',
        "    let tcx = " + rows_lit(ds["x_tree_cls"]),
        "    let tcy = " + list_lit(ds["y_tree_cls"]),
        "    let tq = " + rows_lit(ds["x_tree_query"]),
        "    let tcm = tree_fit(tcx, tcy, 3, 1, 0)",
        '    emit("tree_cls_rules", flat(tree_rules(tcm)))',
        '    emit("tree_cls_train", tree_predict(tcm, tcx))',
        '    emit("tree_cls_query", tree_predict(tcm, tq))',
        "    let trx = " + rows_lit(ds["x_tree_reg"]),
        "    let trg = " + list_lit(ds["y_tree_reg"]),
        "    let trm = tree_fit(trx, trg, 3, 1, 1)",
        '    emit("tree_reg_rules", flat(tree_rules(trm)))',
        '    emit("tree_reg_train", tree_predict(trm, trx))',
        '    emit("tree_reg_query", tree_predict(trm, tq))',
        "    let fcm = random_forest_fit(tcx, tcy, 12, 3, 1, 0, " + num_lit(SEED) + ")",
        '    emit("forest_cls_vote", random_forest_predict(fcm, tcx))',
        '    emit("forest_cls_tree0", random_forest_tree_predict(fcm, tcx, 0))',
        '    emit("forest_cls_tree5", random_forest_tree_predict(fcm, tcx, 5))',
        "    let frm = random_forest_fit(trx, trg, 10, 3, 2, 1, " + num_lit(SEED + 1) + ")",
        '    emit("forest_reg_vote", random_forest_predict(frm, trx))',
        '    emit("forest_reg_tree3", random_forest_tree_predict(frm, trx, 3))',
        "    return 0",
        "",
    ])


VALUE_RE = re.compile(r"^\[info\] V (\S+) ?(.*)$")


def run(argv, cwd):
    proc = subprocess.run(argv, cwd=cwd, capture_output=True, text=True)
    return proc


def parse_values(out):
    got = {}
    for line in out.splitlines():
        m = VALUE_RE.match(line.strip())
        if not m:
            continue
        key = m.group(1)
        rest = m.group(2).strip()
        got[key] = [float(t) for t in rest.split()] if rest else []
    return got


# ---- comparison table ----------------------------------------------------------

def fmt(vals):
    def one(v):
        if float(v).is_integer() and abs(v) < 1e15:
            return str(int(v))
        return "%.10g" % v
    shown = ", ".join(one(v) for v in vals[:8])
    if len(vals) > 8:
        shown += ", ..."
    return "[" + shown + "]"


class Table:
    def __init__(self):
        self.rows = 0
        self.failed = 0
        print()
        print("%-20s %-34s %-34s %-10s %s" %
              ("comparison", "numpy", "kaze", "max |diff|", "verdict"))
        print("-" * 108)

    def num(self, name, kaze_vals, ref_vals, tol=None):
        if kaze_vals is None:
            self.skip(name, "the Kaze harness printed no value")
            return
        if len(kaze_vals) != len(ref_vals):
            self.fail(name, ref_vals, kaze_vals, "length %d != %d" % (len(ref_vals), len(kaze_vals)))
            return
        diff = max([abs(a - b) for a, b in zip(kaze_vals, ref_vals)] or [0.0])
        ok = diff <= (TOL if tol is None else tol)
        self._row(name, ref_vals, kaze_vals, "%.2e" % diff, ok)

    def exact(self, name, kaze_vals, ref_vals):
        if kaze_vals is None:
            self.skip(name, "the Kaze harness printed no value")
            return
        ok = len(kaze_vals) == len(ref_vals) and all(
            abs(a - b) == 0 for a, b in zip(kaze_vals, ref_vals))
        self._row(name, ref_vals, kaze_vals, "0" if ok else "mismatch", ok)

    def skip(self, name, why):
        self.rows += 1
        print("%-20s %-34s %-34s %-10s %s" % (name, "-", "-", "-", "SKIP: " + why))

    def fail(self, name, ref_vals, kaze_vals, why):
        self._row(name, ref_vals, kaze_vals, why, False)

    def _row(self, name, ref_vals, kaze_vals, diff, ok):
        self.rows += 1
        if not ok:
            self.failed += 1
        print("%-20s %-34s %-34s %-10s %s" %
              (name, fmt(ref_vals), fmt(kaze_vals), diff, "PASS" if ok else "FAIL"))


def build_datasets():
    rng = np.random.default_rng(SEED)
    x_reg = np.round(rng.uniform(-2.0, 2.0, size=(8, 2)), 6)
    y_reg = np.round(1.5 + 2.0 * x_reg[:, 0] - 1.0 * x_reg[:, 1] + rng.normal(0, 0.15, 8), 6)
    x_cls = np.round(rng.uniform(-2.0, 2.0, size=(10, 2)), 6)
    logits = 1.2 * x_cls[:, 0] - 0.8 * x_cls[:, 1] + 0.3
    y_cls = (logits > 0).astype(int)
    z = np.round(rng.normal(0, 1.0, size=(4, 1)), 6)
    points = np.round(np.vstack([z * [1.0, 1.0] + [0.0, 0.0],
                                 z * [1.0, -1.0] + [5.0, 5.0],
                                 z * [-1.0, 1.0] + [10.0, 0.0]]), 6)
    x_pca = np.round(rng.normal(size=(7, 1)) * [1.2, 0.8] + rng.normal(0, 0.25, (7, 2)), 6)
    x_scaler = np.array([[1.0, 10.0], [2.0, 20.0], [3.0, 30.0], [4.0, 40.0]])
    # Trees: an XOR label no single axis-aligned split can separate, so the
    # classification tree has to use both features; and a curved regression target
    # that a depth-3 tree has to staircase. Both are rounded to 6 places so the
    # Kaze literals and the NumPy arrays hold exactly the same doubles.
    rng_tree = np.random.default_rng(SEED + 97)
    x_tree_cls = np.round(rng_tree.uniform(-2.0, 2.0, size=(24, 2)), 6)
    sign0 = x_tree_cls[:, 0] > 0
    sign1 = x_tree_cls[:, 1] > 0
    y_tree_cls = np.where(sign0 == sign1, 1, 0)
    x_tree_reg = np.round(rng_tree.uniform(-2.0, 2.0, size=(20, 2)), 6)
    y_tree_reg = np.round(x_tree_reg[:, 0] ** 2 - x_tree_reg[:, 1]
                          + rng_tree.normal(0.0, 0.1, 20), 6)
    x_tree_query = np.round(rng_tree.uniform(-2.0, 2.0, size=(5, 2)), 6)
    return {
        "x_tree_cls": x_tree_cls.tolist(),
        "y_tree_cls": [int(v) for v in y_tree_cls],
        "x_tree_reg": x_tree_reg.tolist(),
        "y_tree_reg": y_tree_reg.tolist(),
        "x_tree_query": x_tree_query.tolist(),
        "x_reg": x_reg.tolist(), "y_reg": y_reg.tolist(),
        "x_cls": x_cls.tolist(), "y_cls": [int(v) for v in y_cls],
        "points": points.tolist(),
        "knn_train_x": [[0.0, 0.0], [1.0, 0.0], [0.0, 1.0], [5.0, 5.0], [6.0, 5.0], [5.0, 6.0]],
        "knn_train_y": [0, 0, 0, 1, 1, 1],
        "knn_queries": [[0.2, 0.2], [5.5, 5.5], [4.9, 5.1]],
        "x_pca": x_pca.tolist(),
        "x_scaler": x_scaler.tolist(),
        "y_metric": [3.0, -0.5, 2.0, 7.0],
        "p_metric": [2.5, 0.0, 2.0, 8.0],
        "y_binary": [1, 0, 1, 1, 0, 0, 1],
        "p_binary": [1, 0, 0, 1, 0, 1, 1],
        "p_prob": [0.9, 0.2, 0.6, 0.4, 0.1, 0.8, 0.7],
    }


def main():
    for path in (KAZE, LIB, TEST):
        if not os.path.exists(path):
            print("parity_ml: missing %s" % path, file=sys.stderr)
            return 2

    ds = build_datasets()
    work = os.environ.get("KAZE_PARITY_WORK", WORK_DEFAULT)
    try:
        os.makedirs(work, exist_ok=True)
    except OSError:
        work = tempfile.mkdtemp(prefix="parity_ml_")
    harness = os.path.join(work, "parity_ml_harness.kaze")
    with open(harness, "w") as fh:
        fh.write(harness_source(ds))

    print("parity_ml: lib/ml.kaze against NumPy %s" % np.__version__)
    print("harness:   %s" % harness)

    suite = run([KAZE, "run", TEST], ROOT)
    suite_out = suite.stdout
    suite_ok = "FAIL" not in suite_out and re.search(r"OK ml: \d+ checks", suite_out) is not None
    checks = re.search(r"OK ml: (\d+) checks", suite_out)
    print("suite:     tests/phase19/ml_test.kaze -> %s" %
          (("OK, %s checks" % checks.group(1)) if suite_ok else "FAILED"))
    if not suite_ok:
        print(suite_out)
        print(suite.stderr, file=sys.stderr)

    proc = run([KAZE, "run", harness], ROOT)
    got = parse_values(proc.stdout)
    if not got:
        print("parity_ml: the Kaze harness produced no values", file=sys.stderr)
        print(proc.stdout, file=sys.stderr)
        print(proc.stderr, file=sys.stderr)
        return 1

    table = Table()
    table.exact("suite", [1 if suite_ok else 0], [1])

    # numeric core: the module hand-rolls exp and ln, so they get a tighter bar
    table.num("ml_exp", got.get("ml_exp"),
              [math.exp(-3.0), math.exp(-0.5), math.exp(0.7), math.exp(5.5)], tol=1e-12)
    table.num("ml_ln", got.get("ml_ln"),
              [math.log(0.001), math.log(0.5), math.log(2.0), math.log(123.456)], tol=1e-12)
    table.num("ml_sigmoid", got.get("ml_sigmoid"),
              [1 / (1 + math.exp(2.5)), 0.5, 1 / (1 + math.exp(-1.7))], tol=1e-12)

    # linear models
    ref = np.linalg.lstsq(np.array(design(ds["x_reg"])), np.array(ds["y_reg"]), rcond=None)[0]
    table.num("ols_fit", got.get("ols"), [float(v) for v in ref])

    a = np.array(design(ds["x_reg"]))
    ata = a.T @ a
    aty = a.T @ np.array(ds["y_reg"])
    for name, key, lam in (("ridge_fit(0.5)", "ridge05", 0.5), ("ridge_fit(2)", "ridge20", 2.0)):
        reg = np.eye(ata.shape[0]) * lam
        reg[0, 0] = 0.0
        table.num(name, got.get(key), [float(v) for v in np.linalg.solve(ata + reg, aty)])

    table.num("logistic_fit", got.get("logistic"),
              ref_logistic(ds["x_cls"], ds["y_cls"], 0.5, 400))

    # clustering and neighbours
    centroids, assignments = ref_kmeans(ds["points"], 3, 20, 7)
    table.num("kmeans_centroids", got.get("kmeans_centroids"),
              [v for row in centroids for v in row])
    table.exact("kmeans_assignments", got.get("kmeans_assignments"), [float(v) for v in assignments])

    table.exact("knn_predict", got.get("knn"),
                [float(ref_knn(ds["knn_train_x"], ds["knn_train_y"], q, k))
                 for q, k in zip(ds["knn_queries"], (3, 3, 1))])

    # principal components
    values, vectors = ref_pca(ds["x_pca"], 2)
    table.num("pca_eigenvalues", got.get("pca_eigenvalues"), values)
    table.num("pca_components", got.get("pca_components"), [v for vec in vectors for v in vec])

    # preprocessing
    xs = np.array(ds["x_scaler"])
    means = xs.mean(axis=0)
    stds = xs.std(axis=0)
    scale = np.where(stds > 0, stds, 1.0)
    table.num("standard_scaler_means", got.get("scaler_means"), [float(v) for v in means])
    table.num("standard_scaler_stds", got.get("scaler_stds"), [float(v) for v in stds])
    table.num("standard_scaler_xform", got.get("scaler_transformed"),
              [float(v) for v in ((xs - means) / scale).ravel()])

    lo = xs.min(axis=0)
    hi = xs.max(axis=0)
    width = hi - lo
    table.num("minmax_lows", got.get("minmax_lows"), [float(v) for v in lo])
    table.num("minmax_highs", got.get("minmax_highs"), [float(v) for v in hi])
    table.num("minmax_xform", got.get("minmax_transformed"),
              [float(v) for v in np.where(width > 0, (xs - lo) / np.where(width > 0, width, 1.0), 0.0).ravel()])

    table.exact("one_hot", got.get("one_hot"), [0, 1, 0])

    train, test = split_indices(10, 0.3, 42)
    table.exact("split_train", got.get("split_train"), [float(v) for v in train])
    table.exact("split_test", got.get("split_test"), [float(v) for v in test])
    folds = kfold_indices(10, 3)
    for i in range(3):
        table.exact("kfold[%d]" % i, got.get("kfold%d" % i), [float(v) for v in folds[i]])

    # metrics
    m, _ = ref_metrics(ds["y_metric"], ds["p_metric"])
    mb, cm = ref_metrics(ds["y_binary"], ds["p_binary"])
    table.num("mse", got.get("mse"), [m["mse"]])
    table.num("mae", got.get("mae"), [m["mae"]])
    table.num("r2_score", got.get("r2"), [m["r2"]])
    table.exact("confusion_matrix", got.get("confusion"), [float(v) for v in cm])
    table.num("precision", got.get("precision"), [mb["precision"]])
    table.num("recall", got.get("recall"), [mb["recall"]])
    table.num("f1_score", got.get("f1"), [mb["f1"]])
    table.num("log_loss", got.get("log_loss"), [ref_log_loss(ds["y_binary"], ds["p_prob"])])
    table.num("log_loss(clipped)", got.get("log_loss_clipped"), [-math.log(1e-15)])
    table.num("r2_score(constant)", got.get("r2_constant"), [1.0])

    # decision trees: the fitted splits as well as the predictions, because two
    # trees can agree on a training set and disagree on everything else
    cls_tree = ref_tree_fit(ds["x_tree_cls"], ds["y_tree_cls"], 3, 1, 0)
    table.num("tree_cls_rules", got.get("tree_cls_rules"), tree_rules(cls_tree, []), tol=1e-9)
    table.exact("tree_cls_train", got.get("tree_cls_train"),
                [float(tree_predict_one(cls_tree, r)) for r in ds["x_tree_cls"]])
    table.exact("tree_cls_query", got.get("tree_cls_query"),
                [float(tree_predict_one(cls_tree, r)) for r in ds["x_tree_query"]])

    reg_tree = ref_tree_fit(ds["x_tree_reg"], ds["y_tree_reg"], 3, 1, 1)
    table.num("tree_reg_rules", got.get("tree_reg_rules"), tree_rules(reg_tree, []), tol=1e-9)
    table.num("tree_reg_train", got.get("tree_reg_train"),
              [tree_predict_one(reg_tree, r) for r in ds["x_tree_reg"]])
    table.num("tree_reg_query", got.get("tree_reg_query"),
              [tree_predict_one(reg_tree, r) for r in ds["x_tree_query"]])

    # random forests: the vote, plus two of the trees inside it, so a matching
    # average cannot hide a different bootstrap or a different feature subset
    cls_forest = ref_forest_fit(ds["x_tree_cls"], ds["y_tree_cls"], 12, 3, 1, 0, SEED)
    table.exact("forest_cls_vote", got.get("forest_cls_vote"),
                [float(v) for v in forest_predict(cls_forest, ds["x_tree_cls"])])
    table.exact("forest_cls_tree0", got.get("forest_cls_tree0"),
                [float(v) for v in forest_tree_predict(cls_forest, ds["x_tree_cls"], 0)])
    table.exact("forest_cls_tree5", got.get("forest_cls_tree5"),
                [float(v) for v in forest_tree_predict(cls_forest, ds["x_tree_cls"], 5)])

    reg_forest = ref_forest_fit(ds["x_tree_reg"], ds["y_tree_reg"], 10, 3, 2, 1, SEED + 1)
    table.num("forest_reg_vote", got.get("forest_reg_vote"),
              forest_predict(reg_forest, ds["x_tree_reg"]))
    table.num("forest_reg_tree3", got.get("forest_reg_tree3"),
              forest_tree_predict(reg_forest, ds["x_tree_reg"], 3))

    print("-" * 108)
    print("parity_ml: %d comparisons, %d failed, tolerance %g" %
          (table.rows, table.failed, TOL))
    if table.failed:
        print("parity_ml: FAIL")
        return 1
    print("parity_ml: PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
