#!/usr/bin/env bash
# scripts/literal-check.sh -- numeric literals mean what they say.
#
# C treats a leading zero as octal, so a literal pasted into the emitted C as
# `010` becomes 8. The lexer now normalises a plain integer to its decimal
# spelling, which both the boxed and the unboxed emitter inherit. A second
# decimal point (`1.2.3`) is a parse error instead of being silently truncated.
#
#   bash scripts/literal-check.sh
set -u
cd "$(dirname "$0")/.." || exit 2

ROOT=$(pwd)
CC=${CC:-cc}
TMP=$(mktemp -d "${TMPDIR:-/tmp}/kaze-literal.XXXXXX") || exit 2
trap 'rm -rf "$TMP"' EXIT

if [ -n "$(printenv KAZE_BIN)" ]; then
    KAZE=$(printenv KAZE_BIN)
else
    KAZE="$TMP/kaze"
    if ! "$CC" -O1 -w -I "$ROOT/dist" "$ROOT/dist/kaze.c" \
            "$ROOT/dist/kaze_rt.c" -lm -o "$KAZE" 2> "$TMP/build.err"; then
        echo "literal-check: could not build the compiler from dist/" >&2
        head -5 "$TMP/build.err" >&2
        exit 2
    fi
fi
[ -x "$KAZE" ] || { echo "literal-check: $KAZE is not executable" >&2; exit 2; }

failed=0
checks=0

value_case() {
    name=$1
    expr=$2
    want=$3
    cat > "$TMP/$name.kaze" <<EOF
action main() -> num:
    if ($expr) == $want:
        return 42
    return 0
EOF
    checks=$((checks + 1))
    printf '%-24s ' "$name"
    if ! "$KAZE" emit-c "$TMP/$name.kaze" > "$TMP/$name.c" 2> "$TMP/$name.err"; then
        failed=$((failed + 1))
        echo "FAIL (emit-c)"
        head -3 "$TMP/$name.err" | sed 's/^/    /'
        return
    fi
    if ! "$CC" -std=c99 -O1 -w -I "$ROOT/dist" "$TMP/$name.c" \
            "$ROOT/dist/kaze_rt.c" -lm -o "$TMP/$name.bin" 2> "$TMP/$name.cc"; then
        failed=$((failed + 1))
        echo "FAIL (cc)"
        head -3 "$TMP/$name.cc" | sed 's/^/    /'
        return
    fi
    out=$("$TMP/$name.bin" 2>&1)
    if [ "$out" = "42" ]; then
        echo "PASS"
    else
        failed=$((failed + 1))
        echo "FAIL (printed $out, expected 42)"
    fi
}

value_case decimal_010 '010 + 1' 11
value_case zero_00 '00 + 1' 1
value_case decimal_0007 '0007 + 1' 8
value_case fraction_0_5 '0.5 * 2' 1
value_case zero '0 + 1' 1

checks=$((checks + 1))
printf '%-24s ' "malformed_1_2_3"
printf 'action main() -> num:\n    return 1.2.3\n' > "$TMP/malformed.kaze"
if "$KAZE" check "$TMP/malformed.kaze" > "$TMP/malformed.out" 2>&1; then
    failed=$((failed + 1))
    echo "FAIL (accepted)"
elif grep -q 'E_KAZE_PARSE' "$TMP/malformed.out"; then
    echo "PASS"
else
    failed=$((failed + 1))
    echo "FAIL (refused without E_KAZE_PARSE)"
    sed 's/^/    /' "$TMP/malformed.out" | head -3
fi

echo
if [ "$failed" -ne 0 ]; then
    echo "literal-check: $failed of $checks literal cases failed" >&2
    exit 1
fi
echo "literal-check: $checks numeric literal cases passed"
