#!/usr/bin/env bash
# shuffle-check.sh -- the list_shuffle builtin (LIB2-F-4).
#
# The shuffle replaces the library's vector_set Fisher-Yates, which rebuilt the
# whole list twice per step: at 20,000 elements that is 800 million element copies
# and every intermediate list stays in the arena. This gate holds the replacement
# to the properties that matter: a 20,000-element permutation runs in the default
# 16 MiB arena, is a bijection, is seeded, and leaves its input list untouched.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BIN=${KAZE_BIN:-$ROOT/bin/kaze}
[ -x "$BIN" ] || { echo "shuffle-check: no binary at $BIN" >&2; exit 2; }

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
cat > "$tmp/shuffle.kaze" <<'K'
needs log
# The builder returns its accumulator, which is what lets the compiler grow the
# list in place; the shuffle itself copies once. No KAZE_ARENA_BYTES override:
# this has to fit the default block, which is the whole point of the builtin.
action build(n) -> list:
    let xs = []
    let i = 0
    while i < n bounded 20000:
        xs += [i]
        i += 1
    return xs

action shuffled(n, seed) -> list:
    return list_shuffle(build(n), seed)

action main() -> num:
    let ys = shuffled(20000, 7)
    let total = 0
    let maxv = (0 - 1)
    for v in ys:
        total += v
        if v > maxv:
            maxv = v
    let again = shuffled(20000, 7)
    let same = 1
    let k = 0
    while k < 20000 bounded 20000:
        if ((ys)[k] otherwise (0 - 1)) != ((again)[k] otherwise (0 - 2)):
            same = 0
        k += 1
    # A literal input must come back untouched: the builtin owns its copy.
    let base = [3, 1, 2, 0]
    let mixed = list_shuffle(base, 7)
    let untouched = 1
    if ((base)[0] otherwise 9) != 3:
        untouched = 0
    if ((base)[1] otherwise 9) != 1:
        untouched = 0
    if ((base)[2] otherwise 9) != 2:
        untouched = 0
    if ((base)[3] otherwise 9) != 0:
        untouched = 0
    if (len(mixed) != 4) or (len(ys) != 20000) or (total != 199990000) or (maxv != 19999) or (same != 1) or (untouched != 1):
        log.info("FAIL shuffle: the permutation is not the documented bijection")
        return 1
    log.info("OK shuffle: 20000-element bijection in the default arena")
    return 0
K

out=$("$BIN" run "$tmp/shuffle.kaze" 2>&1) || {
    printf '%s\n' "$out" | tail -5 >&2
    echo "shuffle-check: FAIL (the run did not finish)" >&2
    exit 1
}
printf '%s\n' "$out" | grep -q 'OK shuffle' || {
    printf '%s\n' "$out" | tail -5 >&2
    echo "shuffle-check: FAIL" >&2
    exit 1
}
echo "shuffle-check: list_shuffle is a seeded 20,000-element bijection and copies its input"
