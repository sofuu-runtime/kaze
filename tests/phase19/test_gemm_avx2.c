#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include "kaze_tensor.h"
#include "kaze_gemm_avx2.h"

/* Verifies the GEMM dispatch and the AVX2 microkernel against an independent
 * scalar reference over shapes that exercise every remainder path: fewer than
 * four rows, fewer than eight columns, fewer than four columns, k not a
 * multiple of the vector width, and sizes large enough to leave the
 * single-threaded branch. */
static double check_shape(int64_t m, int64_t n, int64_t k, int direct)
{
    float *a = malloc((size_t)(m * k) * sizeof(float));
    float *b = malloc((size_t)(k * n) * sizeof(float));
    float *c = malloc((size_t)(m * n) * sizeof(float));
    int64_t i, j, t;
    double worst = 0.0;

    for (i = 0; i < m * k; i++) a[i] = (float)((i * 37 % 19) - 9) * 0.25f;
    for (i = 0; i < k * n; i++) b[i] = (float)((i * 53 % 23) - 11) * 0.125f;
    for (i = 0; i < m * n; i++) c[i] = 0.0f;

    if (direct) {
        if (!kaze_gemm_f32_avx2(a, b, c, m, n, k, k, n, n)) {
            free(a); free(b); free(c);
            return 1e30;
        }
    } else {
        kaze_gemm_f32(a, b, c, m, n, k);
    }

    for (i = 0; i < m; i++) {
        for (j = 0; j < n; j++) {
            double acc = 0.0, d;
            for (t = 0; t < k; t++) acc += (double)a[i * k + t] * (double)b[t * n + j];
            d = fabs((double)c[i * n + j] - acc);
            if (d > worst) worst = d;
        }
    }
    free(a); free(b); free(c);
    return worst;
}

int main(void)
{
    static const int64_t shapes[][3] = {
        {1, 1, 1}, {1, 5, 3}, {3, 7, 9}, {4, 4, 4}, {4, 8, 8}, {5, 9, 7},
        {7, 5, 9}, {8, 8, 8}, {9, 17, 13}, {17, 33, 21}, {33, 9, 65},
        {64, 64, 64}, {65, 67, 71}, {128, 128, 128}
    };
    int has = kaze_gemm_has_avx2() ? 1 : 0;
    size_t s;
    double worst = 0.0, w;

    for (s = 0; s < sizeof(shapes) / sizeof(shapes[0]); s++) {
        w = check_shape(shapes[s][0], shapes[s][1], shapes[s][2], 0);
        if (w > worst) worst = w;
        if (has) {
            w = check_shape(shapes[s][0], shapes[s][1], shapes[s][2], 1);
            if (w > worst) worst = w;
        }
    }
    printf("has_avx2=%d shapes=%zu worst=%.3e\n",
           has, sizeof(shapes) / sizeof(shapes[0]), worst);
    if (worst > 1e-3) {
        printf("FAIL gemm mismatch\n");
        return 1;
    }
    if (has) {
        printf("PASS avx2 kernel matches scalar across all shapes, worst %.3e\n", worst);
    } else {
        printf("PASS avx2 not compiled in; portable path matches scalar, worst %.3e\n", worst);
    }
    return 0;
}
