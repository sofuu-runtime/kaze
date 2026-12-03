#!/usr/bin/env bash
# scripts/qbe-type-check.sh -- the QBE path must type every runtime call.
#
# The native runtime only implements the scalar builtins, so a value-handle
# program (vbuf_*, buf_*, slice) cannot be linked. It can and must still pass
# QBE: the IR used to type `vbuf_list` as "list" and the `rt:` arm hardcoded a
# double result, so `storel` received a double and qbe rejected the module.
# `kaze-native asm` stops after QBE, which is exactly the contract here.
#
#   bash scripts/qbe-type-check.sh
set -u
cd "$(dirname "$0")/.." || exit 2

ROOT=$(pwd)
KAZE=${KAZE_BIN:-$ROOT/bin/kaze}
NATIVE=${KAZE_NATIVE_BIN:-$ROOT/bin/kaze-native}
TMP=$(mktemp -d "${TMPDIR:-/tmp}/kaze-qbe-type.XXXXXX") || exit 2
trap 'rm -rf "$TMP"' EXIT

if [ ! -x "$NATIVE" ]; then
    bash "$ROOT/scripts/build-native.sh" >/dev/null 2>&1 || {
        echo "qbe-type-check: could not build kaze-native" >&2
        exit 2
    }
fi

failed=0
cases=0
for src in "$ROOT"/tests/qbe/*.kaze; do
    [ -f "$src" ] || continue
    name=$(basename "$src" .kaze)
    cases=$((cases + 1))
    if ! KAZE_BIN="$KAZE" "$NATIVE" asm "$src" -o "$TMP/$name.s" >"$TMP/$name.out" 2>&1; then
        failed=$((failed + 1))
        printf 'FAIL %-24s qbe rejected the module\n' "$name"
        sed 's/^/    /' "$TMP/$name.out" | head -8
    else
        printf 'PASS %-24s qbe accepted the module\n' "$name"
    fi
done

if [ "$cases" -eq 0 ]; then
    echo "qbe-type-check: no cases under tests/qbe/" >&2
    exit 2
fi
if [ "$failed" -ne 0 ]; then
    echo "qbe-type-check: $failed of $cases modules failed"
    exit 1
fi
echo "qbe-type-check: $cases of $cases modules accepted by qbe"
