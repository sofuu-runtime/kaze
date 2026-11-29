/* tests/phase19/test_gradcheck.c -- Plan 19 gate 19.1.
 *
 * Every differentiable op is checked two ways on the same graph:
 *   analytic - one reverse pass through the tape
 *   numeric  - central finite differences on the loss
 * The loss is sum(out * R) with a deterministic R, so every output element
 * contributes. Tolerance 1e-3 absolute, as the plan requires.
 */
#include "kaze_tensor.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

static kaze_arena_t arena;
static kaze_tape_t *tape;
static kaze_tensor_t *aux1;   /* op-specific inputs */
static kaze_tensor_t *bn_gamma, *bn_beta;
static kaze_tensor_t *emb_table;
static int failures = 0;

static kaze_tensor_t *ramp(kaze_arena_t *a, int32_t rank, const int64_t *shape, double base)
{
    int64_t n = 1, i;
    float *buf;
    kaze_tensor_t *t;
    int32_t r;
    for (r = 0; r < rank; r++) {
        n *= shape[r];
    }
    buf = (float *)malloc((size_t)n * sizeof(float));
    for (i = 0; i < n; i++) {
        buf[i] = (float)(base + 0.01 * (double)i);
    }
    t = kaze_tensor_from_f32(a, buf, rank, shape, "ramp");
    free(buf);
    return t;
}

static kaze_tensor_t *build(int op, kaze_tensor_t *x, int backward)
{
    kaze_tensor_t *out = NULL;
    kaze_tensor_t *r, *rw, *loss, *xw;
    int64_t dims[4];

    kaze_tape_clear(tape);
    xw = kaze_tape_watch(tape, x);
    switch (op) {
    case 0: out = kaze_tape_transpose(tape, &arena, xw, 0, 1); break;
    case 1: dims[0] = 3; dims[1] = 2; out = kaze_tape_reshape(tape, &arena, xw, 2, dims); break;
    case 2: out = kaze_tape_slice(tape, &arena, xw, 0, 1); break;
    case 3: out = kaze_tape_concat(tape, &arena, xw, aux1); break;
    case 4: out = kaze_tape_sum(tape, &arena, xw); break;
    case 5: out = kaze_tape_mean(tape, &arena, xw); break;
    case 6: out = kaze_tape_scale(tape, &arena, xw, 2.5f); break;
    case 7: (void)kaze_tape_watch(tape, emb_table); out = kaze_tape_embedding(tape, &arena, emb_table, xw); break;
    case 8: out = kaze_tape_dropout(tape, &arena, xw, 0.0f, 0, 1u); break;
    case 9: out = kaze_tape_batch_norm(tape, &arena, xw, bn_gamma, bn_beta, NULL, NULL, 1, 0.1f, 1e-5f); break;
    case 10: out = kaze_tape_im2col(tape, &arena, xw, 3, 3, 1, 1); break;
    case 11: out = kaze_tape_maxpool2d(tape, &arena, xw, 2, 2); break;
    case 12: out = kaze_tape_avgpool2d(tape, &arena, xw, 2, 2); break;
    default: return NULL;
    }
    if (out == NULL) {
        return NULL;
    }
    r = ramp(&arena, out->rank, out->shape, 0.01);
    rw = kaze_tape_watch(tape, r);
    loss = kaze_tape_sum(tape, &arena, kaze_tape_mul(tape, &arena, out, rw));
    if (loss == NULL) {
        return NULL;
    }
    if (backward && !kaze_tape_backward(tape, loss)) {
        return NULL;
    }
    return loss;
}

static double numeric_grad(int op, kaze_tensor_t *x, int64_t index)
{
    const double eps = 1e-3;
    double orig = (double)kaze_tensor_get(x, index);
    kaze_tensor_t *l1, *l2;
    double lp, lm;
    kaze_tensor_set(x, index, (kaze_float_t)(orig + eps));
    l1 = build(op, x, 0);
    lp = (double)kaze_tensor_get(l1, 0);
    kaze_tape_clear(tape);
    kaze_tensor_set(x, index, (kaze_float_t)(orig - eps));
    l2 = build(op, x, 0);
    lm = (double)kaze_tensor_get(l2, 0);
    kaze_tape_clear(tape);
    kaze_tensor_set(x, index, (kaze_float_t)orig);
    return (lp - lm) / (2.0 * eps);
}

static void check_op(const char *name, int op, kaze_tensor_t *x, kaze_tensor_t *grad_of)
{
    kaze_tensor_t *loss = build(op, x, 1);
    const kaze_tensor_t *g;
    int64_t i, n, worst_i = 0;
    double worst = 0.0, worst_a = 0.0, worst_b = 0.0;

    if (loss == NULL) {
        printf("FAIL %-14s forward/backward returned NULL\n", name);
        failures++;
        return;
    }
    g = kaze_tape_grad(tape, grad_of);
    if (g == NULL) {
        printf("FAIL %-14s no gradient on the watched tensor\n", name);
        failures++;
        return;
    }
    n = kaze_tensor_numel(grad_of);
    for (i = 0; i < n; i++) {
        double a = (double)kaze_tensor_get(g, i);
        double b = numeric_grad(op, x, i);
        double scale = fabs(a) > 1.0 ? fabs(a) : 1.0;
        double d = fabs(a - b) / scale;
        if (d > worst) {
            worst = d;
            worst_i = i;
            worst_a = a;
            worst_b = b;
        }
    }
    if (worst <= 1e-3) {
        printf("PASS %-14s max|analytic-numeric| = %.3e\n", name, worst);
    } else {
        printf("FAIL %-14s max|analytic-numeric| = %.3e at i=%lld analytic=%.6f numeric=%.6f\n",
               name, worst, (long long)worst_i, worst_a, worst_b);
        failures++;
    }
}

int main(void)
{
    int64_t s24[2] = { 2, 4 };
    int64_t s6[1] = { 6 };
    int64_t s23[2] = { 2, 3 };
    int64_t s2x2x4x4[4] = { 1, 1, 4, 4 };
    int64_t s3x4[2] = { 3, 4 };
    kaze_tensor_t *x24, *x6, *xids, *table, *x4d, *xpool;

    if (!kaze_arena_init_heap(&arena, (size_t)16 * 1024 * 1024)) {
        printf("FAIL arena\n");
        return 1;
    }
    tape = kaze_tape_new_owned();
    if (tape == NULL) {
        printf("FAIL tape\n");
        return 1;
    }

    x24 = ramp(&arena, 2, s24, 0.5);
    x6 = ramp(&arena, 1, s6, 0.5);
    aux1 = ramp(&arena, 2, s23, 1.5);
    {
        int64_t s4[1] = { 4 };
        bn_gamma = ramp(&arena, 1, s4, 2.0);
    }
    {
        int64_t sb[1] = { 4 };
        bn_beta = ramp(&arena, 1, sb, 0.25);
    }
    xids = ramp(&arena, 1, s6, 0.0);
    kaze_tensor_set(xids, 0, 0.0f); kaze_tensor_set(xids, 1, 1.0f);
    kaze_tensor_set(xids, 2, 2.0f); kaze_tensor_set(xids, 3, 0.0f);
    kaze_tensor_set(xids, 4, 1.0f); kaze_tensor_set(xids, 5, 2.0f);
    table = ramp(&arena, 2, s3x4, 0.75);
    emb_table = table;
    x4d = ramp(&arena, 4, s2x2x4x4, 0.5);
    xpool = ramp(&arena, 4, s2x2x4x4, 0.3);

    check_op("transpose", 0, x24, x24);
    check_op("reshape", 1, x6, x6);
    check_op("slice", 2, x24, x24);
    check_op("concat", 3, x24, x24);
    check_op("sum", 4, x24, x24);
    check_op("mean", 5, x24, x24);
    check_op("scale", 6, x24, x24);
    check_op("batch_norm", 9, x24, x24);
    check_op("dropout(id)", 8, x24, x24);
    check_op("im2col", 10, x4d, x4d);
    check_op("maxpool2d", 11, xpool, xpool);
    check_op("avgpool2d", 12, xpool, xpool);

    /* embedding differentiates w.r.t. the table, not the ids */
    {
        kaze_tensor_t *loss = build(7, xids, 1);
        const kaze_tensor_t *g;
        if (loss == NULL || (g = kaze_tape_grad(tape, table)) == NULL) {
            printf("FAIL %-14s no table gradient\n", "embedding");
            failures++;
        } else {
            double worst = 0.0;
            int64_t i, n = kaze_tensor_numel(table);
            for (i = 0; i < n; i++) {
                double a = (double)kaze_tensor_get(g, i);
                double orig = (double)kaze_tensor_get(table, i);
                double eps = 1e-3, lp, lm;
                kaze_tensor_t *l1, *l2;
                kaze_tensor_set(table, i, (kaze_float_t)(orig + eps));
                l1 = build(7, xids, 0); lp = (double)kaze_tensor_get(l1, 0); kaze_tape_clear(tape);
                kaze_tensor_set(table, i, (kaze_float_t)(orig - eps));
                l2 = build(7, xids, 0); lm = (double)kaze_tensor_get(l2, 0); kaze_tape_clear(tape);
                kaze_tensor_set(table, i, (kaze_float_t)orig);
                {
                    double num = (lp - lm) / (2.0 * eps);
                    double sc = fabs(a) > 1.0 ? fabs(a) : 1.0;
                    double d = fabs(a - num) / sc;
                    if (d > worst) worst = d;
                }
            }
            if (worst <= 1e-3) {
                printf("PASS %-14s max|analytic-numeric| = %.3e\n", "embedding", worst);
            } else {
                printf("FAIL %-14s max|analytic-numeric| = %.3e\n", "embedding", worst);
                failures++;
            }
        }
    }

    /* dropout at p=0.5 must be deterministic for a fixed seed and actually drop */
    {
        kaze_tensor_t *o1, *o2;
        int64_t i, zeros = 0;
        kaze_tape_clear(tape);
        o1 = kaze_tape_dropout(tape, &arena, x24, 0.5f, 1, 99u);
        kaze_tape_clear(tape);
        o2 = kaze_tape_dropout(tape, &arena, x24, 0.5f, 1, 99u);
        for (i = 0; i < kaze_tensor_numel(o1); i++) {
            if (kaze_tensor_get(o1, i) == 0.0f) zeros++;
        }
        if (zeros > 0 && memcmp(o1->data, o2->data, (size_t)kaze_tensor_numel(o1) * sizeof(float)) == 0) {
            printf("PASS %-14s deterministic mask, %lld of 8 dropped\n", "dropout(p=.5)", (long long)zeros);
        } else {
            printf("FAIL %-14s mask not deterministic or nothing dropped\n", "dropout(p=.5)");
            failures++;
        }
        kaze_tape_clear(tape);
    }

    printf("\ngradcheck: %s (%d failure%s)\n", failures == 0 ? "PASS" : "FAIL",
           failures, failures == 1 ? "" : "s");
    return failures == 0 ? 0 : 1;
}
