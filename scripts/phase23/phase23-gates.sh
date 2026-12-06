#!/usr/bin/env bash
# phase23-gates.sh -- Plan 23 file I/O, numeric text and raw-CSV preparation.
#
#   bash scripts/phase23/phase23-gates.sh
#
# Gates
#   1. std/fs needs `memory`; a direct builtin without it is E_CAP_UNDECLARED
#   2. the fs suite is identical on the C99 and QBE native backends
#   3. the fs suite is clean under ASan/UBSan and leaves no atomic temp file
#   4. text_is_num / text_parse_num / text_to_num / text_fixed on both backends
#   5. named-column streaming + scaler + one-shot preparation (C99 engine)
#   6. independent Python parity for split, train-only stats and normalization
#   7. a lone `kaze` binary with no dist/ and no checkout resolves std/fs and
#      std/data and prepares a raw CSV
#   8. dist/kaze_embedded_rt.h carries the new runtime unit and module
set -u
cd "$(dirname "$0")/../.." || exit 2
ROOT=$(pwd)
CC=${CC:-cc}
WORK=$(mktemp -d "${TMPDIR:-/tmp}/kaze-phase23.XXXXXX") || exit 2
trap 'rm -rf "$WORK"' EXIT
PASS=0
FAIL=0

run() {
    name=$1
    shift
    printf '%-42s ' "$name"
    if out=$("$@" 2>&1); then
        printf 'PASS  %s\n' "$(printf '%s' "$out" | tail -1 | cut -c1-72)"
        PASS=$((PASS + 1))
    else
        printf 'FAIL\n'
        printf '%s\n' "$out" | tail -8 | sed 's/^/    /'
        FAIL=$((FAIL + 1))
    fi
}

# ---- 1. capability ---------------------------------------------------------
if "$ROOT/bin/kaze" check /dev/stdin >"$WORK/cap.out" 2>&1 <<'EOF'
needs log

action main() -> num:
    let x = file_read("/etc/hosts")
    return 0
EOF
then
    echo "a direct file_read was accepted without needs: memory" >>"$WORK/cap.out"
fi
if grep -q 'E_CAP_UNDECLARED' "$WORK/cap.out"; then
    run 'std/fs capability (needs memory)' true
else
    run 'std/fs capability (needs memory)' false
fi

# ---- 2. fs suite on both backends -----------------------------------------
run 'fs suite (c99)' bash -c "cd '$WORK' && '$ROOT/bin/kaze' run '$ROOT/tests/stdlib/fs_test.kaze'"

if [ ! -x "$ROOT/bin/kaze-native" ]; then
    bash scripts/build-native.sh >"$WORK/native-build.log" 2>&1 || true
fi
if [ -x "$ROOT/bin/kaze-native" ]; then
    run 'fs suite (qbe native)' bash -c "cd '$WORK' && '$ROOT/bin/kaze' run --backend=native '$ROOT/tests/stdlib/fs_test.kaze'"
else
    run 'fs suite (qbe native)' false
fi

# ---- 3. sanitizer + temp-file hygiene -------------------------------------
if "$ROOT/bin/kaze" emit-c "$ROOT/tests/stdlib/fs_test.kaze" >"$WORK/fs.c" 2>"$WORK/fs.emit.err" &&
   "$CC" -std=c99 -g -fsanitize=address,undefined -fno-omit-frame-pointer \
       -I "$ROOT/dist" "$WORK/fs.c" "$ROOT/dist/kaze_rt.c" "$ROOT/dist/kaze_fs.c" \
       -lm -o "$WORK/fs.asan" 2>"$WORK/fs.cc.err"; then
    leakopt=detect_leaks=1
    case $(uname -s) in Darwin) leakopt=detect_leaks=0 ;; esac
    if (cd "$WORK" && ASAN_OPTIONS="$leakopt" ./fs.asan >"$WORK/fs.asan.out" 2>&1); then
        if find /tmp/kaze_fs_suite -name '*.tmp.*' -print -quit 2>/dev/null | grep -q .; then
            printf '%-42s FAIL\n    an atomic-write temp file survived\n' 'fs ASan/UBSan + temp hygiene'
            FAIL=$((FAIL + 1))
        else
            printf '%-42s PASS  %s\n' 'fs ASan/UBSan + temp hygiene' "$(tail -1 "$WORK/fs.asan.out")"
            PASS=$((PASS + 1))
        fi
    else
        printf '%-42s FAIL\n' 'fs ASan/UBSan + temp hygiene'
        tail -5 "$WORK/fs.asan.out" | sed 's/^/    /'
        FAIL=$((FAIL + 1))
    fi
else
    printf '%-42s FAIL\n' 'fs ASan/UBSan + temp hygiene'
    tail -5 "$WORK/fs.cc.err" "$WORK/fs.emit.err" 2>/dev/null | sed 's/^/    /'
    FAIL=$((FAIL + 1))
fi

# ---- 4. text helpers -------------------------------------------------------
run 'numeric text (c99)' bash -c "cd '$WORK' && '$ROOT/bin/kaze' run '$ROOT/tests/stdlib/text_num_test.kaze'"
if [ -x "$ROOT/bin/kaze-native" ]; then
    run 'numeric text (qbe native)' bash -c "cd '$WORK' && '$ROOT/bin/kaze' run --backend=native '$ROOT/tests/stdlib/text_num_test.kaze'"
else
    run 'numeric text (qbe native)' false
fi

# ---- 5. dataset streaming + preparation -----------------------------------
run 'categorical CSV prep (c99)' bash -c "cd '$WORK' && '$ROOT/bin/kaze' run '$ROOT/tests/phase23/csv_prepare_test.kaze'"

# ---- 6. independent parity -------------------------------------------------
run 'raw-CSV prep parity (python)' python3 "$ROOT/scripts/phase23/parity_prep.py" "$ROOT/bin/kaze"

# ---- 7. lone binary --------------------------------------------------------
iso="$WORK/lone"
mkdir -p "$iso"
cp "$ROOT/bin/kaze" "$iso/kaze"
cp "$ROOT/tests/phase23/prepare_cli.kaze" "$iso/prepare.kaze"
python3 - "$iso/raw.csv" <<'PY'
import csv, sys
with open(sys.argv[1], "w", newline="") as fh:
    w = csv.writer(fh, lineterminator="\r\n", quoting=csv.QUOTE_ALL)
    w.writerow(["petal_width", "species", "sepal_length", "sepal_width", "petal_length", "const_col"])
    for c, name in enumerate(["setosa", "versicolor", "virginica"]):
        for r in range(6):
            w.writerow([round(0.2 + 0.7*c + 0.013*r, 4), name,
                        round(5.0 + 1.3*c + 0.11*r, 4), round(3.0 + 0.5*c + 0.07*r, 4),
                        round(1.4 + 1.9*c + 0.17*r, 4), 7.0])
PY
if (cd "$iso" && env -i PATH=/usr/bin:/bin HOME="$iso" TMPDIR="$iso" \
        ./kaze run prepare.kaze \
        --arg "input_path= $iso/raw.csv" \
        --arg "train_path= $iso/out/train.csv" \
        --arg "test_path= $iso/out/test.csv" \
        --arg "stats_path= $iso/out/stats.txt" >"$WORK/lone.out" 2>&1); then
    if [ -s "$iso/out/train.csv" ] && [ -s "$iso/out/test.csv" ] && [ -s "$iso/out/stats.txt" ] &&
       ! find "$iso/out" -name '*.tmp.*' -print -quit 2>/dev/null | grep -q .; then
        printf '%-42s PASS  train=%s test=%s\n' 'lone binary (no dist, no python)' \
            "$(($(wc -l < "$iso/out/train.csv") - 1))" "$(($(wc -l < "$iso/out/test.csv") - 1))"
        PASS=$((PASS + 1))
    else
        printf '%-42s FAIL\n    prepared artifacts are missing\n' 'lone binary (no dist, no python)'
        FAIL=$((FAIL + 1))
    fi
else
    printf '%-42s FAIL\n' 'lone binary (no dist, no python)'
    tail -8 "$WORK/lone.out" | sed 's/^/    /'
    FAIL=$((FAIL + 1))
fi

# ---- 8. external Iris end-to-end ------------------------------------------
# The plan's acceptance test: raw CSV -> prepared splits -> trained model ->
# held-out evaluation, all from a lone binary with no checkout and no Python.
# The project is external, so the gate says SKIP when it is not on this host.
IRIS=${IRIS_PROJECT:-/Users/priyanshuboruah/test-nn-kaze}
if [ -f "$IRIS/prepare_iris.kaze" ] && [ -f "$IRIS/iris_train.kaze" ] &&
   [ -f "$IRIS/evaluate.kaze" ] && [ -f "$IRIS/examples/iris_nn/iris_raw.csv" ]; then
    e2e="$WORK/iris_e2e"
    mkdir -p "$e2e/examples/iris_nn"
    cp "$IRIS/prepare_iris.kaze" "$IRIS/iris_train.kaze" "$IRIS/evaluate.kaze" "$e2e/"
    cp "$IRIS/examples/iris_nn/iris_raw.csv" "$e2e/examples/iris_nn/"
    cp "$ROOT/bin/kaze" "$e2e/kaze"
    if (cd "$e2e" &&
        env -i PATH=/usr/bin:/bin HOME="$e2e" TMPDIR="$e2e" ./kaze run prepare_iris.kaze >"$WORK/e2e_prep.log" 2>&1 &&
        env -i PATH=/usr/bin:/bin HOME="$e2e" TMPDIR="$e2e" ./kaze run iris_train.kaze >"$WORK/e2e_train.log" 2>&1 &&
        env -i PATH=/usr/bin:/bin HOME="$e2e" TMPDIR="$e2e" ./kaze run evaluate.kaze >"$WORK/e2e_eval.log" 2>&1); then
        loss=$(sed -n 's/.*last=\([0-9.eE+-]*\).*/\1/p' "$WORK/e2e_train.log" | tail -1)
        acc=$(sed -n 's/.*accuracy=\([0-9.eE+-]*\).*/\1/p' "$WORK/e2e_eval.log" | tail -1)
        if python3 -c 'import sys; sys.exit(0 if float(sys.argv[1]) < 0.05 and float(sys.argv[2]) >= 90.0 else 1)' "$loss" "$acc"; then
            printf '%-42s PASS  loss=%s accuracy=%s\n' 'iris E2E (lone, raw->train->eval)' "$loss" "$acc"
            PASS=$((PASS + 1))
        else
            printf '%-42s FAIL\n    loss=%s accuracy=%s (need loss < 0.05, accuracy >= 90)\n' \
                'iris E2E (lone, raw->train->eval)' "$loss" "$acc"
            FAIL=$((FAIL + 1))
        fi
    else
        printf '%-42s FAIL\n' 'iris E2E (lone, raw->train->eval)'
        tail -6 "$WORK/e2e_prep.log" "$WORK/e2e_train.log" "$WORK/e2e_eval.log" 2>/dev/null | sed 's/^/    /'
        FAIL=$((FAIL + 1))
    fi
else
    printf '%-42s SKIP  (%s not present)\n' 'iris E2E (lone, raw->train->eval)' "$IRIS"
fi

# ---- 9. packaging ----------------------------------------------------------
if grep -q 'kaze_fs.c' "$ROOT/dist/kaze_embedded_rt.h" &&
   grep -q 'fs.kaze' "$ROOT/dist/kaze_embedded_rt.h"; then
    run 'embedded runtime carries fs' true
else
    run 'embedded runtime carries fs' false
fi

echo
echo "phase23: $PASS passed, $FAIL failed"
[ "$FAIL" -eq 0 ]
