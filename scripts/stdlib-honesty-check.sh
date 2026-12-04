#!/usr/bin/env bash
# stdlib-honesty-check.sh -- a suite that prints nothing is a failure
# (TST-F-10), and a failed sanitizer build is a failure, not a skip (TST-F-9).
#
# Both cases run against a temporary directory through KAZE_STDLIB_DIR, so the
# repository's tests/ tree is untouched.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
RUNNER=${KAZE_STDLIB_TEST:-$ROOT/scripts/stdlib-test.sh}
tmp=$(mktemp -d "${TMPDIR:-/tmp}/kaze-stdlib-honesty.XXXXXX")
trap 'rm -rf "$tmp"' EXIT

cat > "$tmp/silent_test.kaze" <<'K'
needs: log
action main() -> num:
    return 0
K

fail=0
if KAZE_STDLIB_DIR="$tmp" bash "$RUNNER" > "$tmp/silent.log" 2>&1; then
    echo "stdlib-honesty-check: a suite with no OK line passed" >&2
    tail -4 "$tmp/silent.log" | sed 's/^/    /' >&2
    fail=1
fi

cat > "$tmp/tiny_test.kaze" <<'K'
needs: log
action main() -> num:
    log.info("OK tiny: 1 checks")
    return 0
K
mkdir -p "$tmp/asan"
cp "$tmp/tiny_test.kaze" "$tmp/asan/tiny_test.kaze"
# CC=false makes only the sanitizer build fail; the normal run still passes.
if KAZE_STDLIB_DIR="$tmp/asan" ASAN=1 CC=false bash "$RUNNER" > "$tmp/asan.log" 2>&1; then
    echo "stdlib-honesty-check: a failed ASan build was recorded as a skip" >&2
    tail -6 "$tmp/asan.log" | sed 's/^/    /' >&2
    fail=1
fi

if [ "$fail" -ne 0 ]; then
    exit 1
fi
echo "stdlib-honesty-check: silent suites and failed sanitizer builds both fail the gate"
