#!/usr/bin/env bash
# fiber-hook-check.sh -- a yield or spawn inside a when/every hook must make
# `compile` refuse the module (DRV-F-10).
#
# bc_concurrency_line scanned child 2 of every item. A routine keeps its body
# there, but a hook keeps it at child 1, so a fiber inside a hook was invisible
# and the bytecode writer silently dropped the suspension. The gate checks both
# hook kinds and a benign program, so a compiler that simply refuses every
# compile cannot pass.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BIN=${KAZE_BIN:-$ROOT/bin/kaze}
[ -x "$BIN" ] || { echo "fiber-hook-check: no binary at $BIN" >&2; exit 2; }

tmp=$(mktemp -d "${TMPDIR:-/tmp}/kaze-fiber-hook.XXXXXX")
trap 'rm -rf "$tmp"' EXIT

cat > "$tmp/when_yield.kaze" <<'K'
needs: log
when (1 > 0):
    yield
K
cat > "$tmp/when_spawn.kaze" <<'K'
needs: log
fiber worker(n: int) -> int:
    return n
when (1 > 0):
    spawn worker(1) as w
    let r = join w
K
cat > "$tmp/every_spawn.kaze" <<'K'
needs: log
fiber worker(n: int) -> int:
    return n
every 1 seconds:
    spawn worker(2) as w
    let r = join w
K

fail=0
for f in when_yield when_spawn every_spawn; do
    out=$("$BIN" compile "$tmp/$f.kaze" 2>&1) && rc=0 || rc=$?
    if [ "$rc" -eq 0 ] || ! printf '%s' "$out" | grep -q 'E_KAZE_FIBER_BYTECODE'; then
        echo "FAIL $f: compile did not refuse the hook fiber (rc=$rc)" >&2
        printf '%s\n' "$out" | head -3 | sed 's/^/    /' >&2
        fail=1
    fi
done

cat > "$tmp/plain.kaze" <<'K'
action main() -> num:
    return 7
K
if ! "$BIN" compile "$tmp/plain.kaze" >/dev/null 2>&1; then
    echo "FAIL plain: compile refused a program with no fiber" >&2
    fail=1
fi

if [ "$fail" -ne 0 ]; then
    echo "fiber-hook-check: FAIL" >&2
    exit 1
fi
echo "fiber-hook-check: compile refuses yield/spawn in both hook kinds and accepts a plain program"
