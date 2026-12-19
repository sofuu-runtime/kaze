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
#include <stddef.h>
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
    /* Plan 19.9: the rest of a dense training graph. */
    int (*matmul)(const float *a, const float *b, float *c,
                  int64_t batch, int64_t m, int64_t n, int64_t k,
                  int transpose_a, int transpose_b);
    int (*add)(const float *a, const float *b, float *y, int64_t n);
    int (*scale)(const float *x, float *y, int64_t n, float alpha);
    int (*add_bias)(const float *x, const float *bias, float *y,
                    int64_t rows, int64_t cols);
    int (*add_bias_backward)(const float *dy, float *dx, float *db,
                             int64_t rows, int64_t cols);
    int (*relu_backward)(const float *x, const float *dy, float *dx, int64_t n);
    int (*silu_backward)(const float *x, const float *dy, float *dx, int64_t n);
    int (*softmax)(const float *x, float *y, int64_t rows, int64_t width);
    int (*softmax_backward)(const float *y, const float *dy, float *dx,
                            int64_t rows, int64_t width);
    int (*rms_norm)(const float *x, const float *w, float *y,
                    int64_t rows, int64_t width, float eps);
    int (*rms_norm_backward)(const float *x, const float *w, const float *dy,
                             float *dx, float *dw, int64_t rows, int64_t width,
                             float eps);
    int (*mse)(const float *pred, const float *target, float *out, int64_t n);
    int (*mse_backward)(const float *pred, const float *target, const float *dy,
                        float *dx, int64_t n);
    int (*masked_fill)(const float *x, const uint8_t *mask, float *y,
                       int64_t rows, int64_t width, float value);
    int (*im2col)(const float *x, float *y, int64_t b, int64_t c,
                  int64_t h, int64_t w, int64_t kh, int64_t kw,
                  int64_t stride, int64_t pad, int64_t oh, int64_t ow);
    int (*col2im)(const float *dy, float *dx, int64_t b, int64_t c,
                  int64_t h, int64_t w, int64_t kh, int64_t kw,
                  int64_t stride, int64_t pad, int64_t oh, int64_t ow);
    int (*maxpool)(const float *x, float *y, int64_t b, int64_t c,
                   int64_t h, int64_t w, int64_t k, int64_t stride,
                   int64_t oh, int64_t ow);
    int (*maxpool_backward)(const float *x, const float *dy, float *dx,
                            int64_t b, int64_t c, int64_t h, int64_t w,
                            int64_t k, int64_t stride, int64_t oh, int64_t ow);
    bool (*available)(void);
    /* Phase 18: named backend identity and the inference kernels shared by
     * Metal/WebGPU/Vulkan. `name` is "metal", "wgpu" or "vulkan"; KAZE_GPU may
     * request a backend by name. matmul_quant receives the f32 activation
     * [m,k], the raw weight bytes and logical weight shape [n,k]. */
    const char *name;
    int (*matmul_quant)(const float *x, int64_t m, int64_t k,
                        const uint8_t *wdata, int w_dtype, int64_t n,
                        size_t w_row_bytes, float *out);
    int (*rope)(float *v, int64_t heads, int64_t head_dim, int64_t rope_dims,
                int64_t pos, float theta);
    int (*silu)(const float *x, float *y, int64_t n);
    int (*silu_mul)(const float *gate, const float *up, float *out, int64_t n);
    void (*flush_cache)(void);
} kaze_gpu_hooks_t;

/* Zero until a GPU backend registers itself. */
extern kaze_gpu_hooks_t kaze_gpu_hooks;

/* Called by the backend's constructor. A NULL table unregisters. */
void kaze_gpu_register(const kaze_gpu_hooks_t *hooks);

/* True when a backend is registered, reports itself usable, and the operator
 * asked for it with KAZE_GPU=1 (any backend) or KAZE_GPU=metal|wgpu|vulkan
 * (that named backend). KAZE_GPU=cpu (or unset/0) keeps the CPU path. */
bool kaze_gpu_active(void);

/* The registered backend name, or NULL when no backend registered one. */
const char *kaze_gpu_backend_name(void);

/* True when the environment explicitly selects the CPU path. */
bool kaze_gpu_cpu_requested(void);

/* Announces the first dispatch of an operation on stderr when KAZE_GPU_TRACE is
 * set, so a parity gate can prove the GPU path was taken and not merely idle. */
void kaze_gpu_trace(const char *what);

/* Element counts below this stay on the CPU: a Metal dispatch costs more than
 * the arithmetic at small sizes. */
#define KAZE_GPU_MIN_ELEMS 4096

/* True when this operation should run on the backend: either it is large
 * enough to pay for a dispatch, or strict mode was requested and even small
 * operations must not silently stay on the CPU. */
bool kaze_gpu_want(int64_t elements);

/* Evict cached immutable weight buffers across all registered backends (e.g.
 * on model close before unmapping weights). */
void kaze_gpu_flush_caches(void);

/* Plan 19.9 strict mode: KAZE_GPU_CPU_FALLBACKS=0 turns any operation that
 * could not dispatch to the backend into a hard diagnostic instead of a quiet
 * CPU result.  The default is unchanged (fallbacks allowed). */
bool kaze_gpu_strict(void);
void kaze_gpu_fallback(const char *what);

#ifdef __cplusplus
}
#endif

#endif /* KAZE_GPU_H */
