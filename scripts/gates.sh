#!/usr/bin/env bash
# gates.sh -- every Phase 8-10 gate in one command, with no Rust toolchain.
#
# Phase 10 removed the Rust engine, so every claim below is checked against the
# self-hosted compiler, the frozen reference data in scripts/selftest/, or the runtime
# itself. Each gate prints PASS/FAIL with its summary line; the exit status is 0 only
# when every gate passed.
#
#   bash scripts/gates.sh            # all gates, with dated waivers applied
#   bash scripts/gates.sh --strict   # ignore the waiver file
#   bash scripts/gates.sh --list     # names only
set -u
cd "$(dirname "$0")/.." || exit 2
ROOT=$(pwd)
FAILED=0
COUNT=0
WAIVED=0
STRICT=0
if [ "${1:-}" = '--strict' ]; then STRICT=1; fi

# A waiver is an exact gate name, a date and a reason in scripts/gates.waivers.
# It never skips the gate: the gate runs, its output is logged, and only the
# exit status is waived. `--strict` ignores the file.
waived_reason() {
    [ -f scripts/gates.waivers ] || return 0
    awk -F'|' -v want="$1" '
        /^[[:space:]]*#/ { next }
        NF >= 3 {
            gate = $1; sub(/^[[:space:]]+/, "", gate); sub(/[[:space:]]+$/, "", gate)
            if (gate == want) {
                reason = $3; sub(/^[[:space:]]+/, "", reason); sub(/[[:space:]]+$/, "", reason)
                print reason
                exit
            }
        }
    ' scripts/gates.waivers
}

run() {
    name=$1
    shift
    COUNT=$((COUNT + 1))
    printf '%-32s' "$name"
    reason=$(waived_reason "$name")
    if out=$("$@" 2>&1); then
        summary=$(printf '%s' "$out" | grep -E 'summary|agree|match|valid|checks|current|OK|PASS|failures|formatted' | tail -1 | cut -c1-62)
        echo "PASS  $summary"
    else
        # Keep the whole output: the last five lines are rarely the reason, and a
        # flaky gate cannot be diagnosed from a truncation.
        LOGDIR=${KAZE_GATE_LOGS:-/tmp/kaze-gates}
        mkdir -p "$LOGDIR" 2>/dev/null || true
        log="$LOGDIR/$(printf '%s' "$name" | tr -c 'a-zA-Z0-9._-' '_').log"
        printf '%s\n' "$out" > "$log" 2>/dev/null || true
        if [ -n "$reason" ] && [ "$STRICT" -eq 0 ]; then
            WAIVED=$((WAIVED + 1))
            echo "WAIVED  $reason"
        else
            FAILED=$((FAILED + 1))
            echo 'FAIL'
        fi
        printf '%s\n' "$out" | tail -5 | sed 's/^/    /'
        printf '    (full output: %s)\n' "$log"
    fi
}

if [ "${1:-}" = '--list' ]; then
    sed -n "s/^run '\([^']*\)'.*/\1/p" "$0"
    exit 0
fi

run 'bootstrap + fixed point' bash scripts/kaze-bootstrap-verify.sh
run 'corpus shape' bash scripts/fixture-check.sh
run 'numeric literals' bash scripts/literal-check.sh
run 'unit constants' env KAZE_BIN="$ROOT/bin/kaze" python3 scripts/unit-check.py
run 'piped stdin growth' bash scripts/stdin-check.sh
run 'runtime substrate' bash scripts/runtime-substrate-check.sh
run 'runtime safety' bash scripts/rt-check.sh
run 'worker arenas' bash scripts/worker-arena-check.sh
run 'multi-file modules (phase 13)' bash scripts/module-gates.sh
run 'library import graph' python3 scripts/lib-dep-gate.py
run 'library coverage' python3 scripts/lib-coverage.py
run 'guardrail verdicts' bash scripts/guardrail-check.sh
run 'error code catalogue' bash scripts/error-codes-check.sh
run 'ensure ratchet' python3 scripts/ensure-gate.py --check
run 'repl needs header' bash scripts/repl-needs-check.sh
run 'stdlib honesty' bash scripts/stdlib-honesty-check.sh
run 'mem-guard tree kill' bash scripts/mem-guard-check.sh
run 'fiber hook bytecode' bash scripts/fiber-hook-check.sh
run 'module diagnostic comments' bash scripts/module-comment-check.sh
run 'module tag collision' bash scripts/tag-collision-check.sh
run 'release fmt comments' bash scripts/release-fmt-check.sh
run 'embed path door' bash scripts/embed-path-check.sh
run 'test driver' bash scripts/test-driver-check.sh
run 'verdict parity' bash scripts/golden-check.sh
run 'bytecode writer' env KAZE_BIN="$ROOT/bin/kaze" python3 scripts/bytecode-check.py
run 'bytecode text cap' bash scripts/bytecode-text-check.sh
run 'conformance harness' bash scripts/self-test.sh
run 'interactive LSP' env KAZE_BIN="$ROOT/bin/kaze" python3 scripts/host-lsp-smoke.py "$ROOT/bin/kaze-host"
run 'hostile client' env KAZE_BIN="$ROOT/bin/kaze" python3 scripts/host-hostile.py "$ROOT/bin/kaze-host"
run 'batch LSP' python3 scripts/lsp-smoke.py --build
run 'standard library suites' bash scripts/stdlib-test.sh
run 'arena-only allocation' bash scripts/alloc-audit.sh
run 'json vs cpython (rfc 8259)' python3 scripts/json-conformance-diff.py
run 'hardware buses (phase 14)' bash scripts/phase14-gates.sh
run 'formal verification (phase 16)' bash scripts/phase16-gates.sh
run 'unboxing, views, dce (phase 17)' env KAZE_P17_SKIP_FIXPOINT=1 bash scripts/phase17-gates.sh
run 'pkg, DAP, registries (phase 20)' bash scripts/phase20-gates.sh
run 'agents, ffi, gpu (phase 18)' bash scripts/phase18-gates.sh
run 'wasm target + playground (phase 21)' bash scripts/phase21-gates.sh
run 'memory budgets (plan 17)' bash scripts/memory-gates.sh
run 'python parity (plan 19)' bash scripts/phase19/phase19-gates.sh
run 'swarm, silicon, TTA (phase 19)' bash scripts/phase19-gates.sh
run 'dataset prep + file I/O (plan 23)' bash scripts/phase23/phase23-gates.sh
run 'binary I/O + bitplanes (plan 24)' bash scripts/phase24/phase24-gates.sh
run 'ML surface' bash scripts/ml-surface-check.sh
run 'shuffle' bash scripts/shuffle-check.sh
run 'formatter' bash scripts/fmt-check.sh
run 'machine forms' bash scripts/machine-form-check.sh
run 'inline bodies' bash scripts/inline-body-check.sh
run 'migrating formatter' bash scripts/fmt-migrate-check.sh
run 'human syntax (phase 15)' bash scripts/phase15-syntax-gates.sh
run 'QBE type lowering' bash scripts/qbe-type-check.sh
run 'audit wave 5 compiler' python3 scripts/wave5-compiler-check.py
run 'audit wave 5 libraries' python3 scripts/wave5-lib-check.py
run 'audit wave 5 QBE names' python3 scripts/wave5-qbe-check.py
run 'audit wave 5 runtime' python3 scripts/wave5-runtime-check.py
run 'audit wave 6' python3 scripts/wave6-check.py
run 'native backend' bash scripts/backend-diff.sh --full
run 'phase 7 strict gates' bash scripts/phase7-gates.sh
run 'concurrency (phase 13)' bash scripts/phase13-gates.sh
run 'tooling' bash scripts/tooling-smoke.sh
run 'http' python3 scripts/http-smoke.py
run 'parallel' bash scripts/phase7-bench.sh
run 'sitl (phase 15)' bash scripts/phase15-gates.sh
run 'std portability (plan 22)' bash scripts/std-portability-check.sh
run 'dist regenerates itself' bash scripts/regen-dist.sh

echo
if [ "$FAILED" -eq 0 ]; then
    if [ "$WAIVED" -gt 0 ]; then
        echo "gates: $((COUNT - WAIVED)) of $COUNT passed, $WAIVED waived (see scripts/gates.waivers; --strict ignores the waiver)"
    else
        echo "gates: $COUNT of $COUNT passed (no Rust toolchain used)"
    fi
    exit 0
fi
echo "gates: $FAILED of $COUNT failed, $WAIVED waived"
exit 1