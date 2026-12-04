#!/usr/bin/env bash
# bytecode-text-check.sh -- DRV-F-4: a text constant larger than the module
# writer's field cap is a diagnostic, not a truncated payload with a length
# prefix that no longer matches it.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BIN=${KAZE_BIN:-$ROOT/bin/kaze}
PYTHON=${PYTHON:-python3}
[ -x "$BIN" ] || { echo "bytecode-text-check: no binary at $BIN" >&2; exit 2; }

WORK=$(mktemp -d "${TMPDIR:-/tmp}/kaze-bc-text.XXXXXX")
trap 'rm -rf "$WORK"' EXIT
fail=0
ok() { printf 'PASS  %s\n' "$1"; }
bad() { printf 'FAIL  %s\n' "$1"; fail=1; }

"$PYTHON" - "$WORK/too_long.kaze" "$WORK/at_cap.kaze" <<'PY'
import sys
too_long, at_cap = sys.argv[1], sys.argv[2]
open(too_long, "w").write('action main() -> text:\n    return "%s"\n' % ("a" * 100001))
open(at_cap, "w").write('action main() -> text:\n    return "%s"\n' % ("a" * 99999))
PY

if out=$("$BIN" compile "$WORK/too_long.kaze" 2>&1); then
    bad "compile accepted a 100001-byte text constant"
else
    case $out in
        *E_KAZE_BYTECODE_TEXT*) ok "a too-long text constant is E_KAZE_BYTECODE_TEXT" ;;
        *) bad "the too-long text constant failed without a specific diagnostic"; printf '%s\n' "$out" | head -3 | sed 's/^/    /' ;;
    esac
fi

if out=$("$BIN" compile "$WORK/at_cap.kaze" 2>&1); then
    case $out in
        *[!0-9a-fA-F]*) bad "the module output is not lowercase hex" ;;
        *) ok "a 99999-byte text constant still compiles" ;;
    esac
else
    bad "compile rejected a 99999-byte text constant"
    printf '%s\n' "$out" | head -3 | sed 's/^/    /'
fi

exit "$fail"
