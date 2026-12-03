#!/usr/bin/env bash
# corpus-gen.sh -- generate the one corpus list the parity harnesses share.
#
# The reference verdicts (scripts/selftest/golden/*.txt) are keyed by basename,
# so the corpus is both the list of programs to check and the proof that every
# golden has exactly one source. golden-check.sh and capture-golden.py read the
# generated file; neither keeps a private glob list, so they cannot disagree.
#
#   bash scripts/corpus-gen.sh          # rewrite scripts/selftest/corpus.txt
#   bash scripts/corpus-gen.sh --check  # exit 1 when the file is stale
set -u
cd "$(dirname "$0")/.." || exit 2

OUT=scripts/selftest/corpus.txt
DIRS="examples examples/missions examples/modular examples/modular/lib tests/fixtures/strict tests/fixtures/parity"

build() {
    for d in $DIRS; do
        [ -d "$d" ] || continue
        find "$d" -maxdepth 1 -name '*.kaze' -type f | LC_ALL=C sort
    done
}

tmp=$(mktemp)
trap 'rm -f "$tmp"' EXIT
build > "$tmp"

# A golden is keyed by basename: two sources with one name would silently
# overwrite each other's verdict.
DUPS=$(sed 's|.*/||; s|\.kaze$||' "$tmp" | LC_ALL=C sort | uniq -d)
if [ -n "$DUPS" ]; then
    echo "corpus-gen: duplicate basenames in the corpus:" >&2
    printf '  %s\n' $DUPS >&2
    exit 1
fi

if [ "${1:-}" = "--check" ]; then
    if diff -q "$tmp" "$OUT" >/dev/null 2>&1; then
        echo "corpus-gen: $OUT is current ($(wc -l < "$OUT" | tr -d ' ') programs)"
    else
        echo "corpus-gen: $OUT is STALE; run scripts/corpus-gen.sh" >&2
        exit 1
    fi
else
    cp "$tmp" "$OUT"
    echo "corpus-gen: wrote $OUT ($(wc -l < "$OUT" | tr -d ' ') programs)"
fi
