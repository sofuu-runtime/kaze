/* test_dataset.c — gate 19.3 / 19.4 harness for the streaming readers and
 * the SafeTensors round trip.
 *
 * Two modes:
 *   ./test_dataset [workdir]        build fixtures in workdir, run every check,
 *                                   print PASS/FAIL lines and the peak RSS of the
 *                                   200k-row streaming pass.
 *   ./test_dataset --dump-* ...     print parsed batches as hex floats so
 *                                   scripts/phase19/parity_dataset.py can compare
 *                                   Kaze's values against numpy.
 *
 * Check style: every CHECK records a pass or a failure and the harness exits
 * non-zero if anything failed, so a single miss is visible in CI output and in
 * the process status.
 */
#include "kaze_dataset.h"
#include "kaze_safetensors.h"

#include <dirent.h>
#include <errno.h>
#include <inttypes.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

static int g_pass = 0;
static int g_fail = 0;

static void check_impl(int ok, const char *expr, const char *file, int line,
                       const char *fmt, ...)
{
    if (ok) {
        g_pass++;
        printf("ok   %s\n", expr);
    } else {
        g_fail++;
        printf("FAIL %s (%s:%d)", expr, file, line);
        if (fmt != NULL && fmt[0] != '\0') {
            va_list ap;
            printf(": ");
            va_start(ap, fmt);
            vprintf(fmt, ap);
            va_end(ap);
        }
        printf("\n");
    }
    fflush(stdout);
}

#define CHECK(cond) check_impl((cond) != 0, #cond, __FILE__, __LINE__, NULL)
#define CHECK_MSG(cond, ...) \
    check_impl((cond) != 0, #cond, __FILE__, __LINE__, "" __VA_ARGS__)

static double peak_rss_mb(void)
{
    struct rusage ru;

    if (getrusage(RUSAGE_SELF, &ru) != 0) {
        return -1.0;
    }
#if defined(__APPLE__)
    return (double)ru.ru_maxrss / (1024.0 * 1024.0);
#else
    return (double)ru.ru_maxrss / 1024.0;
#endif
}

static int ensure_dir(const char *path)
{
    if (mkdir(path, 0777) == 0 || errno == EEXIST) {
        return 0;
    }
    fprintf(stderr, "test_dataset: cannot create %s: %s\n", path, strerror(errno));
    return -1;
}

static void path_join(char *out, size_t cap, const char *dir, const char *name)
{
    (void)snprintf(out, cap, "%s/%s", dir, name);
}

static void put_f32(float v)
{
    if (isnan(v)) {
        fputs("nan", stdout);
    } else if (isinf(v)) {
        fputs(v > 0.0f ? "inf" : "-inf", stdout);
    } else {
        printf("%a", (double)v);
    }
}

/* ------------------------------------------------------------------------- */
/* Small tensor factory for the SafeTensors tests                            */
/* ------------------------------------------------------------------------- */

static kaze_tensor_t *mk_tensor(kaze_arena_t *arena, const float *values,
                                int32_t rank, const int64_t *shape,
                                const char *name)
{
    kaze_tensor_t *t;
    int64_t numel = 1;
    int64_t step = 1;
    int32_t i;
    size_t bytes;

    t = (kaze_tensor_t *)kmalloc(arena, sizeof *t);
    if (t == NULL) {
        return NULL;
    }
    memset(t, 0, sizeof *t);
    for (i = 0; i < rank; i++) {
        numel *= shape[i];
    }
    bytes = (size_t)numel * sizeof(float);
    t->dtype = KAZE_DTYPE_F32;
    t->rank = rank;
    for (i = rank - 1; i >= 0; i--) {
        t->shape[i] = shape[i];
        t->strides[i] = step;
        step *= shape[i];
    }
    t->nbytes = bytes;
    t->data = kmalloc(arena, bytes);
    if (t->data == NULL) {
        return NULL;
    }
    memcpy(t->data, values, bytes);
    if (name != NULL) {
        size_t len = strlen(name);
        char *copy = (char *)kmalloc(arena, len + 1u);
        if (copy == NULL) {
            return NULL;
        }
        memcpy(copy, name, len + 1u);
        t->name = copy;
    }
    return t;
}

/* ------------------------------------------------------------------------- */
/* Fixture writers                                                           */
/* ------------------------------------------------------------------------- */

static int write_text(const char *path, const char *text)
{
    FILE *fp = fopen(path, "wb");
    size_t len = strlen(text);
    int ok;

    if (fp == NULL) {
        fprintf(stderr, "cannot create %s: %s\n", path, strerror(errno));
        return -1;
    }
    ok = fwrite(text, 1, len, fp) == len;
    if (fclose(fp) != 0) {
        ok = 0;
    }
    return ok ? 0 : -1;
}

static int write_token_shard(const char *path, const uint32_t *tokens, size_t n,
                             int width)
{
    FILE *fp = fopen(path, "wb");
    size_t i;

    if (fp == NULL) {
        fprintf(stderr, "cannot create %s: %s\n", path, strerror(errno));
        return -1;
    }
    for (i = 0; i < n; i++) {
        unsigned char b[4];
        uint32_t v = tokens[i];
        if (width == 2) {
            b[0] = (unsigned char)(v & 0xffu);
            b[1] = (unsigned char)((v >> 8) & 0xffu);
            if (fwrite(b, 1, 2, fp) != 2) {
                (void)fclose(fp);
                return -1;
            }
        } else {
            b[0] = (unsigned char)(v & 0xffu);
            b[1] = (unsigned char)((v >> 8) & 0xffu);
            b[2] = (unsigned char)((v >> 16) & 0xffu);
            b[3] = (unsigned char)((v >> 24) & 0xffu);
            if (fwrite(b, 1, 4, fp) != 4) {
                (void)fclose(fp);
                return -1;
            }
        }
    }
    return fclose(fp) == 0 ? 0 : -1;
}

/* Write a v1.0 .npy file of little-endian uint16 with numpy's 64-byte rule. */
static int write_tokens_npy(const char *path, const uint16_t *tokens, size_t n)
{
    char header[128];
    char dict[128];
    size_t dict_len;
    size_t pad;
    unsigned char pre[10];
    FILE *fp;
    size_t i;

    (void)snprintf(dict, sizeof dict,
                   "{'descr': '<u2', 'fortran_order': False, 'shape': (%zu,), }",
                   n);
    dict_len = strlen(dict);
    pad = 64u - ((10u + dict_len + 1u) % 64u);
    if (pad == 64u) {
        pad = 0u;
    }
    (void)snprintf(header, sizeof header, "%s", dict);
    memset(header + dict_len, ' ', pad);
    header[dict_len + pad] = '\n';
    header[dict_len + pad + 1u] = '\0';
    {
        size_t header_len = dict_len + pad + 1u;
        if (10u + header_len != ((10u + header_len + 63u) / 64u) * 64u) {
            fprintf(stderr, "npy header alignment bug\n");
            return -1;
        }
        pre[0] = 0x93u;
        memcpy(pre + 1, "NUMPY", 5);
        pre[6] = 1;
        pre[7] = 0;
        pre[8] = (unsigned char)(header_len & 0xffu);
        pre[9] = (unsigned char)((header_len >> 8) & 0xffu);
    }
    fp = fopen(path, "wb");
    if (fp == NULL) {
        fprintf(stderr, "cannot create %s: %s\n", path, strerror(errno));
        return -1;
    }
    if (fwrite(pre, 1, sizeof pre, fp) != sizeof pre ||
        fwrite(header, 1, strlen(header), fp) != strlen(header)) {
        (void)fclose(fp);
        return -1;
    }
    for (i = 0; i < n; i++) {
        unsigned char b[2];
        b[0] = (unsigned char)(tokens[i] & 0xffu);
        b[1] = (unsigned char)((tokens[i] >> 8) & 0xffu);
        if (fwrite(b, 1, 2, fp) != 2) {
            (void)fclose(fp);
            return -1;
        }
    }
    return fclose(fp) == 0 ? 0 : -1;
}

static int write_ppm(const char *path, int32_t width, int32_t height,
                     const unsigned char *rgb)
{
    FILE *fp = fopen(path, "wb");
    char header[64];
    int n;

    if (fp == NULL) {
        fprintf(stderr, "cannot create %s: %s\n", path, strerror(errno));
        return -1;
    }
    n = snprintf(header, sizeof header, "P6\n%d %d\n255\n", width, height);
    if (fwrite(header, 1, (size_t)n, fp) != (size_t)n) {
        (void)fclose(fp);
        return -1;
    }
    if (fwrite(rgb, 1, (size_t)width * (size_t)height * 3u, fp) !=
        (size_t)width * (size_t)height * 3u) {
        (void)fclose(fp);
        return -1;
    }
    return fclose(fp) == 0 ? 0 : -1;
}

/* ------------------------------------------------------------------------- */
/* Self tests                                                                */
/* ------------------------------------------------------------------------- */

static int collect_labels(kaze_dataset_t *d, int32_t *labels, int32_t cap,
                          int32_t *count)
{
    int32_t n = 0;
    bool first = true;

    while (dataset_next_batch(d)) {
        const kaze_tensor_t *y = dataset_batch_y(d);
        int32_t rows = dataset_batch_rows(d);
        int32_t i;
        if (y == NULL || rows <= 0) {
            return -1;
        }
        if (!first && rows > 0) {
            /* batches after the first keep coming; nothing special to do */
        }
        first = false;
        for (i = 0; i < rows; i++) {
            if (n < cap) {
                labels[n] = (int32_t)((const float *)y->data)[i];
            }
            n++;
        }
    }
    if (dataset_error(d)[0] != '\0') {
        return -1;
    }
    *count = n;
    return 0;
}

static void test_csv_quoted_missing(const char *work)
{
    char path[512];
    kaze_dataset_t *d;
    kaze_tensor_t *x;
    kaze_tensor_t *y;
    int32_t rows;
    int32_t label;
    bool saw_zero = false;
    bool saw_one = false;
    bool saw_two = false;

    path_join(path, sizeof path, work, "csv_quoted.csv");
    CHECK(write_text(path,
                     "f0,f1,label\n"
                     "1.5,2.5,0\n"
                     "\"a, b\",4.5,1\n"
                     "7.5,,2\n") == 0);

    d = dataset_csv_open(path, 8, 2, 2);
    CHECK_MSG(d != NULL, "open failed: %s", dataset_error(NULL));
    if (d == NULL) {
        return;
    }
    CHECK(dataset_num_records(d) == 3);
    CHECK(dataset_label_width(d) == 1);
    CHECK(dataset_feature_cols(d) == 2);
    CHECK(dataset_batch_rows(d) == 0);
    CHECK(dataset_batch_x(d) == NULL);

    CHECK(dataset_next_batch(d));
    rows = dataset_batch_rows(d);
    CHECK(rows == 3);
    x = dataset_batch_x(d);
    y = dataset_batch_y(d);
    CHECK(x != NULL && y != NULL);
    if (x != NULL && y != NULL) {
        CHECK(x->dtype == KAZE_DTYPE_F32);
        CHECK(x->rank == 2 && x->shape[0] == 3 && x->shape[1] == 2);
        CHECK(y->rank == 2 && y->shape[0] == 3 && y->shape[1] == 1);
        {
            const float *xv = (const float *)x->data;
            const float *yv = (const float *)y->data;
            int32_t i;
            for (i = 0; i < rows; i++) {
                float a = xv[i * 2];
                float b = xv[i * 2 + 1];
                label = (int32_t)yv[i];
                if (label == 0) {
                    saw_zero = true;
                    CHECK_MSG(fabsf(a - 1.5f) < 1e-6f && fabsf(b - 2.5f) < 1e-6f,
                              "row 0 is (%g, %g)", (double)a, (double)b);
                } else if (label == 1) {
                    saw_one = true;
                    CHECK_MSG(isnan(a), "quoted-comma field should be NaN, got %g",
                              (double)a);
                    CHECK_MSG(fabsf(b - 4.5f) < 1e-6f,
                              "quoted comma shifted the columns: f1 is %g",
                              (double)b);
                } else if (label == 2) {
                    saw_two = true;
                    CHECK_MSG(fabsf(a - 7.5f) < 1e-6f, "row 2 f0 is %g", (double)a);
                    CHECK_MSG(isnan(b), "missing value should be NaN, got %g",
                              (double)b);
                }
            }
        }
    }
    CHECK(saw_zero && saw_one && saw_two);
    CHECK(dataset_records_seen(d) == 3);
    CHECK(!dataset_next_batch(d));
    CHECK_MSG(dataset_error(d)[0] == '\0', "unexpected error: %s", dataset_error(d));
    dataset_close(d);
}

static void test_csv_crlf_and_embedded_newline(const char *work)
{
    char path[512];
    kaze_dataset_t *d;
    kaze_tensor_t *x;
    kaze_tensor_t *y;
    int32_t rows;

    path_join(path, sizeof path, work, "csv_crlf.csv");
    CHECK(write_text(path,
                     "f0,note,label\r\n"
                     "1.5,\"line one\nline two\",7\r\n"
                     "2.5,\"plain\",8\r\n") == 0);
    d = dataset_csv_open(path, 8, 1, 2);
    CHECK_MSG(d != NULL, "CRLF open failed: %s", dataset_error(NULL));
    if (d == NULL) {
        return;
    }
    CHECK(dataset_num_records(d) == 2);
    CHECK(dataset_next_batch(d));
    rows = dataset_batch_rows(d);
    CHECK(rows == 2);
    x = dataset_batch_x(d);
    y = dataset_batch_y(d);
    CHECK(x != NULL && y != NULL);
    if (x != NULL && y != NULL) {
        const float *xv = (const float *)x->data;
        const float *yv = (const float *)y->data;
        int32_t i;
        bool seen7 = false;
        bool seen8 = false;
        for (i = 0; i < rows; i++) {
            if ((int32_t)yv[i] == 7) {
                seen7 = true;
                CHECK_MSG(xv[i] == 1.5f, "CRLF row f0 = %g", (double)xv[i]);
            } else if ((int32_t)yv[i] == 8) {
                seen8 = true;
                CHECK_MSG(xv[i] == 2.5f, "CRLF row f0 = %g", (double)xv[i]);
            }
        }
        CHECK_MSG(seen7 && seen8,
                  "the record with an embedded newline was lost (7=%d 8=%d)",
                  (int)seen7, (int)seen8);
    }
    CHECK(!dataset_next_batch(d));
    CHECK(dataset_error(d)[0] == '\0');
    dataset_close(d);
}

static void test_csv_onehot(const char *work)
{
    char path[512];
    kaze_dataset_t *d;

    path_join(path, sizeof path, work, "csv_onehot.csv");
    CHECK(write_text(path,
                     "f0,f1,cls\n"
                     "1,2,0\n"
                     "3,4,2\n"
                     "5,6,1\n") == 0);
    d = dataset_csv_open(path, 8, 2, -1);
    CHECK_MSG(d != NULL, "one-hot open failed: %s", dataset_error(NULL));
    if (d == NULL) {
        return;
    }
    CHECK(dataset_label_width(d) == 3);
    CHECK(dataset_next_batch(d));
    CHECK(dataset_batch_rows(d) == 3);
    {
        const kaze_tensor_t *x = dataset_batch_x(d);
        const kaze_tensor_t *y = dataset_batch_y(d);
        int32_t i;
        int32_t c;
        int32_t seen_classes = 0;
        CHECK(x != NULL && y != NULL);
        if (x == NULL || y == NULL) {
            return;
        }
        CHECK(y->shape[0] == 3 && y->shape[1] == 3);
        for (i = 0; i < 3; i++) {
            const float *yv = (const float *)y->data + (size_t)i * 3u;
            int32_t argmax = -1;
            int ones = 0;
            for (c = 0; c < 3; c++) {
                if (yv[c] == 1.0f) {
                    ones++;
                    argmax = c;
                } else if (yv[c] != 0.0f) {
                    CHECK_MSG(0, "one-hot value %g", (double)yv[c]);
                }
            }
            CHECK(ones == 1);
            seen_classes++;
            {
                const float *xv = (const float *)x->data + (size_t)i * 2u;
                float f0 = xv[0];
                float f1 = xv[1];
                float want0 = (float)(2 * argmax + 1);
                if (argmax == 2) {
                    want0 = 3.0f;
                } else if (argmax == 1) {
                    want0 = 5.0f;
                }
                CHECK_MSG(fabsf(f0 - want0) < 1e-6f && fabsf(f1 - (want0 + 1.0f)) < 1e-6f,
                          "class %d row is (%g, %g)", argmax, (double)f0, (double)f1);
            }
        }
        CHECK(seen_classes == 3);
    }
    dataset_close(d);
}

static void test_csv_partial_batches(const char *work)
{
    char path[512];
    kaze_dataset_t *d;
    int32_t total = 0;
    int32_t batch_no = 0;

    path_join(path, sizeof path, work, "csv_onehot.csv");
    d = dataset_csv_open(path, 2, 2, -1);
    CHECK_MSG(d != NULL, "open failed: %s", dataset_error(NULL));
    if (d == NULL) {
        return;
    }
    while (dataset_next_batch(d)) {
        int32_t rows = dataset_batch_rows(d);
        const kaze_tensor_t *x = dataset_batch_x(d);
        const kaze_tensor_t *y = dataset_batch_y(d);
        CHECK(x != NULL && y != NULL);
        if (x == NULL || y == NULL) {
            break;
        }
        CHECK(x->shape[0] == rows);
        CHECK(y->shape[0] == rows);
        CHECK(x->nbytes == (size_t)rows * 2u * sizeof(float));
        total += rows;
        batch_no++;
    }
    CHECK_MSG(batch_no == 2, "expected 2 batches, saw %d", batch_no);
    CHECK_MSG(total == 3, "expected 3 rows across the epoch, saw %d", total);
    CHECK(dataset_error(d)[0] == '\0');
    CHECK(dataset_records_seen(d) == 3);
    dataset_close(d);
}

static void test_csv_shuffle(const char *work)
{
    char path[512];
    char line[128];
    FILE *fp;
    kaze_dataset_t *d;
    int32_t first[64];
    int32_t again[64];
    int32_t other[64];
    int32_t n_first = 0;
    int32_t n_again = 0;
    int32_t n_other = 0;
    int32_t i;
    bool same = true;
    bool differs = false;
    int32_t seen[64];
    bool identity = true;

    path_join(path, sizeof path, work, "csv_shuffle.csv");
    fp = fopen(path, "wb");
    CHECK_MSG(fp != NULL, "cannot create %s", path);
    if (fp == NULL) {
        return;
    }
    fputs("id,v,label\n", fp);
    for (i = 0; i < 40; i++) {
        (void)snprintf(line, sizeof line, "%d,%d.5,%d\n", i, i + 1, i);
        fputs(line, fp);
    }
    CHECK(fclose(fp) == 0);

    d = dataset_csv_open(path, 8, 2, 2);
    CHECK_MSG(d != NULL, "shuffle open failed: %s", dataset_error(NULL));
    if (d == NULL) {
        return;
    }
    CHECK(dataset_num_records(d) == 40);
    CHECK(dataset_reset(d, 42u));
    CHECK(collect_labels(d, first, 64, &n_first) == 0);
    CHECK(n_first == 40);
    CHECK(dataset_reset(d, 42u));
    CHECK(collect_labels(d, again, 64, &n_again) == 0);
    CHECK(dataset_reset(d, 43u));
    CHECK(collect_labels(d, other, 64, &n_other) == 0);

    CHECK(n_again == 40 && n_other == 40);
    for (i = 0; i < 40 && i < n_first; i++) {
        if (first[i] != again[i]) {
            same = false;
        }
        if (first[i] != other[i]) {
            differs = true;
        }
        if (first[i] != i) {
            identity = false;
        }
    }
    CHECK_MSG(same, "the same seed produced a different epoch order");
    CHECK_MSG(differs, "a different seed produced the same epoch order");
    CHECK_MSG(!identity, "the epoch was not shuffled at all");

    /* Every row appears exactly once per epoch. */
    for (i = 0; i < 40; i++) {
        seen[i] = 0;
    }
    for (i = 0; i < n_first; i++) {
        if (first[i] < 0 || first[i] >= 40) {
            CHECK_MSG(0, "label %d out of range", first[i]);
            continue;
        }
        seen[first[i]]++;
    }
    {
        int32_t dup = 0;
        int32_t missing = 0;
        for (i = 0; i < 40; i++) {
            if (seen[i] == 0) {
                missing++;
            } else if (seen[i] > 1) {
                dup++;
            }
        }
        CHECK_MSG(dup == 0, "%d rows were emitted twice", dup);
        CHECK_MSG(missing == 0, "%d rows were never emitted", missing);
    }
    dataset_close(d);
}

static void test_tokens(const char *work)
{
    char path16[512];
    char path32[512];
    char pathnpy[512];
    uint32_t tokens16[128];
    uint32_t tokens32[128];
    uint16_t tokensnpy[128];
    kaze_dataset_t *d;
    int32_t i;

    for (i = 0; i < 128; i++) {
        tokens16[i] = (uint32_t)i;
        tokens32[i] = (uint32_t)(40000 + i);
        tokensnpy[i] = (uint16_t)i;
    }
    path_join(path16, sizeof path16, work, "tokens_u16.bin");
    path_join(path32, sizeof path32, work, "tokens_u32.bin");
    path_join(pathnpy, sizeof pathnpy, work, "tokens.npy");
    CHECK(write_token_shard(path16, tokens16, 128, 2) == 0);
    CHECK(write_token_shard(path32, tokens32, 128, 4) == 0);
    CHECK(write_tokens_npy(pathnpy, tokensnpy, 128) == 0);

    d = dataset_tokens_open_width(path16, 4, 4, 2);
    CHECK_MSG(d != NULL, "u16 open failed: %s", dataset_error(NULL));
    if (d != NULL) {
        int32_t batches = 0;
        int32_t starts[32];
        int32_t n_starts = 0;
        bool shift_ok = true;
        bool shape_ok = true;
        CHECK(dataset_num_records(d) == 25);
        while (dataset_next_batch(d)) {
            const kaze_tensor_t *x = dataset_batch_x(d);
            const kaze_tensor_t *y = dataset_batch_y(d);
            int32_t rows = dataset_batch_rows(d);
            int32_t r;
            if (x == NULL || y == NULL) {
                shape_ok = false;
                break;
            }
            if (x->rank != 2 || x->shape[1] != 4 || y->rank != 2 || y->shape[1] != 4) {
                shape_ok = false;
            }
            for (r = 0; r < rows; r++) {
                const float *xv = (const float *)x->data + (size_t)r * 4u;
                const float *yv = (const float *)y->data + (size_t)r * 4u;
                int32_t k;
                if (n_starts < 32) {
                    starts[n_starts++] = (int32_t)xv[0];
                }
                for (k = 0; k < 3; k++) {
                    if (xv[k + 1] != xv[k] + 1.0f) {
                        shift_ok = false;
                    }
                }
                for (k = 0; k < 4; k++) {
                    if (yv[k] != xv[k] + 1.0f) {
                        shift_ok = false;
                    }
                }
            }
            batches++;
        }
        CHECK(shape_ok);
        CHECK_MSG(shift_ok, "token windows are not shifted by one");
        CHECK_MSG(batches == 7, "expected 7 batches, saw %d", batches);
        CHECK(dataset_records_seen(d) == 25);
        CHECK(dataset_error(d)[0] == '\0');
        {
            int32_t sorted[32];
            int32_t j;
            bool cover = true;
            for (j = 0; j < n_starts; j++) {
                sorted[j] = starts[j];
            }
            for (j = 1; j < n_starts; j++) {
                int32_t key = sorted[j];
                int32_t k = j - 1;
                while (k >= 0 && sorted[k] > key) {
                    sorted[k + 1] = sorted[k];
                    k--;
                }
                sorted[k + 1] = key;
            }
            for (j = 0; j < n_starts; j++) {
                if (sorted[j] != j * 5) {
                    cover = false;
                }
            }
            CHECK_MSG(cover && n_starts == 25, "windows do not cover the shard");
        }
        dataset_close(d);
    }

    d = dataset_tokens_open_width(path32, 2, 4, 4);
    CHECK_MSG(d != NULL, "u32 open failed: %s", dataset_error(NULL));
    if (d != NULL) {
        CHECK(dataset_num_records(d) == 25);
        CHECK(dataset_next_batch(d));
        {
            const kaze_tensor_t *x = dataset_batch_x(d);
            const kaze_tensor_t *y = dataset_batch_y(d);
            int32_t rows = dataset_batch_rows(d);
            int32_t r;
            bool ok = true;
            for (r = 0; r < rows; r++) {
                const float *xv = (const float *)x->data + (size_t)r * 4u;
                const float *yv = (const float *)y->data + (size_t)r * 4u;
                int32_t k;
                for (k = 0; k < 4; k++) {
                    if (yv[k] != xv[k] + 1.0f || xv[0] < 40000.0f ||
                        xv[0] > 40000.0f + 128.0f) {
                        ok = false;
                    }
                }
            }
            CHECK_MSG(ok, "u32 shard values or shifting are wrong");
        }
        dataset_close(d);
    }

    d = dataset_tokens_open(path16, 4, 4);
    CHECK_MSG(d != NULL, "u16 auto-width open failed: %s", dataset_error(NULL));
    if (d != NULL) {
        CHECK(dataset_num_records(d) == 25);
        CHECK(dataset_next_batch(d));
        CHECK(dataset_batch_rows(d) == 4);
        dataset_close(d);
    }

    d = dataset_tokens_open(path32, 4, 4);
    CHECK_MSG(d != NULL, "u32 auto-width open failed: %s", dataset_error(NULL));
    if (d != NULL) {
        CHECK(dataset_num_records(d) == 25);
        dataset_close(d);
    }

    d = dataset_tokens_open(pathnpy, 4, 4);
    CHECK_MSG(d != NULL, "npy open failed: %s", dataset_error(NULL));
    if (d != NULL) {
        CHECK(dataset_num_records(d) == 25);
        CHECK(dataset_next_batch(d));
        {
            const kaze_tensor_t *x = dataset_batch_x(d);
            const float *xv = (const float *)x->data;
            CHECK_MSG(xv[1] == xv[0] + 1.0f, "npy tokens are not consecutive");
        }
        dataset_close(d);
    }
}

static void test_images(const char *work)
{
    char dir[512];
    char path_a[600];
    char path_b[600];
    unsigned char rgb_a[12] = {0,   0,   0,   255, 0,   0,
                               0,   255, 0,   0,   0,   255};
    unsigned char rgb_b[12];
    kaze_dataset_t *d;
    int32_t i;

    for (i = 0; i < 12; i++) {
        rgb_b[i] = 128;
    }
    path_join(dir, sizeof dir, work, "images");
    CHECK(ensure_dir(dir) == 0);
    path_join(path_a, sizeof path_a, dir, "a.ppm");
    path_join(path_b, sizeof path_b, dir, "b.ppm");
    CHECK(write_ppm(path_a, 2, 2, rgb_a) == 0);
    CHECK(write_ppm(path_b, 2, 2, rgb_b) == 0);

    d = dataset_images_open(dir, 2, 3, 2, 2);
    CHECK_MSG(d != NULL, "images open failed: %s", dataset_error(NULL));
    if (d == NULL) {
        return;
    }
    CHECK(dataset_num_records(d) == 2);
    CHECK(dataset_next_batch(d));
    CHECK(dataset_batch_rows(d) == 2);
    {
        const kaze_tensor_t *x = dataset_batch_x(d);
        CHECK(x != NULL);
        if (x != NULL) {
            CHECK(x->rank == 4);
            CHECK(x->shape[0] == 2 && x->shape[1] == 3 && x->shape[2] == 2 &&
                  x->shape[3] == 2);
            {
                const float *v = (const float *)x->data;
                size_t plane = 3u * 2u * 2u;
                int32_t img;
                int colored = -1;
                for (img = 0; img < 2; img++) {
                    const float *p = v + (size_t)img * plane;
                    float sum = 0.0f;
                    size_t k;
                    for (k = 0; k < plane; k++) {
                        sum += p[k];
                    }
                    if (fabsf(sum - 3.0f) < 1e-5f) {
                        colored = img;
                    } else {
                        float want = 128.0f / 255.0f;
                        bool all = true;
                        for (k = 0; k < plane; k++) {
                            if (fabsf(p[k] - want) > 1e-6f) {
                                all = false;
                            }
                        }
                        CHECK_MSG(all, "grey image is not normalised by maxval");
                    }
                }
                CHECK_MSG(colored >= 0, "primary-colour image missing");
                if (colored >= 0) {
                    const float *p = v + (size_t)colored * plane;
                    /* [C][H][W]: R=[[0,1],[0,0]], G=[[0,0],[1,0]], B=[[0,0],[0,1]] */
                    CHECK(p[0] == 0.0f && p[1] == 1.0f && p[2] == 0.0f &&
                          p[3] == 0.0f);
                    CHECK(p[4] == 0.0f && p[5] == 0.0f && p[6] == 1.0f &&
                          p[7] == 0.0f);
                    CHECK(p[8] == 0.0f && p[9] == 0.0f && p[10] == 0.0f &&
                          p[11] == 1.0f);
                }
            }
        }
    }
    CHECK(!dataset_next_batch(d));
    CHECK(dataset_error(d)[0] == '\0');
    dataset_close(d);
}

static void test_jsonl(const char *work)
{
    char path[512];
    kaze_dataset_t *d;

    path_join(path, sizeof path, work, "records.jsonl");
    CHECK(write_text(path,
                     "{\"text\":\"first record\"}\n"
                     "{\"text\":\"second, with a comma\"}\n"
                     "{\"text\":\"third\"}\n") == 0);
    d = dataset_jsonl_open(path, 2);
    CHECK_MSG(d != NULL, "jsonl open failed: %s", dataset_error(NULL));
    if (d == NULL) {
        return;
    }
    CHECK(dataset_next_batch(d));
    CHECK(dataset_line_count(d) == 2);
    CHECK(dataset_line(d) != NULL);
    if (dataset_line(d) != NULL) {
        CHECK_MSG(strcmp(dataset_line(d), "{\"text\":\"first record\"}") == 0,
                  "first record is \"%s\"", dataset_line(d));
    }
    CHECK(dataset_line_at(d, 1) != NULL &&
          strcmp(dataset_line_at(d, 1), "{\"text\":\"second, with a comma\"}") == 0);
    CHECK(dataset_line_at(d, 2) == NULL);
    CHECK(dataset_next_batch(d));
    CHECK(dataset_line_count(d) == 1);
    CHECK(dataset_line(d) != NULL && strcmp(dataset_line(d), "{\"text\":\"third\"}") == 0);
    CHECK(!dataset_next_batch(d));
    CHECK(dataset_records_seen(d) == 3);
    CHECK(dataset_error(d)[0] == '\0');
    CHECK(dataset_reset(d, 1u));
    CHECK(dataset_next_batch(d));
    CHECK(dataset_line(d) != NULL &&
          strcmp(dataset_line(d), "{\"text\":\"first record\"}") == 0);
    CHECK(dataset_batch_x(d) == NULL);
    dataset_close(d);
}

static void test_safetensors(const char *work)
{
    char path[512];
    char path2[512];
    char tmp_path[600];
    kaze_arena_t arena;
    const float wv[6] = {1.5f, -2.5f, 3.25f, 4.0f, 5.5f, -6.75f};
    const float bv[3] = {0.5f, -1.5f, 2.25f};
    const int64_t wshape[2] = {2, 3};
    const int64_t bshape[1] = {3};
    kaze_tensor_t *w;
    kaze_tensor_t *b;
    kaze_tensor_t *back;
    const char *names[2];
    const char *dupnames[2];
    const kaze_tensor_t *tensors[2];
    size_t mismatches = 99u;

    CHECK(kaze_arena_init_heap(&arena, 1024u * 1024u));
    w = mk_tensor(&arena, wv, 2, wshape, "w");
    b = mk_tensor(&arena, bv, 1, bshape, "bias");
    CHECK(w != NULL && b != NULL);
    if (w == NULL || b == NULL) {
        kaze_arena_free(&arena);
        return;
    }
    names[0] = "w";
    names[1] = "bias";
    tensors[0] = w;
    tensors[1] = b;
    path_join(path, sizeof path, work, "roundtrip.safetensors");
    CHECK_MSG(save_safetensors(path, names, tensors, 2u,
                               "{\"format\":\"kaze\",\"note\":\"roundtrip\"}"),
              "save failed: %s", safetensors_last_error());
    (void)snprintf(tmp_path, sizeof tmp_path, "%s.tmp", path);
    CHECK_MSG(access(tmp_path, F_OK) != 0, "the .tmp file was left behind");
    CHECK_MSG(access(path, F_OK) == 0, "the checkpoint file is missing");

    back = load_safetensors(&arena, path, "w");
    CHECK_MSG(back != NULL, "load w failed: %s", safetensors_last_error());
    if (back != NULL) {
        CHECK(back->dtype == KAZE_DTYPE_F32);
        CHECK(back->rank == 2 && back->shape[0] == 2 && back->shape[1] == 3);
        CHECK(back->nbytes == sizeof wv);
        CHECK(memcmp(back->data, wv, sizeof wv) == 0);
        CHECK(back->name != NULL && strcmp(back->name, "w") == 0);
        CHECK(back->flags == KAZE_TENSOR_FLAG_ARENA);
    }
    back = load_safetensors(&arena, path, "bias");
    CHECK_MSG(back != NULL, "load bias failed: %s", safetensors_last_error());
    if (back != NULL) {
        CHECK(back->rank == 1 && back->shape[0] == 3);
        CHECK(memcmp(back->data, bv, sizeof bv) == 0);
    }
    back = load_safetensors(&arena, path, "missing");
    CHECK_MSG(back == NULL, "loading a missing tensor should fail");
    CHECK(strlen(safetensors_last_error()) > 0u);

    dupnames[0] = "same";
    dupnames[1] = "same";
    CHECK_MSG(!save_safetensors(path2, dupnames, tensors, 2u, NULL),
              "duplicate names should fail");
    CHECK(strstr(safetensors_last_error(), "duplicate") != NULL);

    /* A strided view is not dense, so it must be refused rather than written
     * with the wrong bytes. */
    {
        kaze_tensor_t view = *w;
        view.strides[1] = 2;
        {
            const kaze_tensor_t *one[1];
            const char *one_name[1];
            one[0] = &view;
            one_name[0] = "view";
            CHECK_MSG(!save_safetensors(path2, one_name, one, 1u, NULL),
                      "a non-contiguous tensor should fail");
            CHECK(strstr(safetensors_last_error(), "dense") != NULL);
        }
    }

    path_join(path2, sizeof path2, work, "roundtrip2.safetensors");
    mismatches = 99u;
    CHECK_MSG(safetensors_roundtrip(&arena, path2, "w", w, &mismatches),
              "roundtrip failed: %s", safetensors_last_error());
    CHECK(mismatches == 0u);

    /* Names are JSON strings: quotes and backslashes must survive the round trip. */
    {
        const char *weird_names[1];
        const kaze_tensor_t *weird_tensors[1];
        const char *weird = "weird\"name\\path";
        kaze_tensor_t *wback;

        weird_names[0] = weird;
        weird_tensors[0] = b;
        CHECK_MSG(save_safetensors(path2, weird_names, weird_tensors, 1u, NULL),
                  "save with a quoted name failed: %s", safetensors_last_error());
        wback = load_safetensors(&arena, path2, weird);
        CHECK_MSG(wback != NULL, "load with a quoted name failed: %s",
                  safetensors_last_error());
        if (wback != NULL) {
            CHECK(memcmp(wback->data, bv, sizeof bv) == 0);
            CHECK(wback->name != NULL && strcmp(wback->name, weird) == 0);
        }
    }

    /* Header layout: 8-byte little-endian length, JSON, 8-byte alignment. */
    {
        unsigned char head[8];
        FILE *fp = fopen(path, "rb");
        CHECK(fp != NULL);
        if (fp != NULL) {
            uint64_t header_len = 0u;
            size_t got = fread(head, 1, sizeof head, fp);
            size_t i;
            CHECK(got == sizeof head);
            for (i = 0; i < sizeof head; i++) {
                header_len |= (uint64_t)head[i] << (8u * (unsigned)i);
            }
            CHECK_MSG(header_len > 0u && header_len % 8u == 0u,
                      "header length %" PRIu64 " is not 8-byte aligned", header_len);
            {
                char *header = (char *)malloc((size_t)header_len + 1u);
                CHECK(header != NULL);
                if (header != NULL &&
                    fread(header, 1, (size_t)header_len, fp) == (size_t)header_len) {
                    header[header_len] = '\0';
                    CHECK(header[0] == '{');
                    CHECK(strstr(header, "\"w\"") != NULL);
                    CHECK(strstr(header, "\"dtype\":\"F32\"") != NULL);
                    CHECK(strstr(header, "\"__metadata__\"") != NULL);
                    CHECK(strstr(header, "\"format\":\"kaze\"") != NULL);
                }
                free(header);
            }
            (void)fclose(fp);
        }
    }

    CHECK_MSG(!save_safetensors("/nonexistent-dir/x.safetensors", names, tensors, 2u, NULL),
              "saving into a missing directory should fail");
    CHECK_MSG(load_safetensors(&arena, "/nonexistent-dir/x.safetensors", "w") == NULL,
              "loading a missing file should fail");
    kaze_arena_free(&arena);
}

static void test_errors(const char *work)
{
    char path[512];
    char buf[512];
    kaze_dataset_t *d;

    path_join(path, sizeof path, work, "does_not_exist.csv");
    d = dataset_csv_open(path, 4, 2, 2);
    CHECK_MSG(d == NULL, "opening a missing CSV should fail");
    CHECK(strlen(dataset_error(NULL)) > 0u);
    if (d != NULL) {
        dataset_close(d);
    }

    path_join(path, sizeof path, work, "csv_bad_fields.csv");
    CHECK(write_text(path, "a,b,c\n1,2,3\n4,5\n") == 0);
    d = dataset_csv_open(path, 4, 2, 2);
    CHECK_MSG(d == NULL, "a ragged CSV should fail at open");
    CHECK(strstr(dataset_error(NULL), "fields") != NULL);
    if (d != NULL) {
        dataset_close(d);
    }

    CHECK(dataset_csv_open(path, 0, 2, 2) == NULL);
    CHECK(dataset_tokens_open_width(path, 0, 4, 2) == NULL);
    CHECK(dataset_images_open(path, 4, 2, 2, 2) == NULL);

    (void)snprintf(buf, sizeof buf, "%s/tokens_u16.bin", work);
    CHECK(dataset_tokens_open_width(buf, 4, 4, 3) == NULL);
    CHECK(strlen(dataset_error(NULL)) > 0u);

    path_join(path, sizeof path, work, "cannot_open.bin");
    CHECK(dataset_tokens_open(path, 4, 4) == NULL);
}

static void test_stream_200k(const char *work)
{
    char path[512];
    FILE *fp;
    int32_t i;
    kaze_dataset_t *d;
    int64_t total = 0;
    int32_t batches = 0;
    int32_t last_rows = -1;
    double rss;

    path_join(path, sizeof path, work, "csv_200k.csv");
    fp = fopen(path, "wb");
    CHECK_MSG(fp != NULL, "cannot create the 200k-row fixture");
    if (fp == NULL) {
        return;
    }
    fputs("a,b,c,label\n", fp);
    for (i = 0; i < 200000; i++) {
        (void)fprintf(fp, "%d,%d.5,%d,%d\n", i, i + 1, i % 7, i % 3);
    }
    CHECK(fclose(fp) == 0);

    printf("stream: 200000 rows generated at %s\n", path);
    d = dataset_csv_open(path, 512, 3, 3);
    CHECK_MSG(d != NULL, "200k open failed: %s", dataset_error(NULL));
    if (d == NULL) {
        return;
    }
    CHECK(dataset_num_records(d) == 200000);
    while (dataset_next_batch(d)) {
        int32_t rows = dataset_batch_rows(d);
        const kaze_tensor_t *x = dataset_batch_x(d);
        const kaze_tensor_t *y = dataset_batch_y(d);
        if (x == NULL || y == NULL || rows <= 0) {
            CHECK_MSG(0, "empty batch in the 200k stream");
            break;
        }
        total += rows;
        last_rows = rows;
        batches++;
    }
    CHECK_MSG(dataset_error(d)[0] == '\0', "stream error: %s", dataset_error(d));
    CHECK_MSG(total == 200000, "streamed %" PRId64 " of 200000 rows", total);
    CHECK_MSG(batches == 391, "expected 391 batches, saw %d", batches);
    CHECK_MSG(last_rows == 320, "last batch has %d rows, expected 320", last_rows);
    CHECK(dataset_records_seen(d) == 200000);
    dataset_close(d);

    rss = peak_rss_mb();
    printf("PEAK_RSS_MB %.2f\n", rss);
    CHECK_MSG(rss >= 0.0 && rss < 64.0,
              "peak RSS %.2f MB is not bounded under 64 MB", rss);
}

static int run_self_tests(const char *work)
{
    double baseline;

    printf("workdir: %s\n", work);
    baseline = peak_rss_mb();
    printf("baseline RSS: %.2f MB\n", baseline);

    test_csv_quoted_missing(work);
    test_csv_crlf_and_embedded_newline(work);
    test_csv_onehot(work);
    test_csv_partial_batches(work);
    test_csv_shuffle(work);
    test_tokens(work);
    test_images(work);
    test_jsonl(work);
    test_safetensors(work);
    test_errors(work);
    test_stream_200k(work);

    printf("\n%d checks passed, %d failed\n", g_pass, g_fail);
    printf("RESULT %s\n", g_fail == 0 ? "PASS" : "FAIL");
    return g_fail == 0 ? 0 : 1;
}

/* ------------------------------------------------------------------------- */
/* Dump modes for the Python parity script                                   */
/* ------------------------------------------------------------------------- */

static void dump_row(const kaze_tensor_t *t, int32_t row, int32_t row_len)
{
    const float *v = (const float *)t->data + (size_t)row * (size_t)row_len;
    int32_t i;

    for (i = 0; i < row_len; i++) {
        putchar(' ');
        put_f32(v[i]);
    }
}

static int dump_batches(kaze_dataset_t *d, int32_t max_batches)
{
    int32_t b = 0;

    while ((max_batches == 0 || b < max_batches) && dataset_next_batch(d)) {
        int32_t rows = dataset_batch_rows(d);
        const kaze_tensor_t *x = dataset_batch_x(d);
        const kaze_tensor_t *y = dataset_batch_y(d);
        int32_t r;
        printf("batch %d rows %d\n", b, rows);
        if (x != NULL && rows > 0) {
            int64_t total = (int64_t)(x->nbytes / sizeof(float));
            int32_t row_len = (int32_t)(total / rows);
            for (r = 0; r < rows; r++) {
                printf("x %d", r);
                dump_row(x, r, row_len);
                printf("\n");
            }
        }
        if (y != NULL && rows > 0) {
            int64_t total = (int64_t)(y->nbytes / sizeof(float));
            int32_t row_len = (int32_t)(total / rows);
            for (r = 0; r < rows; r++) {
                printf("y %d", r);
                dump_row(y, r, row_len);
                printf("\n");
            }
        }
        b++;
    }
    if (dataset_error(d)[0] != '\0') {
        fprintf(stderr, "dump error: %s\n", dataset_error(d));
        return 2;
    }
    printf("end\n");
    return 0;
}

static int dump_tensor(const char *path, const char *name)
{
    kaze_arena_t arena;
    kaze_tensor_t *t;
    int32_t d;

    if (!kaze_arena_init_heap(&arena, 1024u * 1024u)) {
        fprintf(stderr, "arena init failed\n");
        return 2;
    }
    t = load_safetensors(&arena, path, name);
    if (t == NULL) {
        fprintf(stderr, "load error: %s\n", safetensors_last_error());
        kaze_arena_free(&arena);
        return 2;
    }
    printf("tensor %s dtype=%s rank=%d shape=", name,
           t->dtype == KAZE_DTYPE_F32 ? "F32" : "?", t->rank);
    for (d = 0; d < t->rank; d++) {
        printf("%s%" PRId64, d > 0 ? "," : "", t->shape[d]);
    }
    printf("\n");
    {
        int64_t numel = (int64_t)(t->nbytes / sizeof(float));
        int64_t i;
        for (i = 0; i < numel; i++) {
            printf("v ");
            put_f32(((const float *)t->data)[i]);
            printf("\n");
        }
    }
    printf("end\n");
    kaze_arena_free(&arena);
    return 0;
}

static int write_st(const char *path)
{
    kaze_arena_t arena;
    const float wv[6] = {1.5f, -2.5f, 3.25f, 4.0f, 5.5f, -6.75f};
    const float bv[3] = {0.5f, -1.5f, 2.25f};
    const int64_t wshape[2] = {2, 3};
    const int64_t bshape[1] = {3};
    kaze_tensor_t *w;
    kaze_tensor_t *b;
    const char *names[2];
    const kaze_tensor_t *tensors[2];
    int rc = 2;

    if (!kaze_arena_init_heap(&arena, 1024u * 1024u)) {
        fprintf(stderr, "arena init failed\n");
        return 2;
    }
    w = mk_tensor(&arena, wv, 2, wshape, "w");
    b = mk_tensor(&arena, bv, 1, bshape, "bias");
    if (w != NULL && b != NULL) {
        names[0] = "w";
        names[1] = "bias";
        tensors[0] = w;
        tensors[1] = b;
        if (save_safetensors(path, names, tensors, 2u,
                             "{\"format\":\"kaze\",\"note\":\"roundtrip\"}")) {
            printf("WROTE %s w 2,3 bias 3\n", path);
            rc = 0;
        } else {
            fprintf(stderr, "save error: %s\n", safetensors_last_error());
        }
    }
    kaze_arena_free(&arena);
    return rc;
}

int main(int argc, char **argv)
{
    if (argc >= 4 && strcmp(argv[1], "--dump-tensor") == 0) {
        return dump_tensor(argv[2], argv[3]);
    }
    if (argc >= 3 && strcmp(argv[1], "--write-st") == 0) {
        return write_st(argv[2]);
    }
    if (argc >= 7 && strcmp(argv[1], "--dump-csv") == 0) {
        kaze_dataset_t *d = dataset_csv_open(argv[2], atoi(argv[5]),
                                             atoi(argv[3]), atoi(argv[4]));
        int rc;
        if (d == NULL) {
            fprintf(stderr, "csv open error: %s\n", dataset_error(NULL));
            return 2;
        }
        printf("records %" PRId64 " label_width %d features %d\n",
               dataset_num_records(d), dataset_label_width(d),
               dataset_feature_cols(d));
        rc = dump_batches(d, atoi(argv[6]));
        dataset_close(d);
        return rc;
    }
    if (argc >= 7 && strcmp(argv[1], "--dump-tokens") == 0) {
        int32_t width = atoi(argv[3]);
        kaze_dataset_t *d =
            width == 0 ? dataset_tokens_open(argv[2], atoi(argv[4]), atoi(argv[5]))
                       : dataset_tokens_open_width(argv[2], atoi(argv[4]),
                                                   atoi(argv[5]), width);
        int rc;
        if (d == NULL) {
            fprintf(stderr, "tokens open error: %s\n", dataset_error(NULL));
            return 2;
        }
        printf("records %" PRId64 "\n", dataset_num_records(d));
        rc = dump_batches(d, atoi(argv[6]));
        dataset_close(d);
        return rc;
    }
    if (argc >= 8 && strcmp(argv[1], "--dump-images") == 0) {
        kaze_dataset_t *d = dataset_images_open(argv[2], atoi(argv[6]),
                                                atoi(argv[3]), atoi(argv[4]),
                                                atoi(argv[5]));
        int rc;
        if (d == NULL) {
            fprintf(stderr, "images open error: %s\n", dataset_error(NULL));
            return 2;
        }
        printf("records %" PRId64 "\n", dataset_num_records(d));
        rc = dump_batches(d, atoi(argv[7]));
        dataset_close(d);
        return rc;
    }
    if (argc >= 5 && strcmp(argv[1], "--dump-jsonl") == 0) {
        kaze_dataset_t *d = dataset_jsonl_open(argv[2], atoi(argv[3]));
        int32_t max_batches = atoi(argv[4]);
        int32_t b = 0;
        if (d == NULL) {
            fprintf(stderr, "jsonl open error: %s\n", dataset_error(NULL));
            return 2;
        }
        while ((max_batches == 0 || b < max_batches) && dataset_next_batch(d)) {
            int32_t i;
            printf("batch %d lines %d\n", b, dataset_line_count(d));
            for (i = 0; i < dataset_line_count(d); i++) {
                printf("line %d %s\n", i, dataset_line_at(d, i));
            }
            b++;
        }
        if (dataset_error(d)[0] != '\0') {
            fprintf(stderr, "jsonl error: %s\n", dataset_error(d));
            dataset_close(d);
            return 2;
        }
        printf("end\n");
        dataset_close(d);
        return 0;
    }

    {
        const char *work = argc >= 2 ? argv[1] : "/tmp/kaze-p19-work/dataset-c/selftest";
        if (ensure_dir(work) != 0) {
            return 2;
        }
        return run_self_tests(work);
    }
}
