/* kaze_metal.h — optional Metal GPU backend for the Kaze tensor runtime.
 *
 * This is an explicit, documented external provider boundary (Apple Metal /
 * MetalPerformanceShaders), not Kaze-owned code: the portable C99 kernels remain
 * the default and keep a compiled Kaze program self-contained. A host that
 * links kaze_metal.m can dispatch large GEMMs to the GPU.
 */
#ifndef KAZE_METAL_H
#define KAZE_METAL_H

#include "kaze_rt.h"

#ifdef __cplusplus
extern "C" {
#endif

/* A binary that does not link kaze_metal.m does not call these; the runtime's
 * portable kernels are the default. */
bool kaze_metal_available(void);
bool kaze_metal_matmul(const float *a, const float *b, float *c,
                       int64_t m, int64_t n, int64_t k);
/* Hand-written Metal Shading Language GEMM: the Phase 12 kernel, compiled from
 * source with the Metal compiler at runtime. Returns false when no GPU or when
 * the shader failed to build. */
bool kaze_metal_matmul_msl(const float *a, const float *b, float *c,
                           int64_t m, int64_t n, int64_t k);
bool kaze_metal_msl_available(void);
bool kaze_tensor_has_metal(void);

/* ------------------------------------------------------------------------- */
/* Plan 19 training API (Metal half of gate 19.6)                            */
/*                                                                           */
/* The convention for everything below: 0 means success, -1 means failure.   */
/* A failure leaves a NUL-terminated reason in kaze_metal_last_error(), which */
/* names the stage (device, shader compile, pipeline, dispatch, ...) and the  */
/* Metal/NSError text when the driver supplied one.                          */
/*                                                                           */
/* A host that does not link kaze_metal.m must not call these; the portable  */
/* C kernels stay the default and the GPU path is opt-in.                    */
/* ------------------------------------------------------------------------- */

/* True only when a Metal device exists *and* the training shaders compiled
 * from MSL source at runtime and produced compute pipelines. A caller that
 * gets false can read kaze_metal_last_error() for the exact reason. */
bool kaze_metal_train_available(void);

/* Backward pass of the linear layer Y = X @ W, shapes X [B,D], W [D,H],
 * dY [B,H]:
 *     dX [B,D] = dY @ W^T
 *     dW [D,H] = X^T @ dY
 * Both gradients are written; no pointer may alias another. */
int kaze_metal_matmul_backward(const float *x, const float *w, const float *dy,
                               float *dx, float *dw,
                               int64_t B, int64_t D, int64_t H);

/* AdamW with decoupled weight decay, the same arithmetic as kaze_opt_adamw in
 * kaze_autograd.c, updated in place on p, m and v:
 *     m = b1*m + (1-b1)*g
 *     v = b2*v + (1-b2)*g*g
 *     p = p - lr*((m/(1-b1^step)) / (sqrt(v/(1-b2^step)) + eps) + wd*p)
 * step starts at 1; 1-b1^step and 1-b2^step are evaluated in double on the
 * host so the correction factors match the CPU optimizer bit for bit. */
int kaze_metal_adamw(float *p, const float *g, float *m, float *v, int64_t n,
                     float lr, float b1, float b2, float eps, float wd,
                     int64_t step);

/* Forward activations, matching kaze_tensor_relu / kaze_tensor_gelu /
 * kaze_tensor_silu element for element:
 *     "relu" -> max(x, 0)
 *     "gelu" -> 0.5*x*(1 + erf(x/sqrt(2)))   (the exact erf form)
 *     "silu" -> x / (1 + exp(-x))
 * An unknown op fails and the error text names the supported set. */
int kaze_metal_elementwise(const char *op, const float *x, float *y, int64_t n);

/* Text of the most recent backend error, "" when nothing has failed. The
 * pointer is owned by the backend and stays valid until the next failing call
 * or kaze_metal_clear_error(); a caller that keeps it must copy it. */
const char *kaze_metal_last_error(void);
void kaze_metal_clear_error(void);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* KAZE_METAL_H */
