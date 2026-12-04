#!/usr/bin/env bash
# tag-collision-check.sh -- a module tag collision must be a diagnostic, not a
# silent symbol merge (DRV-F-7).
#
# The tag is a 31-bit djb2 hash of the normalized path. A collision used to make
# mz_find_tag return one module for both paths. The gate finds a real collision
# by search (deterministic names, two files), imports both, and requires
# E_KAZE_TAG_COLLISION; it also checks that two ordinary modules still load.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BIN=${KAZE_BIN:-$ROOT/bin/kaze}
[ -x "$BIN" ] || { echo "tag-collision-check: no binary at $BIN" >&2; exit 2; }

tmp=$(mktemp -d "${TMPDIR:-/tmp}/kaze-tag.XXXXXX")
trap 'rm -rf "$tmp"' EXIT

python3 - "$tmp" <<'PY'
import os, random, sys

root = sys.argv[1]

def tag(path):
    h = 5381
    for b in path.encode():
        h = (h * 33 + b) & 2147483647
    return h

seen = {}
found = None
rng = random.Random(20261204)
# 300k random candidates make a 31-bit collision a certainty (birthday bound
# ~46k). Sequential names are too structured for this hash and can miss.
for n in range(300000):
    name = os.path.join(root, "m%08x.kaze" % rng.getrandbits(32))
    if name in seen:
        continue
    h = tag(name)
    if h in seen:
        found = (seen[h], name)
        break
    seen[h] = name
if found is None:
    print("tag-collision-check: could not find a 31-bit collision", file=sys.stderr)
    sys.exit(1)
a, b = found
open(a, "w").write("action child_a() -> num:\n    return 1\n")
open(b, "w").write("action child_b() -> num:\n    return 2\n")
open(os.path.join(root, "collide.kaze"), "w").write(
    'use "./%s"\nuse "./%s"\naction main() -> num:\n    return 0\n'
    % (os.path.basename(a), os.path.basename(b)))
open(os.path.join(root, "plain.kaze"), "w").write(
    'use "./%s"\naction main() -> num:\n    return 0\n' % os.path.basename(a))
print("collision: %s %s" % (a, b))
PY

collide="$tmp/collide.kaze"
out=$("$BIN" check "$collide" 2>&1) || true
if ! printf '%s' "$out" | grep -q 'E_KAZE_TAG_COLLISION'; then
    echo "tag-collision-check: a colliding pair was accepted or misreported" >&2
    printf '%s\n' "$out" | head -4 | sed 's/^/    /' >&2
    exit 1
fi
if ! "$BIN" check "$tmp/plain.kaze" >/dev/null 2>&1; then
    echo "tag-collision-check: an ordinary import was rejected" >&2
    exit 1
fi
echo "tag-collision-check: a real 31-bit tag collision is E_KAZE_TAG_COLLISION; ordinary imports load"
