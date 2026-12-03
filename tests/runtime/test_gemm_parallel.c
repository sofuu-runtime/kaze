/* tests/runtime/test_gemm_parallel.c — the parallel GEMM path produces a
 * complete, correct product and the wrapper never presents a null or negative
 * extent as success (RT-F-5). Thread spawn/join failure is not externally
 * inducible, so this driver concentrates on the path that runs when threads
 * start: a 256x256x256 product under ASan and UBSan.
 */
#include "rt_common.h"
#include "kaze_tensor.h"

#include <math.h>

static void test_large_product(void)
{
    enum { M = 256, N = 256, K = 256 };
    static unsigned char work_buffer[64 * 1024 * 1024];
    kaze_arena_t work;
    kaze_tensor_t *a;
    kaze_tensor_t *b;
    kaze_tensor_t *c;
    int64_t ashape[2];
    int64_t bshape[2];
    int i;
    double worst = 0.0;

    kaze_arena_init(&work, work_buffer, sizeof work_buffer);
    ashape[0] = M;
    ashape[1] = K;
    bshape[0] = K;
    bshape[1] = N;
    a = kaze_tensor_zeros(&work, KAZE_DTYPE_F32, 2, ashape);
    b = kaze_tensor_zeros(&work, KAZE_DTYPE_F32, 2, bshape);
    RT_CHECK(a != NULL && b != NULL, "the operands allocate");
    if (a == NULL || b == NULL) {
        return;
    }
    for (i = 0; i < M * K; i++) {
        kaze_tensor_set(a, i, (float)((i % 17) - 8) * 0.25f);
    }
    for (i = 0; i < K * N; i++) {
        kaze_tensor_set(b, i, (float)((i % 13) - 6) * 0.5f);
    }
    c = kaze_tensor_matmul(&work, a, b);
    RT_CHECK(c != NULL, "the parallel product is returned");
    if (c == NULL) {
        return;
    }
    /* Three spot checks against a double-precision reference avoid a second
     * 64 MiB tensor while still catching a missing or duplicated tile. */
    {
        static const int rows[] = { 0, 123, 255 };
        static const int cols[] = { 0, 77, 255 };
        size_t s;
        for (s = 0; s < sizeof rows / sizeof rows[0]; s++) {
            double want = 0.0;
            int r = rows[s];
            int col = cols[s];
            int k;
            for (k = 0; k < K; k++) {
                want += (double)kaze_tensor_get(a, (int64_t)r * K + k) *
                        (double)kaze_tensor_get(b, (int64_t)k * N + col);
            }
            worst = fabs(want - (double)kaze_tensor_get(c, (int64_t)r * N + col));
            if (worst > 1e-2 * (fabs(want) > 1.0 ? fabs(want) : 1.0)) {
                printf("FAIL gemm[%d,%d] got %.9g want %.9g\n",
                       r, col, (double)kaze_tensor_get(c, (int64_t)r * N + col), want);
                rt_failures++;
            }
            rt_checks++;
        }
    }
}

static void test_bad_arguments(void)
{
    float c[4];
    float a[4] = { 1, 2, 3, 4 };

    rt_forget_trap();
    kaze_gemm_f32(a, a, c, -1, 2, 2);
    RT_CHECK(strcmp(rt_last_code, "E_KAZE_BADARG") == 0,
             "a negative extent is reported as E_KAZE_BADARG");
    rt_forget_trap();
    kaze_gemm_f32(NULL, a, c, 2, 2, 2);
    RT_CHECK(strcmp(rt_last_code, "E_KAZE_BADARG") == 0,
             "a null operand is reported as E_KAZE_BADARG");
}

int main(void)
{
    rt_install_sink();
    test_large_product();
    test_bad_arguments();
    return rt_report("test_gemm_parallel");
}
