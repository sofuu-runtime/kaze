/* kaze_tensor.c — Phase 12 tensor substrate: storage, dense math, kernels.
 *
 * The memory contract is the Phase 1 arena contract: every result tensor is an
 * arena allocation, so a forward pass is reclaimed by one kaze_arena_reset and
 * nothing in a hot loop calls malloc. Weight tensors are mmap views and are
 * never copied by this file; matmul reads them through kaze_quant.
 *
 * Shape errors are never undefined behaviour: an impossible shape or a
 * non-finite arithmetic result traps with the Phase 12 codes and returns NULL.
 */
#include "kaze_tensor.h"
#include "kaze_quant.h"
#include "kaze_gemm_avx2.h"
#include "kaze_gpu.h"

#include <math.h>
#include <string.h>
#include <pthread.h>
#include <unistd.h>

#if defined(__ARM_NEON) || defined(__ARM_NEON__) || defined(__aarch64__)
#include <arm_neon.h>
#define KAZE_HAVE_NEON 1
#else
#define KAZE_HAVE_NEON 0
#endif

/* ------------------------------------------------------------------------- */
/* Dtype geometry                                                             */
/* ------------------------------------------------------------------------- */

size_t kaze_dtype_block_elems(kaze_dtype_t dtype)
{
    switch (dtype) {
    case KAZE_DTYPE_F32:
    case KAZE_DTYPE_F16:
    case KAZE_DTYPE_BF16:
    case KAZE_DTYPE_I8:
    case KAZE_DTYPE_BOOL:
        return 1;
    case KAZE_DTYPE_Q8_0:
    case KAZE_DTYPE_Q4_0:
        return 32;
    case KAZE_DTYPE_Q4_K:
    case KAZE_DTYPE_Q6_K:
        return 256;
    default:
        return 0;
    }
}

size_t kaze_dtype_block_bytes(kaze_dtype_t dtype)
{
    switch (dtype) {
    case KAZE_DTYPE_F32:
        return 4;
    case KAZE_DTYPE_F16:
    case KAZE_DTYPE_BF16:
        return 2;
    case KAZE_DTYPE_I8:
    case KAZE_DTYPE_BOOL:
        return 1;
    case KAZE_DTYPE_Q8_0:
        return 34;
    case KAZE_DTYPE_Q4_0:
        return 18;
    case KAZE_DTYPE_Q4_K:
        return 144;
    case KAZE_DTYPE_Q6_K:
        return 210;
    default:
        return 0;
    }
}

const char *kaze_dtype_name(kaze_dtype_t dtype)
{
    switch (dtype) {
    case KAZE_DTYPE_F32: return "f32";
    case KAZE_DTYPE_F16: return "f16";
    case KAZE_DTYPE_BF16: return "bf16";
    case KAZE_DTYPE_I8: return "i8";
    case KAZE_DTYPE_BOOL: return "bool";
    case KAZE_DTYPE_Q8_0: return "q8_0";
    case KAZE_DTYPE_Q4_0: return "q4_0";
    case KAZE_DTYPE_Q4_K: return "q4_k";
    case KAZE_DTYPE_Q6_K: return "q6_k";
    default: return "unknown";
    }
}

/* Plan 19.9: one dispatch point for the elementwise unary kernels.  A
 * backend failure is a hard stop only in strict mode; otherwise the caller
 * continues with the portable loop below. */
static bool kaze_tensor_gpu_unary(const char *op, const kaze_tensor_t *x,
                                  kaze_tensor_t *out, int64_t n)
{
    if (!kaze_gpu_want(n)) {
        return false;
    }
    if (kaze_gpu_hooks.elementwise != NULL &&
        kaze_gpu_hooks.elementwise(op, (const float *)x->data,
                                   (float *)out->data, n) == 0) {
        kaze_gpu_trace(op);
        return true;
    }
    kaze_gpu_fallback(op);
    return false;
}

bool kaze_tensor_numel_checked(const kaze_tensor_t *t, int64_t *out)
{
    int64_t n = 1;
    int32_t d;

    if (t == NULL || out == NULL || t->rank < 0 || t->rank > KAZE_TENSOR_MAX_DIMS) {
        return false;
    }
    for (d = 0; d < t->rank; d++) {
        if (t->shape[d] < 0) {
            return false;
        }
        /* A dimension of zero is a legitimate empty tensor; any other product
         * that would not fit int64_t is rejected instead of wrapping. */
        if (t->shape[d] != 0 && n > INT64_MAX / t->shape[d]) {
            return false;
        }
        n *= t->shape[d];
    }
    *out = n;
    return true;
}

int64_t kaze_tensor_numel(const kaze_tensor_t *t)
{
    int64_t n;
    return kaze_tensor_numel_checked(t, &n) ? n : 0;
}

bool kaze_tensor_bytes_checked(const kaze_tensor_t *t, size_t *out)
{
    size_t unit, be, bb;
    int64_t n;

    if (t == NULL || out == NULL || !kaze_tensor_numel_checked(t, &n)) {
        return false;
    }
    switch (t->dtype) {
    case KAZE_DTYPE_F32: unit = 4u; break;
    case KAZE_DTYPE_F16:
    case KAZE_DTYPE_BF16: unit = 2u; break;
    case KAZE_DTYPE_I8:
    case KAZE_DTYPE_BOOL: unit = 1u; break;
    default:
        be = kaze_dtype_block_elems(t->dtype);
        bb = kaze_dtype_block_bytes(t->dtype);
        if (be == 0) {
            return false;   /* unknown dtype has no byte count */
        }
        *out = 0;
        if ((uint64_t)(n / (int64_t)be) > (uint64_t)SIZE_MAX / (uint64_t)bb) {
            return false;
        }
        *out = (size_t)(n / (int64_t)be) * bb;
        return true;
    }
    if ((uint64_t)n > (uint64_t)SIZE_MAX / (uint64_t)unit) {
        return false;
    }
    *out = (size_t)n * unit;
    return true;
}

size_t kaze_tensor_bytes(const kaze_tensor_t *t)
{
    size_t n;
    return kaze_tensor_bytes_checked(t, &n) ? n : 0;
}

bool kaze_tensor_is_contiguous(const kaze_tensor_t *t)
{
    int64_t expected = 1;
    int32_t d;

    if (t == NULL) {
        return false;
    }
    for (d = t->rank - 1; d >= 0; d--) {
        if (t->shape[d] == 0) {
            return true;
        }
        if (t->strides[d] != expected) {
            return false;
        }
        expected *= t->shape[d];
    }
    return true;
}

bool kaze_tensor_same_shape(const kaze_tensor_t *a, const kaze_tensor_t *b)
{
    int32_t d;

    if (a == NULL || b == NULL || a->rank != b->rank) {
        return false;
    }
    for (d = 0; d < a->rank; d++) {
        if (a->shape[d] != b->shape[d]) {
            return false;
        }
    }
    return true;
}

static bool shape_valid(int32_t rank, const int64_t *shape)
{
    int32_t d;

    if (rank < 1 || rank > KAZE_TENSOR_MAX_DIMS || shape == NULL) {
        return false;
    }
    {
        int64_t n = 1;
        for (d = 0; d < rank; d++) {
            if (shape[d] <= 0) {
                return false;
            }
            if (n > INT64_MAX / shape[d]) {
                return false;
            }
            n *= shape[d];
        }
    }
    return true;
}

static void row_major_strides(int32_t rank, const int64_t *shape,
                              int64_t *strides)
{
    int64_t step = 1;
    int32_t d;

    for (d = rank - 1; d >= 0; d--) {
        strides[d] = step;
        step *= shape[d];
    }
}

static kaze_tensor_t *tensor_header(kaze_arena_t *arena)
{
    kaze_tensor_t *t;

    if (arena == NULL) {
        (void)kaze_trap(KAZE_ERR_BADARG, "tensor allocation without an arena");
        return NULL;
    }
    t = (kaze_tensor_t *)kmalloc(arena, sizeof(kaze_tensor_t));
    if (t == NULL) {
        (void)kaze_trap(KAZE_ERR_OOM, "tensor header did not fit the arena");
        return NULL;
    }
    memset(t, 0, sizeof *t);
    return t;
}

/* ------------------------------------------------------------------------- */
/* Tensor construction                                                        */
/* ------------------------------------------------------------------------- */

kaze_tensor_t *kaze_tensor_alloc(kaze_arena_t *arena, kaze_dtype_t dtype,
                                 int32_t rank, const int64_t *shape)
{
    kaze_tensor_t *t;
    size_t nbytes;
    void *data;

    if (!shape_valid(rank, shape)) {
        (void)kaze_trap(KAZE_ERR_SHAPE, "tensor shape is empty or has a non-positive dimension");
        return NULL;
    }
    if (dtype != KAZE_DTYPE_F32 && dtype != KAZE_DTYPE_F16 &&
        dtype != KAZE_DTYPE_BF16 && dtype != KAZE_DTYPE_I8 &&
        dtype != KAZE_DTYPE_BOOL) {
        (void)kaze_trap(KAZE_ERR_QUANT, "quantized tensors are views over GGUF storage, not arena allocations");
        return NULL;
    }
    t = tensor_header(arena);
    if (t == NULL) {
        return NULL;
    }
    t->dtype = dtype;
    t->rank = rank;
    {
        int32_t d;
        for (d = 0; d < rank; d++) {
            t->shape[d] = shape[d];
        }
    }
    row_major_strides(rank, t->shape, t->strides);
    if (!kaze_tensor_bytes_checked(t, &nbytes)) {
        (void)kaze_trap(KAZE_ERR_SHAPE, "tensor shape does not fit a byte count");
        return NULL;
    }
    data = kmalloc(arena, nbytes == 0 ? 1u : nbytes);
    if (data == NULL) {
        (void)kaze_trap(KAZE_ERR_OOM, "tensor data did not fit the arena");
        return NULL;
    }
    memset(data, 0, nbytes);
    t->data = data;
    t->nbytes = nbytes;
    t->flags = KAZE_TENSOR_FLAG_ARENA;
    return t;
}

kaze_tensor_t *kaze_tensor_zeros(kaze_arena_t *arena, kaze_dtype_t dtype,
                                 int32_t rank, const int64_t *shape)
{
    return kaze_tensor_alloc(arena, dtype, rank, shape);
}

kaze_tensor_t *kaze_tensor_ones(kaze_arena_t *arena, kaze_dtype_t dtype,
                                int32_t rank, const int64_t *shape)
{
    kaze_tensor_t *t = kaze_tensor_alloc(arena, dtype, rank, shape);
    if (t != NULL) {
        kaze_tensor_fill(t, 1.0f);
    }
    return t;
}

kaze_tensor_t *kaze_tensor_view(kaze_arena_t *arena, const kaze_tensor_t *base,
                                int32_t rank, const int64_t *shape)
{
    kaze_tensor_t *t;
    int64_t wanted = 1;
    int32_t d;

    if (base == NULL || !shape_valid(rank, shape) ||
        !kaze_tensor_is_contiguous(base)) {
        (void)kaze_trap(KAZE_ERR_SHAPE, "a tensor view needs a contiguous base and a valid shape");
        return NULL;
    }
    for (d = 0; d < rank; d++) {
        wanted *= shape[d];
    }
    if (kaze_tensor_numel(base) != wanted) {
        (void)kaze_trap(KAZE_ERR_SHAPE, "reshaped tensor changes the element count");
        return NULL;
    }
    t = tensor_header(arena);
    if (t == NULL) {
        return NULL;
    }
    t->dtype = base->dtype;
    t->rank = rank;
    {
        int32_t d;
        for (d = 0; d < rank; d++) {
            t->shape[d] = shape[d];
        }
    }
    row_major_strides(rank, t->shape, t->strides);
    t->data = base->data;
    t->nbytes = kaze_tensor_bytes(t);
    t->flags = base->flags | KAZE_TENSOR_FLAG_VIEW;
    t->name = base->name;
    return t;
}

kaze_tensor_t *kaze_tensor_copy(kaze_arena_t *arena, const kaze_tensor_t *src)
{
    kaze_tensor_t *out;

    if (src == NULL) {
        (void)kaze_trap(KAZE_ERR_BADARG, "copy of a null tensor");
        return NULL;
    }
    if (src->dtype != KAZE_DTYPE_F32 && src->dtype != KAZE_DTYPE_F16 &&
        src->dtype != KAZE_DTYPE_BF16 && src->dtype != KAZE_DTYPE_I8 &&
        src->dtype != KAZE_DTYPE_BOOL) {
        return kaze_quant_dequant(arena, src);
    }
    out = kaze_tensor_alloc(arena, src->dtype, src->rank, src->shape);
    if (out == NULL) {
        return NULL;
    }
    memcpy(out->data, src->data, kaze_tensor_bytes(src));
    out->name = src->name;
    return out;
}

kaze_tensor_t *kaze_tensor_from_f32(kaze_arena_t *arena, const float *data,
                                    int32_t rank, const int64_t *shape,
                                    const char *name)
{
    kaze_tensor_t *t = kaze_tensor_alloc(arena, KAZE_DTYPE_F32, rank, shape);
    if (t == NULL) {
        return NULL;
    }
    if (data != NULL) {
        memcpy(t->data, data, kaze_tensor_bytes(t));
    }
    t->name = name;
    return t;
}

/* ------------------------------------------------------------------------- */
/* Element access                                                             */
/* ------------------------------------------------------------------------- */

float kaze_tensor_get(const kaze_tensor_t *t, int64_t index)
{
    int64_t n;

    if (t == NULL || t->data == NULL) {
        (void)kaze_trap(KAZE_ERR_BADARG, "read of a null tensor");
        return 0.0f;
    }
    n = kaze_tensor_numel(t);
    if (index < 0 || index >= n) {
        char msg[96];
        (void)snprintf(msg, sizeof msg, "tensor read %lld outside its %lld elements",
                       (long long)index, (long long)n);
        (void)kaze_trap(KAZE_ERR_BADARG, msg);
        return 0.0f;
    }
    switch (t->dtype) {
    case KAZE_DTYPE_F32:
        return ((const float *)t->data)[index];
    case KAZE_DTYPE_F16:
        return kaze_f16_to_f32(((const uint16_t *)t->data)[index]);
    case KAZE_DTYPE_BF16:
        return kaze_bf16_to_f32(((const uint16_t *)t->data)[index]);
    case KAZE_DTYPE_I8:
        return (float)((const int8_t *)t->data)[index];
    case KAZE_DTYPE_BOOL:
        return ((const uint8_t *)t->data)[index] ? 1.0f : 0.0f;
    default:
        (void)kaze_trap(KAZE_ERR_TYPE, "a quantized tensor is read through dequant, not element access");
        return 0.0f;
    }
}

void kaze_tensor_set(kaze_tensor_t *t, int64_t index, float v)
{
    int64_t n;

    if (t == NULL || t->data == NULL) {
        (void)kaze_trap(KAZE_ERR_BADARG, "write to a null tensor");
        return;
    }
    if (t->flags & KAZE_TENSOR_FLAG_MMAP) {
        (void)kaze_trap(KAZE_ERR_BADARG, "write to a read-only mmap tensor");
        return;
    }
    n = kaze_tensor_numel(t);
    if (index < 0 || index >= n) {
        char msg[96];
        (void)snprintf(msg, sizeof msg, "tensor write %lld outside its %lld elements",
                       (long long)index, (long long)n);
        (void)kaze_trap(KAZE_ERR_BADARG, msg);
        return;
    }
    switch (t->dtype) {
    case KAZE_DTYPE_F32:
        ((float *)t->data)[index] = v;
        break;
    case KAZE_DTYPE_F16:
        ((uint16_t *)t->data)[index] = kaze_f32_to_f16(v);
        break;
    case KAZE_DTYPE_BF16:
        ((uint16_t *)t->data)[index] = kaze_f32_to_bf16(v);
        break;
    case KAZE_DTYPE_I8:
        ((int8_t *)t->data)[index] = (int8_t)v;
        break;
    case KAZE_DTYPE_BOOL:
        ((uint8_t *)t->data)[index] = (v != 0.0f) ? 1u : 0u;
        break;
    default:
        (void)kaze_trap(KAZE_ERR_TYPE, "a quantized tensor cannot be written element-wise");
        break;
    }
}

void kaze_tensor_fill(kaze_tensor_t *t, float v)
{
    int64_t i, n;

    if (t == NULL) {
        (void)kaze_trap(KAZE_ERR_BADARG, "fill of a null tensor");
        return;
    }
    n = kaze_tensor_numel(t);
    for (i = 0; i < n; i++) {
        kaze_tensor_set(t, i, v);
    }
}

/* ------------------------------------------------------------------------- */
/* Dense conversion helper                                                    */
/* ------------------------------------------------------------------------- */

/* Every math kernel works on dense F32. A quantized input is dequantized into
 * the caller's arena once; a dense F32 input is used in place. */
static const kaze_tensor_t *as_f32(kaze_arena_t *arena, const kaze_tensor_t *t)
{
    if (t == NULL) {
        (void)kaze_trap(KAZE_ERR_BADARG, "null tensor operand");
        return NULL;
    }
    if (t->dtype == KAZE_DTYPE_F32) {
        return t;
    }
    return kaze_quant_dequant(arena, t);
}

static bool is_scalar_tensor(const kaze_tensor_t *t)
{
    return t != NULL && kaze_tensor_numel(t) == 1;
}

typedef enum kaze_binop_t {
    KAZE_BIN_ADD = 0,
    KAZE_BIN_SUB,
    KAZE_BIN_MUL,
    KAZE_BIN_DIV
} kaze_binop_t;

static float apply_binop(kaze_binop_t op, float a, float b)
{
    switch (op) {
    case KAZE_BIN_ADD: return a + b;
    case KAZE_BIN_SUB: return a - b;
    case KAZE_BIN_MUL: return a * b;
    case KAZE_BIN_DIV:
        if (b == 0.0f) {
            (void)kaze_trap(KAZE_ERR_DIV0, "tensor division by zero");
            return 0.0f;
        }
        return a / b;
    default: return 0.0f;
    }
}

static kaze_tensor_t *elementwise(kaze_arena_t *arena, const kaze_tensor_t *a,
                                  const kaze_tensor_t *b, kaze_binop_t op)
{
    const kaze_tensor_t *x, *y;
    kaze_tensor_t *out;
    int64_t n, i;
    bool x_scalar, y_scalar;

    x = as_f32(arena, a);
    y = as_f32(arena, b);
    if (x == NULL || y == NULL) {
        return NULL;
    }
    x_scalar = is_scalar_tensor(x);
    y_scalar = is_scalar_tensor(y);
    if (!kaze_tensor_same_shape(x, y) && !x_scalar && !y_scalar) {
        (void)kaze_trap(KAZE_ERR_SHAPE,
                        "elementwise operands must match, or one must be a scalar");
        return NULL;
    }
    out = kaze_tensor_alloc(arena, KAZE_DTYPE_F32,
                            x_scalar && !y_scalar ? y->rank : x->rank,
                            x_scalar && !y_scalar ? y->shape : x->shape);
    if (out == NULL) {
        return NULL;
    }
    n = x_scalar && !y_scalar ? kaze_tensor_numel(y) : kaze_tensor_numel(x);
    for (i = 0; i < n; i++) {
        float av = x_scalar ? ((const float *)x->data)[0]
                                   : ((const float *)x->data)[i];
        float bv = y_scalar ? ((const float *)y->data)[0]
                                   : ((const float *)y->data)[i];
        float rv = apply_binop(op, av, bv);
        if (!isfinite((double)rv)) {
            (void)kaze_trap(KAZE_ERR_MATH, "tensor arithmetic produced a non-finite value");
            return NULL;
        }
        ((float *)out->data)[i] = rv;
    }
    return out;
}

kaze_tensor_t *kaze_tensor_add(kaze_arena_t *arena, const kaze_tensor_t *a,
                               const kaze_tensor_t *b)
{
    if (a != NULL && b != NULL && a->dtype == KAZE_DTYPE_F32 &&
        b->dtype == KAZE_DTYPE_F32 && kaze_tensor_same_shape(a, b) &&
        kaze_gpu_want(kaze_tensor_numel(a))) {
        kaze_tensor_t *out = kaze_tensor_alloc(arena, KAZE_DTYPE_F32, a->rank, a->shape);
        if (out == NULL) {
            return NULL;
        }
        if (kaze_gpu_hooks.add != NULL &&
            kaze_gpu_hooks.add((const float *)a->data, (const float *)b->data,
                               (float *)out->data, kaze_tensor_numel(a)) == 0) {
            kaze_gpu_trace("add");
            return out;
        }
        kaze_gpu_fallback("add");
    }
    return elementwise(arena, a, b, KAZE_BIN_ADD);
}

kaze_tensor_t *kaze_tensor_sub(kaze_arena_t *arena, const kaze_tensor_t *a,
                               const kaze_tensor_t *b)
{
    return elementwise(arena, a, b, KAZE_BIN_SUB);
}

kaze_tensor_t *kaze_tensor_mul(kaze_arena_t *arena, const kaze_tensor_t *a,
                               const kaze_tensor_t *b)
{
    return elementwise(arena, a, b, KAZE_BIN_MUL);
}

kaze_tensor_t *kaze_tensor_div(kaze_arena_t *arena, const kaze_tensor_t *a,
                               const kaze_tensor_t *b)
{
    return elementwise(arena, a, b, KAZE_BIN_DIV);
}

kaze_tensor_t *kaze_tensor_scale(kaze_arena_t *arena, const kaze_tensor_t *a,
                                 float scalar)
{
    const kaze_tensor_t *x = as_f32(arena, a);
    kaze_tensor_t *out;
    int64_t n, i;

    if (x == NULL) {
        return NULL;
    }
    out = kaze_tensor_alloc(arena, KAZE_DTYPE_F32, x->rank, x->shape);
    if (out == NULL) {
        return NULL;
    }
    n = kaze_tensor_numel(x);
    if (kaze_gpu_want(n)) {
        if (kaze_gpu_hooks.scale != NULL &&
            kaze_gpu_hooks.scale((const float *)x->data, (float *)out->data,
                                 n, scalar) == 0) {
            kaze_gpu_trace("scale");
            return out;
        }
        kaze_gpu_fallback("scale");
    }
    for (i = 0; i < n; i++) {
        float rv = ((const float *)x->data)[i] * scalar;
        if (!isfinite((double)rv)) {
            (void)kaze_trap(KAZE_ERR_MATH, "tensor scaling produced a non-finite value");
            return NULL;
        }
        ((float *)out->data)[i] = rv;
    }
    return out;
}

kaze_tensor_t *kaze_tensor_add_bias(kaze_arena_t *arena, const kaze_tensor_t *x,
                                    const kaze_tensor_t *bias)
{
    const kaze_tensor_t *a, *b;
    kaze_tensor_t *out;
    int64_t rows, width, i, j;

    a = as_f32(arena, x);
    b = as_f32(arena, bias);
    if (a == NULL || b == NULL) {
        return NULL;
    }
    if (a->rank < 1 || b->rank != 1 || b->shape[0] != a->shape[a->rank - 1]) {
        (void)kaze_trap(KAZE_ERR_SHAPE, "bias must be rank 1 with the tensor's last dimension");
        return NULL;
    }
    out = kaze_tensor_alloc(arena, KAZE_DTYPE_F32, a->rank, a->shape);
    if (out == NULL) {
        return NULL;
    }
    width = a->shape[a->rank - 1];
    rows = width == 0 ? 0 : kaze_tensor_numel(a) / width;
    if (kaze_gpu_want(kaze_tensor_numel(a))) {
        if (kaze_gpu_hooks.add_bias != NULL &&
            kaze_gpu_hooks.add_bias((const float *)a->data, (const float *)b->data,
                                    (float *)out->data, rows, width) == 0) {
            kaze_gpu_trace("add_bias");
            return out;
        }
        kaze_gpu_fallback("add_bias");
    }
    for (i = 0; i < rows; i++) {
        for (j = 0; j < width; j++) {
            ((float *)out->data)[i * width + j] =
                ((const float *)a->data)[i * width + j] +
                ((const float *)b->data)[j];
        }
    }
    return out;
}

/* ------------------------------------------------------------------------- */
/* GEMM kernels                                                               */
/* ------------------------------------------------------------------------- */

static float dot_f32(const float *x, const float *y, int64_t n)
{
    int64_t i = 0;
    float acc = 0.0f;

#if KAZE_HAVE_NEON
    {
        float32x4_t a0 = vdupq_n_f32(0.0f);
        float32x4_t a1 = vdupq_n_f32(0.0f);
        float32x4_t a2 = vdupq_n_f32(0.0f);
        float32x4_t a3 = vdupq_n_f32(0.0f);
        for (; i + 16 <= n; i += 16) {
            a0 = vfmaq_f32(a0, vld1q_f32(x + i), vld1q_f32(y + i));
            a1 = vfmaq_f32(a1, vld1q_f32(x + i + 4), vld1q_f32(y + i + 4));
            a2 = vfmaq_f32(a2, vld1q_f32(x + i + 8), vld1q_f32(y + i + 8));
            a3 = vfmaq_f32(a3, vld1q_f32(x + i + 12), vld1q_f32(y + i + 12));
        }
        a0 = vaddq_f32(a0, a1);
        a2 = vaddq_f32(a2, a3);
        a0 = vaddq_f32(a0, a2);
        acc = (float)(vgetq_lane_f32(a0, 0) + vgetq_lane_f32(a0, 1) +
                             vgetq_lane_f32(a0, 2) + vgetq_lane_f32(a0, 3));
    }
#endif
    for (; i < n; i++) {
        acc += x[i] * y[i];
    }
    return acc;
}

typedef struct {
    const float *a;
    const float *b;
    float *c;
    int64_t i_start;
    int64_t i_end;
    int64_t n;
    int64_t k;
} gemm_thread_slice_t;

/* C[M,N] = A[M,K] * B[K,N], row-major. A 4x4 register microkernel over k; the
 * B panel is read in n-contiguous vectors, which is what the cache wants. */
static void gemm_f32_tile_range(const float *a, const float *b,
                                float *c, int64_t i_start, int64_t i_end,
                                int64_t n, int64_t k)
{
    int64_t i0, j0;

    for (i0 = i_start; i0 < i_end; i0 += 4) {
        int64_t imax = (i0 + 4 < i_end) ? i0 + 4 : i_end;
        for (j0 = 0; j0 < n; j0 += 4) {
            int64_t jmax = (j0 + 4 < n) ? j0 + 4 : n;
            /* x86_64: the AVX2/FMA microkernel handles 4 rows x 4 columns of the
             * tile in one call and returns false when it was not compiled in, so
             * the portable path below still runs on the same build. */
            if (imax - i0 == 4 && jmax - j0 == 4 &&
                kaze_gemm_f32_avx2(a + i0 * k, b + j0, c + i0 * n + j0,
                                   4, 4, k, k, n, n)) {
                continue;
            }
#if KAZE_HAVE_NEON
            if (imax - i0 == 4 && jmax - j0 == 4) {
                float32x4_t c0 = vdupq_n_f32(0.0f);
                float32x4_t c1 = vdupq_n_f32(0.0f);
                float32x4_t c2 = vdupq_n_f32(0.0f);
                float32x4_t c3 = vdupq_n_f32(0.0f);
                int64_t kk;
                for (kk = 0; kk < k; kk++) {
                    float32x4_t bv = vld1q_f32(b + kk * n + j0);
                    c0 = vfmaq_n_f32(c0, bv, a[(i0 + 0) * k + kk]);
                    c1 = vfmaq_n_f32(c1, bv, a[(i0 + 1) * k + kk]);
                    c2 = vfmaq_n_f32(c2, bv, a[(i0 + 2) * k + kk]);
                    c3 = vfmaq_n_f32(c3, bv, a[(i0 + 3) * k + kk]);
                }
                vst1q_f32(c + (i0 + 0) * n + j0, c0);
                vst1q_f32(c + (i0 + 1) * n + j0, c1);
                vst1q_f32(c + (i0 + 2) * n + j0, c2);
                vst1q_f32(c + (i0 + 3) * n + j0, c3);
                continue;
            }
#endif
            {
                int64_t i, j, kk;
                for (i = i0; i < imax; i++) {
                    for (j = j0; j < jmax; j++) {
                        float acc = 0.0f;
                        for (kk = 0; kk < k; kk++) {
                            acc += a[i * k + kk] * b[kk * n + j];
                        }
                        c[i * n + j] = acc;
                    }
                }
            }
        }
    }
}

static void *gemm_worker(void *arg)
{
    gemm_thread_slice_t *s = (gemm_thread_slice_t *)arg;
    gemm_f32_tile_range(s->a, s->b, s->c, s->i_start, s->i_end, s->n, s->k);
    return NULL;
}

/* 1 when the product is complete, 0 when a worker could not be joined (the
 * trap is recorded and the caller must not present c as a finished product). */
static int gemm_f32_impl(const float *a, const float *b,
                         float *c, int64_t m, int64_t n, int64_t k)
{
    int num_cores;
    int64_t tiles;
    int64_t tiles_per_thread;
    pthread_t tids[8];
    int started[8];
    gemm_thread_slice_t slices[8];
    int t;

    /* For small matrices (under 64 rows or under 64k flops), sequential is faster than thread spawn */
    if (m < 64 || (m * n * k) < 65536) {
        gemm_f32_tile_range(a, b, c, 0, m, n, k);
        return 1;
    }

    num_cores = (int)sysconf(_SC_NPROCESSORS_ONLN);
    if (num_cores <= 1) {
        gemm_f32_tile_range(a, b, c, 0, m, n, k);
        return 1;
    }
    if (num_cores > 8) {
        num_cores = 8;
    }
    tiles = (m + 3) / 4;
    if (tiles < num_cores) {
        num_cores = (int)tiles;
    }
    if (num_cores <= 1) {
        gemm_f32_tile_range(a, b, c, 0, m, n, k);
        return 1;
    }

    tiles_per_thread = (tiles + num_cores - 1) / num_cores;
    for (t = 0; t < num_cores; t++) {
        int64_t i0 = t * tiles_per_thread * 4;
        int64_t i1 = i0 + tiles_per_thread * 4;
        if (i0 > m) i0 = m;
        if (i1 > m) i1 = m;
        slices[t].a = a;
        slices[t].b = b;
        slices[t].c = c;
        slices[t].i_start = i0;
        slices[t].i_end = i1;
        slices[t].n = n;
        slices[t].k = k;
        started[t] = 0;
        if (pthread_create(&tids[t], NULL, gemm_worker, &slices[t]) == 0) {
            started[t] = 1;
        } else {
            /* A thread that could not start is not a failed product: run its
             * slice here, so the caller still gets a complete c. */
            gemm_worker(&slices[t]);
        }
    }
    for (t = 0; t < num_cores; t++) {
        if (started[t] && pthread_join(tids[t], NULL) != 0) {
            (void)kaze_trap(KAZE_ERR_THREAD, "parallel gemm could not join a worker; the product is incomplete");
            return 0;
        }
    }
    return 1;
}

void kaze_gemm_f32(const float *a, const float *b,
                   float *c, int64_t m, int64_t n, int64_t k)
{
    if (a == NULL || b == NULL || c == NULL || m < 0 || n < 0 || k < 0) {
        (void)kaze_trap(KAZE_ERR_BADARG, "gemm with a null buffer or a negative extent");
        return;
    }
    (void)gemm_f32_impl(a, b, c, m, n, k);
}

bool kaze_tensor_has_neon(void)
{
#if KAZE_HAVE_NEON
    return true;
#else
    return false;
#endif
}

/* ------------------------------------------------------------------------- */
/* Matrix products                                                            */
/* ------------------------------------------------------------------------- */

/* Plan 19.8: matrix products over any rank >= 2. The final two axes are the
 * matrix axes; the leading axes follow NumPy's right-aligned broadcast rules
 * (equal, or one side is 1). This is what makes [B, H, S, D] attention and a
 * rank-2 projection against a rank-4 activation both work without a reshape. */
static kaze_tensor_t *matmul_generic(kaze_arena_t *arena,
                                     const kaze_tensor_t *x,
                                     const kaze_tensor_t *y, int transposed)
{
    int32_t ra = x->rank, rb = y->rank;
    int32_t la = ra - 2, lb = rb - 2;
    int32_t lout = la > lb ? la : lb;
    int32_t orank = lout + 2;
    int64_t oshape[KAZE_TENSOR_MAX_DIMS];
    int64_t xstride[KAZE_TENSOR_MAX_DIMS];
    int64_t ystride[KAZE_TENSOR_MAX_DIMS];
    int64_t m, n, k, lead = 1, idx, l;
    kaze_tensor_t *out;
    const float *xd = (const float *)x->data;
    const float *yd = (const float *)y->data;
    float *od;
    int32_t d;

    if (ra < 2 || rb < 2 || orank > KAZE_TENSOR_MAX_DIMS) {
        (void)kaze_trap(KAZE_ERR_SHAPE, "matmul needs rank >= 2 and a broadcastable result rank");
        return NULL;
    }
    m = x->shape[ra - 2];
    k = x->shape[ra - 1];
    if (transposed) {
        n = y->shape[rb - 2];
        if (y->shape[rb - 1] != k) {
            (void)kaze_trap(KAZE_ERR_SHAPE, "matmul_t inner dimensions do not match");
            return NULL;
        }
    } else {
        n = y->shape[rb - 1];
        if (y->shape[rb - 2] != k) {
            (void)kaze_trap(KAZE_ERR_SHAPE, "matmul inner dimensions do not match");
            return NULL;
        }
    }
    for (l = 0; l < lout; l++) {
        int32_t ai = l - (lout - la);
        int32_t bi = l - (lout - lb);
        int64_t ad = ai >= 0 ? x->shape[ai] : 1;
        int64_t bd = bi >= 0 ? y->shape[bi] : 1;
        if (ad != bd && ad != 1 && bd != 1) {
            (void)kaze_trap(KAZE_ERR_SHAPE, "matmul leading dimensions do not broadcast");
            return NULL;
        }
        oshape[l] = ad > bd ? ad : bd;
        if (oshape[l] < 1) {
            (void)kaze_trap(KAZE_ERR_SHAPE, "matmul has an empty leading dimension");
            return NULL;
        }
        lead *= oshape[l];
    }
    oshape[lout] = m;
    oshape[lout + 1] = n;
    {
        int64_t acc = m * k;
        for (d = la - 1; d >= 0; d--) {
            xstride[d] = acc;
            acc *= x->shape[d];
        }
        acc = transposed ? n * k : k * n;
        for (d = lb - 1; d >= 0; d--) {
            ystride[d] = acc;
            acc *= y->shape[d];
        }
    }
    out = kaze_tensor_alloc(arena, KAZE_DTYPE_F32, orank, oshape);
    if (out == NULL) {
        return NULL;
    }
    od = (float *)out->data;
    for (idx = 0; idx < lead; idx++) {
        int64_t rem = idx;
        int64_t xoff = 0, yoff = 0;
        for (l = lout - 1; l >= 0; l--) {
            int64_t c = rem % oshape[l];
            int32_t ai = l - (lout - la);
            int32_t bi = l - (lout - lb);
            rem /= oshape[l];
            if (ai >= 0 && x->shape[ai] != 1) {
                xoff += c * xstride[ai];
            }
            if (bi >= 0 && y->shape[bi] != 1) {
                yoff += c * ystride[bi];
            }
        }
        if (kaze_gpu_want(m * n * k)) {
            if (kaze_gpu_hooks.matmul != NULL &&
                kaze_gpu_hooks.matmul(xd + xoff, yd + yoff, od + idx * m * n,
                                      1, m, n, k, 0, transposed) == 0) {
                kaze_gpu_trace("matmul");
                continue;
            }
            kaze_gpu_fallback("matmul");
        }
        if (!transposed) {
            if (!gemm_f32_impl(xd + xoff, yd + yoff, od + idx * m * n, m, n, k)) {
                return NULL;
            }
        } else {
            int64_t i, j;
            for (i = 0; i < m; i++) {
                for (j = 0; j < n; j++) {
                    od[idx * m * n + i * n + j] =
                        dot_f32(xd + xoff + i * k, yd + yoff + j * k, k);
                }
            }
        }
    }
    return out;
}

kaze_tensor_t *kaze_tensor_matmul(kaze_arena_t *arena, const kaze_tensor_t *a,
                                  const kaze_tensor_t *b)
{
    const kaze_tensor_t *x = as_f32(arena, a);
    const kaze_tensor_t *y = as_f32(arena, b);

    if (x == NULL || y == NULL) {
        return NULL;
    }
    return matmul_generic(arena, x, y, 0);
}

kaze_tensor_t *kaze_tensor_matmul_t(kaze_arena_t *arena, const kaze_tensor_t *a,
                                    const kaze_tensor_t *b)
{
    const kaze_tensor_t *x = as_f32(arena, a);
    const kaze_tensor_t *y = as_f32(arena, b);

    if (x == NULL || y == NULL) {
        return NULL;
    }
    return matmul_generic(arena, x, y, 1);
}

kaze_tensor_t *kaze_tensor_matmul_quant(kaze_arena_t *arena,
                                        const kaze_tensor_t *x,
                                        const kaze_tensor_t *w)
{
    const kaze_tensor_t *a = as_f32(arena, x);
    kaze_tensor_t *out;
    int64_t m, n, k, i, j;
    int64_t shape[2];

    if (a == NULL || w == NULL) {
        return NULL;
    }
    if (a->rank != 2 || w->rank != 2) {
        (void)kaze_trap(KAZE_ERR_SHAPE, "matmul_quant needs rank-2 activations and weights");
        return NULL;
    }
    m = a->shape[0];
    k = a->shape[1];
    n = w->shape[0];
    if (w->shape[1] != k) {
        (void)kaze_trap(KAZE_ERR_SHAPE, "matmul_quant weight row width does not match the activation");
        return NULL;
    }
    shape[0] = m;
    shape[1] = n;
    out = kaze_tensor_alloc(arena, KAZE_DTYPE_F32, 2, shape);
    if (out == NULL) {
        return NULL;
    }
    if (kaze_gpu_want(m * n * k)) {
        if (kaze_gpu_hooks.matmul_quant != NULL) {
            size_t row_bytes = kaze_tensor_bytes(w) / (size_t)(n > 0 ? n : 1);
            if (kaze_gpu_hooks.matmul_quant((const float *)a->data, m, k,
                                             (const uint8_t *)w->data, (int)w->dtype,
                                             n, row_bytes, (float *)out->data) == 0) {
                kaze_gpu_trace("matmul_quant");
                return out;
            }
        }
        kaze_gpu_fallback("matmul_quant");
    }
    {
        const char *act_mode = getenv("KAZE_MATMUL_ACT");
        bool use_q8_1 = (act_mode == NULL) || (strcmp(act_mode, "q8_1") == 0);
        if (!use_q8_1) {
            goto f32_activation_path;
        }
    }
    if (w->dtype == KAZE_DTYPE_Q8_0 && k > 0 && (k % 32) == 0) {
        size_t row_bytes = kaze_q8_1_bytes(k);
        uint8_t *q81 = (uint8_t *)kmalloc(arena, row_bytes * (size_t)m);
        if (q81 == NULL) {
            (void)kaze_trap(KAZE_ERR_OOM, "q8_1 activation scratch did not fit the arena");
            return NULL;
        }
        for (i = 0; i < m; i++) {
            kaze_quantize_q8_1((const float *)a->data + i * k, k,
                               q81 + (size_t)i * row_bytes);
        }
        for (i = 0; i < m; i++) {
            for (j = 0; j < n; j++) {
                ((float *)out->data)[i * n + j] =
                    kaze_quant_q8_0_q8_1_dot(w, j, q81 + (size_t)i * row_bytes, k);
            }
        }
        return out;
    }
f32_activation_path:
    for (i = 0; i < m; i++) {
        const float *xp = (const float *)a->data + i * k;
        for (j = 0; j < n; j++) {
            ((float *)out->data)[i * n + j] =
                kaze_quant_row_dot(w, j, xp, k);
        }
    }
    return out;
}

/* ------------------------------------------------------------------------- */
/* Layout operations                                                          */
/* ------------------------------------------------------------------------- */

kaze_tensor_t *kaze_tensor_transpose(kaze_arena_t *arena, const kaze_tensor_t *t,
                                     int32_t dim0, int32_t dim1)
{
    const kaze_tensor_t *x = as_f32(arena, t);
    kaze_tensor_t *out;
    int64_t oshape[KAZE_TENSOR_MAX_DIMS];
    int64_t ostrides[KAZE_TENSOR_MAX_DIMS];
    int64_t coord[KAZE_TENSOR_MAX_DIMS];
    int64_t n, i;
    int32_t d;

    if (x == NULL) {
        return NULL;
    }
    if (x->rank < 2 || dim0 < 0 || dim1 < 0 || dim0 >= x->rank ||
        dim1 >= x->rank || dim0 == dim1) {
        (void)kaze_trap(KAZE_ERR_SHAPE, "transpose needs two different dimensions");
        return NULL;
    }
    for (d = 0; d < x->rank; d++) {
        oshape[d] = x->shape[d];
    }
    {
        int64_t tmp = oshape[dim0];
        oshape[dim0] = oshape[dim1];
        oshape[dim1] = tmp;
    }
    {
        int64_t step = 1;
        for (d = x->rank - 1; d >= 0; d--) {
            ostrides[d] = step;
            step *= oshape[d];
        }
    }
    out = kaze_tensor_alloc(arena, KAZE_DTYPE_F32, x->rank, oshape);
    if (out == NULL) {
        return NULL;
    }
    n = kaze_tensor_numel(x);
    for (i = 0; i < n; i++) {
        int64_t rem = i;
        int64_t oi = 0;
        int64_t xv;
        for (d = x->rank - 1; d >= 0; d--) {
            coord[d] = rem % x->shape[d];
            rem /= x->shape[d];
        }
        xv = (int64_t)coord[dim0];
        coord[dim0] = coord[dim1];
        coord[dim1] = xv;
        for (d = 0; d < x->rank; d++) {
            oi += coord[d] * ostrides[d];
        }
        ((float *)out->data)[oi] = ((const float *)x->data)[i];
    }
    return out;
}

kaze_tensor_t *kaze_tensor_reshape(kaze_arena_t *arena, const kaze_tensor_t *t,
                                   int32_t rank, const int64_t *shape)
{
    return kaze_tensor_view(arena, t, rank, shape);
}

/* ------------------------------------------------------------------------- */
/* Numerics                                                                   */
/* ------------------------------------------------------------------------- */

kaze_tensor_t *kaze_tensor_softmax(kaze_arena_t *arena, const kaze_tensor_t *t)
{
    const kaze_tensor_t *x = as_f32(arena, t);
    kaze_tensor_t *out;
    int64_t width, rows, r, j;

    if (x == NULL) {
        return NULL;
    }
    if (x->rank < 1) {
        (void)kaze_trap(KAZE_ERR_SHAPE, "softmax needs at least one dimension");
        return NULL;
    }
    out = kaze_tensor_alloc(arena, KAZE_DTYPE_F32, x->rank, x->shape);
    if (out == NULL) {
        return NULL;
    }
    width = x->shape[x->rank - 1];
    rows = kaze_tensor_numel(x) / width;
    if (kaze_gpu_want(kaze_tensor_numel(x))) {
        if (kaze_gpu_hooks.softmax != NULL &&
            kaze_gpu_hooks.softmax((const float *)x->data, (float *)out->data,
                                    rows, width) == 0) {
            kaze_gpu_trace("softmax");
            return out;
        }
        kaze_gpu_fallback("softmax");
    }
    for (r = 0; r < rows; r++) {
        const float *xp = (const float *)x->data + r * width;
        float *op = (float *)out->data + r * width;
        double maxv = -HUGE_VAL;
        double sum = 0.0;
        for (j = 0; j < width; j++) {
            double v = (double)xp[j];
            if (v > maxv) {
                maxv = v;
            }
        }
        for (j = 0; j < width; j++) {
            double e = exp((double)xp[j] - maxv);
            sum += e;
        }
        if (!isfinite(sum) || sum <= 0.0) {
            (void)kaze_trap(KAZE_ERR_MATH, "softmax normalizer is not finite and positive");
            return NULL;
        }
        for (j = 0; j < width; j++) {
            op[j] = (float)(exp((double)xp[j] - maxv) / sum);
        }
    }
    return out;
}

kaze_tensor_t *kaze_tensor_rms_norm(kaze_arena_t *arena, const kaze_tensor_t *x,
                                    const kaze_tensor_t *weight, float eps)
{
    const kaze_tensor_t *a = as_f32(arena, x);
    const kaze_tensor_t *w = as_f32(arena, weight);
    kaze_tensor_t *out;
    int64_t width, rows, r, j;

    if (a == NULL || w == NULL) {
        return NULL;
    }
    if (a->rank < 1 || w->rank != 1 || w->shape[0] != a->shape[a->rank - 1]) {
        (void)kaze_trap(KAZE_ERR_SHAPE, "rms_norm weight must match the last dimension");
        return NULL;
    }
    if (!(eps > 0.0f) || !isfinite((double)eps)) {
        (void)kaze_trap(KAZE_ERR_MATH, "rms_norm epsilon must be finite and positive");
        return NULL;
    }
    out = kaze_tensor_alloc(arena, KAZE_DTYPE_F32, a->rank, a->shape);
    if (out == NULL) {
        return NULL;
    }
    width = a->shape[a->rank - 1];
    rows = kaze_tensor_numel(a) / width;
    if (kaze_gpu_want(kaze_tensor_numel(a))) {
        if (kaze_gpu_hooks.rms_norm != NULL &&
            kaze_gpu_hooks.rms_norm((const float *)a->data, (const float *)w->data,
                                     (float *)out->data, rows, width, eps) == 0) {
            kaze_gpu_trace("rms_norm");
            return out;
        }
        kaze_gpu_fallback("rms_norm");
    }
    for (r = 0; r < rows; r++) {
        const float *xp = (const float *)a->data + r * width;
        float *op = (float *)out->data + r * width;
        double ss = 0.0;
        double inv;
        for (j = 0; j < width; j++) {
            ss += (double)xp[j] * (double)xp[j];
        }
        ss = ss / (double)width + (double)eps;
        if (!(ss > 0.0) || !isfinite(ss)) {
            (void)kaze_trap(KAZE_ERR_MATH, "rms_norm variance is not finite and positive");
            return NULL;
        }
        inv = 1.0 / sqrt(ss);
        for (j = 0; j < width; j++) {
            op[j] = (float)((double)xp[j] * inv * (double)((const float *)w->data)[j]);
        }
    }
    return out;
}

kaze_tensor_t *kaze_tensor_layer_norm(kaze_arena_t *arena, const kaze_tensor_t *x,
                                      const kaze_tensor_t *weight,
                                      const kaze_tensor_t *bias,
                                      float eps)
{
    const kaze_tensor_t *a = as_f32(arena, x);
    const kaze_tensor_t *w = as_f32(arena, weight);
    const kaze_tensor_t *b = (bias == NULL) ? NULL : as_f32(arena, bias);
    kaze_tensor_t *out;
    int64_t width, rows, r, j;

    if (a == NULL || w == NULL) {
        return NULL;
    }
    if (a->rank < 1 || w->rank != 1 || w->shape[0] != a->shape[a->rank - 1]) {
        (void)kaze_trap(KAZE_ERR_SHAPE, "layer_norm weight must match the last dimension");
        return NULL;
    }
    if (b != NULL && (b->rank != 1 || b->shape[0] != w->shape[0])) {
        (void)kaze_trap(KAZE_ERR_SHAPE, "layer_norm bias must match the weight");
        return NULL;
    }
    if (!(eps > 0.0f) || !isfinite((double)eps)) {
        (void)kaze_trap(KAZE_ERR_MATH, "layer_norm epsilon must be finite and positive");
        return NULL;
    }
    out = kaze_tensor_alloc(arena, KAZE_DTYPE_F32, a->rank, a->shape);
    if (out == NULL) {
        return NULL;
    }
    width = a->shape[a->rank - 1];
    rows = kaze_tensor_numel(a) / width;
    for (r = 0; r < rows; r++) {
        const float *xp = (const float *)a->data + r * width;
        float *op = (float *)out->data + r * width;
        double mean = 0.0, var = 0.0, inv;
        for (j = 0; j < width; j++) {
            mean += (double)xp[j];
        }
        mean /= (double)width;
        for (j = 0; j < width; j++) {
            double d = (double)xp[j] - mean;
            var += d * d;
        }
        var = var / (double)width + (double)eps;
        if (!(var > 0.0) || !isfinite(var)) {
            (void)kaze_trap(KAZE_ERR_MATH, "layer_norm variance is not finite and positive");
            return NULL;
        }
        inv = 1.0 / sqrt(var);
        for (j = 0; j < width; j++) {
            double v = ((double)xp[j] - mean) * inv *
                       (double)((const float *)w->data)[j];
            if (b != NULL) {
                v += (double)((const float *)b->data)[j];
            }
            op[j] = (float)v;
        }
    }
    return out;
}

kaze_tensor_t *kaze_tensor_gelu(kaze_arena_t *arena, const kaze_tensor_t *t)
{
    const kaze_tensor_t *x = as_f32(arena, t);
    kaze_tensor_t *out;
    int64_t n, i;

    if (x == NULL) {
        return NULL;
    }
    out = kaze_tensor_alloc(arena, KAZE_DTYPE_F32, x->rank, x->shape);
    if (out == NULL) {
        return NULL;
    }
    n = kaze_tensor_numel(x);
    if (x->dtype == KAZE_DTYPE_F32 && kaze_tensor_gpu_unary("gelu", x, out, n)) {
        return out;
    }
    for (i = 0; i < n; i++) {
        double v = (double)((const float *)x->data)[i];
        ((float *)out->data)[i] =
            (float)(0.5 * v * (1.0 + erf(v * 0.70710678118654752440)));
    }
    return out;
}

kaze_tensor_t *kaze_tensor_silu(kaze_arena_t *arena, const kaze_tensor_t *t)
{
    const kaze_tensor_t *x = as_f32(arena, t);
    kaze_tensor_t *out;
    int64_t n, i;

    if (x == NULL) {
        return NULL;
    }
    out = kaze_tensor_alloc(arena, KAZE_DTYPE_F32, x->rank, x->shape);
    if (out == NULL) {
        return NULL;
    }
    n = kaze_tensor_numel(x);
    if (x->dtype == KAZE_DTYPE_F32 && kaze_tensor_gpu_unary("silu", x, out, n)) {
        return out;
    }
    for (i = 0; i < n; i++) {
        double v = (double)((const float *)x->data)[i];
        ((float *)out->data)[i] = (float)(v / (1.0 + exp(-v)));
    }
    return out;
}

kaze_tensor_t *kaze_tensor_relu(kaze_arena_t *arena, const kaze_tensor_t *t)
{
    const kaze_tensor_t *x = as_f32(arena, t);
    kaze_tensor_t *out;
    int64_t n, i;

    if (x == NULL) {
        return NULL;
    }
    out = kaze_tensor_alloc(arena, KAZE_DTYPE_F32, x->rank, x->shape);
    if (out == NULL) {
        return NULL;
    }
    n = kaze_tensor_numel(x);
    if (x->dtype == KAZE_DTYPE_F32 && kaze_tensor_gpu_unary("relu", x, out, n)) {
        return out;
    }
    for (i = 0; i < n; i++) {
        float v = ((const float *)x->data)[i];
        ((float *)out->data)[i] = v > 0.0f ? v : 0.0f;
    }
    return out;
}

kaze_tensor_t *kaze_tensor_masked_fill(kaze_arena_t *arena,
                                       const kaze_tensor_t *t,
                                       const kaze_tensor_t *mask,
                                       float value)
{
    const kaze_tensor_t *x = as_f32(arena, t);
    kaze_tensor_t *out;
    int64_t mask_strides[KAZE_TENSOR_MAX_DIMS];
    int64_t coord[KAZE_TENSOR_MAX_DIMS];
    int64_t n, i;
    int32_t d, md;

    if (x == NULL || mask == NULL) {
        return NULL;
    }
    if (mask->dtype != KAZE_DTYPE_BOOL || !kaze_tensor_is_contiguous(mask)) {
        (void)kaze_trap(KAZE_ERR_TYPE, "masked_fill mask must be a contiguous bool tensor");
        return NULL;
    }
    if (mask->rank > x->rank) {
        (void)kaze_trap(KAZE_ERR_SHAPE, "masked_fill mask has more dimensions than its input");
        return NULL;
    }
    {
        int64_t step = 1;
        for (md = mask->rank - 1; md >= 0; md--) {
            mask_strides[md] = step;
            step *= mask->shape[md];
        }
    }
    for (md = 0; md < mask->rank; md++) {
        int32_t td = x->rank - mask->rank + md;
        if (mask->shape[md] != 1 && mask->shape[md] != x->shape[td]) {
            (void)kaze_trap(KAZE_ERR_SHAPE, "masked_fill mask does not broadcast to its input");
            return NULL;
        }
    }
    out = kaze_tensor_alloc(arena, KAZE_DTYPE_F32, x->rank, x->shape);
    if (out == NULL) {
        return NULL;
    }
    n = kaze_tensor_numel(x);
    /* The causal mask in attention is a [S,S] suffix of the [B,H,S,S]
     * scores; that is the shape the backend kernel covers.  A general
     * broadcast mask keeps the portable path. */
    if (mask->rank == 2 && x->rank >= 2 &&
        mask->shape[0] == x->shape[x->rank - 2] &&
        mask->shape[1] == x->shape[x->rank - 1] &&
        kaze_gpu_want(n)) {
        int64_t width2 = mask->shape[0] * mask->shape[1];
        int64_t rows2 = width2 == 0 ? 0 : n / width2;
        if (kaze_gpu_hooks.masked_fill != NULL &&
            kaze_gpu_hooks.masked_fill((const float *)x->data,
                                       (const uint8_t *)mask->data,
                                       (float *)out->data, rows2, width2, value) == 0) {
            kaze_gpu_trace("masked_fill");
            return out;
        }
        kaze_gpu_fallback("masked_fill");
    }
    memcpy(out->data, x->data, kaze_tensor_bytes(x));
    for (d = 0; d < x->rank; d++) {
        coord[d] = 0;
    }
    for (i = 0; i < n; i++) {
        int64_t mi = 0;
        bool masked;
        for (md = 0; md < mask->rank; md++) {
            int32_t td = x->rank - mask->rank + md;
            int64_t c = (mask->shape[md] == 1) ? 0 : coord[td];
            mi += c * mask_strides[md];
        }
        masked = ((const uint8_t *)mask->data)[mi] != 0u;
        if (masked) {
            ((float *)out->data)[i] = value;
        }
        for (d = x->rank - 1; d >= 0; d--) {
            coord[d]++;
            if (coord[d] < x->shape[d]) {
                break;
            }
            coord[d] = 0;
        }
    }
    return out;
}

kaze_tensor_t *kaze_tensor_rope(kaze_arena_t *arena, const kaze_tensor_t *t,
                                int32_t heads, int32_t head_dim,
                                size_t pos0, float theta)
{
    const kaze_tensor_t *x = as_f32(arena, t);
    kaze_tensor_t *out;
    int64_t seq, row, p;
    int32_t h, i;

    if (x == NULL) {
        return NULL;
    }
    if (x->rank != 2 || heads <= 0 || head_dim < 2 || (head_dim % 2) != 0 ||
        x->shape[1] != (int64_t)heads * (int64_t)head_dim) {
        (void)kaze_trap(KAZE_ERR_SHAPE, "rope needs [seq, heads*head_dim] with an even head_dim");
        return NULL;
    }
    if (!(theta > 1.0f) || !isfinite((double)theta)) {
        (void)kaze_trap(KAZE_ERR_MATH, "rope theta must be finite and greater than 1");
        return NULL;
    }
    out = kaze_tensor_alloc(arena, KAZE_DTYPE_F32, x->rank, x->shape);
    if (out == NULL) {
        return NULL;
    }
    if (kaze_gpu_want(kaze_tensor_numel(x))) {
        if (kaze_gpu_hooks.rope != NULL) {
            memcpy(out->data, x->data, (size_t)kaze_tensor_numel(x) * sizeof(float));
            if (kaze_gpu_hooks.rope((float *)out->data, heads, head_dim, head_dim,
                                     (int64_t)pos0, theta) == 0) {
                kaze_gpu_trace("rope");
                return out;
            }
        }
        kaze_gpu_fallback("rope");
    }
    seq = x->shape[0];
    row = x->shape[1];
    for (p = 0; p < seq; p++) {
        for (h = 0; h < heads; h++) {
            for (i = 0; i < head_dim / 2; i++) {
                double inv = pow((double)theta, -2.0 * (double)i / (double)head_dim);
                double ang = ((double)pos0 + (double)p) * inv;
                double c = cos(ang);
                double s = sin(ang);
                int64_t i0 = p * row + (int64_t)h * head_dim + 2 * i;
                int64_t i1 = i0 + 1;
                double x0 = (double)((const float *)x->data)[i0];
                double x1 = (double)((const float *)x->data)[i1];
                ((float *)out->data)[i0] = (float)(x0 * c - x1 * s);
                ((float *)out->data)[i1] = (float)(x0 * s + x1 * c);
            }
        }
    }
    return out;
}

/* ------------------------------------------------------------------------- */
/* Reductions                                                                 */
/* ------------------------------------------------------------------------- */

kaze_tensor_t *kaze_tensor_sum_last(kaze_arena_t *arena, const kaze_tensor_t *t)
{
    const kaze_tensor_t *x = as_f32(arena, t);
    kaze_tensor_t *out;
    int64_t oshape[KAZE_TENSOR_MAX_DIMS];
    int64_t width, rows, r, j;
    int32_t d;

    if (x == NULL) {
        return NULL;
    }
    if (x->rank < 1) {
        (void)kaze_trap(KAZE_ERR_SHAPE, "sum_last needs at least one dimension");
        return NULL;
    }
    for (d = 0; d < x->rank; d++) {
        oshape[d] = x->shape[d];
    }
    oshape[x->rank - 1] = 1;
    out = kaze_tensor_alloc(arena, KAZE_DTYPE_F32, x->rank, oshape);
    if (out == NULL) {
        return NULL;
    }
    width = x->shape[x->rank - 1];
    rows = kaze_tensor_numel(x) / width;
    for (r = 0; r < rows; r++) {
        double acc = 0.0;
        for (j = 0; j < width; j++) {
            acc += (double)((const float *)x->data)[r * width + j];
        }
        ((float *)out->data)[r] = (float)acc;
    }
    return out;
}

kaze_tensor_t *kaze_tensor_mean_last(kaze_arena_t *arena, const kaze_tensor_t *t)
{
    const kaze_tensor_t *x = as_f32(arena, t);
    kaze_tensor_t *out;
    int64_t width, rows, r;

    if (x == NULL) {
        return NULL;
    }
    out = kaze_tensor_sum_last(arena, x);
    if (out == NULL) {
        return NULL;
    }
    width = x->shape[x->rank - 1];
    rows = kaze_tensor_numel(x) / width;
    for (r = 0; r < rows; r++) {
        ((float *)out->data)[r] = (float)((double)((float *)out->data)[r] / (double)width);
    }
    return out;
}

float kaze_tensor_sum_all(const kaze_tensor_t *t)
{
    const float *p;
    double acc = 0.0;
    int64_t n, i;

    if (t == NULL || t->dtype != KAZE_DTYPE_F32) {
        (void)kaze_trap(KAZE_ERR_TYPE, "sum_all needs a dense f32 tensor");
        return 0.0f;
    }
    p = (const float *)t->data;
    n = kaze_tensor_numel(t);
    for (i = 0; i < n; i++) {
        acc += (double)p[i];
    }
    return (float)acc;
}

float kaze_tensor_max_all(const kaze_tensor_t *t)
{
    const float *p;
    float best;
    int64_t n, i;

    if (t == NULL || t->dtype != KAZE_DTYPE_F32) {
        (void)kaze_trap(KAZE_ERR_TYPE, "max_all needs a dense f32 tensor");
        return 0.0f;
    }
    n = kaze_tensor_numel(t);
    if (n == 0) {
        (void)kaze_trap(KAZE_ERR_SHAPE, "max_all of an empty tensor");
        return 0.0f;
    }
    p = (const float *)t->data;
    best = p[0];
    for (i = 1; i < n; i++) {
        if (p[i] > best) {
            best = p[i];
        }
    }
    return best;
}

int64_t kaze_tensor_argmax_last(const kaze_tensor_t *t)
{
    float best;
    int64_t best_i = 0, j;

    if (t == NULL || t->dtype != KAZE_DTYPE_F32 || t->rank < 1) {
        (void)kaze_trap(KAZE_ERR_TYPE, "argmax_last needs a dense f32 tensor with at least one dimension");
        return -1;
    }
    if (t->shape[t->rank - 1] <= 0) {
        (void)kaze_trap(KAZE_ERR_SHAPE, "argmax_last of an empty row");
        return -1;
    }
    best = ((const float *)t->data)[0];
    for (j = 1; j < t->shape[t->rank - 1]; j++) {
        float v = ((const float *)t->data)[j];
        if (v > best) {
            best = v;
            best_i = j;
        }
    }
    return best_i;
}

/* ------------------------------------------------------------------------- */
/* Dequantization entry point                                                 */
/* ------------------------------------------------------------------------- */

kaze_tensor_t *kaze_tensor_dequant(kaze_arena_t *arena, const kaze_tensor_t *t)
{
    if (t == NULL) {
        (void)kaze_trap(KAZE_ERR_BADARG, "dequant of a null tensor");
        return NULL;
    }
    if (t->dtype == KAZE_DTYPE_F32) {
        return kaze_tensor_copy(arena, t);
    }
    return kaze_quant_dequant(arena, t);
}







/* ------------------------------------------------------------------------- */
/* Plan 19.8 forward kernels                                                   */
/* ------------------------------------------------------------------------- */

typedef float (*kz_unary_fn)(float);

static kaze_tensor_t *unary_map(kaze_arena_t *arena, const kaze_tensor_t *a,
                                kz_unary_fn fn)
{
    const kaze_tensor_t *x = as_f32(arena, a);
    kaze_tensor_t *out;
    int64_t n, i;

    if (x == NULL) {
        return NULL;
    }
    out = kaze_tensor_alloc(arena, KAZE_DTYPE_F32, x->rank, x->shape);
    if (out == NULL) {
        return NULL;
    }
    n = kaze_tensor_numel(x);
    for (i = 0; i < n; i++) {
        ((float *)out->data)[i] = fn(((const float *)x->data)[i]);
    }
    return out;
}

static float unary_neg(float x) { return -x; }
static float unary_exp(float x) { return expf(x); }
static float unary_log(float x) { return logf(x); }
static float unary_sqrt(float x) { return sqrtf(x); }
static float unary_tanh(float x) { return tanhf(x); }
static float unary_sigmoid(float x) { return 1.0f / (1.0f + expf(-x)); }
static float unary_sin(float x) { return sinf(x); }
static float unary_cos(float x) { return cosf(x); }

kaze_tensor_t *kaze_tensor_neg(kaze_arena_t *arena, const kaze_tensor_t *a)
{ return unary_map(arena, a, unary_neg); }
kaze_tensor_t *kaze_tensor_exp(kaze_arena_t *arena, const kaze_tensor_t *a)
{ return unary_map(arena, a, unary_exp); }
kaze_tensor_t *kaze_tensor_log(kaze_arena_t *arena, const kaze_tensor_t *a)
{ return unary_map(arena, a, unary_log); }
kaze_tensor_t *kaze_tensor_sqrt(kaze_arena_t *arena, const kaze_tensor_t *a)
{ return unary_map(arena, a, unary_sqrt); }
kaze_tensor_t *kaze_tensor_tanh(kaze_arena_t *arena, const kaze_tensor_t *a)
{ return unary_map(arena, a, unary_tanh); }
kaze_tensor_t *kaze_tensor_sigmoid(kaze_arena_t *arena, const kaze_tensor_t *a)
{ return unary_map(arena, a, unary_sigmoid); }
kaze_tensor_t *kaze_tensor_sin(kaze_arena_t *arena, const kaze_tensor_t *a)
{ return unary_map(arena, a, unary_sin); }
kaze_tensor_t *kaze_tensor_cos(kaze_arena_t *arena, const kaze_tensor_t *a)
{ return unary_map(arena, a, unary_cos); }

kaze_tensor_t *kaze_tensor_pow(kaze_arena_t *arena, const kaze_tensor_t *a, float p)
{
    const kaze_tensor_t *x = as_f32(arena, a);
    kaze_tensor_t *out;
    int64_t n, i;

    if (x == NULL) {
        return NULL;
    }
    out = kaze_tensor_alloc(arena, KAZE_DTYPE_F32, x->rank, x->shape);
    if (out == NULL) {
        return NULL;
    }
    n = kaze_tensor_numel(x);
    for (i = 0; i < n; i++) {
        ((float *)out->data)[i] = powf(((const float *)x->data)[i], p);
    }
    return out;
}

kaze_tensor_t *kaze_tensor_clamp(kaze_arena_t *arena, const kaze_tensor_t *a,
                                 float lo, float hi)
{
    const kaze_tensor_t *x = as_f32(arena, a);
    kaze_tensor_t *out;
    int64_t n, i;

    if (x == NULL) {
        return NULL;
    }
    if (!(lo <= hi)) {
        (void)kaze_trap(KAZE_ERR_BADARG, "clamp needs lo <= hi");
        return NULL;
    }
    out = kaze_tensor_alloc(arena, KAZE_DTYPE_F32, x->rank, x->shape);
    if (out == NULL) {
        return NULL;
    }
    n = kaze_tensor_numel(x);
    for (i = 0; i < n; i++) {
        float v = ((const float *)x->data)[i];
        ((float *)out->data)[i] = v < lo ? lo : (v > hi ? hi : v);
    }
    return out;
}

static int32_t axis_norm(const kaze_tensor_t *t, int32_t axis)
{
    if (axis < 0) {
        axis += t->rank;
    }
    if (axis < 0 || axis >= t->rank) {
        (void)kaze_trap(KAZE_ERR_SHAPE, "axis is outside the tensor rank");
        return -1;
    }
    return axis;
}

static kaze_tensor_t *reduce_axis(kaze_arena_t *arena, const kaze_tensor_t *a,
                                  int32_t axis, int32_t keepdim, int want_max)
{
    const kaze_tensor_t *x = as_f32(arena, a);
    kaze_tensor_t *out;
    int64_t oshape[KAZE_TENSOR_MAX_DIMS];
    int64_t inner, outer, ax, o, i, idx;
    int32_t d, orank;

    if (x == NULL) {
        return NULL;
    }
    ax = axis_norm(x, axis);
    if (ax < 0) {
        return NULL;
    }
    orank = keepdim ? x->rank : x->rank - 1;
    if (orank < 1) {
        orank = 1;
    }
    for (d = 0, i = 0; d < x->rank; d++) {
        if (d == ax) {
            if (keepdim) {
                oshape[i++] = 1;
            }
        } else {
            oshape[i++] = x->shape[d];
        }
    }
    while (i < orank) {
        oshape[i++] = 1;
    }
    inner = 1;
    for (d = (int32_t)ax + 1; d < x->rank; d++) {
        inner *= x->shape[d];
    }
    outer = 1;
    for (d = 0; d < (int32_t)ax; d++) {
        outer *= x->shape[d];
    }
    ax = x->shape[ax];
    out = kaze_tensor_alloc(arena, KAZE_DTYPE_F32, orank, oshape);
    if (out == NULL) {
        return NULL;
    }
    for (o = 0; o < outer; o++) {
        for (i = 0; i < inner; i++) {
            double acc = want_max ? -INFINITY : 0.0;
            for (idx = 0; idx < ax; idx++) {
                double v = ((const float *)x->data)[(o * ax + idx) * inner + i];
                if (want_max) {
                    if (v > acc) acc = v;
                } else {
                    acc += v;
                }
            }
            if (!want_max && !keepdim && x->rank > 1) {
                /* mean is a separate function; sum uses this path. */
            }
            ((float *)out->data)[o * inner + i] = (float)acc;
        }
    }
    return out;
}

kaze_tensor_t *kaze_tensor_sum_axis(kaze_arena_t *arena, const kaze_tensor_t *a,
                                    int32_t axis, int32_t keepdim)
{ return reduce_axis(arena, a, axis, keepdim, 0); }

kaze_tensor_t *kaze_tensor_mean_axis(kaze_arena_t *arena, const kaze_tensor_t *a,
                                     int32_t axis, int32_t keepdim)
{
    const kaze_tensor_t *x = as_f32(arena, a);
    kaze_tensor_t *out;
    int64_t count;
    int64_t n, i;
    int32_t ax;

    if (x == NULL) {
        return NULL;
    }
    ax = axis_norm(x, axis);
    if (ax < 0) {
        return NULL;
    }
    out = kaze_tensor_sum_axis(arena, a, axis, keepdim);
    if (out == NULL) {
        return NULL;
    }
    count = x->shape[ax];
    n = kaze_tensor_numel(out);
    for (i = 0; i < n; i++) {
        ((float *)out->data)[i] = (float)(((float *)out->data)[i] / (double)count);
    }
    return out;
}

kaze_tensor_t *kaze_tensor_max_axis(kaze_arena_t *arena, const kaze_tensor_t *a,
                                    int32_t axis, int32_t keepdim)
{ return reduce_axis(arena, a, axis, keepdim, 1); }

kaze_tensor_t *kaze_tensor_bce_with_logits(kaze_arena_t *arena,
                                           const kaze_tensor_t *logits,
                                           const kaze_tensor_t *targets)
{
    const kaze_tensor_t *x = as_f32(arena, logits);
    const kaze_tensor_t *y = as_f32(arena, targets);
    kaze_tensor_t *out;
    int64_t shape[2] = {1, 1};
    int64_t n, i;
    double acc = 0.0;

    if (x == NULL || y == NULL || kaze_tensor_numel(x) != kaze_tensor_numel(y)) {
        (void)kaze_trap(KAZE_ERR_SHAPE, "bce_with_logits needs matching logits and targets");
        return NULL;
    }
    n = kaze_tensor_numel(x);
    for (i = 0; i < n; i++) {
        double z = ((const float *)x->data)[i];
        double t = ((const float *)y->data)[i];
        double m = z > 0.0 ? z : 0.0;
        acc += (m - z * t + log1p(exp(-fabs(z))));
    }
    if (n > 0) {
        acc /= (double)n;
    }
    out = kaze_tensor_alloc(arena, KAZE_DTYPE_F32, 2, shape);
    if (out == NULL) {
        return NULL;
    }
    ((float *)out->data)[0] = (float)acc;
    return out;
}

kaze_tensor_t *kaze_tensor_huber(kaze_arena_t *arena, const kaze_tensor_t *pred,
                                 const kaze_tensor_t *target, float delta)
{
    const kaze_tensor_t *x = as_f32(arena, pred);
    const kaze_tensor_t *y = as_f32(arena, target);
    kaze_tensor_t *out;
    int64_t shape[2] = {1, 1};
    int64_t n, i;
    double acc = 0.0;

    if (x == NULL || y == NULL || kaze_tensor_numel(x) != kaze_tensor_numel(y)) {
        (void)kaze_trap(KAZE_ERR_SHAPE, "huber needs matching prediction and target");
        return NULL;
    }
    if (!(delta > 0.0f)) {
        (void)kaze_trap(KAZE_ERR_BADARG, "huber delta must be positive");
        return NULL;
    }
    n = kaze_tensor_numel(x);
    for (i = 0; i < n; i++) {
        double d = (double)((const float *)x->data)[i] - (double)((const float *)y->data)[i];
        double ad = fabs(d);
        acc += ad <= (double)delta ? 0.5 * d * d : (double)delta * (ad - 0.5 * (double)delta);
    }
    if (n > 0) {
        acc /= (double)n;
    }
    out = kaze_tensor_alloc(arena, KAZE_DTYPE_F32, 2, shape);
    if (out == NULL) {
        return NULL;
    }
    ((float *)out->data)[0] = (float)acc;
    return out;
}

kaze_tensor_t *kaze_tensor_gather(kaze_arena_t *arena, const kaze_tensor_t *src,
                                  const kaze_tensor_t *idx, int32_t axis)
{
    const kaze_tensor_t *x = as_f32(arena, src);
    const kaze_tensor_t *ix = as_f32(arena, idx);
    kaze_tensor_t *out;
    int64_t r, c, rows, cols;

    if (x == NULL || ix == NULL || x->rank != 2 || ix->rank != 2) {
        (void)kaze_trap(KAZE_ERR_SHAPE, "gather supports rank-2 source and index tensors");
        return NULL;
    }
    rows = ix->shape[0];
    cols = ix->shape[1];
    out = kaze_tensor_alloc(arena, KAZE_DTYPE_F32, 2, ix->shape);
    if (out == NULL) {
        return NULL;
    }
    if (axis == 0) {
        if (cols != x->shape[1]) {
            (void)kaze_trap(KAZE_ERR_SHAPE, "gather axis 0 needs the source and index widths to match");
            return NULL;
        }
        for (r = 0; r < rows; r++) {
            for (c = 0; c < cols; c++) {
                int64_t k = (int64_t)((const float *)ix->data)[r * cols + c];
                if (k < 0 || k >= x->shape[0]) {
                    (void)kaze_trap(KAZE_ERR_BADARG, "gather index is out of range");
                    return NULL;
                }
                ((float *)out->data)[r * cols + c] = ((const float *)x->data)[k * cols + c];
            }
        }
    } else if (axis == 1 || axis == -1) {
        if (rows != x->shape[0]) {
            (void)kaze_trap(KAZE_ERR_SHAPE, "gather axis 1 needs the source and index heights to match");
            return NULL;
        }
        for (r = 0; r < rows; r++) {
            for (c = 0; c < cols; c++) {
                int64_t k = (int64_t)((const float *)ix->data)[r * cols + c];
                if (k < 0 || k >= x->shape[1]) {
                    (void)kaze_trap(KAZE_ERR_BADARG, "gather index is out of range");
                    return NULL;
                }
                ((float *)out->data)[r * cols + c] = ((const float *)x->data)[r * x->shape[1] + k];
            }
        }
    } else {
        (void)kaze_trap(KAZE_ERR_SHAPE, "gather axis must be 0 or 1 for rank-2 tensors");
        return NULL;
    }
    return out;
}

kaze_tensor_t *kaze_tensor_scatter_add(kaze_arena_t *arena, const kaze_tensor_t *dst,
                                       const kaze_tensor_t *idx,
                                       const kaze_tensor_t *src, int32_t axis)
{
    const kaze_tensor_t *d = as_f32(arena, dst);
    const kaze_tensor_t *ix = as_f32(arena, idx);
    const kaze_tensor_t *s = as_f32(arena, src);
    kaze_tensor_t *out;
    int64_t r, c, rows, cols;

    if (d == NULL || ix == NULL || s == NULL || d->rank != 2 || ix->rank != 2 ||
        s->rank != 2 || ix->shape[0] != s->shape[0] || ix->shape[1] != s->shape[1]) {
        (void)kaze_trap(KAZE_ERR_SHAPE, "scatter_add needs rank-2 dst/idx/src with matching index and source shapes");
        return NULL;
    }
    out = kaze_tensor_alloc(arena, KAZE_DTYPE_F32, 2, d->shape);
    if (out == NULL) {
        return NULL;
    }
    rows = d->shape[0];
    cols = d->shape[1];
    for (r = 0; r < rows; r++) {
        for (c = 0; c < cols; c++) {
            ((float *)out->data)[r * cols + c] = ((const float *)d->data)[r * cols + c];
        }
    }
    if (axis == 0) {
        if (ix->shape[1] != cols) {
            (void)kaze_trap(KAZE_ERR_SHAPE, "scatter_add axis 0 needs matching widths");
            return NULL;
        }
        for (r = 0; r < ix->shape[0]; r++) {
            for (c = 0; c < cols; c++) {
                int64_t k = (int64_t)((const float *)ix->data)[r * cols + c];
                if (k < 0 || k >= rows) {
                    (void)kaze_trap(KAZE_ERR_BADARG, "scatter_add index is out of range");
                    return NULL;
                }
                ((float *)out->data)[k * cols + c] += ((const float *)s->data)[r * cols + c];
            }
        }
    } else if (axis == 1 || axis == -1) {
        if (ix->shape[0] != rows) {
            (void)kaze_trap(KAZE_ERR_SHAPE, "scatter_add axis 1 needs matching heights");
            return NULL;
        }
        for (r = 0; r < rows; r++) {
            for (c = 0; c < ix->shape[1]; c++) {
                int64_t k = (int64_t)((const float *)ix->data)[r * ix->shape[1] + c];
                if (k < 0 || k >= cols) {
                    (void)kaze_trap(KAZE_ERR_BADARG, "scatter_add index is out of range");
                    return NULL;
                }
                ((float *)out->data)[r * cols + k] += ((const float *)s->data)[r * ix->shape[1] + c];
            }
        }
    } else {
        (void)kaze_trap(KAZE_ERR_SHAPE, "scatter_add axis must be 0 or 1 for rank-2 tensors");
        return NULL;
    }
    return out;
}

kaze_tensor_t *kaze_tensor_conv1d(kaze_arena_t *arena, const kaze_tensor_t *x,
                                  const kaze_tensor_t *w, const kaze_tensor_t *bias,
                                  int32_t stride, int32_t pad)
{
    const kaze_tensor_t *in = as_f32(arena, x);
    const kaze_tensor_t *wt = as_f32(arena, w);
    const kaze_tensor_t *bs = bias != NULL ? as_f32(arena, bias) : NULL;
    kaze_tensor_t *out;
    int64_t shape[3];
    int64_t b, o, l, c, k, ol;

    if (in == NULL || wt == NULL || in->rank != 3 || wt->rank != 3 ||
        stride < 1 || pad < 0) {
        (void)kaze_trap(KAZE_ERR_SHAPE, "conv1d needs x [B,C,L], w [O,C,K], stride >= 1 and pad >= 0");
        return NULL;
    }
    if (wt->shape[1] != in->shape[1]) {
        (void)kaze_trap(KAZE_ERR_SHAPE, "conv1d input channels do not match the kernel");
        return NULL;
    }
    ol = (in->shape[2] + 2 * pad - wt->shape[2]) / stride + 1;
    if (ol < 1) {
        (void)kaze_trap(KAZE_ERR_SHAPE, "conv1d kernel is larger than the padded input");
        return NULL;
    }
    shape[0] = in->shape[0];
    shape[1] = wt->shape[0];
    shape[2] = ol;
    out = kaze_tensor_alloc(arena, KAZE_DTYPE_F32, 3, shape);
    if (out == NULL) {
        return NULL;
    }
    for (b = 0; b < shape[0]; b++) {
        for (o = 0; o < shape[1]; o++) {
            for (l = 0; l < ol; l++) {
                double acc = bs != NULL ? (double)((const float *)bs->data)[o] : 0.0;
                for (c = 0; c < in->shape[1]; c++) {
                    for (k = 0; k < wt->shape[2]; k++) {
                        int64_t at = l * stride - pad + k;
                        if (at >= 0 && at < in->shape[2]) {
                            acc += (double)((const float *)in->data)[(b * in->shape[1] + c) * in->shape[2] + at] *
                                   (double)((const float *)wt->data)[(o * wt->shape[1] + c) * wt->shape[2] + k];
                        }
                    }
                }
                ((float *)out->data)[(b * shape[1] + o) * ol + l] = (float)acc;
            }
        }
    }
    return out;
}

kaze_tensor_t *kaze_tensor_conv_transpose2d(kaze_arena_t *arena,
                                            const kaze_tensor_t *x,
                                            const kaze_tensor_t *w,
                                            const kaze_tensor_t *bias,
                                            int32_t stride, int32_t pad)
{
    const kaze_tensor_t *in = as_f32(arena, x);
    const kaze_tensor_t *wt = as_f32(arena, w);
    const kaze_tensor_t *bs = bias != NULL ? as_f32(arena, bias) : NULL;
    kaze_tensor_t *out;
    int64_t shape[4];
    int64_t b, o, oh, ow, c, kh, kw;
    int64_t OH, OW;

    if (in == NULL || wt == NULL || in->rank != 4 || wt->rank != 4 || stride < 1 || pad < 0) {
        (void)kaze_trap(KAZE_ERR_SHAPE, "conv_transpose2d needs x [B,C,H,W], w [C,O,KH,KW] and valid stride/pad");
        return NULL;
    }
    if (wt->shape[0] != in->shape[1]) {
        (void)kaze_trap(KAZE_ERR_SHAPE, "conv_transpose2d input channels do not match the kernel");
        return NULL;
    }
    OH = (in->shape[2] - 1) * stride - 2 * pad + wt->shape[2];
    OW = (in->shape[3] - 1) * stride - 2 * pad + wt->shape[3];
    if (OH < 1 || OW < 1) {
        (void)kaze_trap(KAZE_ERR_SHAPE, "conv_transpose2d output is empty");
        return NULL;
    }
    shape[0] = in->shape[0];
    shape[1] = wt->shape[1];
    shape[2] = OH;
    shape[3] = OW;
    out = kaze_tensor_alloc(arena, KAZE_DTYPE_F32, 4, shape);
    if (out == NULL) {
        return NULL;
    }
    for (b = 0; b < shape[0]; b++) {
        for (o = 0; o < shape[1]; o++) {
            for (oh = 0; oh < OH; oh++) {
                for (ow = 0; ow < OW; ow++) {
                    double acc = bs != NULL ? (double)((const float *)bs->data)[o] : 0.0;
                    for (c = 0; c < in->shape[1]; c++) {
                        for (kh = 0; kh < wt->shape[2]; kh++) {
                            for (kw = 0; kw < wt->shape[3]; kw++) {
                                int64_t nh = oh + pad - kh;
                                int64_t nw = ow + pad - kw;
                                if (nh >= 0 && nw >= 0 &&
                                    nh % stride == 0 && nw % stride == 0) {
                                    int64_t ih = nh / stride;
                                    int64_t iw = nw / stride;
                                    if (ih < in->shape[2] && iw < in->shape[3]) {
                                        acc += (double)((const float *)in->data)[((b * in->shape[1] + c) * in->shape[2] + ih) * in->shape[3] + iw] *
                                               (double)((const float *)wt->data)[((c * shape[1] + o) * wt->shape[2] + kh) * wt->shape[3] + kw];
                                    }
                                }
                            }
                        }
                    }
                    ((float *)out->data)[((b * shape[1] + o) * OH + oh) * OW + ow] = (float)acc;
                }
            }
        }
    }
    return out;
}

/* ------------------------------------------------------------------------- */
/* Plan 19.12 static-AD kernels                                              */
/*                                                                           */
/* A compiler-synthesised backward pass calls these directly. They are the    */
/* forward-shaped primitives a VJP needs (a gradient is itself a tensor), so  */
/* the generated routine never records a tape node.                          */
/* ------------------------------------------------------------------------- */

kaze_tensor_t *kaze_tensor_zeros_like(kaze_arena_t *arena, const kaze_tensor_t *t)
{
    if (t == NULL) {
        (void)kaze_trap(KAZE_ERR_BADARG, "zeros_like needs a tensor");
        return NULL;
    }
    return kaze_tensor_zeros(arena, KAZE_DTYPE_F32, t->rank, t->shape);
}

kaze_tensor_t *kaze_tensor_ones_like(kaze_arena_t *arena, const kaze_tensor_t *t)
{
    if (t == NULL) {
        (void)kaze_trap(KAZE_ERR_BADARG, "ones_like needs a tensor");
        return NULL;
    }
    return kaze_tensor_ones(arena, KAZE_DTYPE_F32, t->rank, t->shape);
}

/* A gradient has the shape of the value it flows into. */
kaze_tensor_t *kaze_tensor_reshape_like(kaze_arena_t *arena,
                                        const kaze_tensor_t *t,
                                        const kaze_tensor_t *like)
{
    const kaze_tensor_t *x = as_f32(arena, t);

    if (x == NULL || like == NULL) {
        (void)kaze_trap(KAZE_ERR_BADARG, "reshape_like needs two tensors");
        return NULL;
    }
    return kaze_tensor_reshape(arena, x, like->rank, like->shape);
}

/* Sum every leading index of t, keeping the last dimension: [..., N] -> [N].
 * This is the VJP of add_bias, whose bias is broadcast over all rows. */
kaze_tensor_t *kaze_tensor_sum_rows(kaze_arena_t *arena, const kaze_tensor_t *t)
{
    const kaze_tensor_t *x = as_f32(arena, t);
    kaze_tensor_t *out;
    int64_t width, rows, r, j;
    int64_t shape[1];

    if (x == NULL) {
        return NULL;
    }
    if (x->rank < 1) {
        (void)kaze_trap(KAZE_ERR_SHAPE, "sum_rows needs at least one dimension");
        return NULL;
    }
    width = x->shape[x->rank - 1];
    rows = width == 0 ? 0 : kaze_tensor_numel(x) / width;
    shape[0] = width;
    out = kaze_tensor_alloc(arena, KAZE_DTYPE_F32, 1, shape);
    if (out == NULL) {
        return NULL;
    }
    for (j = 0; j < width; j++) {
        double acc = 0.0;
        for (r = 0; r < rows; r++) {
            acc += (double)((const float *)x->data)[r * width + j];
        }
        ((float *)out->data)[j] = (float)acc;
    }
    return out;
}

/* 1 where the element is positive, 0 elsewhere. The VJP of relu multiplies the
 * incoming gradient by this mask; it is a forward tensor, not a tape node. */
kaze_tensor_t *kaze_tensor_step_mask(kaze_arena_t *arena, const kaze_tensor_t *t)
{
    const kaze_tensor_t *x = as_f32(arena, t);
    kaze_tensor_t *out;
    int64_t n, i;

    if (x == NULL) {
        return NULL;
    }
    out = kaze_tensor_alloc(arena, KAZE_DTYPE_F32, x->rank, x->shape);
    if (out == NULL) {
        return NULL;
    }
    n = kaze_tensor_numel(x);
    for (i = 0; i < n; i++) {
        ((float *)out->data)[i] = ((const float *)x->data)[i] > 0.0f ? 1.0f : 0.0f;
    }
    return out;
}

/* im2col for conv2d: x [B, C, H, W] -> [B*OH*OW, C*KH*KW]. The tape wrapper
 * below shares this kernel so the forward values are identical in both paths. */
kaze_tensor_t *kaze_tensor_im2col(kaze_arena_t *arena, const kaze_tensor_t *x,
                                  int32_t kh, int32_t kw, int32_t stride,
                                  int32_t pad)
{
    const kaze_tensor_t *in = as_f32(arena, x);
    kaze_tensor_t *out;
    int64_t dims[2];
    int64_t B, C, H, W, OH, OW, b, c, oh, ow, i, j;

    if (in == NULL || in->rank != 4 || kh < 1 || kw < 1 || stride < 1 || pad < 0) {
        (void)kaze_trap(KAZE_ERR_SHAPE,
                        "im2col needs [B, C, H, W] and positive kernel/stride");
        return NULL;
    }
    B = in->shape[0];
    C = in->shape[1];
    H = in->shape[2];
    W = in->shape[3];
    OH = (H + 2 * pad - kh) / stride + 1;
    OW = (W + 2 * pad - kw) / stride + 1;
    if (OH < 1 || OW < 1) {
        (void)kaze_trap(KAZE_ERR_SHAPE, "im2col kernel is larger than the padded image");
        return NULL;
    }
    dims[0] = B * OH * OW;
    dims[1] = C * kh * kw;
    out = kaze_tensor_alloc(arena, KAZE_DTYPE_F32, 2, dims);
    if (out == NULL) {
        return NULL;
    }
    for (b = 0; b < B; b++) {
        for (oh = 0; oh < OH; oh++) {
            for (ow = 0; ow < OW; ow++) {
                int64_t row = (b * OH + oh) * OW + ow;
                for (c = 0; c < C; c++) {
                    for (i = 0; i < kh; i++) {
                        for (j = 0; j < kw; j++) {
                            int64_t y = oh * stride + i - pad;
                            int64_t z = ow * stride + j - pad;
                            double v = 0.0;
                            if (y >= 0 && y < H && z >= 0 && z < W) {
                                v = (double)((const float *)in->data)[((b * C + c) * H + y) * W + z];
                            }
                            ((float *)out->data)[row * dims[1] + (c * kh + i) * kw + j] = (float)v;
                        }
                    }
                }
            }
        }
    }
    return out;
}

/* The scatter half of im2col: accumulate every patch position back into an
 * image shaped like `like`. Overlapping windows add, which is exactly the VJP. */
kaze_tensor_t *kaze_tensor_col2im(kaze_arena_t *arena,
                                  const kaze_tensor_t *cols,
                                  const kaze_tensor_t *like,
                                  int32_t kh, int32_t kw, int32_t stride,
                                  int32_t pad)
{
    const kaze_tensor_t *g = as_f32(arena, cols);
    kaze_tensor_t *out;
    int64_t B, C, H, W, OH, OW, b, c, oh, ow, i, j;

    if (g == NULL || like == NULL || like->rank != 4 || kh < 1 || kw < 1 ||
        stride < 1 || pad < 0) {
        (void)kaze_trap(KAZE_ERR_SHAPE,
                        "col2im needs [B*OH*OW, C*KH*KW], an image-like and valid stride/pad");
        return NULL;
    }
    B = like->shape[0];
    C = like->shape[1];
    H = like->shape[2];
    W = like->shape[3];
    OH = (H + 2 * pad - kh) / stride + 1;
    OW = (W + 2 * pad - kw) / stride + 1;
    if (OH < 1 || OW < 1 || g->rank != 2 ||
        g->shape[0] != B * OH * OW || g->shape[1] != C * kh * kw) {
        (void)kaze_trap(KAZE_ERR_SHAPE, "col2im gradient shape does not match the image");
        return NULL;
    }
    out = kaze_tensor_zeros(arena, KAZE_DTYPE_F32, 4, like->shape);
    if (out == NULL) {
        return NULL;
    }
    for (b = 0; b < B; b++) {
        for (oh = 0; oh < OH; oh++) {
            for (ow = 0; ow < OW; ow++) {
                int64_t row = (b * OH + oh) * OW + ow;
                for (c = 0; c < C; c++) {
                    for (i = 0; i < kh; i++) {
                        for (j = 0; j < kw; j++) {
                            int64_t y = oh * stride + i - pad;
                            int64_t z = ow * stride + j - pad;
                            if (y < 0 || y >= H || z < 0 || z >= W) {
                                continue;
                            }
                            ((float *)out->data)[((b * C + c) * H + y) * W + z] +=
                                ((const float *)g->data)[row * g->shape[1] +
                                                         (c * kh + i) * kw + j];
                        }
                    }
                }
            }
        }
    }
    return out;
}
