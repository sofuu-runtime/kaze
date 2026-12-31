/* kaze_ext_media.c -- PNG/JPEG/WebP + WAV (Plan 36 E4a).
 *
 * stb/dr_wav were not present on this machine and Plan 36 forbids downloading
 * them, so this shim uses the system libpng / libjpeg / optional libwebp and a
 * local WAV/PCM reader-writer. Pixel and byte caps are enforced from headers
 * before any decode buffer is allocated. */
#include "kaze_ext_media.h"
#include "kaze_ext_abi.h"

#include <limits.h>
#include <math.h>
#include <setjmp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <png.h>
#include <jpeglib.h>
#ifdef KAZE_HAVE_WEBP
#include <webp/decode.h>
#include <webp/encode.h>
#endif

#define KZ_MEDIA_MAX_W 8192
#define KZ_MEDIA_MAX_H 8192
#define KZ_MEDIA_MAX_C 4
#define KZ_MEDIA_MAX_BYTES (64u * 1024u * 1024u)
#define KZ_MEDIA_MAX_FRAMES (16u * 1024u * 1024u)

static kz_kir_ext_fn g_prev = NULL;

static int bytes_from_val(KzKirVal v, unsigned char **out, size_t *n)
{
    if (kz_kir_kind_of(v) == KZ_KIR_VEC) {
        int64_t m = kz_kir_as_i64(kz_kir_len(v)), i;
        unsigned char *buf;
        if (m < 0 || (size_t)m > KZ_MEDIA_MAX_BYTES) return 0;
        buf = (unsigned char *)malloc((size_t)(m ? m : 1));
        if (!buf) return 0;
        for (i = 0; i < m; i++)
            buf[i] = (unsigned char)(kz_kir_as_i64(kz_kir_index_get(v, kz_kir_i64(i), 0)) & 255);
        *out = buf; *n = (size_t)m; return 1;
    }
    {
        const char *s = kz_kir_as_cstr(v);
        size_t len = s ? strlen(s) : 0;
        unsigned char *buf = (unsigned char *)malloc(len ? len : 1);
        if (!buf) return 0;
        if (len) memcpy(buf, s, len);
        *out = buf; *n = len; return 1;
    }
}

static KzKirVal bytes_to_list(const unsigned char *p, size_t n)
{
    KzKirVal vec = kz_kir_vec_new((int64_t)n);
    size_t i;
    for (i = 0; i < n; i++) kz_kir_vec_push(vec, kz_kir_i64(p ? p[i] : 0));
    return vec;
}

static int mul_ok(size_t a, size_t b, size_t *out)
{
    if (a != 0 && b > SIZE_MAX / a) return 0;
    *out = a * b;
    return 1;
}

static int dims_ok(int w, int h, int c, size_t *bytes)
{
    size_t wh, whc;
    if (w <= 0 || h <= 0 || c <= 0) return 0;
    if (w > KZ_MEDIA_MAX_W || h > KZ_MEDIA_MAX_H || c > KZ_MEDIA_MAX_C) return 0;
    if (!mul_ok((size_t)w, (size_t)h, &wh)) return 0;
    if (!mul_ok(wh, (size_t)c, &whc)) return 0;
    if (whc > KZ_MEDIA_MAX_BYTES) return 0;
    *bytes = whc;
    return 1;
}

static KzKirVal image_record(int w, int h, int c, const unsigned char *pix)
{
    const char *keys[4] = { "width", "height", "channels", "pixels" };
    KzKirVal vals[4];
    size_t n = 0;
    dims_ok(w, h, c, &n);
    vals[0] = kz_kir_i64(w);
    vals[1] = kz_kir_i64(h);
    vals[2] = kz_kir_i64(c);
    vals[3] = bytes_to_list(pix, n);
    return kz_kir_record_new("MediaImage", 4, keys, vals);
}

static int decode_png(const unsigned char *in, size_t n, int *w, int *h, int *c, unsigned char **pix)
{
    png_image img;
    size_t bytes = 0;
    memset(&img, 0, sizeof img);
    img.version = PNG_IMAGE_VERSION;
    if (!png_image_begin_read_from_memory(&img, in, n)) return 0;
    img.format = PNG_FORMAT_RGBA;
    *w = (int)img.width; *h = (int)img.height; *c = 4;
    if (!dims_ok(*w, *h, *c, &bytes)) {
        png_image_free(&img);
        return -2;
    }
    *pix = (unsigned char *)malloc(bytes);
    if (!*pix) { png_image_free(&img); return 0; }
    if (!png_image_finish_read(&img, NULL, *pix, 0, NULL)) {
        free(*pix); *pix = NULL; png_image_free(&img); return 0;
    }
    return 1;
}

static int encode_png(int w, int h, int c, const unsigned char *pix, unsigned char **out, size_t *n)
{
    png_image img;
    png_alloc_size_t cap = 0;
    memset(&img, 0, sizeof img);
    img.version = PNG_IMAGE_VERSION;
    img.width = (png_uint_32)w;
    img.height = (png_uint_32)h;
    img.format = (c == 4) ? PNG_FORMAT_RGBA : (c == 3) ? PNG_FORMAT_RGB : (c == 2) ? PNG_FORMAT_GA : PNG_FORMAT_GRAY;
    if (!png_image_write_to_memory(&img, NULL, &cap, 0, pix, 0, NULL)) return 0;
    *out = (unsigned char *)malloc(cap ? cap : 1);
    if (!*out) return 0;
    if (!png_image_write_to_memory(&img, *out, &cap, 0, pix, 0, NULL)) { free(*out); return 0; }
    *n = (size_t)cap;
    return 1;
}

struct kz_jpeg_err {
    struct jpeg_error_mgr pub;
    jmp_buf jump;
};

static void kz_jpeg_error_exit(j_common_ptr cinfo)
{
    struct kz_jpeg_err *err = (struct kz_jpeg_err *)cinfo->err;
    longjmp(err->jump, 1);
}

static void kz_jpeg_silent(j_common_ptr cinfo)
{
    (void)cinfo;
}

static void kz_jpeg_emit_silent(j_common_ptr cinfo, int msg_level)
{
    (void)cinfo;
    (void)msg_level;
}

static int decode_jpeg(const unsigned char *in, size_t n, int *w, int *h, int *c, unsigned char **pix)
{
    struct jpeg_decompress_struct cinfo;
    struct kz_jpeg_err jerr;
    size_t bytes = 0, row;
    JSAMPARRAY buf;
    int y = 0;
    int created = 0;
    *pix = NULL;
    cinfo.err = jpeg_std_error(&jerr.pub);
    jerr.pub.error_exit = kz_jpeg_error_exit;
    jerr.pub.output_message = kz_jpeg_silent;
    jerr.pub.emit_message = kz_jpeg_emit_silent;
    if (setjmp(jerr.jump)) {
        if (created) jpeg_destroy_decompress(&cinfo);
        free(*pix);
        *pix = NULL;
        return 0;
    }
    jpeg_create_decompress(&cinfo);
    created = 1;
    jpeg_mem_src(&cinfo, in, (unsigned long)n);
    if (jpeg_read_header(&cinfo, TRUE) != JPEG_HEADER_OK) { jpeg_destroy_decompress(&cinfo); return 0; }
    *w = (int)cinfo.image_width; *h = (int)cinfo.image_height; *c = 3;
    if (!dims_ok(*w, *h, *c, &bytes)) { jpeg_destroy_decompress(&cinfo); return -2; }
    cinfo.out_color_space = JCS_RGB;
    jpeg_start_decompress(&cinfo);
    *w = (int)cinfo.output_width; *h = (int)cinfo.output_height; *c = (int)cinfo.output_components;
    if (!dims_ok(*w, *h, *c, &bytes)) { jpeg_destroy_decompress(&cinfo); return -2; }
    *pix = (unsigned char *)malloc(bytes);
    if (!*pix) { jpeg_destroy_decompress(&cinfo); return 0; }
    row = (size_t)(*w) * (size_t)(*c);
    buf = (*cinfo.mem->alloc_sarray)((j_common_ptr)&cinfo, JPOOL_IMAGE, (JDIMENSION)row, 1);
    while (cinfo.output_scanline < cinfo.output_height) {
        jpeg_read_scanlines(&cinfo, buf, 1);
        memcpy(*pix + (size_t)y * row, buf[0], row);
        y++;
    }
    jpeg_finish_decompress(&cinfo);
    jpeg_destroy_decompress(&cinfo);
    return 1;
}

static int encode_jpeg(int w, int h, int c, const unsigned char *pix, unsigned char **out, size_t *n)
{
    struct jpeg_compress_struct cinfo;
    struct jpeg_error_mgr jerr;
    unsigned char *mem = NULL;
    unsigned long memn = 0;
    JSAMPROW rowp[1];
    int y;
    if (c != 3 && c != 1) return 0;
    cinfo.err = jpeg_std_error(&jerr);
    jerr.output_message = kz_jpeg_silent;
    jpeg_create_compress(&cinfo);
    jpeg_mem_dest(&cinfo, &mem, &memn);
    cinfo.image_width = (JDIMENSION)w;
    cinfo.image_height = (JDIMENSION)h;
    cinfo.input_components = c;
    cinfo.in_color_space = (c == 1) ? JCS_GRAYSCALE : JCS_RGB;
    jpeg_set_defaults(&cinfo);
    jpeg_set_quality(&cinfo, 90, TRUE);
    jpeg_start_compress(&cinfo, TRUE);
    for (y = 0; y < h; y++) {
        rowp[0] = (JSAMPROW)(pix + (size_t)y * (size_t)w * (size_t)c);
        jpeg_write_scanlines(&cinfo, rowp, 1);
    }
    jpeg_finish_compress(&cinfo);
    jpeg_destroy_compress(&cinfo);
    *out = mem; *n = (size_t)memn;
    return mem != NULL;
}

static uint32_t rd32(const unsigned char *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint16_t rd16(const unsigned char *p) {
    return (uint16_t)(p[0] | (p[1] << 8));
}
static void wr32(unsigned char *p, uint32_t v) {
    p[0] = (unsigned char)v; p[1] = (unsigned char)(v >> 8); p[2] = (unsigned char)(v >> 16); p[3] = (unsigned char)(v >> 24);
}
static void wr16(unsigned char *p, uint16_t v) {
    p[0] = (unsigned char)v; p[1] = (unsigned char)(v >> 8);
}

static int wav_guid_eq(const unsigned char *g, unsigned kind)
{
    static const unsigned char pcm[16] = {
        0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00,
        0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71
    };
    static const unsigned char ieee[16] = {
        0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00,
        0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71
    };
    return memcmp(g, kind == 3 ? ieee : pcm, 16) == 0;
}

static int wav_bits_ok(int fmt, int bits)
{
    if (fmt == 1) return bits == 8 || bits == 16 || bits == 24 || bits == 32;
    if (fmt == 3) return bits == 32;
    return 0;
}

static int decode_wav(const unsigned char *in, size_t n, int *ch, int *sr, int *bits, unsigned char **pcm, size_t *pcm_n)
{
    size_t i = 12;
    int got_fmt = 0;
    if (n < 12) return 0;
    if (memcmp(in, "RIFF", 4) != 0 || memcmp(in + 8, "WAVE", 4) != 0) return 0;
    while (i + 8 <= n) {
        uint32_t sz = rd32(in + i + 4);
        if (i + 8 + sz < i) return 0;
        if (memcmp(in + i, "fmt ", 4) == 0 && sz >= 16) {
            uint16_t fmt = rd16(in + i + 8);
            *ch = rd16(in + i + 10);
            *sr = (int)rd32(in + i + 12);
            *bits = rd16(in + i + 22);
            if (fmt == 0xFFFE) {
                uint16_t sub;
                if (sz < 40 || i + 8 + 40 > n) return 0;
                sub = rd16(in + i + 8 + 24);
                if (sub != 1 && sub != 3) return 0;
                if (!wav_guid_eq(in + i + 8 + 24, sub)) return 0;
                fmt = sub;
            }
            if (!wav_bits_ok(fmt, *bits)) return 0;
            if (*ch < 1 || *ch > 2) return 0;
            got_fmt = 1;
        } else if (memcmp(in + i, "data", 4) == 0) {
            if (!got_fmt) return 0;
            if (sz > KZ_MEDIA_MAX_BYTES) return -2;
            *pcm = (unsigned char *)malloc(sz ? sz : 1);
            if (!*pcm) return 0;
            if (i + 8 + sz > n) { free(*pcm); return 0; }
            memcpy(*pcm, in + i + 8, sz);
            *pcm_n = sz;
            return 1;
        }
        i += 8 + sz + (sz & 1);
    }
    return 0;
}

static int encode_wav(int ch, int sr, int bits, const unsigned char *pcm, size_t pcm_n,
                      unsigned char **out, size_t *n)
{
    size_t total = 44 + pcm_n + (pcm_n & 1);
    unsigned char *buf;
    uint16_t block;
    if (ch < 1 || ch > 2 || sr <= 0) return 0;
    if (bits != 8 && bits != 16 && bits != 24 && bits != 32) return 0;
    if (pcm_n % (size_t)(ch * (bits / 8)) != 0) return 0;
    block = (uint16_t)(ch * (bits / 8));
    if (total > KZ_MEDIA_MAX_BYTES) return 0;
    buf = (unsigned char *)malloc(total);
    if (!buf) return 0;
    memcpy(buf, "RIFF", 4); wr32(buf + 4, (uint32_t)(36 + pcm_n + (pcm_n & 1))); memcpy(buf + 8, "WAVE", 4);
    memcpy(buf + 12, "fmt ", 4); wr32(buf + 16, 16);
    wr16(buf + 20, (uint16_t)(bits == 32 ? 3 : 1));
    wr16(buf + 22, (uint16_t)ch);
    wr32(buf + 24, (uint32_t)sr);
    wr32(buf + 28, (uint32_t)(sr * block));
    wr16(buf + 32, block);
    wr16(buf + 34, (uint16_t)bits);
    memcpy(buf + 36, "data", 4); wr32(buf + 40, (uint32_t)pcm_n);
    memcpy(buf + 44, pcm, pcm_n);
    if (pcm_n & 1) buf[44 + pcm_n] = 0;
    *out = buf; *n = total;
    return 1;
}

static int media_dispatch(const char *name, int64_t nargs, KzKirVal *args, KzKirVal *out)
{
    if (name == NULL || strncmp(name, "media_", 6) != 0) {
        if (g_prev) return g_prev(name, nargs, args, out);
        return 0;
    }
    kz_ext_require_cap("media");

    if ((strcmp(name, "media_png_decode") == 0 || strcmp(name, "media_jpeg_decode") == 0 ||
         strcmp(name, "media_webp_decode") == 0) && nargs >= 1) {
        unsigned char *in = NULL, *pix = NULL;
        size_t n = 0;
        int w = 0, h = 0, c = 0, rc = 0;
        if (!bytes_from_val(args[0], &in, &n)) { kz_ext_recover("E_EXT_MEDIA_DECODE"); *out = KZ_KIR_TAG_UNIT; return 1; }
        if (strcmp(name, "media_png_decode") == 0) rc = decode_png(in, n, &w, &h, &c, &pix);
        else if (strcmp(name, "media_jpeg_decode") == 0) rc = decode_jpeg(in, n, &w, &h, &c, &pix);
        else {
#ifdef KAZE_HAVE_WEBP
            size_t bytes = 0;
            c = 4;
            if (!WebPGetInfo(in, n, &w, &h)) rc = 0;
            else if (!dims_ok(w, h, c, &bytes)) rc = -2;
            else {
                uint8_t *wp = WebPDecodeRGBA(in, n, &w, &h);
                if (!wp) rc = 0;
                else {
                    pix = (unsigned char *)malloc(bytes);
                    if (pix) memcpy(pix, wp, bytes);
                    WebPFree(wp);
                    rc = pix ? 1 : 0;
                }
            }
#else
            rc = -3;
#endif
        }
        free(in);
        if (rc == -3) { kz_ext_recover("E_EXT_MEDIA_UNSUPPORTED"); *out = KZ_KIR_TAG_UNIT; return 1; }
        if (rc == -2) { kz_ext_recover("E_EXT_MEDIA_LIMIT"); *out = KZ_KIR_TAG_UNIT; return 1; }
        if (rc != 1) { free(pix); kz_ext_recover("E_EXT_MEDIA_DECODE"); *out = KZ_KIR_TAG_UNIT; return 1; }
        *out = image_record(w, h, c, pix);
        free(pix);
        return 1;
    }
    if ((strcmp(name, "media_png_encode") == 0 || strcmp(name, "media_jpeg_encode") == 0) && nargs >= 4) {
        int w = (int)kz_kir_as_i64(args[0]);
        int h = (int)kz_kir_as_i64(args[1]);
        int c = (int)kz_kir_as_i64(args[2]);
        unsigned char *pix = NULL, *prod = NULL;
        size_t pn = 0, expect = 0, got = 0;
        if (!dims_ok(w, h, c, &expect)) { kz_ext_recover("E_EXT_MEDIA_LIMIT"); *out = kz_kir_vec_new(0); return 1; }
        if (!bytes_from_val(args[3], &pix, &got) || got < expect) {
            free(pix); kz_ext_recover("E_EXT_MEDIA_DECODE"); *out = kz_kir_vec_new(0); return 1;
        }
        if (strcmp(name, "media_png_encode") == 0) {
            if (!encode_png(w, h, c, pix, &prod, &pn)) { free(pix); kz_ext_recover("E_EXT_MEDIA_ENCODE"); *out = kz_kir_vec_new(0); return 1; }
        } else {
            if (!encode_jpeg(w, h, c, pix, &prod, &pn)) { free(pix); kz_ext_recover("E_EXT_MEDIA_ENCODE"); *out = kz_kir_vec_new(0); return 1; }
        }
        free(pix);
        *out = bytes_to_list(prod, pn);
        free(prod);
        return 1;
    }
    if (strcmp(name, "media_wav_decode") == 0 && nargs >= 1) {
        unsigned char *in = NULL, *pcm = NULL;
        size_t n = 0, pn = 0;
        int ch = 0, sr = 0, bits = 0, rc;
        const char *keys[4] = { "channels", "sample_rate", "bits", "pcm" };
        KzKirVal vals[4];
        if (!bytes_from_val(args[0], &in, &n)) { kz_ext_recover("E_EXT_MEDIA_DECODE"); *out = KZ_KIR_TAG_UNIT; return 1; }
        rc = decode_wav(in, n, &ch, &sr, &bits, &pcm, &pn);
        free(in);
        if (rc == -2) { kz_ext_recover("E_EXT_MEDIA_LIMIT"); *out = KZ_KIR_TAG_UNIT; return 1; }
        if (rc != 1) { kz_ext_recover("E_EXT_MEDIA_DECODE"); *out = KZ_KIR_TAG_UNIT; return 1; }
        vals[0] = kz_kir_i64(ch); vals[1] = kz_kir_i64(sr); vals[2] = kz_kir_i64(bits); vals[3] = bytes_to_list(pcm, pn);
        free(pcm);
        *out = kz_kir_record_new("MediaWav", 4, keys, vals);
        return 1;
    }
    if (strcmp(name, "media_wav_encode") == 0 && nargs >= 4) {
        int ch = (int)kz_kir_as_i64(args[0]);
        int sr = (int)kz_kir_as_i64(args[1]);
        int bits = (int)kz_kir_as_i64(args[2]);
        unsigned char *pcm = NULL, *prod = NULL;
        size_t n = 0, pn = 0;
        if (!bytes_from_val(args[3], &pcm, &n) || !encode_wav(ch, sr, bits, pcm, n, &prod, &pn)) {
            free(pcm); kz_ext_recover("E_EXT_MEDIA_ENCODE"); *out = kz_kir_vec_new(0); return 1;
        }
        free(pcm);
        *out = bytes_to_list(prod, pn);
        free(prod);
        return 1;
    }
    if (strcmp(name, "media_to_tensor") == 0 && nargs >= 1) {
        /* args[0] is a MediaImage record: emit F32 [C,H,W] as a flat list. */
        KzKirVal w_v = kz_kir_field_get(args[0], "width");
        KzKirVal h_v = kz_kir_field_get(args[0], "height");
        KzKirVal c_v = kz_kir_field_get(args[0], "channels");
        KzKirVal px = kz_kir_field_get(args[0], "pixels");
        int w = (int)kz_kir_as_i64(w_v), h = (int)kz_kir_as_i64(h_v), c = (int)kz_kir_as_i64(c_v);
        size_t bytes = 0;
        int64_t i, plane;
        KzKirVal outv;
        if (!dims_ok(w, h, c, &bytes) || kz_kir_kind_of(px) != KZ_KIR_VEC) {
            kz_ext_recover("E_EXT_MEDIA_DECODE"); *out = kz_kir_vec_new(0); return 1;
        }
        plane = (int64_t)w * (int64_t)h;
        outv = kz_kir_vec_new(plane * c);
        for (i = 0; i < plane * c; i++) {
            int ch = (int)(i / plane);
            int64_t rem = i % plane;
            int64_t src = rem * c + ch;
            int64_t b = kz_kir_as_i64(kz_kir_index_get(px, kz_kir_i64(src), 0));
            kz_kir_vec_push(outv, kz_kir_f64((double)b / 255.0));
        }
        *out = outv;
        return 1;
    }
    if (strcmp(name, "media_resize") == 0 && nargs >= 3) {
        KzKirVal img = args[0];
        int nw = (int)kz_kir_as_i64(args[1]), nh = (int)kz_kir_as_i64(args[2]);
        int w = (int)kz_kir_as_i64(kz_kir_field_get(img, "width"));
        int h = (int)kz_kir_as_i64(kz_kir_field_get(img, "height"));
        int c = (int)kz_kir_as_i64(kz_kir_field_get(img, "channels"));
        KzKirVal px = kz_kir_field_get(img, "pixels");
        size_t bytes = 0;
        unsigned char *dst;
        int y, x, k;
        if (!dims_ok(nw, nh, c, &bytes) || w <= 0 || h <= 0) {
            kz_ext_recover("E_EXT_MEDIA_LIMIT"); *out = KZ_KIR_TAG_UNIT; return 1;
        }
        dst = (unsigned char *)malloc(bytes);
        if (!dst) { kz_kir_trap("Fatal", "E_KAZE_OOM", 0); *out = KZ_KIR_TAG_UNIT; return 1; }
        for (y = 0; y < nh; y++) {
            int sy = y * h / nh;
            for (x = 0; x < nw; x++) {
                int sx = x * w / nw;
                for (k = 0; k < c; k++) {
                    int64_t src = ((int64_t)sy * w + sx) * c + k;
                    dst[((size_t)y * (size_t)nw + (size_t)x) * (size_t)c + (size_t)k] =
                        (unsigned char)kz_kir_as_i64(kz_kir_index_get(px, kz_kir_i64(src), 0));
                }
            }
        }
        *out = image_record(nw, nh, c, dst);
        free(dst);
        return 1;
    }
    if (strcmp(name, "media_crop") == 0 && nargs >= 5) {
        KzKirVal img = args[0];
        int x0 = (int)kz_kir_as_i64(args[1]), y0 = (int)kz_kir_as_i64(args[2]);
        int nw = (int)kz_kir_as_i64(args[3]), nh = (int)kz_kir_as_i64(args[4]);
        int w = (int)kz_kir_as_i64(kz_kir_field_get(img, "width"));
        int h = (int)kz_kir_as_i64(kz_kir_field_get(img, "height"));
        int c = (int)kz_kir_as_i64(kz_kir_field_get(img, "channels"));
        KzKirVal px = kz_kir_field_get(img, "pixels");
        size_t bytes = 0;
        unsigned char *dst;
        int y, x, k;
        if (x0 < 0 || y0 < 0 || !dims_ok(nw, nh, c, &bytes) || x0 + nw > w || y0 + nh > h) {
            kz_ext_recover("E_EXT_MEDIA_LIMIT"); *out = KZ_KIR_TAG_UNIT; return 1;
        }
        dst = (unsigned char *)malloc(bytes);
        if (!dst) { kz_kir_trap("Fatal", "E_KAZE_OOM", 0); *out = KZ_KIR_TAG_UNIT; return 1; }
        for (y = 0; y < nh; y++) for (x = 0; x < nw; x++) for (k = 0; k < c; k++) {
            int64_t src = ((int64_t)(y0 + y) * w + (x0 + x)) * c + k;
            dst[((size_t)y * (size_t)nw + (size_t)x) * (size_t)c + (size_t)k] =
                (unsigned char)kz_kir_as_i64(kz_kir_index_get(px, kz_kir_i64(src), 0));
        }
        *out = image_record(nw, nh, c, dst);
        free(dst);
        return 1;
    }
    if (strcmp(name, "media_grayscale") == 0 && nargs >= 1) {
        KzKirVal img = args[0];
        int w = (int)kz_kir_as_i64(kz_kir_field_get(img, "width"));
        int h = (int)kz_kir_as_i64(kz_kir_field_get(img, "height"));
        int c = (int)kz_kir_as_i64(kz_kir_field_get(img, "channels"));
        KzKirVal px = kz_kir_field_get(img, "pixels");
        size_t bytes = 0, i, n;
        unsigned char *dst;
        if (!dims_ok(w, h, 1, &bytes)) { kz_ext_recover("E_EXT_MEDIA_LIMIT"); *out = KZ_KIR_TAG_UNIT; return 1; }
        n = (size_t)w * (size_t)h;
        dst = (unsigned char *)malloc(n ? n : 1);
        if (!dst) { kz_kir_trap("Fatal", "E_KAZE_OOM", 0); *out = KZ_KIR_TAG_UNIT; return 1; }
        for (i = 0; i < n; i++) {
            int64_t r = kz_kir_as_i64(kz_kir_index_get(px, kz_kir_i64((int64_t)i * c), 0));
            int64_t g = c > 1 ? kz_kir_as_i64(kz_kir_index_get(px, kz_kir_i64((int64_t)i * c + 1), 0)) : r;
            int64_t b = c > 2 ? kz_kir_as_i64(kz_kir_index_get(px, kz_kir_i64((int64_t)i * c + 2), 0)) : r;
            dst[i] = (unsigned char)((r * 30 + g * 59 + b * 11) / 100);
        }
        *out = image_record(w, h, 1, dst);
        free(dst);
        return 1;
    }
    if (strcmp(name, "media_wav_resample") == 0 && nargs >= 3) {
        /* 16-bit little-endian PCM list, src_rate, dst_rate -> resampled bytes. */
        KzKirVal pcm = args[0];
        int64_t src_rate = kz_kir_as_i64(args[1]);
        int64_t dst_rate = kz_kir_as_i64(args[2]);
        int64_t n, samples, out_samples, i;
        KzKirVal outv;
        if (kz_kir_kind_of(pcm) != KZ_KIR_VEC || src_rate <= 0 || dst_rate <= 0) {
            kz_ext_recover("E_EXT_MEDIA_DECODE"); *out = kz_kir_vec_new(0); return 1;
        }
        n = kz_kir_as_i64(kz_kir_len(pcm));
        if (n < 0 || (size_t)n > KZ_MEDIA_MAX_BYTES || (n & 1) != 0) {
            kz_ext_recover("E_EXT_MEDIA_LIMIT"); *out = kz_kir_vec_new(0); return 1;
        }
        samples = n / 2;
        if (samples == 0) { *out = kz_kir_vec_new(0); return 1; }
        out_samples = (samples * dst_rate) / src_rate;
        if (out_samples <= 0) out_samples = 1;
        if (out_samples > (int64_t)KZ_MEDIA_MAX_FRAMES) {
            kz_ext_recover("E_EXT_MEDIA_LIMIT"); *out = kz_kir_vec_new(0); return 1;
        }
        outv = kz_kir_vec_new(out_samples * 2);
        for (i = 0; i < out_samples; i++) {
            double pos = ((double)i * (double)src_rate) / (double)dst_rate;
            int64_t i0 = (int64_t)pos;
            int64_t i1 = i0 + 1;
            double frac = pos - (double)i0;
            int s0, s1, mixed;
            if (i0 >= samples) i0 = samples - 1;
            if (i1 >= samples) i1 = samples - 1;
            s0 = (int)(kz_kir_as_i64(kz_kir_index_get(pcm, kz_kir_i64(i0 * 2), 0)) & 255)
               | ((int)(kz_kir_as_i64(kz_kir_index_get(pcm, kz_kir_i64(i0 * 2 + 1), 0)) & 255) << 8);
            s1 = (int)(kz_kir_as_i64(kz_kir_index_get(pcm, kz_kir_i64(i1 * 2), 0)) & 255)
               | ((int)(kz_kir_as_i64(kz_kir_index_get(pcm, kz_kir_i64(i1 * 2 + 1), 0)) & 255) << 8);
            if (s0 >= 32768) s0 -= 65536;
            if (s1 >= 32768) s1 -= 65536;
            mixed = (int)((1.0 - frac) * (double)s0 + frac * (double)s1);
            if (mixed > 32767) mixed = 32767;
            if (mixed < -32768) mixed = -32768;
            kz_kir_vec_push(outv, kz_kir_i64(mixed & 255));
            kz_kir_vec_push(outv, kz_kir_i64((mixed >> 8) & 255));
        }
        *out = outv;
        return 1;
    }
    if (strcmp(name, "media_wav_frames") == 0 && nargs >= 3) {
        /* pcm list, frame_len, hop -> list of frames (each a list) */
        KzKirVal pcm = args[0];
        int64_t frame = kz_kir_as_i64(args[1]), hop = kz_kir_as_i64(args[2]);
        int64_t n, i, count = 0;
        KzKirVal frames;
        if (kz_kir_kind_of(pcm) != KZ_KIR_VEC || frame <= 0 || hop <= 0) {
            kz_ext_recover("E_EXT_MEDIA_DECODE"); *out = kz_kir_vec_new(0); return 1;
        }
        n = kz_kir_as_i64(kz_kir_len(pcm));
        frames = kz_kir_vec_new(0);
        for (i = 0; i + frame <= n && count < 100000; i += hop) {
            KzKirVal one = kz_kir_vec_new(frame);
            int64_t k;
            for (k = 0; k < frame; k++)
                kz_kir_vec_push(one, kz_kir_index_get(pcm, kz_kir_i64(i + k), 0));
            kz_kir_vec_push(frames, one);
            count++;
        }
        *out = frames;
        return 1;
    }
    if (g_prev) return g_prev(name, nargs, args, out);
    return 0;
}

void kz_ext_register_media(void)
{
    KzExtDesc d;
    g_prev = kz_kir_rt_get_ext();
    d.abi_version = KAZE_EXT_ABI_VERSION;
    d.name = "media";
    d.required_cap = "media";
    d.dispatch = media_dispatch;
    d.shutdown = NULL;
    kz_ext_register(&d);
}
