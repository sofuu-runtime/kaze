/* kaze_gpu.c -- storage and policy for the optional GPU hook table. */
#include "kaze_gpu.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

kaze_gpu_hooks_t kaze_gpu_hooks;

void kaze_gpu_register(const kaze_gpu_hooks_t *hooks)
{
    if (hooks == NULL) {
        memset(&kaze_gpu_hooks, 0, sizeof(kaze_gpu_hooks));
        return;
    }
    kaze_gpu_hooks = *hooks;
}

bool kaze_gpu_strict(void)
{
    const char *v = getenv("KAZE_GPU_CPU_FALLBACKS");
    return v != NULL && v[0] == '0' && v[1] == '\0';
}

/* Called by every op that has no backend dispatch.  In strict mode this stops
 * the run: a gate that asked for zero CPU fallbacks must not silently get a
 * CPU result for one op. */
void kaze_gpu_fallback(const char *what)
{
    if (!kaze_gpu_strict()) {
        return;
    }
    fprintf(stderr, "E_KAZE_GPU_FALLBACK: %s ran on the CPU under KAZE_GPU_CPU_FALLBACKS=0\n",
            what != NULL ? what : "an operation");
    exit(70);
}

bool kaze_gpu_active(void)
{
    const char *on;

    if (kaze_gpu_hooks.available == NULL || kaze_gpu_hooks.matmul_backward == NULL) {
        return false;
    }
    on = getenv("KAZE_GPU");
    if (on == NULL || on[0] == '\0' || (on[0] == '0' && on[1] == '\0')) {
        return false;
    }
    return kaze_gpu_hooks.available();
}

/* A gate that only compares two loss numbers cannot tell "the GPU ran and
 * agreed" from "the GPU was never used". KAZE_GPU_TRACE=1 makes each backend
 * announce its first dispatch of an operation on stderr, so a test can assert
 * the GPU path was actually taken. */
bool kaze_gpu_want(int64_t elements)
{
    if (!kaze_gpu_active()) {
        return false;
    }
    return kaze_gpu_strict() || elements >= KAZE_GPU_MIN_ELEMS;
}

void kaze_gpu_trace(const char *what)
{
    static const char *seen[32];
    static size_t count;

    if (getenv("KAZE_GPU_TRACE") == NULL || what == NULL) {
        return;
    }
    /* Announce each distinct operation once per process: a training step
     * dispatches the same GEMM thousands of times and a flood of identical
     * lines would hide the one op that never reached the backend. */
    {
        size_t i;
        for (i = 0; i < count; i++) {
            if (strcmp(seen[i], what) == 0) {
                return;
            }
        }
        if (count < sizeof seen / sizeof seen[0]) {
            seen[count++] = what;
        }
    }
    fprintf(stderr, "kaze-gpu: %s dispatched\n", what);
}
