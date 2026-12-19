#!/usr/bin/env bash
# build-playground.sh -- build the Phase 21 WebAssembly artifacts.
#
#   bash scripts/build-playground.sh
#
# Produces, under playground/build/:
#   kaze.js + kaze.wasm          the editor's compile/run engine (Web Worker)
#   kaze-inspect.js + .wasm     the AST/C99 inspection engine, loaded lazily
#   kaze-headless.wasm          standalone WASI reactor for scripts/phase21-gates.sh
#
# All three are the same C host (playground/wasm/kaze_wasm_host.c) over the same
# engine: dist/kaze_embed.c, dist/kaze_vm.c, dist/kaze_rt.c and the static
# linear-memory board layer dist/kaze_wasm.c, compiled with -DKAZE_NO_HEAP.
# LTO strips every host entry the export list does not name, which is what
# keeps the editor payload separate from the inspection payload.
#
# The 400 KB acceptance budget applies to the initial kaze.wasm payload (the
# editor's compile/run engine). The inspection module is reported separately:
# it is only fetched when an inspection panel is opened.
#
# No package is downloaded.
set -u
cd "$(dirname "$0")/.." || exit 2
ROOT=$(pwd)
EMCC=${KAZE_EMCC:-}
if [ -z "$EMCC" ]; then
    if command -v emcc >/dev/null 2>&1; then
        EMCC=$(command -v emcc)
    elif [ -x "$HOME/emsdk/upstream/emscripten/emcc" ]; then
        EMCC=$HOME/emsdk/upstream/emscripten/emcc
    fi
fi
[ -n "$EMCC" ] && [ -x "$EMCC" ] || { echo "build-playground: emcc not found (set KAZE_EMCC)" >&2; exit 2; }

OUT=${KAZE_PLAYGROUND_BUILD:-$ROOT/playground/build}
mkdir -p "$OUT" || exit 2

POOL_BYTES=${KAZE_WASM_POOL_BYTES:-50331648}
INITIAL_MEMORY=${KAZE_WASM_MEMORY_BYTES:-100663296}
WASM_OPT=${KAZE_WASM_OPT:-}
if [ -z "$WASM_OPT" ] && [ -x "$HOME/emsdk/upstream/bin/wasm-opt" ]; then
    WASM_OPT=$HOME/emsdk/upstream/bin/wasm-opt
fi

SRCS="$ROOT/playground/wasm/kaze_wasm_host.c $ROOT/dist/kaze_embed.c $ROOT/dist/kaze_vm.c $ROOT/dist/kaze_rt.c $ROOT/dist/kaze_wasm.c"
COMMON="-Oz -flto -DKAZE_NO_HEAP -DKAZE_WASM -DKAZE_USE_DOUBLE -DKAZE_EMBEDDED -I $ROOT/dist \
    -DKAZE_STATIC_POOL_BYTES=$POOL_BYTES \
    -sALLOW_MEMORY_GROWTH=0 -sINITIAL_MEMORY=$INITIAL_MEMORY -sSTACK_SIZE=1048576 \
    -sASSERTIONS=0 -sMALLOC=emmalloc -sERROR_ON_UNDEFINED_SYMBOLS=1"

EXPORT_OUT='_kaze_init","_kaze_last_ok","_kaze_out","_kaze_out_len'
EXPORT_RUN='"_kaze_check","_kaze_compile","_kaze_prepare","_kaze_invoke"'
EXPORT_INSPECT='"_kaze_emit_c","_kaze_to_machine","_kaze_to_human","_kaze_version"'
EXPORT_MALLOC='"_malloc","_free"'

# Export lists are JSON arrays assembled as strings.
RUNTIME_EXPORTS='["_kaze_last_ok","_kaze_out","_kaze_out_len",'"$EXPORT_RUN"','"$EXPORT_MALLOC"']'
INSPECT_EXPORTS='["_kaze_init","_kaze_last_ok","_kaze_out","_kaze_out_len",'"$EXPORT_INSPECT"','"$EXPORT_MALLOC"']'
FULL_EXPORTS='["_kaze_init","_kaze_last_ok","_kaze_out","_kaze_out_len",'"$EXPORT_RUN"','"$EXPORT_INSPECT"','"$EXPORT_MALLOC"']'
EXPORTED_RT="['ccall','cwrap','UTF8ToString','stringToUTF8','lengthBytesUTF8']"

fail=0

# browser_module NAME EXPORTS
browser_module() {
    name=$1
    exports=$2
    echo "build-playground: browser module $name"
    # shellcheck disable=SC2086
    if ! "$EMCC" $COMMON --no-entry -sMODULARIZE=1 -sEXPORT_ES6=1 -sEXPORT_NAME=createKazeModule \
            -sENVIRONMENT=web,worker -sFILESYSTEM=0 \
            -sEXPORTED_RUNTIME_METHODS="$EXPORTED_RT" \
            -sEXPORTED_FUNCTIONS="$exports" \
            $SRCS -lm -o "$OUT/$name.js"; then
        echo "build-playground: $name build FAILED" >&2
        fail=1
        return
    fi
    if [ -n "$WASM_OPT" ] && [ -x "$WASM_OPT" ]; then
        "$WASM_OPT" -Oz --converge --strip-debug --strip-producers --strip-target-features \
            --enable-bulk-memory --enable-bulk-memory-opt --enable-sign-ext \
            --enable-mutable-globals --enable-nontrapping-float-to-int \
            "$OUT/$name.wasm" -o "$OUT/$name.wasm.opt" 2>/dev/null &&
            mv "$OUT/$name.wasm.opt" "$OUT/$name.wasm" || rm -f "$OUT/$name.wasm.opt"
    fi
}

browser_module kaze "$RUNTIME_EXPORTS"
browser_module kaze-inspect "$INSPECT_EXPORTS"

# The tensor classifier is a Kaze program compiled to its own wasm module. It is
# lazy-loaded when the classifier example runs, so it is not part of the initial
# kaze.wasm payload.
echo "build-playground: tensor classifier (classifier.js)"
if [ -x "$ROOT/bin/kaze" ]; then
    if "$ROOT/bin/kaze" emit-c "$ROOT/playground/examples/classifier.kaze" >"$OUT/classifier.c" 2>"$OUT/classifier.log" &&
       "$EMCC" -Oz -DKAZE_USE_DOUBLE -DKAZE_NO_SIGNALS -I "$ROOT/dist" \
            "$OUT/classifier.c" "$ROOT/dist/kaze_rt.c" "$ROOT/dist/kaze_tensor.c" \
            "$ROOT/dist/kaze_quant.c" "$ROOT/dist/kaze_gpu.c" "$ROOT/dist/kaze_gemm_avx2.c" \
            -lm -sALLOW_MEMORY_GROWTH=1 -sINITIAL_MEMORY=67108864 -sSTACK_SIZE=1048576 \
            -sASSERTIONS=0 -sERROR_ON_UNDEFINED_SYMBOLS=1 -sENVIRONMENT=web,worker \
            -sMODULARIZE=1 -sEXPORT_ES6=1 -sEXPORT_NAME=createTensorClassifier \
            -sEXPORTED_RUNTIME_METHODS='["callMain"]' \
            -o "$OUT/classifier.js" >>"$OUT/classifier.log" 2>&1; then
        rm -f "$OUT/classifier.c"
    else
        echo "build-playground: tensor classifier FAILED (see playground/build/classifier.log)" >&2
        fail=1
    fi
else
    echo "build-playground: bin/kaze is missing; skipping the tensor classifier" >&2
fi

echo "build-playground: headless WASI reactor (kaze-headless.wasm)"
# shellcheck disable=SC2086
if ! "$EMCC" $COMMON --no-entry -sSTANDALONE_WASM=1 -sEXPORTED_RUNTIME_METHODS='[]' \
        -sEXPORTED_FUNCTIONS="$FULL_EXPORTS" \
        $SRCS -lm -o "$OUT/kaze-headless.wasm"; then
    echo "build-playground: headless wasm build FAILED" >&2
    exit 1
fi
if [ -n "$WASM_OPT" ] && [ -x "$WASM_OPT" ]; then
    "$WASM_OPT" -Oz --converge --strip-debug --strip-producers --strip-target-features \
        --enable-bulk-memory --enable-bulk-memory-opt --enable-sign-ext \
        --enable-mutable-globals --enable-nontrapping-float-to-int \
        "$OUT/kaze-headless.wasm" -o "$OUT/kaze-headless.wasm.opt" 2>/dev/null &&
        mv "$OUT/kaze-headless.wasm.opt" "$OUT/kaze-headless.wasm" || rm -f "$OUT/kaze-headless.wasm.opt"
fi

measure() {
    f=$1
    label=$2
    raw=$(wc -c <"$f" | tr -d ' ')
    gz=$(gzip -9 -c "$f" | wc -c | tr -d ' ')
    br="n/a"
    if command -v brotli >/dev/null 2>&1; then br=$(brotli -q 11 -c "$f" | wc -c | tr -d ' '); fi
    echo "build-playground: $label $raw bytes raw, $gz gzip, $br brotli" >&2
    printf '%s|%s|%s|%s\n' "$label" "$raw" "$gz" "$br"
}

budget=409600
runtime=$(measure "$OUT/kaze.wasm" kaze.wasm)
inspect=$(measure "$OUT/kaze-inspect.wasm" kaze-inspect.wasm)
measure "$OUT/kaze-headless.wasm" kaze-headless.wasm >/dev/null

runtime_br=$(printf '%s' "$runtime" | cut -d'|' -f4)
runtime_gz=$(printf '%s' "$runtime" | cut -d'|' -f3)
verdict=PASS
# Browsers negotiate brotli for wasm; gzip is the fallback and is reported,
# not silently dropped, when it is larger.
if [ "$runtime_br" != "n/a" ]; then
    if [ "$runtime_br" -gt "$budget" ]; then verdict=FAIL; fi
else
    if [ "$runtime_gz" -gt "$budget" ]; then verdict=FAIL; fi
fi
echo "build-playground: kaze.wasm compressed payload $verdict (budget $budget, brotli $runtime_br, gzip $runtime_gz)"
echo "build-playground: kaze-inspect.wasm is lazy-loaded and outside the initial payload budget"
[ "$fail" -eq 0 ] && [ "$verdict" = PASS ]
