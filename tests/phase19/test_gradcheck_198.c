/* tests/phase19/test_gradcheck_198.c -- Plan 19 gate 19.8.
 *
 * Finite-difference check for every op added in 19.8: unary/binary math,
 * axis reductions, BCE/Huber, gather/scatter_add, taped rope/masked_fill,
 * slice_last, conv1d/conv_transpose2d and rank-4/broadcast matmul products.
 * The pattern matches test_gradcheck.c: loss = sum(out * R), central
 * differences on the watched input, tolerance 2e-3.
 */
#include "kaze_tensor.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>

static kaze_arena_t arena;
static kaze_tape_t *tape;
static int failures;

static kaze_tensor_t *ramp(int32_t rank, const int64_t *shape, double base, double step)
{
    int64_t n = 1, i;
    float *buf;
    kaze_tensor_t *t;
    int32_t r;
    for (r = 0; r < rank; r++) n *= shape[r];
    buf = (float *)malloc((size_t)n * sizeof(float));
    for (i = 0; i < n; i++) buf[i] = (float)(base + step * (double)i);
    t = kaze_tensor_from_f32(&arena, buf, rank, shape, "ramp");
    free(buf);
    return t;
}

static kaze_tensor_t *const2(int32_t rank, const int64_t *shape, double base, double step)
{
    return ramp(rank, shape, base, step);
}

static kaze_tensor_t *build(int op, kaze_tensor_t *x)
{
    kaze_tensor_t *out = NULL, *c, *r, *loss, *xw;
    int64_t s23[2] = { 2, 3 }, s32[2] = { 3, 2 };
    int64_t s22[2] = { 2, 2 }, s43[2] = { 4, 3 }, s45[2] = { 4, 5 };
    int64_t s3[1] = { 3 }, s4[1] = { 4 };
    int64_t s235[3] = { 2, 3, 5 }, s433[3] = { 4, 3, 3 };
    int64_t s1233[4] = { 1, 2, 3, 3 }, s2322[4] = { 2, 3, 2, 2 };
    int64_t s2234[4] = { 2, 2, 3, 4 };

    kaze_tape_clear(tape);
    xw = kaze_tape_watch(tape, x);
    switch (op) {
    case 0: out = kaze_tape_neg(tape, &arena, xw); break;
    case 1: c = const2(2, s23, 0.8, 0.05); out = kaze_tape_div(tape, &arena, xw, c); break;
    case 2: out = kaze_tape_exp(tape, &arena, xw); break;
    case 3: out = kaze_tape_log(tape, &arena, xw); break;
    case 4: out = kaze_tape_sqrt(tape, &arena, xw); break;
    case 5: out = kaze_tape_pow(tape, &arena, xw, 2.5f); break;
    case 6: out = kaze_tape_tanh(tape, &arena, xw); break;
    case 7: out = kaze_tape_sigmoid(tape, &arena, xw); break;
    case 8: out = kaze_tape_sin(tape, &arena, xw); break;
    case 9: out = kaze_tape_cos(tape, &arena, xw); break;
    case 10: out = kaze_tape_clamp(tape, &arena, xw, -0.5f, 0.3f); break;
    case 11: out = kaze_tape_sum_axis(tape, &arena, xw, 1, 1); break;
    case 12: out = kaze_tape_mean_axis(tape, &arena, xw, 0, 0); break;
    case 13: out = kaze_tape_max_axis(tape, &arena, xw, 1, 1); break;
    case 14: c = const2(2, s23, 0.0, 0.4); out = kaze_tape_bce_with_logits(tape, &arena, xw, c); break;
    case 15: c = const2(2, s23, 0.1, 0.15); out = kaze_tape_huber(tape, &arena, xw, c, 0.5f); break;
    case 16: {
        kaze_tensor_t *idx = const2(2, s22, 0.0, 1.0);
        out = kaze_tape_gather(tape, &arena, xw, idx, 1);
        break;
    }
    case 17: {
        kaze_tensor_t *dst = const2(2, s32, 0.5, 0.1);
        kaze_tensor_t *idx = const2(2, s22, 0.0, 0.5);
        out = kaze_tape_scatter_add(tape, &arena, dst, idx, xw, 0);
        break;
    }
    case 18: out = kaze_tape_rope(tape, &arena, xw, 1, 4, 1, 10000.0f); break;
    case 19: {
        kaze_tensor_t *mask = kaze_tensor_zeros(&arena, KAZE_DTYPE_BOOL, 2, s23);
        int64_t i;
        for (i = 0; i < 6; i++) kaze_tensor_set(mask, i, (float)(i % 2));
        out = kaze_tape_masked_fill(tape, &arena, xw, mask, 0.25f);
        break;
    }
    case 20: {
        kaze_tensor_t *w = const2(3, s433, 0.1, 0.01);
        kaze_tensor_t *b = const2(1, s4, 0.2, 0.03);
        out = kaze_tape_conv1d(tape, &arena, xw, w, b, 1, 1);
        break;
    }
    case 21: {
        kaze_tensor_t *w = const2(4, s2322, 0.1, 0.01);
        kaze_tensor_t *b = const2(1, s3, 0.2, 0.03);
        out = kaze_tape_conv_transpose2d(tape, &arena, xw, w, b, 2, 0);
        break;
    }
    case 22: {
        kaze_tensor_t *b = const2(2, s43, 0.1, 0.02);
        out = kaze_tape_matmul_t(tape, &arena, xw, b);
        break;
    }
    case 23: {
        kaze_tensor_t *b = const2(4, s2234, 0.1, 0.01);
        out = kaze_tape_matmul_t(tape, &arena, xw, b);
        break;
    }
    case 24: {
        kaze_tensor_t *b = const2(2, s45, 0.1, 0.01);
        out = kaze_tape_matmul(tape, &arena, xw, b);
        break;
    }
    case 25: out = kaze_tape_slice_last(tape, &arena, xw, 1, 3); break;
    case 26: {
        /* denominator gradient: constant / x */
        kaze_tensor_t *a = const2(2, s23, 1.0, 0.1);
        out = kaze_tape_div(tape, &arena, a, xw);
        break;
    }
    case 27: {
        /* kernel gradient: q @ x with x the right-hand operand */
        kaze_tensor_t *q = const2(4, s2234, 0.1, 0.01);
        out = kaze_tape_matmul_t(tape, &arena, q, xw);
        break;
    }
    case 28: {
        /* kernel gradient for conv1d: x is the kernel [4,3,3] */
        kaze_tensor_t *in = const2(3, s235, 0.2, 0.03);
        kaze_tensor_t *b = const2(1, s4, 0.2, 0.03);
        out = kaze_tape_conv1d(tape, &arena, in, xw, b, 1, 1);
        break;
    }
    case 29: {
        /* kernel gradient for conv_transpose2d: x is [2,3,2,2] */
        kaze_tensor_t *in = const2(4, s1233, 0.2, 0.03);
        kaze_tensor_t *b = const2(1, s3, 0.2, 0.03);
        out = kaze_tape_conv_transpose2d(tape, &arena, in, xw, b, 2, 0);
        break;
    }
    case 30: {
        /* destination gradient of scatter_add */
        kaze_tensor_t *idx = const2(2, s22, 0.0, 0.5);
        kaze_tensor_t *src = const2(2, s22, 0.3, 0.2);
        out = kaze_tape_scatter_add(tape, &arena, xw, idx, src, 0);
        break;
    }
    case 31: {
        /* gather axis 0 on a rectangular source */
        kaze_tensor_t *idx = const2(2, s22, 0.0, 0.5);
        out = kaze_tape_gather(tape, &arena, xw, idx, 0);
        break;
    }
    default: return NULL;
    }
    if (out == NULL) return NULL;
    r = ramp(out->rank, out->shape, 0.01, 0.01);
    loss = kaze_tape_sum(tape, &arena, kaze_tape_mul(tape, &arena, out, r));
    return loss;
}

static double loss_value(int op, kaze_tensor_t *x, int64_t index, double delta)
{
    double orig = (double)kaze_tensor_get(x, index);
    kaze_tensor_t *l;
    double v;
    kaze_tensor_set(x, index, (kaze_float_t)(orig + delta));
    l = build(op, x);
    v = l != NULL ? (double)kaze_tensor_get(l, 0) : NAN;
    kaze_tape_clear(tape);
    kaze_tensor_set(x, index, (kaze_float_t)orig);
    return v;
}

static void check_eps(int op, const char *name, kaze_tensor_t *x, double eps)
{
    kaze_tensor_t *loss = build(op, x);
    const kaze_tensor_t *g;
    int64_t i, n, worst_i = 0;
    double worst = 0.0, wa = 0.0, wb = 0.0;

    if (loss == NULL) {
        printf("FAIL %-18s forward/backward returned NULL\n", name);
        failures++;
        return;
    }
    if (!kaze_tape_backward(tape, loss)) {
        printf("FAIL %-18s backward returned false\n", name);
        failures++;
        return;
    }
    g = kaze_tape_grad(tape, x);
    if (g == NULL) {
        printf("FAIL %-18s no gradient on the watched tensor\n", name);
        failures++;
        return;
    }
    n = kaze_tensor_numel(x);
    for (i = 0; i < n; i++) {
        double a = (double)kaze_tensor_get(g, i);
        double lp = loss_value(op, x, i, eps);
        double lm = loss_value(op, x, i, -eps);
        double b = (lp - lm) / (2.0 * eps);
        double sc = fabs(a) > 1.0 ? fabs(a) : 1.0;
        double d = fabs(a - b) / sc;
        if (!isfinite(d)) d = 1e9;
        if (d > worst) { worst = d; worst_i = i; wa = a; wb = b; }
    }
    if (worst <= 2e-3) {
        printf("PASS %-18s max relative error %.3e\n", name, worst);
    } else {
        printf("FAIL %-18s max relative error %.3e at %lld analytic=%.6f numeric=%.6f\n",
               name, worst, (long long)worst_i, wa, wb);
        failures++;
    }
}

static void check(int op, const char *name, kaze_tensor_t *x)
{
    check_eps(op, name, x, 1e-3);
}

int main(void)
{
    int64_t s23[2] = { 2, 3 }, s26[2] = { 2, 6 }, s24[2] = { 2, 4 }, s32[2] = { 3, 2 };
    int64_t s22[2] = { 2, 2 };
    int64_t s235[3] = { 2, 3, 5 }, s44[2] = { 4, 4 };
    int64_t s1233[4] = { 1, 2, 3, 3 }, s2234[4] = { 2, 2, 3, 4 };
    int64_t s433[3] = { 4, 3, 3 }, s2322[4] = { 2, 3, 2, 2 };
    kaze_tensor_t *x;

    if (!kaze_arena_init_heap(&arena, (size_t)128 * 1024 * 1024)) {
        printf("FAIL arena\n");
        return 1;
    }
    tape = kaze_tape_new_owned();
    if (tape == NULL) {
        printf("FAIL tape\n");
        return 1;
    }

    x = ramp(2, s23, 0.5, 0.1);            check(0, "neg", x);
    check(1, "div", x);
    x = ramp(2, s23, 0.5, 0.1);            check(2, "exp", x);
    x = ramp(2, s23, 0.5, 0.1);            check(3, "log", x);
    x = ramp(2, s23, 0.5, 0.1);            check(4, "sqrt", x);
    x = ramp(2, s23, 0.5, 0.1);            check(5, "pow", x);
    x = ramp(2, s23, -1.0, 0.4);           check(6, "tanh", x);
    x = ramp(2, s23, -1.0, 0.4);           check(7, "sigmoid", x);
    x = ramp(2, s23, -1.0, 0.4);           check(8, "sin", x);
    x = ramp(2, s23, -1.0, 0.4);           check(9, "cos", x);
    x = ramp(2, s23, -1.0, 0.4);           check(10, "clamp", x);
    x = ramp(2, s23, -0.5, 0.2);           check(11, "sum_axis", x);
    x = ramp(2, s23, 0.5, 0.1);            check(12, "mean_axis", x);
    x = ramp(2, s23, -0.5, 0.2);           check(13, "max_axis", x);
    x = ramp(2, s23, -1.0, 0.4);           check(14, "bce_with_logits", x);
    x = ramp(2, s23, -1.0, 0.4);           check(15, "huber", x);
    x = ramp(2, s24, 0.5, 0.1);            check(16, "gather axis1", x);
    x = ramp(2, s22, 0.5, 0.1);            check(17, "scatter_add src", x);
    x = ramp(2, s44, 0.5, 0.1);            check(18, "rope", x);
    x = ramp(2, s23, 0.5, 0.1);            check(19, "masked_fill", x);
    x = ramp(3, s235, 0.5, 0.1);           check(20, "conv1d x", x);
    x = ramp(4, s1233, 0.5, 0.1);          check(21, "conv_t2 x", x);
    x = ramp(2, s23, 0.5, 0.1);            check(22, "matmul_t r2", x);
    x = ramp(4, s2234, 0.5, 0.1);          check(23, "matmul_t r4", x);
    x = ramp(4, s2234, 0.5, 0.1);          check(24, "matmul bcast", x);
    x = ramp(2, s26, 0.5, 0.1);            check(25, "slice_last", x);
    x = ramp(2, s23, 0.8, 0.05);           check(26, "div denom", x);
    x = ramp(4, s2234, 0.5, 0.1);          check(27, "matmul_t rhs", x);
    x = ramp(3, s433, 0.5, 0.1);           check_eps(28, "conv1d kernel", x, 1e-2);
    x = ramp(4, s2322, 0.5, 0.1);          check_eps(29, "conv_t2 kernel", x, 1e-2);
    x = ramp(2, s32, 0.5, 0.1);            check(30, "scatter_add dst", x);
    x = ramp(2, s32, 0.5, 0.1);            check(31, "gather axis0", x);

    printf("\ngradcheck 19.8: %s (%d failure%s)\n", failures == 0 ? "PASS" : "FAIL",
           failures, failures == 1 ? "" : "s");
    return failures == 0 ? 0 : 1;
}
