#!/usr/bin/env bash
# test-driver-check.sh -- BE1-F-7: the co-located test driver must fail when a
# test returns a false value, not only when the process traps.
#
# A test block is a routine: it can `return false` or call `exit_code(n)`
# without hitting a require/guard. The generated driver has to treat that as a
# failure; otherwise `kaze test` prints PASS and exits 0 for a failing suite.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BIN=${KAZE_BIN:-$ROOT/bin/kaze}
[ -x "$BIN" ] || { echo "test-driver-check: no binary at $BIN" >&2; exit 2; }

WORK=$(mktemp -d "${TMPDIR:-/tmp}/kaze-test-driver.XXXXXX")
trap 'rm -rf "$WORK"' EXIT
mkdir -p "$WORK/src"

cat >"$WORK/src/good.kaze" <<'EOF'
test "returns true":
    return true

test "traps on a false require":
    require 2 + 2 == 4

action main() -> num:
    return 0
EOF

cat >"$WORK/src/bad_return.kaze" <<'EOF'
test "returns false":
    return false
EOF

cat >"$WORK/src/bad_exit.kaze" <<'EOF'
test "sets a nonzero exit status":
    exit_code(3)
    return true
EOF

cd "$WORK"
fail=0

if out=$("$BIN" test good 2>&1); then
    printf 'PASS  good test suite\n'
else
    printf 'FAIL  a passing test suite did not pass\n%s\n' "$out"
    fail=1
fi

if out=$("$BIN" test bad_return 2>&1); then
    printf 'FAIL  a test returning false passed\n%s\n' "$out"
    fail=1
else
    case $out in
        *FAIL*bad_return*|*FAIL*"returns false"*) printf 'PASS  a false result fails the suite\n' ;;
        *) printf 'FAIL  the false-result failure was not reported\n%s\n' "$out"; fail=1 ;;
    esac
fi

if out=$("$BIN" test bad_exit 2>&1); then
    printf 'FAIL  a test setting exit_code(3) passed\n%s\n' "$out"
    fail=1
else
    printf 'PASS  a nonzero exit_code fails the suite\n'
fi

exit "$fail"
