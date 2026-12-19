#!/usr/bin/env bash
# phase18-gates.sh -- acceptance gates for Phase 18.
#
# Phase 18 is the AI-native agent substrate: the canonical GBNF grammar and
# capability schema bridge, lib/agent.kaze and edge RAG, the WebGPU/Vulkan GPU
# backends, and the pure C99 CPython/Node-API host bridges.
#
#   bash scripts/phase18-gates.sh
#   KAZE_COMPLETIONS=64 bash scripts/phase18-gates.sh   # quick run
#   KAZE_GGUF=~/Downloads/foo.gguf bash scripts/phase18-gates.sh
#
# Gates
#   1. grammar drift (E_KAZE_GRAMMAR_DRIFT) and the canonical corpus
#   2. capability schema generator round-trips the closed registry
#   3. lib/agent.kaze stdlib suite (ReAct trace, rollback, budgets)
#   4. lib/rag.kaze stdlib suite (retrieval and bounded context)
#   5. CPython kaze_py bridge: bidirectional capability enforcement
#   6. Node-API kaze_node bridge: bidirectional capability enforcement
#   7. WebGPU/Vulkan forward logits match CPU within 1e-4 f32
#   8. edge RAG + local GGUF inference in the caller arena, ASan-clean, 0 leaks
#   9. 1,000 grammar-constrained completions from a local GGUF: 0 parser failures
#
# No weights are downloaded. Gates 7-9 need a GGUF already on this Mac and are
# reported SKIP when there is none; gate 9 additionally needs a local llama.cpp
# build for constrained sampling. Nothing is reported as a pass without a run.
set -u
cd "$(dirname "$0")/.." || exit 2
ROOT=$(pwd)
TMPBASE=$(printenv TMPDIR 2>/dev/null || true)
if [ -z "$TMPBASE" ]; then TMPBASE=/tmp; fi
TMP=$(mktemp -d "$TMPBASE/kaze-phase18.XXXXXX") || exit 2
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
        printf '%-52s PASS  %s\n' "$GATE_NAME" "$(tail -1 "$GATE_OUT" | cut -c1-70)"
    elif [ "$1" -eq 77 ]; then
        SKIP=$((SKIP + 1))
        printf '%-52s SKIP  %s\n' "$GATE_NAME" "$(tail -1 "$GATE_OUT" | cut -c1-70)"
    else
        FAIL=$((FAIL + 1))
        printf '%-52s FAIL\n' "$GATE_NAME"
        sed 's/^/    /' "$GATE_OUT" | tail -14
    fi
}

# ── local GGUF discovery (never a download) ─────────────────────────────
GGUF=${KAZE_GGUF:-}
if [ -z "$GGUF" ]; then
    for cand in "$HOME/Downloads/SmolLM2-360M-Instruct-Q8_0.gguf" \
                "$HOME/Downloads/Qwen-3-0.6B-Claude-4.7-Opus-Distilled.i1-Q4_K_M.gguf" \
                "$HOME/Downloads/Llama-3.2-1B-Instruct-Q8_0.gguf"; do
        if [ -f "$cand" ]; then GGUF=$cand; break; fi
    done
fi
if [ -z "$GGUF" ] || [ ! -f "$GGUF" ]; then
    GGUF=""
fi
MODEL_BASE=""
if [ -n "$GGUF" ]; then
    case "$GGUF" in
    *.gguf) MODEL_BASE=${GGUF%.gguf} ;;
    *) MODEL_BASE=$GGUF ;;
    esac
fi

# ── 1. grammar drift + canonical corpus ─────────────────────────────────
gate_begin "grammar drift + canonical corpus"
if bash scripts/grammar-check.sh >"$GATE_OUT" 2>&1; then
    gate_end 0
else
    gate_end 1
fi

# ── 2. capability schema generator ──────────────────────────────────────
gate_begin "capability schema generator"
if python3 scripts/cap-schema.py --check >"$GATE_OUT" 2>&1; then
    gate_end 0
else
    gate_end 1
fi

# ── 3. agent stdlib ─────────────────────────────────────────────────────
gate_begin "agent runtime stdlib"
if bash scripts/stdlib-one.sh agent >"$GATE_OUT" 2>&1; then
    gate_end 0
else
    gate_end 1
fi

# ── 4. RAG stdlib ───────────────────────────────────────────────────────
gate_begin "edge RAG stdlib"
if bash scripts/stdlib-one.sh rag >"$GATE_OUT" 2>&1; then
    gate_end 0
else
    gate_end 1
fi

# ── 5/6. CPython and Node-API host bridges ──────────────────────────────
gate_begin "CPython + Node-API FFI bridges"
if bash scripts/build-ffi.sh >"$GATE_OUT" 2>&1; then
    gate_end 0
else
    gate_end 1
fi

# ── 7. WebGPU/Vulkan forward parity ─────────────────────────────────────
gate_begin "WebGPU/Vulkan forward parity (<= 1e-4)"
if [ -z "$GGUF" ]; then
    echo "no local GGUF on this machine" >"$GATE_OUT"
    gate_end 77
else
    parity_ok=1
    parity_lines=0
    backends_ok=0
    if ! "$KAZE" check tests/phase18/gpu_parity.kaze >"$GATE_OUT" 2>&1; then
        parity_ok=0
    fi
    if [ "$parity_ok" -eq 1 ] &&
       "$KAZE" build tests/phase18/gpu_parity.kaze -o "$TMP/gp_cpu" >>"$GATE_OUT" 2>&1 &&
       "$TMP/gp_cpu" --model_base="$MODEL_BASE" >"$TMP/gp_cpu.log" 2>&1; then
        parity_lines=$(grep -c '^\[info\] LOGIT ' "$TMP/gp_cpu.log")
        [ "$parity_lines" -gt 0 ] || parity_ok=0
        for backend in wgpu vulkan; do
            case "$backend" in
            wgpu)
                if [ ! -f /opt/homebrew/opt/wgpu-native/include/webgpu.h ] &&
                   [ ! -f /usr/local/include/webgpu.h ] &&
                   [ ! -f /usr/include/webgpu.h ]; then
                    echo "wgpu-native headers absent; $backend skipped" >>"$GATE_OUT"
                    continue
                fi
                ;;
            vulkan)
                if [ ! -f /opt/homebrew/include/vulkan/vulkan.h ] &&
                   [ ! -f /usr/local/include/vulkan/vulkan.h ] &&
                   [ ! -f /usr/include/vulkan/vulkan.h ]; then
                    echo "Vulkan headers absent; $backend skipped" >>"$GATE_OUT"
                    continue
                fi
                ;;
            esac
            if ! KAZE_GPU=$backend "$KAZE" build tests/phase18/gpu_parity.kaze -o "$TMP/gp_$backend" >>"$GATE_OUT" 2>&1; then
                parity_ok=0
                continue
            fi
            if ! KAZE_GPU=$backend "$TMP/gp_$backend" --model_base="$MODEL_BASE" >"$TMP/gp_$backend.log" 2>&1; then
                parity_ok=0
                continue
            fi
            if python3 - "$TMP/gp_cpu.log" "$TMP/gp_$backend.log" "$backend" >>"$GATE_OUT" 2>&1 <<'PY'
import re
import sys
cpu, gpu, name = sys.argv[1], sys.argv[2], sys.argv[3]
def logits(path):
    out = {}
    for line in open(path, encoding="utf-8", errors="replace"):
        m = re.search(r"LOGIT (\d+) ([-\d.eE+]+)", line)
        if m:
            out[int(m.group(1))] = float(m.group(2))
    return out
a, b = logits(cpu), logits(gpu)
if not a or set(a) != set(b):
    print("%s: logit sets differ (%d vs %d)" % (name, len(a), len(b)))
    sys.exit(1)
worst = max(abs(a[i] - b[i]) for i in a)
print("%s: %d logits, max |diff| = %.3g" % (name, len(a), worst))
sys.exit(0 if worst <= 1e-4 else 1)
PY
            then
                backends_ok=$((backends_ok + 1))
            else
                parity_ok=0
            fi
        done
        if [ "$parity_ok" -eq 1 ] && [ "$backends_ok" -gt 0 ]; then
            echo "CPU and $backends_ok named GPU backend(s) agree within 1e-4 ($parity_lines logits)" >"$GATE_OUT"
        fi
    else
        parity_ok=0
    fi
    if [ "$parity_ok" -eq 1 ] && [ "$backends_ok" -gt 0 ]; then
        gate_end 0
    elif [ "$parity_ok" -eq 1 ]; then
        echo "no WebGPU or Vulkan backend on this host" >>"$GATE_OUT"
        gate_end 77
    else
        gate_end 1
    fi
fi

# ── 8. edge RAG in the caller arena, ASan-clean, 0 leaks ────────────────
gate_begin "edge RAG caller arena (ASan, 0 leaks)"
if [ -z "$GGUF" ]; then
    echo "no local GGUF on this machine" >"$GATE_OUT"
    gate_end 77
else
    rag_ok=1
    if ! "$KAZE" emit-c tests/phase18/rag_edge.kaze >"$TMP/rag.c" 2>>"$GATE_OUT"; then
        rag_ok=0
    fi
    TENSOR_SRCS="dist/kaze_tensor.c dist/kaze_quant.c dist/kaze_gguf.c dist/kaze_llama.c dist/kaze_tokenizer.c dist/kaze_autograd.c dist/kaze_gemm_avx2.c dist/kaze_dataset.c dist/kaze_safetensors.c dist/kaze_image.c dist/kaze_gpu.c"
    if [ "$rag_ok" -eq 1 ] &&
       ! "$CC" -std=c99 -g -O1 -fsanitize=address,undefined -fno-omit-frame-pointer -I dist \
            "$TMP/rag.c" dist/kaze_rt.c dist/kaze_fs.c $TENSOR_SRCS -lm -pthread \
            -o "$TMP/rag_asan" >>"$GATE_OUT" 2>&1; then
        rag_ok=0
    fi
    if [ "$rag_ok" -eq 1 ]; then
        leakopt=detect_leaks=1
        case $(uname -s) in Darwin) leakopt=detect_leaks=0 ;; esac
        if ! KAZE_MODEL_ARENA=268435456 ASAN_OPTIONS="$leakopt" \
             "$TMP/rag_asan" --model_base="$MODEL_BASE" >"$TMP/rag_asan.log" 2>&1; then
            rag_ok=0
            tail -20 "$TMP/rag_asan.log" >>"$GATE_OUT"
        fi
    fi
    if [ "$rag_ok" -eq 1 ]; then
        if ! "$CC" -std=c99 -O2 -w -I dist "$TMP/rag.c" dist/kaze_rt.c dist/kaze_fs.c \
              $TENSOR_SRCS -lm -pthread -o "$TMP/rag_plain" >>"$GATE_OUT" 2>&1; then
            rag_ok=0
        fi
    fi
    if [ "$rag_ok" -eq 1 ]; then
        case $(uname -s) in
        Darwin)
            if ! KAZE_MODEL_ARENA=268435456 leaks --atExit -- "$TMP/rag_plain" \
                 --model_base="$MODEL_BASE" >"$TMP/leaks.log" 2>&1; then
                rag_ok=0
            fi
            if ! grep -q '0 leaks for 0 total leaked bytes' "$TMP/leaks.log"; then
                rag_ok=0
            fi
            tail -4 "$TMP/leaks.log" >>"$GATE_OUT"
            ;;
        *)
            if ! KAZE_MODEL_ARENA=268435456 ASAN_OPTIONS=detect_leaks=1 \
                 "$TMP/rag_asan" --model_base="$MODEL_BASE" >"$TMP/lsan.log" 2>&1; then
                rag_ok=0
            fi
            if grep -q 'LeakSanitizer' "$TMP/lsan.log"; then rag_ok=0; fi
            ;;
        esac
    fi
    if [ "$rag_ok" -eq 1 ]; then
        grep '^\[info\] RAG ' "$TMP/rag_asan.log" | tail -1 >>"$GATE_OUT"
        echo "ASan clean; leak check reports 0 leaks" >>"$GATE_OUT"
        gate_end 0
    else
        gate_end 1
    fi
fi

# ── 9. 1,000 grammar-constrained completions ───────────────────────────
gate_begin "1,000 constrained completions (0 parser failures)"
LLAMA_DIR=${LLAMA_DIR:-$HOME/llama.cpp}
if [ -z "$GGUF" ]; then
    echo "no local GGUF on this machine" >"$GATE_OUT"
    gate_end 77
elif [ ! -f "$LLAMA_DIR/include/llama.h" ] || [ ! -d "$LLAMA_DIR/build/bin" ]; then
    echo "no local llama.cpp build at $LLAMA_DIR (set LLAMA_DIR)" >"$GATE_OUT"
    gate_end 77
else
    gen_ok=1
    if ! "$CC" -O2 -I "$LLAMA_DIR/include" -I "$LLAMA_DIR/ggml/include" \
         scripts/phase18/gen-completions.c -o "$TMP/gen-completions" \
         -L "$LLAMA_DIR/build/bin" -lllama -lggml -lggml-base \
         -Wl,-rpath,"$LLAMA_DIR/build/bin" >"$GATE_OUT" 2>&1; then
        gen_ok=0
    fi
    if [ "$gen_ok" -eq 1 ]; then
        if ! KAZE_COMPLETIONS=${KAZE_COMPLETIONS:-1000} \
             KAZE_GEN_TOKENS=${KAZE_GEN_TOKENS:-96} \
             python3 scripts/phase18/constrained-completions.py \
                 --gen "$TMP/gen-completions" --gguf "$GGUF" --bin "$KAZE" \
                 >"$GATE_OUT" 2>&1; then
            gen_ok=0
        fi
    fi
    if [ "$gen_ok" -eq 1 ]; then
        gate_end 0
    else
        gate_end 1
    fi
fi

echo
if [ "$FAIL" -eq 0 ]; then
    echo "phase18: $PASS passed, $SKIP skipped, $FAIL failed"
    [ "$SKIP" -eq 0 ] || echo "phase18: a SKIP is not a pass; it means this host cannot run the gate"
    exit 0
fi
echo "phase18: $PASS passed, $SKIP skipped, $FAIL failed"
exit 1
