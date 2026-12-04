#!/usr/bin/env bash
# guardrail-check.sh -- a reject path must return, not fall through (LIB2-F-6).
#
# The filter is a host capability, so the C host cannot run it without a policy
# backend. The defect the audit found is structural: `policy.reject(...)` was a
# statement, so execution continued into `policy.allow(...)`. Every reject and
# allow call must therefore be the expression of a `return`, and the filter must
# contain both verdicts so deleting a branch cannot make the gate pass.
#
# KAZE_GUARDRAIL_FILE points the scan at another copy; that is how the gate was
# proven red against the pre-fix file.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BIN=${KAZE_BIN:-$ROOT/bin/kaze}
SRC=${KAZE_GUARDRAIL_FILE:-$ROOT/lib/guardrail.kaze}

python3 - "$SRC" <<'PY'
import re
import sys

path = sys.argv[1]
lines = open(path, encoding="utf-8").read().splitlines()
rejects = allows = returned_rejects = returned_allows = 0
bad = []
for n, line in enumerate(lines, 1):
    if "policy.reject(" in line:
        rejects += 1
        if "return policy.reject(" in line:
            returned_rejects += 1
        else:
            bad.append((n, "policy.reject is not returned", line.strip()))
    if "policy.allow(" in line:
        allows += 1
        if "return policy.allow(" in line:
            returned_allows += 1
        else:
            bad.append((n, "policy.allow is not returned", line.strip()))
if rejects == 0:
    bad.append((0, "the filter no longer rejects anything", path))
if allows == 0:
    bad.append((0, "the filter no longer allows anything", path))
for n, why, text in bad:
    where = "line %d" % n if n else "file"
    print("guardrail-check: %s: %s: %s" % (where, why, text), file=sys.stderr)
if bad:
    sys.exit(1)
print("guardrail-check: %d reject and %d allow verdicts all return" % (returned_rejects, returned_allows))
PY

"$BIN" check "$ROOT/tests/coverage/guardrail.kaze" >/dev/null
echo "guardrail-check: the coverage probe checks"
