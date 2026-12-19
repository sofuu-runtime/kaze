#!/usr/bin/env bash
# grammar-check.sh -- Phase 15.4: the shipped GBNF accepts the canonical corpus.
#
# The sources in `lib/` and `tests/stdlib/` are the corpus that ships, and they
# are checked where they live. A copy formatted on the way to the validator would
# only prove that the formatter can produce a spelling the grammar accepts; it
# would not prove that the files in the repository are written that way. The gate
# therefore fails when the corpus is not canonical, then validates the
# repository's own files. `dist/grammars/kaze.gbnf` remains the
# constrained-decoding view of the language; the parser and checker stay the
# authority for indentation, scopes and types.
#
# The validator is a packrat reader for the GBNF notation.  llama.cpp's own
# exhaustive validator is exponential on whole source files; see
# scripts/gbnf-validate.py for why ordered choice is sound for this grammar.
#
#   bash scripts/grammar-check.sh
#   KAZE_BIN=/path/to/kaze bash scripts/grammar-check.sh
set -u
cd "$(dirname "$0")/.." || exit 2
ROOT=$(pwd)
BIN=${KAZE_BIN:-$ROOT/bin/kaze}
GRAMMAR=${KAZE_GRAMMAR:-$ROOT/dist/grammars/kaze.gbnf}
PY=${PYTHON:-python3}

[ -x "$BIN" ] || { echo "grammar-check: missing compiler $BIN" >&2; exit 2; }
[ -f "$GRAMMAR" ] || { echo "grammar-check: missing grammar $GRAMMAR" >&2; exit 2; }
command -v "$PY" >/dev/null 2>&1 || { echo "grammar-check: $PY is not available" >&2; exit 2; }

# The drift gate first: the parser's keyword vocabulary, unit lexicon and core
# productions must match the grammar before the corpus is validated against it.
if ! "$PY" "$ROOT/scripts/grammar-check.py" "$@"; then
    echo "E_KAZE_GRAMMAR_DRIFT: scripts/grammar-check.py failed" >&2
    exit 1
fi

# Canonical spelling is the language the grammar documents, so a corpus that the
# formatter would still move is the first failure. `fmt --check` is also the
# idempotence gate: it compares each file against the formatter's output.
if ! "$BIN" fmt --check lib tests/stdlib >/dev/null 2>&1; then
    echo "grammar-check: FAIL - lib/ or tests/stdlib/ is not in canonical form" >&2
    "$BIN" fmt --check lib tests/stdlib >&2
    exit 1
fi

lib_count=$(find lib -name '*.kaze' | wc -l | tr -d ' ')
stdlib_count=$(find tests/stdlib -name '*.kaze' | wc -l | tr -d ' ')

if ! "$PY" "$ROOT/scripts/gbnf-validate.py" "$GRAMMAR" lib/*.kaze tests/stdlib/*.kaze; then
    echo "grammar-check: FAIL - canonical corpus does not match $GRAMMAR" >&2
    exit 1
fi

echo "grammar-check: $lib_count lib + $stdlib_count stdlib sources valid under kaze.gbnf"
