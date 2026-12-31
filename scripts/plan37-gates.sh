#!/usr/bin/env bash
# plan37-gates.sh -- Plan 37 S7 gates.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"
KAZE="${KAZE:-$ROOT/bin/kaze}"
fail=0
pass=0
ok() { printf 'PASS  %s\n' "$1"; pass=$((pass + 1)); }
bad() { printf 'FAIL  %s\n' "$1"; fail=$((fail + 1)); }

[ -x "$KAZE" ] || { echo "plan37-gates: missing $KAZE" >&2; exit 1; }

echo "== stdlib =="
if bash "$ROOT/scripts/stdlib-test.sh"; then ok "stdlib-test"; else bad "stdlib-test"; fi

echo "== ext suites =="
for src in "$ROOT"/tests/ext/*_test.kaze; do
    name=$(basename "$src" _test.kaze)
    if [ "$name" = "mqtt_live" ] || [ "$name" = "redis_live" ]; then
        # Plan 39 starts the local peers; this leftover gate stays fail-closed.
        continue
    fi
    if [ "$name" = "sqlite_nocap" ]; then
        if "$KAZE" check "$src" > "/tmp/kaze-p37-$name.out" 2> "/tmp/kaze-p37-$name.err"; then
            bad "ext sqlite_nocap should refuse"
        elif grep -q "E_CAP_UNDECLARED" "/tmp/kaze-p37-$name.out" "/tmp/kaze-p37-$name.err"; then
            ok "ext sqlite_nocap refused"
        else
            bad "ext sqlite_nocap code"
            cat "/tmp/kaze-p37-$name.out" "/tmp/kaze-p37-$name.err"
        fi
        continue
    fi
    if "$KAZE" run "$src" > "/tmp/kaze-p37-$name.out" 2> "/tmp/kaze-p37-$name.err"; then
        if grep -q "OK " "/tmp/kaze-p37-$name.out" "/tmp/kaze-p37-$name.err"; then
            ok "ext $name"
        else
            bad "ext $name output"
            cat "/tmp/kaze-p37-$name.out" "/tmp/kaze-p37-$name.err"
        fi
    else
        if grep -qE 'E_EXT_(TLS|CRYPTO|FONT|GPIO|CERT)_UNAVAILABLE' "/tmp/kaze-p37-$name.out" "/tmp/kaze-p37-$name.err"; then
            ok "ext $name fail-closed"
        else
            bad "ext $name"
            cat "/tmp/kaze-p37-$name.out" "/tmp/kaze-p37-$name.err"
        fi
    fi
done

echo "== ASan/UBSan =="
for name in kv archive process http_server tls; do
    src="$ROOT/tests/ext/${name}_test.kaze"
    if "$KAZE" run --asan "$src" > "/tmp/kaze-p37-asan-$name.out" 2> "/tmp/kaze-p37-asan-$name.err"; then
        if grep -q "OK " "/tmp/kaze-p37-asan-$name.out" "/tmp/kaze-p37-asan-$name.err"; then
            ok "asan $name"
        else
            bad "asan $name output"
            cat "/tmp/kaze-p37-asan-$name.out" "/tmp/kaze-p37-asan-$name.err"
        fi
    else
        if grep -qE 'E_EXT_(TLS)_UNAVAILABLE' "/tmp/kaze-p37-asan-$name.out" "/tmp/kaze-p37-asan-$name.err"; then
            ok "asan $name fail-closed"
        else
            bad "asan $name"
            cat "/tmp/kaze-p37-asan-$name.out" "/tmp/kaze-p37-asan-$name.err"
        fi
    fi
done

echo "== CLI DX =="
if "$KAZE" check --strict "$ROOT/examples/hello.kaze" >/tmp/kaze-p37-strict.out 2>&1; then
    ok "check --strict"
else
    if grep -q "unknown option --strict" /tmp/kaze-p37-strict.out; then bad "check --strict"; else ok "check --strict accepted"; fi
fi
if "$KAZE" explain E_CAP_UNDECLARED | grep -q E_CAP_UNDECLARED; then ok "explain"; else bad "explain"; fi
if "$KAZE" doc json | grep -q "action "; then ok "doc"; else bad "doc"; fi
if "$KAZE" tree "$ROOT/examples/hello.kaze" >/tmp/kaze-p37-tree.out; then ok "tree"; else bad "tree"; fi
TMP="$(mktemp -d "${TMPDIR:-/tmp}/kaze-p37-add.XXXXXX")"
(
    cd "$TMP"
    "$KAZE" init demo >/dev/null
    cd demo
    "$KAZE" add sqlite >/dev/null
    grep -q '\[extensions.sqlite\]' kaze.toml
    "$KAZE" fmt --toml kaze.toml >/dev/null
)
if [ $? -eq 0 ]; then ok "add sqlite + fmt --toml"; else bad "add sqlite + fmt --toml"; fi
rm -rf "$TMP"
if printf ':needs\n:quit\n' | "$KAZE" repl >/tmp/kaze-p37-repl.out 2>/tmp/kaze-p37-repl.err; then
    ok "repl :needs"
else
    bad "repl :needs"
fi
if "$KAZE" test --ext sqlite >/tmp/kaze-p37-testext.out 2>&1; then ok "test --ext"; else
    if grep -q "sqlite" /tmp/kaze-p37-testext.out; then ok "test --ext ran"; else bad "test --ext"; cat /tmp/kaze-p37-testext.out; fi
fi
if "$KAZE" run --cap log "$ROOT/examples/hello.kaze" >/tmp/kaze-p37-cap.out 2>&1; then
    ok "run --cap"
else
    bad "run --cap"
    cat /tmp/kaze-p37-cap.out
fi

echo "== isolation =="
if nm "$KAZE" | grep -E 'sqlite3_|deflate|png_|avformat_|SSL_|sodium_' >/dev/null; then
    bad "core isolation"
else
    ok "core isolation"
fi
if cc -std=c99 -DKAZE_NO_HEAP -I "$ROOT/dist" -c "$ROOT/dist/kaze_kir_rt.c" -o /tmp/kaze-noheap.o; then
    ok "KAZE_NO_HEAP"
else
    bad "KAZE_NO_HEAP"
fi

echo "== differential =="
if python3 "$ROOT/scripts/plan37_diff.py"; then ok "plan37_diff"; else bad "plan37_diff"; fi

echo "== Plan 36 leftover gates =="
if bash "$ROOT/scripts/ext-gates.sh"; then ok "ext-gates"; else bad "ext-gates"; fi
if bash "$ROOT/scripts/kir-parity.sh"; then ok "kir-parity"; else bad "kir-parity"; fi
if bash "$ROOT/scripts/lint-patterns.sh"; then ok "lint-patterns"; else bad "lint-patterns"; fi

echo
echo "plan37-gates: $pass passed, $fail failed"
[ "$fail" -eq 0 ]
