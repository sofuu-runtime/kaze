/* test_gpu_hooks_199.c -- Plan 19 gate 19.9a, host half.
 *
 * Metal cannot be exercised on every build host (the MSL compiler service is
 * optional and absent in CI sandboxes).  This harness proves the half that is
 * host-independent: the hook table is consulted for a graph operation, the
 * portable kernel is used when no backend is requested, and
 * KAZE_GPU_CPU_FALLBACKS=0 turns a missing dispatch into exit 70 instead of a
 * silent CPU result.
 *
 * The stub backend computes scale() itself, so the numbers also check that the
 * dispatch path writes the backend result rather than the CPU loop's.
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "kaze_gpu.h"
#include "kaze_rt.h"
#include "kaze_tensor.h"

static int g_scale_calls;

static bool stub_available(void)
{
    return true;
}

static int stub_matmul_backward(const float *x, const float *w, const float *dy,
                                float *dx, float *dw,
                                int64_t b, int64_t d, int64_t h)
{
    (void)x; (void)w; (void)dy; (void)dx; (void)dw; (void)b; (void)d; (void)h;
    return -1;
}

static int stub_scale(const float *x, float *y, int64_t n, float alpha)
{
    int64_t i;

    g_scale_calls++;
    for (i = 0; i < n; i++) {
        y[i] = x[i] * alpha;
    }
    return 0;
}

static void install(int with_scale)
{
    kaze_gpu_hooks_t hooks;

    memset(&hooks, 0, sizeof hooks);
    hooks.matmul_backward = stub_matmul_backward;
    hooks.available = stub_available;
    if (with_scale) {
        hooks.scale = stub_scale;
    }
    kaze_gpu_register(&hooks);
}

static int check_values(const kaze_tensor_t *t, const float *want, int64_t n)
{
    int64_t i;

    for (i = 0; i < n; i++) {
        if (fabsf((float)kaze_tensor_get(t, i) - want[i]) > 1e-6f) {
            return 0;
        }
    }
    return 1;
}

int main(void)
{
    kaze_arena_t arena;
    int64_t shape[1] = {4};
    float data[4] = {1.0f, -2.0f, 3.5f, 0.0f};
    float want[4] = {2.5f, -5.0f, 8.75f, 0.0f};
    int64_t big_shape[1] = {4096};
    kaze_tensor_t *big;
    int64_t i;
    int failures = 0;

    if (!kaze_arena_init_heap(&arena, 1u << 20)) {
        fprintf(stderr, "FAIL arena allocation\n");
        return 1;
    }

    big = kaze_tensor_zeros(&arena, KAZE_DTYPE_F32, 1, big_shape);
    if (big == NULL) {
        fprintf(stderr, "FAIL big tensor allocation\n");
        return 1;
    }
    for (i = 0; i < big_shape[0]; i++) {
        kaze_tensor_set(big, i, 1.0f);
    }
    setenv("KAZE_GPU", "1", 1);

    /* 1. A registered hook is called and its result is the one returned.
     * The tensor is at least KAZE_GPU_MIN_ELEMS: normal (non-strict) dispatch
     * deliberately leaves tiny operations on the CPU. */
    install(1);
    g_scale_calls = 0;
    {
        kaze_tensor_t *y = kaze_tensor_scale(&arena, big, 2.5f);
        int ok = y != NULL && g_scale_calls == 1;
        if (ok) {
            for (i = 0; i < big_shape[0]; i++) {
                if (fabsf((float)kaze_tensor_get(y, i) - 2.5f) > 1e-6f) {
                    ok = 0;
                    break;
                }
            }
        }
        if (!ok) {
            fprintf(stderr, "FAIL scale hook was not used (calls=%d)\n", g_scale_calls);
            failures++;
        } else {
            printf("PASS scale dispatched to the hook\n");
        }
    }

    /* 2. Without KAZE_GPU the hook table is ignored and the CPU loop runs. */
    unsetenv("KAZE_GPU");
    install(1);
    g_scale_calls = 0;
    {
        kaze_tensor_t *y = kaze_tensor_scale(&arena, big, 2.5f);
        int ok = y != NULL && g_scale_calls == 0;
        if (ok) {
            for (i = 0; i < big_shape[0]; i++) {
                if (fabsf((float)kaze_tensor_get(y, i) - 2.5f) > 1e-6f) {
                    ok = 0;
                    break;
                }
            }
        }
        if (!ok) {
            fprintf(stderr, "FAIL opt-out still called the hook\n");
            failures++;
        } else {
            printf("PASS unset KAZE_GPU keeps the CPU path\n");
        }
    }

    /* 3. Strict mode with no hook for an opted-in op exits 70. */
    setenv("KAZE_GPU", "1", 1);
    setenv("KAZE_GPU_CPU_FALLBACKS", "0", 1);
    install(0);
    {
        pid_t pid;
        fflush(stdout);
        pid = fork();
        if (pid == 0) {
            kaze_tensor_t *x = kaze_tensor_from_f32(&arena, data, 1, shape, "x");
            kaze_tensor_t *y = x != NULL ? kaze_tensor_scale(&arena, x, 2.5f) : NULL;
            (void)y;
            _exit(0);
        } else if (pid < 0) {
            fprintf(stderr, "FAIL fork\n");
            failures++;
        } else {
            int status = 0;
            if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status) ||
                WEXITSTATUS(status) != 70) {
                fprintf(stderr, "FAIL strict mode did not exit 70 (status=%d)\n", status);
                failures++;
            } else {
                printf("PASS strict mode rejects a missing dispatch with exit 70\n");
            }
        }
    }

    /* 4. With the hook present strict mode runs it rather than the CPU. */
    install(1);
    g_scale_calls = 0;
    {
        kaze_tensor_t *x = kaze_tensor_from_f32(&arena, data, 1, shape, "x");
        kaze_tensor_t *y = x != NULL ? kaze_tensor_scale(&arena, x, 2.5f) : NULL;
        if (y == NULL || g_scale_calls != 1 || !check_values(y, want, 4)) {
            fprintf(stderr, "FAIL strict mode did not use the available hook\n");
            failures++;
        } else {
            printf("PASS strict mode runs the available hook\n");
        }
    }

    unsetenv("KAZE_GPU_CPU_FALLBACKS");
    install(0);
    kaze_arena_free(&arena);
    if (failures != 0) {
        fprintf(stderr, "gpu-hooks 19.9: %d failure(s)\n", failures);
        return 1;
    }
    printf("gpu-hooks 19.9: PASS (4 checks)\n");
    return 0;
}
