/* kaze_safetensors.c — SafeTensors writer + arena-copy reader (Plan 19).
 *
 * Writer: validates that every tensor is dense, builds the JSON header with
 * explicit data_offsets, pads it to an 8-byte boundary, writes the 8-byte
 * little-endian header length, the header, and the payload bytes with explicit
 * little-endian stores. The whole thing lands on disk as "<path>.tmp" and is
 * renamed over the destination only after a successful flush.
 *
 * Reader: scans the JSON header with a small purpose-built scanner (the format
 * is a flat object, so a full JSON DOM would be waste), validates the entry
 * against the file bounds, then streams the payload into caller-arena memory one
 * chunk at a time, converting F16/BF16/F64 to F32 as it goes.
 *
 * Neither half traps or aborts: failure is a false/NULL return plus a message in
 * safetensors_last_error().
 */
#include "kaze_safetensors.h"

#include <errno.h>
#include <inttypes.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#define KST_ERROR_CAP 256
#define KST_MAX_HEADER (64u * 1024u * 1024u)
#define KST_CHUNK_BYTES 65536u

static char g_error[KST_ERROR_CAP];

static void kst_err(const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    (void)vsnprintf(g_error, sizeof g_error, fmt, ap);
    va_end(ap);
}

static const char *kst_strerror(int code)
{
    const char *s = strerror(code);
    return s != NULL ? s : "unknown error";
}

/* ------------------------------------------------------------------------- */
/* Growable string                                                            */
/* ------------------------------------------------------------------------- */

typedef struct kst_buf_t {
    char *data;
    size_t len;
    size_t cap;
    bool failed;
} kst_buf_t;

static void kst_buf_init(kst_buf_t *b)
{
    b->data = NULL;
    b->len = 0u;
    b->cap = 0u;
    b->failed = false;
}

static void kst_buf_free(kst_buf_t *b)
{
    free(b->data);
    kst_buf_init(b);
}

static void kst_buf_reserve(kst_buf_t *b, size_t extra)
{
    size_t need;
    size_t cap;
    char *p;

    if (b->failed) {
        return;
    }
    if (extra > SIZE_MAX - b->len) {
        b->failed = true;
        return;
    }
    need = b->len + extra;
    if (need <= b->cap) {
        return;
    }
    cap = b->cap == 0u ? 256u : b->cap;
    while (cap < need) {
        if (cap > SIZE_MAX / 2u) {
            cap = need;
            break;
        }
        cap *= 2u;
    }
    p = (char *)realloc(b->data, cap);
    if (p == NULL) {
        b->failed = true;
        return;
    }
    b->data = p;
    b->cap = cap;
}

static void kst_buf_putn(kst_buf_t *b, const char *s, size_t n)
{
    if (b->failed) {
        return;
    }
    kst_buf_reserve(b, n);
    if (b->failed) {
        return;
    }
    memcpy(b->data + b->len, s, n);
    b->len += n;
}

static void kst_buf_put(kst_buf_t *b, const char *s)
{
    kst_buf_putn(b, s, strlen(s));
}

static void kst_buf_char(kst_buf_t *b, char c)
{
    if (b->failed) {
        return;
    }
    kst_buf_reserve(b, 1u);
    if (b->failed) {
        return;
    }
    b->data[b->len++] = c;
}

static void kst_buf_printf(kst_buf_t *b, const char *fmt, ...)
{
    va_list ap;
    int n;

    if (b->failed) {
        return;
    }
    va_start(ap, fmt);
    n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n < 0) {
        b->failed = true;
        return;
    }
    kst_buf_reserve(b, (size_t)n + 1u);
    if (b->failed) {
        return;
    }
    va_start(ap, fmt);
    (void)vsnprintf(b->data + b->len, (size_t)n + 1u, fmt, ap);
    va_end(ap);
    b->len += (size_t)n;
}

static void kst_buf_json_string(kst_buf_t *b, const char *s)
{
    kst_buf_char(b, '"');
    for (; *s != '\0'; s++) {
        unsigned char c = (unsigned char)*s;
        switch (c) {
        case '"':
            kst_buf_put(b, "\\\"");
            break;
        case '\\':
            kst_buf_put(b, "\\\\");
            break;
        case '\b':
            kst_buf_put(b, "\\b");
            break;
        case '\f':
            kst_buf_put(b, "\\f");
            break;
        case '\n':
            kst_buf_put(b, "\\n");
            break;
        case '\r':
            kst_buf_put(b, "\\r");
            break;
        case '\t':
            kst_buf_put(b, "\\t");
            break;
        default:
            if (c < 0x20u) {
                kst_buf_printf(b, "\\u%04x", (unsigned)c);
            } else {
                kst_buf_char(b, (char)c);
            }
            break;
        }
    }
    kst_buf_char(b, '"');
}

/* ------------------------------------------------------------------------- */
/* Little-endian stores and reads                                             */
/* ------------------------------------------------------------------------- */

static void kst_put_u64_le(unsigned char *p, uint64_t v)
{
    p[0] = (unsigned char)(v & 0xffu);
    p[1] = (unsigned char)((v >> 8) & 0xffu);
    p[2] = (unsigned char)((v >> 16) & 0xffu);
    p[3] = (unsigned char)((v >> 24) & 0xffu);
    p[4] = (unsigned char)((v >> 32) & 0xffu);
    p[5] = (unsigned char)((v >> 40) & 0xffu);
    p[6] = (unsigned char)((v >> 48) & 0xffu);
    p[7] = (unsigned char)((v >> 56) & 0xffu);
}

static uint64_t kst_get_u64_le(const unsigned char *p)
{
    return (uint64_t)p[0] | ((uint64_t)p[1] << 8) | ((uint64_t)p[2] << 16) |
           ((uint64_t)p[3] << 24) | ((uint64_t)p[4] << 32) |
           ((uint64_t)p[5] << 40) | ((uint64_t)p[6] << 48) |
           ((uint64_t)p[7] << 56);
}

static uint32_t kst_get_u32_le(const unsigned char *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static float kst_bits_to_f32(uint32_t bits)
{
    float f;
    memcpy(&f, &bits, sizeof f);
    return f;
}

static uint32_t kst_f32_to_bits(float f)
{
    uint32_t bits;
    memcpy(&bits, &f, sizeof bits);
    return bits;
}

/* ------------------------------------------------------------------------- */
/* Tensor helpers                                                             */
/* ------------------------------------------------------------------------- */

static size_t kst_dtype_bytes(kaze_dtype_t dtype)
{
    switch (dtype) {
    case KAZE_DTYPE_F32:
        return 4u;
    case KAZE_DTYPE_F16:
    case KAZE_DTYPE_BF16:
        return 2u;
    default:
        return 0u;
    }
}

static const char *kst_dtype_name(kaze_dtype_t dtype)
{
    switch (dtype) {
    case KAZE_DTYPE_F32:
        return "F32";
    case KAZE_DTYPE_F16:
        return "F16";
    case KAZE_DTYPE_BF16:
        return "BF16";
    default:
        return "?";
    }
}

static bool kst_numel_checked(const kaze_tensor_t *t, int64_t *out)
{
    int64_t n = 1;
    int32_t i;

    if (t->rank < 0 || t->rank > KAZE_TENSOR_MAX_DIMS) {
        return false;
    }
    for (i = 0; i < t->rank; i++) {
        if (t->shape[i] < 0) {
            return false;
        }
        if (t->shape[i] != 0 && n > INT64_MAX / t->shape[i]) {
            return false;
        }
        n *= t->shape[i];
    }
    *out = n;
    return true;
}

static bool kst_contiguous(const kaze_tensor_t *t)
{
    int64_t step = 1;
    int32_t i;

    for (i = t->rank - 1; i >= 0; i--) {
        if (t->shape[i] < 0 || t->strides[i] != step) {
            return false;
        }
        step *= t->shape[i];
    }
    return true;
}

static bool kst_write_f32_le(FILE *fp, const void *data, int64_t count)
{
    const float *f = (const float *)data;
    unsigned char buf[KST_CHUNK_BYTES];
    int64_t done = 0;
    size_t per_chunk = sizeof buf / 4u;

    while (done < count) {
        int64_t left = count - done;
        size_t n = left < (int64_t)per_chunk ? (size_t)left : per_chunk;
        size_t i;
        for (i = 0u; i < n; i++) {
            uint32_t bits = kst_f32_to_bits(f[done + (int64_t)i]);
            buf[i * 4u] = (unsigned char)(bits & 0xffu);
            buf[i * 4u + 1u] = (unsigned char)((bits >> 8) & 0xffu);
            buf[i * 4u + 2u] = (unsigned char)((bits >> 16) & 0xffu);
            buf[i * 4u + 3u] = (unsigned char)((bits >> 24) & 0xffu);
        }
        if (fwrite(buf, 4u, n, fp) != n) {
            return false;
        }
        done += (int64_t)n;
    }
    return true;
}

static bool kst_write_u16_le(FILE *fp, const void *data, int64_t count)
{
    const unsigned char *raw = (const unsigned char *)data;
    unsigned char buf[KST_CHUNK_BYTES];
    int64_t done = 0;
    size_t per_chunk = sizeof buf / 2u;

    while (done < count) {
        int64_t left = count - done;
        size_t n = left < (int64_t)per_chunk ? (size_t)left : per_chunk;
        size_t i;
        for (i = 0u; i < n; i++) {
            uint16_t v;
            memcpy(&v, raw + ((size_t)done + i) * 2u, sizeof v);
            buf[i * 2u] = (unsigned char)(v & 0xffu);
            buf[i * 2u + 1u] = (unsigned char)((v >> 8) & 0xffu);
        }
        if (fwrite(buf, 2u, n, fp) != n) {
            return false;
        }
        done += (int64_t)n;
    }
    return true;
}

/* ------------------------------------------------------------------------- */
/* JSON scanning (flat SafeTensors header)                                    */
/* ------------------------------------------------------------------------- */

typedef struct kst_json_t {
    const char *p;
    size_t n;
    size_t i;
} kst_json_t;

static void kst_json_ws(kst_json_t *j)
{
    while (j->i < j->n) {
        char c = j->p[j->i];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            j->i++;
        } else {
            break;
        }
    }
}

static bool kst_json_eat(kst_json_t *j, char c)
{
    kst_json_ws(j);
    if (j->i < j->n && j->p[j->i] == c) {
        j->i++;
        return true;
    }
    return false;
}

static bool kst_json_string(kst_json_t *j, char **out, size_t *out_len)
{
    size_t cap = 32u;
    size_t len = 0u;
    char *s;

    kst_json_ws(j);
    if (j->i >= j->n || j->p[j->i] != '"') {
        return false;
    }
    j->i++;
    s = (char *)malloc(cap);
    if (s == NULL) {
        return false;
    }
    while (j->i < j->n) {
        unsigned char c = (unsigned char)j->p[j->i++];
        if (c == '"') {
            s[len] = '\0';
            *out = s;
            *out_len = len;
            return true;
        }
        if (c == '\\') {
            if (j->i >= j->n) {
                free(s);
                return false;
            }
            c = (unsigned char)j->p[j->i++];
            switch (c) {
            case '"':
            case '\\':
            case '/':
                break;
            case 'b':
                c = '\b';
                break;
            case 'f':
                c = '\f';
                break;
            case 'n':
                c = '\n';
                break;
            case 'r':
                c = '\r';
                break;
            case 't':
                c = '\t';
                break;
            case 'u': {
                unsigned code = 0u;
                int k;
                if (j->i + 4u > j->n) {
                    free(s);
                    return false;
                }
                for (k = 0; k < 4; k++) {
                    unsigned char h = (unsigned char)j->p[j->i + (size_t)k];
                    unsigned d;
                    if (h >= '0' && h <= '9') {
                        d = (unsigned)(h - '0');
                    } else if (h >= 'a' && h <= 'f') {
                        d = (unsigned)(h - 'a' + 10);
                    } else if (h >= 'A' && h <= 'F') {
                        d = (unsigned)(h - 'A' + 10);
                    } else {
                        free(s);
                        return false;
                    }
                    code = code * 16u + d;
                }
                j->i += 4u;
                if (len + 4u >= cap) {
                    char *grown = (char *)realloc(s, cap * 2u);
                    if (grown == NULL) {
                        free(s);
                        return false;
                    }
                    s = grown;
                    cap *= 2u;
                }
                if (code < 0x80u) {
                    s[len++] = (char)code;
                } else if (code < 0x800u) {
                    s[len++] = (char)(0xc0u | (code >> 6));
                    s[len++] = (char)(0x80u | (code & 0x3fu));
                } else {
                    s[len++] = (char)(0xe0u | (code >> 12));
                    s[len++] = (char)(0x80u | ((code >> 6) & 0x3fu));
                    s[len++] = (char)(0x80u | (code & 0x3fu));
                }
                continue;
            }
            default:
                free(s);
                return false;
            }
        }
        if (len + 2u >= cap) {
            char *grown = (char *)realloc(s, cap * 2u);
            if (grown == NULL) {
                free(s);
                return false;
            }
            s = grown;
            cap *= 2u;
        }
        s[len++] = (char)c;
    }
    free(s);
    return false;
}

static bool kst_json_number(kst_json_t *j, double *out)
{
    char *end = NULL;
    double v;

    kst_json_ws(j);
    if (j->i >= j->n) {
        return false;
    }
    v = strtod(j->p + j->i, &end);
    if (end == j->p + j->i) {
        return false;
    }
    j->i = (size_t)(end - j->p);
    *out = v;
    return true;
}

static bool kst_json_skip(kst_json_t *j)
{
    kst_json_ws(j);
    if (j->i >= j->n) {
        return false;
    }
    if (j->p[j->i] == '{') {
        j->i++;
        kst_json_ws(j);
        if (j->i < j->n && j->p[j->i] == '}') {
            j->i++;
            return true;
        }
        for (;;) {
            char *key = NULL;
            size_t klen = 0u;
            if (!kst_json_string(j, &key, &klen)) {
                free(key);
                return false;
            }
            free(key);
            if (!kst_json_eat(j, ':')) {
                return false;
            }
            if (!kst_json_skip(j)) {
                return false;
            }
            kst_json_ws(j);
            if (j->i >= j->n) {
                return false;
            }
            if (j->p[j->i] == ',') {
                j->i++;
                continue;
            }
            if (j->p[j->i] == '}') {
                j->i++;
                return true;
            }
            return false;
        }
    }
    if (j->p[j->i] == '[') {
        j->i++;
        kst_json_ws(j);
        if (j->i < j->n && j->p[j->i] == ']') {
            j->i++;
            return true;
        }
        for (;;) {
            if (!kst_json_skip(j)) {
                return false;
            }
            kst_json_ws(j);
            if (j->i >= j->n) {
                return false;
            }
            if (j->p[j->i] == ',') {
                j->i++;
                continue;
            }
            if (j->p[j->i] == ']') {
                j->i++;
                return true;
            }
            return false;
        }
    }
    if (j->p[j->i] == '"') {
        char *s = NULL;
        size_t len = 0u;
        bool ok = kst_json_string(j, &s, &len);
        free(s);
        return ok;
    }
    {
        size_t start = j->i;
        while (j->i < j->n) {
            char c = j->p[j->i];
            if (c == ',' || c == '}' || c == ']' || c == ' ' || c == '\t' ||
                c == '\r' || c == '\n') {
                break;
            }
            j->i++;
        }
        return j->i > start;
    }
}

typedef struct kst_entry_t {
    char dtype[8];
    int32_t rank;
    int64_t shape[KAZE_TENSOR_MAX_DIMS];
    uint64_t begin;
    uint64_t end;
    bool saw_dtype;
    bool saw_shape;
    bool saw_offsets;
} kst_entry_t;

static bool kst_json_entry(kst_json_t *j, kst_entry_t *e)
{
    char *key = NULL;

    if (!kst_json_eat(j, '{')) {
        return false;
    }
    for (;;) {
        size_t klen = 0u;
        kst_json_ws(j);
        if (j->i < j->n && j->p[j->i] == '}') {
            j->i++;
            break;
        }
        if (!kst_json_string(j, &key, &klen)) {
            free(key);
            return false;
        }
        (void)klen;
        if (!kst_json_eat(j, ':')) {
            free(key);
            return false;
        }
        if (strcmp(key, "dtype") == 0) {
            char *v = NULL;
            size_t vl = 0u;
            if (!kst_json_string(j, &v, &vl) || vl + 1u > sizeof e->dtype) {
                free(v);
                free(key);
                return false;
            }
            memcpy(e->dtype, v, vl + 1u);
            free(v);
            e->saw_dtype = true;
        } else if (strcmp(key, "shape") == 0) {
            double v = 0.0;
            if (!kst_json_eat(j, '[')) {
                free(key);
                return false;
            }
            kst_json_ws(j);
            if (j->i < j->n && j->p[j->i] == ']') {
                j->i++;
            } else {
                for (;;) {
                    if (!kst_json_number(j, &v) || v < 0.0 || floor(v) != v ||
                        v > 1.0e15) {
                        free(key);
                        return false;
                    }
                    if (e->rank >= KAZE_TENSOR_MAX_DIMS) {
                        free(key);
                        return false;
                    }
                    e->shape[e->rank++] = (int64_t)v;
                    kst_json_ws(j);
                    if (j->i < j->n && j->p[j->i] == ',') {
                        j->i++;
                        kst_json_ws(j);
                        if (j->i < j->n && j->p[j->i] == ']') {
                            j->i++;
                            break;
                        }
                        continue;
                    }
                    if (j->i < j->n && j->p[j->i] == ']') {
                        j->i++;
                        break;
                    }
                    free(key);
                    return false;
                }
            }
            e->saw_shape = true;
        } else if (strcmp(key, "data_offsets") == 0) {
            double a = 0.0;
            double b = 0.0;
            if (!kst_json_eat(j, '[') || !kst_json_number(j, &a) ||
                !kst_json_eat(j, ',') || !kst_json_number(j, &b) ||
                !kst_json_eat(j, ']')) {
                free(key);
                return false;
            }
            if (a < 0.0 || b < a || floor(a) != a || floor(b) != b ||
                b > 1.0e18) {
                free(key);
                return false;
            }
            e->begin = (uint64_t)a;
            e->end = (uint64_t)b;
            e->saw_offsets = true;
        } else if (!kst_json_skip(j)) {
            free(key);
            return false;
        }
        free(key);
        key = NULL;
        kst_json_ws(j);
        if (j->i < j->n && j->p[j->i] == ',') {
            j->i++;
            continue;
        }
        if (j->i < j->n && j->p[j->i] == '}') {
            j->i++;
            break;
        }
        return false;
    }
    return e->saw_dtype && e->saw_shape && e->saw_offsets;
}

/* Find the entry called want in a flat header object. */
static bool kst_find_entry(const char *header, size_t n, const char *want,
                           kst_entry_t *out)
{
    kst_json_t j;
    bool found = false;

    j.p = header;
    j.n = n;
    j.i = 0u;
    if (!kst_json_eat(&j, '{')) {
        return false;
    }
    for (;;) {
        char *key = NULL;
        size_t klen = 0u;
        kst_json_ws(&j);
        if (j.i < j.n && j.p[j.i] == '}') {
            j.i++;
            break;
        }
        if (!kst_json_string(&j, &key, &klen)) {
            free(key);
            return false;
        }
        (void)klen;
        if (!kst_json_eat(&j, ':')) {
            free(key);
            return false;
        }
        if (!found && strcmp(key, want) == 0) {
            memset(out, 0, sizeof *out);
            if (!kst_json_entry(&j, out)) {
                free(key);
                return false;
            }
            found = true;
        } else if (!kst_json_skip(&j)) {
            free(key);
            return false;
        }
        free(key);
        kst_json_ws(&j);
        if (j.i < j.n && j.p[j.i] == ',') {
            j.i++;
            continue;
        }
        if (j.i < j.n && j.p[j.i] == '}') {
            j.i++;
            break;
        }
        return false;
    }
    return found;
}

/* ------------------------------------------------------------------------- */
/* Save                                                                       */
/* ------------------------------------------------------------------------- */

static bool kst_write_header(FILE *fp, const kst_buf_t *header)
{
    unsigned char len[8];

    kst_put_u64_le(len, (uint64_t)header->len);
    if (fwrite(len, 1u, sizeof len, fp) != sizeof len) {
        return false;
    }
    if (header->len > 0u &&
        fwrite(header->data, 1u, header->len, fp) != header->len) {
        return false;
    }
    return true;
}

bool save_safetensors(const char *path, const char *const *names,
                      const kaze_tensor_t *const *tensors, size_t count,
                      const char *metadata_json)
{
    kst_buf_t header;
    uint64_t *offsets = NULL;
    uint64_t total = 0u;
    char *tmp = NULL;
    FILE *fp = NULL;
    size_t i;
    bool ok = false;

    kst_buf_init(&header);
    g_error[0] = '\0';

    if (path == NULL || path[0] == '\0') {
        kst_err("save_safetensors: NULL or empty path");
        return false;
    }
    if (count > 0u && (names == NULL || tensors == NULL)) {
        kst_err("save_safetensors: %zu tensors but a NULL names/tensors array",
                count);
        return false;
    }
    if (count > (size_t)INT32_MAX) {
        kst_err("save_safetensors: too many tensors in one file");
        return false;
    }
    if (count > 0u) {
        offsets = (uint64_t *)calloc(count, sizeof *offsets);
        if (offsets == NULL) {
            kst_err("save_safetensors: cannot allocate the offset table");
            return false;
        }
    }
    for (i = 0u; i < count; i++) {
        const kaze_tensor_t *t = tensors[i];
        size_t width;
        int64_t numel = 0;
        uint64_t bytes;
        size_t j;

        if (names[i] == NULL || names[i][0] == '\0') {
            kst_err("save_safetensors: tensor %zu has an empty name", i);
            goto done;
        }
        if (strcmp(names[i], "__metadata__") == 0) {
            kst_err("save_safetensors: \"__metadata__\" is reserved");
            goto done;
        }
        for (j = 0u; j < i; j++) {
            if (strcmp(names[j], names[i]) == 0) {
                kst_err("save_safetensors: duplicate tensor name \"%s\"", names[i]);
                goto done;
            }
        }
        if (t == NULL) {
            kst_err("save_safetensors: tensor \"%s\" is NULL", names[i]);
            goto done;
        }
        width = kst_dtype_bytes(t->dtype);
        if (width == 0u) {
            kst_err("save_safetensors: tensor \"%s\" has dtype %s, only F32/F16/BF16 can be saved",
                    names[i], kst_dtype_name(t->dtype));
            goto done;
        }
        if (!kst_numel_checked(t, &numel)) {
            kst_err("save_safetensors: tensor \"%s\" has an invalid shape", names[i]);
            goto done;
        }
        if (!kst_contiguous(t)) {
            kst_err("save_safetensors: tensor \"%s\" is not dense row-major", names[i]);
            goto done;
        }
        if ((uint64_t)numel > UINT64_MAX / (uint64_t)width) {
            kst_err("save_safetensors: tensor \"%s\" is too large", names[i]);
            goto done;
        }
        bytes = (uint64_t)numel * (uint64_t)width;
        if (total > UINT64_MAX - bytes) {
            kst_err("save_safetensors: file would exceed 2^64 bytes");
            goto done;
        }
        offsets[i] = total;
        total += bytes;
    }

    kst_buf_char(&header, '{');
    {
        bool first = true;
        if (metadata_json != NULL && metadata_json[0] != '\0') {
            const char *p = metadata_json;
            while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
                p++;
            }
            if (*p != '{') {
                kst_err("save_safetensors: metadata_json must be a JSON object");
                goto done;
            }
            kst_buf_put(&header, "\"__metadata__\":");
            kst_buf_put(&header, metadata_json);
            first = false;
        }
        for (i = 0u; i < count; i++) {
            const kaze_tensor_t *t = tensors[i];
            int64_t numel = 0;
            int32_t d;
            if (!first) {
                kst_buf_char(&header, ',');
            }
            first = false;
            (void)kst_numel_checked(t, &numel);
            kst_buf_json_string(&header, names[i]);
            kst_buf_printf(&header, ":{\"dtype\":\"%s\",\"shape\":[",
                           kst_dtype_name(t->dtype));
            for (d = 0; d < t->rank; d++) {
                if (d > 0) {
                    kst_buf_char(&header, ',');
                }
                kst_buf_printf(&header, "%" PRId64, t->shape[d]);
            }
            kst_buf_printf(&header, "],\"data_offsets\":[%" PRIu64 ",%" PRIu64 "]}",
                           offsets[i], offsets[i] + (uint64_t)numel *
                                                          (uint64_t)kst_dtype_bytes(t->dtype));
        }
    }
    kst_buf_char(&header, '}');
    while (!header.failed && (8u + header.len) % 8u != 0u) {
        kst_buf_char(&header, ' ');
    }
    if (header.failed || header.len > KST_MAX_HEADER) {
        kst_err("save_safetensors: cannot build a header (out of memory or > 64 MiB)");
        goto done;
    }

    {
        static const char suffix[] = ".tmp.XXXXXX";
        size_t plen = strlen(path);
        if (plen > SIZE_MAX - sizeof suffix) {
            kst_err("save_safetensors: path is too long");
            goto done;
        }
        tmp = (char *)malloc(plen + sizeof suffix);
        if (tmp == NULL) {
            kst_err("save_safetensors: cannot allocate the temporary path");
            goto done;
        }
        memcpy(tmp, path, plen);
        memcpy(tmp + plen, suffix, sizeof suffix);
    }
    {
        int fd = mkstemp(tmp);
        if (fd < 0) {
            kst_err("save_safetensors: cannot create a temporary beside %s: %s",
                    path, kst_strerror(errno));
            goto done;
        }
        /* mkstemp gives 0600; the writer's output has always been 0644. */
        (void)fchmod(fd, 0644);
        fp = fdopen(fd, "wb");
        if (fp == NULL) {
            (void)close(fd);
            kst_err("save_safetensors: cannot wrap the temporary for %s: %s",
                    path, kst_strerror(errno));
            goto done;
        }
    }
    if (!kst_write_header(fp, &header)) {
        kst_err("save_safetensors: cannot write the header to %s: %s", tmp,
                kst_strerror(errno));
        goto done;
    }
    for (i = 0u; i < count; i++) {
        const kaze_tensor_t *t = tensors[i];
        int64_t numel = 0;
        bool wrote;
        if (!kst_numel_checked(t, &numel)) {
            kst_err("save_safetensors: tensor \"%s\" has an invalid shape", names[i]);
            goto done;
        }
        if (t->dtype == KAZE_DTYPE_F32) {
            wrote = kst_write_f32_le(fp, t->data, numel);
        } else {
            wrote = kst_write_u16_le(fp, t->data, numel);
        }
        if (!wrote) {
            kst_err("save_safetensors: cannot write tensor \"%s\": %s", names[i],
                    kst_strerror(errno));
            goto done;
        }
    }
    if (fflush(fp) != 0) {
        kst_err("save_safetensors: flush of %s failed: %s", tmp, kst_strerror(errno));
        goto done;
    }
    if (fclose(fp) != 0) {
        fp = NULL;
        kst_err("save_safetensors: close of %s failed: %s", tmp, kst_strerror(errno));
        goto done;
    }
    fp = NULL;
    if (rename(tmp, path) != 0) {
        kst_err("save_safetensors: cannot rename %s to %s: %s", tmp, path,
                kst_strerror(errno));
        goto done;
    }
    ok = true;

done:
    if (fp != NULL) {
        (void)fclose(fp);
    }
    if (!ok && tmp != NULL) {
        (void)remove(tmp);
    }
    free(tmp);
    free(offsets);
    kst_buf_free(&header);
    return ok;
}

bool save_safetensors_tensor(const char *path, const char *name,
                             const kaze_tensor_t *tensor,
                             const char *metadata_json)
{
    const char *names[1];
    const kaze_tensor_t *tensors[1];

    names[0] = name;
    tensors[0] = tensor;
    return save_safetensors(path, names, tensors, 1u, metadata_json);
}

/* ------------------------------------------------------------------------- */
/* Load                                                                       */
/* ------------------------------------------------------------------------- */

/* Element kinds the loader can convert to F32. */
typedef enum kst_kind_t {
    KST_KIND_F32 = 0,
    KST_KIND_F16 = 1,
    KST_KIND_BF16 = 2,
    KST_KIND_F64 = 3
} kst_kind_t;

static bool kst_kind_from_name(const char *dtype, kst_kind_t *kind,
                               size_t *width)
{
    if (strcmp(dtype, "F32") == 0) {
        *kind = KST_KIND_F32;
        *width = 4u;
        return true;
    }
    if (strcmp(dtype, "F16") == 0) {
        *kind = KST_KIND_F16;
        *width = 2u;
        return true;
    }
    if (strcmp(dtype, "BF16") == 0) {
        *kind = KST_KIND_BF16;
        *width = 2u;
        return true;
    }
    if (strcmp(dtype, "F64") == 0) {
        *kind = KST_KIND_F64;
        *width = 8u;
        return true;
    }
    return false;
}

static float kst_half_to_f32(uint16_t h)
{
    uint32_t sign = (uint32_t)(h >> 15) & 1u;
    uint32_t exp = (uint32_t)(h >> 10) & 0x1fu;
    uint32_t mant = (uint32_t)h & 0x3ffu;
    float v;

    if (exp == 0u) {
        v = ldexpf((float)mant, -24);
    } else if (exp == 31u) {
        v = mant != 0u ? (float)NAN : (float)INFINITY;
    } else {
        v = ldexpf((float)(mant | 0x400u), (int)exp - 25);
    }
    return sign != 0u ? -v : v;
}

static bool kst_read_payload(FILE *fp, uint64_t offset, kst_kind_t kind,
                             size_t width, int64_t numel, float *out)
{
    unsigned char buf[KST_CHUNK_BYTES];
    size_t per_chunk = KST_CHUNK_BYTES / width;
    int64_t done = 0;

    if (fseeko(fp, (off_t)offset, SEEK_SET) != 0) {
        return false;
    }
    while (done < numel) {
        int64_t left = numel - done;
        size_t n = left < (int64_t)per_chunk ? (size_t)left : per_chunk;
        size_t i;
        if (fread(buf, width, n, fp) != n) {
            return false;
        }
        for (i = 0u; i < n; i++) {
            const unsigned char *p = buf + i * width;
            float v;
            switch (kind) {
            case KST_KIND_F32: {
                uint32_t bits = kst_get_u32_le(p);
                v = kst_bits_to_f32(bits);
                break;
            }
            case KST_KIND_F16: {
                uint16_t h = (uint16_t)((uint32_t)p[0] | ((uint32_t)p[1] << 8));
                v = kst_half_to_f32(h);
                break;
            }
            case KST_KIND_BF16: {
                uint32_t bits = ((uint32_t)p[0] | ((uint32_t)p[1] << 8)) << 16;
                v = kst_bits_to_f32(bits);
                break;
            }
            case KST_KIND_F64: {
                uint64_t bits = kst_get_u64_le(p);
                double d;
                memcpy(&d, &bits, sizeof d);
                v = (float)d;
                break;
            }
            default:
                v = (float)NAN;
                break;
            }
            out[done + (int64_t)i] = v;
        }
        done += (int64_t)n;
    }
    return true;
}

kaze_tensor_t *load_safetensors(kaze_arena_t *arena, const char *path,
                                const char *name)
{
    FILE *fp = NULL;
    uint64_t header_len = 0u;
    int64_t size = 0;
    char *header = NULL;
    kst_entry_t entry;
    kaze_tensor_t *t = NULL;
    kst_kind_t kind;
    size_t width;
    int64_t numel = 1;
    size_t payload_bytes;
    uint64_t data_at;
    char *name_copy = NULL;
    int32_t d;

    g_error[0] = '\0';
    if (arena == NULL || path == NULL || name == NULL || name[0] == '\0') {
        kst_err("load_safetensors: need an arena, a path and a tensor name");
        return NULL;
    }
    if (strcmp(name, "__metadata__") == 0) {
        kst_err("load_safetensors: \"__metadata__\" is not a tensor");
        return NULL;
    }
    fp = fopen(path, "rb");
    if (fp == NULL) {
        kst_err("load_safetensors: cannot open %s: %s", path, kst_strerror(errno));
        return NULL;
    }
    if (fseeko(fp, (off_t)0, SEEK_END) != 0) {
        kst_err("load_safetensors: cannot size %s: %s", path, kst_strerror(errno));
        goto done;
    }
    {
        off_t end = ftello(fp);
        if (end < 0) {
            kst_err("load_safetensors: cannot size %s: %s", path, kst_strerror(errno));
            goto done;
        }
        size = (int64_t)end;
    }
    if (size < 8) {
        kst_err("load_safetensors: %s is shorter than the 8-byte header length", path);
        goto done;
    }
    if (fseeko(fp, (off_t)0, SEEK_SET) != 0) {
        kst_err("load_safetensors: cannot seek in %s: %s", path, kst_strerror(errno));
        goto done;
    }
    {
        unsigned char len[8];
        if (fread(len, 1u, sizeof len, fp) != sizeof len) {
            kst_err("load_safetensors: cannot read the header length of %s", path);
            goto done;
        }
        header_len = kst_get_u64_le(len);
    }
    if (header_len > KST_MAX_HEADER) {
        kst_err("load_safetensors: %s has a header larger than 64 MiB", path);
        goto done;
    }
    if (header_len > (uint64_t)size - 8u) {
        kst_err("load_safetensors: %s has a truncated header", path);
        goto done;
    }
    header = (char *)malloc((size_t)header_len + 1u);
    if (header == NULL) {
        kst_err("load_safetensors: cannot allocate a %" PRIu64 "-byte header",
                header_len);
        goto done;
    }
    if (fread(header, 1u, (size_t)header_len, fp) != (size_t)header_len) {
        kst_err("load_safetensors: cannot read the header of %s", path);
        goto done;
    }
    header[(size_t)header_len] = '\0';
    if (!kst_find_entry(header, (size_t)header_len, name, &entry)) {
        kst_err("load_safetensors: %s has no tensor called \"%s\" (or the header is malformed)",
                path, name);
        goto done;
    }
    if (!kst_kind_from_name(entry.dtype, &kind, &width)) {
        kst_err("load_safetensors: tensor \"%s\" has unsupported dtype %s", name,
                entry.dtype);
        goto done;
    }
    numel = 1;
    for (d = 0; d < entry.rank; d++) {
        if (entry.shape[d] != 0 && numel > INT64_MAX / entry.shape[d]) {
            kst_err("load_safetensors: tensor \"%s\" has an overflowing shape", name);
            goto done;
        }
        numel *= entry.shape[d];
    }
    if ((uint64_t)numel > (uint64_t)(SIZE_MAX / sizeof(float))) {
        kst_err("load_safetensors: tensor \"%s\" is too large for this address space",
                name);
        goto done;
    }
    payload_bytes = (size_t)numel * sizeof(float);
    if (width != 0u && (uint64_t)numel > UINT64_MAX / (uint64_t)width) {
        kst_err("load_safetensors: tensor \"%s\" has an overflowing payload", name);
        goto done;
    }
    if (entry.end < entry.begin ||
        entry.end - entry.begin != (uint64_t)numel * (uint64_t)width) {
        kst_err("load_safetensors: tensor \"%s\" size does not match its shape", name);
        goto done;
    }
    data_at = 8u + header_len + entry.begin;
    if (data_at > (uint64_t)size) {
        kst_err("load_safetensors: tensor \"%s\" starts past the end of %s", name,
                path);
        goto done;
    }
    if ((uint64_t)numel * (uint64_t)width > (uint64_t)size - data_at) {
        kst_err("load_safetensors: tensor \"%s\" runs past the end of %s", name, path);
        goto done;
    }

    t = (kaze_tensor_t *)kmalloc(arena, sizeof *t);
    if (t == NULL) {
        kst_err("load_safetensors: tensor header did not fit the arena");
        goto done;
    }
    memset(t, 0, sizeof *t);
    {
        size_t nlen = strlen(name);
        name_copy = (char *)kmalloc(arena, nlen + 1u);
        if (name_copy == NULL) {
            kst_err("load_safetensors: tensor name did not fit the arena");
            goto done;
        }
        memcpy(name_copy, name, nlen + 1u);
    }
    t->name = name_copy;
    t->dtype = KAZE_DTYPE_F32;
    t->rank = entry.rank;
    {
        int64_t step = 1;
        for (d = entry.rank - 1; d >= 0; d--) {
            t->shape[d] = entry.shape[d];
            t->strides[d] = step;
            step *= entry.shape[d];
        }
    }
    t->nbytes = payload_bytes;
    t->flags = KAZE_TENSOR_FLAG_ARENA;
    if (payload_bytes > 0u) {
        t->data = kmalloc(arena, payload_bytes);
        if (t->data == NULL) {
            kst_err("load_safetensors: %zu bytes of tensor data did not fit the arena",
                    payload_bytes);
            goto done;
        }
        if (!kst_read_payload(fp, data_at, kind, width, numel, (float *)t->data)) {
            kst_err("load_safetensors: cannot read tensor \"%s\" from %s", name, path);
            goto done;
        }
    }

    free(header);
    (void)fclose(fp);
    return t;

done:
    free(header);
    if (fp != NULL) {
        (void)fclose(fp);
    }
    return NULL;
}

/* ------------------------------------------------------------------------- */
/* Round-trip helper                                                          */
/* ------------------------------------------------------------------------- */

bool safetensors_roundtrip(kaze_arena_t *arena, const char *path,
                           const char *name, const kaze_tensor_t *tensor,
                           size_t *mismatches)
{
    kaze_tensor_t *back = NULL;
    const char *names[1];
    const kaze_tensor_t *tensors[1];
    int64_t numel = 0;
    size_t bad = 0u;
    int32_t d;

    g_error[0] = '\0';
    if (mismatches != NULL) {
        *mismatches = 0u;
    }
    if (arena == NULL || path == NULL || name == NULL || tensor == NULL) {
        kst_err("safetensors_roundtrip: need an arena, a path, a name and a tensor");
        return false;
    }
    if (!kst_numel_checked(tensor, &numel)) {
        kst_err("safetensors_roundtrip: tensor \"%s\" has an invalid shape", name);
        return false;
    }
    names[0] = name;
    tensors[0] = tensor;
    if (!save_safetensors(path, names, tensors, 1u, NULL)) {
        return false;
    }
    back = load_safetensors(arena, path, name);
    if (back == NULL) {
        return false;
    }
    if (back->dtype != KAZE_DTYPE_F32 || back->rank != tensor->rank) {
        kst_err("safetensors_roundtrip: reloaded tensor has a different dtype or rank");
        return false;
    }
    for (d = 0; d < tensor->rank; d++) {
        if (back->shape[d] != tensor->shape[d]) {
            kst_err("safetensors_roundtrip: reloaded tensor has a different shape");
            return false;
        }
    }
    {
        int64_t i;
        const float *src = (const float *)tensor->data;
        const float *dst = (const float *)back->data;
        if (tensor->dtype == KAZE_DTYPE_F32) {
            for (i = 0; i < numel; i++) {
                if (kst_f32_to_bits(src[i]) != kst_f32_to_bits(dst[i])) {
                    bad++;
                }
            }
        } else if (tensor->dtype == KAZE_DTYPE_F16) {
            const unsigned char *raw = (const unsigned char *)tensor->data;
            for (i = 0; i < numel; i++) {
                uint16_t h = (uint16_t)((uint32_t)raw[i * 2] |
                                        ((uint32_t)raw[i * 2 + 1] << 8));
                if (kst_f32_to_bits(kst_half_to_f32(h)) !=
                    kst_f32_to_bits(dst[i])) {
                    bad++;
                }
            }
        } else if (tensor->dtype == KAZE_DTYPE_BF16) {
            const unsigned char *raw = (const unsigned char *)tensor->data;
            for (i = 0; i < numel; i++) {
                uint32_t bits = ((uint32_t)raw[i * 2] |
                                 ((uint32_t)raw[i * 2 + 1] << 8))
                                << 16;
                if (bits != kst_f32_to_bits(dst[i])) {
                    bad++;
                }
            }
        } else {
            kst_err("safetensors_roundtrip: dtype %s cannot be round-tripped",
                    kst_dtype_name(tensor->dtype));
            return false;
        }
    }
    if (mismatches != NULL) {
        *mismatches = bad;
    }
    if (bad != 0u) {
        kst_err("safetensors_roundtrip: %zu of %" PRId64 " values differ", bad,
                numel);
        return false;
    }
    return true;
}

const char *safetensors_last_error(void)
{
    return g_error;
}
