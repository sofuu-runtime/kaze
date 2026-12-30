#!/usr/bin/env bash
# regen-dist.sh -- regenerate dist/kaze.c with no Rust toolchain.
#
# Phase 10: the standalone tree has no Rust. dist/kaze.c is produced by the self-hosted
# compiler itself: build a compiler from the C already in dist/, ask it to emit its own
# source, and require the result to be identical. When the two differ the tree is being
# advanced (a compiler edit), so the new C is adopted and the next run must then be a
# fixed point. scripts/kaze-bootstrap-verify.sh proves the fixed point independently.
set -u
cd "$(dirname "$0")/.." || exit 2
ROOT=$(pwd)
CC=${CC:-cc}
WARN_B="-Wall -Wextra -Werror=incompatible-pointer-types -Werror=int-conversion -Werror=implicit-function-declaration -Werror=tautological-compare -Wno-unused-parameter -Wno-unused-variable -Wno-unused-but-set-variable -Wno-unused-function -Wno-unused-label"
OUT="$ROOT/dist/kaze.c"
BOOT="$ROOT/bin/kaze-bootstrap"

[ -f "$OUT" ] || { echo "regen-dist: $OUT is missing; it is the bootstrap" >&2; exit 1; }
mkdir -p "$ROOT/bin"
# The candidate and every scratch file live outside the tree: an interrupted run
# must not leave a half-written C file (or a compiler binary) inside dist/. A
# unique directory lets two compiler workstreams regenerate at once.
WORK=$(mktemp -d "${TMPDIR:-/tmp}/kaze-regen.XXXXXX")
NEW="$WORK/kaze.c"
INSTALL="$OUT.installing.$$"
cleanup() { rm -rf "$WORK"; rm -f "$INSTALL"; }
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

if ! "$CC" -std=c99 -O2 $WARN_B -DKAZE_KIR_COMPILER_MAIN -I "$ROOT/dist" "$OUT" "$ROOT/dist/kaze_kir_rt.c" "$ROOT/dist/kaze_rt.c" -lm -o "$BOOT"; then
    echo "regen-dist: the C in dist/ does not build" >&2
    exit 1
fi
if ! "$BOOT" emit-c compiler/kaze_self.kaze > "$NEW" 2>/dev/null; then
    echo "regen-dist: the bootstrap compiler could not emit its own source" >&2
    rm -f "$NEW"
    exit 1
fi
if [ ! -s "$NEW" ]; then
    echo "regen-dist: the emitted C is empty" >&2
    rm -f "$NEW"
    exit 1
fi
# A candidate that compiles is not necessarily a compiler: a truncated emission
# (a preamble and nothing else) links fine and answers every question with "no
# main entry". That once replaced the bootstrap with a no-op, so a candidate that
# is less than half the size of the artifact it would replace is refused.
new_bytes=$(wc -c < "$NEW" | tr -d ' ')
old_bytes=$(wc -c < "$OUT" | tr -d ' ')
if [ "$((new_bytes * 2))" -lt "$old_bytes" ]; then
    echo "regen-dist: the emitted C is $new_bytes bytes, less than half of the $old_bytes it would replace; left untouched" >&2
    rm -f "$NEW"
    exit 1
fi
# Never install a bootstrap that does not compile: a poisoned dist/kaze.c has to be
# recovered with git, and that happened twice. The candidate is linked first.
if ! "$CC" -x c -std=c99 -O1 $WARN_B -DKAZE_KIR_COMPILER_MAIN -I "$ROOT/dist" "$NEW" "$ROOT/dist/kaze_kir_rt.c" "$ROOT/dist/kaze_rt.c" -lm -o "$NEW.bin" 2>"$NEW.err"; then
    echo "regen-dist: the emitted C does not build; dist/kaze.c left untouched" >&2
    head -5 "$NEW.err" >&2
    rm -f "$NEW" "$NEW.err"
    exit 1
fi
# Linking is not working. A candidate once linked, had a `main`, and answered
# every question by exiting 0 with no output — it was installed, and the compiler
# it replaced could no longer check a program. Ask the candidate to do the one
# thing a compiler must do before it is allowed near $OUT.
printf 'action main() -> num:\n    return 1\n' > "$NEW.probe.kaze"
if ! "$NEW.bin" check "$NEW.probe.kaze" 2>/dev/null | grep -q '^check: ok$'; then
    echo "regen-dist: the emitted C builds but does not compile; dist/kaze.c left untouched" >&2
    rm -f "$NEW" "$NEW.bin" "$NEW.err" "$NEW.probe.kaze"
    exit 1
fi
rm -f "$NEW.bin" "$NEW.err" "$NEW.probe.kaze"

if cmp -s "$OUT" "$NEW"; then
    echo "regen-dist: fixed point - dist/kaze.c already reproduces itself"
    rm -f "$NEW"
else
    # Install atomically inside dist/: the candidate lives in $WORK, and the only
    # file that ever appears beside the artifact is this trapped installer. The
    # previous artifact is tracked in git, so no second copy is left behind.
    cp "$NEW" "$INSTALL" || { echo "regen-dist: could not stage the candidate; dist/kaze.c left untouched" >&2; exit 1; }
    mv "$INSTALL" "$OUT"
    echo "regen-dist: dist/kaze.c regenerated from the self-hosted compiler"
fi
bytes=$(wc -c < "$OUT" | tr -d ' ')
sha=$( (shasum -a 256 "$OUT" 2>/dev/null || sha256sum "$OUT") | awk '{print $1}')
echo "regen-dist: dist/kaze.c $bytes bytes, sha256 $sha"