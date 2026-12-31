/* kaze_ext_compress.c -- bounded gzip/deflate/zstd (Plan 36 E3). */
#include "kaze_ext_compress.h"
#include "kaze_ext_abi.h"

#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

#ifdef KAZE_HAVE_ZSTD
#include <zstd.h>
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
        for (i = 0; i < m; i++) {
            int64_t b = kz_kir_as_i64(kz_kir_index_get(v, kz_kir_i64(i), 0));
            buf[i] = (unsigned char)(b & 255);
        }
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

static int zlib_deflate_all(const unsigned char *in, size_t n, int level, int window,
                            unsigned char **out, size_t *out_n)
{
    z_stream zs;
    int rc;
    size_t cap;
    unsigned char *buf;
    memset(&zs, 0, sizeof zs);
    if (level < 0) level = 6;
    if (level > 9) level = 9;
    if (deflateInit2(&zs, level, Z_DEFLATED, window, 8, Z_DEFAULT_STRATEGY) != Z_OK) return 0;
    cap = deflateBound(&zs, (uLong)n);
    if (cap < 64) cap = 64;
    buf = (unsigned char *)malloc(cap);
    if (!buf) { deflateEnd(&zs); return 0; }
    zs.next_in = (Bytef *)in;
    zs.avail_in = (uInt)n;
    zs.next_out = buf;
    zs.avail_out = (uInt)cap;
    rc = deflate(&zs, Z_FINISH);
    if (rc != Z_STREAM_END) {
        free(buf);
        deflateEnd(&zs);
        return 0;
    }
    *out_n = cap - zs.avail_out;
    *out = buf;
    deflateEnd(&zs);
    return 1;
}

static int zlib_inflate_all(const unsigned char *in, size_t n, int window,
                            size_t max_out, unsigned char **out, size_t *out_n)
{
    z_stream zs;
    int rc;
    size_t cap = 256;
    unsigned char *buf;
    memset(&zs, 0, sizeof zs);
    if (max_out == 0) return -2;
    if (inflateInit2(&zs, window) != Z_OK) return 0;
    if (cap > max_out) cap = max_out;
    buf = (unsigned char *)malloc(cap ? cap : 1);
    if (!buf) { inflateEnd(&zs); return 0; }
    zs.next_in = (Bytef *)in;
    zs.avail_in = (uInt)n;
    zs.next_out = buf;
    zs.avail_out = (uInt)cap;
    for (;;) {
        rc = inflate(&zs, Z_NO_FLUSH);
        if (rc == Z_STREAM_END) break;
        if (rc != Z_OK) {
            free(buf);
            inflateEnd(&zs);
            return 0;
        }
        if (zs.avail_out == 0) {
            size_t used = cap;
            size_t ncap;
            unsigned char *nb;
            if (used >= max_out) {
                free(buf);
                inflateEnd(&zs);
                return -2;
            }
            ncap = cap * 2;
            if (ncap > max_out) ncap = max_out;
            if (ncap <= cap) {
                free(buf);
                inflateEnd(&zs);
                return -2;
            }
            nb = (unsigned char *)realloc(buf, ncap);
            if (!nb) { free(buf); inflateEnd(&zs); return 0; }
            buf = nb;
            zs.next_out = buf + used;
            zs.avail_out = (uInt)(ncap - used);
            cap = ncap;
        }
    }
    if (zs.avail_in != 0) {
        free(buf);
        inflateEnd(&zs);
        return 0;
    }
    *out_n = cap - zs.avail_out;
    *out = buf;
    inflateEnd(&zs);
    return 1;
}

static int compress_dispatch(const char *name, int64_t nargs, KzKirVal *args, KzKirVal *out)
{
    unsigned char *in = NULL, *prod = NULL;
    size_t n = 0, pn = 0;
    int level = 6;
    int64_t cap;
    int rc;
    if (name == NULL) return 0;
    if (strcmp(name, "zstd_available") == 0) {
#ifdef KAZE_HAVE_ZSTD
        *out = kz_kir_bool(1);
#else
        *out = kz_kir_bool(0);
#endif
        return 1;
    }
    if (strncmp(name, "gzip_", 5) != 0 && strncmp(name, "deflate_", 8) != 0 &&
        strncmp(name, "zstd_", 5) != 0) {
        if (g_prev) return g_prev(name, nargs, args, out);
        return 0;
    }
    if (nargs < 1 || !bytes_from_val(args[0], &in, &n)) {
        kz_ext_recover("E_EXT_COMPRESS_INPUT");
        *out = kz_kir_vec_new(0);
        return 1;
    }
    if (nargs >= 2) level = (int)kz_kir_as_i64(args[1]);

    if (strcmp(name, "gzip_compress") == 0) {
        rc = zlib_deflate_all(in, n, level, 15 + 16, &prod, &pn);
    } else if (strcmp(name, "deflate_compress") == 0) {
        rc = zlib_deflate_all(in, n, level, 15, &prod, &pn);
    } else if (strcmp(name, "gzip_decompress") == 0 || strcmp(name, "deflate_decompress") == 0) {
        int window = (name[0] == 'g') ? (15 + 16) : 15;
        if (nargs < 2) {
            free(in);
            kz_ext_recover("E_EXT_COMPRESS_LIMIT");
            *out = kz_kir_vec_new(0);
            return 1;
        }
        cap = kz_kir_as_i64(args[1]);
        if (cap <= 0) {
            free(in);
            kz_ext_recover("E_EXT_COMPRESS_LIMIT");
            *out = kz_kir_vec_new(0);
            return 1;
        }
        rc = zlib_inflate_all(in, n, window, (size_t)cap, &prod, &pn);
        free(in);
        if (rc == -2) {
            kz_ext_recover("E_EXT_COMPRESS_LIMIT");
            *out = kz_kir_vec_new(0);
            return 1;
        }
        if (rc != 1) {
            kz_ext_recover("E_EXT_COMPRESS_FRAME");
            *out = kz_kir_vec_new(0);
            return 1;
        }
        *out = bytes_to_list(prod, pn);
        free(prod);
        return 1;
    } else if (strcmp(name, "zstd_compress") == 0) {
#ifdef KAZE_HAVE_ZSTD
        size_t bound = ZSTD_compressBound(n);
        prod = (unsigned char *)malloc(bound ? bound : 1);
        if (!prod) { free(in); kz_kir_trap("Fatal", "E_KAZE_OOM", 0); *out = kz_kir_vec_new(0); return 1; }
        pn = ZSTD_compress(prod, bound, in, n, level);
        rc = ZSTD_isError(pn) ? 0 : 1;
#else
        rc = -3;
#endif
    } else if (strcmp(name, "zstd_decompress") == 0) {
        if (nargs < 2) {
            free(in);
            kz_ext_recover("E_EXT_COMPRESS_LIMIT");
            *out = kz_kir_vec_new(0);
            return 1;
        }
        cap = kz_kir_as_i64(args[1]);
#ifdef KAZE_HAVE_ZSTD
        {
            unsigned long long frame = ZSTD_getFrameContentSize(in, n);
            size_t frame_sz = ZSTD_findFrameCompressedSize(in, n);
            if (cap <= 0) rc = -2;
            else if (ZSTD_isError(frame_sz) || frame_sz != n) rc = 0;
            else if (frame != ZSTD_CONTENTSIZE_ERROR && frame != ZSTD_CONTENTSIZE_UNKNOWN &&
                     frame > (unsigned long long)cap) rc = -2;
            else {
                size_t dest = (frame != ZSTD_CONTENTSIZE_UNKNOWN && frame != ZSTD_CONTENTSIZE_ERROR)
                    ? (size_t)frame : (size_t)cap;
                if (dest > (size_t)cap) dest = (size_t)cap;
                prod = (unsigned char *)malloc(dest ? dest : 1);
                if (!prod) { free(in); kz_kir_trap("Fatal", "E_KAZE_OOM", 0); *out = kz_kir_vec_new(0); return 1; }
                pn = ZSTD_decompress(prod, dest, in, n);
                if (ZSTD_isError(pn)) rc = 0;
                else if (pn > (size_t)cap) rc = -2;
                else rc = 1;
            }
        }
#else
        rc = -3;
#endif
        free(in);
        if (rc == -3) {
            kz_ext_recover("E_EXT_COMPRESS_UNSUPPORTED");
            *out = kz_kir_vec_new(0);
            return 1;
        }
        if (rc == -2) {
            free(prod);
            kz_ext_recover("E_EXT_COMPRESS_LIMIT");
            *out = kz_kir_vec_new(0);
            return 1;
        }
        if (rc != 1) {
            free(prod);
            kz_ext_recover("E_EXT_COMPRESS_FRAME");
            *out = kz_kir_vec_new(0);
            return 1;
        }
        *out = bytes_to_list(prod, pn);
        free(prod);
        return 1;
    } else {
        free(in);
        if (g_prev) return g_prev(name, nargs, args, out);
        return 0;
    }

    free(in);
    if (rc == -3) {
        kz_ext_recover("E_EXT_COMPRESS_UNSUPPORTED");
        *out = kz_kir_vec_new(0);
        return 1;
    }
    if (rc != 1) {
        free(prod);
        kz_ext_recover("E_EXT_COMPRESS_FRAME");
        *out = kz_kir_vec_new(0);
        return 1;
    }
    *out = bytes_to_list(prod, pn);
    free(prod);
    return 1;
}

void kz_ext_register_compress(void)
{
    KzExtDesc d;
    g_prev = kz_kir_rt_get_ext();
    d.abi_version = KAZE_EXT_ABI_VERSION;
    d.name = "compress";
    d.required_cap = "";
    d.dispatch = compress_dispatch;
    d.shutdown = NULL;
    kz_ext_register(&d);
}
