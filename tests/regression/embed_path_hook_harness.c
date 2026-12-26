/* embed_path_hook_harness.c -- Plan 29 WS-B2: the embedded compiler's optional
 * path resolver hook (kz_embed_set_path_resolver in dist/kaze_embed.h).
 *
 * argv[1] is a source file that does `use "./dep.kaze"`; dep.kaze sits beside
 * it. The harness runs the same check twice through one handle:
 *   1. the hook canonicalizes with realpath() and allows the read -> check ok;
 *   2. the hook refuses dep.kaze -> check fails with E_KAZE_PKG_UNVERIFIED.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "kaze_embed.h"

static int g_refuse = 0;
static int g_calls = 0;

static int resolver(void *ctx, const char *path, char *resolved,
                     size_t resolved_cap, char *err, size_t err_cap)
{
    char buf[4096];
    (void)ctx;
    if (err != NULL && err_cap > 0) err[0] = '\0';
    g_calls++;
    if (g_refuse && strstr(path, "dep.kaze") != NULL) {
        return 0;
    }
    if (realpath(path, buf) == NULL) {
        return 0;
    }
    if (strlen(buf) + 1 > resolved_cap) {
        return 0;
    }
    strcpy(resolved, buf);
    return 1;
}

int main(int argc, char **argv)
{
    kz_compiler_t *c;
    kz_embed_result_t r;
    if (argc < 2) {
        fprintf(stderr, "usage: %s <main.kaze>\n", argv[0]);
        return 2;
    }
    c = kz_embed_compiler_new(0);
    if (c == NULL) {
        fprintf(stderr, "FAIL: kz_embed_compiler_new returned NULL\n");
        return 1;
    }
    kz_embed_set_path_resolver(c, resolver, NULL);

    g_refuse = 0;
    g_calls = 0;
    r = kz_embed_check_path(c, argv[1], strlen(argv[1]));
    if (!r.ok || g_calls == 0) {
        fprintf(stderr, "FAIL: allowed import: ok=%d calls=%d text=%.200s\n",
                (int)r.ok, g_calls, r.text ? r.text : "");
        kz_embed_compiler_free(c);
        return 1;
    }

    g_refuse = 1;
    g_calls = 0;
    r = kz_embed_check_path(c, argv[1], strlen(argv[1]));
    if (r.ok || g_calls == 0 ||
        strstr(r.text ? r.text : "", "E_KAZE_PKG_UNVERIFIED") == NULL) {
        fprintf(stderr, "FAIL: refused import: ok=%d calls=%d text=%.200s\n",
                (int)r.ok, g_calls, r.text ? r.text : "");
        kz_embed_compiler_free(c);
        return 1;
    }

    /* A NULL resolver must restore the built-in realpath() behaviour. */
    kz_embed_set_path_resolver(c, NULL, NULL);
    r = kz_embed_check_path(c, argv[1], strlen(argv[1]));
    if (!r.ok) {
        fprintf(stderr, "FAIL: cleared resolver: ok=%d text=%.200s\n",
                (int)r.ok, r.text ? r.text : "");
        kz_embed_compiler_free(c);
        return 1;
    }

    printf("embed-path-hook: PASS allowed, refused E_KAZE_PKG_UNVERIFIED, cleared resolver ok\n");
    kz_embed_compiler_free(c);
    return 0;
}
