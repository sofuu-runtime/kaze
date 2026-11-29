/* kaze_gemm_avx2.h -- Plan 19 Pillar 4.2: x86_64 AVX2/FMA GEMM microkernel.
 *
 * The kernel is compiled only when the translation unit is built with
 * -mavx2 -mfma; otherwise kaze_gemm_has_avx2() reports 0 and
 * kaze_gemm_f32_avx2() returns false so the caller keeps its portable path.
 *
 * Leading dimensions are explicit (lda/ldb/ldc) so the caller can hand the
 * kernel a tile of a larger matrix: a is m x k with row stride lda, b is
 * k x n with row stride ldb, c is m x n with row stride ldc.
 */
#ifndef KAZE_GEMM_AVX2_H
#define KAZE_GEMM_AVX2_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

bool kaze_gemm_has_avx2(void);

/* c = a * b over a tile. Returns false when the kernel was not compiled in
 * (caller falls back) or when an argument is unusable. */
bool kaze_gemm_f32_avx2(const float *a, const float *b, float *c,
                        int64_t m, int64_t n, int64_t k,
                        int64_t lda, int64_t ldb, int64_t ldc);

#ifdef __cplusplus
}
#endif

#endif /* KAZE_GEMM_AVX2_H */
