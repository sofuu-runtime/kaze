#!/usr/bin/env bash
# mem-guard-check.sh -- the wrapper kills the whole tree, not one level
# (TST-F-12).
#
# The child is bash; it starts python, which forks a hog grandchild. The hog
# writes its pid before allocating, so after mem-guard returns the gate can ask
# whether the grandchild is still alive. The old wrapper killed only bash's
# direct children, leaving the hog running past the ceiling.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
GUARD=${KAZE_MEM_GUARD:-$ROOT/scripts/mem-guard.sh}
tmp=$(mktemp -d "${TMPDIR:-/tmp}/kaze-mem-guard.XXXXXX")
trap 'rm -rf "$tmp"' EXIT

cat > "$tmp/hog.py" <<'PY'
import os, sys, time

pid = os.fork()
if pid == 0:
    # The grandchild: record the pid, then hold a large resident set.
    open(sys.argv[1], "w").write(str(os.getpid()))
    block = bytearray(220 * 1024 * 1024)
    for i in range(0, len(block), 4096):
        block[i] = 1
    time.sleep(30)
    os._exit(0)
time.sleep(30)
PY

set +e
KAZE_MEM_NO_LOCK=1 bash "$GUARD" --limit-mb 80 -- \
    bash -c "python3 '$tmp/hog.py' '$tmp/hog.pid'; :" > "$tmp/guard.out" 2>&1
rc=$?
set -e
if [ "$rc" -ne 137 ]; then
    echo "mem-guard-check: expected the wrapper to kill the tree (status 137, got $rc)" >&2
    tail -5 "$tmp/guard.out" | sed 's/^/    /' >&2
    exit 1
fi
if [ ! -s "$tmp/hog.pid" ]; then
    echo "mem-guard-check: the hog never recorded its pid" >&2
    exit 1
fi
hog=$(cat "$tmp/hog.pid")
sleep 1
if kill -0 "$hog" 2>/dev/null; then
    kill -9 "$hog" 2>/dev/null || true
    echo "mem-guard-check: the grandchild $hog survived the ceiling" >&2
    exit 1
fi
echo "mem-guard-check: the ceiling kills the whole process tree, grandchild included"
