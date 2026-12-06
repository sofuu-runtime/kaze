/* kaze_dataset.c — streaming dataset readers (Plan 19 gates 19.3 / 19.4).
 *
 * Every reader streams its source: the handle owns one heap arena that holds
 * only the current batch's tensors, and a bounded shuffle window that holds the
 * records currently in flight. Nothing here reads a whole file into memory.
 *
 * The readers share a small vocabulary:
 *   - a CSV record is parsed into one reusable record buffer, then copied into
 *     the shuffle window as a fixed-size row (feature_cols + 1 floats);
 *   - a token window is S + 1 raw ids decoded from the shard by fseek, so the
 *     shuffle buffer only carries window indices;
 *   - a JSONL batch is a contiguous text buffer of at most batch records;
 *   - a JSONL-to-tokens batch tokenises one record at a time and packs its ids
 *     into a rolling token queue, so the batch tensors are the only large
 *     allocation and the tokeniser scratch dies with each next_batch;
 *   - an image is read one raster row at a time and normalised straight into
 *     the batch tensor.
 *
 * Failure policy: no traps, no aborts. Every open returns NULL and leaves a
 * message in the process-wide open-error slot; every later failure returns
 * false and writes the handle's error string.
 */
#include "kaze_dataset.h"
#include "kaze_fs.h"
#include "kaze_image.h"

#include <dirent.h>
#include <errno.h>
#include <inttypes.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>

#define DS_ERROR_CAP 256
#define DS_IO_BUFFER 8192
#define DS_MAX_FIELD_BYTES (1024u * 1024u)
#define DS_MAX_RECORD_BYTES (4u * 1024u * 1024u)
#define DS_MAX_JSONL_BYTES (64u * 1024u * 1024u)
#define DS_SHUFFLE_MIN_SLOTS 256
#define DS_ARENA_BYTES (64u * 1024u)

/* Message from the most recent failed open (dataset_error(NULL)). */
static char g_open_error[DS_ERROR_CAP];

static void ds_err(char *buf, size_t cap, const char *fmt, ...)
{
    va_list ap;
    if (buf == NULL || cap == 0u) {
        return;
    }
    va_start(ap, fmt);
    (void)vsnprintf(buf, cap, fmt, ap);
    va_end(ap);
}

static const char *ds_strerror(int code)
{
    const char *s = strerror(code);
    return s != NULL ? s : "unknown error";
}

/* ------------------------------------------------------------------------- */
/* PCG32: the deterministic epoch generator                                   */
/* ------------------------------------------------------------------------- */

typedef struct ds_pcg32_t {
    uint64_t state;
    uint64_t inc;
} ds_pcg32_t;

static uint32_t ds_pcg32_next(ds_pcg32_t *r)
{
    uint64_t old = r->state;
    uint32_t xorshifted;
    uint32_t rot;

    r->state = old * UINT64_C(6364136223846793005) + r->inc;
    xorshifted = (uint32_t)(((old >> 18u) ^ old) >> 27u);
    rot = (uint32_t)(old >> 59u);
    return (xorshifted >> rot) | (xorshifted << ((0u - rot) & 31u));
}

static void ds_pcg32_seed(ds_pcg32_t *r, uint64_t seed, uint64_t stream)
{
    r->state = 0u;
    r->inc = (stream << 1u) | 1u;
    (void)ds_pcg32_next(r);
    r->state += seed;
    (void)ds_pcg32_next(r);
}

/* Uniform in [0, bound). bound must be > 0. Rejection removes modulo bias. */
static uint32_t ds_pcg32_below(ds_pcg32_t *r, uint32_t bound)
{
    uint32_t threshold = (uint32_t)(0u - bound) % bound;
    for (;;) {
        uint32_t v = ds_pcg32_next(r);
        if (v >= threshold) {
            return v % bound;
        }
    }
}

/* Small growable byte buffer for one JSON string at a time. The handle owns
 * two: one for member names (key_buf) and one for the field value. */
typedef struct ds_sbuf_t {
    char *data;
    size_t cap;
    size_t len;
} ds_sbuf_t;

/* ------------------------------------------------------------------------- */
/* Handle                                                                     */
/* ------------------------------------------------------------------------- */

typedef struct ds_csv_in_t {
    FILE *fp;
    unsigned char buf[DS_IO_BUFFER];
    size_t len;
    size_t pos;
} ds_csv_in_t;

typedef struct ds_csv_rec_t {
    char *text;
    size_t len;
    size_t cap;
    int32_t nfields;
    int32_t *off;
    int32_t *flen;
    uint8_t *quoted;
    int32_t cap_fields;
} ds_csv_rec_t;

struct kaze_dataset_t {
    kaze_dataset_kind_t kind;
    char *path;
    kaze_arena_t arena;
    kaze_tensor_t *x;
    kaze_tensor_t *y;
    int32_t batch_size;
    int32_t rows_in_batch;
    int64_t records_seen;
    int64_t num_records;
    int32_t label_width;
    uint64_t seed;
    ds_pcg32_t rng;
    char error[DS_ERROR_CAP];
    FILE *fp;

    /* CSV */
    ds_csv_in_t csv_in;
    ds_csv_rec_t csv_rec;
    int32_t ncols;
    int32_t feature_cols;
    int32_t label_col;
    int64_t csv_record_no;
    float *rowbuf;      /* shuffle window: row_cap rows of row_stride floats */
    int32_t row_cap;
    int32_t row_count;
    size_t row_stride;
    float *take_row;    /* one row taken out of the window */

    /* Plan 23: header-named CSV and a train-fit scaler */
    int32_t named;
    int32_t *named_feat_cols;
    int32_t named_label_col;
    char **named_labels;
    int32_t named_label_count;
    float *scaler_mean;
    float *scaler_sd;
    int32_t has_scaler;

    /* token shards */
    int32_t seq;
    int32_t elem_width;
    int32_t big_endian;
    int64_t data_offset;
    int64_t n_tokens;
    int64_t n_windows;
    int64_t next_window;
    int64_t *window_idx;
    int32_t window_cap;
    int32_t window_count;
    unsigned char *tok_scratch;
    size_t tok_scratch_bytes;

    /* JSONL */
    char *linebuf;
    size_t linebuf_len;
    size_t linebuf_cap;
    int32_t *line_off;
    int32_t line_count;
    int32_t line_off_cap;

    /* JSONL -> targets */
    char *label_field;          /* the record member holding the label array */
    ds_sbuf_t jkey;             /* member-name scratch for target parsing */

    /* JSONL -> tokens */
    char *gguf_path;
    char *field;                /* the record member holding the text */
    kaze_arena_t meta_arena;    /* GGUF metadata + tokenizer tables, owned */
    kaze_arena_t tok_arena;     /* tokenizer scratch, reset on every batch */
    kaze_gguf_t *gguf;
    const kaze_tokenizer_t *tok;
    char *field_buf;            /* unescaped field value of the current record */
    size_t field_cap;
    char *key_buf;              /* member name of the current record */
    size_t key_cap;
    int32_t *tokq;              /* packed id stream: tokq[head..len) is unread */
    int32_t tokq_cap;
    int32_t tokq_head;
    int32_t tokq_len;
    bool tokq_eof;              /* the file is exhausted */
    int64_t tok_records;        /* records tokenised since the last reset */

    /* images */
    char *dir_path;
    char **names;
    int32_t name_count;
    int32_t name_cap;
    size_t name_max;
    int32_t *order;
    int32_t order_pos;
    int32_t channels;
    int32_t height;
    int32_t width;
    unsigned char *row_scratch;
    size_t row_scratch_bytes;
    char *pathbuf;
    size_t pathbuf_cap;
};

/* ------------------------------------------------------------------------- */
/* Batch tensor allocation (arena-owned, F32 only)                            */
/* ------------------------------------------------------------------------- */

static bool ds_tensor_f32(kaze_arena_t *arena, int32_t rank, const int64_t *shape,
                          kaze_tensor_t **out, char *err, size_t errcap)
{
    kaze_tensor_t *t;
    int64_t numel = 1;
    int64_t step = 1;
    size_t bytes;
    int32_t i;

    if (rank < 1 || rank > KAZE_TENSOR_MAX_DIMS) {
        ds_err(err, errcap, "tensor rank %" PRId32 " is outside 1..%d", rank,
               KAZE_TENSOR_MAX_DIMS);
        return false;
    }
    for (i = 0; i < rank; i++) {
        if (shape[i] < 0) {
            ds_err(err, errcap, "negative tensor dimension");
            return false;
        }
        if (shape[i] != 0 && numel > INT64_MAX / shape[i]) {
            ds_err(err, errcap, "tensor dimensions overflow");
            return false;
        }
        numel *= shape[i];
    }
    if ((uint64_t)numel > (uint64_t)(SIZE_MAX / sizeof(float))) {
        ds_err(err, errcap, "tensor is too large for this address space");
        return false;
    }
    bytes = (size_t)numel * sizeof(float);

    t = (kaze_tensor_t *)kmalloc(arena, sizeof *t);
    if (t == NULL) {
        ds_err(err, errcap, "batch tensor header did not fit the arena");
        return false;
    }
    memset(t, 0, sizeof *t);
    t->dtype = KAZE_DTYPE_F32;
    t->rank = rank;
    for (i = rank - 1; i >= 0; i--) {
        t->shape[i] = shape[i];
        t->strides[i] = step;
        step *= shape[i];
    }
    t->nbytes = bytes;
    t->flags = KAZE_TENSOR_FLAG_ARENA;
    if (bytes > 0u) {
        t->data = kmalloc(arena, bytes);
        if (t->data == NULL) {
            ds_err(err, errcap, "batch tensor data did not fit the arena");
            return false;
        }
        /* Deterministic contents for any row a short final batch leaves unwritten. */
        memset(t->data, 0, bytes);
    }
    *out = t;
    return true;
}

/* Trim a [batch, ...] tensor to the rows a short final batch actually filled. */
static void ds_tensor_trim_rows(kaze_tensor_t *t, int32_t rows)
{
    int64_t numel;
    int64_t step = 1;
    int32_t i;

    if (t == NULL || t->rank < 1) {
        return;
    }
    t->shape[0] = rows;
    numel = rows;
    for (i = 1; i < t->rank; i++) {
        numel *= t->shape[i];
    }
    t->nbytes = (size_t)numel * sizeof(float);
    for (i = t->rank - 1; i >= 0; i--) {
        t->strides[i] = step;
        step *= t->shape[i];
    }
}

/* ------------------------------------------------------------------------- */
/* CSV: buf/er, record buffer, streaming parser                               */
/* ------------------------------------------------------------------------- */

static void ds_csv_in_init(ds_csv_in_t *in, FILE *fp)
{
    in->fp = fp;
    in->len = 0;
    in->pos = 0;
}

static int ds_csv_in_get(ds_csv_in_t *in)
{
    if (in->pos == in->len) {
        size_t n = fread(in->buf, 1, sizeof in->buf, in->fp);
        if (n == 0u) {
            return -1;
        }
        in->len = n;
        in->pos = 0;
    }
    return (int)in->buf[in->pos++];
}

static bool ds_rec_grow_text(ds_csv_rec_t *rec, size_t need)
{
    size_t cap = rec->cap == 0u ? 256u : rec->cap;
    char *p;

    if (need > DS_MAX_RECORD_BYTES) {
        return false;
    }
    while (cap < need) {
        if (cap > DS_MAX_RECORD_BYTES / 2u) {
            cap = DS_MAX_RECORD_BYTES;
            break;
        }
        cap *= 2u;
    }
    if (cap < need) {
        return false;
    }
    p = (char *)realloc(rec->text, cap);
    if (p == NULL) {
        return false;
    }
    rec->text = p;
    rec->cap = cap;
    return true;
}

static bool ds_rec_grow_fields(ds_csv_rec_t *rec, int32_t need)
{
    int32_t cap = rec->cap_fields == 0 ? 16 : rec->cap_fields;
    int32_t *off;
    int32_t *flen;
    uint8_t *quoted;

    if (need > 65536) {
        return false;
    }
    while (cap < need) {
        cap *= 2;
    }
    off = (int32_t *)realloc(rec->off, (size_t)cap * sizeof *off);
    if (off == NULL) {
        return false;
    }
    rec->off = off;
    flen = (int32_t *)realloc(rec->flen, (size_t)cap * sizeof *flen);
    if (flen == NULL) {
        return false;
    }
    rec->flen = flen;
    quoted = (uint8_t *)realloc(rec->quoted, (size_t)cap * sizeof *quoted);
    if (quoted == NULL) {
        return false;
    }
    rec->quoted = quoted;
    rec->cap_fields = cap;
    return true;
}

static void ds_rec_free(ds_csv_rec_t *rec)
{
    free(rec->text);
    free(rec->off);
    free(rec->flen);
    free(rec->quoted);
    memset(rec, 0, sizeof *rec);
}

static void ds_rec_clear(ds_csv_rec_t *rec)
{
    rec->len = 0;
    rec->nfields = 0;
}

static bool ds_rec_putc(ds_csv_rec_t *rec, int ch)
{
    if (rec->len + 2u > DS_MAX_RECORD_BYTES) {
        return false;
    }
    if (rec->len + 2u > rec->cap && !ds_rec_grow_text(rec, rec->len + 2u)) {
        return false;
    }
    rec->text[rec->len++] = (char)ch;
    return true;
}

static bool ds_rec_add_field(ds_csv_rec_t *rec, size_t start, bool quoted)
{
    int32_t index = rec->nfields;
    size_t len = rec->len - start;

    if (index >= rec->cap_fields && !ds_rec_grow_fields(rec, index + 1)) {
        return false;
    }
    if (rec->len + 1u > rec->cap && !ds_rec_grow_text(rec, rec->len + 1u)) {
        return false;
    }
    rec->quoted[index] = quoted ? 1u : 0u;
    if (!quoted) {
        char *p = rec->text + start;
        while (len > 0u && (p[0] == ' ' || p[0] == '\t')) {
            p++;
            start++;
            len--;
        }
        while (len > 0u && (p[len - 1u] == ' ' || p[len - 1u] == '\t')) {
            len--;
        }
    }
    rec->off[index] = (int32_t)start;
    rec->flen[index] = (int32_t)len;
    rec->text[rec->len++] = '\0';
    rec->nfields = index + 1;
    return true;
}

/* 1 = one record, 0 = clean EOF before a record, -1 = parse error. */
static int ds_csv_read_record(ds_csv_in_t *in, ds_csv_rec_t *rec, char *err,
                              size_t errcap)
{
    int c;

    ds_rec_clear(rec);
    c = ds_csv_in_get(in);
    if (c < 0) {
        return 0;
    }
    for (;;) {
        size_t start = rec->len;
        bool quoted = false;
        bool closed = false;

        if (c == '"') {
            quoted = true;
            c = ds_csv_in_get(in);
            for (;;) {
                if (c < 0) {
                    break;
                }
                if (c == '"') {
                    int next = ds_csv_in_get(in);
                    if (next == '"') {
                        if (!ds_rec_putc(rec, '"')) {
                            goto too_long;
                        }
                        c = ds_csv_in_get(in);
                        continue;
                    }
                    c = next;
                    closed = true;
                    break;
                }
                if (c == '\r') {
                    int next = ds_csv_in_get(in);
                    if (next == '\n') {
                        if (!ds_rec_putc(rec, '\n')) {
                            goto too_long;
                        }
                        c = ds_csv_in_get(in);
                        continue;
                    }
                    if (!ds_rec_putc(rec, '\r')) {
                        goto too_long;
                    }
                    c = next;
                    continue;
                }
                if (!ds_rec_putc(rec, c)) {
                    goto too_long;
                }
                c = ds_csv_in_get(in);
            }
        } else {
            while (c >= 0 && c != ',' && c != '\n') {
                if (c == '\r') {
                    int next = ds_csv_in_get(in);
                    if (next == '\n') {
                        c = '\n';
                        break;
                    }
                    c = next;
                    continue;
                }
                if (!ds_rec_putc(rec, c)) {
                    goto too_long;
                }
                c = ds_csv_in_get(in);
            }
        }

        if (!ds_rec_add_field(rec, start, quoted)) {
            goto too_long;
        }
        if (closed) {
            while (c == ' ' || c == '\t') {
                c = ds_csv_in_get(in);
            }
            if (c == '\r') {
                int next = ds_csv_in_get(in);
                if (next < 0 || next == '\n') {
                    return 1;
                }
                c = next;
            }
        }
        if (c == ',') {
            c = ds_csv_in_get(in);
            continue;
        }
        if (c == '\n' || c < 0) {
            return 1;
        }
        ds_err(err, errcap, "csv: junk after a closing quote");
        return -1;

too_long:
        ds_err(err, errcap, "csv: record exceeds the 4 MiB parser limit");
        return -1;
    }
}

/* ------------------------------------------------------------------------- */
/* CSV: value parsing                                                         */
/* ------------------------------------------------------------------------- */

static bool ds_ci_eq_n(const char *s, size_t len, const char *lit)
{
    size_t i;

    if (strlen(lit) != len) {
        return false;
    }
    for (i = 0u; i < len; i++) {
        char a = s[i];
        char b = lit[i];
        if (a >= 'A' && a <= 'Z') {
            a = (char)(a - 'A' + 'a');
        }
        if (a != b) {
            return false;
        }
    }
    return true;
}

static bool ds_csv_is_missing(const char *s, size_t len)
{
    if (len == 0u) {
        return true;
    }
    if (len > 4u) {
        return false;
    }
    return ds_ci_eq_n(s, len, "na") || ds_ci_eq_n(s, len, "nan") ||
           ds_ci_eq_n(s, len, "null") || ds_ci_eq_n(s, len, "-") ||
           ds_ci_eq_n(s, len, "n/a");
}

static float ds_csv_float(const char *s, size_t len)
{
    char *end = NULL;
    double v;

    if (len == 0u || ds_csv_is_missing(s, len)) {
        return (float)NAN;
    }
    errno = 0;
    v = strtod(s, &end);
    if (end == s) {
        return (float)NAN;
    }
    while (*end == ' ' || *end == '\t' || *end == '\r' || *end == '\n') {
        end++;
    }
    if (*end != '\0') {
        return (float)NAN;
    }
    return (float)v;
}

static bool ds_csv_class(const char *s, size_t len, int64_t *out, char *err,
                         size_t errcap)
{
    char *end = NULL;
    double v;

    if (len == 0u || ds_csv_is_missing(s, len)) {
        ds_err(err, errcap, "csv: missing class label in the last column");
        return false;
    }
    errno = 0;
    v = strtod(s, &end);
    if (end == s) {
        ds_err(err, errcap, "csv: class label \"%s\" is not a number", s);
        return false;
    }
    while (*end == ' ' || *end == '\t' || *end == '\r' || *end == '\n') {
        end++;
    }
    if (*end != '\0') {
        ds_err(err, errcap, "csv: class label \"%s\" is not a number", s);
        return false;
    }
    if (v < 0.0 || v > 1.0e9 || floor(v) != v) {
        ds_err(err, errcap, "csv: class label \"%s\" is not a non-negative integer",
               s);
        return false;
    }
    *out = (int64_t)v;
    return true;
}

/* ------------------------------------------------------------------------- */
/* CSV: handle operations                                                     */
/* ------------------------------------------------------------------------- */

static int ds_csv_next_record(kaze_dataset_t *d)
{
    for (;;) {
        int r = ds_csv_read_record(&d->csv_in, &d->csv_rec, d->error,
                                   sizeof d->error);
        if (r != 1) {
            return r;
        }
        d->csv_record_no++;
        if (d->csv_rec.nfields == 1 && d->csv_rec.flen[0] == 0 &&
            d->csv_rec.quoted[0] == 0u) {
            continue; /* blank line */
        }
        return 1;
    }
}

/* Rewind to the first data record (the header is the first record of the file). */
static bool ds_csv_rewind(kaze_dataset_t *d)
{
    int r;

    if (fseek(d->fp, 0L, SEEK_SET) != 0) {
        ds_err(d->error, sizeof d->error, "csv: cannot seek to the start of %s: %s",
               d->path, ds_strerror(errno));
        return false;
    }
    ds_csv_in_init(&d->csv_in, d->fp);
    d->csv_record_no = 0;
    r = ds_csv_next_record(d);
    if (r == 0) {
        ds_err(d->error, sizeof d->error, "csv: %s is empty", d->path);
        return false;
    }
    if (r < 0) {
        return false;
    }
    return true;
}

/* Read the next record into one shuffle-window row. 1 = row, 0 = EOF, -1 = error. */
static int ds_csv_read_row(kaze_dataset_t *d, float *row)
{
    int r = ds_csv_next_record(d);
    int32_t i;

    if (r != 1) {
        return r;
    }
    if (d->csv_rec.nfields != d->ncols) {
        ds_err(d->error, sizeof d->error,
               "csv: record %" PRId64 " has %" PRId32 " fields, the header has %" PRId32,
               d->csv_record_no, d->csv_rec.nfields, d->ncols);
        return -1;
    }
    if (d->named != 0) {
        for (i = 0; i < d->feature_cols; i++) {
            int32_t col = d->named_feat_cols[i];
            float v = ds_csv_float(d->csv_rec.text + d->csv_rec.off[col],
                                   (size_t)d->csv_rec.flen[col]);
            if (d->has_scaler != 0 && isfinite(v)) {
                v = (float)(((double)v - (double)d->scaler_mean[i]) /
                            (double)d->scaler_sd[i]);
            }
            row[i] = v;
        }
        if (d->named_label_count > 0) {
            const char *s = d->csv_rec.text + d->csv_rec.off[d->named_label_col];
            size_t len = (size_t)d->csv_rec.flen[d->named_label_col];
            int32_t k;
            for (k = 0; k < d->named_label_count; k++) {
                if (strlen(d->named_labels[k]) == len &&
                    memcmp(d->named_labels[k], s, len) == 0) {
                    row[d->feature_cols] = (float)k;
                    return 1;
                }
            }
            ds_err(d->error, sizeof d->error,
                   "csv: record %" PRId64 " has unknown class \"%.*s\" (expected one of the %" PRId32 " label_names)",
                   d->csv_record_no, (int)len, s, d->named_label_count);
            return -1;
        } else {
            int64_t cls = 0;
            if (!ds_csv_class(d->csv_rec.text + d->csv_rec.off[d->named_label_col],
                              (size_t)d->csv_rec.flen[d->named_label_col], &cls,
                              d->error, sizeof d->error)) {
                return -1;
            }
            if (cls >= (int64_t)d->label_width) {
                ds_err(d->error, sizeof d->error,
                       "csv: class %" PRId64 " exceeds the %" PRId32 " classes found when opening",
                       cls, d->label_width);
                return -1;
            }
            row[d->feature_cols] = (float)cls;
        }
        return 1;
    }
    for (i = 0; i < d->feature_cols; i++) {
        float v = ds_csv_float(d->csv_rec.text + d->csv_rec.off[i],
                               (size_t)d->csv_rec.flen[i]);
        if (d->has_scaler != 0 && isfinite(v)) {
            v = (float)(((double)v - (double)d->scaler_mean[i]) /
                        (double)d->scaler_sd[i]);
        }
        row[i] = v;
    }
    if (d->label_col >= 0) {
        int32_t k = 0;
        while (k < d->label_width) {
            int32_t col = d->label_col + k;
            row[d->feature_cols + k] =
                ds_csv_float(d->csv_rec.text + d->csv_rec.off[col],
                             (size_t)d->csv_rec.flen[col]);
            k += 1;
        }
    } else {
        int32_t k = d->ncols - 1;
        int64_t cls = 0;
        if (!ds_csv_class(d->csv_rec.text + d->csv_rec.off[k],
                          (size_t)d->csv_rec.flen[k], &cls, d->error,
                          sizeof d->error)) {
            return -1;
        }
        if (cls >= (int64_t)d->label_width) {
            ds_err(d->error, sizeof d->error,
                   "csv: class %" PRId64 " exceeds the %" PRId32 " classes found when opening",
                   cls, d->label_width);
            return -1;
        }
        row[d->feature_cols] = (float)cls;
    }
    return 1;
}

/* Prime the shuffle window from the stream. */
static bool ds_csv_prime(kaze_dataset_t *d)
{
    while (d->row_count < d->row_cap) {
        int r = ds_csv_read_row(d, d->rowbuf + (size_t)d->row_count * d->row_stride);
        if (r < 0) {
            return false;
        }
        if (r == 0) {
            break;
        }
        d->row_count++;
    }
    return true;
}

/* Take one row out of the shuffle window and refill that slot from the stream.
 * 1 = row written to out, 0 = the window (and the stream) is empty, -1 = error. */
static int ds_csv_take(kaze_dataset_t *d, float *out)
{
    uint32_t slot;
    size_t stride = d->row_stride;
    int r;

    if (d->row_count <= 0) {
        return 0;
    }
    slot = ds_pcg32_below(&d->rng, (uint32_t)d->row_count);
    memcpy(out, d->rowbuf + (size_t)slot * stride, stride * sizeof(float));
    r = ds_csv_read_row(d, d->rowbuf + (size_t)slot * stride);
    if (r < 0) {
        return -1;
    }
    if (r == 0) {
        d->row_count--;
        if ((int32_t)slot != d->row_count) {
            memcpy(d->rowbuf + (size_t)slot * stride,
                   d->rowbuf + (size_t)d->row_count * stride, stride * sizeof(float));
        }
    }
    return 1;
}

static bool ds_csv_next_batch(kaze_dataset_t *d)
{
    int64_t shape[2];
    int32_t rows = 0;

    kaze_arena_reset(&d->arena);
    d->x = NULL;
    d->y = NULL;
    d->rows_in_batch = 0;

    shape[0] = d->batch_size;
    shape[1] = d->feature_cols;
    if (!ds_tensor_f32(&d->arena, 2, shape, &d->x, d->error, sizeof d->error)) {
        return false;
    }
    shape[1] = d->label_width;
    if (!ds_tensor_f32(&d->arena, 2, shape, &d->y, d->error, sizeof d->error)) {
        return false;
    }

    while (rows < d->batch_size) {
        int r = ds_csv_take(d, d->take_row);
        float *xrow;
        if (r < 0) {
            return false;
        }
        if (r == 0) {
            break;
        }
        xrow = (float *)d->x->data + (size_t)rows * (size_t)d->feature_cols;
        memcpy(xrow, d->take_row, (size_t)d->feature_cols * sizeof(float));
        if (d->label_col >= 0) {
            float *yrow = (float *)d->y->data +
                          (size_t)rows * (size_t)d->label_width;
            memcpy(yrow, d->take_row + d->feature_cols,
                   (size_t)d->label_width * sizeof(float));
        } else {
            float *yrow = (float *)d->y->data +
                          (size_t)rows * (size_t)d->label_width;
            int32_t cls = (int32_t)d->take_row[d->feature_cols];
            memset(yrow, 0, (size_t)d->label_width * sizeof(float));
            yrow[cls] = 1.0f;
        }
        rows++;
    }

    d->records_seen += rows;
    d->rows_in_batch = rows;
    if (rows == 0) {
        d->x = NULL;
        d->y = NULL;
        return false;
    }
    ds_tensor_trim_rows(d->x, rows);
    ds_tensor_trim_rows(d->y, rows);
    return true;
}

/* ------------------------------------------------------------------------- */
/* Token shards                                                               */
/* ------------------------------------------------------------------------- */

static bool ds_ci_suffix(const char *path, const char *suffix)
{
    size_t n = strlen(path);
    size_t m = strlen(suffix);
    size_t i;

    if (n < m) {
        return false;
    }
    for (i = 0u; i < m; i++) {
        char a = path[n - m + i];
        char b = suffix[i];
        if (a >= 'A' && a <= 'Z') {
            a = (char)(a - 'A' + 'a');
        }
        if (a != b) {
            return false;
        }
    }
    return true;
}

static uint32_t ds_npy_u32(const unsigned char *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

/* Parse a numpy .npy header. Returns false when the file is not a plain
 * little-/big-endian unsigned integer array. */
static bool ds_npy_header(FILE *fp, int64_t file_size, int32_t *width,
                          int32_t *big_endian, int64_t *data_offset,
                          int64_t *count, char *err, size_t errcap)
{
    unsigned char head[12];
    unsigned char *text = NULL;
    uint32_t header_len;
    int64_t prefix;
    size_t got;
    const char *descr;
    const char *quote;
    const char *shape;
    int64_t n = 1;
    bool have_shape = false;

    if (fseek(fp, 0L, SEEK_SET) != 0) {
        return false;
    }
    got = fread(head, 1, sizeof head, fp);
    if (got < 10u || head[0] != 0x93u || head[1] != 'N' || head[2] != 'U' ||
        head[3] != 'M' || head[4] != 'P' || head[5] != 'Y') {
        ds_err(err, errcap, "not a numpy .npy file");
        return false;
    }
    if (head[6] == 1u) {
        header_len = (uint32_t)head[8] | ((uint32_t)head[9] << 8);
        prefix = 10;
    } else {
        if (got < 12u) {
            ds_err(err, errcap, "truncated .npy header");
            return false;
        }
        header_len = ds_npy_u32(head + 8);
        prefix = 12;
    }
    if ((int64_t)header_len > file_size - prefix) {
        ds_err(err, errcap, "truncated .npy header");
        return false;
    }
    text = (unsigned char *)malloc((size_t)header_len + 1u);
    if (text == NULL) {
        ds_err(err, errcap, "cannot allocate the .npy header");
        return false;
    }
    if (fseek(fp, (long)prefix, SEEK_SET) != 0 ||
        fread(text, 1, header_len, fp) != (size_t)header_len) {
        free(text);
        ds_err(err, errcap, "cannot read the .npy header");
        return false;
    }
    text[header_len] = '\0';

    descr = strstr((const char *)text, "descr");
    if (descr == NULL) {
        free(text);
        ds_err(err, errcap, "npy: missing dtype descriptor");
        return false;
    }
    quote = strchr(descr, ':');
    if (quote == NULL) {
        free(text);
        ds_err(err, errcap, "npy: malformed dtype descriptor");
        return false;
    }
    quote++;
    while (*quote == ' ' || *quote == '\t') {
        quote++;
    }
    if (*quote != '\'' && *quote != '"') {
        free(text);
        ds_err(err, errcap, "npy: missing dtype descriptor");
        return false;
    }
    {
        char close = quote[0];
        const char *end = strchr(quote + 1, close);
        const char *d;
        if (end == NULL || (size_t)(end - quote) < 4) {
            free(text);
            ds_err(err, errcap, "npy: malformed dtype descriptor");
            return false;
        }
        d = quote + 1;
        *big_endian = 0;
        if (d[0] == '>') {
            *big_endian = 1;
            d++;
        } else if (d[0] == '<' || d[0] == '|' || d[0] == '=') {
            d++;
        }
        if (d[0] != 'u') {
            free(text);
            ds_err(err, errcap, "npy: token shards must be unsigned integers");
            return false;
        }
        if (d[1] == '2') {
            *width = 2;
        } else if (d[1] == '4') {
            *width = 4;
        } else {
            free(text);
            ds_err(err, errcap, "npy: only 2- or 4-byte token dtypes are supported");
            return false;
        }
    }

    {
        const char *fortran = strstr((const char *)text, "fortran_order");
        if (fortran != NULL) {
            const char *t = strstr(fortran, "True");
            const char *f = strstr(fortran, "False");
            if (t != NULL && (f == NULL || t < f)) {
                free(text);
                ds_err(err, errcap, "npy: Fortran-order arrays are not supported");
                return false;
            }
        }
    }

    shape = strstr((const char *)text, "shape");
    if (shape != NULL) {
        const char *p = strchr(shape, '(');
        if (p != NULL) {
            p++;
            have_shape = true;
            for (;;) {
                char *endp = NULL;
                long long v;
                while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') {
                    p++;
                }
                if (*p == ')' || *p == '\0') {
                    break;
                }
                errno = 0;
                v = strtoll(p, &endp, 10);
                if (endp == p || errno != 0 || v < 0) {
                    have_shape = false;
                    break;
                }
                n *= (int64_t)v;
                p = endp;
                while (*p == ' ' || *p == '\t') {
                    p++;
                }
                if (*p == ',') {
                    p++;
                }
            }
        }
    }

    free(text);
    *data_offset = prefix + (int64_t)header_len;
    if (*data_offset > file_size) {
        ds_err(err, errcap, "npy: data offset is past the end of the file");
        return false;
    }
    if (have_shape) {
        *count = n;
        if (*count <= 0 ||
            *count > (file_size - *data_offset) / (int64_t)*width) {
            ds_err(err, errcap, "npy: shape does not fit the file");
            return false;
        }
    } else {
        *count = (file_size - *data_offset) / *width;
    }
    return true;
}

static int32_t ds_token_width_from_name(const char *path)
{
    if (ds_ci_suffix(path, ".u16") || ds_ci_suffix(path, ".i16")) {
        return 2;
    }
    if (ds_ci_suffix(path, ".u32") || ds_ci_suffix(path, ".i32")) {
        return 4;
    }
    return 0;
}

static int32_t ds_token_detect_width(FILE *fp, int64_t size, char *err,
                                     size_t errcap)
{
    unsigned char sample[16384];
    size_t n;
    size_t i;

    if (size % 2 != 0) {
        ds_err(err, errcap, "token shard size is not a whole number of tokens");
        return 0;
    }
    if (size % 4 == 0 && size >= 4) {
        if (fseek(fp, 0L, SEEK_SET) != 0) {
            ds_err(err, errcap, "cannot seek in the token shard");
            return 0;
        }
        n = fread(sample, 1, sizeof sample, fp);
        n -= n % 4u;
        for (i = 0u; i < n; i += 4u) {
            uint32_t v = ds_npy_u32(sample + i);
            if (v >= 65536u) {
                return 2; /* a wide word: the shard is uint16 */
            }
        }
        return 4;
    }
    return 2;
}

static uint32_t ds_token_value(const unsigned char *p, int32_t width,
                               int32_t big_endian)
{
    if (width == 2) {
        if (big_endian) {
            return ((uint32_t)p[0] << 8) | (uint32_t)p[1];
        }
        return ((uint32_t)p[1] << 8) | (uint32_t)p[0];
    }
    if (big_endian) {
        return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
               ((uint32_t)p[2] << 8) | (uint32_t)p[3];
    }
    return ((uint32_t)p[3] << 24) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[1] << 8) | (uint32_t)p[0];
}

static bool ds_tokens_read_window(kaze_dataset_t *d, int64_t window,
                                  float *x, float *y)
{
    int64_t offset = d->data_offset + window * ((int64_t)d->seq + 1) * d->elem_width;
    size_t bytes = (size_t)(d->seq + 1) * (size_t)d->elem_width;
    int32_t i;

    if (fseeko(d->fp, (off_t)offset, SEEK_SET) != 0) {
        ds_err(d->error, sizeof d->error, "tokens: cannot seek in %s: %s", d->path,
               ds_strerror(errno));
        return false;
    }
    if (fread(d->tok_scratch, 1, bytes, d->fp) != bytes) {
        ds_err(d->error, sizeof d->error,
               "tokens: short read at window %" PRId64 " of %s", window, d->path);
        return false;
    }
    for (i = 0; i < d->seq; i++) {
        x[i] = (float)ds_token_value(d->tok_scratch + (size_t)i * d->elem_width,
                                     d->elem_width, d->big_endian);
        y[i] = (float)ds_token_value(
            d->tok_scratch + (size_t)(i + 1) * d->elem_width, d->elem_width,
            d->big_endian);
    }
    return true;
}

static void ds_tokens_new_epoch(kaze_dataset_t *d)
{
    int64_t i;
    int64_t cap = d->window_cap;

    ds_pcg32_seed(&d->rng, d->seed, UINT64_C(0x5eed7e4));
    if (cap > d->n_windows) {
        cap = d->n_windows;
    }
    d->window_count = (int32_t)cap;
    for (i = 0; i < cap; i++) {
        d->window_idx[i] = i;
    }
    d->next_window = cap;
    d->records_seen = 0;
}

static bool ds_tokens_next_batch(kaze_dataset_t *d)
{
    int64_t shape[2];
    int32_t rows = 0;

    kaze_arena_reset(&d->arena);
    d->x = NULL;
    d->y = NULL;
    d->rows_in_batch = 0;

    shape[0] = d->batch_size;
    shape[1] = d->seq;
    if (!ds_tensor_f32(&d->arena, 2, shape, &d->x, d->error, sizeof d->error)) {
        return false;
    }
    if (!ds_tensor_f32(&d->arena, 2, shape, &d->y, d->error, sizeof d->error)) {
        return false;
    }

    while (rows < d->batch_size && d->window_count > 0) {
        uint32_t slot = ds_pcg32_below(&d->rng, (uint32_t)d->window_count);
        int64_t window = d->window_idx[slot];
        float *xrow = (float *)d->x->data + (size_t)rows * (size_t)d->seq;
        float *yrow = (float *)d->y->data + (size_t)rows * (size_t)d->seq;

        if (!ds_tokens_read_window(d, window, xrow, yrow)) {
            return false;
        }
        if (d->next_window < d->n_windows) {
            d->window_idx[slot] = d->next_window;
            d->next_window++;
        } else {
            d->window_count--;
            if ((int32_t)slot != d->window_count) {
                d->window_idx[slot] = d->window_idx[d->window_count];
            }
        }
        rows++;
    }

    d->records_seen += rows;
    d->rows_in_batch = rows;
    if (rows == 0) {
        d->x = NULL;
        d->y = NULL;
        return false;
    }
    ds_tensor_trim_rows(d->x, rows);
    ds_tensor_trim_rows(d->y, rows);
    return true;
}

/* ------------------------------------------------------------------------- */
/* JSONL                                                                      */
/* ------------------------------------------------------------------------- */

static bool ds_jsonl_grow(kaze_dataset_t *d, size_t need)
{
    size_t cap = d->linebuf_cap == 0u ? 4096u : d->linebuf_cap;
    char *p;

    if (need > DS_MAX_JSONL_BYTES) {
        return false;
    }
    while (cap < need) {
        if (cap > DS_MAX_JSONL_BYTES / 2u) {
            cap = DS_MAX_JSONL_BYTES;
            break;
        }
        cap *= 2u;
    }
    if (cap < need) {
        return false;
    }
    p = (char *)realloc(d->linebuf, cap);
    if (p == NULL) {
        return false;
    }
    d->linebuf = p;
    d->linebuf_cap = cap;
    return true;
}

/* Read one line into the batch buffer and NUL-terminate it.
 * 1 = line stored at *out, 0 = EOF, -1 = error. */
static int ds_jsonl_read_line(kaze_dataset_t *d, const char **out)
{
    size_t start = d->linebuf_len;
    size_t len = 0u;
    int c;

    for (;;) {
        c = fgetc(d->fp);
        if (c < 0) {
            if (len == 0u && d->linebuf_len == start) {
                return 0; /* EOF exactly at a line boundary */
            }
            break;
        }
        if (c == '\n') {
            break;
        }
        if (d->linebuf_len + 2u > d->linebuf_cap &&
            !ds_jsonl_grow(d, d->linebuf_len + 2u)) {
            ds_err(d->error, sizeof d->error,
                   "jsonl: batch buffer exceeds the 64 MiB limit");
            return -1;
        }
        d->linebuf[d->linebuf_len++] = (char)c;
        len++;
    }
    if (d->linebuf_len + 1u > d->linebuf_cap &&
        !ds_jsonl_grow(d, d->linebuf_len + 1u)) {
        ds_err(d->error, sizeof d->error,
               "jsonl: batch buffer exceeds the 64 MiB limit");
        return -1;
    }
    while (len > 0u && d->linebuf[start + len - 1u] == '\r') {
        len--;
    }
    d->linebuf_len = start + len;
    d->linebuf[d->linebuf_len++] = '\0';
    *out = d->linebuf + start;
    return 1;
}

static bool ds_jsonl_rewind(kaze_dataset_t *d)
{
    if (fseek(d->fp, 0L, SEEK_SET) != 0) {
        ds_err(d->error, sizeof d->error, "jsonl: cannot seek to the start of %s: %s",
               d->path, ds_strerror(errno));
        return false;
    }
    d->linebuf_len = 0u;
    d->line_count = 0;
    d->records_seen = 0;
    return true;
}

static bool ds_jsonl_next_batch(kaze_dataset_t *d)
{
    int32_t n = 0;

    d->linebuf_len = 0u;
    d->line_count = 0;
    d->rows_in_batch = 0;
    d->x = NULL;
    d->y = NULL; /* no tensors: tokenisation stays in Kaze */

    while (n < d->batch_size) {
        const char *line = NULL;
        int r = ds_jsonl_read_line(d, &line);
        if (r < 0) {
            return false;
        }
        if (r == 0) {
            break;
        }
        if (d->line_off == NULL || n >= d->line_off_cap) {
            ds_err(d->error, sizeof d->error, "jsonl: internal offset overflow");
            return false;
        }
        d->line_off[n] = (int32_t)(size_t)(line - d->linebuf);
        n++;
    }
    d->line_count = n;
    d->rows_in_batch = n;
    d->records_seen += n;
    return n > 0;
}

/* ------------------------------------------------------------------------- */
/* JSONL -> token windows                                                     */
/* ------------------------------------------------------------------------- */

static bool ds_sbuf_reserve(ds_sbuf_t *s, size_t need)
{
    size_t cap = s->cap == 0u ? 64u : s->cap;
    char *p;

    if (need > DS_MAX_FIELD_BYTES) {
        return false;
    }
    while (cap < need) {
        if (cap > DS_MAX_FIELD_BYTES / 2u) {
            cap = DS_MAX_FIELD_BYTES;
            break;
        }
        cap *= 2u;
    }
    if (cap < need) {
        return false;
    }
    p = (char *)realloc(s->data, cap);
    if (p == NULL) {
        return false;
    }
    s->data = p;
    s->cap = cap;
    return true;
}

static bool ds_sbuf_putc(ds_sbuf_t *s, char c)
{
    if (s->len + 2u > s->cap && !ds_sbuf_reserve(s, s->len + 2u)) {
        return false;
    }
    s->data[s->len++] = c;
    s->data[s->len] = '\0';
    return true;
}

static bool ds_sbuf_put_utf8(ds_sbuf_t *s, uint32_t cp)
{
    if (cp < 0x80u) {
        return ds_sbuf_putc(s, (char)cp);
    }
    if (cp < 0x800u) {
        return ds_sbuf_putc(s, (char)(0xC0u | (cp >> 6))) &&
               ds_sbuf_putc(s, (char)(0x80u | (cp & 0x3Fu)));
    }
    if (cp < 0x10000u) {
        return ds_sbuf_putc(s, (char)(0xE0u | (cp >> 12))) &&
               ds_sbuf_putc(s, (char)(0x80u | ((cp >> 6) & 0x3Fu))) &&
               ds_sbuf_putc(s, (char)(0x80u | (cp & 0x3Fu)));
    }
    return ds_sbuf_putc(s, (char)(0xF0u | ((cp >> 18) & 0x07u))) &&
           ds_sbuf_putc(s, (char)(0x80u | ((cp >> 12) & 0x3Fu))) &&
           ds_sbuf_putc(s, (char)(0x80u | ((cp >> 6) & 0x3Fu))) &&
           ds_sbuf_putc(s, (char)(0x80u | (cp & 0x3Fu)));
}

static bool ds_json_ws(const char **pp)
{
    const char *p = *pp;

    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') {
        p++;
    }
    *pp = p;
    return true;
}

static int32_t ds_json_hex4(const char *p)
{
    int32_t v = 0;
    int i;

    for (i = 0; i < 4; i++) {
        char c = p[i];
        v <<= 4;
        if (c >= '0' && c <= '9') {
            v |= (int32_t)(c - '0');
        } else if (c >= 'a' && c <= 'f') {
            v |= (int32_t)(c - 'a' + 10);
        } else if (c >= 'A' && c <= 'F') {
            v |= (int32_t)(c - 'A' + 10);
        } else {
            return -1;
        }
    }
    return v;
}

/* Read one JSON string at *pp into buf (buf is reset first). Handles the
 * standard escapes, including \uXXXX and surrogate pairs, so a record written
 * by Python's json.dumps round-trips byte for byte. */
static bool ds_json_read_string(const char **pp, ds_sbuf_t *buf)
{
    const char *p = *pp;

    buf->len = 0u;
    if (buf->data != NULL) {
        buf->data[0] = '\0';
    }
    if (*p != '"') {
        return false;
    }
    p++;
    for (;;) {
        unsigned char c = (unsigned char)*p;

        if (c == '\0') {
            return false; /* unterminated string */
        }
        if (c == '"') {
            p++;
            *pp = p;
            return true;
        }
        if (c != '\\') {
            if (!ds_sbuf_putc(buf, (char)c)) {
                return false;
            }
            p++;
            continue;
        }
        p++;
        switch (*p) {
        case '"':  if (!ds_sbuf_putc(buf, '"')) return false; p++; break;
        case '\\': if (!ds_sbuf_putc(buf, '\\')) return false; p++; break;
        case '/':  if (!ds_sbuf_putc(buf, '/')) return false; p++; break;
        case 'b':  if (!ds_sbuf_putc(buf, '\b')) return false; p++; break;
        case 'f':  if (!ds_sbuf_putc(buf, '\f')) return false; p++; break;
        case 'n':  if (!ds_sbuf_putc(buf, '\n')) return false; p++; break;
        case 'r':  if (!ds_sbuf_putc(buf, '\r')) return false; p++; break;
        case 't':  if (!ds_sbuf_putc(buf, '\t')) return false; p++; break;
        case 'u': {
            int32_t cp = ds_json_hex4(p + 1);
            uint32_t ucp;
            if (cp < 0) {
                return false;
            }
            p += 5;
            ucp = (uint32_t)cp;
            if (ucp >= 0xD800u && ucp <= 0xDBFFu) {
                int32_t lo;
                if (p[0] == '\\' && p[1] == 'u') {
                    lo = ds_json_hex4(p + 2);
                    if (lo >= 0xDC00 && lo <= 0xDFFF) {
                        p += 6;
                        ucp = 0x10000u + ((ucp - 0xD800u) << 10) +
                              ((uint32_t)lo - 0xDC00u);
                    }
                }
            }
            if (!ds_sbuf_put_utf8(buf, ucp)) {
                return false;
            }
            break;
        }
        default:
            return false;
        }
    }
}

/* Skip one JSON value of any type; strings are scanned with escape awareness so
 * a brace inside text cannot close an object. */
static bool ds_json_skip_value(const char **pp)
{
    const char *p = *pp;

    ds_json_ws(&p);
    if (*p == '"') {
        const char *q = p + 1; /* skip the opening quote, then scan to the close */
        for (;;) {
            if (*q == '\0') {
                return false;
            }
            if (*q == '\\') {
                if (q[1] == '\0') {
                    return false;
                }
                q += 2;
                continue;
            }
            if (*q == '"') {
                break;
            }
            q++;
        }
        *pp = q + 1;
        return true;
    }
    if (*p == '{' || *p == '[') {
        char close = *p == '{' ? '}' : ']';
        int depth = 0;
        for (;;) {
            if (*p == '\0') {
                return false;
            }
            if (depth == 0 && *p == close) {
                *pp = p + 1;
                return true;
            }
            if (depth == 0 && *p != '{' && *p != '[' && *p != ',' && *p != ':' &&
                *p != ' ' && *p != '\t' && *p != '\n' && *p != '\r') {
                return false;
            }
            if (*p == '{' || *p == '[') {
                depth++;
                p++;
                continue;
            }
            if (*p == '}' || *p == ']') {
                depth--;
                if (depth < 0) {
                    return false;
                }
                p++;
                if (depth == 0) {
                    /* Back at the member level: the nested value ends here.
                     * Without this the scan would run past the closing brace
                     * and swallow the rest of the record. */
                    *pp = p;
                    return true;
                }
                continue;
            }
            if (*p == '"') {
                const char *q = p;
                if (!ds_json_skip_value(&q)) {
                    return false;
                }
                p = q;
                continue;
            }
            p++;
        }
    }
    /* number / true / false / null */
    {
        const char *start = p;
        while (*p != '\0' && *p != ',' && *p != '}' && *p != ']' && *p != ' ' &&
               *p != '\t' && *p != '\n' && *p != '\r') {
            p++;
        }
        if (p == start) {
            return false;
        }
        *pp = p;
        return true;
    }
}

/* 1 = key found and its string value is in value, 0 = key absent,
 * -1 = the record is not valid JSON, -2 = key present but not a string,
 * -3 = the value or member name is too long for the field buffer. */
static int ds_json_field_string(const char *json, const char *key,
                                ds_sbuf_t *keybuf, ds_sbuf_t *value, char *err,
                                size_t errcap)
{
    const char *p = json;
    size_t key_len = strlen(key);

    ds_json_ws(&p);
    if (*p != '{') {
        ds_err(err, errcap, "record is not a JSON object");
        return -1;
    }
    p++;
    ds_json_ws(&p);
    if (*p == '}') {
        return 0;
    }
    for (;;) {
        bool matches;
        ds_json_ws(&p);
        if (*p != '"') {
            ds_err(err, errcap, "malformed JSON: expected a member name");
            return -1;
        }
        if (!ds_json_read_string(&p, keybuf)) {
            ds_err(err, errcap,
                   "member name is not valid JSON (longer than %u bytes, or a bad escape)",
                   (unsigned)DS_MAX_FIELD_BYTES);
            return -3;
        }
        matches = keybuf->len == key_len && memcmp(keybuf->data, key, key_len) == 0;
        ds_json_ws(&p);
        if (*p != ':') {
            ds_err(err, errcap, "malformed JSON: expected ':' after a member name");
            return -1;
        }
        p++;
        ds_json_ws(&p);
        if (matches) {
            if (*p != '"') {
                char seen[12];
                size_t k = 0u;
                while (k < sizeof seen - 1u && p[k] != '\0' && p[k] != ',' &&
                       p[k] != '}' && p[k] != ']') {
                    seen[k] = p[k];
                    k++;
                }
                seen[k] = '\0';
                ds_err(err, errcap,
                       "field '%s' is not a string in this record (found '%s')", key, seen);
                return -2;
            }
            if (!ds_json_read_string(&p, value)) {
                ds_err(err, errcap,
                       "field '%s' is not a valid JSON string (longer than %u bytes, or a bad escape)",
                       key, (unsigned)DS_MAX_FIELD_BYTES);
                return -3;
            }
            return 1;
        }
        if (!ds_json_skip_value(&p)) {
            ds_err(err, errcap, "malformed JSON: cannot skip the value of a member");
            return -1;
        }
        ds_json_ws(&p);
        if (*p == ',') {
            p++;
            continue;
        }
        if (*p == '}') {
            return 0;
        }
        ds_err(err, errcap, "malformed JSON: expected ',' or '}'");
        return -1;
    }
}

/* 1 = key found and its array of numbers parsed into out, 0 = key absent,
 * -1 = malformed JSON or a non-numeric element, -2 = key present but not an
 * array, -3 = a name/value is too long or the array has more than cap elements. */
static int ds_json_field_numbers(const char *json, const char *key,
                                 ds_sbuf_t *keybuf, float *out, int32_t cap,
                                 int32_t *count, char *err, size_t errcap)
{
    const char *p = json;
    size_t key_len = strlen(key);

    *count = 0;
    ds_json_ws(&p);
    if (*p != '{') {
        ds_err(err, errcap, "record is not a JSON object");
        return -1;
    }
    p++;
    ds_json_ws(&p);
    if (*p == '}') {
        return 0;
    }
    for (;;) {
        bool matches;
        ds_json_ws(&p);
        if (*p != '"') {
            ds_err(err, errcap, "malformed JSON: expected a member name");
            return -1;
        }
        if (!ds_json_read_string(&p, keybuf)) {
            ds_err(err, errcap,
                   "member name is not valid JSON (longer than %u bytes, or a bad escape)",
                   (unsigned)DS_MAX_FIELD_BYTES);
            return -3;
        }
        matches = keybuf->len == key_len && memcmp(keybuf->data, key, key_len) == 0;
        ds_json_ws(&p);
        if (*p != ':') {
            ds_err(err, errcap, "malformed JSON: expected ':' after a member name");
            return -1;
        }
        p++;
        ds_json_ws(&p);
        if (matches) {
            int32_t n = 0;
            if (*p != '[') {
                ds_err(err, errcap, "field '%s' is not an array of numbers", key);
                return -2;
            }
            p++;
            ds_json_ws(&p);
            if (*p == ']') {
                return 1;
            }
            for (;;) {
                char *end = NULL;
                double v;
                ds_json_ws(&p);
                v = strtod(p, &end);
                if (end == p) {
                    ds_err(err, errcap,
                           "field '%s' contains a non-numeric array element", key);
                    return -1;
                }
                if (n >= cap) {
                    ds_err(err, errcap,
                           "field '%s' has more than %" PRId32 " values", key, cap);
                    return -3;
                }
                out[n++] = (float)v;
                p = end;
                ds_json_ws(&p);
                if (*p == ',') {
                    p++;
                    continue;
                }
                if (*p == ']') {
                    p++;
                    break;
                }
                ds_err(err, errcap,
                       "malformed array in field '%s': expected ',' or ']'", key);
                return -1;
            }
            *count = n;
            return 1;
        }
        if (!ds_json_skip_value(&p)) {
            ds_err(err, errcap, "malformed JSON: cannot skip the value of a member");
            return -1;
        }
        ds_json_ws(&p);
        if (*p == ',') {
            p++;
            continue;
        }
        if (*p == '}') {
            return 0;
        }
        ds_err(err, errcap, "malformed JSON: expected ',' or '}'");
        return -1;
    }
}

/* One batch of [B,F] features and [B,L] numeric targets from a JSONL file.
 * Every record must carry both arrays with exactly the lengths the first
 * record established. */
static bool ds_jsonl_targets_next_batch(kaze_dataset_t *d)
{
    int64_t shape[2];
    int32_t rows = 0;

    kaze_arena_reset(&d->arena);
    d->x = NULL;
    d->y = NULL;
    d->rows_in_batch = 0;
    shape[0] = d->batch_size;
    shape[1] = d->feature_cols;
    if (!ds_tensor_f32(&d->arena, 2, shape, &d->x, d->error, sizeof d->error)) {
        return false;
    }
    shape[1] = d->label_width;
    if (!ds_tensor_f32(&d->arena, 2, shape, &d->y, d->error, sizeof d->error)) {
        return false;
    }
    d->linebuf_len = 0u;
    while (rows < d->batch_size) {
        const char *line = NULL;
        float *xrow = (float *)d->x->data +
                      (size_t)rows * (size_t)d->feature_cols;
        float *yrow = (float *)d->y->data +
                      (size_t)rows * (size_t)d->label_width;
        int32_t nf = 0, nl = 0;
        int r = ds_jsonl_read_line(d, &line);
        int fr, lr;
        if (r < 0) {
            return false;
        }
        if (r == 0) {
            break;
        }
        fr = ds_json_field_numbers(line, d->field, &d->jkey, xrow,
                                   d->feature_cols, &nf, d->error,
                                   sizeof d->error);
        if (fr != 1 || nf != d->feature_cols) {
            if (fr == 1 || fr == 0) {
                ds_err(d->error, sizeof d->error,
                       "jsonl targets: record %" PRId64
                       " does not carry %" PRId32 " feature values in '%s'",
                       d->records_seen + rows, d->feature_cols, d->field);
            }
            return false;
        }
        lr = ds_json_field_numbers(line, d->label_field, &d->jkey, yrow,
                                   d->label_width, &nl, d->error,
                                   sizeof d->error);
        if (lr != 1 || nl != d->label_width) {
            if (lr == 1 || lr == 0) {
                ds_err(d->error, sizeof d->error,
                       "jsonl targets: record %" PRId64
                       " does not carry %" PRId32 " target values in '%s'",
                       d->records_seen + rows, d->label_width, d->label_field);
            }
            return false;
        }
        rows++;
    }
    d->records_seen += rows;
    d->rows_in_batch = rows;
    if (rows == 0) {
        d->x = NULL;
        d->y = NULL;
        return false;
    }
    ds_tensor_trim_rows(d->x, rows);
    ds_tensor_trim_rows(d->y, rows);
    return true;
}

static bool ds_jtok_reserve(kaze_dataset_t *d, int32_t need)
{
    int32_t cap = d->tokq_cap == 0 ? 16 : d->tokq_cap;
    int32_t *q;

    if (need < 0 || need > INT32_MAX / 2) {
        ds_err(d->error, sizeof d->error, "jsonl_tokens: token queue would overflow");
        return false;
    }
    if (need <= cap) {
        return true;
    }
    while (cap < need) {
        cap = cap > INT32_MAX / 2 ? INT32_MAX : cap * 2;
    }
    q = (int32_t *)realloc(d->tokq, (size_t)cap * sizeof *q);
    if (q == NULL) {
        ds_err(d->error, sizeof d->error,
               "jsonl_tokens: cannot grow the token queue to %" PRId32 " ids", cap);
        return false;
    }
    d->tokq = q;
    d->tokq_cap = cap;
    return true;
}

/* Drop the consumed prefix so the queue stays O(seq + one record). */
static void ds_jtok_compact(kaze_dataset_t *d)
{
    int32_t live = d->tokq_len - d->tokq_head;

    if (d->tokq_head == 0) {
        return;
    }
    if (live > 0 && d->tokq_head != live) {
        memmove(d->tokq, d->tokq + d->tokq_head, (size_t)live * sizeof(int32_t));
    }
    d->tokq_len = live;
    d->tokq_head = 0;
}

/* Read one record, pull the text field out of it and append its ids to the
 * queue. false = a real error (the message is in d->error). A record whose
 * field is empty contributes nothing and is not an error. */
static bool ds_jtok_read_record(kaze_dataset_t *d)
{
    const char *line = NULL;
    ds_sbuf_t keybuf;
    ds_sbuf_t value;
    int r;
    size_t need = 0;
    int32_t room;

    d->linebuf_len = 0u; /* keep the line buffer at one record's size */
    d->line_count = 0;
    r = ds_jsonl_read_line(d, &line);
    if (r < 0) {
        return false;
    }
    if (r == 0) {
        d->tokq_eof = true;
        return true;
    }
    if (line[0] == '\0') {
        /* A blank line is not a record: skip it rather than fail the epoch. */
        return true;
    }
    keybuf.data = d->key_buf;
    keybuf.cap = d->key_cap;
    keybuf.len = 0u;
    value.data = d->field_buf;
    value.cap = d->field_cap;
    value.len = 0u;
    r = ds_json_field_string(line, d->field, &keybuf, &value, d->error,
                             sizeof d->error);
    d->key_buf = keybuf.data;
    d->key_cap = keybuf.cap;
    d->field_buf = value.data;
    d->field_cap = value.cap;
    if (r == 0) {
        ds_err(d->error, sizeof d->error,
               "jsonl_tokens: record %" PRId64 " has no '%s' field",
               d->tok_records + 1, d->field);
        return false;
    }
    if (r < 0) {
        char detail[DS_ERROR_CAP];
        memcpy(detail, d->error, sizeof detail);
        ds_err(d->error, sizeof d->error, "jsonl_tokens: record %" PRId64 ": %s",
               d->tok_records + 1, detail);
        return false;
    }
    d->tok_records++;
    if (value.len == 0u) {
        return true;
    }
    /* Every byte yields at least one id, so value.len is a hard upper bound on
     * this record's token count: reserve once and tokenise straight into the
     * queue instead of copying through a second buffer. */
    if (value.len > (size_t)INT32_MAX ||
        !ds_jtok_reserve(d, d->tokq_len + (int32_t)value.len)) {
        ds_err(d->error, sizeof d->error,
               "jsonl_tokens: record %" PRId64 " needs %zu ids, which does not fit the queue",
               d->tok_records, value.len);
        return false;
    }
    room = d->tokq_cap - d->tokq_len;
    if (!kaze_tokenizer_encode(&d->tok_arena, d->tok, value.data,
                               d->tokq + d->tokq_len, (size_t)room, &need)) {
        if (need > (size_t)room) {
            if (!ds_jtok_reserve(d, d->tokq_len + (int32_t)need)) {
                return false;
            }
            room = d->tokq_cap - d->tokq_len;
            if (!kaze_tokenizer_encode(&d->tok_arena, d->tok, value.data,
                                       d->tokq + d->tokq_len, (size_t)room, &need)) {
                ds_err(d->error, sizeof d->error,
                       "jsonl_tokens: record %" PRId64 " did not tokenise into %zu ids",
                       d->tok_records, need);
                return false;
            }
        } else {
            ds_err(d->error, sizeof d->error,
                   "jsonl_tokens: record %" PRId64 " did not tokenise", d->tok_records);
            return false;
        }
    }
    d->tokq_len += (int32_t)need;
    return true;
}

/* Make sure at least seq+1 ids are queued (or the stream is exhausted). */
static bool ds_jtok_fill(kaze_dataset_t *d)
{
    while (!d->tokq_eof && d->tokq_len - d->tokq_head < d->seq + 1) {
        if (!ds_jtok_read_record(d)) {
            return false;
        }
    }
    return true;
}

static bool ds_jtok_next_batch(kaze_dataset_t *d)
{
    int64_t shape[2];
    int32_t rows = 0;

    kaze_arena_reset(&d->arena);
    kaze_arena_reset(&d->tok_arena);
    d->x = NULL;
    d->y = NULL;
    d->rows_in_batch = 0;

    shape[0] = d->batch_size;
    shape[1] = d->seq;
    if (!ds_tensor_f32(&d->arena, 2, shape, &d->x, d->error, sizeof d->error)) {
        return false;
    }
    if (!ds_tensor_f32(&d->arena, 2, shape, &d->y, d->error, sizeof d->error)) {
        return false;
    }

    while (rows < d->batch_size) {
        int32_t i;
        float *xrow;
        float *yrow;

        if (!ds_jtok_fill(d)) {
            return false;
        }
        if (d->tokq_len - d->tokq_head < d->seq + 1) {
            break; /* the trailing partial window is dropped, as in a shard */
        }
        xrow = (float *)d->x->data + (size_t)rows * (size_t)d->seq;
        yrow = (float *)d->y->data + (size_t)rows * (size_t)d->seq;
        for (i = 0; i < d->seq; i++) {
            xrow[i] = (float)d->tokq[d->tokq_head + i];
            yrow[i] = (float)d->tokq[d->tokq_head + i + 1];
        }
        d->tokq_head += d->seq + 1;
        rows++;
        ds_jtok_compact(d);
    }

    d->records_seen += rows;
    d->rows_in_batch = rows;
    if (rows == 0) {
        d->x = NULL;
        d->y = NULL;
        return false;
    }
    ds_tensor_trim_rows(d->x, rows);
    ds_tensor_trim_rows(d->y, rows);
    return true;
}

static bool ds_jtok_rewind(kaze_dataset_t *d)
{
    if (!ds_jsonl_rewind(d)) {
        return false;
    }
    d->tokq_head = 0;
    d->tokq_len = 0;
    d->tokq_eof = false;
    d->tok_records = 0;
    return true;
}

/* ------------------------------------------------------------------------- */
/* Images (PPM P6 / PGM P5)                                                   */
/* ------------------------------------------------------------------------- */

static bool ds_image_name(const char *name)
{
    size_t n = strlen(name);
    if (n < 5u || name[0] == '.') {
        return false;
    }
    return ds_ci_suffix(name, ".ppm") || ds_ci_suffix(name, ".pgm") ||
           ds_ci_suffix(name, ".png") || ds_ci_suffix(name, ".jpg") ||
           ds_ci_suffix(name, ".jpeg") || ds_ci_suffix(name, ".idx");
}

static bool ds_add_name(kaze_dataset_t *d, const char *name)
{
    size_t len = strlen(name);

    if (d->name_count >= d->name_cap) {
        int32_t cap = d->name_cap == 0 ? 16 : d->name_cap * 2;
        char **names = (char **)realloc(d->names, (size_t)cap * sizeof *names);
        if (names == NULL) {
            return false;
        }
        d->names = names;
        d->name_cap = cap;
    }
    d->names[d->name_count] = (char *)malloc(len + 1u);
    if (d->names[d->name_count] == NULL) {
        return false;
    }
    memcpy(d->names[d->name_count], name, len + 1u);
    d->name_count++;
    if (len > d->name_max) {
        d->name_max = len;
    }
    return true;
}

static int ds_name_cmp(const void *a, const void *b)
{
    const char *const *sa = (const char *const *)a;
    const char *const *sb = (const char *const *)b;
    return strcmp(*sa, *sb);
}

/* Skip whitespace and '#' comments, then read one non-negative integer. */
static bool ds_ppm_int(FILE *fp, int32_t *out)
{
    int c;
    int64_t v = 0;
    int digits = 0;

    for (;;) {
        c = fgetc(fp);
        if (c < 0) {
            return false;
        }
        if (c == '#') {
            while ((c = fgetc(fp)) >= 0 && c != '\n') {
                /* skip comment */
            }
            continue;
        }
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            continue;
        }
        break;
    }
    while (c >= '0' && c <= '9') {
        v = v * 10 + (c - '0');
        if (v > 1000000) {
            return false;
        }
        digits++;
        c = fgetc(fp);
    }
    if (digits == 0) {
        return false;
    }
    if (c >= 0) {
        (void)ungetc(c, fp);
    }
    *out = (int32_t)v;
    return true;
}

static bool ds_read_ppm(kaze_dataset_t *d, const char *path, float *dst)
{
    FILE *fp;
    int c1;
    int c2;
    int32_t w = 0;
    int32_t h = 0;
    int32_t maxval = 0;
    int32_t file_channels;
    int32_t bps;
    size_t row_bytes;
    int32_t row;
    float scale;

    fp = fopen(path, "rb");
    if (fp == NULL) {
        ds_err(d->error, sizeof d->error, "images: cannot open %s: %s", path,
               ds_strerror(errno));
        return false;
    }
    c1 = fgetc(fp);
    c2 = fgetc(fp);
    if (c1 != 'P' || (c2 != '6' && c2 != '5')) {
        ds_err(d->error, sizeof d->error, "images: %s is not a binary PPM/PGM", path);
        (void)fclose(fp);
        return false;
    }
    file_channels = c2 == '6' ? 3 : 1;
    if (!ds_ppm_int(fp, &w) || !ds_ppm_int(fp, &h) || !ds_ppm_int(fp, &maxval)) {
        ds_err(d->error, sizeof d->error, "images: malformed header in %s", path);
        (void)fclose(fp);
        return false;
    }
    if (w != d->width || h != d->height) {
        ds_err(d->error, sizeof d->error,
               "images: %s is %" PRId32 "x%" PRId32 ", the reader wants %" PRId32 "x%" PRId32,
               path, w, h, d->width, d->height);
        (void)fclose(fp);
        return false;
    }
    if (file_channels != d->channels) {
        ds_err(d->error, sizeof d->error,
               "images: %s has %" PRId32 " channels, the reader wants %" PRId32,
               path, file_channels, d->channels);
        (void)fclose(fp);
        return false;
    }
    if (maxval < 1 || maxval > 65535) {
        ds_err(d->error, sizeof d->error, "images: %s has maxval %" PRId32, path,
               maxval);
        (void)fclose(fp);
        return false;
    }
    /* Exactly one whitespace byte separates maxval from the raster. */
    {
        int ws = fgetc(fp);
        if (ws < 0) {
            ds_err(d->error, sizeof d->error, "images: truncated raster in %s", path);
            (void)fclose(fp);
            return false;
        }
        if (ws == '\r') {
            int next = fgetc(fp);
            if (next >= 0 && next != '\n') {
                (void)ungetc(next, fp);
            }
        }
    }

    bps = maxval > 255 ? 2 : 1;
    row_bytes = (size_t)d->width * (size_t)file_channels * (size_t)bps;
    if (row_bytes > d->row_scratch_bytes) {
        ds_err(d->error, sizeof d->error, "images: %s row does not fit the reader buffer",
               path);
        (void)fclose(fp);
        return false;
    }
    scale = 1.0f / (float)maxval;
    for (row = 0; row < h; row++) {
        size_t i;
        if (fread(d->row_scratch, 1, row_bytes, fp) != row_bytes) {
            ds_err(d->error, sizeof d->error, "images: truncated raster in %s", path);
            (void)fclose(fp);
            return false;
        }
        for (i = 0u; i < (size_t)d->width; i++) {
            int32_t ch;
            for (ch = 0; ch < file_channels; ch++) {
                size_t idx = i * (size_t)file_channels + (size_t)ch;
                uint32_t sample;
                if (bps == 1) {
                    sample = d->row_scratch[idx];
                } else {
                    sample = ((uint32_t)d->row_scratch[idx * 2u] << 8) |
                             (uint32_t)d->row_scratch[idx * 2u + 1u];
                }
                dst[((size_t)ch * (size_t)h + (size_t)row) * (size_t)d->width + i] =
                    (float)sample * scale;
            }
        }
    }
    (void)fclose(fp);
    return true;
}

/* Decode one PNG/JPEG/IDX image into the channel-first float destination.
 * PPM/PGM keep their streaming row reader; compressed formats decode to a
 * temporary 8-bit buffer and convert once. */
static bool ds_read_compressed(kaze_dataset_t *d, const char *path,
                               const char *name, float *dst)
{
    kaze_image_t img;
    char err[DS_ERROR_CAP];
    const char *hash;
    char base[1024];
    int64_t index = 0;
    size_t base_len;
    int32_t ch, y, x;

    err[0] = '\0';
    hash = strchr(name, '#');
    base_len = hash == NULL ? strlen(name) : (size_t)(hash - name);
    if (base_len >= sizeof base) {
        ds_err(d->error, sizeof d->error, "images: %s name is too long", name);
        return false;
    }
    memcpy(base, name, base_len);
    base[base_len] = '\0';
    if (hash != NULL) {
        char *end = NULL;
        index = strtoll(hash + 1, &end, 10);
        if (end == hash + 1 || *end != '\0' || index < 0) {
            ds_err(d->error, sizeof d->error, "images: malformed IDX record %s", name);
            return false;
        }
    }
    if (kaze_image_format_of_path(base) == KAZE_IMAGE_IDX) {
        char open_path[4096];
        const char *path_hash = strchr(path, '#');
        FILE *fp;
        if (path_hash != NULL) {
            size_t open_len = (size_t)(path_hash - path);
            if (open_len >= sizeof open_path) {
                ds_err(d->error, sizeof d->error, "images: %s path is too long", name);
                return false;
            }
            memcpy(open_path, path, open_len);
            open_path[open_len] = '\0';
        } else {
            (void)snprintf(open_path, sizeof open_path, "%s", path);
        }
        fp = fopen(open_path, "rb");
        long size;
        uint8_t *buf;
        size_t got;
        if (fp == NULL) {
            ds_err(d->error, sizeof d->error, "images: cannot open %s: %s", path,
                   ds_strerror(errno));
            return false;
        }
        if (fseek(fp, 0, SEEK_END) != 0 || (size = ftell(fp)) < 0 ||
            fseek(fp, 0, SEEK_SET) != 0) {
            (void)fclose(fp);
            ds_err(d->error, sizeof d->error, "images: cannot size %s", path);
            return false;
        }
        buf = (uint8_t *)malloc((size_t)size);
        if (buf == NULL) {
            (void)fclose(fp);
            ds_err(d->error, sizeof d->error, "images: cannot allocate %s", path);
            return false;
        }
        got = fread(buf, 1, (size_t)size, fp);
        (void)fclose(fp);
        if (got != (size_t)size ||
            !kaze_image_decode_idx_index(buf, got, index, &img, err, sizeof err)) {
            free(buf);
            ds_err(d->error, sizeof d->error, "images: %s: %s", path,
                   err[0] != '\0' ? err : "read failed");
            return false;
        }
        free(buf);
    } else if (!kaze_image_decode_file(path, KAZE_IMAGE_UNKNOWN, &img, err,
                                       sizeof err)) {
        ds_err(d->error, sizeof d->error, "images: %s: %s", path,
               err[0] != '\0' ? err : "decode failed");
        return false;
    }
    if (img.width != d->width || img.height != d->height) {
        ds_err(d->error, sizeof d->error,
               "images: %s is %dx%d, the reader wants %dx%d", name,
               (int)img.width, (int)img.height, (int)d->width, (int)d->height);
        kaze_image_free(&img);
        return false;
    }
    for (y = 0; y < d->height; y++) {
        for (x = 0; x < d->width; x++) {
            const uint8_t *px = img.pixels +
                ((size_t)y * (size_t)d->width + (size_t)x) * (size_t)img.channels;
            for (ch = 0; ch < d->channels; ch++) {
                float v;
                if (img.channels == d->channels) {
                    v = (float)px[ch] / 255.0f;
                } else if (img.channels == 3 && d->channels == 1) {
                    v = (0.299f * (float)px[0] + 0.587f * (float)px[1] +
                         0.114f * (float)px[2]) / 255.0f;
                } else if (img.channels == 1 && d->channels == 3) {
                    v = (float)px[0] / 255.0f;
                } else {
                    ds_err(d->error, sizeof d->error,
                           "images: %s has %d channels, the reader wants %d",
                           name, (int)img.channels, (int)d->channels);
                    kaze_image_free(&img);
                    return false;
                }
                dst[((size_t)ch * (size_t)d->height + (size_t)y) *
                    (size_t)d->width + (size_t)x] = v;
            }
        }
    }
    kaze_image_free(&img);
    return true;
}

static int64_t ds_idx_file_count(const char *path)
{
    uint8_t hdr[12];
    FILE *fp;
    uint32_t ndim, count;
    size_t got;

    fp = fopen(path, "rb");
    if (fp == NULL) {
        return -1;
    }
    got = fread(hdr, 1, sizeof hdr, fp);
    (void)fclose(fp);
    if (got != sizeof hdr || hdr[0] != 0u || hdr[1] != 0u ||
        hdr[2] != 0x08u || (hdr[3] != 0x01u && hdr[3] != 0x03u)) {
        return -1;
    }
    ndim = ((uint32_t)hdr[4] << 24) | ((uint32_t)hdr[5] << 16) |
           ((uint32_t)hdr[6] << 8) | hdr[7];
    count = ((uint32_t)hdr[8] << 24) | ((uint32_t)hdr[9] << 16) |
            ((uint32_t)hdr[10] << 8) | hdr[11];
    if (ndim < 1u || ndim > 4u || count == 0u) {
        return -1;
    }
    return (int64_t)count;
}

static void ds_images_new_epoch(kaze_dataset_t *d)
{
    int32_t i;

    ds_pcg32_seed(&d->rng, d->seed, UINT64_C(0x1a9e5));
    d->order_pos = 0;
    for (i = 0; i < d->name_count; i++) {
        d->order[i] = i;
    }
    for (i = d->name_count - 1; i > 0; i--) {
        uint32_t j = ds_pcg32_below(&d->rng, (uint32_t)(i + 1));
        int32_t t = d->order[i];
        d->order[i] = d->order[j];
        d->order[j] = t;
    }
}

static bool ds_images_next_batch(kaze_dataset_t *d)
{
    int64_t shape[4];
    int32_t rows;

    kaze_arena_reset(&d->arena);
    d->x = NULL;
    d->y = NULL;
    d->rows_in_batch = 0;

    rows = d->name_count - d->order_pos;
    if (rows > d->batch_size) {
        rows = d->batch_size;
    }
    if (rows <= 0) {
        return false;
    }
    shape[0] = rows;
    shape[1] = d->channels;
    shape[2] = d->height;
    shape[3] = d->width;
    if (!ds_tensor_f32(&d->arena, 4, shape, &d->x, d->error, sizeof d->error)) {
        return false;
    }
    {
        size_t plane = (size_t)d->channels * (size_t)d->height * (size_t)d->width;
        int32_t r;
        for (r = 0; r < rows; r++) {
            const char *name = d->names[d->order[d->order_pos + r]];
            int n = snprintf(d->pathbuf, d->pathbuf_cap, "%s/%s", d->dir_path, name);
            if (n < 0 || (size_t)n >= d->pathbuf_cap) {
                ds_err(d->error, sizeof d->error, "images: path buffer overflow");
                return false;
            }
            {
                const char *name_c = d->names[d->order[d->order_pos + r]];
                bool ok = ds_ci_suffix(name_c, ".ppm") || ds_ci_suffix(name_c, ".pgm")
                    ? ds_read_ppm(d, d->pathbuf,
                                  (float *)d->x->data + (size_t)r * plane)
                    : ds_read_compressed(d, d->pathbuf, name_c,
                                         (float *)d->x->data + (size_t)r * plane);
                if (!ok) {
                    return false;
                }
            }
        }
        d->order_pos += rows;
    }
    d->rows_in_batch = rows;
    d->records_seen += rows;
    return true;
}

/* ------------------------------------------------------------------------- */
/* Open helpers                                                               */
/* ------------------------------------------------------------------------- */

static kaze_dataset_t *ds_alloc(kaze_dataset_kind_t kind, const char *path)
{
    kaze_dataset_t *d;
    size_t len;

    g_open_error[0] = '\0';
    if (path == NULL) {
        ds_err(g_open_error, sizeof g_open_error, "dataset open: NULL path");
        return NULL;
    }
    d = (kaze_dataset_t *)calloc(1, sizeof *d);
    if (d == NULL) {
        ds_err(g_open_error, sizeof g_open_error,
               "dataset open: cannot allocate the handle");
        return NULL;
    }
    len = strlen(path);
    d->path = (char *)malloc(len + 1u);
    if (d->path == NULL) {
        free(d);
        ds_err(g_open_error, sizeof g_open_error,
               "dataset open: cannot allocate the path");
        return NULL;
    }
    memcpy(d->path, path, len + 1u);
    d->kind = kind;
    d->seed = 0;
    if (!kaze_arena_init_heap(&d->arena, DS_ARENA_BYTES)) {
        ds_err(g_open_error, sizeof g_open_error,
               "dataset open: cannot start the batch arena");
        free(d->path);
        free(d);
        return NULL;
    }
    return d;
}

static void ds_free_fields(kaze_dataset_t *d)
{
    int32_t i;

    if (d->fp != NULL) {
        (void)fclose(d->fp);
        d->fp = NULL;
    }
    ds_rec_free(&d->csv_rec);
    free(d->rowbuf);
    free(d->take_row);
    free(d->named_feat_cols);
    free(d->scaler_mean);
    free(d->scaler_sd);
    if (d->named_labels != NULL) {
        for (i = 0; i < d->named_label_count; i++) {
            free(d->named_labels[i]);
        }
    }
    free(d->named_labels);
    free(d->window_idx);
    free(d->tok_scratch);
    free(d->linebuf);
    free(d->line_off);
    free(d->gguf_path);
    free(d->field);
    free(d->label_field);
    free(d->jkey.data);
    free(d->field_buf);
    free(d->key_buf);
    free(d->tokq);
    if (d->gguf != NULL) {
        kaze_gguf_close(d->gguf);
        d->gguf = NULL;
    }
    kaze_arena_free(&d->meta_arena);
    kaze_arena_free(&d->tok_arena);
    for (i = 0; i < d->name_count; i++) {
        free(d->names[i]);
    }
    free(d->names);
    free(d->order);
    free(d->row_scratch);
    free(d->pathbuf);
    free(d->dir_path);
    free(d->path);
    d->path = NULL;
    kaze_arena_free(&d->arena);
}

/* ------------------------------------------------------------------------- */
/* Dispatch                                                                   */
/* ------------------------------------------------------------------------- */

bool dataset_next_batch(kaze_dataset_t *d)
{
    if (d == NULL) {
        ds_err(g_open_error, sizeof g_open_error, "dataset_next_batch: NULL handle");
        return false;
    }
    switch (d->kind) {
    case KAZE_DATASET_CSV:
        return ds_csv_next_batch(d);
    case KAZE_DATASET_TOKENS:
        return ds_tokens_next_batch(d);
    case KAZE_DATASET_JSONL:
        return ds_jsonl_next_batch(d);
    case KAZE_DATASET_JSONL_TARGETS:
        return ds_jsonl_targets_next_batch(d);
    case KAZE_DATASET_JSONL_TOKENS:
        return ds_jtok_next_batch(d);
    case KAZE_DATASET_IMAGES:
        return ds_images_next_batch(d);
    default:
        ds_err(d->error, sizeof d->error, "dataset_next_batch: unknown reader kind");
        return false;
    }
}

kaze_tensor_t *dataset_batch_x(kaze_dataset_t *d)
{
    return d != NULL ? d->x : NULL;
}

kaze_tensor_t *dataset_batch_y(kaze_dataset_t *d)
{
    return d != NULL ? d->y : NULL;
}

kaze_tensor_t *dataset_batch_y_1d(kaze_dataset_t *d)
{
    int64_t shape[1];
    if (d == NULL || d->y == NULL) {
        return NULL;
    }
    if (d->y->rank == 1) {
        return d->y;
    }
    if (d->y->rank != 2 || d->y->shape[1] != 1) {
        return d->y;    /* one-hot, token grid: not a class-id vector */
    }
    shape[0] = d->y->shape[0];
    return kaze_tensor_view(&d->arena, d->y, 1, shape);
}

int32_t dataset_batch_rows(const kaze_dataset_t *d)
{
    return d != NULL ? d->rows_in_batch : 0;
}

bool dataset_reset(kaze_dataset_t *d, uint64_t seed)
{
    if (d == NULL) {
        ds_err(g_open_error, sizeof g_open_error, "dataset_reset: NULL handle");
        return false;
    }
    d->seed = seed;
    d->error[0] = '\0';
    switch (d->kind) {
    case KAZE_DATASET_CSV:
        if (!ds_csv_rewind(d)) {
            return false;
        }
        ds_pcg32_seed(&d->rng, seed, UINT64_C(0xc5ee9e1));
        d->row_count = 0;
        d->records_seen = 0;
        return ds_csv_prime(d);
    case KAZE_DATASET_TOKENS:
        ds_tokens_new_epoch(d);
        return true;
    case KAZE_DATASET_JSONL:
        return ds_jsonl_rewind(d);
    case KAZE_DATASET_JSONL_TARGETS:
        return ds_jsonl_rewind(d);
    case KAZE_DATASET_JSONL_TOKENS:
        return ds_jtok_rewind(d);
    case KAZE_DATASET_IMAGES:
        ds_images_new_epoch(d);
        d->records_seen = 0;
        return true;
    default:
        ds_err(d->error, sizeof d->error, "dataset_reset: unknown reader kind");
        return false;
    }
}

kaze_dataset_kind_t dataset_kind(const kaze_dataset_t *d)
{
    return d != NULL ? d->kind : KAZE_DATASET_CSV;
}

int64_t dataset_num_records(const kaze_dataset_t *d)
{
    return d != NULL ? d->num_records : -1;
}

int64_t dataset_records_seen(const kaze_dataset_t *d)
{
    return d != NULL ? d->records_seen : 0;
}

int32_t dataset_label_width(const kaze_dataset_t *d)
{
    return d != NULL ? d->label_width : 0;
}

int32_t dataset_feature_cols(const kaze_dataset_t *d)
{
    return d != NULL ? d->feature_cols : 0;
}

uint64_t dataset_seed(const kaze_dataset_t *d)
{
    return d != NULL ? d->seed : 0u;
}

const char *dataset_line(const kaze_dataset_t *d)
{
    return dataset_line_at(d, 0);
}

const char *dataset_line_at(const kaze_dataset_t *d, int32_t index)
{
    if (d == NULL || d->kind != KAZE_DATASET_JSONL || index < 0 ||
        index >= d->line_count) {
        return NULL;
    }
    return d->linebuf + d->line_off[index];
}

int32_t dataset_line_count(const kaze_dataset_t *d)
{
    if (d == NULL || d->kind != KAZE_DATASET_JSONL) {
        return 0;
    }
    return d->line_count;
}

void dataset_close(kaze_dataset_t *d)
{
    if (d == NULL) {
        return;
    }
    ds_free_fields(d);
    free(d);
}

const char *dataset_error(const kaze_dataset_t *d)
{
    if (d == NULL) {
        return g_open_error;
    }
    return d->error;
}

/* ------------------------------------------------------------------------- */
/* CSV open                                                                   */
/* ------------------------------------------------------------------------- */

static kaze_dataset_t *ds_csv_open_impl(const char *path, int32_t batch_size,
                                        int32_t feature_cols, int32_t label_col,
                                        int32_t label_width)
{
    kaze_dataset_t *d;
    int32_t ncols;
    int64_t rows = 0;
    int64_t max_class = -1;
    int32_t slots;
    size_t stride;

    if (batch_size < 1 || feature_cols < 1) {
        g_open_error[0] = '\0';
        ds_err(g_open_error, sizeof g_open_error,
               "csv: batch_size and feature_cols must be >= 1");
        return NULL;
    }
    if (label_col >= 0 && label_width < 1) {
        g_open_error[0] = '\0';
        ds_err(g_open_error, sizeof g_open_error,
               "csv: a numeric target needs at least one label column");
        return NULL;
    }
    d = ds_alloc(KAZE_DATASET_CSV, path);
    if (d == NULL) {
        return NULL;
    }
    d->fp = fopen(path, "rb");
    if (d->fp == NULL) {
        ds_err(g_open_error, sizeof g_open_error, "csv: cannot open %s: %s", path,
               ds_strerror(errno));
        ds_free_fields(d);
        free(d);
        return NULL;
    }
    ds_csv_in_init(&d->csv_in, d->fp);

    {
        int r = ds_csv_next_record(d);
        if (r == 0) {
            ds_err(g_open_error, sizeof g_open_error, "csv: %s is empty", path);
            ds_free_fields(d);
            free(d);
            return NULL;
        }
        if (r < 0) {
            ds_err(g_open_error, sizeof g_open_error, "csv: %s: %s", path, d->error);
            ds_free_fields(d);
            free(d);
            return NULL;
        }
        ncols = d->csv_rec.nfields;
    }
    if (feature_cols > ncols) {
        ds_err(g_open_error, sizeof g_open_error,
               "csv: %s has %" PRId32 " columns but %" PRId32 " feature columns were requested",
               path, ncols, feature_cols);
        ds_free_fields(d);
        free(d);
        return NULL;
    }
    if (label_col >= ncols) {
        ds_err(g_open_error, sizeof g_open_error,
               "csv: label column %" PRId32 " is outside the %" PRId32 " columns of %s",
               label_col, ncols, path);
        ds_free_fields(d);
        free(d);
        return NULL;
    }
    if (label_col >= 0 && (int64_t)label_col + label_width > (int64_t)ncols) {
        ds_err(g_open_error, sizeof g_open_error,
               "csv: %" PRId32 " target columns starting at %" PRId32
               " need %" PRId32 " columns, but %s has %" PRId32,
               label_width, label_col,
               (int32_t)((int64_t)label_col + label_width), path, ncols);
        ds_free_fields(d);
        free(d);
        return NULL;
    }
    if (label_col < 0 && ncols < 2) {
        ds_err(g_open_error, sizeof g_open_error,
               "csv: %s has no room for a class column", path);
        ds_free_fields(d);
        free(d);
        return NULL;
    }

    d->ncols = ncols;
    d->batch_size = batch_size;
    d->feature_cols = feature_cols;
    d->label_col = label_col;
    d->label_width = label_col >= 0 ? label_width : 0;

    /* One prescan pass: validate every record, count rows, size the one-hot. */
    if (!ds_csv_rewind(d)) {
        ds_err(g_open_error, sizeof g_open_error, "csv: %s: %s", path, d->error);
        ds_free_fields(d);
        free(d);
        return NULL;
    }
    for (;;) {
        int r = ds_csv_next_record(d);
        if (r < 0) {
            ds_err(g_open_error, sizeof g_open_error, "csv: %s: %s", path, d->error);
            ds_free_fields(d);
            free(d);
            return NULL;
        }
        if (r == 0) {
            break;
        }
        if (d->csv_rec.nfields != ncols) {
            ds_err(g_open_error, sizeof g_open_error,
                   "csv: %s record %" PRId64 " has %" PRId32 " fields, the header has %" PRId32,
                   path, d->csv_record_no, d->csv_rec.nfields, ncols);
            ds_free_fields(d);
            free(d);
            return NULL;
        }
        if (label_col < 0) {
            int32_t k = ncols - 1;
            int64_t cls = 0;
            if (!ds_csv_class(d->csv_rec.text + d->csv_rec.off[k],
                              (size_t)d->csv_rec.flen[k], &cls, d->error,
                              sizeof d->error)) {
                ds_err(g_open_error, sizeof g_open_error, "csv: %s: %s", path,
                       d->error);
                ds_free_fields(d);
                free(d);
                return NULL;
            }
            if (cls > max_class) {
                max_class = cls;
            }
        }
        rows++;
    }
    d->num_records = rows;
    if (label_col < 0) {
        if (rows == 0) {
            ds_err(g_open_error, sizeof g_open_error,
                   "csv: %s has no data records", path);
            ds_free_fields(d);
            free(d);
            return NULL;
        }
        d->label_width = (int32_t)(max_class + 1);
    }

    stride = (size_t)feature_cols + (label_col >= 0 ? (size_t)label_width : 1u);
    slots = batch_size * 4;
    if (slots < DS_SHUFFLE_MIN_SLOTS) {
        slots = DS_SHUFFLE_MIN_SLOTS;
    }
    if ((int64_t)slots > rows && rows > 0) {
        slots = (int32_t)rows;
    }
    d->row_stride = stride;
    d->row_cap = slots;
    d->rowbuf = (float *)malloc((size_t)slots * stride * sizeof(float));
    d->take_row = (float *)malloc(stride * sizeof(float));
    if (d->rowbuf == NULL || d->take_row == NULL) {
        ds_err(g_open_error, sizeof g_open_error,
               "csv: cannot allocate the shuffle window");
        ds_free_fields(d);
        free(d);
        return NULL;
    }

    if (!dataset_reset(d, 0u)) {
        ds_err(g_open_error, sizeof g_open_error, "csv: %s: %s", path, d->error);
        ds_free_fields(d);
        free(d);
        return NULL;
    }
    return d;
}

kaze_dataset_t *dataset_csv_open(const char *path, int32_t batch_size,
                                 int32_t feature_cols, int32_t label_col)
{
    return ds_csv_open_impl(path, batch_size, feature_cols, label_col, 1);
}

kaze_dataset_t *dataset_csv_targets_open(const char *path, int32_t batch_size,
                                         int32_t feature_cols,
                                         int32_t first_label_col,
                                         int32_t label_cols)
{
    if (first_label_col < 0) {
        g_open_error[0] = '\0';
        ds_err(g_open_error, sizeof g_open_error,
               "csv targets: the first label column must be >= 0");
        return NULL;
    }
    return ds_csv_open_impl(path, batch_size, feature_cols, first_label_col,
                            label_cols);
}

/* ------------------------------------------------------------------------- */
/* CSV: header-named columns and categorical labels (Plan 23)                 */
/* ------------------------------------------------------------------------- */

static int32_t ds_csv_find_header(const kaze_dataset_t *d, const char *name)
{
    size_t want;
    int32_t i;
    if (name == NULL) {
        return -1;
    }
    want = strlen(name);
    for (i = 0; i < d->csv_rec.nfields; i++) {
        if ((size_t)d->csv_rec.flen[i] == want &&
            memcmp(d->csv_rec.text + d->csv_rec.off[i], name, want) == 0) {
            return i;
        }
    }
    return -1;
}

static int32_t ds_csv_named_label(const kaze_dataset_t *d)
{
    const char *s = d->csv_rec.text + d->csv_rec.off[d->named_label_col];
    size_t len = (size_t)d->csv_rec.flen[d->named_label_col];
    int32_t k;
    for (k = 0; k < d->named_label_count; k++) {
        if (strlen(d->named_labels[k]) == len &&
            memcmp(d->named_labels[k], s, len) == 0) {
            return k;
        }
    }
    return -1;
}

kaze_dataset_t *dataset_csv_named_open(const char *path, int32_t batch_size,
                                       const char *const *feature_cols,
                                       int32_t n_features,
                                       const char *label_col,
                                       const char *const *label_names,
                                       int32_t n_labels)
{
    kaze_dataset_t *d;
    int32_t ncols;
    int32_t i;
    int64_t rows = 0;
    int64_t max_class = -1;
    int32_t slots;
    size_t stride;

    g_open_error[0] = '\0';
    if (path == NULL || path[0] == '\0') {
        ds_err(g_open_error, sizeof g_open_error, "csv named: empty path");
        return NULL;
    }
    if (batch_size < 1 || n_features < 1 || feature_cols == NULL) {
        ds_err(g_open_error, sizeof g_open_error,
               "csv named: batch_size and n_features must be >= 1");
        return NULL;
    }
    if (label_col == NULL || label_col[0] == '\0') {
        ds_err(g_open_error, sizeof g_open_error,
               "csv named: the label column name is empty");
        return NULL;
    }
    if (n_labels < 0 || (n_labels > 0 && label_names == NULL)) {
        ds_err(g_open_error, sizeof g_open_error,
               "csv named: label_names is inconsistent with its count");
        return NULL;
    }
    d = ds_alloc(KAZE_DATASET_CSV, path);
    if (d == NULL) {
        return NULL;
    }
    d->fp = fopen(path, "rb");
    if (d->fp == NULL) {
        ds_err(g_open_error, sizeof g_open_error, "csv named: cannot open %s: %s",
               path, ds_strerror(errno));
        ds_free_fields(d);
        free(d);
        return NULL;
    }
    ds_csv_in_init(&d->csv_in, d->fp);
    {
        int r = ds_csv_next_record(d);
        if (r == 0) {
            ds_err(g_open_error, sizeof g_open_error, "csv named: %s is empty", path);
            ds_free_fields(d);
            free(d);
            return NULL;
        }
        if (r < 0) {
            ds_err(g_open_error, sizeof g_open_error, "csv named: %s: %s", path,
                   d->error);
            ds_free_fields(d);
            free(d);
            return NULL;
        }
        ncols = d->csv_rec.nfields;
    }
    if (ncols < 2) {
        ds_err(g_open_error, sizeof g_open_error,
               "csv named: %s needs at least one feature and one label column",
               path);
        ds_free_fields(d);
        free(d);
        return NULL;
    }
    d->ncols = ncols;
    d->batch_size = batch_size;
    d->feature_cols = n_features;
    d->label_col = -1;
    d->named = 1;
    d->named_label_col = -1;
    d->named_feat_cols = (int32_t *)malloc((size_t)n_features * sizeof *d->named_feat_cols);
    if (d->named_feat_cols == NULL) {
        ds_err(g_open_error, sizeof g_open_error,
               "csv named: cannot allocate the column map");
        ds_free_fields(d);
        free(d);
        return NULL;
    }
    for (i = 0; i < n_features; i++) {
        int32_t col = ds_csv_find_header(d, feature_cols[i]);
        if (col < 0) {
            ds_err(g_open_error, sizeof g_open_error,
                   "csv named: %s has no feature column \"%s\"; header is:",
                   path, feature_cols[i] != NULL ? feature_cols[i] : "");
            ds_free_fields(d);
            free(d);
            return NULL;
        }
        d->named_feat_cols[i] = col;
    }
    d->named_label_col = ds_csv_find_header(d, label_col);
    if (d->named_label_col < 0) {
        ds_err(g_open_error, sizeof g_open_error,
               "csv named: %s has no label column \"%s\"", path, label_col);
        ds_free_fields(d);
        free(d);
        return NULL;
    }
    if (n_labels > 0) {
        d->named_labels = (char **)calloc((size_t)n_labels, sizeof *d->named_labels);
        if (d->named_labels == NULL) {
            ds_err(g_open_error, sizeof g_open_error,
                   "csv named: cannot allocate the label names");
            ds_free_fields(d);
            free(d);
            return NULL;
        }
        d->named_label_count = n_labels;
        for (i = 0; i < n_labels; i++) {
            size_t len;
            int32_t k;
            if (label_names[i] == NULL || label_names[i][0] == '\0') {
                ds_err(g_open_error, sizeof g_open_error,
                       "csv named: label_names[%" PRId32 "] is empty", i);
                ds_free_fields(d);
                free(d);
                return NULL;
            }
            for (k = 0; k < i; k++) {
                if (strcmp(label_names[k], label_names[i]) == 0) {
                    ds_err(g_open_error, sizeof g_open_error,
                           "csv named: label name \"%s\" is duplicated", label_names[i]);
                    ds_free_fields(d);
                    free(d);
                    return NULL;
                }
            }
            len = strlen(label_names[i]);
            d->named_labels[i] = (char *)malloc(len + 1u);
            if (d->named_labels[i] == NULL) {
                ds_err(g_open_error, sizeof g_open_error,
                       "csv named: cannot copy the label names");
                ds_free_fields(d);
                free(d);
                return NULL;
            }
            memcpy(d->named_labels[i], label_names[i], len + 1u);
        }
        d->label_width = n_labels;
    }

    /* Prescan: validate every record, count rows, and learn the numeric class
     * count when label_names is empty. */
    if (!ds_csv_rewind(d)) {
        ds_err(g_open_error, sizeof g_open_error, "csv named: %s: %s", path, d->error);
        ds_free_fields(d);
        free(d);
        return NULL;
    }
    for (;;) {
        int r = ds_csv_next_record(d);
        if (r < 0) {
            ds_err(g_open_error, sizeof g_open_error, "csv named: %s: %s", path,
                   d->error);
            ds_free_fields(d);
            free(d);
            return NULL;
        }
        if (r == 0) {
            break;
        }
        if (d->csv_rec.nfields != ncols) {
            ds_err(g_open_error, sizeof g_open_error,
                   "csv named: %s record %" PRId64 " has %" PRId32
                   " fields, the header has %" PRId32,
                   path, d->csv_record_no, d->csv_rec.nfields, ncols);
            ds_free_fields(d);
            free(d);
            return NULL;
        }
        if (d->named_label_count > 0) {
            if (ds_csv_named_label(d) < 0) {
                const char *s = d->csv_rec.text + d->csv_rec.off[d->named_label_col];
                ds_err(g_open_error, sizeof g_open_error,
                       "csv named: %s record %" PRId64 " has unknown class \"%.*s\"",
                       path, d->csv_record_no,
                       (int)d->csv_rec.flen[d->named_label_col], s);
                ds_free_fields(d);
                free(d);
                return NULL;
            }
        } else {
            int64_t cls = 0;
            if (!ds_csv_class(d->csv_rec.text + d->csv_rec.off[d->named_label_col],
                              (size_t)d->csv_rec.flen[d->named_label_col], &cls,
                              d->error, sizeof d->error)) {
                ds_err(g_open_error, sizeof g_open_error, "csv named: %s: %s", path,
                       d->error);
                ds_free_fields(d);
                free(d);
                return NULL;
            }
            if (cls > max_class) {
                max_class = cls;
            }
        }
        rows++;
    }
    if (rows == 0) {
        ds_err(g_open_error, sizeof g_open_error,
               "csv named: %s has no data records", path);
        ds_free_fields(d);
        free(d);
        return NULL;
    }
    d->num_records = rows;
    if (d->named_label_count == 0) {
        d->label_width = (int32_t)(max_class + 1);
    }

    stride = (size_t)n_features + 1u;
    slots = batch_size * 4;
    if (slots < DS_SHUFFLE_MIN_SLOTS) {
        slots = DS_SHUFFLE_MIN_SLOTS;
    }
    if ((int64_t)slots > rows) {
        slots = (int32_t)rows;
    }
    d->row_stride = stride;
    d->row_cap = slots;
    d->rowbuf = (float *)malloc((size_t)slots * stride * sizeof(float));
    d->take_row = (float *)malloc(stride * sizeof(float));
    if (d->rowbuf == NULL || d->take_row == NULL) {
        ds_err(g_open_error, sizeof g_open_error,
               "csv named: cannot allocate the shuffle window");
        ds_free_fields(d);
        free(d);
        return NULL;
    }
    if (!dataset_reset(d, 0u)) {
        ds_err(g_open_error, sizeof g_open_error, "csv named: %s: %s", path,
               d->error);
        ds_free_fields(d);
        free(d);
        return NULL;
    }
    return d;
}

bool dataset_csv_set_scaler(kaze_dataset_t *d, const double *means,
                            const double *stds, int32_t n_features)
{
    int32_t i;

    if (d == NULL) {
        ds_err(g_open_error, sizeof g_open_error, "csv scaler: NULL handle");
        return false;
    }
    if (d->kind != KAZE_DATASET_CSV) {
        ds_err(d->error, sizeof d->error, "csv scaler: the handle is not a CSV reader");
        return false;
    }
    if (n_features != d->feature_cols) {
        ds_err(d->error, sizeof d->error,
               "csv scaler: %" PRId32 " means/stds for %" PRId32 " features",
               n_features, d->feature_cols);
        return false;
    }
    if (means == NULL || stds == NULL) {
        ds_err(d->error, sizeof d->error, "csv scaler: NULL means or stds");
        return false;
    }
    free(d->scaler_mean);
    free(d->scaler_sd);
    d->scaler_mean = (float *)malloc((size_t)n_features * sizeof(float));
    d->scaler_sd = (float *)malloc((size_t)n_features * sizeof(float));
    if (d->scaler_mean == NULL || d->scaler_sd == NULL) {
        free(d->scaler_mean);
        free(d->scaler_sd);
        d->scaler_mean = NULL;
        d->scaler_sd = NULL;
        d->has_scaler = 0;
        ds_err(d->error, sizeof d->error, "csv scaler: cannot allocate the scaler");
        return false;
    }
    for (i = 0; i < n_features; i++) {
        double sd = stds[i];
        if (!(sd > 0.0) || !isfinite(sd)) {
            sd = 1.0;
        }
        d->scaler_mean[i] = (float)means[i];
        d->scaler_sd[i] = (float)sd;
    }
    d->has_scaler = 1;
    /* Rows already sitting in the shuffle window were parsed before the
     * scaler existed. Rewind and prime again so the first batch is scaled too;
     * the documented use is to set the scaler before iterating. */
    if (d->fp != NULL) {
        return dataset_reset(d, d->seed);
    }
    return true;
}

/* ------------------------------------------------------------------------- */
/* One-shot raw CSV preparation (Plan 23)                                     */
/* ------------------------------------------------------------------------- */

static char g_prepare_error[DS_ERROR_CAP];

static void prep_err(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    (void)vsnprintf(g_prepare_error, sizeof g_prepare_error, fmt, ap);
    va_end(ap);
}

const char *dataset_prepare_error(void)
{
    return g_prepare_error;
}

static void ds_shuffle_i32(int32_t *a, int32_t n, uint64_t seed, uint64_t stream)
{
    ds_pcg32_t rng;
    int32_t i;
    if (a == NULL || n < 2) {
        return;
    }
    ds_pcg32_seed(&rng, seed, stream);
    for (i = n - 1; i > 0; i--) {
        uint32_t j = ds_pcg32_below(&rng, (uint32_t)(i + 1));
        int32_t tmp = a[i];
        a[i] = a[j];
        a[j] = tmp;
    }
}

typedef struct ds_prep_data_t {
    float *x;
    int32_t *y;
    int64_t rows;
    int64_t cap;
    int32_t features;
    int32_t classes;
} ds_prep_data_t;

static bool ds_prep_reserve(ds_prep_data_t *p, int64_t need)
{
    int64_t cap = p->cap == 0 ? 1024 : p->cap;
    float *x;
    int32_t *y;

    if (need <= p->cap) {
        return true;
    }
    while (cap < need) {
        if (cap > (INT64_MAX / 2)) {
            prep_err("csv prepare: row table overflow");
            return false;
        }
        cap *= 2;
    }
    if ((uint64_t)cap > (uint64_t)(SIZE_MAX / sizeof(float)) / (uint64_t)p->features) {
        prep_err("csv prepare: the feature table is too large");
        return false;
    }
    x = (float *)realloc(p->x, (size_t)cap * (size_t)p->features * sizeof(float));
    if (x == NULL) {
        prep_err("csv prepare: cannot grow the feature table");
        return false;
    }
    p->x = x;
    y = (int32_t *)realloc(p->y, (size_t)cap * sizeof(int32_t));
    if (y == NULL) {
        prep_err("csv prepare: cannot grow the label table");
        return false;
    }
    p->y = y;
    p->cap = cap;
    return true;
}

/* Read every row through the named reader so the prep path and the streaming
 * path agree on quoting, CRLF, missing values and class mapping. */
static bool ds_prep_read(const char *path, const char *const *feature_cols,
                         int32_t n_features, const char *target_col,
                         const char *const *label_names, int32_t n_labels,
                         ds_prep_data_t *out)
{
    kaze_dataset_t *d;
    int32_t i;

    d = dataset_csv_named_open(path, 1024, feature_cols, n_features, target_col,
                               label_names, n_labels);
    if (d == NULL) {
        prep_err("%s", dataset_error(NULL));
        return false;
    }
    out->features = dataset_feature_cols(d);
    out->classes = dataset_label_width(d);
    while (dataset_next_batch(d)) {
        int32_t nrows = dataset_batch_rows(d);
        kaze_tensor_t *x = dataset_batch_x(d);
        kaze_tensor_t *y = dataset_batch_y(d);
        int32_t r;
        if (!ds_prep_reserve(out, out->rows + nrows)) {
            dataset_close(d);
            return false;
        }
        if (x == NULL || y == NULL || nrows < 0) {
            prep_err("csv prepare: the reader produced no batch tensors");
            dataset_close(d);
            return false;
        }
        memcpy(out->x + (size_t)out->rows * (size_t)out->features, x->data,
               (size_t)nrows * (size_t)out->features * sizeof(float));
        for (r = 0; r < nrows; r++) {
            if (out->classes > 1) {
                const float *row = (const float *)y->data +
                                   (size_t)r * (size_t)out->classes;
                int32_t best = 0;
                float bestv = row[0];
                for (i = 1; i < out->classes; i++) {
                    if (row[i] > bestv) {
                        bestv = row[i];
                        best = i;
                    }
                }
                out->y[out->rows + r] = best;
            } else {
                const float *row = (const float *)y->data + (size_t)r;
                double v = (double)row[0];
                out->y[out->rows + r] = (int32_t)(v + (v >= 0.0 ? 0.5 : -0.5));
            }
        }
        out->rows += nrows;
    }
    if (dataset_error(d)[0] != '\0') {
        prep_err("%s", dataset_error(d));
        dataset_close(d);
        return false;
    }
    dataset_close(d);
    if (out->rows == 0) {
        prep_err("csv prepare: %s has no rows", path);
        return false;
    }
    for (i = 0; i < out->rows; i++) {
        int32_t f;
        for (f = 0; f < out->features; f++) {
            if (!isfinite(out->x[(size_t)i * (size_t)out->features + (size_t)f])) {
                prep_err("csv prepare: row %d feature %d is missing or non-finite; "
                         "clean the raw CSV before preparing it", (int)i + 1, (int)f + 1);
                return false;
            }
        }
    }
    for (i = 0; i < out->rows; i++) {
        if (out->y[i] < 0 || out->y[i] >= out->classes) {
            prep_err("csv prepare: label %d is outside the %d classes", out->y[i],
                     out->classes);
            return false;
        }
    }
    return true;
}

static bool ds_prep_stats(const ds_prep_data_t *p, const int32_t *idx, int32_t n,
                          double *means, double *stds)
{
    int32_t f;
    if (n < 1) {
        prep_err("csv prepare: the train split is empty");
        return false;
    }
    for (f = 0; f < p->features; f++) {
        double sum = 0.0;
        double var = 0.0;
        int32_t i;
        for (i = 0; i < n; i++) {
            sum += (double)p->x[(size_t)idx[i] * (size_t)p->features + (size_t)f];
        }
        means[f] = sum / (double)n;
        for (i = 0; i < n; i++) {
            double d = (double)p->x[(size_t)idx[i] * (size_t)p->features + (size_t)f] -
                       means[f];
            var += d * d;
        }
        stds[f] = sqrt(var / (double)n);
        if (!(stds[f] > 0.0) || !isfinite(stds[f])) {
            stds[f] = 1.0;
        }
    }
    return true;
}

static bool ds_buf_add(char **buf, size_t *cap, size_t *len, const char *text,
                       size_t n)
{
    size_t need = *len + n + 1u;
    char *p;
    if (need > *cap) {
        size_t next = *cap == 0u ? 8192u : *cap;
        while (next < need) {
            next *= 2u;
        }
        p = (char *)realloc(*buf, next);
        if (p == NULL) {
            prep_err("csv prepare: cannot grow the output buffer");
            return false;
        }
        *buf = p;
        *cap = next;
    }
    memcpy(*buf + *len, text, n);
    *len += n;
    (*buf)[*len] = '\0';
    return true;
}

static bool ds_prep_write(const char *path, const char *const *header,
                          int32_t n_header, const ds_prep_data_t *p,
                          const int32_t *idx, int32_t n, int32_t normalize,
                          const double *means, const double *stds)
{
    char *buf = NULL;
    size_t cap = 0;
    size_t len = 0;
    int32_t i, f;
    char num[64];

    for (f = 0; f < n_header; f++) {
        if (f > 0) {
            if (!ds_buf_add(&buf, &cap, &len, ",", 1u)) goto fail;
        }
        if (!ds_buf_add(&buf, &cap, &len, header[f], strlen(header[f]))) goto fail;
    }
    if (!ds_buf_add(&buf, &cap, &len, "\n", 1u)) goto fail;
    for (i = 0; i < n; i++) {
        int32_t src = idx[i];
        for (f = 0; f < p->features; f++) {
            double v = (double)p->x[(size_t)src * (size_t)p->features + (size_t)f];
            if (normalize != 0) {
                v = (v - means[f]) / stds[f];
            }
            if (v == 0.0) {
                v = 0.0; /* -0.000000 is not what f"{v:.6f}" intends */
            }
            (void)snprintf(num, sizeof num, "%.6f", v);
            if (!ds_buf_add(&buf, &cap, &len, num, strlen(num))) goto fail;
            if (!ds_buf_add(&buf, &cap, &len, ",", 1u)) goto fail;
        }
        (void)snprintf(num, sizeof num, "%d\n", p->y[src]);
        if (!ds_buf_add(&buf, &cap, &len, num, strlen(num))) goto fail;
    }
    if (!kaze_dir_ensure_parent(path)) {
        prep_err("%s", kaze_file_error());
        goto fail;
    }
    if (!kaze_file_write(path, buf, len)) {
        prep_err("%s", kaze_file_error());
        goto fail;
    }
    free(buf);
    return true;
fail:
    free(buf);
    return false;
}

bool dataset_prepare_csv(const char *in_path, const char *train_out,
                         const char *test_out,
                         const char *const *feature_cols, int32_t n_features,
                         const char *target_col,
                         const char *const *label_names, int32_t n_labels,
                         const char *const *header_out, int32_t n_header,
                         double test_fraction, int32_t stratify,
                         int32_t normalize, uint64_t seed,
                         int32_t *out_train_rows, int32_t *out_test_rows,
                         int32_t *out_classes, double *out_means,
                         double *out_stds)
{
    ds_prep_data_t data;
    double *means = NULL;
    double *stds = NULL;
    int32_t *idx = NULL;
    int32_t *train = NULL;
    int32_t *test = NULL;
    int32_t n_train = 0;
    int32_t n_test = 0;
    int32_t n_header_final = 0;
    const char *const *header = NULL;
    char **allocated_header = NULL;
    int32_t i, c;
    bool ok = false;

    memset(&data, 0, sizeof data);
    g_prepare_error[0] = '\0';
    if (in_path == NULL || train_out == NULL || test_out == NULL ||
        feature_cols == NULL || n_features < 1 || target_col == NULL ||
        n_labels < 0 || (n_labels > 0 && label_names == NULL) ||
        (header_out == NULL && n_header > 0)) {
        prep_err("csv prepare: missing path, feature list or target column");
        return false;
    }
    if (!(test_fraction >= 0.0) || test_fraction >= 1.0) {
        prep_err("csv prepare: test_fraction must be in [0, 1)");
        return false;
    }
    if (!ds_prep_read(in_path, feature_cols, n_features, target_col, label_names,
                      n_labels, &data)) {
        goto done;
    }
    if (header_out != NULL && n_header > 0 && n_header != data.features + 1) {
        prep_err("csv prepare: header_out has %d names for %d features plus a label",
                 n_header, data.features);
        goto done;
    }
    means = (double *)calloc((size_t)data.features, sizeof(double));
    stds = (double *)calloc((size_t)data.features, sizeof(double));
    idx = (int32_t *)malloc((size_t)data.rows * sizeof(int32_t));
    train = (int32_t *)malloc((size_t)data.rows * sizeof(int32_t));
    test = (int32_t *)malloc((size_t)data.rows * sizeof(int32_t));
    if (means == NULL || stds == NULL || idx == NULL || train == NULL ||
        test == NULL) {
        prep_err("csv prepare: cannot allocate the split tables");
        goto done;
    }
    for (i = 0; i < data.rows; i++) {
        idx[i] = i;
    }
    if (stratify != 0) {
        int32_t *counts = (int32_t *)calloc((size_t)data.classes, sizeof(int32_t));
        int32_t *start = (int32_t *)malloc((size_t)data.classes * sizeof(int32_t));
        int32_t *fill = (int32_t *)calloc((size_t)data.classes, sizeof(int32_t));
        int32_t *grouped = (int32_t *)malloc((size_t)data.rows * sizeof(int32_t));
        if (counts == NULL || start == NULL || fill == NULL || grouped == NULL) {
            free(counts);
            free(start);
            free(fill);
            free(grouped);
            prep_err("csv prepare: cannot allocate the stratified split");
            goto done;
        }
        for (i = 0; i < data.rows; i++) {
            counts[data.y[i]]++;
        }
        start[0] = 0;
        for (c = 1; c < data.classes; c++) {
            start[c] = start[c - 1] + counts[c - 1];
        }
        for (i = 0; i < data.rows; i++) {
            int32_t cls = data.y[i];
            grouped[start[cls] + fill[cls]] = i;
            fill[cls]++;
        }
        for (c = 0; c < data.classes; c++) {
            int32_t count = counts[c];
            int32_t take;
            int32_t k;
            ds_shuffle_i32(grouped + start[c], count, seed, (uint64_t)(0x9e37u + c));
            take = (int32_t)((double)count * test_fraction + 1e-9);
            if (take > count) take = count;
            if (test_fraction > 0.0 && take == 0 && count >= 2) take = 1;
            for (k = 0; k < take; k++) {
                test[n_test++] = grouped[start[c] + k];
            }
            for (k = take; k < count; k++) {
                train[n_train++] = grouped[start[c] + k];
            }
        }
        free(counts);
        free(start);
        free(fill);
        free(grouped);
    } else {
        int32_t take;
        ds_shuffle_i32(idx, (int32_t)data.rows, seed, UINT64_C(0x5eed));
        take = (int32_t)((double)data.rows * test_fraction + 1e-9);
        if (take > data.rows) take = (int32_t)data.rows;
        if (test_fraction > 0.0 && take == 0 && data.rows >= 2) take = 1;
        for (i = 0; i < take; i++) {
            test[n_test++] = idx[i];
        }
        for (i = take; i < data.rows; i++) {
            train[n_train++] = idx[i];
        }
    }
    ds_shuffle_i32(train, n_train, seed, UINT64_C(0x7ea1));
    ds_shuffle_i32(test, n_test, seed, UINT64_C(0x7e57));
    if (!ds_prep_stats(&data, train, n_train, means, stds)) {
        goto done;
    }
    if (header_out != NULL && n_header > 0) {
        header = header_out;
        n_header_final = n_header;
    } else {
        allocated_header = (char **)malloc(((size_t)data.features + 1u) * sizeof(char *));
        if (allocated_header == NULL) {
            prep_err("csv prepare: cannot allocate the output header");
            goto done;
        }
        for (i = 0; i < data.features; i++) {
            allocated_header[i] = (char *)feature_cols[i];
        }
        allocated_header[data.features] = (char *)target_col;
        header = (const char *const *)allocated_header;
        n_header_final = data.features + 1;
    }
    if (!ds_prep_write(train_out, header, n_header_final, &data, train, n_train,
                       normalize, means, stds)) {
        goto done;
    }
    if (!ds_prep_write(test_out, header, n_header_final, &data, test, n_test,
                       normalize, means, stds)) {
        goto done;
    }
    if (out_train_rows != NULL) *out_train_rows = n_train;
    if (out_test_rows != NULL) *out_test_rows = n_test;
    if (out_classes != NULL) *out_classes = data.classes;
    if (out_means != NULL) {
        memcpy(out_means, means, (size_t)data.features * sizeof(double));
    }
    if (out_stds != NULL) {
        memcpy(out_stds, stds, (size_t)data.features * sizeof(double));
    }
    ok = true;
done:
    free(allocated_header);
    free(data.x);
    free(data.y);
    free(means);
    free(stds);
    free(idx);
    free(train);
    free(test);
    return ok;
}

/* ------------------------------------------------------------------------- */
/* Token shard open                                                           */
/* ------------------------------------------------------------------------- */

static kaze_dataset_t *ds_tokens_open_impl(const char *path, int32_t batch,
                                           int32_t seq, int32_t width)
{
    kaze_dataset_t *d;
    int64_t size;
    int32_t w = 0;
    int32_t big_endian = 0;
    int64_t data_offset = 0;
    int64_t count = 0;
    bool npy = false;

    if (batch < 1 || seq < 1) {
        g_open_error[0] = '\0';
        ds_err(g_open_error, sizeof g_open_error,
               "tokens: batch and seq must be >= 1");
        return NULL;
    }
    d = ds_alloc(KAZE_DATASET_TOKENS, path);
    if (d == NULL) {
        return NULL;
    }
    d->fp = fopen(path, "rb");
    if (d->fp == NULL) {
        ds_err(g_open_error, sizeof g_open_error, "tokens: cannot open %s: %s", path,
               ds_strerror(errno));
        ds_free_fields(d);
        free(d);
        return NULL;
    }
    if (fseeko(d->fp, (off_t)0, SEEK_END) != 0) {
        size = -1;
    } else {
        off_t end = ftello(d->fp);
        size = (int64_t)end;
    }
    if (size < 0) {
        ds_err(g_open_error, sizeof g_open_error, "tokens: cannot size %s: %s", path,
               ds_strerror(errno));
        ds_free_fields(d);
        free(d);
        return NULL;
    }
    {
        unsigned char magic[6];
        if (fseek(d->fp, 0L, SEEK_SET) == 0 &&
            fread(magic, 1, sizeof magic, d->fp) == sizeof magic &&
            magic[0] == 0x93u && magic[1] == 'N' && magic[2] == 'U' &&
            magic[3] == 'M' && magic[4] == 'P' && magic[5] == 'Y') {
            npy = true;
        }
    }
    if (npy) {
        if (!ds_npy_header(d->fp, size, &w, &big_endian, &data_offset, &count,
                           d->error, sizeof d->error)) {
            ds_err(g_open_error, sizeof g_open_error, "tokens: %s: %s", path, d->error);
            ds_free_fields(d);
            free(d);
            return NULL;
        }
    } else {
        if (width == 2 || width == 4) {
            w = width;
        } else if (width == 0) {
            w = ds_token_width_from_name(path);
            if (w == 0) {
                w = ds_token_detect_width(d->fp, size, d->error, sizeof d->error);
                if (w == 0) {
                    ds_err(g_open_error, sizeof g_open_error, "tokens: %s: %s", path,
                           d->error);
                    ds_free_fields(d);
                    free(d);
                    return NULL;
                }
            }
        } else {
            ds_err(d->error, sizeof d->error,
                   "tokens: width must be 0 (auto), 2 or 4");
            ds_err(g_open_error, sizeof g_open_error, "tokens: %s: %s", path,
                   d->error);
            ds_free_fields(d);
            free(d);
            return NULL;
        }
        data_offset = 0;
        if (size % w != 0) {
            ds_err(g_open_error, sizeof g_open_error,
                   "tokens: %s is not a whole number of %" PRId32 "-byte tokens", path, w);
            ds_free_fields(d);
            free(d);
            return NULL;
        }
        count = size / w;
    }

    d->batch_size = batch;
    d->elem_width = w;
    d->big_endian = big_endian;
    d->seq = seq;
    d->data_offset = data_offset;
    d->n_tokens = count;
    d->n_windows = count >= (int64_t)seq + 1 ? (count - 1) / ((int64_t)seq + 1) : 0;
    d->num_records = d->n_windows;
    {
        int32_t slots = batch * 4;
        int64_t cap = d->n_windows;
        if (slots < DS_SHUFFLE_MIN_SLOTS) {
            slots = DS_SHUFFLE_MIN_SLOTS;
        }
        if ((int64_t)slots > cap) {
            slots = (int32_t)cap;
        }
        if (slots < 1) {
            slots = 1;
        }
        d->window_cap = slots;
        d->window_idx = (int64_t *)malloc((size_t)slots * sizeof(int64_t));
    }
    d->tok_scratch_bytes = (size_t)(seq + 1) * (size_t)w;
    d->tok_scratch = (unsigned char *)malloc(d->tok_scratch_bytes);
    if (d->window_idx == NULL || d->tok_scratch == NULL) {
        ds_err(g_open_error, sizeof g_open_error,
               "tokens: cannot allocate the shuffle window");
        ds_free_fields(d);
        free(d);
        return NULL;
    }
    d->seed = 0;
    ds_tokens_new_epoch(d);
    return d;
}

kaze_dataset_t *dataset_tokens_open(const char *path, int32_t batch, int32_t seq)
{
    return ds_tokens_open_impl(path, batch, seq, 0);
}

kaze_dataset_t *dataset_tokens_open_width(const char *path, int32_t batch,
                                          int32_t seq, int32_t width)
{
    return ds_tokens_open_impl(path, batch, seq, width);
}

/* ------------------------------------------------------------------------- */
/* JSONL open                                                                 */
/* ------------------------------------------------------------------------- */

kaze_dataset_t *dataset_jsonl_open(const char *path, int32_t batch)
{
    kaze_dataset_t *d;

    if (batch < 1) {
        g_open_error[0] = '\0';
        ds_err(g_open_error, sizeof g_open_error, "jsonl: batch must be >= 1");
        return NULL;
    }
    d = ds_alloc(KAZE_DATASET_JSONL, path);
    if (d == NULL) {
        return NULL;
    }
    d->fp = fopen(path, "rb");
    if (d->fp == NULL) {
        ds_err(g_open_error, sizeof g_open_error, "jsonl: cannot open %s: %s", path,
               ds_strerror(errno));
        ds_free_fields(d);
        free(d);
        return NULL;
    }
    d->batch_size = batch;
    d->line_off_cap = batch;
    d->line_off = (int32_t *)malloc((size_t)batch * sizeof(int32_t));
    if (d->line_off == NULL) {
        ds_err(g_open_error, sizeof g_open_error,
               "jsonl: cannot allocate the batch offsets");
        ds_free_fields(d);
        free(d);
        return NULL;
    }
    d->num_records = -1;
    if (!ds_jsonl_rewind(d)) {
        ds_err(g_open_error, sizeof g_open_error, "jsonl: %s: %s", path, d->error);
        ds_free_fields(d);
        free(d);
        return NULL;
    }
    return d;
}


/* ------------------------------------------------------------------------- */
/* JSONL -> targets open                                                      */
/* ------------------------------------------------------------------------- */

kaze_dataset_t *dataset_jsonl_targets_open(const char *path, int32_t batch,
                                           const char *features_field,
                                           const char *labels_field)
{
    kaze_dataset_t *d;
    int32_t width = 0, targets = 0;
    int64_t rows = 0;
    float scratch[4096];

    if (batch < 1 || features_field == NULL || features_field[0] == '\0' ||
        labels_field == NULL || labels_field[0] == '\0') {
        g_open_error[0] = '\0';
        ds_err(g_open_error, sizeof g_open_error,
               "jsonl targets: batch and both field names must be non-empty");
        return NULL;
    }
    d = ds_alloc(KAZE_DATASET_JSONL_TARGETS, path);
    if (d == NULL) {
        return NULL;
    }
    d->fp = fopen(path, "rb");
    if (d->fp == NULL) {
        ds_err(g_open_error, sizeof g_open_error,
               "jsonl targets: cannot open %s: %s", path, ds_strerror(errno));
        ds_free_fields(d);
        free(d);
        return NULL;
    }
    d->field = (char *)malloc(strlen(features_field) + 1u);
    d->label_field = (char *)malloc(strlen(labels_field) + 1u);
    d->line_off_cap = batch;
    d->line_off = (int32_t *)malloc((size_t)batch * sizeof(int32_t));
    if (d->field == NULL || d->label_field == NULL || d->line_off == NULL) {
        ds_err(g_open_error, sizeof g_open_error,
               "jsonl targets: cannot allocate the parser");
        ds_free_fields(d);
        free(d);
        return NULL;
    }
    memcpy(d->field, features_field, strlen(features_field) + 1u);
    memcpy(d->label_field, labels_field, strlen(labels_field) + 1u);

    /* One validating pass fixes the widths from the first record and rejects a
     * file whose later records disagree before any batch is produced. */
    for (;;) {
        const char *line = NULL;
        int32_t nf = 0, nl = 0;
        int r = ds_jsonl_read_line(d, &line);
        if (r < 0) {
            ds_err(g_open_error, sizeof g_open_error, "jsonl targets: %s: %s",
                   path, d->error);
            ds_free_fields(d);
            free(d);
            return NULL;
        }
        if (r == 0) {
            break;
        }
        if (ds_json_field_numbers(line, d->field, &d->jkey, scratch, 4096, &nf,
                                  d->error, sizeof d->error) != 1 || nf < 1) {
            ds_err(g_open_error, sizeof g_open_error,
                   "jsonl targets: %s record %" PRId64 ": %s", path, rows,
                   d->error[0] != '\0' ? d->error
                                       : "the feature field is missing");
            ds_free_fields(d);
            free(d);
            return NULL;
        }
        if (ds_json_field_numbers(line, d->label_field, &d->jkey, scratch, 4096,
                                  &nl, d->error, sizeof d->error) != 1 || nl < 1) {
            ds_err(g_open_error, sizeof g_open_error,
                   "jsonl targets: %s record %" PRId64 ": %s", path, rows,
                   d->error[0] != '\0' ? d->error
                                       : "the label field is missing");
            ds_free_fields(d);
            free(d);
            return NULL;
        }
        if (rows == 0) {
            width = nf;
            targets = nl;
        } else if (nf != width || nl != targets) {
            ds_err(g_open_error, sizeof g_open_error,
                   "jsonl targets: %s record %" PRId64 " has %" PRId32
                   " features and %" PRId32 " targets, the first record had %"
                   PRId32 " and %" PRId32,
                   path, rows, nf, nl, width, targets);
            ds_free_fields(d);
            free(d);
            return NULL;
        }
        rows++;
    }
    if (rows == 0) {
        ds_err(g_open_error, sizeof g_open_error,
               "jsonl targets: %s has no records", path);
        ds_free_fields(d);
        free(d);
        return NULL;
    }
    d->feature_cols = width;
    d->label_width = targets;
    d->batch_size = batch;
    d->num_records = rows;
    if (!ds_jsonl_rewind(d)) {
        ds_err(g_open_error, sizeof g_open_error, "jsonl targets: %s: %s", path,
               d->error);
        ds_free_fields(d);
        free(d);
        return NULL;
    }
    return d;
}

/* ------------------------------------------------------------------------- */
/* JSONL -> token windows open                                                */
/* ------------------------------------------------------------------------- */

/* Pre-flight the vocabulary so a wrong GGUF produces one clear message instead
 * of the tokenizer's own traps. The tokenizer only reads gpt2 byte-level BPE. */
static bool ds_jtok_check_gguf(kaze_gguf_t *g, const char *gguf_path)
{
    const char *model = NULL;
    const char **items = NULL;
    size_t count = 0;

    if (!kaze_gguf_meta_str(g, "tokenizer.ggml.model", &model) || model == NULL) {
        ds_err(g_open_error, sizeof g_open_error,
               "jsonl_tokens: %s has no tokenizer.ggml.model: it is not a tokenizer GGUF",
               gguf_path);
        return false;
    }
    if (strcmp(model, "gpt2") != 0) {
        ds_err(g_open_error, sizeof g_open_error,
               "jsonl_tokens: %s holds a '%s' tokenizer; only gpt2 byte-level BPE has an encoder",
               gguf_path, model);
        return false;
    }
    if (!kaze_gguf_meta_str_array(g, "tokenizer.ggml.tokens", &items, &count) ||
        count == 0) {
        ds_err(g_open_error, sizeof g_open_error,
               "jsonl_tokens: %s has no usable vocab (tokenizer.ggml.tokens is missing or empty)",
               gguf_path);
        return false;
    }
    if (!kaze_gguf_meta_str_array(g, "tokenizer.ggml.merges", &items, &count) ||
        count == 0) {
        ds_err(g_open_error, sizeof g_open_error,
               "jsonl_tokens: %s has no usable vocab (tokenizer.ggml.merges is missing or empty)",
               gguf_path);
        return false;
    }
    return true;
}

kaze_dataset_t *dataset_jsonl_tokens_open(const char *path, const char *gguf_path,
                                          int32_t batch, int32_t seq,
                                          const char *field)
{
    kaze_dataset_t *d;
    size_t len;

    g_open_error[0] = '\0';
    if (batch < 1 || seq < 1) {
        ds_err(g_open_error, sizeof g_open_error,
               "jsonl_tokens: batch and seq must be >= 1");
        return NULL;
    }
    if (gguf_path == NULL || gguf_path[0] == '\0') {
        ds_err(g_open_error, sizeof g_open_error,
               "jsonl_tokens: a GGUF vocabulary path is required");
        return NULL;
    }
    if (field == NULL || field[0] == '\0') {
        ds_err(g_open_error, sizeof g_open_error,
               "jsonl_tokens: a text field name is required");
        return NULL;
    }
    d = ds_alloc(KAZE_DATASET_JSONL_TOKENS, path);
    if (d == NULL) {
        return NULL;
    }
    d->fp = fopen(path, "rb");
    if (d->fp == NULL) {
        ds_err(g_open_error, sizeof g_open_error, "jsonl_tokens: cannot open %s: %s",
               path, ds_strerror(errno));
        ds_free_fields(d);
        free(d);
        return NULL;
    }
    len = strlen(gguf_path);
    d->gguf_path = (char *)malloc(len + 1u);
    len = strlen(field);
    d->field = (char *)malloc(len + 1u);
    if (d->gguf_path == NULL || d->field == NULL) {
        ds_err(g_open_error, sizeof g_open_error,
               "jsonl_tokens: cannot allocate the reader settings");
        ds_free_fields(d);
        free(d);
        return NULL;
    }
    memcpy(d->gguf_path, gguf_path, strlen(gguf_path) + 1u);
    memcpy(d->field, field, strlen(field) + 1u);

    /* The vocabulary lives for the whole handle: its tables point into the
     * GGUF mmap, so it gets its own arena that next_batch never touches. */
    if (!kaze_arena_init_heap(&d->meta_arena, 1024u * 1024u) ||
        !kaze_arena_init_heap(&d->tok_arena, 64u * 1024u)) {
        ds_err(g_open_error, sizeof g_open_error,
               "jsonl_tokens: cannot start the tokenizer arenas");
        ds_free_fields(d);
        free(d);
        return NULL;
    }
    d->gguf = kaze_gguf_open(&d->meta_arena, gguf_path);
    if (d->gguf == NULL) {
        ds_err(g_open_error, sizeof g_open_error,
               "jsonl_tokens: cannot read the GGUF vocabulary %s", gguf_path);
        ds_free_fields(d);
        free(d);
        return NULL;
    }
    if (!ds_jtok_check_gguf(d->gguf, gguf_path)) {
        ds_free_fields(d);
        free(d);
        return NULL;
    }
    d->tok = kaze_tokenizer_from_gguf(&d->meta_arena, d->gguf);
    if (d->tok == NULL) {
        ds_err(g_open_error, sizeof g_open_error,
               "jsonl_tokens: %s has no usable vocab (the tokenizer did not build)",
               gguf_path);
        ds_free_fields(d);
        free(d);
        return NULL;
    }
    /* A vocabulary without the byte-level alphabet cannot encode: every byte
     * would vanish and the batch would be empty rows shifting onto nothing. */
    {
        int32_t probe[4];
        size_t n_probe = 0;
        if (!kaze_tokenizer_encode(&d->tok_arena, d->tok, "a", probe, 4u, &n_probe) ||
            n_probe == 0u) {
            ds_err(g_open_error, sizeof g_open_error,
                   "jsonl_tokens: %s has no usable vocab (no byte-level token for 'a')",
                   gguf_path);
            ds_free_fields(d);
            free(d);
            return NULL;
        }
        kaze_arena_reset(&d->tok_arena);
    }

    d->batch_size = batch;
    d->seq = seq;
    d->num_records = -1; /* unknown without consuming the stream */
    d->tokq_cap = seq + 1 < 64 ? 64 : seq + 1;
    d->tokq = (int32_t *)malloc((size_t)d->tokq_cap * sizeof(int32_t));
    if (d->tokq == NULL) {
        ds_err(g_open_error, sizeof g_open_error,
               "jsonl_tokens: cannot allocate the token queue");
        ds_free_fields(d);
        free(d);
        return NULL;
    }
    if (!ds_jtok_rewind(d)) {
        ds_err(g_open_error, sizeof g_open_error, "jsonl_tokens: %s: %s", path, d->error);
        ds_free_fields(d);
        free(d);
        return NULL;
    }
    return d;
}

/* ------------------------------------------------------------------------- */
/* Image directory open                                                       */
/* ------------------------------------------------------------------------- */

kaze_dataset_t *dataset_images_open(const char *path, int32_t batch,
                                    int32_t channels, int32_t height,
                                    int32_t width)
{
    kaze_dataset_t *d;
    DIR *dir;
    struct dirent *entry;
    size_t dir_len;

    if (batch < 1 || height < 1 || width < 1 ||
        (channels != 1 && channels != 3)) {
        g_open_error[0] = '\0';
        ds_err(g_open_error, sizeof g_open_error,
               "images: batch/height/width must be >= 1 and channels must be 1 or 3");
        return NULL;
    }
    d = ds_alloc(KAZE_DATASET_IMAGES, path);
    if (d == NULL) {
        return NULL;
    }
    dir = opendir(path);
    if (dir == NULL) {
        ds_err(g_open_error, sizeof g_open_error, "images: cannot open directory %s: %s",
               path, ds_strerror(errno));
        ds_free_fields(d);
        free(d);
        return NULL;
    }
    while ((entry = readdir(dir)) != NULL) {
        if (!ds_image_name(entry->d_name)) {
            continue;
        }
        if (ds_ci_suffix(entry->d_name, ".idx")) {
            char full[4096];
            char rec[512];
            int64_t count, k;
            int nw = snprintf(full, sizeof full, "%s/%s", path, entry->d_name);
            if (nw < 0 || (size_t)nw >= sizeof full) {
                ds_err(g_open_error, sizeof g_open_error,
                       "images: directory path is too long");
                (void)closedir(dir);
                ds_free_fields(d);
                free(d);
                return NULL;
            }
            count = ds_idx_file_count(full);
            if (count < 1) {
                ds_err(g_open_error, sizeof g_open_error,
                       "images: %s is not a valid IDX file", entry->d_name);
                (void)closedir(dir);
                ds_free_fields(d);
                free(d);
                return NULL;
            }
            for (k = 0; k < count; k++) {
                int nr = snprintf(rec, sizeof rec, "%s#%lld", entry->d_name,
                                  (long long)k);
                if (nr < 0 || (size_t)nr >= sizeof rec || !ds_add_name(d, rec)) {
                    ds_err(g_open_error, sizeof g_open_error,
                           "images: cannot record the IDX listing");
                    (void)closedir(dir);
                    ds_free_fields(d);
                    free(d);
                    return NULL;
                }
            }
        } else if (!ds_add_name(d, entry->d_name)) {
            ds_err(g_open_error, sizeof g_open_error,
                   "images: cannot record the directory listing");
            (void)closedir(dir);
            ds_free_fields(d);
            free(d);
            return NULL;
        }
    }
    (void)closedir(dir);
    if (d->name_count == 0) {
        ds_err(g_open_error, sizeof g_open_error,
               "images: %s contains no supported image files", path);
        ds_free_fields(d);
        free(d);
        return NULL;
    }
    qsort(d->names, (size_t)d->name_count, sizeof *d->names, ds_name_cmp);
    d->order = (int32_t *)malloc((size_t)d->name_count * sizeof(int32_t));
    if (d->order == NULL) {
        ds_err(g_open_error, sizeof g_open_error, "images: cannot allocate the epoch order");
        ds_free_fields(d);
        free(d);
        return NULL;
    }
    d->batch_size = batch;
    d->channels = channels;
    d->height = height;
    d->width = width;
    d->row_scratch_bytes = (size_t)width * (size_t)channels * 2u;
    d->row_scratch = (unsigned char *)malloc(d->row_scratch_bytes);
    dir_len = strlen(path);
    d->pathbuf_cap = dir_len + d->name_max + 2u;
    d->pathbuf = (char *)malloc(d->pathbuf_cap);
    d->dir_path = (char *)malloc(dir_len + 1u);
    if (d->row_scratch == NULL || d->pathbuf == NULL || d->dir_path == NULL) {
        ds_err(g_open_error, sizeof g_open_error, "images: cannot allocate the reader buffers");
        ds_free_fields(d);
        free(d);
        return NULL;
    }
    memcpy(d->dir_path, path, dir_len + 1u);
    d->num_records = d->name_count;
    ds_images_new_epoch(d);
    return d;
}
