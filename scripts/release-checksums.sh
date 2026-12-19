#!/usr/bin/env bash
# release-checksums.sh -- assemble deterministic release artifacts, compute
# their SHA-256 digests, and write dist/package-manifests/checksums.txt.
#
# Determinism: every tarball is built by Python's tarfile with sorted member
# names, a fixed mtime, and normalized ownership/mode, so the same tree always
# produces the same archive digest. The source archive checksum doubles as the
# `sha256` pinned in the Homebrew formula; the binary archives cover the four
# supported release triples (two macOS, two Linux) and are built with the C
# compiler when that target is available (zig cc when installed).
#
#   bash scripts/release-checksums.sh           # build + manifest
#   bash scripts/release-checksums.sh --source  # source archive only
set -euo pipefail

ROOT=$(cd "$(dirname "$0")/.." && pwd)
cd "$ROOT"
OUT_DIR=${KAZE_RELEASE_DIR:-$ROOT/dist/release}
MANIFEST="$ROOT/dist/package-manifests/checksums.txt"
FORMULA="$ROOT/dist/package-manifests/homebrew/Formula/kaze.rb"
VERSION=$(sed -n 's/^version = "\(.*\)"/\1/p' "$ROOT/dist/package-manifests/npm/package.json" | head -1)
VERSION=${VERSION:-1.0.0}
ONLY_SOURCE=0
[ "${1:-}" = "--source" ] && ONLY_SOURCE=1

mkdir -p "$OUT_DIR"

python3 "$ROOT/scripts/make-release-archive.py" \
    --root "$ROOT" \
    --version "$VERSION" \
    --out "$OUT_DIR/kaze-$VERSION-src.tar.gz" \
    --prefix "kaze-$VERSION"

SRC_SHA_EARLY=$(shasum -a 256 "$OUT_DIR/kaze-$VERSION-src.tar.gz" | awk '{print $1}')
if [ "$ONLY_SOURCE" -eq 1 ]; then
    # Refresh the source digest entry (and the Homebrew pin) without rebuilding
    # the cross-target binary archives.
    if [ -f "$MANIFEST" ]; then
        python3 - "$MANIFEST" "kaze-$VERSION-src.tar.gz" "$SRC_SHA_EARLY" <<'PY'
import sys
path, name, sha = sys.argv[1], sys.argv[2], sys.argv[3]
lines = open(path).read().splitlines()
found = False
out = []
for line in lines:
    parts = line.split()
    if len(parts) == 2 and parts[1] == name:
        out.append("%s  %s" % (sha, name))
        found = True
    else:
        out.append(line)
if not found:
    out.append("%s  %s" % (sha, name))
open(path, "w").write("\n".join(out) + "\n")
PY
    fi
    if [ -f "$FORMULA" ]; then
        python3 - "$FORMULA" "$SRC_SHA_EARLY" <<'PY'
import re, sys
path, sha = sys.argv[1], sys.argv[2]
text = open(path).read()
text = re.sub(r'^(\s*sha256 )"[0-9a-f]{64}"', r'\1"%s"' % sha, text, count=1, flags=re.M)
open(path, 'w').write(text)
PY
        cp "$FORMULA" "$ROOT/dist/package-manifests/homebrew/kaze.rb"
    fi
    shasum -a 256 "$OUT_DIR/kaze-$VERSION-src.tar.gz"
    exit 0
fi

# Build one native executable per supported triple into a release archive.
# A target whose compiler is unavailable is reported on stderr and skipped;
# the manifest lists exactly the artifacts that were produced (no fabricated
# digests).
build_target() {
    local triple=$1
    local zig_target=$2
    local bin="$OUT_DIR/kaze-$VERSION-$triple"
    local stage="$OUT_DIR/stage-$triple"
    rm -rf "$stage" "$bin"
    mkdir -p "$stage"
    local cc_cmd
    if command -v zig >/dev/null 2>&1; then
        cc_cmd="zig cc -target $zig_target -O2 -w -I $ROOT/dist"
    elif [ "$zig_target" = "native" ]; then
        cc_cmd="${CC:-cc} -O2 -w -I $ROOT/dist"
    else
        return 1
    fi
    # The single-file compiler executable is self-contained and needs only
    # dist/kaze_rt.c; it is the artifact released for every supported triple.
    if ! (cd "$ROOT" && $cc_cmd dist/kaze.c dist/kaze_rt.c -lm -o "$stage/kaze") >"$OUT_DIR/build-$triple.log" 2>&1; then
        echo "release-checksums: cannot build $triple (see $OUT_DIR/build-$triple.log)" >&2
        rm -rf "$stage"
        return 1
    fi
    python3 "$ROOT/scripts/make-release-archive.py" \
        --root "$stage" \
        --version "$VERSION" \
        --out "$bin.tar.gz" \
        --prefix "kaze-$VERSION-$triple"
    rm -rf "$stage"
    return 0
}

HOST_TRIPLE=""
case "$(uname -s)-$(uname -m)" in
    Darwin-arm64) HOST_TRIPLE="aarch64-apple-darwin" ;;
    Darwin-x86_64) HOST_TRIPLE="x86_64-apple-darwin" ;;
    Linux-aarch64) HOST_TRIPLE="aarch64-unknown-linux-gnu" ;;
    Linux-x86_64) HOST_TRIPLE="x86_64-unknown-linux-gnu" ;;
esac

TRIPLES=(
    "aarch64-apple-darwin aarch64-macos"
    "x86_64-apple-darwin x86_64-macos"
    "aarch64-unknown-linux-gnu aarch64-linux-gnu"
    "x86_64-unknown-linux-gnu x86_64-linux-gnu"
)

for entry in "${TRIPLES[@]}"; do
    set -- $entry
    triple=$1
    zig_target=$2
    if [ "$triple" = "$HOST_TRIPLE" ]; then
        zig_target="native"
    fi
    if ! build_target "$triple" "$zig_target"; then
        echo "release-checksums: skipped $triple" >&2
    fi
done

SRC_SHA=$SRC_SHA_EARLY
{
    echo "# Kaze $VERSION release checksums (SHA-256)"
    echo "sha256  artifact"
    printf '%s  %s\n' "$SRC_SHA" "kaze-$VERSION-src.tar.gz"
    for entry in "${TRIPLES[@]}"; do
        set -- $entry
        triple=$1
        f="$OUT_DIR/kaze-$VERSION-$triple.tar.gz"
        if [ -f "$f" ]; then
            sha=$(shasum -a 256 "$f" | awk '{print $1}')
            printf '%s  %s\n' "$sha" "kaze-$VERSION-$triple.tar.gz"
        fi
    done
} > "$MANIFEST"

# Keep the Homebrew formula's pinned source checksum in step with the archive.
if [ -f "$FORMULA" ]; then
    python3 - "$FORMULA" "$SRC_SHA" <<'PY'
import re, sys
path, sha = sys.argv[1], sys.argv[2]
text = open(path).read()
text = re.sub(r'^(\s*sha256 )"[0-9a-f]{64}"', r'\1"%s"' % sha, text, count=1, flags=re.M)
open(path, 'w').write(text)
PY
    cp "$FORMULA" "$ROOT/dist/package-manifests/homebrew/kaze.rb"
fi

cat "$MANIFEST"
