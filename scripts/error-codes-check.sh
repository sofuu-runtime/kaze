#!/usr/bin/env bash
# error-codes-check.sh -- the compiler's E_ codes must be in the catalogue
# (A-5).
#
# The catalogue generator lives beside the JS/Rust drivers, in the repository
# root; --check fails when a code in kaze/compiler/*.kaze is missing from
# docs/ERROR_CODES.md and src/error_codes.json. The gate never regenerates in
# place: a stale catalogue is a failure, not a silent rewrite.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
GEN="$ROOT/../scripts/gen-error-codes.py"
[ -f "$GEN" ] || { echo "error-codes-check: no generator at $GEN" >&2; exit 2; }
python3 "$GEN" --check
