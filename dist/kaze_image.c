/* kaze_image.c -- Plan 19.10 self-contained image decoding.
 *
 * PNG: RFC 2083 baseline, 8-bit, non-interlaced, color types 0/2/3/4/6.
 *      The zlib stream is inflated by the C99 DEFLATE decoder below.
 * IDX: MNIST ubyte and CIFAR 3x32x32 ubyte files.
 * JPEG: baseline sequential Huffman, 8-bit, 1 or 3 components (see below).
 */
#include "kaze_image.h"

#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define KZ_IMG_MAX_DIM 32768
#define KZ_IMG_MAX_PIXELS ((uint64_t)1 << 30)
#define KZ_IMG_MAX_INFLATE ((size_t)1 << 31)

static void img_err(char *err, size_t errlen, const char *msg)
{
    if (err != NULL && errlen > 0u) {
        (void)snprintf(err, errlen, "%s", msg);
    }
}

/* ------------------------------------------------------------------------- */
/* DEFLATE (RFC 1951) / zlib (RFC 1950)                                      */
/* ------------------------------------------------------------------------- */

typedef struct img_bits_t {
    const uint8_t *data;
    size_t size;
    size_t pos;
    uint32_t bitbuf;
    int bitcnt;
} img_bits_t;

typedef struct img_huff_t {
    uint16_t counts[16];
    uint16_t symbols[288];
    int nsyms;
} img_huff_t;

static int img_bits_get(img_bits_t *b, int need)
{
    int v;

    while (b->bitcnt < need) {
        if (b->pos >= b->size) {
            return -1;
        }
        b->bitbuf |= (uint32_t)b->data[b->pos++] << b->bitcnt;
        b->bitcnt += 8;
    }
    v = (int)(b->bitbuf & ((1u << need) - 1u));
    b->bitbuf >>= need;
    b->bitcnt -= need;
    return v;
}

static int img_build_huff(img_huff_t *h, const uint8_t *lengths, int n)
{
    int len, sym, left;
    uint16_t offs[16];

    memset(h->counts, 0, sizeof h->counts);
    for (sym = 0; sym < n; sym++) {
        h->counts[lengths[sym]]++;
    }
    if (h->counts[0] == n) {
        h->nsyms = 0;
        return 0;
    }
    left = 1;
    for (len = 1; len <= 15; len++) {
        left <<= 1;
        left -= h->counts[len];
        if (left < 0) {
            return -1;
        }
    }
    offs[1] = 0;
    for (len = 1; len < 15; len++) {
        offs[len + 1] = (uint16_t)(offs[len] + h->counts[len]);
    }
    for (sym = 0; sym < n; sym++) {
        if (lengths[sym] != 0) {
            h->symbols[offs[lengths[sym]]++] = (uint16_t)sym;
        }
    }
    h->nsyms = 1;
    return 0;
}

/* zlib "puff" canonical decode: one bit at a time, MSB-first code. */
static int img_decode_sym(img_bits_t *b, const img_huff_t *h)
{
    int len, code = 0, first = 0, index = 0;

    if (h->nsyms == 0) {
        return -1;
    }
    for (len = 1; len <= 15; len++) {
        int bit = img_bits_get(b, 1);
        int count;
        if (bit < 0) {
            return -1;
        }
        code |= bit;
        count = h->counts[len];
        if (code - first < count) {
            return h->symbols[index + (code - first)];
        }
        index += count;
        first = (first + count) << 1;
        code <<= 1;
    }
    return -1;
}

static int img_fixed_tables(img_huff_t *lit, img_huff_t *dist)
{
    uint8_t lengths[288];
    int i;

    for (i = 0; i < 144; i++) lengths[i] = 8;
    for (; i < 256; i++) lengths[i] = 9;
    for (; i < 280; i++) lengths[i] = 7;
    for (; i < 288; i++) lengths[i] = 8;
    if (img_build_huff(lit, lengths, 288) != 0) {
        return -1;
    }
    for (i = 0; i < 32; i++) lengths[i] = 5;
    return img_build_huff(dist, lengths, 32);
}

static int img_inflate_block(img_bits_t *b, uint8_t *out, size_t cap,
                             size_t *produced, const img_huff_t *lit,
                             const img_huff_t *dist)
{
    for (;;) {
        int sym = img_decode_sym(b, lit);
        if (sym < 0) {
            return -1;
        }
        if (sym < 256) {
            if (*produced >= cap) {
                return -1;
            }
            out[(*produced)++] = (uint8_t)sym;
        } else if (sym == 256) {
            return 0;
        } else {
            int extra, dcode;
            size_t length, distance, i;
            if (sym < 257 || sym > 285) {
                return -1;
            }
            if (sym <= 264) {
                length = (size_t)(sym - 254);
            } else if (sym <= 284) {
                static const uint16_t base[29] = {
                    3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27,
                    31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195,
                    227, 258
                };
                static const uint8_t eb[29] = {
                    0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3,
                    3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0
                };
                int idx = sym - 257;
                extra = eb[idx];
                if (extra != 0) {
                    int v = img_bits_get(b, extra);
                    if (v < 0) return -1;
                    length = (size_t)base[idx] + (size_t)v;
                } else {
                    length = base[idx];
                }
            } else {
                length = 258;
            }
            dcode = img_decode_sym(b, dist);
            if (dcode < 0 || dcode > 29) {
                return -1;
            }
            if (dcode < 4) {
                distance = (size_t)dcode + 1u;
            } else {
                static const uint16_t dbase[30] = {
                    1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129,
                    193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097,
                    6145, 8193, 12289, 16385, 24577
                };
                static const uint8_t deb[30] = {
                    0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7,
                    7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13
                };
                extra = deb[dcode];
                if (extra != 0) {
                    int v = img_bits_get(b, extra);
                    if (v < 0) return -1;
                    distance = (size_t)dbase[dcode] + (size_t)v;
                } else {
                    distance = dbase[dcode];
                }
            }
            if (distance == 0 || distance > *produced) {
                return -1;
            }
            for (i = 0; i < length; i++) {
                if (*produced >= cap) {
                    return -1;
                }
                out[*produced] = out[*produced - distance];
                (*produced)++;
            }
        }
    }
}

static bool img_inflate(const uint8_t *src, size_t srclen, uint8_t *out,
                        size_t cap, size_t *outlen, char *err, size_t errlen)
{
    img_bits_t b;
    int final = 0;
    size_t produced = 0;

    if (srclen < 2u) {
        img_err(err, errlen, "zlib stream is truncated");
        return false;
    }
    if ((((uint32_t)src[0] << 8) | src[1]) % 31u != 0u) {
        img_err(err, errlen, "zlib header checksum is invalid");
        return false;
    }
    if ((src[0] & 0x0fu) != 8u || (src[1] & 0x20u) != 0u) {
        img_err(err, errlen, "zlib stream is not 32K-window DEFLATE");
        return false;
    }
    b.data = src;
    b.size = srclen;
    b.pos = 2u;
    b.bitbuf = 0;
    b.bitcnt = 0;
    while (!final) {
        int type;
        final = img_bits_get(&b, 1);
        type = img_bits_get(&b, 2);
        if (final < 0 || type < 0) {
            img_err(err, errlen, "DEFLATE block header is truncated");
            return false;
        }
        if (type == 0) {
            unsigned len, nlen;
            b.bitbuf = 0;
            b.bitcnt = 0;
            if (b.pos + 4u > b.size) {
                img_err(err, errlen, "DEFLATE stored block is truncated");
                return false;
            }
            len = (unsigned)b.data[b.pos] | ((unsigned)b.data[b.pos + 1] << 8);
            nlen = (unsigned)b.data[b.pos + 2] | ((unsigned)b.data[b.pos + 3] << 8);
            b.pos += 4u;
            if ((len ^ 0xffffu) != nlen || b.pos + len > b.size) {
                img_err(err, errlen, "DEFLATE stored block length is invalid");
                return false;
            }
            if (produced + len > cap) {
                img_err(err, errlen, "PNG pixel stream is larger than the image");
                return false;
            }
            memcpy(out + produced, b.data + b.pos, len);
            produced += len;
            b.pos += len;
        } else if (type == 1 || type == 2) {
            img_huff_t lit, dist, *lp = &lit, *dp = &dist;
            uint8_t lengths[320];
            if (type == 1) {
                if (img_fixed_tables(&lit, &dist) != 0) {
                    img_err(err, errlen, "DEFLATE fixed table is invalid");
                    return false;
                }
            } else {
                int hlit = img_bits_get(&b, 5);
                int hdist = img_bits_get(&b, 5);
                int hclen = img_bits_get(&b, 4);
                uint8_t clen[19];
                img_huff_t cl;
                int i, n;
                static const uint8_t order[19] = {
                    16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13,
                    2, 14, 1, 15
                };
                if (hlit < 0 || hdist < 0 || hclen < 0) {
                    img_err(err, errlen, "DEFLATE dynamic header is truncated");
                    return false;
                }
                hlit += 257;
                hdist += 1;
                hclen += 4;
                memset(clen, 0, sizeof clen);
                for (i = 0; i < hclen; i++) {
                    int v = img_bits_get(&b, 3);
                    if (v < 0) {
                        img_err(err, errlen, "DEFLATE code lengths are truncated");
                        return false;
                    }
                    clen[order[i]] = (uint8_t)v;
                }
                if (img_build_huff(&cl, clen, 19) != 0) {
                    img_err(err, errlen, "DEFLATE code-length table is invalid");
                    return false;
                }
                n = 0;
                while (n < hlit + hdist) {
                    int sym = img_decode_sym(&b, &cl);
                    int rep, val;
                    if (sym < 0) {
                        img_err(err, errlen, "DEFLATE code lengths are malformed");
                        return false;
                    }
                    if (sym < 16) {
                        lengths[n++] = (uint8_t)sym;
                    } else if (sym == 16) {
                        if (n == 0) {
                            img_err(err, errlen, "DEFLATE repeat has no previous length");
                            return false;
                        }
                        rep = img_bits_get(&b, 2);
                        if (rep < 0) return false;
                        rep += 3;
                        val = lengths[n - 1];
                        while (rep-- > 0 && n < hlit + hdist) lengths[n++] = (uint8_t)val;
                    } else if (sym == 17) {
                        rep = img_bits_get(&b, 3);
                        if (rep < 0) return false;
                        rep += 3;
                        while (rep-- > 0 && n < hlit + hdist) lengths[n++] = 0;
                    } else if (sym == 18) {
                        rep = img_bits_get(&b, 7);
                        if (rep < 0) return false;
                        rep += 11;
                        while (rep-- > 0 && n < hlit + hdist) lengths[n++] = 0;
                    } else {
                        img_err(err, errlen, "DEFLATE code-length symbol is invalid");
                        return false;
                    }
                }
                if (img_build_huff(&lit, lengths, hlit) != 0 ||
                    img_build_huff(&dist, lengths + hlit, hdist) != 0) {
                    img_err(err, errlen, "DEFLATE literal/distance table is invalid");
                    return false;
                }
            }
            if (img_inflate_block(&b, out, cap, &produced, lp, dp) != 0) {
                img_err(err, errlen, "DEFLATE block is malformed");
                return false;
            }
        } else {
            img_err(err, errlen, "DEFLATE reserved block type");
            return false;
        }
    }
    *outlen = produced;
    return true;
}

/* ------------------------------------------------------------------------- */
/* PNG                                                                       */
/* ------------------------------------------------------------------------- */

static uint32_t img_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static uint32_t img_crc_table[256];
static int img_crc_ready;

static void img_crc_init(void)
{
    uint32_t n, c;
    int k;

    if (img_crc_ready) {
        return;
    }
    for (n = 0; n < 256; n++) {
        c = n;
        for (k = 0; k < 8; k++) {
            c = (c & 1u) ? (0xedb88320u ^ (c >> 1)) : (c >> 1);
        }
        img_crc_table[n] = c;
    }
    img_crc_ready = 1;
}

static uint32_t img_crc(const uint8_t *data, size_t len)
{
    uint32_t c = 0xffffffffu;
    size_t i;

    img_crc_init();
    for (i = 0; i < len; i++) {
        c = img_crc_table[(c ^ data[i]) & 0xffu] ^ (c >> 8);
    }
    return c ^ 0xffffffffu;
}

static int img_paeth(int a, int b, int c)
{
    int p = a + b - c;
    int pa = p > a ? p - a : a - p;
    int pb = p > b ? p - b : b - p;
    int pc = p > c ? p - c : c - p;

    if (pa <= pb && pa <= pc) return a;
    if (pb <= pc) return b;
    return c;
}

static bool img_decode_png(const uint8_t *data, size_t len, kaze_image_t *out,
                           char *err, size_t errlen)
{
    static const uint8_t sig[8] = { 137, 80, 78, 71, 13, 10, 26, 10 };
    size_t pos = 8u;
    int32_t width = 0, height = 0;
    int bit_depth = 0, color_type = -1, interlace = 0;
    uint8_t palette[256 * 3];
    int palette_n = 0;
    uint8_t *idat = NULL;
    size_t idat_len = 0, idat_cap = 0;
    uint8_t *raw = NULL, *pixels = NULL;
    size_t raw_len = 0, raw_cap = 0;
    int channels = 0;
    int bpp;
    size_t rowbytes, expected;
    int32_t y;

    if (len < 8u || memcmp(data, sig, 8) != 0) {
        img_err(err, errlen, "not a PNG file");
        return false;
    }
    while (pos + 12u <= len) {
        uint32_t clen = img_be32(data + pos);
        const uint8_t *type = data + pos + 4u;
        const uint8_t *chunk = data + pos + 8u;
        uint32_t crc;
        if ((uint64_t)clen + 12u > (uint64_t)(len - pos)) {
            img_err(err, errlen, "PNG chunk runs past the file");
            goto fail;
        }
        crc = img_be32(chunk + clen);
        if (img_crc(type, (size_t)clen + 4u) != crc) {
            img_err(err, errlen, "PNG chunk CRC mismatch");
            goto fail;
        }
        if (memcmp(type, "IHDR", 4) == 0) {
            if (clen != 13u || width != 0) {
                img_err(err, errlen, "PNG IHDR is malformed");
                goto fail;
            }
            width = (int32_t)img_be32(chunk);
            height = (int32_t)img_be32(chunk + 4u);
            bit_depth = chunk[8];
            color_type = chunk[9];
            if (chunk[10] != 0 || chunk[11] != 0 || chunk[12] > 1) {
                img_err(err, errlen, "PNG compression/filter/interlace is unsupported");
                goto fail;
            }
            interlace = chunk[12];
        } else if (memcmp(type, "PLTE", 4) == 0) {
            if (clen == 0u || clen % 3u != 0u || clen > 768u) {
                img_err(err, errlen, "PNG palette is malformed");
                goto fail;
            }
            memcpy(palette, chunk, clen);
            palette_n = (int)(clen / 3u);
        } else if (memcmp(type, "IDAT", 4) == 0) {
            if (idat_len + clen > KZ_IMG_MAX_INFLATE) {
                img_err(err, errlen, "PNG IDAT is too large");
                goto fail;
            }
            if (idat_len + clen > idat_cap) {
                size_t cap = idat_cap == 0 ? 4096u : idat_cap;
                uint8_t *p;
                while (cap < idat_len + clen) cap *= 2u;
                p = (uint8_t *)realloc(idat, cap);
                if (p == NULL) {
                    img_err(err, errlen, "PNG IDAT allocation failed");
                    goto fail;
                }
                idat = p;
                idat_cap = cap;
            }
            memcpy(idat + idat_len, chunk, clen);
            idat_len += clen;
        } else if (memcmp(type, "IEND", 4) == 0) {
            break;
        }
        pos += (size_t)clen + 12u;
    }
    if (width <= 0 || height <= 0 || width > KZ_IMG_MAX_DIM ||
        height > KZ_IMG_MAX_DIM ||
        (uint64_t)width * (uint64_t)height > KZ_IMG_MAX_PIXELS) {
        img_err(err, errlen, "PNG dimensions are invalid");
        goto fail;
    }
    if (!(bit_depth == 8 ||
          ((color_type == 0 || color_type == 3) &&
           (bit_depth == 1 || bit_depth == 2 || bit_depth == 4)))) {
        img_err(err, errlen, "PNG bit depth/color-type combination is unsupported");
        goto fail;
    }
    if (interlace != 0) {
        img_err(err, errlen, "interlaced PNG is unsupported");
        goto fail;
    }
    switch (color_type) {
    case 0: channels = 1; break;
    case 2: channels = 3; break;
    case 3: channels = 3; break;
    case 4: channels = 1; break;
    case 6: channels = 3; break;
    default:
        img_err(err, errlen, "PNG color type is unsupported");
        goto fail;
    }
    if (color_type == 3 && palette_n == 0) {
        img_err(err, errlen, "PNG palette image has no PLTE chunk");
        goto fail;
    }
    bpp = color_type == 0 ? 1 : color_type == 2 ? 3 : color_type == 3 ? 1 :
          color_type == 4 ? 2 : 4;
    rowbytes = bit_depth == 8
        ? (size_t)width * (size_t)bpp
        : ((size_t)width * (size_t)bit_depth + 7u) / 8u;
    expected = (rowbytes + 1u) * (size_t)height;
    if (expected > KZ_IMG_MAX_INFLATE) {
        img_err(err, errlen, "PNG raster is too large");
        goto fail;
    }
    raw = (uint8_t *)malloc(expected == 0 ? 1u : expected);
    if (raw == NULL) {
        img_err(err, errlen, "PNG raster allocation failed");
        goto fail;
    }
    raw_cap = expected;
    if (!img_inflate(idat, idat_len, raw, raw_cap, &raw_len, err, errlen)) {
        goto fail;
    }
    if (raw_len != expected) {
        img_err(err, errlen, "PNG inflated size does not match the image");
        goto fail;
    }
    /* Unfilter in place, one scanline at a time. */
    for (y = 0; y < height; y++) {
        uint8_t *row = raw + (size_t)y * (rowbytes + 1u);
        uint8_t *cur = row + 1u;
        const uint8_t *prev = y == 0 ? NULL : row - rowbytes;
        int filter = row[0];
        size_t i;
        if (filter > 4) {
            img_err(err, errlen, "PNG scanline filter is unknown");
            goto fail;
        }
        for (i = 0; i < rowbytes; i++) {
            int a = i >= (size_t)bpp ? cur[i - (size_t)bpp] : 0;
            int b = prev != NULL ? prev[i] : 0;
            int c = (prev != NULL && i >= (size_t)bpp) ? prev[i - (size_t)bpp] : 0;
            int v = cur[i];
            switch (filter) {
            case 0: break;
            case 1: v += a; break;
            case 2: v += b; break;
            case 3: v += (a + b) / 2; break;
            case 4: v += img_paeth(a, b, c); break;
            }
            cur[i] = (uint8_t)v;
        }
    }
    pixels = (uint8_t *)malloc((size_t)width * (size_t)height *
                               (size_t)channels);
    if (pixels == NULL) {
        img_err(err, errlen, "PNG pixel allocation failed");
        goto fail;
    }
    for (y = 0; y < height; y++) {
        const uint8_t *src = raw + (size_t)y * (rowbytes + 1u) + 1u;
        uint8_t *dst = pixels + (size_t)y * (size_t)width * (size_t)channels;
        int32_t x;
        for (x = 0; x < width; x++) {
            int sample = 0;
            if (bit_depth == 8) {
                sample = src[x];
            } else {
                size_t bit = (size_t)x * (size_t)bit_depth;
                int shift = 8 - bit_depth - (int)(bit % 8u);
                sample = (src[bit / 8u] >> shift) & ((1 << bit_depth) - 1);
            }
            if (color_type == 0) {
                dst[x] = bit_depth == 8 ? (uint8_t)sample
                    : (uint8_t)((sample * 255) / ((1 << bit_depth) - 1));
            } else if (color_type == 4) {
                dst[x] = src[(size_t)x * 2u];
            } else if (color_type == 3) {
                int idx = sample;
                if (idx >= palette_n) {
                    img_err(err, errlen, "PNG palette index is out of range");
                    goto fail;
                }
                dst[(size_t)x * 3u + 0u] = palette[idx * 3 + 0];
                dst[(size_t)x * 3u + 1u] = palette[idx * 3 + 1];
                dst[(size_t)x * 3u + 2u] = palette[idx * 3 + 2];
            } else {
                size_t base = (size_t)x * (size_t)bpp;
                dst[(size_t)x * 3u + 0u] = src[base + 0u];
                dst[(size_t)x * 3u + 1u] = src[base + 1u];
                dst[(size_t)x * 3u + 2u] = src[base + 2u];
            }
        }
    }
    out->width = width;
    out->height = height;
    out->channels = channels;
    out->pixels = pixels;
    free(raw);
    free(idat);
    return true;

fail:
    free(raw);
    free(idat);
    free(pixels);
    return false;
}

/* ------------------------------------------------------------------------- */
/* IDX                                                                       */
/* ------------------------------------------------------------------------- */

static int64_t img_idx_count_impl(const uint8_t *data, size_t len)
{
    uint32_t ndim;
    int64_t count;

    if (len < 16u || data[0] != 0u || data[1] != 0u || data[2] != 0x08u ||
        (data[3] != 0x01u && data[3] != 0x03u)) {
        return -1;
    }
    ndim = img_be32(data + 4u);
    if (ndim < 1u || ndim > 4u || len < 8u + (size_t)ndim * 4u) {
        return -1;
    }
    count = img_be32(data + 8u);
    return count > 0 ? count : -1;
}

int64_t kaze_image_idx_count(const uint8_t *data, size_t len)
{
    return img_idx_count_impl(data, len);
}

static bool img_decode_idx_impl(const uint8_t *data, size_t len, int64_t index,
                                kaze_image_t *out, char *err, size_t errlen)
{
    uint32_t ndim;
    int64_t dims[4] = { 0, 0, 0, 0 };
    int64_t count, image_bytes;
    uint32_t i;
    size_t header = 8u;
    const uint8_t *src;
    uint8_t *pixels;
    int64_t p;

    if (len < 16u || data[0] != 0u || data[1] != 0u || data[2] != 0x08u ||
        (data[3] != 0x01u && data[3] != 0x03u)) {
        img_err(err, errlen, "not an IDX ubyte file");
        return false;
    }
    ndim = img_be32(data + 4u);
    if (ndim < 1u || ndim > 4u || len < 8u + (size_t)ndim * 4u) {
        img_err(err, errlen, "IDX header is malformed");
        return false;
    }
    for (i = 0; i < ndim; i++) {
        const uint8_t *d = data + 8u + (size_t)i * 4u;
        dims[i] = ((int64_t)d[0] << 24) | ((int64_t)d[1] << 16) |
                  ((int64_t)d[2] << 8) | (int64_t)d[3];
        if (dims[i] <= 0) {
            img_err(err, errlen, "IDX dimension is not positive");
            return false;
        }
    }
    header = 8u + (size_t)ndim * 4u;
    count = dims[0];
    if (index < 0 || index >= count) {
        img_err(err, errlen, "IDX image index is out of range");
        return false;
    }
    if (ndim == 2) {
        image_bytes = dims[1];
        out->width = (int32_t)dims[1];
        out->height = 1;
        out->channels = 1;
    } else if (ndim == 3) {
        image_bytes = dims[1] * dims[2];
        out->width = (int32_t)dims[2];
        out->height = (int32_t)dims[1];
        out->channels = 1;
    } else if (ndim == 4 && (dims[1] == 3 || dims[3] == 3)) {
        image_bytes = dims[1] * dims[2] * dims[3];
        if (dims[1] == 3) {
            out->channels = 3;
            out->height = (int32_t)dims[2];
            out->width = (int32_t)dims[3];
        } else {
            out->channels = 3;
            out->height = (int32_t)dims[1];
            out->width = (int32_t)dims[2];
        }
    } else {
        img_err(err, errlen, "IDX rank/layout is unsupported");
        return false;
    }
    if (image_bytes > (int64_t)KZ_IMG_MAX_PIXELS ||
        (uint64_t)header + (uint64_t)count * (uint64_t)image_bytes > len) {
        img_err(err, errlen, "IDX file is truncated");
        return false;
    }
    src = data + header + (size_t)index * (size_t)image_bytes;
    pixels = (uint8_t *)malloc((size_t)image_bytes);
    if (pixels == NULL) {
        img_err(err, errlen, "IDX pixel allocation failed");
        return false;
    }
    if (out->channels == 3 && ndim == 4 && dims[1] == 3) {
        /* CIFAR stores three planar HxW channels; emit interleaved RGB. */
        int64_t plane = (int64_t)out->width * out->height;
        for (p = 0; p < plane; p++) {
            pixels[p * 3 + 0] = src[p];
            pixels[p * 3 + 1] = src[plane + p];
            pixels[p * 3 + 2] = src[2 * plane + p];
        }
    } else {
        memcpy(pixels, src, (size_t)image_bytes);
    }
    out->pixels = pixels;
    return true;
}

bool kaze_image_decode_idx_index(const uint8_t *data, size_t len,
                                 int64_t index, kaze_image_t *out,
                                 char *err, size_t errlen)
{
    return img_decode_idx_impl(data, len, index, out, err, errlen);
}

/* ------------------------------------------------------------------------- */
/* JPEG -- baseline sequential Huffman, 8-bit                                */
/* ------------------------------------------------------------------------- */

typedef struct img_jpeg_huff_t {
    uint8_t counts[17];
    uint16_t symbols[256];
    int nsyms;
    int mincode[17];
    int maxcode[18];
    int valptr[17];
} img_jpeg_huff_t;

typedef struct img_jpeg_comp_t {
    int id;
    int h, v;
    int tq;
    int td, ta;
    int pred;
    int width, height;
    int stride;
    uint8_t *plane;
} img_jpeg_comp_t;

typedef struct img_jpeg_t {
    const uint8_t *data;
    size_t len;
    size_t pos;
    int width, height;
    int ncomp;
    int hmax, vmax;
    int restart_interval;
    uint16_t quant[4][64];
    img_jpeg_huff_t dc[4], ac[4];
    img_jpeg_comp_t comp[3];
    uint8_t cur;
    int bits_left;
} img_jpeg_t;

static const uint8_t img_zigzag[64] = {
    0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5,
    12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6, 7, 14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51,
    58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63
};

static bool img_jpeg_marker(img_jpeg_t *j)
{
    if (j->pos >= j->len || j->data[j->pos] != 0xffu) {
        return false;
    }
    while (j->pos < j->len && j->data[j->pos] == 0xffu) {
        j->pos++;
    }
    if (j->pos >= j->len) {
        return false;
    }
    j->pos++;
    return true;
}

static int img_jpeg_bit(img_jpeg_t *j)
{
    if (j->bits_left == 0) {
        uint8_t b;
        if (j->pos >= j->len) {
            return -1;
        }
        b = j->data[j->pos];
        if (b == 0xffu) {
            if (j->pos + 1u >= j->len || j->data[j->pos + 1u] != 0x00u) {
                return -1;
            }
            j->pos += 2u;
        } else {
            j->pos++;
        }
        j->cur = b;
        j->bits_left = 8;
    }
    j->bits_left--;
    return (j->cur >> j->bits_left) & 1;
}

static int img_jpeg_take(img_jpeg_t *j, int n)
{
    int v = 0;

    while (n-- > 0) {
        int b = img_jpeg_bit(j);
        if (b < 0) {
            return -1;
        }
        v = (v << 1) | b;
    }
    return v;
}

static int img_jpeg_huff(img_jpeg_t *j, const img_jpeg_huff_t *h)
{
    int code = 0, len;

    for (len = 1; len <= 16; len++) {
        int b = img_jpeg_bit(j);
        if (b < 0) {
            return -1;
        }
        code = (code << 1) | b;
        if (code <= h->maxcode[len]) {
            int idx = h->valptr[len] + code - h->mincode[len];
            if (idx < 0 || idx >= h->nsyms) {
                return -1;
            }
            return h->symbols[idx];
        }
    }
    return -1;
}

static bool img_jpeg_build_huff(img_jpeg_huff_t *h, const uint8_t *counts,
                                const uint8_t *symbols, int nsym)
{
    int len, p = 0, code = 0;

    memcpy(h->counts, counts, 17u);
    h->nsyms = nsym;
    if (nsym > 256) {
        return false;
    }
    {
        int i;
        for (i = 0; i < nsym; i++) {
            h->symbols[i] = symbols[i];
        }
    }
    for (len = 1; len <= 16; len++) {
        h->valptr[len] = p;
        h->mincode[len] = code;
        p += h->counts[len];
        if (p > nsym) {
            return false;
        }
        code += h->counts[len];
        h->maxcode[len] = h->counts[len] == 0 ? -1 : code - 1;
        code <<= 1;
    }
    h->maxcode[17] = 0x7fffffff;
    return true;
}

static int img_jpeg_extend(int v, int n)
{
    if (n == 0) {
        return 0;
    }
    if (v < (1 << (n - 1))) {
        v -= (1 << n) - 1;
    }
    return v;
}

static void img_jpeg_idct(const int32_t *coef, uint16_t *quant, uint8_t *dst,
                          int stride)
{
    static double cosv[8][8];
    static int ready;
    double block[64];
    int u, v, x, y;

    if (!ready) {
        int i, k;
        for (i = 0; i < 8; i++) {
            for (k = 0; k < 8; k++) {
                cosv[i][k] = cos(((2.0 * i + 1.0) * (double)k * 3.14159265358979323846) / 16.0);
            }
        }
        ready = 1;
    }
    {
        int nonzero = 0;
        for (u = 1; u < 64; u++) {
            if (coef[u] != 0) {
                nonzero = 1;
                break;
            }
        }
        if (!nonzero) {
            int pix = (int)lrint((double)coef[0] * (double)quant[0] / 8.0) + 128;
            if (pix < 0) pix = 0;
            if (pix > 255) pix = 255;
            for (y = 0; y < 8; y++) {
                memset(dst + (size_t)y * (size_t)stride, pix, 8u);
            }
            return;
        }
    }
    for (y = 0; y < 8; y++) {
        for (x = 0; x < 8; x++) {
            double sum = 0.0;
            for (v = 0; v < 8; v++) {
                double cv = v == 0 ? 0.70710678118654752440 : 1.0;
                double cy = cosv[y][v];
                for (u = 0; u < 8; u++) {
                    double cu = u == 0 ? 0.70710678118654752440 : 1.0;
                    int idx = v * 8 + u;
                    if (coef[idx] != 0) {
                        sum += (double)coef[idx] * (double)quant[idx] * cu * cv *
                               cosv[x][u] * cy;
                    }
                }
            }
            block[y * 8 + x] = sum / 4.0;
        }
    }
    for (y = 0; y < 8; y++) {
        for (x = 0; x < 8; x++) {
            int pix = (int)lrint(block[y * 8 + x]) + 128;
            if (pix < 0) pix = 0;
            if (pix > 255) pix = 255;
            dst[(size_t)y * (size_t)stride + (size_t)x] = (uint8_t)pix;
        }
    }
}

static bool img_jpeg_block(img_jpeg_t *j, img_jpeg_comp_t *c, int bx, int by)
{
    int32_t coef[64];
    const img_jpeg_huff_t *dc = &j->dc[c->td];
    const img_jpeg_huff_t *ac = &j->ac[c->ta];
    int s, k;

    memset(coef, 0, sizeof coef);
    s = img_jpeg_huff(j, dc);
    if (s < 0 || s > 11) {
        return false;
    }
    if (s > 0) {
        int bits = img_jpeg_take(j, s);
        if (bits < 0) return false;
        c->pred += img_jpeg_extend(bits, s);
    }
    coef[0] = c->pred;
    k = 1;
    while (k < 64) {
        int rs = img_jpeg_huff(j, ac);
        int r, sz;
        if (rs < 0) {
            return false;
        }
        r = rs >> 4;
        sz = rs & 15;
        if (sz == 0) {
            if (r == 15) {
                k += 16;
                continue;
            }
            break;
        }
        k += r;
        if (k >= 64) {
            return false;
        }
        {
            int bits = img_jpeg_take(j, sz);
            if (bits < 0) return false;
            coef[img_zigzag[k]] = img_jpeg_extend(bits, sz);
        }
        k++;
    }
    {
        size_t off = (size_t)by * 8u * (size_t)c->stride + (size_t)bx * 8u;
        img_jpeg_idct(coef, j->quant[c->tq], c->plane + off, c->stride);
    }
    return true;
}

static int img_jpeg_sample(const img_jpeg_comp_t *c, int x, int y, int hmax,
                           int vmax)
{
    double fx, fy;
    int x0, y0, x1, y1;
    double tx, ty, a, b, cc, d;

    if (c->h == hmax && c->v == vmax) {
        return c->plane[(size_t)y * (size_t)c->stride + (size_t)x];
    }
    /* Centre-aligned bilinear upsampling, the same phase libjpeg's fancy
     * upsampler uses.  Nearest-neighbour leaves visible 8-pixel chroma steps
     * on 4:2:0 images and inflated the Pillow comparison by an order of
     * magnitude. */
    fx = ((double)x + 0.5) * (double)c->h / (double)hmax - 0.5;
    fy = ((double)y + 0.5) * (double)c->v / (double)vmax - 0.5;
    if (fx < 0.0) fx = 0.0;
    if (fy < 0.0) fy = 0.0;
    x0 = (int)fx;
    y0 = (int)fy;
    if (x0 >= c->width - 1) x0 = c->width - 1;
    if (y0 >= c->height - 1) y0 = c->height - 1;
    x1 = x0 + 1 < c->width ? x0 + 1 : x0;
    y1 = y0 + 1 < c->height ? y0 + 1 : y0;
    tx = fx - (double)x0;
    ty = fy - (double)y0;
    a = c->plane[(size_t)y0 * (size_t)c->stride + (size_t)x0];
    b = c->plane[(size_t)y0 * (size_t)c->stride + (size_t)x1];
    cc = c->plane[(size_t)y1 * (size_t)c->stride + (size_t)x0];
    d = c->plane[(size_t)y1 * (size_t)c->stride + (size_t)x1];
    return (int)lrint((a * (1.0 - tx) + b * tx) * (1.0 - ty) +
                      (cc * (1.0 - tx) + d * tx) * ty);
}

static bool img_jpeg_scan(img_jpeg_t *j)
{
    int mcu_w = j->hmax * 8;
    int mcu_h = j->vmax * 8;
    int mcus_x = (j->width + mcu_w - 1) / mcu_w;
    int mcus_y = (j->height + mcu_h - 1) / mcu_h;
    int mx, my, mc = 0;

    for (my = 0; my < mcus_y; my++) {
        for (mx = 0; mx < mcus_x; mx++) {
            int ci;
            for (ci = 0; ci < j->ncomp; ci++) {
                img_jpeg_comp_t *c = &j->comp[ci];
                int bh, bv;
                for (bv = 0; bv < c->v; bv++) {
                    for (bh = 0; bh < c->h; bh++) {
                        if (!img_jpeg_block(j, c, mx * c->h + bh, my * c->v + bv)) {
                            return false;
                        }
                    }
                }
            }
            mc++;
            if (j->restart_interval > 0 && mc % j->restart_interval == 0) {
                int marker;
                j->bits_left = 0;
                if (!img_jpeg_marker(j)) {
                    return false;
                }
                marker = 0xd0 + (j->restart_interval == 0 ? 0 :
                                 (mc / j->restart_interval - 1) % 8);
                if (j->data[j->pos - 1] != marker) {
                    return false;
                }
                for (ci = 0; ci < j->ncomp; ci++) {
                    j->comp[ci].pred = 0;
                }
            }
        }
    }
    return true;
}

static bool img_decode_jpeg(const uint8_t *data, size_t len, kaze_image_t *out,
                            char *err, size_t errlen)
{
    img_jpeg_t j;
    size_t p = 2u;
    int saw_sof = 0;

    memset(&j, 0, sizeof j);
    j.data = data;
    j.len = len;
    if (len < 4u || data[0] != 0xffu || data[1] != 0xd8u) {
        img_err(err, errlen, "not a JPEG file");
        return false;
    }
    while (p < len) {
        int marker;
        unsigned seglen;
        const uint8_t *seg;
        if (data[p] != 0xffu) {
            p++;
            continue;
        }
        while (p < len && data[p] == 0xffu) p++;
        if (p >= len) break;
        marker = data[p++];
        if (marker == 0xd9) {
            break;
        }
        if (marker == 0x01 || (marker >= 0xd0 && marker <= 0xd7)) {
            continue;
        }
        if (p + 2u > len) {
            img_err(err, errlen, "JPEG segment length is truncated");
            return false;
        }
        seglen = ((unsigned)data[p] << 8) | data[p + 1u];
        if (seglen < 2u || p + seglen > len) {
            img_err(err, errlen, "JPEG segment runs past the file");
            return false;
        }
        seg = data + p + 2u;
        seglen -= 2u;
        p += ((unsigned)data[p] << 8) | data[p + 1u];
        if (marker == 0xdb) {
            unsigned off = 0;
            while (off < seglen) {
                int pq, tq, i;
                if (off + 1u > seglen) {
                    img_err(err, errlen, "JPEG DQT is malformed");
                    return false;
                }
                pq = seg[off] >> 4;
                tq = seg[off] & 15;
                off++;
                if (tq > 3 || (pq != 0 && pq != 1) || off + (pq ? 128u : 64u) > seglen) {
                    img_err(err, errlen, "JPEG DQT is malformed");
                    return false;
                }
                for (i = 0; i < 64; i++) {
                    j.quant[tq][img_zigzag[i]] = pq
                        ? (uint16_t)(((unsigned)seg[off + (size_t)i * 2u] << 8) |
                                     seg[off + (size_t)i * 2u + 1u])
                        : (uint16_t)seg[off + (size_t)i];
                }
                off += pq ? 128u : 64u;
            }
        } else if (marker == 0xc0 || marker == 0xc1) {
            unsigned off;
            if (saw_sof || seglen < 6u || seg[0] != 8u) {
                img_err(err, errlen, "JPEG frame is unsupported (needs 8-bit baseline)");
                return false;
            }
            j.height = ((int)seg[1] << 8) | seg[2];
            j.width = ((int)seg[3] << 8) | seg[4];
            j.ncomp = seg[5];
            if (j.width <= 0 || j.height <= 0 || j.ncomp < 1 || j.ncomp > 3 ||
                seglen < 6u + (unsigned)j.ncomp * 3u) {
                img_err(err, errlen, "JPEG frame dimensions are invalid");
                return false;
            }
            off = 6u;
            {
                int ci;
                j.hmax = j.vmax = 1;
                for (ci = 0; ci < j.ncomp; ci++) {
                    img_jpeg_comp_t *c = &j.comp[ci];
                    c->id = seg[off];
                    c->h = seg[off + 1u] >> 4;
                    c->v = seg[off + 1u] & 15;
                    c->tq = seg[off + 2u];
                    off += 3u;
                    if (c->h < 1 || c->h > 4 || c->v < 1 || c->v > 4 ||
                        c->tq > 3) {
                        img_err(err, errlen, "JPEG sampling factors are invalid");
                        return false;
                    }
                    if (c->h > j.hmax) j.hmax = c->h;
                    if (c->v > j.vmax) j.vmax = c->v;
                }
                /* A single-component frame is grayscale.  Pillow/libjpeg may
                 * leave a 2x2 sampling factor in the SOF while writing one
                 * 8x8 block per 16x16 MCU (the earlier pilot JPEG fixtures
                 * expose this); normalise it to the block grid the stream
                 * actually carries. */
                if (j.ncomp == 1) {
                    j.comp[0].h = 1;
                    j.comp[0].v = 1;
                    j.hmax = 1;
                    j.vmax = 1;
                }
            }
            saw_sof = 1;
        } else if (marker == 0xc2) {
            img_err(err, errlen, "progressive JPEG is unsupported (baseline only)");
            return false;
        } else if (marker == 0xc4) {
            unsigned off = 0;
            while (off < seglen) {
                int cls, id, i, nsym = 0;
                uint8_t counts[17];
                uint8_t syms[256];
                if (off + 17u > seglen) {
                    img_err(err, errlen, "JPEG DHT is malformed");
                    return false;
                }
                cls = seg[off] >> 4;
                id = seg[off] & 15;
                if (cls > 1 || id > 3) {
                    img_err(err, errlen, "JPEG DHT class/id is invalid");
                    return false;
                }
                counts[0] = 0;
                for (i = 1; i <= 16; i++) {
                    counts[i] = seg[off + (unsigned)i];
                    nsym += counts[i];
                }
                off += 17u;
                if (nsym > 256 || off + (unsigned)nsym > seglen) {
                    img_err(err, errlen, "JPEG DHT symbol count is invalid");
                    return false;
                }
                memcpy(syms, seg + off, (size_t)nsym);
                        if (!img_jpeg_build_huff(cls == 0 ? &j.dc[id] : &j.ac[id],
                                         counts, syms, nsym)) {
                    img_err(err, errlen, "JPEG Huffman table is invalid");
                    return false;
                }
                off += (unsigned)nsym;
            }
        } else if (marker == 0xdd) {
            if (seglen != 2u) {
                img_err(err, errlen, "JPEG DRI is malformed");
                return false;
            }
            j.restart_interval = ((int)seg[0] << 8) | seg[1];
        } else if (marker == 0xda) {
            unsigned off;
            int ns, ci;
            if (!saw_sof) {
                img_err(err, errlen, "JPEG scan precedes the frame header");
                return false;
            }
            if (seglen < 1u) {
                img_err(err, errlen, "JPEG SOS is truncated");
                return false;
            }
            ns = seg[0];
            if (ns < 1 || ns > j.ncomp || seglen < 1u + (unsigned)ns * 2u + 3u) {
                img_err(err, errlen, "JPEG SOS component count is invalid");
                return false;
            }
            off = 1u;
            for (ci = 0; ci < ns; ci++) {
                int cid = seg[off];
                int td = seg[off + 1u] >> 4;
                int ta = seg[off + 1u] & 15;
                int k, found = -1;
                off += 2u;
                for (k = 0; k < j.ncomp; k++) {
                    if (j.comp[k].id == cid) {
                        found = k;
                        break;
                    }
                }
                if (found < 0 || td > 3 || ta > 3) {
                    img_err(err, errlen, "JPEG SOS references an unknown component");
                    return false;
                }
                j.comp[found].td = td;
                j.comp[found].ta = ta;
            }
            /* Allocate component planes at MCU-padded size. */
            {
                int mcus_x = (j.width + j.hmax * 8 - 1) / (j.hmax * 8);
                int mcus_y = (j.height + j.vmax * 8 - 1) / (j.vmax * 8);
                for (ci = 0; ci < j.ncomp; ci++) {
                    img_jpeg_comp_t *c = &j.comp[ci];
                    c->stride = mcus_x * c->h * 8;
                    c->width = (j.width * c->h + j.hmax - 1) / j.hmax;
                    c->height = (j.height * c->v + j.vmax - 1) / j.vmax;
                    c->plane = (uint8_t *)calloc((size_t)c->stride *
                                                 (size_t)mcus_y * (size_t)c->v * 8u, 1u);
                    if (c->plane == NULL) {
                        img_err(err, errlen, "JPEG component allocation failed");
                        return false;
                    }
                }
            }
            j.pos = p;
            j.bits_left = 0;
            j.cur = 0;
            if (!img_jpeg_scan(&j)) {
                img_err(err, errlen, "JPEG entropy-coded scan is malformed");
                return false;
            }
            /* The scan ends at EOI or the next marker. */
            while (p < len && !(data[p] == 0xffu && p + 1u < len &&
                                data[p + 1u] != 0x00u)) {
                p++;
            }
            break;
        }
    }
    if (!saw_sof || j.ncomp < 1) {
        img_err(err, errlen, "JPEG has no frame header");
        return false;
    }
    out->width = j.width;
    out->height = j.height;
    out->channels = j.ncomp == 1 ? 1 : 3;
    out->pixels = (uint8_t *)malloc((size_t)j.width * (size_t)j.height *
                                    (size_t)out->channels);
    if (out->pixels == NULL) {
        img_err(err, errlen, "JPEG output allocation failed");
        return false;
    }
    {
        int x, y;
        for (y = 0; y < j.height; y++) {
            for (x = 0; x < j.width; x++) {
                uint8_t *dst = out->pixels +
                    ((size_t)y * (size_t)j.width + (size_t)x) *
                    (size_t)out->channels;
                if (j.ncomp == 1) {
                    dst[0] = (uint8_t)img_jpeg_sample(&j.comp[0], x, y,
                                                      j.hmax, j.vmax);
                } else {
                    double yy = img_jpeg_sample(&j.comp[0], x, y, j.hmax, j.vmax);
                    double cb = img_jpeg_sample(&j.comp[1], x, y, j.hmax, j.vmax) - 128.0;
                    double cr = img_jpeg_sample(&j.comp[2], x, y, j.hmax, j.vmax) - 128.0;
                    int r = (int)lrint(yy + 1.402 * cr);
                    int g = (int)lrint(yy - 0.344136 * cb - 0.714136 * cr);
                    int b = (int)lrint(yy + 1.772 * cb);
                    if (r < 0) r = 0;
                    if (r > 255) r = 255;
                    if (g < 0) g = 0;
                    if (g > 255) g = 255;
                    if (b < 0) b = 0;
                    if (b > 255) b = 255;
                    dst[0] = (uint8_t)r;
                    dst[1] = (uint8_t)g;
                    dst[2] = (uint8_t)b;
                }
            }
        }
    }
    {
        int ci;
        for (ci = 0; ci < j.ncomp; ci++) {
            free(j.comp[ci].plane);
        }
    }
    return true;
}

/* ------------------------------------------------------------------------- */
/* Tensor transforms                                                         */
/* ------------------------------------------------------------------------- */

static uint64_t img_mix64(uint64_t x)
{
    x += UINT64_C(0x9e3779b97f4a7c15);
    x = (x ^ (x >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
    x = (x ^ (x >> 27)) * UINT64_C(0x94d049bb133111eb);
    return x ^ (x >> 31);
}

static double img_unit(uint64_t seed, uint64_t index)
{
    return (double)(img_mix64(seed + index * UINT64_C(0x9e3779b97f4a7c15)) >> 11) /
           (double)(UINT64_C(1) << 53);
}

static bool img_rank4(const kaze_tensor_t *x)
{
    return x != NULL && x->rank == 4;
}

kaze_tensor_t *kaze_image_resize_bilinear(kaze_arena_t *arena,
                                          const kaze_tensor_t *x,
                                          int32_t out_h, int32_t out_w)
{
    kaze_tensor_t *out;
    int64_t shape[4];
    int64_t b, c, y, xx;
    int32_t h, w, ch, batch;

    if (!img_rank4(x) || out_h < 1 || out_w < 1) {
        return NULL;
    }
    batch = (int32_t)x->shape[0];
    ch = (int32_t)x->shape[1];
    h = (int32_t)x->shape[2];
    w = (int32_t)x->shape[3];
    shape[0] = batch;
    shape[1] = ch;
    shape[2] = out_h;
    shape[3] = out_w;
    out = kaze_tensor_alloc(arena, KAZE_DTYPE_F32, 4, shape);
    if (out == NULL) {
        return NULL;
    }
    for (b = 0; b < batch; b++) {
        for (c = 0; c < ch; c++) {
            for (y = 0; y < out_h; y++) {
                double fy = ((double)y + 0.5) * (double)h / (double)out_h - 0.5;
                int y0, y1;
                double ty;
                if (fy < 0.0) fy = 0.0;
                y0 = (int)fy;
                if (y0 >= h - 1) y0 = h - 1;
                y1 = y0 + 1 < h ? y0 + 1 : y0;
                ty = fy - (double)y0;
                for (xx = 0; xx < out_w; xx++) {
                    double fx = ((double)xx + 0.5) * (double)w / (double)out_w - 0.5;
                    int x0, x1;
                    double tx, a, bb, cc, dd, v;
                    if (fx < 0.0) fx = 0.0;
                    x0 = (int)fx;
                    if (x0 >= w - 1) x0 = w - 1;
                    x1 = x0 + 1 < w ? x0 + 1 : x0;
                    tx = fx - (double)x0;
                    a = kaze_tensor_get(x, ((b * ch + c) * h + y0) * w + x0);
                    bb = kaze_tensor_get(x, ((b * ch + c) * h + y0) * w + x1);
                    cc = kaze_tensor_get(x, ((b * ch + c) * h + y1) * w + x0);
                    dd = kaze_tensor_get(x, ((b * ch + c) * h + y1) * w + x1);
                    v = (a * (1.0 - tx) + bb * tx) * (1.0 - ty) +
                        (cc * (1.0 - tx) + dd * tx) * ty;
                    kaze_tensor_set(out, ((b * ch + c) * out_h + y) * out_w + xx,
                                    (float)v);
                }
            }
        }
    }
    return out;
}

kaze_tensor_t *kaze_image_normalize(kaze_arena_t *arena,
                                    const kaze_tensor_t *x,
                                    const kaze_tensor_t *mean,
                                    const kaze_tensor_t *std)
{
    kaze_tensor_t *out;
    int64_t n, i, ch, b;

    if (!img_rank4(x) || mean == NULL || std == NULL) {
        return NULL;
    }
    n = kaze_tensor_numel(x);
    out = kaze_tensor_alloc(arena, KAZE_DTYPE_F32, x->rank, x->shape);
    if (out == NULL) {
        return NULL;
    }
    b = x->shape[1];
    if (kaze_tensor_numel(mean) != b && kaze_tensor_numel(mean) != 1) {
        return NULL;
    }
    if (kaze_tensor_numel(std) != b && kaze_tensor_numel(std) != 1) {
        return NULL;
    }
    for (i = 0; i < n; i++) {
        ch = (i / (x->shape[2] * x->shape[3])) % b;
        {
            float m = kaze_tensor_get(mean, kaze_tensor_numel(mean) == 1 ? 0 : ch);
            float s = kaze_tensor_get(std, kaze_tensor_numel(std) == 1 ? 0 : ch);
            if (s == 0.0f) {
                return NULL;
            }
            kaze_tensor_set(out, i, (kaze_tensor_get(x, i) - m) / s);
        }
    }
    return out;
}

kaze_tensor_t *kaze_image_random_crop(kaze_arena_t *arena,
                                      const kaze_tensor_t *x,
                                      int32_t out_h, int32_t out_w,
                                      int32_t pad, uint64_t seed)
{
    kaze_tensor_t *out;
    int64_t shape[4];
    int32_t batch, ch, h, w, b, c, y, xx;
    int32_t ph, pw, max_y, max_x;

    if (!img_rank4(x) || out_h < 1 || out_w < 1 || pad < 0) {
        return NULL;
    }
    batch = (int32_t)x->shape[0];
    ch = (int32_t)x->shape[1];
    h = (int32_t)x->shape[2];
    w = (int32_t)x->shape[3];
    ph = h + 2 * pad;
    pw = w + 2 * pad;
    if (out_h > ph || out_w > pw) {
        return NULL;
    }
    shape[0] = batch; shape[1] = ch; shape[2] = out_h; shape[3] = out_w;
    out = kaze_tensor_alloc(arena, KAZE_DTYPE_F32, 4, shape);
    if (out == NULL) {
        return NULL;
    }
    max_y = ph - out_h;
    max_x = pw - out_w;
    for (b = 0; b < batch; b++) {
        int off_y = (int)(img_unit(seed, (uint64_t)b * 2u) * (double)(max_y + 1));
        int off_x = (int)(img_unit(seed, (uint64_t)b * 2u + 1u) * (double)(max_x + 1));
        if (off_y > max_y) off_y = max_y;
        if (off_x > max_x) off_x = max_x;
        for (c = 0; c < ch; c++) {
            for (y = 0; y < out_h; y++) {
                for (xx = 0; xx < out_w; xx++) {
                    int sy = y + off_y - pad;
                    int sx = xx + off_x - pad;
                    float v = 0.0f;
                    if (sy >= 0 && sy < h && sx >= 0 && sx < w) {
                        v = kaze_tensor_get(x, ((int64_t)(b * ch + c) * h + sy) * w + sx);
                    }
                    kaze_tensor_set(out, ((int64_t)(b * ch + c) * out_h + y) * out_w + xx, v);
                }
            }
        }
    }
    return out;
}

kaze_tensor_t *kaze_image_random_hflip(kaze_arena_t *arena,
                                       const kaze_tensor_t *x,
                                       float prob, uint64_t seed)
{
    kaze_tensor_t *out;
    int32_t h, w, b, c, y, xx, ch, batch;

    if (!img_rank4(x) || prob < 0.0f || prob > 1.0f) {
        return NULL;
    }
    out = kaze_tensor_alloc(arena, KAZE_DTYPE_F32, x->rank, x->shape);
    if (out == NULL) {
        return NULL;
    }
    batch = (int32_t)x->shape[0];
    ch = (int32_t)x->shape[1];
    h = (int32_t)x->shape[2];
    w = (int32_t)x->shape[3];
    for (b = 0; b < batch; b++) {
        int flip = img_unit(seed, (uint64_t)b) < (double)prob;
        for (c = 0; c < ch; c++) {
            for (y = 0; y < h; y++) {
                for (xx = 0; xx < w; xx++) {
                    int sx = flip ? w - 1 - xx : xx;
                    int64_t di = ((int64_t)(b * ch + c) * h + y) * w + xx;
                    int64_t si = ((int64_t)(b * ch + c) * h + y) * w + sx;
                    kaze_tensor_set(out, di, kaze_tensor_get(x, si));
                }
            }
        }
    }
    return out;
}

kaze_tensor_t *kaze_image_color_jitter(kaze_arena_t *arena,
                                       const kaze_tensor_t *x,
                                       float strength, uint64_t seed)
{
    kaze_tensor_t *out;
    int64_t n, i;
    int32_t ch, chans;

    if (!img_rank4(x) || strength < 0.0f) {
        return NULL;
    }
    n = kaze_tensor_numel(x);
    out = kaze_tensor_alloc(arena, KAZE_DTYPE_F32, x->rank, x->shape);
    if (out == NULL) {
        return NULL;
    }
    chans = (int32_t)x->shape[1];
    for (i = 0; i < n; i++) {
        ch = (int32_t)((i / (x->shape[2] * x->shape[3])) % chans);
        {
            int32_t b = (int32_t)(i / (x->shape[1] * x->shape[2] * x->shape[3]));
            double gain = 1.0 + (img_unit(seed, (uint64_t)b * 8u + (uint64_t)ch) * 2.0 - 1.0) * (double)strength;
            double bias = (img_unit(seed, UINT64_C(0x10000) + (uint64_t)b * 8u + (uint64_t)ch) * 2.0 - 1.0) * (double)strength;
            double v = (double)kaze_tensor_get(x, i) * gain + bias;
            if (v < 0.0) v = 0.0;
            if (v > 1.0) v = 1.0;
            kaze_tensor_set(out, i, (float)v);
        }
    }
    return out;
}

/* ------------------------------------------------------------------------- */
/* Public entry points                                                       */
/* ------------------------------------------------------------------------- */

kaze_image_format_t kaze_image_format_of_path(const char *path)
{
    const char *dot;
    size_t n;

    if (path == NULL) {
        return KAZE_IMAGE_UNKNOWN;
    }
    dot = strrchr(path, '.');
    if (dot == NULL) {
        return KAZE_IMAGE_UNKNOWN;
    }
    n = strlen(dot);
    if (n == 4u && (dot[1] == 'p' || dot[1] == 'P') &&
        (dot[2] == 'n' || dot[2] == 'N') && (dot[3] == 'g' || dot[3] == 'G')) {
        return KAZE_IMAGE_PNG;
    }
    if (n == 4u && (dot[1] == 'j' || dot[1] == 'J') &&
        (dot[2] == 'p' || dot[2] == 'P') && (dot[3] == 'g' || dot[3] == 'G')) {
        return KAZE_IMAGE_JPEG;
    }
    if (n == 5u && (dot[1] == 'j' || dot[1] == 'J') &&
        (dot[2] == 'p' || dot[2] == 'P') && (dot[3] == 'e' || dot[3] == 'E') &&
        (dot[4] == 'g' || dot[4] == 'G')) {
        return KAZE_IMAGE_JPEG;
    }
    if (n == 4u && (dot[1] == 'i' || dot[1] == 'I') &&
        (dot[2] == 'd' || dot[2] == 'D') && (dot[3] == 'x' || dot[3] == 'X')) {
        return KAZE_IMAGE_IDX;
    }
    return KAZE_IMAGE_UNKNOWN;
}

void kaze_image_free(kaze_image_t *img)
{
    if (img != NULL) {
        free(img->pixels);
        img->pixels = NULL;
        img->width = img->height = img->channels = 0;
    }
}

bool kaze_image_decode_memory(const uint8_t *data, size_t len,
                              kaze_image_format_t fmt, kaze_image_t *out,
                              char *err, size_t errlen)
{
    if (out == NULL) {
        img_err(err, errlen, "image output pointer is NULL");
        return false;
    }
    memset(out, 0, sizeof *out);
    if (data == NULL || len < 4u) {
        img_err(err, errlen, "image data is empty");
        return false;
    }
    if (fmt == KAZE_IMAGE_UNKNOWN) {
        if (len >= 8u && data[0] == 137u && data[1] == 80u &&
            data[2] == 78u && data[3] == 71u) {
            fmt = KAZE_IMAGE_PNG;
        } else if (data[0] == 0xffu && data[1] == 0xd8u) {
            fmt = KAZE_IMAGE_JPEG;
        } else if (len >= 8u && data[0] == 0u && data[1] == 0u &&
                   data[8] == 0u && data[9] == 0u) {
            fmt = KAZE_IMAGE_IDX;
        }
    }
    if (fmt == KAZE_IMAGE_PNG) {
        return img_decode_png(data, len, out, err, errlen);
    }
    if (fmt == KAZE_IMAGE_JPEG) {
        return img_decode_jpeg(data, len, out, err, errlen);
    }
    if (fmt == KAZE_IMAGE_IDX) {
        return img_decode_idx_impl(data, len, 0, out, err, errlen);
    }
    img_err(err, errlen, "image format is not recognised");
    return false;
}

bool kaze_image_decode_file(const char *path, kaze_image_format_t fmt,
                            kaze_image_t *out, char *err, size_t errlen)
{
    FILE *fp;
    long size;
    uint8_t *data;
    size_t got;
    bool ok;

    fp = fopen(path, "rb");
    if (fp == NULL) {
        img_err(err, errlen, "image file cannot be opened");
        return false;
    }
    if (fseek(fp, 0, SEEK_END) != 0 || (size = ftell(fp)) < 0 ||
        fseek(fp, 0, SEEK_SET) != 0) {
        fclose(fp);
        img_err(err, errlen, "image file cannot be sized");
        return false;
    }
    if ((uint64_t)size > (uint64_t)KZ_IMG_MAX_INFLATE) {
        fclose(fp);
        img_err(err, errlen, "image file is too large");
        return false;
    }
    data = (uint8_t *)malloc((size_t)size);
    if (data == NULL) {
        fclose(fp);
        img_err(err, errlen, "image file allocation failed");
        return false;
    }
    got = fread(data, 1, (size_t)size, fp);
    fclose(fp);
    if (got != (size_t)size) {
        free(data);
        img_err(err, errlen, "image file read failed");
        return false;
    }
    if (fmt == KAZE_IMAGE_UNKNOWN) {
        fmt = kaze_image_format_of_path(path);
    }
    ok = kaze_image_decode_memory(data, got, fmt, out, err, errlen);
    free(data);
    return ok;
}
