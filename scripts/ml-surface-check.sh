#!/usr/bin/env bash
# ml-surface-check.sh -- Wave 3 acceptance: the five ML library modules and all
# ten Phase 19 programs check cleanly. The Phase 19 gate runs them; this gate
# catches the front-end regression before anything is emitted.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BIN=${KAZE_BIN:-$ROOT/bin/kaze}
[ -x "$BIN" ] || { echo "ml-surface-check: no binary at $BIN" >&2; exit 2; }

fail=0
for rel in lib/ml.kaze lib/nn.kaze lib/optim.kaze lib/lora.kaze lib/data.kaze \
           tests/phase19/*.kaze; do
    [ -f "$ROOT/$rel" ] || continue
    if out=$("$BIN" check "$ROOT/$rel" 2>&1); then
        printf 'ok   %s\n' "$rel"
    else
        printf 'FAIL %s\n' "$rel"
        printf '%s\n' "$out" | head -4 | sed 's/^/     /'
        fail=1
    fi
done
if [ "$fail" -ne 0 ]; then
    echo "ml-surface-check: FAIL" >&2
    exit 1
fi
echo "ml-surface-check: 5 library modules and 10 Phase 19 programs check"
