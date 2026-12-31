#!/usr/bin/env bash
# plan39-gates.sh -- Plan 39 G6 gates.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"
KAZE="${KAZE:-$ROOT/bin/kaze}"
fail=0
pass=0
ok() { printf 'PASS  %s\n' "$1"; pass=$((pass + 1)); }
bad() { printf 'FAIL  %s\n' "$1"; fail=$((fail + 1)); }

[ -x "$KAZE" ] || { echo "plan39-gates: missing $KAZE" >&2; exit 1; }

MQTT_PID=""
REDIS_PID=""
cleanup() {
    if [ -n "${MQTT_PID}" ]; then kill "$MQTT_PID" >/dev/null 2>&1 || true; fi
    if [ -n "${REDIS_PID}" ]; then kill "$REDIS_PID" >/dev/null 2>&1 || true; fi
}
trap cleanup EXIT

echo "== stdlib three backends =="
if bash "$ROOT/scripts/stdlib-test.sh"; then ok "stdlib-test"; else bad "stdlib-test"; fi

echo "== language Option/Result =="
if "$KAZE" run "$ROOT/tests/stdlib/result_test.kaze" | grep -q "OK result"; then ok "result C99"; else bad "result C99"; fi
if "$KAZE" run --backend=native "$ROOT/tests/stdlib/result_test.kaze" | grep -q "OK result"; then ok "result native"; else bad "result native"; fi
if "$KAZE" emit-kir-bc "$ROOT/tests/stdlib/result_test.kaze" -o /tmp/kaze-p39-result.kazebc2 &&
   "$KAZE" run-kir-bc /tmp/kaze-p39-result.kazebc2 | grep -q "OK result"; then ok "result bc"; else bad "result bc"; fi
if "$KAZE" run "$ROOT/tests/stdlib/option_test.kaze" | grep -q "OK option"; then ok "option C99"; else bad "option C99"; fi
if "$KAZE" run --backend=native "$ROOT/tests/stdlib/option_test.kaze" | grep -q "OK option"; then ok "option native"; else bad "option native"; fi
if "$KAZE" emit-kir-bc "$ROOT/tests/stdlib/option_test.kaze" -o /tmp/kaze-p39-option.kazebc2 &&
   "$KAZE" run-kir-bc /tmp/kaze-p39-option.kazebc2 | grep -q "OK option"; then ok "option bc"; else bad "option bc"; fi

echo "== wasm32 extensions =="
if command -v emcc >/dev/null 2>&1; then
    if "$KAZE" build --target=wasm32 "$ROOT/ext/echo_demo/main.kaze" -o /tmp/kaze-p39-echo.wasm >/tmp/kaze-p39-wasm.out 2>&1; then
        ok "wasm32 echo_demo"
    else
        bad "wasm32 echo_demo"
        cat /tmp/kaze-p39-wasm.out
    fi
    # compress.kaze is a library. Copy the package so the wasm program stays
    # inside its project root; zstd stays optional and fail-closed on wasm.
    rm -rf /tmp/kaze-p39-wasm-compress
    mkdir -p /tmp/kaze-p39-wasm-compress
    cp -R "$ROOT/ext/compress/." /tmp/kaze-p39-wasm-compress/
    cat > /tmp/kaze-p39-wasm-compress/kaze.toml <<'EOF'
[package]
name = "compresswasm"
version = "0.1.0"
entry = "main.kaze"
[extensions.compress]
path = "."
header = "kaze_ext_compress.h"
sources = ["kaze_ext_compress.c"]
system_libs = ["z", "zstd"]
needs = []
targets = ["native", "wasm32"]
EOF
    cat > /tmp/kaze-p39-wasm-compress/main.kaze <<'EOF'
use "./compress.kaze"
needs log
action main() -> num:
    log.info("OK compress_wasm")
    return 0
EOF
    if "$KAZE" build --target=wasm32 /tmp/kaze-p39-wasm-compress/main.kaze -o /tmp/kaze-p39-compress.wasm >/tmp/kaze-p39-compress.out 2>&1; then
        ok "wasm32 compress"
    else
        bad "wasm32 compress"
        cat /tmp/kaze-p39-compress.out
    fi
else
    bad "emcc missing"
fi
mkdir -p /tmp/kaze-p39-wasm-tcp
cat > /tmp/kaze-p39-wasm-tcp/kaze.toml <<EOF
[package]
name = "tcpwasm"
version = "0.1.0"
entry = "main.kaze"
[extensions.tcp]
path = "$ROOT/ext/tcp"
header = "kaze_ext_tcp.h"
sources = ["kaze_ext_tcp.c"]
system_libs = []
needs = ["net"]
targets = ["native"]
EOF
cat > /tmp/kaze-p39-wasm-tcp/main.kaze <<EOF
use "$ROOT/ext/tcp/tcp.kaze"
needs log, net
action main() -> num:
    return tcp_listen("127.0.0.1", 0)
EOF
if "$KAZE" build --target=wasm32 /tmp/kaze-p39-wasm-tcp/main.kaze -o /tmp/kaze-p39-tcp.wasm >/tmp/kaze-p39-wasm-tcp.out 2>&1; then
    bad "wasm32 tcp should be refused"
else
    if grep -q "E_KAZE_BACKEND_UNSUPPORTED" /tmp/kaze-p39-wasm-tcp.out; then ok "wasm32 tcp refused"; else bad "wasm32 tcp refusal code"; cat /tmp/kaze-p39-wasm-tcp.out; fi
fi

echo "== media WAV =="
if "$KAZE" run "$ROOT/tests/ext/media_test.kaze" > /tmp/kaze-p39-media.out 2> /tmp/kaze-p39-media.err; then
    if grep -q "OK media" /tmp/kaze-p39-media.out /tmp/kaze-p39-media.err; then ok "media wav"; else bad "media wav output"; cat /tmp/kaze-p39-media.out /tmp/kaze-p39-media.err; fi
else
    bad "media wav"
    cat /tmp/kaze-p39-media.out /tmp/kaze-p39-media.err
fi

echo "== MQTT/Redis fail-closed and live =="
if "$KAZE" run "$ROOT/tests/ext/mqtt_test.kaze" | grep -q "OK mqtt"; then ok "mqtt fail-closed"; else bad "mqtt fail-closed"; fi
if "$KAZE" run "$ROOT/tests/ext/redis_test.kaze" | grep -q "OK redis"; then ok "redis fail-closed"; else bad "redis fail-closed"; fi

rm -f /tmp/kaze-p39-mqtt.port /tmp/kaze-p39-mqtt.err
python3 -u "$ROOT/scripts/plan39_mqtt_peer.py" --port-file /tmp/kaze-p39-mqtt.port >/tmp/kaze-p39-mqtt.out 2>/tmp/kaze-p39-mqtt.err &
MQTT_PID=$!
for _ in $(seq 1 300); do
    if [ -s /tmp/kaze-p39-mqtt.port ]; then break; fi
    if ! kill -0 "$MQTT_PID" >/dev/null 2>&1; then break; fi
    sleep 0.1
done
MQTT_PORT=""
if [ -s /tmp/kaze-p39-mqtt.port ]; then
    MQTT_PORT=$(tr -d ' \n' < /tmp/kaze-p39-mqtt.port)
fi
if [ -n "$MQTT_PORT" ]; then
    if KAZE_MQTT_PORT="$MQTT_PORT" "$KAZE" run "$ROOT/tests/ext/mqtt_live_test.kaze" > /tmp/kaze-p39-mqtt-live.out 2> /tmp/kaze-p39-mqtt-live.err; then
        if grep -q "OK mqtt_live" /tmp/kaze-p39-mqtt-live.out /tmp/kaze-p39-mqtt-live.err; then ok "mqtt live"; else bad "mqtt live output"; cat /tmp/kaze-p39-mqtt-live.out /tmp/kaze-p39-mqtt-live.err; fi
    else
        bad "mqtt live"
        cat /tmp/kaze-p39-mqtt-live.out /tmp/kaze-p39-mqtt-live.err
    fi
else
    bad "mqtt peer port"
    cat /tmp/kaze-p39-mqtt.err
fi

REDIS_BIN=""
if command -v redis-server >/dev/null 2>&1; then REDIS_BIN=$(command -v redis-server)
elif [ -x /opt/homebrew/bin/redis-server ]; then REDIS_BIN=/opt/homebrew/bin/redis-server
fi
if [ -n "$REDIS_BIN" ]; then
    REDIS_PORT=$(python3 - <<'PY'
import socket
s = socket.socket(); s.bind(("127.0.0.1", 0)); print(s.getsockname()[1]); s.close()
PY
)
    "$REDIS_BIN" --port "$REDIS_PORT" --bind 127.0.0.1 --save "" --appendonly no --daemonize no >/tmp/kaze-p39-redis.log 2>&1 &
    REDIS_PID=$!
    ready=0
    for _ in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20; do
        if command -v redis-cli >/dev/null 2>&1 && redis-cli -h 127.0.0.1 -p "$REDIS_PORT" ping 2>/dev/null | grep -q PONG; then
            ready=1
            break
        fi
        if [ -x /opt/homebrew/bin/redis-cli ] && /opt/homebrew/bin/redis-cli -h 127.0.0.1 -p "$REDIS_PORT" ping 2>/dev/null | grep -q PONG; then
            ready=1
            break
        fi
        sleep 0.1
    done
    if [ "$ready" -eq 1 ]; then
        if KAZE_REDIS_PORT="$REDIS_PORT" "$KAZE" run "$ROOT/tests/ext/redis_live_test.kaze" > /tmp/kaze-p39-redis-live.out 2> /tmp/kaze-p39-redis-live.err; then
            if grep -q "OK redis_live" /tmp/kaze-p39-redis-live.out /tmp/kaze-p39-redis-live.err; then ok "redis live"; else bad "redis live output"; cat /tmp/kaze-p39-redis-live.out /tmp/kaze-p39-redis-live.err; fi
        else
            bad "redis live"
            cat /tmp/kaze-p39-redis-live.out /tmp/kaze-p39-redis-live.err
        fi
    else
        bad "redis-server start"
        cat /tmp/kaze-p39-redis.log
    fi
else
    echo "plan39-gates: redis-server absent; live Redis suite skipped"
    ok "redis live skipped"
fi

echo "== ASan/UBSan =="
if "$KAZE" run --asan "$ROOT/tests/ext/media_test.kaze" > /tmp/kaze-p39-asan-media.out 2> /tmp/kaze-p39-asan-media.err; then
    if grep -q "OK media" /tmp/kaze-p39-asan-media.out /tmp/kaze-p39-asan-media.err; then ok "asan media"; else bad "asan media output"; cat /tmp/kaze-p39-asan-media.out /tmp/kaze-p39-asan-media.err; fi
else
    bad "asan media"
    cat /tmp/kaze-p39-asan-media.out /tmp/kaze-p39-asan-media.err
fi
if [ -n "${REDIS_PORT:-}" ]; then
    if KAZE_REDIS_PORT="$REDIS_PORT" "$KAZE" run --asan "$ROOT/tests/ext/redis_live_test.kaze" > /tmp/kaze-p39-asan-redis.out 2> /tmp/kaze-p39-asan-redis.err; then
        if grep -q "OK redis_live" /tmp/kaze-p39-asan-redis.out /tmp/kaze-p39-asan-redis.err; then ok "asan redis live"; else bad "asan redis live output"; cat /tmp/kaze-p39-asan-redis.out /tmp/kaze-p39-asan-redis.err; fi
    else
        bad "asan redis live"
        cat /tmp/kaze-p39-asan-redis.out /tmp/kaze-p39-asan-redis.err
    fi
fi

echo "== isolation =="
if nm "$KAZE" | grep -E 'sqlite3_|deflate|png_|avformat_|SSL_|sodium_|LZ4_|Brotli|lzma_|BZ2_|TIFF' >/dev/null; then
    bad "core isolation"
else
    ok "core isolation"
fi
if cc -std=c99 -DKAZE_NO_HEAP -I "$ROOT/dist" -c "$ROOT/dist/kaze_kir_rt.c" -o /tmp/kaze-p39-noheap.o; then
    ok "KAZE_NO_HEAP"
else
    bad "KAZE_NO_HEAP"
fi

echo "== ensure-gate =="
python3 "$ROOT/scripts/ensure-gate.py" --check >/tmp/kaze-p39-ensure.out 2>/tmp/kaze-p39-ensure.err || true
if grep -E 'archive/|compiler/(codegen|ir|qbe_codegen)\.kaze' /tmp/kaze-p39-ensure.out /tmp/kaze-p39-ensure.err >/dev/null; then
    bad "ensure-gate archived noise"
    cat /tmp/kaze-p39-ensure.out /tmp/kaze-p39-ensure.err
else
    ok "ensure-gate live tree"
fi

echo "== leftover gates =="
if bash "$ROOT/scripts/ext-gates.sh"; then ok "ext-gates"; else bad "ext-gates"; fi
if bash "$ROOT/scripts/plan37-gates.sh"; then ok "plan37-gates"; else bad "plan37-gates"; fi
if bash "$ROOT/scripts/plan38-gates.sh"; then ok "plan38-gates"; else bad "plan38-gates"; fi

echo
echo "plan39-gates: $pass passed, $fail failed"
[ "$fail" -eq 0 ]
