/* Plan 25.2 try/otherwise parity harness for the real VM.
 *
 *   try_vm_harness <bytecode.hex> recover|uncatchable
 *
 * The harness installs a host callback that always answers KZ_CAP_FAILED with
 * a code from the try recovery set ("recover") or an uncatchable capability
 * denial ("uncatchable"), runs the program to completion and checks what the
 * VM did: a catchable failure must return 42 from the otherwise block, and an
 * uncatchable denial must end in err_code=E_CAP_DENIED with no return value.
 */
#include "kaze_embed.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *g_code = "E_KAZE_LINK";
static const char *g_msg = "simulated link loss";

static kz_cap_status_t fail_cap(void *ctx, const char *family, const char *verb,
                                const char *args_json, char *out_json, size_t out_cap,
                                size_t *out_len, char *out_err, size_t err_cap) {
    (void)ctx; (void)family; (void)verb; (void)args_json;
    (void)out_json; (void)out_cap; (void)out_len;
    int n = snprintf(out_err, err_cap, "%s: %s", g_code, g_msg);
    if (n < 0) out_err[0] = 0;
    return KZ_CAP_FAILED;
}

static int hexval(int c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

int main(int argc, char **argv) {
    if (argc < 3) return 2;
    int want_recover = strcmp(argv[2], "recover") == 0;
    if (!want_recover) {
        g_code = "E_CAP_DENIED";
        g_msg = "the capability is not granted";
    }
    FILE *f = fopen(argv[1], "rb");
    if (!f) return 2;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *hex = (char *)malloc((size_t)n + 1);
    if (!hex || fread(hex, 1, (size_t)n, f) != (size_t)n) { fclose(f); free(hex); return 2; }
    fclose(f);
    size_t len = 0;
    for (long i = 0; i < n; i++) {
        if (!isspace((unsigned char)hex[i])) hex[len++] = hex[i];
    }
    hex[len] = 0;
    if (len == 0 || len % 2 != 0) { free(hex); return 2; }
    size_t blen = len / 2;
    uint8_t *bc = (uint8_t *)malloc(blen);
    if (!bc) { free(hex); return 2; }
    for (size_t i = 0; i < blen; i++) {
        int hi = hexval(hex[i * 2]);
        int lo = hexval(hex[i * 2 + 1]);
        if (hi < 0 || lo < 0) { free(hex); free(bc); return 2; }
        bc[i] = (uint8_t)((hi << 4) | lo);
    }
    free(hex);
    kz_vm_t *vm = kz_vm_create(bc, blen, (size_t)4 * 1024 * 1024, 1000000);
    if (!vm) { fprintf(stderr, "vm create: %s\n", kz_vm_last_error()); free(bc); return 2; }
    kz_host_cbs_t cbs;
    memset(&cbs, 0, sizeof cbs);
    cbs.cap_dispatch = fail_cap;
    kz_vm_set_host(vm, &cbs);
    size_t idx = (size_t)-1;
    for (size_t i = 0; i < kz_vm_item_count(vm); i++) {
        if (strcmp(kz_vm_item_name(vm, i), "main") == 0) { idx = i; break; }
    }
    if (idx == (size_t)-1) { kz_vm_destroy(vm); free(bc); return 2; }
    if (!kz_vm_start(vm, idx, NULL)) { kz_vm_destroy(vm); free(bc); return 2; }
    const char *fam = NULL, *verb = NULL, *args = NULL;
    kz_slice_status_t st = KZ_SLICE_YIELD;
    for (int guard = 0; guard < 64 && st == KZ_SLICE_YIELD; guard++) {
        st = kz_vm_step_slice(vm, 100000, &fam, &verb, &args);
    }
    int ok;
    if (want_recover) {
        kz_embed_result_t out = kz_vm_finish(vm);
        const char *text = kz_vm_value_text(vm);
        printf("recover status=%d ok=%d value=%s\n", (int)st, out.ok ? 1 : 0,
               text ? text : "");
        ok = st == KZ_SLICE_DONE && out.ok && text != NULL && strcmp(text, "42") == 0;
    } else {
        const char *code = kz_vm_error_code(vm);
        const char *text = kz_vm_value_text(vm);
        printf("uncatchable status=%d err=%s value=%s\n", (int)st,
               code ? code : "", text ? text : "");
        ok = st == KZ_SLICE_ERR && code != NULL && strcmp(code, "E_CAP_DENIED") == 0 &&
             (text == NULL || strcmp(text, "99") != 0);
    }
    kz_vm_destroy(vm);
    free(bc);
    return ok ? 0 : 1;
}
