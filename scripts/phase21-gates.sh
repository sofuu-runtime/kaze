#!/usr/bin/env bash
# phase21-gates.sh -- acceptance gates for Phase 21.
#
# Phase 21 is the WebAssembly target and the browser playground: the same
# compiler and VM compiled to wasm with static linear memory, a headless wasm
# verification runner, and the client-side IDE with a WebGL flight twin.
#
#   bash scripts/phase21-gates.sh
#   KAZE_P21_SKIP_BROWSER=1 bash scripts/phase21-gates.sh
#
# Gates
#   1. `--target=wasm32` builds a Kaze program to wasm and it prints exactly
#      what the native binary prints
#   2. the playground wasm artifacts build and kaze.wasm is within the
#      compressed payload budget
#   3. the headless `node` runner compiles the core fixture suite and stdlib
#      suites through kaze.wasm with 0 runtime traps and identical outputs
#   4. stdlib verification suites compiled to wasm32 and executed by Node
#      report exactly the native result
#   5. browser smoke: cold start < 500 ms, panels populate, the classifier and
#      the hover loop run, and the WebGL twin renders
#
# Missing optional toolchains report SKIP, never a pass. No weights or packages
# are downloaded.
set -u
cd "$(dirname "$0")/.." || exit 2
ROOT=$(pwd)
TMPBASE=$(printenv TMPDIR 2>/dev/null || true)
if [ -z "$TMPBASE" ]; then TMPBASE=/tmp; fi
TMP=$(mktemp -d "$TMPBASE/kaze-phase21.XXXXXX") || exit 2
trap 'rm -rf "$TMP"' EXIT
CC=${CC:-cc}
KAZE=${KAZE_BIN:-$ROOT/bin/kaze}
HOST=${KAZE_HOST:-$ROOT/bin/kaze-host}
PASS=0
FAIL=0
SKIP=0

gate_begin() {
    GATE_NAME=$1
    GATE_OUT=$TMP/gate.out
    : > "$GATE_OUT"
}
gate_end() {
    if [ "$1" -eq 0 ]; then
        PASS=$((PASS + 1))
        printf '%-54s PASS  %s\n' "$GATE_NAME" "$(tail -1 "$GATE_OUT" | cut -c1-66)"
    elif [ "$1" -eq 77 ]; then
        SKIP=$((SKIP + 1))
        printf '%-54s SKIP  %s\n' "$GATE_NAME" "$(tail -1 "$GATE_OUT" | cut -c1-66)"
    else
        FAIL=$((FAIL + 1))
        printf '%-54s FAIL\n' "$GATE_NAME"
        sed 's/^/    /' "$GATE_OUT" | tail -14
    fi
}

EMCC=${KAZE_EMCC:-}
if [ -z "$EMCC" ]; then
    if command -v emcc >/dev/null 2>&1; then EMCC=$(command -v emcc)
    elif [ -x "$HOME/emsdk/upstream/emscripten/emcc" ]; then EMCC=$HOME/emsdk/upstream/emscripten/emcc
    fi
fi

# ── 1. --target=wasm32 builds and runs the same program ------------------
gate_begin "wasm32 target builds and matches native output"
cat >"$TMP/hello.kaze" <<'EOF'
action main() -> num:
    let total = 0
    for i in [1, 2, 3, 4]:
        total += i
    return total
EOF
if "$KAZE" build "$TMP/hello.kaze" --target=wasm32 -o "$TMP/hello.wasm" >>"$GATE_OUT" 2>&1; then
    if "$KAZE" build "$TMP/hello.kaze" -o "$TMP/hello-native" >>"$GATE_OUT" 2>&1 &&
       "$TMP/hello-native" >"$TMP/hello.native.out" 2>&1; then
        if command -v wasmtime >/dev/null 2>&1; then
            wasmtime run "$TMP/hello.wasm" >"$TMP/hello.wasm.out" 2>>"$GATE_OUT"
            wasm_rc=$?
        else
            node "$ROOT/scripts/phase21/run-wasi.js" "$TMP/hello.wasm" >"$TMP/hello.wasm.out" 2>>"$GATE_OUT"
            wasm_rc=$?
        fi
        if [ "$wasm_rc" -eq 0 ] && cmp -s "$TMP/hello.native.out" "$TMP/hello.wasm.out"; then
            # The tensor runtime has to cross the wasm target too: same shape
            # program, same printed 8 as the native build.
            tensor_ok=0
            if "$KAZE" build playground/examples/tensor.kaze --target=wasm32 -o "$TMP/tensor.wasm" >>"$GATE_OUT" 2>&1 &&
               "$KAZE" build playground/examples/tensor.kaze -o "$TMP/tensor-native" >>"$GATE_OUT" 2>&1 &&
               "$TMP/tensor-native" >"$TMP/tensor.native.out" 2>&1; then
                if command -v wasmtime >/dev/null 2>&1; then
                    wasmtime run "$TMP/tensor.wasm" >"$TMP/tensor.wasm.out" 2>>"$GATE_OUT"
                else
                    node "$ROOT/scripts/phase21/run-wasi.js" "$TMP/tensor.wasm" >"$TMP/tensor.wasm.out" 2>>"$GATE_OUT"
                fi
                if cmp -s "$TMP/tensor.native.out" "$TMP/tensor.wasm.out"; then tensor_ok=1; fi
                # The step arena is freed and reopened every iteration; the
                # static board layer must reuse its slot or linear memory runs out.
                if [ "$tensor_ok" -eq 1 ] &&
                   "$KAZE" build tests/phase18/wasm_arena.kaze --target=wasm32 -o "$TMP/arena.wasm" >>"$GATE_OUT" 2>&1; then
                    if command -v wasmtime >/dev/null 2>&1; then
                        wasmtime run "$TMP/arena.wasm" >"$TMP/arena.out" 2>>"$GATE_OUT"
                    else
                        node "$ROOT/scripts/phase21/run-wasi.js" "$TMP/arena.wasm" >"$TMP/arena.out" 2>>"$GATE_OUT"
                    fi
                    if [ "$(tr -d '\n' <"$TMP/arena.out")" != "1024" ]; then tensor_ok=0; fi
                else
                    tensor_ok=0
                fi
            fi
            if [ "$tensor_ok" -eq 1 ]; then
                echo "native and wasm32 print $(tr -d '\n' <"$TMP/hello.wasm.out") (scalar), $(tr -d '\n' <"$TMP/tensor.wasm.out") (tensor), 1024 (arena reuse)" >"$GATE_OUT"
                gate_end 0
            else
                echo "the tensor example did not match native output" >>"$GATE_OUT"
                gate_end 1
            fi
        else
            echo "wasm exited $wasm_rc or printed different output" >>"$GATE_OUT"
            diff -u "$TMP/hello.native.out" "$TMP/hello.wasm.out" >>"$GATE_OUT" 2>&1 || true
            gate_end 1
        fi
    else
        echo "the native build or run failed" >>"$GATE_OUT"
        gate_end 1
    fi
else
    echo "the wasm32 build failed" >>"$GATE_OUT"
    gate_end 1
fi

# ── 2. playground wasm artifacts + payload budget ───────────────────────
gate_begin "playground wasm payload (<= 400 KiB compressed)"
if bash scripts/build-playground.sh >"$GATE_OUT" 2>&1; then
    gate_end 0
else
    gate_end 1
fi

# ── 3. headless node runner: kaze.wasm vs native ------------------------
gate_begin "headless kaze.wasm parity (0 traps)"
STDLIB_SUITES=""
for name in dsp ed25519 embeddings heap hmac json map matrix protobuf regex ring sha256 sha512 spatial; do
    STDLIB_SUITES="$STDLIB_SUITES tests/stdlib/${name}_test.kaze"
done
# shellcheck disable=SC2086
if node scripts/phase21/wasm-runner.js --wasm playground/build/kaze-headless.wasm --bin "$KAZE" \
        --fixtures tests/fixtures/strict tests/fixtures/parity --stdlib $STDLIB_SUITES >"$GATE_OUT" 2>&1; then
    gate_end 0
else
    gate_end 1
fi

# ── 4. stdlib suites compiled to wasm32 and run by Node ------------------
gate_begin "stdlib suites execute in wasm32 under Node"
if [ -z "$EMCC" ]; then
    echo "emcc not found" >"$GATE_OUT"
    gate_end 77
else
    ok=1
    suites="hex json vector map text sha256"
    for name in $suites; do
        src="tests/stdlib/${name}_test.kaze"
        if ! "$KAZE" emit-c "$src" >"$TMP/$name.c" 2>>"$GATE_OUT"; then ok=0; break; fi
        # The fixed-memory mode is exercised by gate 1. A stdlib suite is a
        # long run whose allocations a static arena cannot reclaim, so this
        # execution gate uses Emscripten's growable heap arena.
        if ! "$EMCC" -Oz -DKAZE_USE_DOUBLE -DKAZE_NO_SIGNALS -I dist \
             "$TMP/$name.c" dist/kaze_rt.c -lm \
             -sALLOW_MEMORY_GROWTH=1 -sINITIAL_MEMORY=67108864 -sSTACK_SIZE=1048576 \
             -sASSERTIONS=0 -sERROR_ON_UNDEFINED_SYMBOLS=1 -sENVIRONMENT=node \
             -o "$TMP/$name.js" >>"$GATE_OUT" 2>&1; then ok=0; break; fi
        if ! node "$TMP/$name.js" >"$TMP/$name.wasm.out" 2>>"$GATE_OUT"; then ok=0; break; fi
        if ! "$HOST" run "$src" --ticks 8 >"$TMP/$name.native.out" 2>>"$GATE_OUT"; then ok=0; break; fi
        if ! diff -q <(sed 's/^\[info\] //' "$TMP/$name.native.out" | grep -v '^0$') \
                     <(sed 's/^\[info\] //' "$TMP/$name.wasm.out" | grep -v '^0$') >/dev/null; then
            echo "$name: wasm output differs from native" >>"$GATE_OUT"
            diff -u "$TMP/$name.native.out" "$TMP/$name.wasm.out" >>"$GATE_OUT" 2>&1 || true
            ok=0
            break
        fi
    done
    if [ "$ok" -eq 1 ]; then
        echo "wasm32 and native agree on: $suites" >"$GATE_OUT"
        gate_end 0
    else
        gate_end 1
    fi
fi

# ── 5. browser playground smoke -----------------------------------------
gate_begin "browser playground smoke (< 500 ms cold start)"
if [ "${KAZE_P21_SKIP_BROWSER:-0}" = "1" ]; then
    echo "skipped by KAZE_P21_SKIP_BROWSER" >"$GATE_OUT"
    gate_end 77
elif ! command -v node >/dev/null 2>&1; then
    echo "node not found" >"$GATE_OUT"
    gate_end 77
elif ! NODE_PATH="$(npm root -g 2>/dev/null)" node -e "require('playwright')" >/dev/null 2>&1; then
    echo "playwright is not installed (set NODE_PATH to its global modules)" >"$GATE_OUT"
    gate_end 77
else
    PORT=$((18000 + ($$ % 1000)))
    python3 -m http.server -d playground "$PORT" >"$TMP/http.log" 2>&1 &
    SERVER=$!
    # Wait for the server socket instead of sleeping a fixed time.
    ready=0
    for _ in 1 2 3 4 5 6 7 8 9 10; do
        if curl -s -o /dev/null "http://127.0.0.1:$PORT/"; then ready=1; break; fi
        sleep 0.2
    done
    smoke_rc=1
    if [ "$ready" -eq 1 ]; then
        NODE_PATH="$(npm root -g 2>/dev/null)" node scripts/phase21/playground-smoke.js \
            --url "http://127.0.0.1:$PORT/" >"$GATE_OUT" 2>&1
        smoke_rc=$?
    else
        echo "the local playground server did not start" >"$GATE_OUT"
    fi
    kill "$SERVER" 2>/dev/null
    wait "$SERVER" 2>/dev/null
    if [ "$smoke_rc" -eq 0 ]; then
        gate_end 0
    elif [ "$smoke_rc" -eq 77 ]; then
        gate_end 77
    else
        gate_end 1
    fi
fi

echo
if [ "$FAIL" -eq 0 ]; then
    echo "phase21: $PASS passed, $SKIP skipped, $FAIL failed"
    [ "$SKIP" -eq 0 ] || echo "phase21: a SKIP is not a pass; it means this host cannot run the gate"
    exit 0
fi
echo "phase21: $PASS passed, $SKIP skipped, $FAIL failed"
exit 1
