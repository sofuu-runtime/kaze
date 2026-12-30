/* kaze_kir_http.c — zero-duplication http_fetch bridge onto dist/kaze_http.h.
 *
 * Supplies the tiny KzValue shim that dist/kaze_http.h expects so every TLS,
 * DNS-pinning, redirect allowlist, private-IP blocking, and CRLF header check
 * stays byte-for-byte identical between legacy and KIR.
 */
#include "kaze_kir_http.h"
#include "kaze_kir_rt.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef KZ_MAYBE_UNUSED
#define KZ_MAYBE_UNUSED __attribute__((unused))
#endif

typedef enum {
    KZ_VAL_NIL = 0,
    KZ_VAL_BOOL = 1,
    KZ_VAL_NUM = 2,
    KZ_VAL_STR = 3,
    KZ_VAL_LIST = 4
} KzValueKind;

typedef struct KzValue {
    KzValueKind kind;
    union {
        int boolean;
        double number;
        struct { const char *data; } str;
        KzKirVal kir;
    } as;
} KzValue;

static inline KzValue kz_bool(int b) { KzValue v; v.kind = KZ_VAL_BOOL; v.as.boolean = b ? 1 : 0; return v; }
static inline KzValue kz_num(double d) { KzValue v; v.kind = KZ_VAL_NUM; v.as.number = d; return v; }
static inline KzValue kz_str(const char *s) { KzValue v; v.kind = KZ_VAL_STR; v.as.str.data = s ? s : ""; return v; }
static inline const char *kz_str_alloc_copy(const char *s) { return kz_kir_as_cstr(kz_kir_str(s ? s : "")); }
static inline const char *kz_to_string(KzValue v) { return (v.kind == KZ_VAL_STR && v.as.str.data) ? v.as.str.data : ""; }
static inline KzValue kz_list_from(size_t n, const KzValue *items) {
    KzKirVal vec = kz_kir_vec_new((int64_t)n);
    size_t i;
    KzValue out;
    for (i = 0; i < n; i++) {
        if (items[i].kind == KZ_VAL_BOOL) kz_kir_vec_push(vec, kz_kir_bool(items[i].as.boolean));
        else if (items[i].kind == KZ_VAL_NUM) kz_kir_vec_push(vec, kz_kir_f64(items[i].as.number));
        else if (items[i].kind == KZ_VAL_STR) kz_kir_vec_push(vec, kz_kir_str(items[i].as.str.data));
        else kz_kir_vec_push(vec, kz_kir_unit());
    }
    out.kind = KZ_VAL_LIST;
    out.as.kir = vec;
    return out;
}

#include "kaze_http.h"

static kz_kir_ext_fn g_http_prev_ext = NULL;

static KzValue kir_to_kzv(KzKirVal v)
{
    uint64_t tag = v & KZ_KIR_TAG_MASK;
    if (tag == KZ_KIR_TAG_BOOL) return kz_bool((int)(v & 1u));
    if (tag == KZ_KIR_TAG_I48) return kz_num((double)kz_kir_as_i64(v));
    if (tag == KZ_KIR_TAG_UNIT) return kz_str("");
    if (tag == KZ_KIR_TAG_OBJ) {
        KzKirObj *o = (KzKirObj *)(uintptr_t)(v & KZ_KIR_PAY_MASK);
        if (o && o->kind == KZ_KIR_I64) return kz_num((double)o->as.i);
        return kz_str(kz_kir_as_cstr(v));
    }
    return kz_num(kz_kir_as_f64(v));
}

static int kz_kir_http_dispatch(const char *name, int64_t nargs, KzKirVal *args, KzKirVal *out)
{
    if (strcmp(name, "http_fetch") == 0 && nargs >= 5) {
        KzValue r = kz_http_request(kir_to_kzv(args[0]), kir_to_kzv(args[1]),
                                    kir_to_kzv(args[2]), kir_to_kzv(args[3]),
                                    kir_to_kzv(args[4]));
        *out = (r.kind == KZ_VAL_LIST) ? r.as.kir : kz_kir_unit();
        return 1;
    }
    if (g_http_prev_ext != NULL) return g_http_prev_ext(name, nargs, args, out);
    return 0;
}

void kz_kir_http_register(void)
{
    kz_kir_ext_fn cur = kz_kir_rt_get_ext();
    if (cur != kz_kir_http_dispatch) {
        g_http_prev_ext = cur;
        kz_kir_rt_set_ext(kz_kir_http_dispatch);
    }
}
