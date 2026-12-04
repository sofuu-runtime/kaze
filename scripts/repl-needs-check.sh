#!/usr/bin/env bash
# repl-needs-check.sh -- the REPL recognises both needs spellings (TST-F-11).
#
# The injection test ran `grep '^[[:space:]]*needs:'`, so a session that already
# declared `needs log` (the accepted no-colon form) got a second `needs: log`
# header injected. The gate evaluates the script's own needs_block function on
# all three inputs; KAZE_REPL_FILE points it at a scratch copy for the red proof.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
REPL=${KAZE_REPL_FILE:-$ROOT/scripts/kaze-repl.sh}
[ -f "$REPL" ] || { echo "repl-needs-check: no $REPL" >&2; exit 2; }

fn=$(sed -n '/^needs_block()/,/^}/p' "$REPL")
if [ -z "$fn" ]; then
    echo "repl-needs-check: needs_block is missing from $REPL" >&2
    exit 1
fi
eval "$fn"

session='needs log
action main() -> num:
    return 0'
out=$(needs_block)
if [ -n "$out" ]; then
    echo "repl-needs-check: a session with 'needs log' got an injected header" >&2
    printf '%s\n' "$out" | sed 's/^/    /' >&2
    exit 1
fi

session='  needs: log
action main() -> num:
    return 0'
out=$(needs_block)
if [ -n "$out" ]; then
    echo "repl-needs-check: a session with 'needs: log' got an injected header" >&2
    exit 1
fi

session='action main() -> num:
    return 0'
out=$(needs_block)
if [ "$out" != "needs: log" ]; then
    echo "repl-needs-check: a session without a needs declaration got no header" >&2
    exit 1
fi
echo "repl-needs-check: both needs spellings are recognised; a bare session gets the header"
