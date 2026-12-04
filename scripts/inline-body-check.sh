#!/usr/bin/env bash
# inline-body-check.sh -- FE-F-4: a body written on the same line as its colon
# is a parse error, not an empty body that changes the program's meaning.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BIN=${KAZE_BIN:-$ROOT/bin/kaze}
[ -x "$BIN" ] || { echo "inline-body-check: no binary at $BIN" >&2; exit 2; }

WORK=$(mktemp -d "${TMPDIR:-/tmp}/kaze-inline.XXXXXX")
trap 'rm -rf "$WORK"' EXIT
fail=0
ok() { printf 'PASS  %s\n' "$1"; }
bad() { printf 'FAIL  %s\n' "$1"; fail=1; }

cat >"$WORK/inline_routine.kaze" <<'EOF'
action main() -> num: return 1
EOF

cat >"$WORK/inline_if.kaze" <<'EOF'
action main() -> num:
    let n = 0
    if n == 0: n = 1
    return n
EOF

cat >"$WORK/indented.kaze" <<'EOF'
action main() -> num:
    return 1
EOF

for name in inline_routine inline_if; do
    if out=$("$BIN" check "$WORK/$name.kaze" 2>&1); then
        bad "$name was accepted"
        printf '%s\n' "$out" | sed 's/^/    /' | head -4
    else
        case $out in
            *E_KAZE_PARSE*) ok "$name is a parse error" ;;
            *) bad "$name failed without E_KAZE_PARSE"; printf '%s\n' "$out" | sed 's/^/    /' ;;
        esac
    fi
done

if "$BIN" check "$WORK/indented.kaze" >/dev/null 2>&1; then
    ok "an indented body still checks"
else
    bad "an indented body no longer checks"
fi

exit "$fail"
