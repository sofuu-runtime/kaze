/* Plan 28 negative fixture: a host capability failure carrying a recognised
 * operational code (E_ARMING_DENIED or E_COMMAND_REJECTED). The probe drives
 * the real VM from compiled bytecode, installs a host callback that returns
 * KZ_CAP_FAILED with "CODE: message", and asserts the VM surfaces that code,
 * line and message on its own error state. Exits 70 only when the VM reported
 * the expected code at the expected line. */
#include "kaze_embed.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef EXPECT_CODE
#define EXPECT_CODE "E_ARMING_DENIED"
#endif
#ifndef EXPECT_MSG
#define EXPECT_MSG "the vehicle refused to arm"
#endif

static kz_cap_status_t fail_cap(void *ctx, const char *family, const char *verb,
                                const char *args_json, char *out_json, size_t out_cap,
                                size_t *out_len, char *out_err, size_t err_cap) {
    (void)ctx; (void)family; (void)verb; (void)args_json;
    (void)out_json; (void)out_cap; (void)out_len;
    const char *text = EXPECT_CODE ": " EXPECT_MSG;
    size_t n = strlen(text);
    if (n >= err_cap) n = err_cap - 1;
    memcpy(out_err, text, n);
    out_err[n] = 0;
    return KZ_CAP_FAILED;
}

static int hexval(int c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

int main(int argc, char **argv) {
    if (argc < 2) return 2;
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
    kz_slice_status_t st = kz_vm_step_slice(vm, 100000, &fam, &verb, &args);
    const char *code = kz_vm_error_code(vm);
    const char *msg = kz_vm_error_message(vm);
    int line = kz_vm_error_line(vm);
    printf("%s at line %d: %s\n", code ? code : "", line, msg ? msg : "");
    int ok = st == KZ_SLICE_ERR && code != NULL &&
             strcmp(code, EXPECT_CODE) == 0 && line == 1 &&
             msg != NULL && strstr(msg, EXPECT_MSG) != NULL;
    kz_vm_destroy(vm);
    free(bc);
    return ok ? 70 : 0;
}
