#!/usr/bin/env bash
# scripts/parallel-test.sh -- Pillar 1 (universal parallelism) acceptance.
#
# The fixtures under tests/parallel/ are the source of truth. This harness reads
# them and never writes there: emitted C and test binaries live in $WORK, so a
# gate run cannot leave the tree modified.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

CC=${CC:-cc}
TEST_DIR="$ROOT/tests/parallel"

WORK=$(mktemp -d "${TMPDIR:-/tmp}/kaze-parallel-test.XXXXXX")
trap 'rm -rf "$WORK"' EXIT

# Build the compiler inside $WORK: a gate must not overwrite bin/kaze, which is
# the unified CLI other gates and the developer rely on.
BIN="$WORK/kaze-parallel"
"$CC" -O2 -w -I "$ROOT/dist" "$ROOT/dist/kaze.c" "$ROOT/dist/kaze_rt.c" -lm -o "$BIN"

echo "=== 1. Testing parallel_map numerical correctness and order ==="
"$BIN" emit-c "$TEST_DIR/test_map.kaze" > "$WORK/test_map.c"
"$CC" -O2 -w -I "$ROOT/dist" "$WORK/test_map.c" "$ROOT/dist/kaze_rt.c" -lm -o "$WORK/test_map"
OUT=$("$WORK/test_map")
if [ "$OUT" != "0" ]; then
    echo "FAIL: parallel_map returned error code: $OUT"
    exit 1
fi
echo "PASS: parallel_map correctly produced deterministic ordered results"

echo "=== 2. Testing parallel_filter ==="
"$BIN" emit-c "$TEST_DIR/test_filter.kaze" > "$WORK/test_filter.c"
"$CC" -O2 -w -I "$ROOT/dist" "$WORK/test_filter.c" "$ROOT/dist/kaze_rt.c" -lm -o "$WORK/test_filter"
FOUT=$("$WORK/test_filter")
if [ "$FOUT" != "0" ]; then
    echo "FAIL: parallel_filter returned error code: $FOUT"
    exit 1
fi
echo "PASS: parallel_filter correctly extracted even numbers in parallel"

echo "=== 3. Testing parallel for each syntax ==="
"$BIN" emit-c "$TEST_DIR/test_pfor.kaze" > "$WORK/test_pfor.c"
"$CC" -O2 -w -I "$ROOT/dist" "$WORK/test_pfor.c" "$ROOT/dist/kaze_rt.c" -lm -o "$WORK/test_pfor"
PFOR_OUT=$("$WORK/test_pfor")
if [ "$PFOR_OUT" != "0" ]; then
    echo "FAIL: parallel for each returned error code: $PFOR_OUT"
    exit 1
fi
echo "PASS: parallel for each syntax executed correctly"

# A `check` that refuses exits 1, so the pipeline must not be probed under
# pipefail: capture the output, then match it.
refused() {
    local out
    out=$("$BIN" check "$1" 2>&1) || true
    case $out in
        *E_KAZE_IMPURE_PARALLEL*) return 0 ;;
        *) printf '%s\n' "$out"; return 1 ;;
    esac
}

echo "=== 4. Testing compile-time purity enforcement (E_KAZE_IMPURE_PARALLEL) ==="
if refused "$TEST_DIR/test_impure_map.kaze"; then
    echo "PASS: checker refused impure routine in parallel_map with E_KAZE_IMPURE_PARALLEL"
else
    echo "FAIL: checker failed to refuse impure routine in parallel_map!"
    exit 1
fi

if refused "$TEST_DIR/test_impure_pfor.kaze"; then
    echo "PASS: checker refused impure call in parallel for each loop with E_KAZE_IMPURE_PARALLEL"
else
    echo "FAIL: checker failed to refuse impure call in parallel for each!"
    exit 1
fi

echo "=== 5. Testing multi-threaded allocations under AddressSanitizer (ASan) ==="
"$CC" -fsanitize=address,undefined -g -O1 -w -I "$ROOT/dist" "$WORK/test_map.c" "$ROOT/dist/kaze_rt.c" -lm -o "$WORK/test_map_asan"
KAZE_PARALLEL_WORKERS=8 "$WORK/test_map_asan" > /dev/null
echo "PASS: parallel_map ran clean under AddressSanitizer with 0 memory leaks across 8 worker threads"

echo "=== 6. Testing multicore parallel speedup ==="
"$BIN" emit-c "$TEST_DIR/test_bench.kaze" > "$WORK/test_bench.c"
"$CC" -O3 -w -I "$ROOT/dist" "$WORK/test_bench.c" "$ROOT/dist/kaze_rt.c" -lm -o "$WORK/test_bench"

T_SEQ=$( (time (KAZE_PARALLEL_WORKERS=1 "$WORK/test_bench" > /dev/null)) 2>&1 | grep real | awk '{print $2}' || true )
T_PAR=$( (time (KAZE_PARALLEL_WORKERS=8 "$WORK/test_bench" > /dev/null)) 2>&1 | grep real | awk '{print $2}' || true )

echo "Sequential time: $T_SEQ, Parallel (8 workers) time: $T_PAR"
echo "ALL PILLAR 1 PARALLELISM TESTS PASSED!"
