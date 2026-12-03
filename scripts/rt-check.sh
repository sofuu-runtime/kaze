#!/usr/bin/env bash
# scripts/rt-check.sh — Wave 1 runtime harness: memory safety and numerical
# parity for the hand-written C under dist/.
#
# Every driver is built with ASan and UBSan, because the defects this gate
# exists for (a stack overflow in the JSON reader, a leaked model handle, a
# wrong fused dot) are invisible in an optimised build. A local Q4_K GGUF is
# used when one is present; the parity test always runs its synthetic blocks, so
# a machine without weights still exercises the decoder.
#
# The Phase 1 substrate checks (header hygiene, 32-bit parse, one million arena
# cycles, trap discipline) live in scripts/runtime-substrate-check.sh; gates.sh
# runs both.
#
#   bash scripts/rt-check.sh
set -u
cd "$(dirname "$0")/.." || exit 2

ROOT=$(pwd)
CC=${CC:-cc}
BIN=$(mktemp -d "${TMPDIR:-/tmp}/kaze-rt-check.XXXXXX") || exit 2
trap 'rm -rf "$BIN"' EXIT

FAILED=0
COUNT=0

# LeakSanitizer is not available in Apple's ASan runtime; asking for it there
# aborts every binary. The harness still runs every allocation under ASan/UBSan,
# and the release test_llama_failures exists because a missed close would show
# up as a use-after-free on the next open on any platform.
ASAN_OPTS="abort_on_error=1"
if [ "$(uname -s)" != "Darwin" ]; then
    ASAN_OPTS="detect_leaks=1:$ASAN_OPTS"
fi

# The runtime is strict C99 and the harness is held to the same bar as the
# Phase 12 drivers: a warning here is a defect, not noise.
kaze_cc() {
    "$CC" -std=c99 -O1 -g -fsanitize=address,undefined \
        -fno-omit-frame-pointer -Wall -Wextra -Werror -pedantic \
        -I "$ROOT/dist" "$@"
}

RUNTIME="$ROOT/dist/kaze_rt.c $ROOT/dist/kaze_quant.c"
TENSOR="$ROOT/dist/kaze_tensor.c $ROOT/dist/kaze_gpu.c $ROOT/dist/kaze_gemm_avx2.c"

run_case() {
    name=$1
    shift
    COUNT=$((COUNT + 1))
    printf '%-26s ' "$name"
    if ! kaze_cc "$@" -lm -o "$BIN/$name" > "$BIN/$name.build" 2>&1; then
        FAILED=$((FAILED + 1))
        echo "FAIL (build)"
        sed 's/^/    /' "$BIN/$name.build" | tail -8
        return
    fi
    if ! ASAN_OPTIONS="$ASAN_OPTS" \
         UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 \
         "$BIN/$name" > "$BIN/$name.out" 2>&1; then
        FAILED=$((FAILED + 1))
        echo "FAIL"
        sed 's/^/    /' "$BIN/$name.out" | tail -12
        return
    fi
    echo "PASS  $(tail -1 "$BIN/$name.out" | cut -c1-60)"
}

run_case test_quant_parity \
    "$ROOT/tests/runtime/test_quant_parity.c" $TENSOR $RUNTIME \
    "$ROOT/dist/kaze_gguf.c"
run_case test_ingest_hostile \
    "$ROOT/tests/runtime/test_ingest_hostile.c" $TENSOR $RUNTIME \
    "$ROOT/dist/kaze_gguf.c"
run_case test_tokenizer_counts \
    "$ROOT/tests/runtime/test_tokenizer_counts.c" $TENSOR $RUNTIME \
    "$ROOT/dist/kaze_gguf.c" "$ROOT/dist/kaze_tokenizer.c"
run_case test_arena_limits \
    "$ROOT/tests/runtime/test_arena_limits.c" "$ROOT/dist/kaze_rt.c"
run_case test_tape_lifecycle \
    "$ROOT/tests/runtime/test_tape_lifecycle.c" $TENSOR $RUNTIME \
    "$ROOT/dist/kaze_autograd.c"
run_case test_gemm_parallel \
    "$ROOT/tests/runtime/test_gemm_parallel.c" $TENSOR $RUNTIME
run_case test_llama_failures \
    "$ROOT/tests/runtime/test_llama_failures.c" $TENSOR $RUNTIME \
    "$ROOT/dist/kaze_gguf.c" "$ROOT/dist/kaze_tokenizer.c" \
    "$ROOT/dist/kaze_llama.c"

# The real-block half of the parity gate needs a local Q4_K GGUF. Nothing is
# downloaded: a missing model prints SKIP, and the synthetic blocks still ran.
Q4K=${KAZE_Q4K_MODEL:-}
if [ -z "$Q4K" ]; then
    for f in "$HOME"/Downloads/*Q4_K*.gguf; do
        if [ -f "$f" ]; then Q4K=$f; break; fi
    done
fi
COUNT=$((COUNT + 1))
printf '%-26s ' "quant parity on a GGUF"
if [ -n "$Q4K" ] && [ -f "$Q4K" ]; then
    if ASAN_OPTIONS="$ASAN_OPTS" \
       UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 \
       "$BIN/test_quant_parity" "$Q4K" > "$BIN/quant-real.out" 2>&1; then
        echo "PASS  $(grep 'real block table' "$BIN/quant-real.out" | head -1 | cut -c1-52)"
    else
        FAILED=$((FAILED + 1))
        echo "FAIL"
        sed 's/^/    /' "$BIN/quant-real.out" | tail -12
    fi
else
    echo "SKIP  no local Q4_K GGUF; synthetic blocks covered by test_quant_parity"
fi

echo
if [ "$FAILED" -ne 0 ]; then
    echo "rt-check: $FAILED of $COUNT runtime gates failed" >&2
    exit 1
fi
echo "rt-check: $COUNT runtime gates passed (ASan + UBSan)"
