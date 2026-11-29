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
void kaze_gpu_trace(const char *what)
{
    static int announced_backward;
    static int announced_adamw;

    if (getenv("KAZE_GPU_TRACE") == NULL) {
        return;
    }
    if (strcmp(what, "matmul_backward") == 0) {
        if (announced_backward) {
            return;
        }
        announced_backward = 1;
    } else if (strcmp(what, "adamw") == 0) {
        if (announced_adamw) {
            return;
        }
        announced_adamw = 1;
    }
    fprintf(stderr, "kaze-gpu: %s dispatched\n", what);
}
