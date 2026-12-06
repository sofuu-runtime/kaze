#!/usr/bin/env python3
"""parity_prep.py -- Plan 23 raw-CSV preparation parity.

The Kaze side runs tests/phase23/prepare_cli.kaze on a generated raw file with
quoted labels, CRLF, a shuffled column order and a zero-variance feature. This
script independently:

  * checks the exact 75/25 stratified class counts,
  * reconstructs every output row from the returned train-fit (mean, pstdev),
  * proves the train and test rows are disjoint and cover the raw file once,
  * recomputes population mean/pstdev over the train rows and compares them
    with the values the Kaze engine returned,
  * checks the normalized columns have mean 0 and pstdev 1, and that the test
    split used the train statistics,
  * runs the same seed twice and requires byte-identical artifacts,
  * checks that no atomic-write temporary file survived.

Usage: python3 scripts/phase23/parity_prep.py [path/to/kaze]
"""

import csv
import math
import os
import shutil
import statistics
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
KAZE = sys.argv[1] if len(sys.argv) > 1 else os.path.join(ROOT, "bin", "kaze")
PROGRAM = os.path.join(ROOT, "tests", "phase23", "prepare_cli.kaze")

LABELS = ["setosa", "versicolor", "virginica"]
FEATURES = ["sepal_length", "petal_width", "sepal_width", "petal_length", "const_col"]
HEADER = ["sl", "sw", "pl", "pw", "const", "label"]
CLASSES = 3
PER_CLASS = 12
TEST_FRACTION = 0.25

failures = []


def check(ok, message):
    if not ok:
        failures.append(message)
        print("FAIL " + message)


def near(a, b, tol=2e-6):
    return abs(a - b) <= tol


def make_raw(path):
    rows = []
    with open(path, "w", newline="") as fh:
        writer = csv.writer(fh, lineterminator="\r\n", quoting=csv.QUOTE_ALL)
        writer.writerow(["petal_width", "species", "sepal_length", "sepal_width",
                         "petal_length", "const_col"])
        for c, label in enumerate(LABELS):
            for r in range(PER_CLASS):
                row = {
                    "sepal_length": round(5.0 + 1.3 * c + 0.11 * r, 4),
                    "petal_width": round(0.2 + 0.7 * c + 0.013 * r, 4),
                    "sepal_width": round(3.0 + 0.5 * c + 0.07 * r, 4),
                    "petal_length": round(1.4 + 1.9 * c + 0.17 * r, 4),
                    "const_col": 7.0,
                }
                writer.writerow([
                    row["petal_width"], label, row["sepal_length"],
                    row["sepal_width"], row["petal_length"], row["const_col"],
                ])
                rows.append((row, c, label))
    return rows


def run_prepare(raw, train, test, stats, outdir):
    # A leading space defeats the CLI's file-vs-string resolver, which would
    # otherwise substitute an existing path's contents for the path. The
    # program trims every argument before using it.
    cmd = [KAZE, "run", PROGRAM,
           "--arg", "input_path= " + raw,
           "--arg", "train_path= " + train,
           "--arg", "test_path= " + test,
           "--arg", "stats_path= " + stats]
    proc = subprocess.run(cmd, cwd=outdir, capture_output=True, text=True)
    if proc.returncode != 0:
        print(proc.stdout)
        print(proc.stderr)
    return proc


def read_stats(path):
    data = {"means": [], "stds": []}
    with open(path) as fh:
        for line in fh:
            key, _, value = line.strip().partition("=")
            if key in ("train", "test", "classes"):
                data[key] = int(value)
            elif key == "mean":
                data["means"].append(float(value))
            elif key == "sd":
                data["stds"].append(float(value))
    return data


def read_output(path):
    with open(path, newline="") as fh:
        rows = list(csv.reader(fh))
    return rows[0], rows[1:]


def main():
    if not os.path.exists(KAZE):
        print("parity_prep: no compiler at %s" % KAZE)
        return 2
    work = tempfile.mkdtemp(prefix="kaze-plan23-parity.")
    try:
        raw = os.path.join(work, "raw.csv")
        source_rows = make_raw(raw)

        train = os.path.join(work, "out", "train.csv")
        test = os.path.join(work, "out", "test.csv")
        stats = os.path.join(work, "out", "stats.txt")
        proc = run_prepare(raw, train, test, stats, work)
        check(proc.returncode == 0, "prepare_cli exits 0")
        if not os.path.exists(stats):
            print("parity_prep: no stats file; stdout follows")
            print(proc.stdout)
            return 1

        info = read_stats(stats)
        expected_train = CLASSES * PER_CLASS - CLASSES * int(PER_CLASS * TEST_FRACTION)
        check(info.get("train") == expected_train,
              "train rows %d == %d" % (info.get("train", -1), expected_train))
        check(info.get("test") == CLASSES * int(PER_CLASS * TEST_FRACTION),
              "test rows %d == %d" % (info.get("test", -1),
                                      CLASSES * int(PER_CLASS * TEST_FRACTION)))
        check(info.get("classes") == CLASSES, "classes == 3")
        check(len(info["means"]) == len(FEATURES), "one mean per feature")
        check(len(info["stds"]) == len(FEATURES), "one sd per feature")
        check(near(info["stds"][4], 1.0, 1e-9), "zero-variance column has sd 1")

        train_header, train_rows = read_output(train)
        test_header, test_rows = read_output(test)
        check(train_header == HEADER, "train header is header_out")
        check(test_header == HEADER, "test header is header_out")

        class_count = {c: 0 for c in range(CLASSES)}
        used = set()
        matched_raw = []

        def resolve(rows, split):
            for r in rows:
                values = [float(x) for x in r[:5]]
                label = int(r[5])
                cls = label
                class_count[cls] += 1
                rawv = [values[j] * info["stds"][j] + info["means"][j]
                        for j in range(len(FEATURES))]
                best = None
                best_err = 1e9
                for idx, (row, rc, _label) in enumerate(source_rows):
                    err = max(abs(rawv[j] - row[FEATURES[j]])
                              for j in range(len(FEATURES)))
                    if err < best_err:
                        best_err = err
                        best = idx
                check(best_err <= 1e-5,
                      "%s row resolves to a raw row (err %.2e)" % (split, best_err))
                if best is None or best_err > 1e-5:
                    continue
                row, rc, _label = source_rows[best]
                check(rc == cls, "%s label matches the source class" % split)
                check(best not in used, "%s source row %d used once" % (split, best))
                used.add(best)
                matched_raw.append((split, best, row, values, cls))

        resolve(train_rows, "train")
        resolve(test_rows, "test")
        check(len(used) == len(source_rows),
              "the split covers every raw row exactly once (%d/%d)"
              % (len(used), len(source_rows)))
        for c in range(CLASSES):
            want_train = PER_CLASS - int(PER_CLASS * TEST_FRACTION)
            check(sum(1 for r in train_rows if int(r[5]) == c) == want_train,
                  "train class %d has %d rows" % (c, want_train))
            check(sum(1 for r in test_rows if int(r[5]) == c)
                  == int(PER_CLASS * TEST_FRACTION),
                  "test class %d has %d rows" % (c, int(PER_CLASS * TEST_FRACTION)))

        # The returned statistics must be the population statistics of the raw
        # train rows, not of the full file and not of the normalized output.
        train_matches = [m for m in matched_raw if m[0] == "train"]
        for j, name in enumerate(FEATURES):
            vals = [m[2][name] for m in train_matches]
            mu = statistics.fmean(vals)
            sd = statistics.pstdev(vals)
            if sd == 0:
                sd = 1.0
            check(near(info["means"][j], mu, 1e-6),
                  "train mean[%s] %.9f == %.9f" % (name, info["means"][j], mu))
            check(near(info["stds"][j], sd, 1e-6),
                  "train pstdev[%s] %.9f == %.9f" % (name, info["stds"][j], sd))

        # Normalized train columns have mean 0 / pstdev 1. The output is rounded
        # to six decimals, hence the slightly looser tolerance.
        for j, name in enumerate(FEATURES):
            vals = [float(r[j]) for r in train_rows]
            check(near(statistics.fmean(vals), 0.0, 2e-6),
                  "normalized train mean[%s] is zero" % name)
            if name != "const_col":
                check(near(statistics.pstdev(vals), 1.0, 2e-6),
                      "normalized train pstdev[%s] is one" % name)

        # A test row must be normalized with the train statistics. Reconstructing
        # and matching above already proves it; this checks the direction both ways.
        for split, idx, row, values, cls in matched_raw:
            for j in range(len(FEATURES)):
                want = (row[FEATURES[j]] - info["means"][j]) / info["stds"][j]
                check(near(values[j], want, 2e-6),
                      "%s normalized [%d] value" % (split, j))

        # Determinism: the same seed rewrites byte-identical artifacts.
        train2 = os.path.join(work, "again", "train.csv")
        test2 = os.path.join(work, "again", "test.csv")
        stats2 = os.path.join(work, "again", "stats.txt")
        proc2 = run_prepare(raw, train2, test2, stats2, work)
        check(proc2.returncode == 0, "the repeated prepare exits 0")
        if proc2.returncode == 0:
            check(open(train, "rb").read() == open(train2, "rb").read(),
                  "same seed gives identical train bytes")
            check(open(test, "rb").read() == open(test2, "rb").read(),
                  "same seed gives identical test bytes")
            check(open(stats, "rb").read() == open(stats2, "rb").read(),
                  "same seed gives identical stats")

        # No atomic-write temporary may survive a successful rename.
        stray = []
        for base in (os.path.dirname(train), os.path.dirname(train2)):
            for name in os.listdir(base):
                if ".tmp." in name or name.endswith(".tmp"):
                    stray.append(os.path.join(base, name))
        check(not stray, "no temporary artifacts remain: %s" % stray)

        if failures:
            print("parity_prep: %d failure(s)" % len(failures))
            return 1
        print("parity_prep: PASS (%d rows, %d checks per split, %.0f%% test)"
              % (len(source_rows), PER_CLASS, TEST_FRACTION * 100))
        return 0
    finally:
        shutil.rmtree(work, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
