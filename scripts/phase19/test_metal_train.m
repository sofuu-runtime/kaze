/* test_metal_train.m -- Plan 19 gate 19.6, Metal half: GPU training path.
 *
 * What this proves, in order:
 *   1. the Metal training backend is reachable and its shaders compiled;
 *   2. a [4,8]x[8,3] forward pass on the GPU matches a double precision CPU
 *      reference;
 *   3. its backward pass matches a hand-written analytic reference for both
 *      dX and dW (no finite differences: the reference differentiates
 *      Y = X @ W by hand);
 *   4. the same for a ragged [37,41]x[41,29] layer, which is large enough to
 *      take the tiled GEMM kernel instead of the one-thread-per-output one;
 *   5. 50 AdamW steps on the GPU track a CPU reference of the exact
 *      kaze_opt_adamw arithmetic (kaze_autograd.c);
 *   6. relu / gelu / silu match a CPU reference and, additionally, Kaze's own
 *      kaze_tensor_relu / kaze_tensor_gelu / kaze_tensor_silu kernels;
 *   7. a failed call leaves a readable reason in kaze_metal_last_error().
 *
 * Every numeric comparison is elementwise, abs(diff) <= 1e-3, and each line
 * reports the measured maximum difference. On a machine with no Metal device
 * (or no working runtime MSL compiler) the harness prints SKIP with the exact
 * reason from the backend and exits 0.
 *
 * Build (the exact line used to produce the results in the Plan 19 report):
 *   clang -std=c99 -I dist scripts/phase19/test_metal_train.m \
 *       dist/kaze_metal.m dist/kaze_tensor.c dist/kaze_gpu.c dist/kaze_gemm_avx2.c dist/kaze_rt.c dist/kaze_quant.c \
 *       -framework Metal -framework MetalPerformanceShaders \
 *       -framework Foundation -lm -o /tmp/kaze-p19-work/metal-train/test_metal_train
 *
 * -framework MetalPerformanceShaders and dist/kaze_quant.c are required by the
 * pre-existing MPS matmul in kaze_metal.m and by kaze_tensor.c; they are not
 * needed by the training API itself.
 *
 * Exit status: 0 when every check passed (or the run was skipped), 1 when any
 * check failed.
 */

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>

#include "kaze_rt.h"
#include "kaze_tensor.h"
#include "kaze_metal.h"

#define KAZE_TEST_TOL 1e-3

static int g_checks;
static int g_failed;

/* ------------------------------------------------------------------------- */
/* Reporting                                                                  */
/* ------------------------------------------------------------------------- */

static void record(const char *name, int ok, const char *detail)
{
    g_checks++;
    if (!ok) {
        g_failed++;
    }
    printf("  %-46s %s   %s\n", name, ok ? "PASS" : "FAIL", detail);
}

static void record_diff(const char *name, int ok, double diff, double tol)
{
    char detail[128];

    (void)snprintf(detail, sizeof detail, "max|gpu-cpu| = %.3e  (tol %.0e)", diff, tol);
    record(name, ok, detail);
}

/* NaN propagates: any non-finite difference makes max() non-finite, which
 * fails the <= tolerance test instead of slipping through. */
static double max_abs_diff(const float *got, const double *ref, int64_t n)
{
    double worst = 0.0;
    int64_t i;

    for (i = 0; i < n; i++) {
        double d = fabs((double)got[i] - ref[i]);
        if (!(d <= worst)) {
            worst = d;
        }
    }
    return worst;
}

static int all_finite(const float *a, int64_t n)
{
    int64_t i;

    for (i = 0; i < n; i++) {
        if (!isfinite((double)a[i])) {
            return 0;
        }
    }
    return 1;
}

/* ------------------------------------------------------------------------- */
/* CPU references (double precision, written from the algebra)               */
/* ------------------------------------------------------------------------- */

/* Y [B,H] = X [B,D] @ W [D,H]. */
static void ref_forward(const float *x, const float *w, double *y,
                        int b, int d, int h)
{
    int i, j, k;

    for (i = 0; i < b; i++) {
        for (j = 0; j < h; j++) {
            double sum = 0.0;
            for (k = 0; k < d; k++) {
                sum += (double)x[i * d + k] * (double)w[k * h + j];
            }
            y[i * h + j] = sum;
        }
    }
}

/* dX = dY @ W^T and dW = X^T @ dY, differentiated by hand from Y = X @ W. */
static void ref_backward(const float *x, const float *w, const float *dy,
                         double *dx, double *dw, int b, int d, int h)
{
    int i, j, k;

    for (i = 0; i < b; i++) {
        for (j = 0; j < d; j++) {
            double sum = 0.0;
            for (k = 0; k < h; k++) {
                sum += (double)dy[i * h + k] * (double)w[j * h + k];
            }
            dx[i * d + j] = sum;
        }
    }
    for (i = 0; i < d; i++) {
        for (j = 0; j < h; j++) {
            double sum = 0.0;
            for (k = 0; k < b; k++) {
                sum += (double)x[k * d + i] * (double)dy[k * h + j];
            }
            dw[i * h + j] = sum;
        }
    }
}

/* The kaze_opt_adamw update, transcribed (decoupled weight decay, bias
 * corrections in double). */
static void ref_adamw_step(double *p, const float *g, double *m, double *v,
                           int64_t n, double lr, double b1, double b2,
                           double eps, double wd, int64_t step)
{
    double b1c = 1.0 - pow(b1, (double)step);
    double b2c = 1.0 - pow(b2, (double)step);
    int64_t i;

    for (i = 0; i < n; i++) {
        double gi = (double)g[i];
        double mi = b1 * m[i] + (1.0 - b1) * gi;
        double vi = b2 * v[i] + (1.0 - b2) * gi * gi;
        double mh = mi / b1c;
        double vh = vi / b2c;
        double update = mh / (sqrt(vh) + eps) + wd * p[i];

        m[i] = mi;
        v[i] = vi;
        p[i] = p[i] - lr * update;
    }
}

static float ref_relu(float v)
{
    return (v > 0.0f) ? v : 0.0f;
}

static float ref_gelu(float v)
{
    double d = (double)v;
    return (float)(0.5 * d * (1.0 + erf(d * 0.70710678118654752440)));
}

static float ref_silu(float v)
{
    double d = (double)v;
    return (float)(d / (1.0 + exp(-d)));
}

/* ------------------------------------------------------------------------- */
/* Deterministic inputs                                                       */
/* ------------------------------------------------------------------------- */

static uint32_t g_rng = 12345u;

static float rnd(void)
{
    g_rng = g_rng * 1664525u + 1013904223u;
    return ((float)((g_rng >> 8) & 0xFFFFFFu) / 8388608.0f) - 1.0f; /* [-1,1) */
}

static void make_grad(float *g, int64_t n, int64_t step, uint32_t seed)
{
    uint32_t s = seed + (uint32_t)(step * 7919);
    int64_t i;

    for (i = 0; i < n; i++) {
        s = s * 1664525u + 1013904223u;
        g[i] = (((float)((s >> 8) & 0xFFFFFFu) / 8388608.0f) - 1.0f) * 0.5f;
    }
}

/* ------------------------------------------------------------------------- */
/* Checks                                                                     */
/* ------------------------------------------------------------------------- */

static void check_forward(void)
{
    enum { B = 4, D = 8, H = 3 };
    float x[B * D];
    float w[D * H];
    float y_gpu[B * H];
    double y_cpu[B * H];
    double diff;
    int ok;
    int i;

    for (i = 0; i < B * D; i++) {
        x[i] = rnd();
    }
    for (i = 0; i < D * H; i++) {
        w[i] = rnd();
    }
    ref_forward(x, w, y_cpu, B, D, H);

    /* kaze_metal_matmul_msl takes GEMM dims (m, n, k) for A [m,k] @ B [k,n],
     * so the layer [B,D] @ [D,H] is (m, n, k) = (B, H, D). */
    ok = kaze_metal_msl_available() && kaze_metal_matmul_msl(x, w, y_gpu, B, H, D);
    if (!ok) {
        printf("    (forward failed: %s)\n", kaze_metal_last_error());
        record_diff("forward  [4,8]x[8,3] = X @ W", 0, INFINITY, KAZE_TEST_TOL);
        return;
    }
    diff = max_abs_diff(y_gpu, y_cpu, B * H);
    record_diff("forward  [4,8]x[8,3] = X @ W",
                all_finite(y_gpu, B * H) && diff <= KAZE_TEST_TOL, diff, KAZE_TEST_TOL);
}

static void check_backward_small(void)
{
    enum { B = 4, D = 8, H = 3 };
    float x[B * D];
    float w[D * H];
    float dy[B * H];
    float dx_gpu[B * D];
    float dw_gpu[D * H];
    double dx_cpu[B * D];
    double dw_cpu[D * H];
    double diff_dx, diff_dw;
    int rc;
    int i;

    for (i = 0; i < B * D; i++) {
        x[i] = rnd();
    }
    for (i = 0; i < D * H; i++) {
        w[i] = rnd();
    }
    for (i = 0; i < B * H; i++) {
        dy[i] = rnd();
    }
    ref_backward(x, w, dy, dx_cpu, dw_cpu, B, D, H);

    rc = kaze_metal_matmul_backward(x, w, dy, dx_gpu, dw_gpu, B, D, H);
    if (rc != 0) {
        printf("    (matmul_backward failed: %s)\n", kaze_metal_last_error());
        record_diff("backward dX [4,8] = dY @ W^T", 0, INFINITY, KAZE_TEST_TOL);
        record_diff("backward dW [8,3] = X^T @ dY", 0, INFINITY, KAZE_TEST_TOL);
        return;
    }
    diff_dx = max_abs_diff(dx_gpu, dx_cpu, B * D);
    diff_dw = max_abs_diff(dw_gpu, dw_cpu, D * H);
    record_diff("backward dX [4,8] = dY @ W^T",
                all_finite(dx_gpu, B * D) && diff_dx <= KAZE_TEST_TOL,
                diff_dx, KAZE_TEST_TOL);
    record_diff("backward dW [8,3] = X^T @ dY",
                all_finite(dw_gpu, D * H) && diff_dw <= KAZE_TEST_TOL,
                diff_dw, KAZE_TEST_TOL);
}

/* Ragged shapes force the tiled GEMM path and partial edge tiles. */
static void check_backward_ragged(void)
{
    enum { B = 37, D = 41, H = 29 };
    const int64_t n_x = (int64_t)B * D;
    const int64_t n_w = (int64_t)D * H;
    const int64_t n_y = (int64_t)B * H;
    float *x = (float *)malloc(sizeof(float) * (size_t)n_x);
    float *w = (float *)malloc(sizeof(float) * (size_t)n_w);
    float *dy = (float *)malloc(sizeof(float) * (size_t)n_y);
    float *dx_gpu = (float *)malloc(sizeof(float) * (size_t)n_x);
    float *dw_gpu = (float *)malloc(sizeof(float) * (size_t)n_w);
    double *dx_cpu = (double *)malloc(sizeof(double) * (size_t)n_x);
    double *dw_cpu = (double *)malloc(sizeof(double) * (size_t)n_w);
    double diff_dx, diff_dw;
    int rc;
    int64_t i;

    if (x == NULL || w == NULL || dy == NULL || dx_gpu == NULL || dw_gpu == NULL ||
        dx_cpu == NULL || dw_cpu == NULL) {
        record("ragged backward dX/dW [37,41]x[41,29]", 0, "malloc failed");
        free(x); free(w); free(dy); free(dx_gpu); free(dw_gpu);
        free(dx_cpu); free(dw_cpu);
        return;
    }
    for (i = 0; i < n_x; i++) {
        x[i] = rnd();
    }
    for (i = 0; i < n_w; i++) {
        w[i] = rnd();
    }
    for (i = 0; i < n_y; i++) {
        dy[i] = rnd();
    }
    ref_backward(x, w, dy, dx_cpu, dw_cpu, B, D, H);

    rc = kaze_metal_matmul_backward(x, w, dy, dx_gpu, dw_gpu, B, D, H);
    if (rc != 0) {
        printf("    (matmul_backward failed: %s)\n", kaze_metal_last_error());
        record_diff("ragged backward dX [37,41], dW [41,29]", 0, INFINITY, KAZE_TEST_TOL);
        free(x); free(w); free(dy); free(dx_gpu); free(dw_gpu);
        free(dx_cpu); free(dw_cpu);
        return;
    }
    diff_dx = max_abs_diff(dx_gpu, dx_cpu, n_x);
    diff_dw = max_abs_diff(dw_gpu, dw_cpu, n_w);
    record_diff("ragged backward dX [37,41] = dY @ W^T",
                all_finite(dx_gpu, n_x) && diff_dx <= KAZE_TEST_TOL,
                diff_dx, KAZE_TEST_TOL);
    record_diff("ragged backward dW [41,29] = X^T @ dY",
                all_finite(dw_gpu, n_w) && diff_dw <= KAZE_TEST_TOL,
                diff_dw, KAZE_TEST_TOL);
    free(x); free(w); free(dy); free(dx_gpu); free(dw_gpu);
    free(dx_cpu); free(dw_cpu);
}

static void check_adamw(void)
{
    enum { N = 257, STEPS = 50 };
    const double lr = 0.01;
    const double beta1 = 0.9;
    const double beta2 = 0.999;
    const double eps = 1e-8;
    const double wd = 0.01;
    float *p = (float *)malloc(sizeof(float) * N);
    float *g = (float *)malloc(sizeof(float) * N);
    float *m = (float *)malloc(sizeof(float) * N);
    float *v = (float *)malloc(sizeof(float) * N);
    double *cp = (double *)malloc(sizeof(double) * N);
    double *cm = (double *)malloc(sizeof(double) * N);
    double *cv = (double *)malloc(sizeof(double) * N);
    double diff_p;
    int ok = 1;
    int step;
    int i;

    if (p == NULL || g == NULL || m == NULL || v == NULL ||
        cp == NULL || cm == NULL || cv == NULL) {
        record("AdamW 50 steps on 257 params", 0, "malloc failed");
        free(p); free(g); free(m); free(v); free(cp); free(cm); free(cv);
        return;
    }
    for (i = 0; i < N; i++) {
        p[i] = rnd();
        m[i] = 0.0f;
        v[i] = 0.0f;
        cp[i] = (double)p[i];
        cm[i] = 0.0;
        cv[i] = 0.0;
    }
    for (step = 1; step <= STEPS && ok; step++) {
        make_grad(g, N, (int64_t)step, 987654321u);
        if (kaze_metal_adamw(p, g, m, v, N, (float)lr, (float)beta1, (float)beta2,
                             (float)eps, (float)wd, (int64_t)step) != 0) {
            printf("    (adamw failed at step %d: %s)\n", step, kaze_metal_last_error());
            ok = 0;
            break;
        }
        ref_adamw_step(cp, g, cm, cv, N, lr, beta1, beta2, eps, wd, (int64_t)step);
    }
    diff_p = ok ? max_abs_diff(p, cp, N) : INFINITY;
    record_diff("AdamW 50 steps, 257 params", ok && all_finite(p, N) &&
                diff_p <= KAZE_TEST_TOL, diff_p, KAZE_TEST_TOL);
    if (ok) {
        printf("    (informational: max|dm| = %.3e, max|dv| = %.3e, p[0] = %.3e)\n",
               max_abs_diff(m, cm, N), max_abs_diff(v, cv, N),
               fabs((double)p[0]));
    }
    free(p); free(g); free(m); free(v); free(cp); free(cm); free(cv);
}

static void check_elementwise(void)
{
    enum { N = 1001 };
    static const char *const names[3] = {"relu", "gelu", "silu"};
    float *x = (float *)malloc(sizeof(float) * N);
    float *y = (float *)malloc(sizeof(float) * N);
    double *ref = (double *)malloc(sizeof(double) * N);
    int64_t i;
    int op;

    if (x == NULL || y == NULL || ref == NULL) {
        record("elementwise relu/gelu/silu", 0, "malloc failed");
        free(x); free(y); free(ref);
        return;
    }
    for (i = 0; i < N; i++) {
        x[i] = -8.0f + 16.0f * (float)i / (float)(N - 1);
    }
    for (op = 0; op < 3; op++) {
        char label[96];
        double diff;
        int rc;

        for (i = 0; i < N; i++) {
            switch (op) {
            case 0: ref[i] = (double)ref_relu(x[i]); break;
            case 1: ref[i] = (double)ref_gelu(x[i]); break;
            default: ref[i] = (double)ref_silu(x[i]); break;
            }
        }
        (void)snprintf(label, sizeof label, "elementwise %s on %d values", names[op], (int)N);
        rc = kaze_metal_elementwise(names[op], x, y, N);
        if (rc != 0) {
            printf("    (%s failed: %s)\n", names[op], kaze_metal_last_error());
            record_diff(label, 0, INFINITY, KAZE_TEST_TOL);
            continue;
        }
        diff = max_abs_diff(y, ref, N);
        record_diff(label, all_finite(y, N) && diff <= KAZE_TEST_TOL, diff, KAZE_TEST_TOL);
    }
    free(x); free(y); free(ref);
}

/* Cross-check the GPU activations against the CPU kernels that ship in
 * kaze_tensor.c: this binary links them, so the comparison is against the
 * runtime Kaze itself uses, not against a second hand-written formula. */
static void check_runtime_parity(void)
{
    enum { N = 1001 };
    static const char *const names[3] = {"relu", "gelu", "silu"};
    float *x = (float *)malloc(sizeof(float) * N);
    float *y = (float *)malloc(sizeof(float) * N);
    kaze_arena_t arena;
    int64_t shape[1];
    int ok_arena;
    int64_t i;
    int op;

    if (x == NULL || y == NULL) {
        record("runtime kernel parity", 0, "malloc failed");
        free(x); free(y);
        return;
    }
    for (i = 0; i < N; i++) {
        x[i] = -8.0f + 16.0f * (float)i / (float)(N - 1);
    }
    ok_arena = kaze_arena_init_heap(&arena, 4u << 20);
    if (!ok_arena) {
        record("runtime kernel parity", 0, "arena allocation failed");
        free(x); free(y);
        return;
    }
    shape[0] = (int64_t)N;
    for (op = 0; op < 3; op++) {
        kaze_tensor_t *tin = kaze_tensor_from_f32(&arena, x, 1, shape, "x");
        kaze_tensor_t *tout = NULL;
        char label[96];
        double worst = 0.0;
        int rc;

        if (tin != NULL) {
            if (op == 0) {
                tout = kaze_tensor_relu(&arena, tin);
            } else if (op == 1) {
                tout = kaze_tensor_gelu(&arena, tin);
            } else {
                tout = kaze_tensor_silu(&arena, tin);
            }
        }
        (void)snprintf(label, sizeof label, "%s == kaze_tensor_%s", names[op], names[op]);
        if (tin == NULL || tout == NULL) {
            record(label, 0, "kaze_tensor_* returned NULL");
            continue;
        }
        rc = kaze_metal_elementwise(names[op], x, y, N);
        if (rc != 0) {
            printf("    (%s failed: %s)\n", names[op], kaze_metal_last_error());
            record(label, 0, "GPU elementwise failed");
            continue;
        }
        for (i = 0; i < N; i++) {
            double d = fabs((double)y[i] - (double)kaze_tensor_get(tout, i));
            if (d > worst) {
                worst = d;
            }
        }
        record_diff(label, worst <= KAZE_TEST_TOL, worst, KAZE_TEST_TOL);
    }
    kaze_arena_free(&arena);
    free(x); free(y);
}

/* A rejected call must leave a reason behind, otherwise a caller cannot tell
 * "no GPU" from "bad arguments". */
static void check_error_text(void)
{
    float x[4] = {1.0f, -2.0f, 3.0f, -4.0f};
    float y[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    const char *reason;
    int rc;

    kaze_metal_clear_error();
    if (kaze_metal_last_error()[0] != '\0') {
        record("clear_error / last_error", 0, "clear did not empty the buffer");
        return;
    }
    rc = kaze_metal_elementwise("not_an_op", x, y, 4);
    reason = kaze_metal_last_error();
    record("last_error explains a rejected op", rc != 0 && reason[0] != '\0', reason);

    /* Leave the buffer clean for any later call. */
    kaze_metal_clear_error();
}

int main(void)
{
    struct rusage usage;

    printf("Kaze Metal training harness -- Plan 19 gate 19.6 (GPU half)\n");
    printf("==========================================================\n");

    if (!kaze_metal_train_available()) {
        printf("SKIP: no working Metal training backend on this machine.\n");
        printf("      reason: %s\n", kaze_metal_last_error());
        return 0;
    }
    printf("backend: Metal training shaders compiled at runtime, pipelines ready\n");
    printf("tolerance: abs(gpu - cpu) <= %.0e on every element\n\n", KAZE_TEST_TOL);

    check_forward();
    check_backward_small();
    check_backward_ragged();
    check_adamw();
    check_elementwise();
    check_runtime_parity();
    check_error_text();

    printf("\nSUMMARY: %d checks, %d passed, %d failed -> %s\n",
           g_checks, g_checks - g_failed, g_failed, (g_failed == 0) ? "PASS" : "FAIL");
    if (getrusage(RUSAGE_SELF, &usage) == 0) {
        printf("peak RSS: %.2f MiB (ru_maxrss = %ld bytes)\n",
               (double)usage.ru_maxrss / (1024.0 * 1024.0), (long)usage.ru_maxrss);
    }
    return (g_failed == 0) ? 0 : 1;
}
