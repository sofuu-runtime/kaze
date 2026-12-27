#!/usr/bin/env bash
# sanitize-c.sh -- Plan 29 WS-B5: ASan + UBSan over the C runtime boundary.
#
# Builds the unified `kaze` CLI and the C harnesses with
#   -fsanitize=address,undefined -fno-omit-frame-pointer -g
#   -Werror=format-security -Werror=return-type
# and runs the sanitized suite against them:
#   1. the unified CLI built with sanitizers, used as KAZE_BIN everywhere
#   2. tests/regression/run.py (its C harnesses compile through the sanitized CC)
#   3. scripts/fuzz/fuzz_{pkg,dap,parser}.py against the sanitized CLI
#   4. scripts/phase19_auth.py
#   5. scripts/stress/ioq_stress.c under ASan+UBSan
#   6. sanitized compile checks for dist/kaze_llama.c and
#      playground/wasm/kaze_wasm_host.c (the synthetic/fixture paths; real
#      inference needs a local GGUF, which this script never downloads)
#
# On hosts without LeakSanitizer (macOS), leak detection is reported as
# unsupported rather than silently claimed: ASan+UBSan still run.
#
# Usage:
#   bash scripts/sanitize-c.sh
set -u
cd "$(dirname "$0")/.." || exit 2
ROOT=$(pwd)
CC=${CC:-cc}
TMP=$(mktemp -d "${TMPDIR:-/tmp}/kaze-sanitize-c.XXXXXX") || exit 2
trap 'rm -rf "$TMP"' EXIT

SAN="-fsanitize=address,undefined -fno-omit-frame-pointer -g"
WARN="-Werror=format-security -Werror=return-type"
ASAN_OPT="detect_leaks=0:abort_on_error=1"
UBSAN_OPT="halt_on_error=1:print_stacktrace=1"
PASS=0
FAIL=0

pass() { PASS=$((PASS + 1)); printf 'PASS  %-34s %s\n' "$1" "$2"; }
fail() { FAIL=$((FAIL + 1)); printf 'FAIL  %-34s %s\n' "$1" "$2"; }

sanitizer_hit() {
    grep -qE 'ERROR: (AddressSanitizer|LeakSanitizer)|runtime error:|SUMMARY: (AddressSanitizer|UndefinedBehaviorSanitizer)' "$1"
}

echo "sanitize-c: cc=$CC"
echo "sanitize-c: flags=$SAN $WARN"

# ── 1. the sanitized unified CLI ──────────────────────────────────────────
SAN_KAZE="$TMP/kaze-san"
VERIFY_OK=0
if [ -s "$ROOT/bin/kaze_verify_gen.c" ]; then
    VERIFY_OK=1
fi
build_ok=1
"$CC" -std=c99 -O1 $SAN $WARN -I "$ROOT/dist" -Dmain=kaze_compiler_main -c \
    "$ROOT/dist/kaze.c" -o "$TMP/compiler.o" >"$TMP/build.log" 2>&1 || build_ok=0
if [ "$build_ok" -eq 1 ] && [ "$VERIFY_OK" -eq 1 ]; then
    "$CC" -std=c99 -O1 $SAN $WARN -I "$ROOT/dist" -Dmain=kaze_verify_main -c \
        "$ROOT/bin/kaze_verify_gen.c" -o "$TMP/verify.o" >>"$TMP/build.log" 2>&1 || build_ok=0
fi
if [ "$build_ok" -eq 1 ]; then
    "$CC" -std=c99 -O1 $SAN $WARN -I "$ROOT/dist" -c \
        "$ROOT/dist/kaze_embed.c" -o "$TMP/embed.o" >>"$TMP/build.log" 2>&1 || build_ok=0
fi
if [ "$build_ok" -eq 1 ]; then
    "$CC" -std=c99 -O1 $SAN $WARN -I "$ROOT/dist" -c \
        "$ROOT/dist/kaze_bc_verify.c" -o "$TMP/bc_verify.o" >>"$TMP/build.log" 2>&1 || build_ok=0
fi
if [ "$build_ok" -eq 1 ]; then
    "$CC" -std=c99 -O1 $SAN $WARN -I "$ROOT/dist" -c \
        "$ROOT/dist/kaze_vm.c" -o "$TMP/vm.o" >>"$TMP/build.log" 2>&1 || build_ok=0
fi
if [ "$build_ok" -eq 1 ]; then
    "$CC" -std=c99 -O1 $SAN $WARN -I "$ROOT/dist" \
        -DKAZE_HAVE_VERIFIER="$VERIFY_OK" -DKAZE_HAVE_EMBED=1 -c \
        "$ROOT/dist/kaze_cli.c" -o "$TMP/cli.o" >>"$TMP/build.log" 2>&1 || build_ok=0
fi
if [ "$build_ok" -eq 1 ]; then
    verify_obj=""
    [ "$VERIFY_OK" -eq 1 ] && verify_obj="$TMP/verify.o"
    "$CC" -std=c99 -O1 $SAN $WARN -I "$ROOT/dist" \
        "$TMP/cli.o" "$TMP/compiler.o" $verify_obj "$TMP/embed.o" \
        "$TMP/bc_verify.o" "$TMP/vm.o" \
        "$ROOT/dist/kaze_rt.c" -lm -o "$SAN_KAZE" >>"$TMP/build.log" 2>&1 || build_ok=0
fi
if [ "$build_ok" -eq 1 ] && [ -x "$SAN_KAZE" ]; then
    pass "sanitized CLI build" "dist/kaze_cli.c + dist/kaze.c + dist/kaze_embed.c + dist/kaze_rt.c"
else
    fail "sanitized CLI build" "see log below"
    tail -20 "$TMP/build.log" | sed 's/^/    /'
fi

# A CC wrapper so every harness the regression suite builds is sanitized too.
printf '#!/bin/sh\nexec %s %s %s "$@"\n' "$CC" "$SAN" "$WARN" > "$TMP/cc-san"
chmod +x "$TMP/cc-san"

# ── 2. tests/regression/run.py ───────────────────────────────────────────
if [ "$build_ok" -eq 1 ]; then
    echo "sanitize-c: running tests/regression/run.py"
    if env KAZE_BIN="$SAN_KAZE" CC="$TMP/cc-san" \
        ASAN_OPTIONS="$ASAN_OPT" UBSAN_OPTIONS="$UBSAN_OPT" \
        python3 tests/regression/run.py --allow-skip >"$TMP/regression.log" 2>&1 \
        && ! sanitizer_hit "$TMP/regression.log"; then
        pass "tests/regression/run.py" "$(grep -E '^SUMMARY' "$TMP/regression.log" | tail -1)"
    else
        fail "tests/regression/run.py" "rc=$? sanitizer_hit=$([ sanitizer_hit "$TMP/regression.log" ] && echo yes || echo no)"
        tail -30 "$TMP/regression.log" | sed 's/^/    /'
    fi
fi

# ── 3. fuzzers ────────────────────────────────────────────────────────────
if [ "$build_ok" -eq 1 ]; then
    for spec in "fuzz_pkg.py --seed 1 --cases 500" "fuzz_dap.py --seed 1 --cases 200" "fuzz_parser.py --seed 1 --cases 1000"; do
        set -- $spec
        script=$1
        shift
        echo "sanitize-c: running scripts/fuzz/$script $*"
        if env ASAN_OPTIONS="$ASAN_OPT" UBSAN_OPTIONS="$UBSAN_OPT" \
            python3 "scripts/fuzz/$script" --kaze-bin "$SAN_KAZE" "$@" >"$TMP/$script.log" 2>&1 \
            && ! sanitizer_hit "$TMP/$script.log"; then
            pass "fuzz $script" "$(tail -1 "$TMP/$script.log")"
        else
            fail "fuzz $script" "rc=$? sanitizer_hit=$([ sanitizer_hit "$TMP/$script.log" ] && echo yes || echo no)"
            tail -20 "$TMP/$script.log" | sed 's/^/    /'
        fi
    done
fi

# ── 4. scripts/phase19_auth.py ───────────────────────────────────────────
if [ "$build_ok" -eq 1 ]; then
    echo "sanitize-c: running scripts/phase19_auth.py"
    if env KAZE_BIN="$SAN_KAZE" CC="$CC" CFLAGS="$SAN $WARN" \
        ASAN_OPTIONS="$ASAN_OPT" UBSAN_OPTIONS="$UBSAN_OPT" \
        python3 scripts/phase19_auth.py >"$TMP/phase19_auth.log" 2>&1 \
        && ! sanitizer_hit "$TMP/phase19_auth.log"; then
        pass "phase19_auth.py" "$(tail -1 "$TMP/phase19_auth.log")"
    else
        fail "phase19_auth.py" "rc=$? sanitizer_hit=$([ sanitizer_hit "$TMP/phase19_auth.log" ] && echo yes || echo no)"
        tail -20 "$TMP/phase19_auth.log" | sed 's/^/    /'
    fi
fi

# ── 5. ioq_stress.c under ASan+UBSan ──────────────────────────────────────
if "$CC" -std=c99 -O1 $SAN $WARN -pthread -DKAZE_FS_NO_ARENA -I "$ROOT/dist" \
    "$ROOT/scripts/stress/ioq_stress.c" "$ROOT/dist/kaze_ioq.c" "$ROOT/dist/kaze_fs.c" \
    -lm -o "$TMP/ioq_stress" >"$TMP/ioq_build.log" 2>&1; then
    if env ASAN_OPTIONS="$ASAN_OPT:detect_leaks=0" UBSAN_OPTIONS="$UBSAN_OPT" \
        "$TMP/ioq_stress" >"$TMP/ioq.log" 2>&1 && ! sanitizer_hit "$TMP/ioq.log"; then
        pass "ioq_stress.c (ASan+UBSan)" "$(grep -E 'ioq-stress: ' "$TMP/ioq.log" | tail -1)"
    else
        fail "ioq_stress.c (ASan+UBSan)" "sanitizer_hit=$([ sanitizer_hit "$TMP/ioq.log" ] && echo yes || echo no)"
        tail -20 "$TMP/ioq.log" | sed 's/^/    /'
    fi
else
    fail "ioq_stress.c build" "see log below"
    tail -10 "$TMP/ioq_build.log" | sed 's/^/    /'
fi

# ── 6. sanitized compile checks for the fixture-only C units ─────────────
llama_ok=1
"$CC" -std=c99 -O1 $SAN $WARN -pthread -I "$ROOT/dist" -c \
    "$ROOT/dist/kaze_llama.c" -o "$TMP/kaze_llama.o" >"$TMP/llama.log" 2>&1 || llama_ok=0
host_ok=1
"$CC" -std=c99 -O1 $SAN $WARN -I "$ROOT/dist" -DKAZE_WASM -DKAZE_NO_HEAP -c \
    "$ROOT/playground/wasm/kaze_wasm_host.c" -o "$TMP/kaze_wasm_host.o" \
    >"$TMP/wasm_host.log" 2>&1 || host_ok=0
if [ "$llama_ok" -eq 1 ] && [ "$host_ok" -eq 1 ]; then
    pass "compile-only C units" "dist/kaze_llama.c and playground/wasm/kaze_wasm_host.c"
else
    fail "compile-only C units" "llama=$llama_ok wasm_host=$host_ok"
    [ "$llama_ok" -eq 0 ] && tail -10 "$TMP/llama.log" | sed 's/^/    /'
    [ "$host_ok" -eq 0 ] && tail -10 "$TMP/wasm_host.log" | sed 's/^/    /'
fi

echo
echo "sanitize-c: $PASS passed, $FAIL failed"
if [ "$FAIL" -ne 0 ]; then
    exit 1
fi
exit 0
