/* tests/runtime/test_quant_parity.c — the fused Q4_K dot must equal the
 * dequantizer it stands in for (RT-F-1).
 *
 * kaze_quant_dequant_row is the reference: it decodes `dl * qv - ml` for each
 * value. The fused dot must compute `dl * sum(q*x) - ml * sum(x)`; the old form
 * `(dl - ml) * sum(q*x)` drops `ml * sum(x)` and disagrees on every block with a
 * non-zero minimum. Synthetic blocks exercise the packing directly; when a
 * local Q4_K GGUF is named, the same comparison runs on real weight rows.
 */
#include "rt_common.h"
#include "kaze_tensor.h"
#include "kaze_quant.h"

#include <math.h>

static unsigned long long rng_state = 0x9E3779B97F4A7C15ull;

static unsigned long long rnd64(void)
{
    unsigned long long x = rng_state;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    rng_state = x;
    return x;
}

static void make_q4k_block(unsigned char block[144], int scale_zero, int min_zero)
{
    uint16_t dh = kaze_f32_to_f16(0.05f);
    uint16_t dmh = kaze_f32_to_f16(min_zero ? 0.0f : 0.02f);
    int i;

    memset(block, 0, 144);
    memcpy(block, &dh, 2);
    memcpy(block + 2, &dmh, 2);
    if (scale_zero) {
        /* scales[0..11] = 0 leaves every 6-bit scale at 0 */
        memset(block + 4, 0, 12);
    } else {
        for (i = 0; i < 12; i++) {
            block[4 + i] = (unsigned char)(rnd64() & 0xFFu);
        }
        /* Guarantee at least one non-zero scale and min in the first group. */
        block[4] |= 0x09u;
    }
    for (i = 0; i < 128; i++) {
        block[16 + i] = (unsigned char)(rnd64() & 0xFFu);
    }
}

static double reference_dot(const kaze_tensor_t *t, int64_t row,
                            const float *x, int64_t n)
{
    float *deq = (float *)malloc((size_t)n * sizeof(float));
    double acc = 0.0;
    int64_t i;

    if (deq == NULL) {
        fprintf(stderr, "parity: dequant scratch did not allocate\n");
        exit(2);
    }
    kaze_quant_dequant_row(t, row, deq, n);
    for (i = 0; i < n; i++) {
        acc += (double)deq[i] * (double)x[i];
    }
    free(deq);
    return acc;
}

/* The scale packing and block layout transcribed from llama.cpp's
 * dequantize_row_q4_K, deliberately without calling q4_k_scale_min: if the
 * runtime misreads the six-bit pairs, the fused dot and the dequantizer would
 * agree with each other and both be wrong. */
static void reference_scale_min(int j, const unsigned char *q,
                                unsigned *d, unsigned *m)
{
    if (j < 4) {
        *d = (unsigned)(q[j] & 63u);
        *m = (unsigned)(q[j + 4] & 63u);
    } else {
        *d = (unsigned)((q[j + 4] & 0xFu) | ((q[j - 4] >> 6) << 4));
        *m = (unsigned)((q[j + 4] >> 4) | ((q[j] >> 6) << 4));
    }
}

static void reference_dequant(const unsigned char block[144], float *out)
{
    uint16_t dh, dmh;
    float d, dmin;
    const unsigned char *scales = block + 4;
    const unsigned char *q = block + 16;
    int j, is = 0;

    memcpy(&dh, block, 2);
    memcpy(&dmh, block + 2, 2);
    d = kaze_f16_to_f32(dh);
    dmin = kaze_f16_to_f32(dmh);
    for (j = 0; j < 4; j++) {
        unsigned sc, m;
        float d1, m1, d2, m2;
        int l;
        reference_scale_min(is + 0, scales, &sc, &m);
        d1 = d * (float)sc;
        m1 = dmin * (float)m;
        reference_scale_min(is + 1, scales, &sc, &m);
        d2 = d * (float)sc;
        m2 = dmin * (float)m;
        for (l = 0; l < 32; l++) {
            out[j * 64 + l] = d1 * (float)(q[l] & 0xFu) - m1;
        }
        for (l = 0; l < 32; l++) {
            out[j * 64 + 32 + l] = d2 * (float)(q[l] >> 4) - m2;
        }
        q += 32;
        is += 2;
    }
}

static void compare_layout(const kaze_tensor_t *t, int64_t row, int64_t n,
                           const char *what)
{
    float *got = (float *)malloc((size_t)n * sizeof(float));
    float *want = (float *)malloc((size_t)n * sizeof(float));
    int64_t blocks = n / 256;
    int64_t b, i;
    char msg[192];

    if (got == NULL || want == NULL) {
        fprintf(stderr, "parity: layout scratch did not allocate\n");
        exit(2);
    }
    kaze_quant_dequant_row(t, row, got, n);
    for (b = 0; b < blocks; b++) {
        reference_dequant((const unsigned char *)t->data +
                              ((size_t)row * (size_t)blocks + (size_t)b) * 144,
                          want + b * 256);
    }
    for (i = 0; i < n; i++) {
        double tol = 1e-5 * (fabs((double)want[i]) > 1.0 ? fabs((double)want[i]) : 1.0);
        if (fabs((double)got[i] - (double)want[i]) > tol) {
            break;
        }
    }
    (void)snprintf(msg, sizeof msg, "%s: block layout matches llama.cpp's q4_K", what);
    RT_CHECK(i == n, msg);
    free(got);
    free(want);
}

static void compare_row(const kaze_tensor_t *t, int64_t row, int64_t n,
                        const char *what)
{
    float *x = (float *)malloc((size_t)n * sizeof(float));
    double want;
    float got;
    double tol;
    int64_t i;
    char msg[192];

    if (x == NULL) {
        fprintf(stderr, "parity: vector did not allocate\n");
        exit(2);
    }
    for (i = 0; i < n; i++) {
        x[i] = (float)((double)((rnd64() % 2001) - 1000) / 97.0);
    }
    want = reference_dot(t, row, x, n);
    got = kaze_quant_row_dot(t, row, x, n);
    tol = 1e-4 * (fabs(want) > 1.0 ? fabs(want) : 1.0);
    (void)snprintf(msg, sizeof msg, "%s: fused dot matches dequantizer", what);
    rt_near(got, (float)want, (float)tol, msg);
    free(x);
}

static void test_synthetic(void)
{
    static const int variants[][2] = {
        { 0, 0 }, /* ordinary block: both scale and min non-zero */
        { 0, 1 }, /* zero min: the old formula happens to agree here */
        { 1, 0 }  /* zero scale: the old formula is zero, the truth is not */
    };
    unsigned char data[3 * 2 * 144];
    kaze_tensor_t t;
    size_t v;

    memset(&t, 0, sizeof t);
    t.dtype = KAZE_DTYPE_Q4_K;
    t.rank = 2;
    t.shape[0] = 3;
    t.shape[1] = 512;
    t.strides[0] = 512;
    t.strides[1] = 1;
    t.data = data;
    t.nbytes = sizeof data;

    for (v = 0; v < sizeof variants / sizeof variants[0]; v++) {
        int row, block;
        for (row = 0; row < 3; row++) {
            for (block = 0; block < 2; block++) {
                make_q4k_block(data + ((size_t)row * 2 + (size_t)block) * 144,
                               variants[v][0], variants[v][1]);
            }
        }
        compare_layout(&t, 0, 512, "synthetic row 0");
        compare_layout(&t, 1, 512, "synthetic row 1");
        compare_layout(&t, 2, 512, "synthetic row 2");
        compare_row(&t, 0, 512, "synthetic row 0");
        compare_row(&t, 1, 512, "synthetic row 1");
        compare_row(&t, 2, 512, "synthetic row 2");
    }
}

static void test_real_gguf(const char *path)
{
    static unsigned char meta_buffer[64 * 1024 * 1024];
    kaze_arena_t meta;
    kaze_gguf_t *g;
    size_t i;

    if (path == NULL) {
        printf("quant parity: no local Q4_K GGUF named; synthetic blocks only\n");
        return;
    }
    kaze_arena_init(&meta, meta_buffer, sizeof meta_buffer);
    g = kaze_gguf_open(&meta, path);
    if (g == NULL) {
        printf("quant parity: could not open %s; real-block check skipped\n", path);
        return;
    }
    for (i = 0; i < kaze_gguf_tensor_count(g); i++) {
        const kaze_tensor_t *t = kaze_gguf_tensor_at(g, i);
        int64_t n;
        if (t == NULL || t->dtype != KAZE_DTYPE_Q4_K || t->rank < 1) {
            continue;
        }
        n = t->shape[t->rank - 1];
        if (n <= 0 || n % 256 != 0) {
            continue;
        }
        printf("quant parity: real block table %s [%lld x %lld]\n",
               t->name, (long long)t->shape[0], (long long)n);
        compare_layout(t, 0, n, "real row 0");
        compare_row(t, 0, n, "real row 0");
        if (t->rank >= 2 && t->shape[0] > 1) {
            compare_layout(t, 1, n, "real row 1");
            compare_row(t, 1, n, "real row 1");
        }
        break;
    }
    if (i == kaze_gguf_tensor_count(g)) {
        printf("quant parity: %s has no Q4_K tensor; real-block check skipped\n", path);
    }
    kaze_gguf_close(g);
}

int main(int argc, char **argv)
{
    rt_install_sink();
    test_synthetic();
    test_real_gguf(argc > 1 ? argv[1] : NULL);
    return rt_report("test_quant_parity");
}
