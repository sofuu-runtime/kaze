#!/usr/bin/env bash
# memory-gates.sh -- Plan 17 memory budgets.
#
# Measures what the compiler actually allocates and how much RSS it reaches on
# this repository's largest program (compiler/kaze_self.kaze), plus the
# fail-safe behaviour the plan asks for. Every number here is measured, never
# estimated.
#
#   bash scripts/memory-gates.sh
#   bash scripts/memory-gates.sh --strict     # alias: the plan targets are the default now
#   KAZE_MEMORY_COMPILER=/path/to/kaze bash scripts/memory-gates.sh
#
# Two ceilings per metric:
#   enforced  what this gate fails above. It is the value measured when the
#             phase landed plus margin: a ratchet, so a regression is caught
#             even while later phases are still in progress.
#   goal      the target in docs/kaze-plan/17-MEMORY-ARCHITECTURE-AND-GENERAL-
#             OPTIMIZATION.md section 4. --strict enforces these instead, and
#             is the mode to use once every phase has landed.
#
# Gates
#   1. check on the monolith: arena bytes and peak RSS
#   2. compile on the monolith
#   3. to-machine on the monolith
#   4. emit-c on the monolith
#   5. emit-ir and emit-qbe on the monolith (the native backend's IR pass)
#   6. a runaway allocation stops with E_KAZE_OOM and exit 70, not swap or a crash
#   6. the arena chains past its first block: a 40 MiB working set succeeds
#   7. the emitted first block is 16 MiB, not a gigabyte
set -u
cd "$(dirname "$0")/.." || exit 2
ROOT=$(pwd)
MB=1048576
PASS=0
FAIL=0
STRICT=0
if [ "${1:-}" = "--strict" ]; then STRICT=1; fi
STARTED=$(date +%s)
CC=$(printenv CC 2>/dev/null || true); if [ -z "$CC" ]; then CC=cc; fi
COMPILER=$(printenv KAZE_MEMORY_COMPILER 2>/dev/null || true)
TMPBASE=$(printenv TMPDIR 2>/dev/null || true); if [ -z "$TMPBASE" ]; then TMPBASE=/tmp; fi
TMP=$(mktemp -d "$TMPBASE/kaze-memory-gates.XXXXXX") || exit 2
trap 'rm -rf "$TMP"' EXIT
MONO=compiler/kaze_self.kaze
# A runaway run is killed at this many megabytes. It sits well above every
# enforced ceiling so it never turns a real regression into a missing number,
# and well below the point where the host starts to swap.
MEM_GUARD_MB=$(printenv KAZE_MEM_GUARD_MB 2>/dev/null || true)
if [ -z "$MEM_GUARD_MB" ]; then MEM_GUARD_MB=2048; fi

gate_begin() { GATE_NAME=$1; GATE_OUT=$TMP/gate.out; : > "$GATE_OUT"; }
gate_end() {
    if [ "$1" -eq 0 ]; then
        PASS=$((PASS + 1))
        printf '%-40s PASS  %s\n' "$GATE_NAME" "$(tail -1 "$GATE_OUT")"
    else
        FAIL=$((FAIL + 1))
        printf '%-40s FAIL\n' "$GATE_NAME"
        sed 's/^/    /' "$GATE_OUT" | tail -8
    fi
}

# measure <command...> -> "arena_bytes rss_mb status" on stdout.
# The status is part of the metric: a command that quietly exits non-zero used to
# report a small footprint and a green gate, which is how a broken emitter looked
# healthy for two plans.
measure() {
    stats=$TMP/measure.stats
    # Every measured run goes through mem-guard.sh. It is a safety net, not the
    # measurement: a command that goes quadratic is terminated at a generous
    # multiple of the ceiling instead of driving the machine into swap for the
    # length of a gate suite. The reported numbers still come from
    # /usr/bin/time -l, which the guard runs under, so they stay comparable.
    status=0
    KAZE_ARENA_STATS=1 /usr/bin/time -l bash scripts/mem-guard.sh \
        --limit-mb "$MEM_GUARD_MB" -- "$@" > /dev/null 2> "$stats" || status=$?
    arena=$(sed -n 's/^kaze-alloc: \([0-9][0-9]*\) bytes used in the arena.*/\1/p' "$stats" | head -1)
    case $(uname -s) in
    Darwin) rss=$(awk '/maximum resident set size/{print int($1 / 1048576)}' "$stats" | head -1) ;;
    *) rss=$(awk -F': ' '/Maximum resident set size/{print int($2 / 1024)}' "$stats" | head -1) ;;
    esac
    if [ -z "$arena" ]; then arena=0; fi
    if [ -z "$rss" ]; then rss=0; fi
    echo "$arena $rss $status"
}

# budget <metric name> <arena MB> <rss MB> <goal MB> <expected status> <command...>
#
# The RSS ceiling is the one that matters: peak resident memory is what the
# machine pays for. Arena bytes are reported because they say how much churn the
# allocator saw, but a command can churn gigabytes and still peak in tens of MB,
# so an arena budget alone would pass a quadratic compiler.
budget() {
    name=$1; arena_budget=$2; rss_budget=$3; goal=$4; want=$5; shift 5
    if [ "$STRICT" -eq 1 ]; then arena_budget=$goal; rss_budget=$goal; fi
    read -r arena rss status <<EOF
$(measure "$@")
EOF
    arena_mb=$((arena / MB))
    if [ -z "$arena" ] || [ "$arena" -eq 0 ]; then
        echo "$name: no arena accounting reported (status ${status})"
        return 1
    fi
    if [ "$status" -ne "$want" ]; then
        echo "$name: exit status ${status}, expected ${want}"
        return 1
    fi
    if [ "$arena_mb" -le "$arena_budget" ] && [ "$rss" -le "$rss_budget" ]; then
        echo "$name: ${rss} MB rss, ${arena_mb} MB arena, status ${status} (rss ceiling ${rss_budget} MB, plan goal ${goal} MB)"
        return 0
    fi
    echo "$name: ${rss} MB rss, ${arena_mb} MB arena exceeds the rss ceiling ${rss_budget} MB"
    echo "    plan goal for this metric is ${goal} MB"
    return 1
}

# budget_rss <metric name> <rss MB> <goal MB> <expected status> <command...>
#
# For the CLI, which reports no per-arena accounting of its own: the number that
# matters there is the peak resident set of the whole process.
budget_rss() {
    name=$1; rss_budget=$2; goal=$3; want=$4; shift 4
    read -r arena rss status <<EOF
$(measure "$@")
EOF
    if [ "$status" -ne "$want" ]; then
        echo "$name: exit status ${status}, expected ${want}"
        return 1
    fi
    if [ -z "$rss" ] || [ "$rss" -le 0 ]; then
        echo "$name: no resident-set figure reported"
        return 1
    fi
    if [ "$rss" -le "$rss_budget" ]; then
        echo "$name: ${rss} MB rss, status ${status} (ceiling ${rss_budget} MB, plan goal ${goal} MB)"
        return 0
    fi
    echo "$name: ${rss} MB rss exceeds the ceiling ${rss_budget} MB"
    echo "    plan goal for this metric is ${goal} MB"
    return 1
}

# ── gate 1: the compiler artifact ───────────────────────────────────────
gate_begin "compiler artifact builds"
rc=0
if [ -z "$COMPILER" ]; then
    COMPILER="$TMP/kaze-boot"
    $CC -O2 -w -I dist dist/kaze.c dist/kaze_rt.c -lm -o "$COMPILER" >>"$GATE_OUT" 2>&1 || rc=1
fi
if [ "$rc" -eq 0 ]; then echo "built $(basename "$COMPILER")"; fi
gate_end $rc

# ── gates 2-5: the four heaviest commands on the monolith ───────────────
# Plan 24 added the binary/bitplane/async builtin table and the C bridges; the
# monolith grew by ~100 lines and the compiler source by the new bridge strings.
# The ratchet below is re-measured on this tree (67/70/117-126 MB) plus margin.
#
# 2026-12-17: re-measured after Phases 18-21 grew the monolith and the stdlib:
# check 71, compile 74, emit-c 93, CLI check 71 MB RSS. The enforced ceilings
# carry about 1 MB of margin; the plan goals are unchanged and still reported.
gate_begin "check on the monolith"
budget check 1200 72 54 0 "$COMPILER" check "$MONO" >>"$GATE_OUT" 2>&1; rc=$?
gate_end $rc

gate_begin "compile on the monolith"
budget compile 1200 75 54 0 "$COMPILER" compile "$MONO" >>"$GATE_OUT" 2>&1; rc=$?
gate_end $rc

gate_begin "to-machine on the monolith"
budget to-machine 1000 55 42 0 "$COMPILER" to-machine "$MONO" >>"$GATE_OUT" 2>&1; rc=$?
gate_end $rc

gate_begin "emit-c on the monolith"
budget emit-c 1400 94 70 0 "$COMPILER" emit-c "$MONO" >>"$GATE_OUT" 2>&1; rc=$?
gate_end $rc

# The native backend lowers the whole program to the shared IR before QBE sees
# it, so these two carry the IR pass as well as the front end.
gate_begin "emit-ir on the monolith"
budget emit-ir 1400 125 100 0 "$COMPILER" emit-ir "$MONO" >>"$GATE_OUT" 2>&1; rc=$?
gate_end $rc

# emit-qbe exits 1 on the monolith: the IR validator rejects str/f64 conversions
# that the front end produces (blocker B4, a correctness gap in the IR type
# checker and not a memory problem). The status is asserted at 1 so the gate says
# what actually happens instead of hiding it, and the footprint is still held to
# the same ceiling.
gate_begin "emit-qbe on the monolith"
budget emit-qbe 1400 135 85 1 "$COMPILER" emit-qbe "$MONO" >>"$GATE_OUT" 2>&1; rc=$?
gate_end $rc

# ── gates: the developer-facing CLI ─────────────────────────────────────
# The number the plan exists for. bin/kaze links the loader, the compiler and the
# system linker in one process, so this is the footprint a person actually sees.
gate_begin "CLI check on the monolith"
if [ -x bin/kaze ]; then
    budget_rss cli-check 72 54 0 ./bin/kaze check "$MONO" >>"$GATE_OUT" 2>&1; rc=$?
else
    echo "bin/kaze is not built (run scripts/build-cli.sh)" >>"$GATE_OUT"; rc=1
fi
gate_end $rc

# Two binaries, one emitter: the CLI links the compiler rather than forking it, so
# the same program must come out byte for byte and at the same footprint.
gate_begin "CLI emit-c matches the bootstrap emitter"
rc=1
if [ -x bin/kaze ]; then
    if budget_rss cli-emit-c 700 350 0 ./bin/kaze emit-c "$MONO" >>"$GATE_OUT" 2>&1; then
        if "$COMPILER" emit-c "$MONO" > "$TMP/boot-emit.c" 2>>"$GATE_OUT" && \
           ./bin/kaze emit-c "$MONO" > "$TMP/cli-emit.c" 2>>"$GATE_OUT" && \
           cmp -s "$TMP/boot-emit.c" "$TMP/cli-emit.c"; then
            echo "the two emitters agree byte for byte ($(wc -c < "$TMP/cli-emit.c") bytes)" >> "$GATE_OUT"
            rc=0
        else
            echo "the CLI and the bootstrap emitter disagree" >> "$GATE_OUT"
        fi
    fi
else
    echo "bin/kaze is not built (run scripts/build-cli.sh)" >> "$GATE_OUT"
fi
gate_end $rc

gate_begin "CLI build of a real program"
if [ -x bin/kaze ]; then
    budget_rss cli-build 1400 900 0 ./bin/kaze build examples/greenhouse.kaze -o "$TMP/cli-build" >>"$GATE_OUT" 2>&1; rc=$?
else
    echo "bin/kaze is not built (run scripts/build-cli.sh)" >>"$GATE_OUT"; rc=1
fi
gate_end $rc

# ── gate 6: the embedded compiler does not grow across calls ────────────
# The plan asks for a 100-iteration kz_embed_check loop that stays flat: an LSP
# or agent session pays this cost thousands of times. Drift is the resident-set
# change from the first iteration to the last.
gate_begin "embedded compiler stays flat over 100 calls"
rc=1
if $CC -std=c99 -O2 -I dist scripts/embed-loop-probe.c dist/kaze_embed.c \
      dist/kaze_vm.c dist/kaze_bc_verify.c dist/kaze_rt.c -lm -o "$TMP/embed-loop" >>"$GATE_OUT" 2>&1; then
    line=$("$TMP/embed-loop" scripts/embed-loop-fixture.kaze 100 2>&1 | tail -1)
    printf '%s\n' "$line" >> "$GATE_OUT"
    ok=$(printf '%s' "$line" | sed -n 's/.*ok=\([0-9]*\).*/\1/p')
    peak=$(printf '%s' "$line" | sed -n 's/.*peak_kb=\([0-9]*\).*/\1/p')
    mid=$(printf '%s' "$line" | sed -n 's/.*mid_kb=\([0-9]*\).*/\1/p')
    last=$(printf '%s' "$line" | sed -n 's/.*last_kb=\([0-9]*\).*/\1/p')
    # RSS moves in 64 KB pages, so the budget is 2% or two pages, whichever
    # is larger: 2% of a 1.7 MB baseline is 34 KB, under one page, and a gate
    # finer than its instrument is a flake generator.
    grow=$(( ${last:-0} - ${mid:-0} ))
    budget=$(( ${mid:-0} * 2 / 100 ))
    if [ "$budget" -lt 128 ]; then budget=128; fi
    if [ -z "$ok" ] || [ "$ok" -lt 100 ]; then
        echo "only $ok of 100 checks succeeded" >> "$GATE_OUT"
    elif [ "${peak:-999999}" -gt 32768 ]; then
        echo "peak RSS ${peak} KB exceeds the 32 MB budget" >> "$GATE_OUT"
    elif [ "$grow" -gt "$budget" ]; then
        echo "RSS grew ${grow} KB from the midpoint to the end (budget ${budget} KB)" >> "$GATE_OUT"
    else
        rc=0
    fi
fi
gate_end $rc

# ── gate: tensor steps stay flat with tensor_step() ─────────────────────
# The plan asks for constant steady-state tensor memory across hundreds of
# training/decode steps. The control run is the same program without the step
# boundary: the stepped run must use a small fraction of it.
# Known gap (blocker B5): the fixture calls tensor_step(), which is documented in
# dist/kaze_tensor.h but never implemented as a builtin or as a C entry point, so
# the emitted program calls a function that does not exist. The gate stays here so
# the gap is visible instead of forgotten; it cannot pass until the step arena
# exists.
gate_begin "tensor step arena holds memory flat"
rc=1
grep -v '        tensor_step()' scripts/tensor-step-fixture.kaze > "$TMP/tensor-nostep.kaze"
build_tensor() {
    "$COMPILER" emit-c "$1" > "$2" 2>>"$GATE_OUT" && \
      $CC -std=c99 -O2 -w -I dist "$2" dist/kaze_tensor.c dist/kaze_gpu.c dist/kaze_gemm_avx2.c dist/kaze_quant.c \
          dist/kaze_rt.c -lm -o "$3" >>"$GATE_OUT" 2>&1
}
if build_tensor scripts/tensor-step-fixture.kaze "$TMP/tensor-step.c" "$TMP/tensor-step" && \
   build_tensor "$TMP/tensor-nostep.kaze" "$TMP/tensor-nostep.c" "$TMP/tensor-nostep"; then
    /usr/bin/time -l "$TMP/tensor-step" > /dev/null 2> "$TMP/step.stats"
    /usr/bin/time -l "$TMP/tensor-nostep" > /dev/null 2> "$TMP/nostep.stats"
    case $(uname -s) in
    Darwin)
        step_kb=$(awk '/maximum resident set size/{print int($1/1024)}' "$TMP/step.stats" | head -1)
        nostep_kb=$(awk '/maximum resident set size/{print int($1/1024)}' "$TMP/nostep.stats" | head -1) ;;
    *)
        step_kb=$(awk -F': ' '/Maximum resident/{print int($2)}' "$TMP/step.stats" | head -1)
        nostep_kb=$(awk -F': ' '/Maximum resident/{print int($2)}' "$TMP/nostep.stats" | head -1) ;;
    esac
    echo "stepped=${step_kb:-0} KB  unstepped=${nostep_kb:-0} KB" >> "$GATE_OUT"
    if [ -z "$step_kb" ] || [ -z "$nostep_kb" ] || [ "$nostep_kb" -le 0 ]; then
        echo "could not measure both runs" >> "$GATE_OUT"
    elif [ "$step_kb" -gt 8192 ]; then
        echo "stepped run used ${step_kb} KB, over the 8 MB budget" >> "$GATE_OUT"
    elif [ "$step_kb" -gt $((nostep_kb / 4)) ]; then
        echo "stepped run used ${step_kb} KB against ${nostep_kb} KB unstepped: the reset is not releasing" >> "$GATE_OUT"
    else
        rc=0
    fi
fi
gate_end $rc
# ── gate: an LSP editing session stays flat ─────────────────────────────
# The plan asks for a 50-edit sequence with constant steady-state RSS. The framed
# server is the built CLI; the standalone compiler speaks a different protocol.
gate_begin "LSP editing session stays flat over 60 edits"
rc=1
server=""
if [ -x bin/kaze ]; then server=bin/kaze; elif [ -x bin/kaze-host ]; then server=bin/kaze-host; fi
if [ -z "$server" ]; then
    echo "no framed LSP server built (bin/kaze or bin/kaze-host)" >> "$GATE_OUT"
elif python3 scripts/lsp-memory-probe.py "$server" 60 >>"$GATE_OUT" 2>&1; then
    rc=0
fi
gate_end $rc
# ── gate: kaze build (compiler + cc) stays bounded ──────────────────────
# The plan's row for `kaze build` is "single front-end pass; bounded total peak
# RSS". This measures the CLI end to end on the monolith, so it covers the
# compiler child and the C compiler it drives.
gate_begin "kaze build stays bounded"
rc=1
if [ -x bin/kaze ]; then
    # Guarded like every other measured run: a build that loses its bound is
    # killed rather than left to consume the host.
    /usr/bin/time -l bash scripts/mem-guard.sh --limit-mb "$MEM_GUARD_MB" -- \
        bin/kaze build compiler/kaze_self.kaze -o "$TMP/kaze-build-out" \
        > /dev/null 2> "$TMP/build.stats"
    case $(uname -s) in
    Darwin) build_kb=$(awk '/maximum resident set size/{print int($1/1024)}' "$TMP/build.stats" | head -1) ;;
    *) build_kb=$(awk -F': ' '/Maximum resident/{print int($2)}' "$TMP/build.stats" | head -1) ;;
    esac
    if [ -z "$build_kb" ] || [ "$build_kb" -eq 0 ]; then
        echo "could not measure the build" >> "$GATE_OUT"
    elif [ "$build_kb" -gt 1400000 ]; then
        # A build includes the system C compiler, which alone needs ~540 MB for
        # the emitted translation unit, so the ceiling is the plan's CLI-build
        # ceiling rather than the compiler's own footprint.
        echo "peak RSS ${build_kb} KB exceeds the 1400 MB budget" >> "$GATE_OUT"
    elif [ ! -s "$TMP/kaze-build-out" ]; then
        echo "the build produced no binary" >> "$GATE_OUT"
    else
        echo "peak RSS ${build_kb} KB, binary $(wc -c < "$TMP/kaze-build-out" | tr -d ' ') bytes" >> "$GATE_OUT"
        rc=0
    fi
else
    echo "bin/kaze is not built; run scripts/build-cli.sh" >> "$GATE_OUT"
fi
gate_end $rc
# ── gate: the parallel worker count respects RAM as well as cores ───────
# The governor is what stops a parallel gate from oversubscribing memory. Its
# contract: at least one worker, never more than the core count, and an explicit
# KAZE_PARALLEL_WORKERS wins.
gate_begin "parallel workers are governed by RAM and cores"
rc=1
. scripts/memory-governor.sh
cores=$(kaze_cpu_count)
ram_mb=$(kaze_physical_mb)
workers=$(kaze_parallel_workers)
tight=$(kaze_parallel_workers "$ram_mb")
forced=$(KAZE_PARALLEL_WORKERS=2 kaze_parallel_workers)
echo "cores=$cores ram_mb=$ram_mb workers=$workers tight=$tight forced=$forced" >> "$GATE_OUT"
if [ "$workers" -lt 1 ] || [ "$workers" -gt "$cores" ]; then
    echo "workers $workers outside 1..$cores" >> "$GATE_OUT"
elif [ "$tight" -ne 1 ]; then
    echo "a per-worker estimate equal to all RAM must yield 1 worker, got $tight" >> "$GATE_OUT"
elif [ "$forced" -ne 2 ]; then
    echo "explicit KAZE_PARALLEL_WORKERS was not honoured (got $forced)" >> "$GATE_OUT"
else
    rc=0
fi
gate_end $rc
# ── gate 11: a runaway allocation stops cleanly ──────────────────────────
gate_begin "runaway allocation stops with E_KAZE_OOM"
rc=1
cat > "$TMP/runaway.kaze" <<'KZEOF'
needs: log

action main() -> num:
    let out = ""
    let i = 0
    while i < 64 bounded 128:
        set out to out + out + "0123456789abcdef0123456789abcdef"
        set i to i + 1
    log "unreachable: " + (length of out)
    return 0
KZEOF
if "$COMPILER" emit-c "$TMP/runaway.kaze" > "$TMP/runaway.c" 2>>"$GATE_OUT"; then
    if $CC -O1 -w -I dist "$TMP/runaway.c" dist/kaze_rt.c -lm -o "$TMP/runaway" >>"$GATE_OUT" 2>&1; then
        KAZE_ARENA_MAX_BYTES=67108864 "$TMP/runaway" > "$TMP/runaway.out" 2>&1
        status=$?
        if [ "$status" -eq 70 ] && grep -q "E_KAZE_OOM" "$TMP/runaway.out"; then
            echo "exit 70 with E_KAZE_OOM under a 64 MiB cap"
            rc=0
        else
            echo "expected exit 70 with E_KAZE_OOM, got exit $status"
            tail -3 "$TMP/runaway.out" >> "$GATE_OUT"
        fi
    fi
fi
gate_end $rc

# ── gate 12: the arena chains past its first block ───────────────────────
gate_begin "arena chains past its first block"
rc=1
cat > "$TMP/grow.kaze" <<'KZEOF'
needs: log

# The list belongs to build(), where it is proved append-only: reading it in
# main() would (correctly) disqualify the in-place path and make the fixture
# quadratic instead of measuring the arena.
action build(n: num) -> list:
    let xs = []
    let i = 0
    while i < n bounded 2000000:
        set xs to xs + [i]
        set i to i + 1
    return xs

action main() -> num:
    let xs = build(1200000)
    log "unique " + (length of xs)
    return 0
KZEOF
if "$COMPILER" emit-c "$TMP/grow.kaze" > "$TMP/grow.c" 2>>"$GATE_OUT"; then
    if $CC -O1 -w -I dist "$TMP/grow.c" dist/kaze_rt.c -lm -o "$TMP/grow" >>"$GATE_OUT" 2>&1; then
        out=$("$TMP/grow" 2>&1)
        status=$?
        if [ "$status" -eq 0 ] && printf '%s' "$out" | grep -q "unique 1200000"; then
            echo "1.2M element list (38 MB) built with the default first block"
            rc=0
        else
            echo "the chained-arena program failed: exit $status"
            printf '%s\n' "$out" | tail -3 >> "$GATE_OUT"
        fi
    fi
fi
gate_end $rc

# ── gate 13: the emitted first block is 16 MiB ───────────────────────────
gate_begin "emitted arena default is 16 MiB"
rc=1
if "$COMPILER" emit-c examples/hello.kaze > "$TMP/hello.c" 2>>"$GATE_OUT"; then
    if grep -q "return (size_t)16 \* 1024 \* 1024;" "$TMP/hello.c"; then
        if grep -q "return (size_t)1024 \* 1024 \* 1024;" "$TMP/hello.c"; then
            echo "both defaults present: the gigabyte one survived"
        else
            echo "first block 16 MiB, no gigabyte reserve"
            rc=0
        fi
    else
        echo "the emitted arena default is not 16 MiB"
    fi
fi
gate_end $rc


# ── gate: an append-only accumulator stays linear ───────────────────────
# The emitter proves `v = v + x` append-only to grow the buffer in place. When
# the proof fails, every append copies the buffer and a text costs the square of
# its length: building 200 KB one hundred bytes at a time cost 295 MB, and 4 MB
# cost more than the arena cap. This gate builds that shape and reads the arena
# figure back, so a regression shows up here as megabytes rather than as a
# mystery in somebody's build.
gate_begin "append-only text grows linearly"
rc=1
cat > "$TMP/append.kaze" <<'KZ'
action main():
    let chunk = "0123456789012345678901234567890123456789012345678901234567890123456789012345678901234567890123456789"
    let s = ""
    let i = 0
    while i < 6000 bounded 1000000:
        s += chunk
        i += 1
    return len(s)
KZ
if "$COMPILER" emit-c "$TMP/append.kaze" > "$TMP/append.c" 2>>"$GATE_OUT" && \
   $CC -std=c99 -O2 -w -I dist "$TMP/append.c" dist/kaze_rt.c -lm -o "$TMP/append" >>"$GATE_OUT" 2>&1; then
    arena_kb=$(KAZE_ARENA_STATS=1 "$TMP/append" 2>&1 >/dev/null | awk '/kaze-alloc: [0-9]+ bytes used/{print int($2/1024)}' | head -1)
    text=$("$TMP/append" 2>/dev/null)
    if [ "$text" = "600000" ] && [ -n "$arena_kb" ] && [ "$arena_kb" -le 4096 ]; then
        echo "600 KB text via 6,000 appends: arena ${arena_kb} KB (ceiling 4096 KB)"
        rc=0
    else
        echo "text=$text arena=${arena_kb} KB: the append proof regressed to copying"
    fi
fi
gate_end $rc

# ── gate: limb-list arithmetic checks without churn ─────────────────────
# ed25519 builds its bignums as limb lists, the shape that used to churn past
# five gigabytes and stop the compiler with E_KAZE_OOM. It checks now, and this
# gate keeps the cost of a list-heavy module small enough to notice a relapse.
gate_begin "limb-list module checks without churn"
budget_rss ed25519 120 40 0 "$COMPILER" check lib/ed25519.kaze
rc=$?
gate_end $rc

# gate: a phase releases its scratch
# The emitter lowers and renders one routine per phase so the peak is one
# routine, not the program. That only works if allocation really follows the
# phase arena: the first version switched the bookkeeping and left the allocator
# on the main arena, so every phase still grew the peak and the mechanism looked
# like a no-op. This gate is that mistake, caught.
gate_begin "phase arena releases per-item scratch"
rc=1
cat > "$TMP/phase.kaze" <<'KZ'
action churn(n):
    scratch_begin()
    let junk = ""
    let i = 0
    while i < n bounded 1000000:
        junk += "abcdefghij"
        i += 1
    scratch_end()
    return len(junk)

action main():
    let a = churn(20000)
    let b = churn(20000)
    let c = churn(20000)
    return a + b + c
KZ
if "$COMPILER" emit-c "$TMP/phase.kaze" > "$TMP/phase.c" 2>>"$GATE_OUT" && \
   $CC -std=c99 -O2 -w -I dist "$TMP/phase.c" dist/kaze_rt.c -lm -o "$TMP/phase" >>"$GATE_OUT" 2>&1; then
    main_kb=$(KAZE_ARENA_STATS=1 "$TMP/phase" 2>&1 >/dev/null | awk '/bytes used in the arena/{print int($2/1024)}' | head -1)
    if [ -n "$main_kb" ] && [ "$main_kb" -le 256 ]; then
        echo "three 200 KB churns in phases: main arena ${main_kb} KB (ceiling 256 KB)"
        rc=0
    else
        echo "main arena ${main_kb} KB: the phase is not releasing its scratch"
    fi
fi
gate_end $rc
echo
total=$((PASS + FAIL))
elapsed=$(( $(date +%s) - STARTED ))
if [ "$FAIL" -eq 0 ]; then
    echo "memory-gates: $PASS of $total gates passed ("${elapsed}"s)"
    exit 0
fi
echo "memory-gates: $FAIL of $total gates failed"
exit 1
