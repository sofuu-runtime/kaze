/* vm_runner.c -- run compiled Kaze bytecode (hex from `kaze compile`) in the
 * real VM (dist/kaze_vm.c) with the same observable output as the C99/native
 * program: the final number/text/bool value, `[info] ...` log lines,
 * `CODE: message` traps and the exit status.
 *
 * Usage:
 *   vm_runner <bytecode.hex> [--entry NAME] [--arg name=value]... [positional...]
 *
 * This is the VM leg of scripts/backend-diff.sh's 3-way parity check
 * (c99 == qbe == vm). Parameter values resolve in the same order as an emitted
 * binary: --arg <name>=<value>, AGENT_<NAME>, SOFUU_<NAME>, positional argv.
 */
#include "kaze_embed.h"

#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define VM_MAX_NAMED 64
#define VM_MAX_POS 64

typedef struct {
    char *p;
    size_t len;
    size_t cap;
} StrBuf;

static void sb_init(StrBuf *sb)
{
    sb->cap = 64;
    sb->len = 0;
    sb->p = (char *)malloc(sb->cap);
    if (sb->p != NULL) sb->p[0] = 0;
}

static void sb_reserve(StrBuf *sb, size_t extra)
{
    if (sb->p == NULL) return;
    if (sb->len + extra + 1 <= sb->cap) return;
    while (sb->len + extra + 1 > sb->cap) sb->cap *= 2;
    sb->p = (char *)realloc(sb->p, sb->cap);
}

static void sb_putc(StrBuf *sb, char c)
{
    sb_reserve(sb, 1);
    if (sb->p == NULL) return;
    sb->p[sb->len++] = c;
    sb->p[sb->len] = 0;
}

static void sb_puts(StrBuf *sb, const char *s)
{
    size_t n = strlen(s);
    sb_reserve(sb, n);
    if (sb->p == NULL) return;
    memcpy(sb->p + sb->len, s, n);
    sb->len += n;
    sb->p[sb->len] = 0;
}

static int hexval(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static void format_number(char *buf, size_t cap, double v)
{
    if (isnan(v)) { snprintf(buf, cap, "NaN"); return; }
    if (isinf(v)) { snprintf(buf, cap, v > 0 ? "inf" : "-inf"); return; }
    if (floor(v) == v && fabs(v) < 1e17) { snprintf(buf, cap, "%.0f", v); return; }
    for (int prec = 15; prec <= 17; prec++) {
        snprintf(buf, cap, "%.*g", prec, v);
        if (strtod(buf, NULL) == v) return;
    }
}

static int json_unescape(const char *s, size_t n, StrBuf *sb)
{
    size_t i = 0;
    if (n >= 2 && s[0] == '"' && s[n - 1] == '"') {
        i = 1;
        n = n - 1;
    }
    while (i < n) {
        char c = s[i++];
        if (c != '\\') { sb_putc(sb, c); continue; }
        if (i >= n) break;
        char e = s[i++];
        if (e == 'n') sb_putc(sb, '\n');
        else if (e == 't') sb_putc(sb, '\t');
        else if (e == 'r') sb_putc(sb, '\r');
        else if (e == 'b') sb_putc(sb, '\b');
        else if (e == 'f') sb_putc(sb, '\f');
        else if (e == '"') sb_putc(sb, '"');
        else if (e == '\\') sb_putc(sb, '\\');
        else if (e == '/') sb_putc(sb, '/');
        else if (e == 'u') {
            unsigned cp = 0;
            int k;
            for (k = 0; k < 4; k++) {
                if (i >= n) break;
                int h = hexval((unsigned char)s[i++]);
                if (h < 0) return 0;
                cp = (cp << 4) | (unsigned)h;
            }
            if (cp < 0x80u) {
                sb_putc(sb, (char)cp);
            } else if (cp < 0x800u) {
                sb_putc(sb, (char)(0xC0u | (cp >> 6)));
                sb_putc(sb, (char)(0x80u | (cp & 0x3Fu)));
            } else {
                sb_putc(sb, (char)(0xE0u | (cp >> 12)));
                sb_putc(sb, (char)(0x80u | ((cp >> 6) & 0x3Fu)));
                sb_putc(sb, (char)(0x80u | (cp & 0x3Fu)));
            }
        } else {
            sb_putc(sb, e);
        }
    }
    return 1;
}

static int is_json_number(const char *s)
{
    const char *p = s;
    int digits = 0;
    if (p == NULL || *p == 0) return 0;
    if (*p == '-') p++;
    while (*p >= '0' && *p <= '9') { p++; digits = 1; }
    if (*p == '.') {
        p++;
        while (*p >= '0' && *p <= '9') { p++; digits = 1; }
    }
    if (digits == 0) return 0;
    if (*p == 'e' || *p == 'E') {
        p++;
        if (*p == '+' || *p == '-') p++;
        if (!(*p >= '0' && *p <= '9')) return 0;
        while (*p >= '0' && *p <= '9') p++;
    }
    return *p == 0;
}

static void sb_json_string(StrBuf *sb, const char *s)
{
    const unsigned char *p;
    sb_putc(sb, '"');
    for (p = (const unsigned char *)s; p != NULL && *p != 0; p++) {
        if (*p == '"') sb_puts(sb, "\\\"");
        else if (*p == '\\') sb_puts(sb, "\\\\");
        else if (*p == '\n') sb_puts(sb, "\\n");
        else if (*p == '\t') sb_puts(sb, "\\t");
        else if (*p == '\r') sb_puts(sb, "\\r");
        else if (*p < 0x20u) {
            char tmp[8];
            snprintf(tmp, sizeof tmp, "\\u%04x", (unsigned)*p);
            sb_puts(sb, tmp);
        } else {
            sb_putc(sb, (char)*p);
        }
    }
    sb_putc(sb, '"');
}

static void sb_json_value(StrBuf *sb, const char *raw)
{
    if (strcmp(raw, "true") == 0 || strcmp(raw, "false") == 0 || strcmp(raw, "null") == 0) {
        sb_puts(sb, raw);
        return;
    }
    if (is_json_number(raw)) {
        sb_puts(sb, raw);
        return;
    }
    sb_json_string(sb, raw);
}

static void print_result_json(const char *json)
{
    if (json == NULL) return;
    while (*json != 0 && isspace((unsigned char)*json)) json++;
    if (*json == '"') {
        StrBuf sb;
        sb_init(&sb);
        json_unescape(json, strlen(json), &sb);
        if (sb.p != NULL) {
            fwrite(sb.p, 1, sb.len, stdout);
            free(sb.p);
        }
        fputc('\n', stdout);
    } else if (*json == 't' || *json == 'f') {
        printf("%s\n", *json == 't' ? "true" : "false");
    } else if (*json == 'n' || *json == '[' || *json == '{') {
        /* the C99 main prints nothing for nothing/list/point/record */
    } else {
        char buf[64];
        format_number(buf, sizeof buf, strtod(json, NULL));
        printf("%s\n", buf);
    }
}

static void print_log(const char *args_json)
{
    const char *p = args_json;
    StrBuf sb;
    sb_init(&sb);
    while (*p != 0 && isspace((unsigned char)*p)) p++;
    if (*p == '[') p++;
    while (*p != 0 && isspace((unsigned char)*p)) p++;
    if (*p == '"') {
        const char *start = p;
        while (*p != 0) {
            if (*p == '\\' && p[1] != 0) { p += 2; continue; }
            if (*p == '"') { p++; break; }
            p++;
        }
        json_unescape(start, (size_t)(p - start), &sb);
    } else if (*p == 't') {
        sb_puts(&sb, "true");
    } else if (*p == 'f') {
        sb_puts(&sb, "false");
    } else if (*p == 'n') {
        sb_puts(&sb, "nil");
    } else if (*p == '[') {
        sb_puts(&sb, "list");
    } else if (*p == '{') {
        sb_puts(&sb, "record");
    } else {
        char buf[64];
        format_number(buf, sizeof buf, strtod(p, NULL));
        sb_puts(&sb, buf);
    }
    printf("[info] %s\n", sb.p != NULL ? sb.p : "");
    free(sb.p);
}

static kz_cap_status_t vm_cap(void *ctx, const char *family, const char *verb,
                               const char *args_json, char *out_json, size_t out_cap,
                               size_t *out_len, char *out_err, size_t err_cap)
{
    (void)ctx;
    if (family != NULL && strcmp(family, "log") == 0) {
        print_log(args_json);
        if (out_cap < 5u) {
            snprintf(out_err, err_cap, "E_KAZE_MEMORY: capability result buffer too small");
            return KZ_CAP_FAILED;
        }
        strcpy(out_json, "null");
        *out_len = 4u;
        return KZ_CAP_OK;
    }
    snprintf(out_err, err_cap, "E_CAP_MISSING: the VM runner has no host for %s.%s",
             family != NULL ? family : "?", verb != NULL ? verb : "?");
    return KZ_CAP_FAILED;
}

static int hex_decode_file(const char *path, unsigned char **out, size_t *out_len)
{
    FILE *f = fopen(path, "rb");
    long n;
    char *hex;
    size_t len = 0, blen, i;
    unsigned char *bc;
    if (f == NULL) return 0;
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n < 0) { fclose(f); return 0; }
    hex = (char *)malloc((size_t)n + 1);
    if (hex == NULL || fread(hex, 1, (size_t)n, f) != (size_t)n) {
        fclose(f); free(hex); return 0;
    }
    fclose(f);
    for (long k = 0; k < n; k++) {
        if (!isspace((unsigned char)hex[k])) hex[len++] = hex[k];
    }
    hex[len] = 0;
    if (len == 0 || (len % 2u) != 0u) { free(hex); return 0; }
    blen = len / 2u;
    bc = (unsigned char *)malloc(blen);
    if (bc == NULL) { free(hex); return 0; }
    for (i = 0; i < blen; i++) {
        int hi = hexval((unsigned char)hex[i * 2u]);
        int lo = hexval((unsigned char)hex[i * 2u + 1u]);
        if (hi < 0 || lo < 0) { free(hex); free(bc); return 0; }
        bc[i] = (unsigned char)((hi << 4) | lo);
    }
    free(hex);
    *out = bc;
    *out_len = blen;
    return 1;
}

static void upper_copy(const char *s, char *out, size_t cap)
{
    size_t i;
    for (i = 0; s[i] != 0 && i + 1 < cap; i++) out[i] = (char)toupper((unsigned char)s[i]);
    out[i] = 0;
}

int main(int argc, char **argv)
{
    const char *bc_path = NULL;
    const char *entry = NULL;
    const char *named[VM_MAX_NAMED];
    const char *pos[VM_MAX_POS];
    int n_named = 0, n_pos = 0;
    unsigned char *bc = NULL;
    size_t blen = 0;
    kz_vm_t *vm;
    size_t idx = (size_t)-1;
    int i;
    StrBuf args_json;
    const char *fam = NULL, *verb = NULL, *cargs = NULL;
    kz_slice_status_t st = KZ_SLICE_YIELD;
    int rc = 0;
    kz_host_cbs_t cbs;

    for (i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "--entry") == 0 && i + 1 < argc) {
            entry = argv[++i];
        } else if (strncmp(a, "--entry=", 8) == 0) {
            entry = a + 8;
        } else if (strcmp(a, "--arg") == 0 && i + 1 < argc) {
            const char *kv = argv[++i];
            if (strchr(kv, '=') != NULL && n_named < VM_MAX_NAMED) {
                named[n_named++] = kv;
            }
        } else if (strncmp(a, "--arg=", 6) == 0) {
            const char *kv = a + 6;
            if (strchr(kv, '=') != NULL && n_named < VM_MAX_NAMED) {
                named[n_named++] = kv;
            }
        } else if (strcmp(a, "--config") == 0 && i + 1 < argc) {
            i++;
        } else if (a[0] == '-' && a[1] != 0) {
            /* ignore unknown options, as emitted kz_resolve_cli_arg does */
        } else if (n_pos < VM_MAX_POS) {
            pos[n_pos++] = a;
            if (bc_path == NULL) bc_path = a;
        }
    }
    if (bc_path == NULL) {
        fprintf(stderr, "usage: %s <bytecode.hex> [--entry NAME] [--arg name=value]... [positional...]\n", argv[0]);
        return 2;
    }
    if (!hex_decode_file(bc_path, &bc, &blen)) {
        fprintf(stderr, "vm_runner: cannot read bytecode %s\n", bc_path);
        return 2;
    }
    {
        const char *arena_env = getenv("KAZE_ARENA_BYTES");
        size_t arena = arena_env != NULL && atoi(arena_env) > 0
                            ? (size_t)strtoull(arena_env, NULL, 10)
                            : (size_t)16u * 1024u * 1024u;
        const char *fuel_env = getenv("KAZE_FUEL");
        uint64_t fuel = fuel_env != NULL && strtoull(fuel_env, NULL, 10) > 0
                             ? strtoull(fuel_env, NULL, 10)
                             : (uint64_t)5000000u;
        vm = kz_vm_create(bc, blen, arena, fuel);
    }
    if (vm == NULL) {
        fprintf(stderr, "E_KAZE_MEMORY: %s\n", kz_vm_last_error());
        free(bc);
        return 70;
    }
    memset(&cbs, 0, sizeof cbs);
    cbs.cap_dispatch = vm_cap;
    (void)kz_vm_set_host(vm, &cbs);

    if (entry != NULL) {
        size_t i2;
        for (i2 = 0; i2 < kz_vm_item_count(vm); i2++) {
            if (strcmp(kz_vm_item_name(vm, i2), entry) == 0) { idx = i2; break; }
        }
        if (idx == (size_t)-1) {
            fprintf(stderr, "E_KAZE_ENTRY: no such routine '%s'\n", entry);
            kz_vm_destroy(vm);
            free(bc);
            return 1;
        }
    } else {
        size_t i2;
        for (i2 = 0; i2 < kz_vm_item_count(vm); i2++) {
            if (strcmp(kz_vm_item_name(vm, i2), "main") == 0) { idx = i2; break; }
        }
        if (idx == (size_t)-1 && kz_vm_item_count(vm) == 1) idx = 0;
    }
    if (idx == (size_t)-1) {
        /* same line the emitted C main prints when a unit has no main/sole routine */
        printf("Kaze module loaded (no main entry)\n");
        kz_vm_destroy(vm);
        free(bc);
        return 0;
    }

    sb_init(&args_json);
    sb_putc(&args_json, '[');
    {
        size_t np = kz_vm_item_param_count(vm, idx);
        size_t pi;
        int pos_i = 0;
        for (pi = 0; pi < np; pi++) {
            const char *pname = kz_vm_item_param_name(vm, idx, pi);
            const char *val = NULL;
            int ni;
            if (pi > 0) sb_putc(&args_json, ',');
            for (ni = 0; ni < n_named; ni++) {
                const char *kv = named[ni];
                const char *eq = strchr(kv, '=');
                if (eq != NULL && (size_t)(eq - kv) == strlen(pname) &&
                    strncmp(kv, pname, (size_t)(eq - kv)) == 0) {
                    val = eq + 1;
                    break;
                }
            }
            if (val == NULL) {
                char up[128], envname[160];
                upper_copy(pname, up, sizeof up);
                snprintf(envname, sizeof envname, "AGENT_%s", up);
                val = getenv(envname);
                if (val == NULL) {
                    snprintf(envname, sizeof envname, "SOFUU_%s", up);
                    val = getenv(envname);
                }
            }
            if (val == NULL && pos_i < n_pos) {
                /* the first positional is the bytecode path itself */
                int start = 1;
                if (pos_i + start < n_pos) val = pos[pos_i + start];
            }
            if (val == NULL) {
                fprintf(stderr,
                        "E_KAZE_PARAM: parameter '%s' of '%s' has no value; provide --arg %s=<value>, the environment variable AGENT_%s, or \"%s\" in the config file\n",
                        pname, kz_vm_item_name(vm, idx), pname, pname, pname);
                free(args_json.p);
                kz_vm_destroy(vm);
                free(bc);
                return 2;
            }
            sb_json_value(&args_json, val);
            pos_i++;
        }
    }
    sb_putc(&args_json, ']');

    if (!kz_vm_start(vm, idx, args_json.p)) {
        const char *code = kz_vm_error_code(vm);
        const char *msg = kz_vm_error_message(vm);
        fprintf(stderr, "%s: %s\n", code != NULL ? code : "E_KAZE_PARAM", msg != NULL ? msg : "");
        free(args_json.p);
        kz_vm_destroy(vm);
        free(bc);
        return 2;
    }
    free(args_json.p);

    {
        int guard;
        for (guard = 0; guard < 1000000; guard++) {
            st = kz_vm_step_slice(vm, 100000, &fam, &verb, &cargs);
            if (st == KZ_SLICE_CAP_REQ) {
                char out_json[64];
                size_t out_len = 0;
                char out_err[512];
                kz_cap_status_t cs = vm_cap(NULL, fam, verb, cargs, out_json, sizeof out_json,
                                             &out_len, out_err, sizeof out_err);
                if (cs == KZ_CAP_OK) (void)kz_vm_supply_cap_result(vm, out_json, NULL);
                else (void)kz_vm_supply_cap_result(vm, NULL, out_err);
                continue;
            }
            if (st != KZ_SLICE_YIELD) break;
        }
    }

    if (st == KZ_SLICE_DONE) {
        print_result_json(kz_vm_value_json(vm));
        rc = 0;
    } else if (st == KZ_SLICE_ERR) {
        const char *code = kz_vm_error_code(vm);
        const char *msg = kz_vm_error_message(vm);
        if (code != NULL && strcmp(code, "E_KAZE_TRAP") == 0 && msg != NULL &&
            strncmp(msg, "E_KAZE_", 7) == 0) {
            /* the Trap opcode carries "CODE: message"; print it as the code */
            fprintf(stderr, "%s\n", msg);
        } else {
            fprintf(stderr, "%s: %s\n", code != NULL ? code : "E_KAZE_TRAP",
                    msg != NULL ? msg : "");
        }
        rc = (code != NULL && strcmp(code, "E_KAZE_PARAM") == 0) ? 2 : 70;
    } else {
        fprintf(stderr, "E_TIMEOUT: the VM did not finish\n");
        rc = 70;
    }
    kz_vm_destroy(vm);
    free(bc);
    return rc;
}
