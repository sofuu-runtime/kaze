/* kaze_ext_lzma.c -- bounded LZMA/XZ. */
#include "kaze_ext_lzma.h"
#include "kaze_ext_abi.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifdef KAZE_HAVE_LZMA
#include <lzma.h>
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

static int lzma_dispatch(const char *name, int64_t nargs, KzKirVal *args, KzKirVal *out)
{
    if (!name || strncmp(name, "lzma_", 5) != 0) {
        if (g_prev) return g_prev(name, nargs, args, out);
        return 0;
    }
    if (strcmp(name, "lzma_available") == 0) {
#ifdef KAZE_HAVE_LZMA
        *out = kz_kir_bool(1);
#else
        *out = kz_kir_bool(0);
#endif
        return 1;
    }
    if (strcmp(name, "lzma_compress") == 0 && nargs >= 1) {
        unsigned char *in = NULL, *prod = NULL;
        size_t n = 0, out_n = 0, bound;
        if (!bytes_from_val(args[0], &in, &n)) {
            kz_ext_recover("E_EXT_LZMA_UNAVAILABLE");
            *out = kz_kir_vec_new(0);
            return 1;
        }
#ifdef KAZE_HAVE_LZMA
        bound = lzma_stream_buffer_bound(n);
        prod = (unsigned char *)malloc(bound ? bound : 1u);
        if (!prod || lzma_easy_buffer_encode(6, LZMA_CHECK_CRC32, NULL, in, n, prod, &out_n, bound) != LZMA_OK) {
            free(in); free(prod);
            kz_ext_recover("E_EXT_LZMA_UNAVAILABLE");
            *out = kz_kir_vec_new(0);
            return 1;
        }
        free(in);
        *out = bytes_to_list(prod, out_n);
        free(prod);
        return 1;
#else
        free(in);
        kz_ext_recover("E_EXT_LZMA_UNAVAILABLE");
        *out = kz_kir_vec_new(0);
        return 1;
#endif
    }
    if (strcmp(name, "lzma_decompress") == 0 && nargs >= 2) {
        unsigned char *in = NULL, *prod = NULL;
        size_t n = 0, in_pos = 0, out_pos = 0;
        int64_t cap = kz_ext_i64(args[1]);
        uint64_t memlimit = UINT64_MAX;
        if (cap <= 0) {
            kz_ext_recover("E_EXT_LZMA_LIMIT");
            *out = kz_kir_vec_new(0);
            return 1;
        }
        if (!bytes_from_val(args[0], &in, &n)) {
            kz_ext_recover("E_EXT_LZMA_UNAVAILABLE");
            *out = kz_kir_vec_new(0);
            return 1;
        }
#ifdef KAZE_HAVE_LZMA
        prod = (unsigned char *)malloc((size_t)cap);
        if (!prod || lzma_stream_buffer_decode(&memlimit, 0, NULL, in, &in_pos, n, prod, &out_pos, (size_t)cap) != LZMA_OK) {
            free(in); free(prod);
            kz_ext_recover(out_pos >= (size_t)cap ? "E_EXT_LZMA_LIMIT" : "E_EXT_LZMA_UNAVAILABLE");
            *out = kz_kir_vec_new(0);
            return 1;
        }
        free(in);
        *out = bytes_to_list(prod, out_pos);
        free(prod);
        return 1;
#else
        free(in);
        kz_ext_recover("E_EXT_LZMA_UNAVAILABLE");
        *out = kz_kir_vec_new(0);
        return 1;
#endif
    }
    if (g_prev) return g_prev(name, nargs, args, out);
    return 0;
}

static void lzma_shutdown(void) {}

void kz_ext_register_lzma(void)
{
    KzExtDesc d;
    g_prev = kz_kir_rt_get_ext();
    d.abi_version = KAZE_EXT_ABI_VERSION;
    d.name = "lzma";
    d.required_cap = "";
    d.dispatch = lzma_dispatch;
    d.shutdown = lzma_shutdown;
    kz_ext_register(&d);
}
