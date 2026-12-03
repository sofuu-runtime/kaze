#!/usr/bin/env bash
# scripts/stdin-check.sh -- a piped stdin read grows in the arena, not with
# realloc on an arena pointer.
#
# kz_read_stream starts with a 4 KiB arena block. Reading more used to call
# realloc() on that pointer, which is not a malloc pointer: the old corruption
# only showed up past 4 KiB. The check builds the emitted program under ASan and
# feeds it a payload large enough to force two growth steps.
#
#   bash scripts/stdin-check.sh
set -u
cd "$(dirname "$0")/.." || exit 2

ROOT=$(pwd)
CC=${CC:-cc}
TMP=$(mktemp -d "${TMPDIR:-/tmp}/kaze-stdin.XXXXXX") || exit 2
trap 'rm -rf "$TMP"' EXIT

if [ -n "$(printenv KAZE_BIN)" ]; then
    KAZE=$(printenv KAZE_BIN)
else
    KAZE="$TMP/kaze"
    if ! "$CC" -O1 -w -I "$ROOT/dist" "$ROOT/dist/kaze.c" \
            "$ROOT/dist/kaze_rt.c" -lm -o "$KAZE" 2> "$TMP/build.err"; then
        echo "stdin-check: could not build the compiler from dist/" >&2
        head -5 "$TMP/build.err" >&2
        exit 2
    fi
fi
[ -x "$KAZE" ] || { echo "stdin-check: $KAZE is not executable" >&2; exit 2; }

cat > "$TMP/stream.kaze" <<'EOF'
action main(payload) -> num:
    return len(payload)
EOF

python3 - "$TMP/payload" <<'PY'
import sys
# 10,000 bytes forces more than one doubling from the 4 KiB first block.
open(sys.argv[1], 'w').write('x' * 10000)
PY

failed=0
checks=0

run_case() {
    name=$1
    sanitize=$2
    checks=$((checks + 1))
    printf '%-24s ' "$name"
    if ! "$KAZE" emit-c "$TMP/stream.kaze" > "$TMP/stream.c" 2> "$TMP/emit.err"; then
        failed=$((failed + 1)); echo "FAIL (emit-c)"; head -3 "$TMP/emit.err" | sed 's/^/    /'; return
    fi
    if ! "$CC" -std=c99 -O1 -w $sanitize -I "$ROOT/dist" "$TMP/stream.c" \
            "$ROOT/dist/kaze_rt.c" -lm -o "$TMP/stream.bin" 2> "$TMP/cc.err"; then
        failed=$((failed + 1)); echo "FAIL (cc)"; head -5 "$TMP/cc.err" | sed 's/^/    /'; return
    fi
    out=$("$TMP/stream.bin" < "$TMP/payload" 2> "$TMP/run.err")
    if [ "$out" = "10000" ]; then
        echo "PASS"
    else
        failed=$((failed + 1)); echo "FAIL (printed $out, expected 10000)"
        head -5 "$TMP/run.err" | sed 's/^/    /'
    fi
}

run_case "10 KB piped stdin" "-fsanitize=address,undefined -fno-omit-frame-pointer"

echo
if [ "$failed" -ne 0 ]; then
    echo "stdin-check: $failed of $checks stdin cases failed" >&2
    exit 1
fi
echo "stdin-check: $checks piped stdin case passed (ASan + UBSan)"
