#!/usr/bin/env bash
# error-codes-check.sh -- every compiler E_ code must be in the catalogue
# (A-5).
#
# The generator is part of this repository and reads compiler/*.kaze, so the
# gate has no dependency on a file outside the tree. --check never rewrites:
# a stale catalogue is a failure, not a silent regeneration.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
python3 "$ROOT/scripts/gen-error-codes.py" --check
