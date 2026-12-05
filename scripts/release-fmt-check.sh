#!/usr/bin/env bash
# release-fmt-check.sh -- the release compiler's fmt must keep comments
# (DRV-F-6).
#
# release.kaze called emit_human(program) with no formatting context, so its
# fmt mode deleted every comment that main.kaze's fmt preserves. The gate builds
# the release compiler in a temp directory (never in bin/) and formats a source
# with comments in three positions.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BIN=${KAZE_BIN:-$ROOT/bin/kaze}
SRC=${KAZE_COMPILER_DIR:-$ROOT/compiler}
CC=${CC:-cc}
[ -x "$BIN" ] || { echo "release-fmt-check: no binary at $BIN" >&2; exit 2; }

tmp=$(mktemp -d "${TMPDIR:-/tmp}/kaze-release-fmt.XXXXXX")
trap 'rm -rf "$tmp"' EXIT

{
    for f in token ast autograd lexer parser checker codegen machine release; do
        grep -v '^use ' "$SRC/$f.kaze"
    done
} > "$tmp/release.kaze"

"$BIN" check "$tmp/release.kaze" > "$tmp/check.log" 2>&1 || {
    echo "release-fmt-check: the concatenated release compiler does not check" >&2
    head -5 "$tmp/check.log" | sed 's/^/    /' >&2
    exit 1
}
"$BIN" emit-c "$tmp/release.kaze" > "$tmp/release.c" 2> "$tmp/emit.log" || {
    echo "release-fmt-check: the release compiler does not emit C" >&2
    head -5 "$tmp/emit.log" | sed 's/^/    /' >&2
    exit 1
}
"$CC" -Oz -s -I "$ROOT/dist" "$tmp/release.c" "$ROOT/dist/kaze_rt.c" -lm -o "$tmp/release" \
    2> "$tmp/cc.log" || {
    echo "release-fmt-check: the release compiler C does not build" >&2
    head -8 "$tmp/cc.log" | sed 's/^/    /' >&2
    exit 1
}

cat > "$tmp/commented.kaze" <<'K'
# header comment
action main() -> num:
    # body comment
    return 7
# trailer comment
K
"$tmp/release" fmt "$tmp/commented.kaze" > "$tmp/formatted.kaze" 2> "$tmp/fmt.log" || {
    echo "release-fmt-check: fmt failed" >&2
    head -5 "$tmp/fmt.log" | sed 's/^/    /' >&2
    exit 1
}
for want in 'header comment' 'body comment' 'trailer comment'; do
    if ! grep -q "$want" "$tmp/formatted.kaze"; then
        echo "release-fmt-check: fmt deleted the $want" >&2
        head -10 "$tmp/formatted.kaze" | sed 's/^/    /' >&2
        exit 1
    fi
done
echo "release-fmt-check: the release compiler's fmt keeps header, body and trailer comments"
