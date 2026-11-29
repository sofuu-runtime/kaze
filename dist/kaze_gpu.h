/* kaze_gpu.h -- Plan 19 Pillar 4.1: runtime dispatch to the Metal training
 * kernels.
 *
 * kaze_metal.m is Objective-C and is linked only when a program actually asks
 * for the GPU. A C99 translation unit cannot include Metal, so the two sides
 * meet here: this header declares an optional hook table, and kaze_metal.m
 * fills it from a constructor when it is linked. When Metal is absent the table
 * stays zero and every call falls through to the portable C kernel, with no
 * link error and no #ifdef in the math files.
 *
 * The GPU path is opt-in: set KAZE_GPU=1 to use it. Without that variable every
 * program keeps the portable C kernels, so enabling Metal can never change the
 * numbers an existing phase gate already measured. The parity gate runs the
 * same binary twice, with KAZE_GPU=1 and with it unset, and compares.
 */
#ifndef KAZE_GPU_H
#define KAZE_GPU_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct kaze_gpu_hooks_t {
    /* 0 on success, -1 on failure; a failure falls back to the CPU kernel. */
    int (*matmul_backward)(const float *x, const float *w, const float *dy,
                           float *dx, float *dw,
                           int64_t b, int64_t d, int64_t h);
    int (*adamw)(float *p, const float *g, float *m, float *v, int64_t n,
                 float lr, float b1, float b2, float eps, float wd, int64_t step);
    int (*elementwise)(const char *op, const float *x, float *y, int64_t n);
    bool (*available)(void);
} kaze_gpu_hooks_t;

/* Zero until a GPU backend registers itself. */
extern kaze_gpu_hooks_t kaze_gpu_hooks;

/* Called by the backend's constructor. A NULL table unregisters. */
void kaze_gpu_register(const kaze_gpu_hooks_t *hooks);

/* True when a backend is registered, reports itself usable, and the operator
 * asked for it with KAZE_GPU=1. */
bool kaze_gpu_active(void);

/* Announces the first dispatch of an operation on stderr when KAZE_GPU_TRACE is
 * set, so a parity gate can prove the GPU path was taken and not merely idle. */
void kaze_gpu_trace(const char *what);

/* Element counts below this stay on the CPU: a Metal dispatch costs more than
 * the arithmetic at small sizes. */
#define KAZE_GPU_MIN_ELEMS 4096

#ifdef __cplusplus
}
#endif

#endif /* KAZE_GPU_H */
