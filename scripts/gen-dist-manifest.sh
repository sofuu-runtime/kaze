#!/usr/bin/env bash
# gen-dist-manifest.sh -- Generate reproducible dist/VERSION.sha256 manifest (Plan 31 KP4).
set -euo pipefail

cd "$(dirname "$0")/.."
out="dist/VERSION.sha256"

if command -v shasum >/dev/null 2>&1; then
    HASH_CMD="shasum -a 256"
elif command -v sha256sum >/dev/null 2>&1; then
    HASH_CMD="sha256sum"
else
    echo "gen-dist-manifest: need shasum or sha256sum" >&2
    exit 1
fi

files=(
    dist/kaze.c
    dist/kaze_embed.c
    dist/kaze_embed.h
    dist/kaze_ext_abi.h
    dist/kaze_rt.h
    dist/kaze_rt.c
    dist/kaze_kir_rt.h
    dist/kaze_kir_rt.c
    dist/kaze_kir_verify.h
    dist/kaze_kir_verify.c
    dist/kaze_kir_bc.h
    dist/kaze_kir_bc.c
    dist/kaze_vm.c
    dist/kaze_bc_verify.h
    dist/kaze_bc_verify.c
    dist/kaze_fs.h
    dist/kaze_fs.c
    dist/kaze_http.h
    dist/kaze_sitl_client.c
)

tmp="$(mktemp)"
trap 'rm -f "$tmp"' EXIT
for f in "${files[@]}"; do
    if [ -f "$f" ]; then
        $HASH_CMD "$f" >> "$tmp"
    fi
done
LC_ALL=C sort -k2 "$tmp" > "$out"
echo "gen-dist-manifest: wrote $out ($(wc -l < "$out" | tr -d ' ') entries)"
