/* kaze_gemm_avx2.c -- Plan 19 Pillar 4.2: AVX2/FMA microkernel for F32 GEMM.
 *
 * Blocking: four rows of A against eight (or four) columns of B, accumulated in
 * registers with FMA. A is broadcast, B is loaded once per k-step and reused by
 * all four row accumulators, which is the shape the portable loop in
 * kaze_tensor.c cannot express.
 *
 * Built only with -mavx2 -mfma. Without those flags the whole file collapses to
 * the stub below, so an arm64 build links and reports has_avx2() == 0.
 */
#include "kaze_gemm_avx2.h"

#include <stddef.h>

#if defined(__AVX2__)

#include <immintrin.h>

bool kaze_gemm_has_avx2(void) { return true; }

static void gemm_tile_scalar(const float *a, const float *b, float *c,
                             int64_t m, int64_t n, int64_t k,
                             int64_t lda, int64_t ldb, int64_t ldc)
{
    int64_t i, j, p;

    for (i = 0; i < m; i++) {
        for (j = 0; j < n; j++) {
            float acc = 0.0f;
            for (p = 0; p < k; p++) {
                acc += a[i * lda + p] * b[p * ldb + j];
            }
            c[i * ldc + j] = acc;
        }
    }
}

bool kaze_gemm_f32_avx2(const float *a, const float *b, float *c,
                        int64_t m, int64_t n, int64_t k,
                        int64_t lda, int64_t ldb, int64_t ldc)
{
    int64_t i = 0, j = 0, p;

    if (a == NULL || b == NULL || c == NULL || m < 0 || n < 0 || k < 0) {
        return false;
    }
    if (lda < k || ldb < n || ldc < n) {
        return false;
    }

    for (; i + 4 <= m; i += 4) {
        j = 0;
        for (; j + 8 <= n; j += 8) {
            __m256 c0 = _mm256_setzero_ps();
            __m256 c1 = _mm256_setzero_ps();
            __m256 c2 = _mm256_setzero_ps();
            __m256 c3 = _mm256_setzero_ps();
            for (p = 0; p < k; p++) {
                __m256 bv = _mm256_loadu_ps(b + p * ldb + j);
                c0 = _mm256_fmadd_ps(_mm256_set1_ps(a[(i + 0) * lda + p]), bv, c0);
                c1 = _mm256_fmadd_ps(_mm256_set1_ps(a[(i + 1) * lda + p]), bv, c1);
                c2 = _mm256_fmadd_ps(_mm256_set1_ps(a[(i + 2) * lda + p]), bv, c2);
                c3 = _mm256_fmadd_ps(_mm256_set1_ps(a[(i + 3) * lda + p]), bv, c3);
            }
            _mm256_storeu_ps(c + (i + 0) * ldc + j, c0);
            _mm256_storeu_ps(c + (i + 1) * ldc + j, c1);
            _mm256_storeu_ps(c + (i + 2) * ldc + j, c2);
            _mm256_storeu_ps(c + (i + 3) * ldc + j, c3);
        }
        for (; j + 4 <= n; j += 4) {
            __m128 c0 = _mm_setzero_ps();
            __m128 c1 = _mm_setzero_ps();
            __m128 c2 = _mm_setzero_ps();
            __m128 c3 = _mm_setzero_ps();
            for (p = 0; p < k; p++) {
                __m128 bv = _mm_loadu_ps(b + p * ldb + j);
                c0 = _mm_fmadd_ps(_mm_set1_ps(a[(i + 0) * lda + p]), bv, c0);
                c1 = _mm_fmadd_ps(_mm_set1_ps(a[(i + 1) * lda + p]), bv, c1);
                c2 = _mm_fmadd_ps(_mm_set1_ps(a[(i + 2) * lda + p]), bv, c2);
                c3 = _mm_fmadd_ps(_mm_set1_ps(a[(i + 3) * lda + p]), bv, c3);
            }
            _mm_storeu_ps(c + (i + 0) * ldc + j, c0);
            _mm_storeu_ps(c + (i + 1) * ldc + j, c1);
            _mm_storeu_ps(c + (i + 2) * ldc + j, c2);
            _mm_storeu_ps(c + (i + 3) * ldc + j, c3);
        }
        if (j < n) {
            gemm_tile_scalar(a + i * lda, b + j, c + i * ldc + j,
                             4, n - j, k, lda, ldb, ldc);
        }
    }
    if (i < m) {
        gemm_tile_scalar(a + i * lda, b, c + i * ldc, m - i, n, k, lda, ldb, ldc);
    }
    return true;
}

#else /* !__AVX2__ */

bool kaze_gemm_has_avx2(void) { return false; }

bool kaze_gemm_f32_avx2(const float *a, const float *b, float *c,
                        int64_t m, int64_t n, int64_t k,
                        int64_t lda, int64_t ldb, int64_t ldc)
{
    (void)a; (void)b; (void)c; (void)m; (void)n; (void)k;
    (void)lda; (void)ldb; (void)ldc;
    return false;
}

#endif /* __AVX2__ */
