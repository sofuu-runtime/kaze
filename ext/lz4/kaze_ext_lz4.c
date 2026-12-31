/* kaze_ext_lz4.c -- bounded LZ4. */
#include "kaze_ext_lz4.h"
#include "kaze_ext_abi.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifdef KAZE_HAVE_LZ4
#include <lz4.h>
#endif

static kz_kir_ext_fn g_prev = NULL;

static int bytes_from_val(KzKirVal v, unsigned char **out, size_t *n)
{
    if (kz_kir_kind_of(v) == KZ_KIR_VEC) {
        int64_t m = kz_kir_as_i64(kz_kir_len(v));
        int64_t i;
        unsigned char *buf;
        if (m < 0 || m > (64 * 1024 * 1024)) return 0;
        buf = (unsigned char *)malloc((size_t)(m ? m : 1));
        if (!buf) return 0;
        for (i = 0; i < m; i++) buf[i] = (unsigned char)(kz_kir_as_i64(kz_kir_index_get(v, kz_kir_i64(i), 0)) & 255);
        *out = buf;
        *n = (size_t)m;
        return 1;
    }
    {
        const char *s = kz_kir_as_cstr(v);
        size_t len = s ? strlen(s) : 0;
        unsigned char *buf = (unsigned char *)malloc(len ? len : 1);
        if (!buf) return 0;
        if (len) memcpy(buf, s, len);
        *out = buf;
        *n = len;
        return 1;
    }
}

static KzKirVal bytes_to_list(const unsigned char *p, size_t n)
{
    KzKirVal vec = kz_kir_vec_new((int64_t)n);
    size_t i;
    for (i = 0; i < n; i++) kz_kir_vec_push(vec, kz_kir_i64(p ? p[i] : 0));
    return vec;
}

static int lz4_dispatch(const char *name, int64_t nargs, KzKirVal *args, KzKirVal *out)
{
    if (!name || strncmp(name, "lz4_", 4) != 0) {
        if (g_prev) return g_prev(name, nargs, args, out);
        return 0;
    }
    if (strcmp(name, "lz4_available") == 0) {
#ifdef KAZE_HAVE_LZ4
        *out = kz_kir_bool(1);
#else
        *out = kz_kir_bool(0);
#endif
        return 1;
    }
    if (strcmp(name, "lz4_compress") == 0 && nargs >= 1) {
        unsigned char *in = NULL, *prod = NULL;
        size_t n = 0;
        int bound, wrote;
        if (!bytes_from_val(args[0], &in, &n)) {
            kz_ext_recover("E_EXT_LZ4_UNAVAILABLE");
            *out = kz_kir_vec_new(0);
            return 1;
        }
#ifdef KAZE_HAVE_LZ4
        bound = LZ4_compressBound((int)n);
        prod = (unsigned char *)malloc(bound > 0 ? (size_t)bound : 1u);
        wrote = prod ? LZ4_compress_default((const char *)in, (char *)prod, (int)n, bound) : 0;
        free(in);
        if (wrote <= 0) {
            free(prod);
            kz_ext_recover("E_EXT_LZ4_UNAVAILABLE");
            *out = kz_kir_vec_new(0);
            return 1;
        }
        *out = bytes_to_list(prod, (size_t)wrote);
        free(prod);
        return 1;
#else
        free(in);
        kz_ext_recover("E_EXT_LZ4_UNAVAILABLE");
        *out = kz_kir_vec_new(0);
        return 1;
#endif
    }
    if (strcmp(name, "lz4_decompress") == 0 && nargs >= 2) {
        unsigned char *in = NULL, *prod = NULL;
        size_t n = 0;
        int64_t cap = kz_ext_i64(args[1]);
        int wrote;
        if (cap <= 0) {
            kz_ext_recover("E_EXT_LZ4_LIMIT");
            *out = kz_kir_vec_new(0);
            return 1;
        }
        if (!bytes_from_val(args[0], &in, &n)) {
            kz_ext_recover("E_EXT_LZ4_UNAVAILABLE");
            *out = kz_kir_vec_new(0);
            return 1;
        }
#ifdef KAZE_HAVE_LZ4
        prod = (unsigned char *)malloc((size_t)cap);
        wrote = prod ? LZ4_decompress_safe((const char *)in, (char *)prod, (int)n, (int)cap) : -1;
        free(in);
        if (wrote < 0) {
            free(prod);
            kz_ext_recover(wrote == -1 ? "E_EXT_LZ4_LIMIT" : "E_EXT_LZ4_UNAVAILABLE");
            *out = kz_kir_vec_new(0);
            return 1;
        }
        *out = bytes_to_list(prod, (size_t)wrote);
        free(prod);
        return 1;
#else
        free(in);
        kz_ext_recover("E_EXT_LZ4_UNAVAILABLE");
        *out = kz_kir_vec_new(0);
        return 1;
#endif
    }
    if (g_prev) return g_prev(name, nargs, args, out);
    return 0;
}

static void lz4_shutdown(void) {}

void kz_ext_register_lz4(void)
{
    KzExtDesc d;
    g_prev = kz_kir_rt_get_ext();
    d.abi_version = KAZE_EXT_ABI_VERSION;
    d.name = "lz4";
    d.required_cap = "";
    d.dispatch = lz4_dispatch;
    d.shutdown = lz4_shutdown;
    kz_ext_register(&d);
}
