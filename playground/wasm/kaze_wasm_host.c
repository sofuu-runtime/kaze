/* kaze_wasm_host.c -- the C entry points the playground calls inside kaze.wasm.
 *
 * Built by scripts/build-playground.sh with -DKAZE_NO_HEAP over dist/kaze_wasm.c
 * (the static linear-memory pool), dist/kaze_embed.c (the self-hosted compiler),
 * dist/kaze_vm.c (the resumable bytecode VM), dist/kaze_bc_verify.c (the static
 * bytecode verifier) and dist/kaze_rt.c.
 *
 * Every entry returns C text in one output buffer; JS reads Module.UTF8ToString
 * and Module._kaze_last_ok() for the verdict. The buffer and the compiler/VM
 * handles are process-wide because a Web Worker runs one playground session at
 * a time; a second worker gets its own wasm instance.
 */
#include "kaze_embed.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifndef KAZE_WASM_OUT_BYTES
#define KAZE_WASM_OUT_BYTES ((size_t)2u * 1024u * 1024u)
#endif
#define KAZE_WASM_COMPILER_BYTES ((size_t)16u * 1024u * 1024u)
#define KAZE_WASM_VM_BYTES       ((size_t)16u * 1024u * 1024u)
#define KAZE_WASM_FUEL           ((uint64_t)2000000)
#define KAZE_WASM_HEAP           ((size_t)16u * 1024u * 1024u)

static char kz_out[KAZE_WASM_OUT_BYTES];
static size_t kz_out_len;
static int kz_last_ok;
static kz_compiler_t *kz_compiler;
static kz_vm_t *kz_vm;
static unsigned char *kz_cached_bc;
static size_t kz_cached_len;
static char kz_cached_entry[128];

static void kz_set_out(const char *text, size_t len)
{
    if (text == NULL) {
        text = "";
        len = 0;
    }
    if (len >= sizeof kz_out) len = sizeof kz_out - 1u;
    memcpy(kz_out, text, len);
    kz_out[len] = 0;
    kz_out_len = len;
}

static void kz_set_out_cstr(const char *text)
{
    kz_set_out(text, text != NULL ? strlen(text) : 0u);
}

static void kz_set_result(kz_embed_result_t r)
{
    kz_last_ok = r.ok ? 1 : 0;
    kz_set_out(r.text, r.len);
}

static kz_compiler_t *kz_compiler_get(void)
{
    if (kz_compiler == NULL) {
        kz_compiler = kz_embed_compiler_new(KAZE_WASM_COMPILER_BYTES);
    }
    return kz_compiler;
}

static int kz_hex_decode(const char *hex, size_t len, unsigned char **out, size_t *out_len)
{
    size_t i;
    unsigned char *buf;
    if ((len % 2u) != 0u) return 0;
    buf = (unsigned char *)malloc(len / 2u + 1u);
    if (buf == NULL) return 0;
    for (i = 0; i < len / 2u; i++) {
        char a = hex[i * 2u], b = hex[i * 2u + 1u];
        int hi = (a >= '0' && a <= '9') ? a - '0' : (a >= 'a' && a <= 'f') ? a - 'a' + 10 : (a >= 'A' && a <= 'F') ? a - 'A' + 10 : -1;
        int lo = (b >= '0' && b <= '9') ? b - '0' : (b >= 'a' && b <= 'f') ? b - 'a' + 10 : (b >= 'A' && b <= 'F') ? b - 'A' + 10 : -1;
        if (hi < 0 || lo < 0) { free(buf); return 0; }
        buf[i] = (unsigned char)((hi << 4) | lo);
    }
    *out = buf;
    *out_len = len / 2u;
    return 1;
}

int kaze_init(int compiler_bytes)
{
    if (kz_compiler != NULL) return 1;
    kz_compiler = kz_embed_compiler_new(compiler_bytes > 0 ? (size_t)compiler_bytes : KAZE_WASM_COMPILER_BYTES);
    return kz_compiler != NULL ? 1 : 0;
}

int kaze_last_ok(void) { return kz_last_ok; }
const char *kaze_out(void) { return kz_out; }
int kaze_out_len(void) { return (int)kz_out_len; }

const char *kaze_check(const char *src)
{
    kz_compiler_t *c = kz_compiler_get();
    if (c == NULL) { kz_last_ok = 0; kz_set_out_cstr("E_KAZE_MEMORY"); return kz_out; }
    kz_set_result(kz_embed_check(c, src, strlen(src)));
    return kz_out;
}

const char *kaze_compile(const char *src)
{
    kz_compiler_t *c = kz_compiler_get();
    if (c == NULL) { kz_last_ok = 0; kz_set_out_cstr("E_KAZE_MEMORY"); return kz_out; }
    kz_set_result(kz_embed_compile(c, src, strlen(src)));
    return kz_out;
}

const char *kaze_emit_c(const char *src)
{
    kz_compiler_t *c = kz_compiler_get();
    if (c == NULL) { kz_last_ok = 0; kz_set_out_cstr("E_KAZE_MEMORY"); return kz_out; }
    kz_set_result(kz_embed_emit_c(c, src, strlen(src), true));
    return kz_out;
}

const char *kaze_to_machine(const char *src)
{
    kz_compiler_t *c = kz_compiler_get();
    if (c == NULL) { kz_last_ok = 0; kz_set_out_cstr("E_KAZE_MEMORY"); return kz_out; }
    kz_set_result(kz_embed_to_machine(c, src, strlen(src)));
    return kz_out;
}

const char *kaze_to_human(const char *src)
{
    kz_compiler_t *c = kz_compiler_get();
    if (c == NULL) { kz_last_ok = 0; kz_set_out_cstr("E_KAZE_MEMORY"); return kz_out; }
    kz_set_result(kz_embed_to_human(c, src, strlen(src)));
    return kz_out;
}

const char *kaze_version(void)
{
    kz_compiler_t *c = kz_compiler_get();
    if (c == NULL) { kz_last_ok = 0; kz_set_out_cstr("E_KAZE_MEMORY"); return kz_out; }
    kz_set_result(kz_embed_version(c));
    return kz_out;
}

int kaze_needs_count(void)
{
    return kz_vm != NULL ? (int)kz_vm_needs_count(kz_vm) : 0;
}

const char *kaze_need(int i)
{
    if (kz_vm == NULL) return "";
    return kz_vm_need(kz_vm, (size_t)i);
}

int kaze_items_count(void)
{
    return kz_vm != NULL ? (int)kz_vm_item_count(kz_vm) : 0;
}

const char *kaze_item_name(int i)
{
    if (kz_vm == NULL) return "";
    return kz_vm_item_name(kz_vm, (size_t)i);
}

/* Compile once for the animation loop; invoke() runs the cached bytecode with
 * fresh arguments and returns the routine's JSON value. */
int kaze_prepare(const char *src, const char *entry)
{
    kz_compiler_t *c = kz_compiler_get();
    kz_embed_result_t r;
    unsigned char *bc = NULL;
    size_t bc_len = 0;
    if (c == NULL) return 0;
    r = kz_embed_compile(c, src, strlen(src));
    if (!r.ok) { kz_set_result(r); return 0; }
    if (!kz_hex_decode(r.text, r.len, &bc, &bc_len)) {
        kz_last_ok = 0;
        kz_set_out_cstr("E_KAZE_PARAM: compile did not return hex bytecode");
        return 0;
    }
    free(kz_cached_bc);
    kz_cached_bc = bc;
    kz_cached_len = bc_len;
    snprintf(kz_cached_entry, sizeof kz_cached_entry, "%s", entry != NULL ? entry : "main");
    kz_last_ok = 1;
    kz_set_out_cstr("prepared");
    return 1;
}

const char *kaze_invoke(const char *args_json)
{
    size_t idx = 0, i, n, guard;
    int found = 0;
    kz_slice_status_t status = KZ_SLICE_YIELD;
    if (kz_cached_bc == NULL) {
        kz_last_ok = 0;
        kz_set_out_cstr("E_KAZE_STATE: no prepared program");
        return kz_out;
    }
    if (kz_vm != NULL) { kz_vm_destroy(kz_vm); kz_vm = NULL; }
    kz_vm = kz_vm_create(kz_cached_bc, kz_cached_len, KAZE_WASM_VM_BYTES, KAZE_WASM_FUEL);
    if (kz_vm == NULL) {
        kz_last_ok = 0;
        kz_set_out(kz_vm_last_error(), strlen(kz_vm_last_error()));
        return kz_out;
    }
    /* The default collection budget is 4 MiB; a stdlib suite that builds a
     * few large lists is still a bounded workload, so give the VM room. */
    (void)kz_vm_set_heap_limit(kz_vm, KAZE_WASM_HEAP);
    n = kz_vm_item_count(kz_vm);
    for (i = 0; i < n; i++) {
        const char *nm = kz_vm_item_name(kz_vm, i);
        if (nm != NULL && strcmp(nm, kz_cached_entry) == 0) { idx = i; found = 1; break; }
    }
    if (!found) {
        kz_last_ok = 0;
        kz_set_out_cstr("E_KAZE_ENTRY: no such routine");
        return kz_out;
    }
    if (!kz_vm_start(kz_vm, idx, (args_json != NULL && args_json[0] != 0) ? args_json : NULL)) {
        kz_embed_result_t r = kz_vm_finish(kz_vm);
        kz_set_result(r);
        return kz_out;
    }
    for (guard = 0; guard < 1000000u; guard++) {
        const char *f = NULL, *v = NULL, *a = NULL;
        status = kz_vm_step_slice(kz_vm, 4096, &f, &v, &a);
        if (status == KZ_SLICE_DONE || status == KZ_SLICE_ERR || status == KZ_SLICE_CAP_REQ) break;
    }
    if (status == KZ_SLICE_CAP_REQ) {
        kz_last_ok = 0;
        kz_set_out_cstr("E_CAP_MISSING: the playground host grants no capabilities to this build");
    } else if (status == KZ_SLICE_ERR) {
        kz_embed_result_t r = kz_vm_finish(kz_vm);
        kz_set_result(r);
    } else {
        const char *json = kz_vm_value_json(kz_vm);
        kz_last_ok = 1;
        kz_set_out(json, strlen(json));
    }
    return kz_out;
}
