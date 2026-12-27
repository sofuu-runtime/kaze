#!/usr/bin/env bash
# embed-path-check.sh -- DRV-F-3: the path-based embed door must set the
# compiler's source path, so relative `use` imports resolve and a bogus import
# is a diagnostic. The buffer door keeps its one-file behaviour.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
CC=${CC:-cc}
EMBED="$ROOT/dist/kaze_embed.c"
[ -f "$EMBED" ] || { echo "embed-path-check: no $EMBED" >&2; exit 2; }

WORK=$(mktemp -d "${TMPDIR:-/tmp}/kaze-embed-path.XXXXXX")
trap 'rm -rf "$WORK"' EXIT
mkdir -p "$WORK/src"

cat >"$WORK/src/main.kaze" <<'EOF'
use "missing_dependency.kaze"

action main() -> num:
    return 0
EOF

cat >"$WORK/probe.c" <<'EOF'
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "kaze_embed.h"

static char *read_all(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    long n;
    char *buf;
    if (f == NULL) return NULL;
    if (fseek(f, 0, SEEK_END) != 0 || (n = ftell(f)) < 0 || fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return NULL;
    }
    buf = (char *)malloc((size_t)n + 1u);
    if (buf == NULL) { fclose(f); return NULL; }
    if (n > 0 && fread(buf, 1, (size_t)n, f) != (size_t)n) {
        fclose(f);
        free(buf);
        return NULL;
    }
    fclose(f);
    buf[n] = 0;
    *len = (size_t)n;
    return buf;
}

int main(int argc, char **argv)
{
    kz_compiler_t *c;
    kz_embed_result_t path_result;
    kz_embed_result_t buffer_result;
    char *src;
    size_t len = 0;
    int path_bad;
    int buffer_ok;
    if (argc != 2) return 2;
    src = read_all(argv[1], &len);
    if (src == NULL) return 2;
    c = kz_embed_compiler_new(0);
    if (c == NULL) { free(src); return 2; }
    path_result = kz_embed_check_path(c, argv[1], strlen(argv[1]));
    path_bad = !path_result.ok;
    printf("path_ok=%d\n", path_result.ok ? 1 : 0);
    if (!path_result.ok) {
        printf("path_text=%.*s\n", (int)path_result.len, path_result.text ? path_result.text : "");
    }
    buffer_result = kz_embed_check(c, src, len);
    buffer_ok = buffer_result.ok;
    printf("buffer_ok=%d\n", buffer_result.ok ? 1 : 0);
    kz_embed_compiler_free(c);
    free(src);
    if (path_bad && buffer_ok) return 0;
    return 1;
}
EOF

if ! "$CC" -std=c99 -O2 -I "$ROOT/dist" "$WORK/probe.c" "$ROOT/dist/kaze_embed.c" \
        "$ROOT/dist/kaze_vm.c" "$ROOT/dist/kaze_bc_verify.c" "$ROOT/dist/kaze_rt.c" -lm -o "$WORK/probe" 2>"$WORK/cc.err"; then
    echo "FAIL  the embed probe did not build"
    tail -8 "$WORK/cc.err" | sed 's/^/    /'
    exit 1
fi

if out=$("$WORK/probe" "$WORK/src/main.kaze" 2>&1); then
    printf 'PASS  the path door resolves imports; the buffer door stays one-file\n'
    printf '%s\n' "$out" | sed 's/^/    /'
else
    echo "FAIL  the path door checked a source with a missing import as ok"
    printf '%s\n' "$out" | sed 's/^/    /'
    exit 1
fi
