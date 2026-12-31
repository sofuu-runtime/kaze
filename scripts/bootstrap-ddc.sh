#!/usr/bin/env bash
# bootstrap-ddc.sh — Diverse Double-Compiling (DDC) bootstrap gate (Plan 33 R5).
#
# Builds Stage 2 from dist/kaze.c under two independent compiler/optimization
# profiles (with -DKAZE_KIR_COMPILER_MAIN) and asserts byte-identical emitted
# Stage 3 C output (`stage3_a.c == stage3_b.c`).
# Honestly reports when true GNU gcc is absent on this host (e.g. macOS where
# /usr/bin/gcc is an Apple clang wrapper).
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
TMP="$(mktemp -d "${TMPDIR:-/tmp}/kaze-ddc.XXXXXX")"
trap 'rm -rf "$TMP"' EXIT

CC_A="clang"
FLAGS_A="-std=c99 -O2 -DKAZE_KIR_COMPILER_MAIN"
CC_B="clang"
FLAGS_B="-std=c99 -O0 -DKAZE_KIR_COMPILER_MAIN"
MODE="cross-opt (clang -O2 vs clang -O0)"

if command -v gcc >/dev/null 2>&1; then
    GCC_VER="$(gcc --version 2>&1 | head -1)"
    if echo "$GCC_VER" | grep -qi "clang"; then
        echo "bootstrap-ddc: NOTE /usr/bin/gcc is Apple clang ($GCC_VER); true GNU gcc absent — running cross-opt DDC ($MODE)"
    else
        CC_B="gcc"
        FLAGS_B="-std=c99 -O2 -DKAZE_KIR_COMPILER_MAIN"
        MODE="cross-compiler (clang -O2 vs GNU gcc -O2)"
    fi
else
    echo "bootstrap-ddc: NOTE gcc absent — running cross-opt DDC ($MODE)"
fi

echo "bootstrap-ddc: building Stage 2A ($CC_A $FLAGS_A)..."
"$CC_A" $FLAGS_A -I"$ROOT/dist" "$ROOT/dist/kaze.c" "$ROOT/dist/kaze_kir_rt.c" "$ROOT/dist/kaze_rt.c" -lm -o "$TMP/s2a"

echo "bootstrap-ddc: building Stage 2B ($CC_B $FLAGS_B)..."
"$CC_B" $FLAGS_B -I"$ROOT/dist" "$ROOT/dist/kaze.c" "$ROOT/dist/kaze_kir_rt.c" "$ROOT/dist/kaze_rt.c" -lm -o "$TMP/s2b"

echo "bootstrap-ddc: emitting Stage 3A and 3B from compiler/kaze_self.kaze..."
(cd "$ROOT" && SOURCE_DATE_EPOCH=0 "$TMP/s2a" emit-c compiler/kaze_self.kaze >"$TMP/s3a.c")
(cd "$ROOT" && SOURCE_DATE_EPOCH=0 "$TMP/s2b" emit-c compiler/kaze_self.kaze >"$TMP/s3b.c")

HASH_A="$(shasum -a 256 "$TMP/s3a.c" | awk '{print $1}')"
HASH_B="$(shasum -a 256 "$TMP/s3b.c" | awk '{print $1}')"
BYTES_A="$(wc -c < "$TMP/s3a.c" | tr -d ' ')"

if ! cmp -s "$TMP/s3a.c" "$TMP/s3b.c"; then
    echo "bootstrap-ddc: FAIL ($MODE) s3a=$HASH_A s3b=$HASH_B"
    exit 1
fi

echo "bootstrap-ddc: PASS ($MODE) stage3=${BYTES_A}B sha256=${HASH_A}"
