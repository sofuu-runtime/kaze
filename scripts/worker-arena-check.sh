#!/usr/bin/env bash
# scripts/worker-arena-check.sh -- parallel workers allocate in their own arena.
#
# Each parallel slice carries a 4 MiB heap arena. It used to be created and
# adopted but never installed as the thread's allocation home, so every worker
# bumped the main arena cursor: allocations aliased, results were wrong, and the
# process segfaulted under load. The check runs a worker that allocates a list
# per element under ThreadSanitizer: a shared cursor is a reported data race,
# while a per-thread home is silent.
#
#   bash scripts/worker-arena-check.sh
set -u
cd "$(dirname "$0")/.." || exit 2

ROOT=$(pwd)
CC=${CC:-cc}
FIXTURE="$ROOT/tests/parallel/test_worker_arena.kaze"
TMP=$(mktemp -d "${TMPDIR:-/tmp}/kaze-worker-arena.XXXXXX") || exit 2
trap 'rm -rf "$TMP"' EXIT

if [ -n "$(printenv KAZE_BIN)" ]; then
    KAZE=$(printenv KAZE_BIN)
else
    KAZE="$TMP/kaze"
    if ! "$CC" -O1 -w -I "$ROOT/dist" "$ROOT/dist/kaze.c" \
            "$ROOT/dist/kaze_rt.c" -lm -o "$KAZE" 2> "$TMP/build.err"; then
        echo "worker-arena-check: could not build the compiler from dist/" >&2
        head -5 "$TMP/build.err" >&2
        exit 2
    fi
fi
[ -x "$KAZE" ] || { echo "worker-arena-check: $KAZE is not executable" >&2; exit 2; }
[ -f "$FIXTURE" ] || { echo "worker-arena-check: $FIXTURE is missing" >&2; exit 2; }

if ! "$KAZE" emit-c "$FIXTURE" > "$TMP/worker.c" 2> "$TMP/emit.err"; then
    echo "worker-arena-check: emit-c refused the fixture" >&2
    head -5 "$TMP/emit.err" >&2
    exit 1
fi

if ! "$CC" -fsanitize=thread -g -O1 -w -I "$ROOT/dist" "$TMP/worker.c" \
        "$ROOT/dist/kaze_rt.c" -lm -o "$TMP/worker" 2> "$TMP/cc.err"; then
    echo "worker-arena-check: ThreadSanitizer build failed" >&2
    head -8 "$TMP/cc.err" >&2
    exit 1
fi

out=$(KAZE_PARALLEL_WORKERS=8 TSAN_OPTIONS='halt_on_error=0' \
      "$TMP/worker" 2> "$TMP/run.err")
rc=$?
if [ "$out" != "0" ]; then
    echo "worker-arena-check: worker results were corrupted (printed '$out')" >&2
    head -10 "$TMP/run.err" >&2
    exit 1
fi
if [ "$rc" -ne 0 ]; then
    echo "worker-arena-check: the program exited $rc" >&2
    head -10 "$TMP/run.err" >&2
    exit 1
fi
if grep -q 'WARNING: ThreadSanitizer' "$TMP/run.err"; then
    echo "worker-arena-check: workers still race on shared state" >&2
    grep -m1 -A 12 'WARNING: ThreadSanitizer' "$TMP/run.err" >&2
    exit 1
fi
if grep -q 'FATAL: ThreadSanitizer' "$TMP/run.err"; then
    echo "worker-arena-check: ThreadSanitizer could not run" >&2
    head -10 "$TMP/run.err" >&2
    exit 1
fi

echo "worker-arena-check: 8 workers allocated independently, no TSan reports"
