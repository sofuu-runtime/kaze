#!/usr/bin/env bash
# plan38-gates.sh -- Plan 38 T7 gates.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"
KAZE="${KAZE:-$ROOT/bin/kaze}"
fail=0
pass=0
ok() { printf 'PASS  %s\n' "$1"; pass=$((pass + 1)); }
bad() { printf 'FAIL  %s\n' "$1"; fail=$((fail + 1)); }

[ -x "$KAZE" ] || { echo "plan38-gates: missing $KAZE" >&2; exit 1; }

echo "== stdlib =="
if bash "$ROOT/scripts/stdlib-test.sh"; then ok "stdlib-test"; else bad "stdlib-test"; fi

echo "== ext suites =="
for src in "$ROOT"/tests/ext/{tcp,udp,osinfo,flock,rlimit,syslog,netiface,disk,pty,xattr,lz4,brotli,lzma,bzip2,tiff,mqtt,redis}_test.kaze; do
    name=$(basename "$src" _test.kaze)
    if "$KAZE" run "$src" > "/tmp/kaze-p38-$name.out" 2> "/tmp/kaze-p38-$name.err"; then
        if grep -q "OK " "/tmp/kaze-p38-$name.out" "/tmp/kaze-p38-$name.err"; then
            ok "ext $name"
        else
            bad "ext $name output"
            cat "/tmp/kaze-p38-$name.out" "/tmp/kaze-p38-$name.err"
        fi
    else
        if grep -qE 'E_EXT_(LZ4|BROTLI|LZMA|BZ2|TIFF)_UNAVAILABLE' "/tmp/kaze-p38-$name.out" "/tmp/kaze-p38-$name.err"; then
            ok "ext $name fail-closed"
        else
            bad "ext $name"
            cat "/tmp/kaze-p38-$name.out" "/tmp/kaze-p38-$name.err"
        fi
    fi
done

echo "== capability refuse =="
cat > /tmp/kaze-p38-nocap.kaze <<'EOF'
use "./ext/tcp/tcp.kaze"
needs log
action main() -> num:
    return tcp_listen("127.0.0.1", 0)
EOF
# The temp file lives in /tmp, so import by absolute path.
cat > /tmp/kaze-p38-nocap.kaze <<EOF
use "$ROOT/ext/tcp/tcp.kaze"
needs log
action main() -> num:
    return tcp_listen("127.0.0.1", 0)
EOF
if "$KAZE" check /tmp/kaze-p38-nocap.kaze > /tmp/kaze-p38-nocap.out 2> /tmp/kaze-p38-nocap.err; then
    bad "tcp nocap should refuse"
elif grep -q "E_CAP_UNDECLARED" /tmp/kaze-p38-nocap.out /tmp/kaze-p38-nocap.err; then
    ok "tcp nocap refused"
else
    bad "tcp nocap code"
    cat /tmp/kaze-p38-nocap.out /tmp/kaze-p38-nocap.err
fi

echo "== ASan/UBSan =="
for name in tcp udp lz4 flock osinfo; do
    src="$ROOT/tests/ext/${name}_test.kaze"
    if "$KAZE" run --asan "$src" > "/tmp/kaze-p38-asan-$name.out" 2> "/tmp/kaze-p38-asan-$name.err"; then
        if grep -q "OK " "/tmp/kaze-p38-asan-$name.out" "/tmp/kaze-p38-asan-$name.err"; then
            ok "asan $name"
        else
            bad "asan $name output"
            cat "/tmp/kaze-p38-asan-$name.out" "/tmp/kaze-p38-asan-$name.err"
        fi
    else
        bad "asan $name"
        cat "/tmp/kaze-p38-asan-$name.out" "/tmp/kaze-p38-asan-$name.err"
    fi
done

echo "== CLI DX =="
if "$KAZE" doctor | grep -q "kaze:"; then ok "doctor"; else bad "doctor"; fi
if "$KAZE" std | grep -q "json.kaze"; then ok "std"; else bad "std"; fi
if "$KAZE" ext | grep -q "tcp"; then ok "ext"; else bad "ext"; fi
if "$KAZE" search jwt | grep -q jwt; then ok "search"; else bad "search"; fi
if "$KAZE" expand "$ROOT/examples/hello.kaze" | grep -q "hello"; then ok "expand"; else bad "expand"; fi
if "$KAZE" caps | grep -q net; then ok "caps"; else bad "caps"; fi
if "$KAZE" lint "$ROOT/examples/hello.kaze" >/tmp/kaze-p38-lint.out 2>&1; then ok "lint"; else
    if grep -q "E_KAZE" /tmp/kaze-p38-lint.out; then bad "lint"; else ok "lint accepted"; fi
fi
if "$KAZE" graph "$ROOT/examples/plan38/jwt_cli.kaze" | grep -q jwt; then ok "graph"; else bad "graph"; fi
if "$KAZE" env >/tmp/kaze-p38-env.out; then ok "env"; else bad "env"; fi
if "$KAZE" which | grep -q kaze; then ok "which"; else bad "which"; fi
if "$KAZE" completions zsh | grep -q doctor; then ok "completions"; else bad "completions"; fi
if "$KAZE" clean >/tmp/kaze-p38-clean.out; then ok "clean"; else bad "clean"; fi
if "$KAZE" test --json ascii >/tmp/kaze-p38-testjson.out 2>&1; then
    if grep -q '"ok":true' /tmp/kaze-p38-testjson.out && grep -q '"passed"' /tmp/kaze-p38-testjson.out; then
        ok "test --json"
    else
        bad "test --json output"
        cat /tmp/kaze-p38-testjson.out
    fi
else
    bad "test --json"
    cat /tmp/kaze-p38-testjson.out
fi
if "$KAZE" run --timeout 5 "$ROOT/examples/hello.kaze" >/tmp/kaze-p38-timeout.out 2>&1; then
    ok "run --timeout"
else
    bad "run --timeout"
    cat /tmp/kaze-p38-timeout.out
fi
if printf ':caps\n:std\n:doc json\n:quit\n' | "$KAZE" repl >/tmp/kaze-p38-repl.out 2>/tmp/kaze-p38-repl.err; then
    ok "repl :caps/:std/:doc"
else
    bad "repl :caps/:std/:doc"
fi

echo "== isolation =="
if nm "$KAZE" | grep -E 'sqlite3_|deflate|png_|avformat_|SSL_|sodium_|LZ4_|Brotli|lzma_|BZ2_|TIFF' >/dev/null; then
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
if python3 "$ROOT/scripts/plan38_diff.py"; then ok "plan38_diff"; else bad "plan38_diff"; fi

echo "== Plan 36/37 leftover gates =="
if bash "$ROOT/scripts/ext-gates.sh"; then ok "ext-gates"; else bad "ext-gates"; fi
if bash "$ROOT/scripts/plan37-gates.sh"; then ok "plan37-gates"; else bad "plan37-gates"; fi
if bash "$ROOT/scripts/kir-parity.sh"; then ok "kir-parity"; else bad "kir-parity"; fi
if bash "$ROOT/scripts/lint-patterns.sh"; then ok "lint-patterns"; else bad "lint-patterns"; fi

echo
echo "plan38-gates: $pass passed, $fail failed"
[ "$fail" -eq 0 ]
