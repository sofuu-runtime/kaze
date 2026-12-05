/* kaze_autograd.c — reverse-mode automatic differentiation + AdamW (Phase 12).
 *
 * The tape is a flat array of nodes in forward order. Every value that takes
 * part in a backward pass is a node: parameters are leaves, every taped op
 * appends one node holding its output and the inputs it owns. backward() walks
 * the array in reverse and accumulates a gradient tensor on each node. All
 * allocations come from the tape's arena, so a training loop is one arena reset
 * per step and never touches malloc.
 *
 * This is the runtime substrate; the compiler-side symbolic differentiation
 * (static backward synthesis from a forward routine) layers on top of the same
 * op set.
 */
#include "kaze_tensor.h"
#include "kaze_quant.h"
#include "kaze_gpu.h"

#include <math.h>
#include <string.h>

/* Plan 19 training globals.  kaze_train.h declares them extern so that a
 * module unit and the program unit share one parameter arena and one RNG
 * stream; the definitions live here because this TU is always linked whenever
 * the tensor runtime is. */
kaze_arena_t kz_param_arena;
int kz_param_arena_ready;
uint64_t kz_pcg_state;
uint64_t kz_pcg_inc;

typedef struct kaze_tape_node_t {
    kaze_tape_op_t op;
    kaze_tensor_t *out;
    kaze_tensor_t *grad;
    const kaze_tensor_t *a;
    const kaze_tensor_t *b;
    const kaze_tensor_t *c;
    float eps;
    /* Plan 19.8: clamp bounds and a 64-bit rope position. */
    float lo;
    float hi;
    int64_t off;
    int32_t target;
    int32_t i0;
    int32_t i1;
    int32_t i2;
    int32_t i3;
} kaze_tape_node_t;

struct kaze_tape_t {
    kaze_arena_t *arena;    /* arena the nodes and gradients come from */
    kaze_arena_t *owns;     /* non-NULL when this tape owns that arena */
    kaze_tape_node_t *nodes;
    size_t count;
    size_t cap;
};

static void tape_fail(const char *msg)
{
    (void)kaze_trap(KAZE_ERR_BADARG, msg);
}

kaze_tape_t *kaze_tape_new(kaze_arena_t *arena)
{
    kaze_tape_t *t;

    if (arena == NULL) {
        tape_fail("kaze_tape_new needs an arena");
        return NULL;
    }
    t = (kaze_tape_t *)kmalloc(arena, sizeof(kaze_tape_t));
    if (t == NULL) {
        (void)kaze_trap(KAZE_ERR_OOM, "tape header did not fit the arena");
        return NULL;
    }
    t->arena = arena;
    t->owns = NULL;
    t->cap = 128;
    t->count = 0;
    t->nodes = (kaze_tape_node_t *)kmalloc(arena, t->cap * sizeof(kaze_tape_node_t));
    if (t->nodes == NULL) {
        (void)kaze_trap(KAZE_ERR_OOM, "tape node array did not fit the arena");
        return NULL;
    }
    return t;
}

void kaze_tape_clear(kaze_tape_t *tape)
{
    if (tape != NULL) {
        tape->count = 0;
    }
}

/* A tape that owns a private arena. The header lives on the C heap and the
 * nodes on an arena of its own, so resetting the caller's step arena between
 * mini-batches (tensor_step) cannot invalidate either one. */
kaze_tape_t *kaze_tape_new_owned(void)
{
    kaze_arena_t *own;
    kaze_tape_t *t;

    own = (kaze_arena_t *)malloc(sizeof *own);
    if (own == NULL) {
        (void)kaze_trap(KAZE_ERR_OOM, "tape arena header did not allocate");
        return NULL;
    }
    if (!kaze_arena_init_heap(own, (size_t)1 * 1024 * 1024)) {
        free(own);
        return NULL;
    }
    t = (kaze_tape_t *)malloc(sizeof *t);
    if (t == NULL) {
        kaze_arena_free(own);
        free(own);
        (void)kaze_trap(KAZE_ERR_OOM, "tape header did not allocate");
        return NULL;
    }
    t->arena = own;
    t->owns = own;
    t->cap = 128;
    t->count = 0;
    t->nodes = (kaze_tape_node_t *)kmalloc(own, t->cap * sizeof(kaze_tape_node_t));
    if (t->nodes == NULL) {
        free(t);
        kaze_arena_free(own);
        free(own);
        (void)kaze_trap(KAZE_ERR_OOM, "tape node array did not fit its arena");
        return NULL;
    }
    return t;
}

/* Rewind an owned tape for the next step: every node and gradient dies, the
 * tape itself stays usable. A borrowed tape (kaze_tape_new) only rewinds its
 * counter, because its arena belongs to the caller. */
void kaze_tape_reset(kaze_tape_t *tape)
{
    if (tape == NULL) {
        return;
    }
    tape->count = 0;
    if (tape->owns == NULL) {
        return;
    }
    kaze_arena_reset(tape->owns);
    tape->cap = 128;
    tape->nodes = (kaze_tape_node_t *)kmalloc(tape->owns,
                                              tape->cap * sizeof(kaze_tape_node_t));
    if (tape->nodes == NULL) {
        /* The pointer and the capacity die together: a NULL table with cap 128
         * would let the next push write through it. */
        tape->cap = 0;
        (void)kaze_trap(KAZE_ERR_OOM, "tape reset did not fit its arena");
    }
}

static kaze_tape_node_t *tape_push(kaze_tape_t *tape, kaze_tape_op_t op)
{
    kaze_tape_node_t *n;

    if (tape->count == tape->cap) {
        size_t next_cap = tape->cap == 0 ? 8 : tape->cap * 2;
        kaze_tape_node_t *next = (kaze_tape_node_t *)kmalloc(
            tape->arena, next_cap * sizeof(kaze_tape_node_t));
        if (next == NULL) {
            (void)kaze_trap(KAZE_ERR_OOM, "tape growth did not fit the arena");
            return NULL;
        }
        memcpy(next, tape->nodes, tape->count * sizeof(kaze_tape_node_t));
        tape->nodes = next;
        tape->cap = next_cap;
    }
    n = &tape->nodes[tape->count++];
    memset(n, 0, sizeof *n);
    n->op = op;
    return n;
}

static kaze_tape_node_t *tape_find(kaze_tape_t *tape, const kaze_tensor_t *t)
{
    size_t i;

    for (i = tape->count; i > 0; i--) {
        if (tape->nodes[i - 1].out == t) {
            return &tape->nodes[i - 1];
        }
    }
    return NULL;
}

kaze_tensor_t *kaze_tape_leaf(kaze_tape_t *tape, kaze_arena_t *arena,
                              int32_t rank, const int64_t *shape)
{
    kaze_tensor_t *t;
    kaze_tape_node_t *n;

    if (tape == NULL || arena == NULL) {
        tape_fail("kaze_tape_leaf needs a tape and an arena");
        return NULL;
    }
    t = kaze_tensor_alloc(arena, KAZE_DTYPE_F32, rank, shape);
    if (t == NULL) {
        return NULL;
    }
    n = tape_push(tape, KAZE_TAPE_LEAF);
    if (n == NULL) {
        return NULL;
    }
    n->out = t;
    return t;
}

kaze_tensor_t *kaze_tape_watch(kaze_tape_t *tape, kaze_tensor_t *t)
{
    kaze_tape_node_t *n;

    if (tape == NULL || t == NULL) {
        tape_fail("kaze_tape_watch needs a tape and a tensor");
        return NULL;
    }
    n = tape_push(tape, KAZE_TAPE_LEAF);
    if (n == NULL) {
        return NULL;
    }
    n->out = t;
    return t;
}

static kaze_tensor_t *node_grad(kaze_tape_t *tape, kaze_tape_node_t *n)
{
    if (n->grad == NULL) {
        n->grad = kaze_tensor_zeros(tape->arena, KAZE_DTYPE_F32, n->out->rank,
                                    n->out->shape);
    }
    return n->grad;
}

/* Gradient accumulation with scalar broadcast: a scalar target receives the sum
 * of a larger delta, an equal shape adds elementwise. */
static void grad_accumulate(kaze_tape_t *tape, kaze_tape_node_t *n,
                            const kaze_tensor_t *delta)
{
    kaze_tensor_t *g;
    int64_t ng, nd, i;

    if (n == NULL || delta == NULL) {
        return;
    }
    g = node_grad(tape, n);
    if (g == NULL) {
        return;
    }
    ng = kaze_tensor_numel(g);
    nd = kaze_tensor_numel(delta);
    if (ng == nd) {
        for (i = 0; i < ng; i++) {
            kaze_tensor_set(g, i, kaze_tensor_get(g, i) + kaze_tensor_get(delta, i));
        }
        return;
    }
    if (ng == 1) {
        kaze_float_t sum = 0.0f;
        for (i = 0; i < nd; i++) {
            sum += kaze_tensor_get(delta, i);
        }
        kaze_tensor_set(g, 0, kaze_tensor_get(g, 0) + sum);
        return;
    }
    tape_fail("gradient shape does not match its tensor");
}

static bool same_shape(const kaze_tensor_t *a, const kaze_tensor_t *b)
{
    return kaze_tensor_same_shape(a, b);
}

/* Broadcast elementwise product helpers used by MUL/ADD gradients. */
static kaze_tensor_t *elem_mul_broadcast(kaze_arena_t *arena, const kaze_tensor_t *a,
                                         const kaze_tensor_t *b)
{
    return kaze_tensor_mul(arena, a, b);
}

/* ------------------------------------------------------------------------- */
/* Forward ops                                                                */
/* ------------------------------------------------------------------------- */

static kaze_tensor_t *tape_binary(kaze_tape_t *tape, kaze_arena_t *arena,
                                  kaze_tape_op_t op, const kaze_tensor_t *a,
                                  const kaze_tensor_t *b,
                                  kaze_tensor_t *(*forward)(kaze_arena_t *,
                                                            const kaze_tensor_t *,
                                                            const kaze_tensor_t *))
{
    kaze_tensor_t *out;
    kaze_tape_node_t *n;

    if (tape == NULL || arena == NULL || a == NULL || b == NULL) {
        tape_fail("a taped binary op needs a tape, an arena and two tensors");
        return NULL;
    }
    /* Inputs need not all be on the tape: a constant may feed an op. Backward
     * simply skips accumulating into a value that has no node. */
    out = forward(arena, a, b);
    if (out == NULL) {
        return NULL;
    }
    n = tape_push(tape, op);
    if (n == NULL) {
        return NULL;
    }
    n->out = out;
    n->a = a;
    n->b = b;
    return out;
}

kaze_tensor_t *kaze_tape_add(kaze_tape_t *tape, kaze_arena_t *arena,
                             const kaze_tensor_t *a, const kaze_tensor_t *b)
{
    return tape_binary(tape, arena, KAZE_TAPE_ADD, a, b, kaze_tensor_add);
}

kaze_tensor_t *kaze_tape_sub(kaze_tape_t *tape, kaze_arena_t *arena,
                             const kaze_tensor_t *a, const kaze_tensor_t *b)
{
    return tape_binary(tape, arena, KAZE_TAPE_SUB, a, b, kaze_tensor_sub);
}

kaze_tensor_t *kaze_tape_mul(kaze_tape_t *tape, kaze_arena_t *arena,
                             const kaze_tensor_t *a, const kaze_tensor_t *b)
{
    return tape_binary(tape, arena, KAZE_TAPE_MUL, a, b, kaze_tensor_mul);
}

kaze_tensor_t *kaze_tape_matmul_frozen(kaze_tape_t *tape, kaze_arena_t *arena,
                                       const kaze_tensor_t *x, const kaze_tensor_t *w)
{
    kaze_tensor_t *out;
    kaze_tape_node_t *n;
    int64_t rows, depth, outs, i, j;
    const kaze_tensor_t *xd;

    if (tape == NULL || arena == NULL || x == NULL || w == NULL ||
        x->rank < 1 || w->rank != 2) {
        tape_fail("kaze_tape_matmul_frozen needs a tape, an arena, x and a rank-2 W");
        return NULL;
    }
    depth = w->shape[1];
    outs = w->shape[0];
    if (x->shape[x->rank - 1] != depth) {
        tape_fail("kaze_tape_matmul_frozen inner dimensions do not match");
        return NULL;
    }
    rows = depth == 0 ? 0 : kaze_tensor_numel(x) / depth;
    {
        int64_t dims[2];
        dims[0] = rows;
        dims[1] = outs;
        out = kaze_tensor_alloc(arena, KAZE_DTYPE_F32, 2, dims);
    }
    if (out == NULL) {
        return NULL;
    }
    xd = (x->dtype == KAZE_DTYPE_F32) ? x : kaze_quant_dequant(arena, x);
    if (xd == NULL) {
        return NULL;
    }
    for (i = 0; i < rows; i++) {
        const float *xrow = (const float *)xd->data + i * depth;
        for (j = 0; j < outs; j++) {
            double v = (w->dtype == KAZE_DTYPE_F32)
                ? 0.0
                : (double)kaze_quant_row_dot(w, j, xrow, depth);
            if (w->dtype == KAZE_DTYPE_F32) {
                const float *wrow = (const float *)w->data + j * depth;
                int64_t d2;
                for (d2 = 0; d2 < depth; d2++) {
                    v += (double)xrow[d2] * (double)wrow[d2];
                }
            }
            kaze_tensor_set(out, i * outs + j, (kaze_float_t)v);
        }
    }
    n = tape_push(tape, KAZE_TAPE_MATMUL_FROZEN);
    if (n == NULL) {
        return NULL;
    }
    n->out = out;
    n->a = x;
    n->b = w;
    return out;
}

kaze_tensor_t *kaze_tape_matmul(kaze_tape_t *tape, kaze_arena_t *arena,
                                const kaze_tensor_t *a, const kaze_tensor_t *b)
{
    return tape_binary(tape, arena, KAZE_TAPE_MATMUL, a, b, kaze_tensor_matmul);
}

kaze_tensor_t *kaze_tape_add_bias(kaze_tape_t *tape, kaze_arena_t *arena,
                                  const kaze_tensor_t *x, const kaze_tensor_t *bias)
{
    kaze_tensor_t *out;
    kaze_tape_node_t *n;

    if (tape == NULL || arena == NULL || x == NULL || bias == NULL) {
        tape_fail("kaze_tape_add_bias needs a tape, an arena, x and bias");
        return NULL;
    }

    out = kaze_tensor_add_bias(arena, x, bias);
    if (out == NULL) {
        return NULL;
    }
    n = tape_push(tape, KAZE_TAPE_ADD_BIAS);
    if (n == NULL) {
        return NULL;
    }
    n->out = out;
    n->a = x;
    n->b = bias;
    return out;
}

static kaze_tensor_t *tape_unary(kaze_tape_t *tape, kaze_arena_t *arena,
                                 kaze_tape_op_t op, const kaze_tensor_t *x,
                                 kaze_tensor_t *(*forward)(kaze_arena_t *,
                                                           const kaze_tensor_t *))
{
    kaze_tensor_t *out;
    kaze_tape_node_t *n;

    if (tape == NULL || arena == NULL || x == NULL) {
        tape_fail("a taped unary op needs a tape, an arena and a tensor");
        return NULL;
    }
    out = forward(arena, x);
    if (out == NULL) {
        return NULL;
    }
    n = tape_push(tape, op);
    if (n == NULL) {
        return NULL;
    }
    n->out = out;
    n->a = x;
    return out;
}

kaze_tensor_t *kaze_tape_relu(kaze_tape_t *tape, kaze_arena_t *arena,
                              const kaze_tensor_t *x)
{
    return tape_unary(tape, arena, KAZE_TAPE_RELU, x, kaze_tensor_relu);
}

kaze_tensor_t *kaze_tape_silu(kaze_tape_t *tape, kaze_arena_t *arena,
                              const kaze_tensor_t *x)
{
    return tape_unary(tape, arena, KAZE_TAPE_SILU, x, kaze_tensor_silu);
}

kaze_tensor_t *kaze_tape_gelu(kaze_tape_t *tape, kaze_arena_t *arena,
                              const kaze_tensor_t *x)
{
    return tape_unary(tape, arena, KAZE_TAPE_GELU, x, kaze_tensor_gelu);
}

kaze_tensor_t *kaze_tape_softmax(kaze_tape_t *tape, kaze_arena_t *arena,
                                 const kaze_tensor_t *x)
{
    return tape_unary(tape, arena, KAZE_TAPE_SOFTMAX, x, kaze_tensor_softmax);
}

kaze_tensor_t *kaze_tape_rms_norm(kaze_tape_t *tape, kaze_arena_t *arena,
                                  const kaze_tensor_t *x,
                                  const kaze_tensor_t *weight, float eps)
{
    kaze_tensor_t *out;
    kaze_tape_node_t *n;

    if (tape == NULL || arena == NULL || x == NULL || weight == NULL) {
        tape_fail("kaze_tape_rms_norm needs a tape, an arena, x and weight");
        return NULL;
    }
    out = kaze_tensor_rms_norm(arena, x, weight, eps);
    if (out == NULL) {
        return NULL;
    }
    n = tape_push(tape, KAZE_TAPE_RMS_NORM);
    if (n == NULL) {
        return NULL;
    }
    n->out = out;
    n->a = x;
    n->b = weight;
    n->eps = eps;
    return out;
}

kaze_tensor_t *kaze_tape_layer_norm(kaze_tape_t *tape, kaze_arena_t *arena,
                                    const kaze_tensor_t *x,
                                    const kaze_tensor_t *weight,
                                    const kaze_tensor_t *bias, float eps)
{
    kaze_tensor_t *out;
    kaze_tape_node_t *n;

    if (tape == NULL || arena == NULL || x == NULL || weight == NULL) {
        tape_fail("kaze_tape_layer_norm needs a tape, an arena, x and weight");
        return NULL;
    }
    out = kaze_tensor_layer_norm(arena, x, weight, bias, eps);
    if (out == NULL) {
        return NULL;
    }
    n = tape_push(tape, KAZE_TAPE_LAYER_NORM);
    if (n == NULL) {
        return NULL;
    }
    n->out = out;
    n->a = x;
    n->b = weight;
    n->c = bias;
    n->eps = eps;
    return out;
}

kaze_tensor_t *kaze_tape_mse(kaze_tape_t *tape, kaze_arena_t *arena,
                             const kaze_tensor_t *pred, const kaze_tensor_t *target)
{
    kaze_tensor_t *out;
    kaze_tape_node_t *n;
    int64_t shape[1] = { 1 };
    int64_t i, count;
    double acc = 0.0;

    if (tape == NULL || arena == NULL || pred == NULL || target == NULL ||
        !same_shape(pred, target)) {
        tape_fail("kaze_tape_mse needs matching prediction and target tensors");
        return NULL;
    }
    count = kaze_tensor_numel(pred);
    for (i = 0; i < count; i++) {
        double d = (double)kaze_tensor_get(pred, i) - (double)kaze_tensor_get(target, i);
        acc += d * d;
    }
    out = kaze_tensor_zeros(arena, KAZE_DTYPE_F32, 1, shape);
    if (out == NULL) {
        return NULL;
    }
    kaze_tensor_set(out, 0, (kaze_float_t)(acc / (double)count));
    n = tape_push(tape, KAZE_TAPE_MSE_LOSS);
    if (n == NULL) {
        return NULL;
    }
    n->out = out;
    n->a = pred;
    n->b = target;
    return out;
}

kaze_tensor_t *kaze_tape_cross_entropy(kaze_tape_t *tape, kaze_arena_t *arena,
                                       const kaze_tensor_t *logits, int32_t target_class)
{
    kaze_tensor_t *out;
    kaze_tape_node_t *n;
    int64_t shape[1] = { 1 };
    int64_t width, j;
    double maxv = -HUGE_VAL, sum = 0.0;
    const kaze_tensor_t *x;

    if (tape == NULL || arena == NULL || logits == NULL || logits->rank < 1) {
        tape_fail("kaze_tape_cross_entropy needs a tape, an arena and logits");
        return NULL;
    }
    width = logits->shape[logits->rank - 1];
    if (target_class < 0 || target_class >= width) {
        tape_fail("cross_entropy target class is outside the logits width");
        return NULL;
    }
    x = logits;
    for (j = 0; j < width; j++) {
        double v = (double)kaze_tensor_get(x, j);
        if (v > maxv) {
            maxv = v;
        }
    }
    for (j = 0; j < width; j++) {
        sum += exp((double)kaze_tensor_get(x, j) - maxv);
    }
    if (!(sum > 0.0) || !isfinite(sum)) {
        (void)kaze_trap(KAZE_ERR_MATH, "cross_entropy normalizer is not finite");
        return NULL;
    }
    out = kaze_tensor_zeros(arena, KAZE_DTYPE_F32, 1, shape);
    if (out == NULL) {
        return NULL;
    }
    kaze_tensor_set(out, 0, (kaze_float_t)(-(double)kaze_tensor_get(x, target_class) + maxv + log(sum)));
    n = tape_push(tape, KAZE_TAPE_CROSS_ENTROPY);
    if (n == NULL) {
        return NULL;
    }
    n->out = out;
    n->a = logits;
    n->target = target_class;
    return out;
}

/* Mean cross-entropy over a batch: [B, V] logits with [B] targets, or
 * [B, S, V] logits with [B, S] targets. ignore_index (< 0 disables) skips a
 * position and keeps it out of the mean, as PyTorch's default does. */
kaze_tensor_t *kaze_tape_cross_entropy_batch(kaze_tape_t *tape, kaze_arena_t *arena,
                                             const kaze_tensor_t *logits,
                                             const kaze_tensor_t *targets,
                                             int32_t ignore_index)
{
    kaze_tensor_t *out;
    kaze_tape_node_t *n;
    int64_t shape[1] = { 1 };
    int64_t width, rows, r, j, valid = 0;
    double total = 0.0;

    if (tape == NULL || arena == NULL || logits == NULL || targets == NULL ||
        logits->rank < 2) {
        tape_fail("kaze_tape_cross_entropy_batch needs a tape, an arena, [B, V] logits and [B] targets");
        return NULL;
    }
    width = logits->shape[logits->rank - 1];
    if (width <= 0) {
        tape_fail("cross_entropy_batch logits have an empty vocabulary axis");
        return NULL;
    }
    rows = kaze_tensor_numel(logits) / width;
    if (kaze_tensor_numel(targets) != rows) {
        tape_fail("cross_entropy_batch needs one target id per logits row");
        return NULL;
    }
    for (r = 0; r < rows; r++) {
        int64_t t = (int64_t)kaze_tensor_get(targets, r);
        double maxv = -HUGE_VAL, sum = 0.0;

        /* Honour both idioms: a negative sentinel (-1 = "none", -100 =
         * padding) and a non-negative class id.  The previous `>= 0` guard
         * turned a -100 padding request into a target-id trap. */
        if (t == (int64_t)ignore_index) {
            continue;
        }
        if (t < 0 || t >= width) {
            (void)kaze_trap(KAZE_ERR_BADARG, "cross_entropy_batch target id is outside the logits width");
            return NULL;
        }
        for (j = 0; j < width; j++) {
            double v = (double)kaze_tensor_get(logits, r * width + j);
            if (v > maxv) {
                maxv = v;
            }
        }
        for (j = 0; j < width; j++) {
            sum += exp((double)kaze_tensor_get(logits, r * width + j) - maxv);
        }
        if (!(sum > 0.0) || !isfinite(sum)) {
            (void)kaze_trap(KAZE_ERR_MATH, "cross_entropy_batch normalizer is not finite");
            return NULL;
        }
        total += -(double)kaze_tensor_get(logits, r * width + t) + maxv + log(sum);
        valid++;
    }
    if (valid == 0) {
        tape_fail("cross_entropy_batch had no valid target position");
        return NULL;
    }
    out = kaze_tensor_zeros(arena, KAZE_DTYPE_F32, 1, shape);
    if (out == NULL) {
        return NULL;
    }
    kaze_tensor_set(out, 0, (kaze_float_t)(total / (double)valid));
    n = tape_push(tape, KAZE_TAPE_CROSS_ENTROPY_BATCH);
    if (n == NULL) {
        return NULL;
    }
    n->out = out;
    n->a = logits;
    n->b = targets;
    n->target = ignore_index;
    return out;
}

/* --- Plan 19 Pillar 2: structural, sequence, regularisation, vision ------- */

kaze_tensor_t *kaze_tape_transpose(kaze_tape_t *tape, kaze_arena_t *arena,
                                   const kaze_tensor_t *x, int32_t d0, int32_t d1)
{
    kaze_tensor_t *out;
    kaze_tape_node_t *n;

    if (tape == NULL || arena == NULL || x == NULL || x->rank < 2) {
        tape_fail("kaze_tape_transpose needs a tape, an arena and a rank >= 2 tensor");
        return NULL;
    }
    if (d0 < 0 || d1 < 0 || d0 >= x->rank || d1 >= x->rank) {
        tape_fail("kaze_tape_transpose dimension is outside the tensor rank");
        return NULL;
    }
    out = kaze_tensor_transpose(arena, x, d0, d1);
    if (out == NULL) {
        return NULL;
    }
    n = tape_push(tape, KAZE_TAPE_TRANSPOSE);
    if (n == NULL) {
        return NULL;
    }
    n->out = out;
    n->a = x;
    n->i0 = d0;
    n->i1 = d1;
    return out;
}

kaze_tensor_t *kaze_tape_reshape(kaze_tape_t *tape, kaze_arena_t *arena,
                                 const kaze_tensor_t *x, int32_t rank,
                                 const int64_t *shape)
{
    kaze_tensor_t *out;
    kaze_tape_node_t *n;
    int64_t total = 1;
    int32_t i;

    if (tape == NULL || arena == NULL || x == NULL || shape == NULL ||
        rank < 1 || rank > KAZE_TENSOR_MAX_DIMS) {
        tape_fail("kaze_tape_reshape needs a tape, an arena, a tensor and a shape");
        return NULL;
    }
    for (i = 0; i < rank; i++) {
        total *= shape[i];
    }
    if (total != kaze_tensor_numel(x)) {
        tape_fail("kaze_tape_reshape cannot change the element count");
        return NULL;
    }
    out = kaze_tensor_reshape(arena, x, rank, shape);
    if (out == NULL) {
        return NULL;
    }
    n = tape_push(tape, KAZE_TAPE_RESHAPE);
    if (n == NULL) {
        return NULL;
    }
    n->out = out;
    n->a = x;
    return out;
}

kaze_tensor_t *kaze_tape_slice(kaze_tape_t *tape, kaze_arena_t *arena,
                               const kaze_tensor_t *x, int64_t start, int64_t len)
{
    kaze_tensor_t *out;
    kaze_tape_node_t *n;
    int64_t dims[KAZE_TENSOR_MAX_DIMS];
    int64_t row, rows;
    int32_t i;

    if (tape == NULL || arena == NULL || x == NULL || x->rank < 1) {
        tape_fail("kaze_tape_slice needs a tape, an arena and a tensor");
        return NULL;
    }
    if (start < 0 || len < 1 || start + len > x->shape[0]) {
        tape_fail("kaze_tape_slice range is outside the first axis");
        return NULL;
    }
    for (i = 0; i < x->rank; i++) {
        dims[i] = x->shape[i];
    }
    dims[0] = len;
    out = kaze_tensor_alloc(arena, KAZE_DTYPE_F32, x->rank, dims);
    if (out == NULL) {
        return NULL;
    }
    rows = x->shape[0];
    row = rows == 0 ? 0 : kaze_tensor_numel(x) / rows;
    memcpy(out->data, (const float *)x->data + start * row,
           (size_t)(len * row) * sizeof(float));
    n = tape_push(tape, KAZE_TAPE_SLICE);
    if (n == NULL) {
        return NULL;
    }
    n->out = out;
    n->a = x;
    n->target = (int32_t)start;
    return out;
}

kaze_tensor_t *kaze_tape_concat(kaze_tape_t *tape, kaze_arena_t *arena,
                                const kaze_tensor_t *a, const kaze_tensor_t *b)
{
    kaze_tensor_t *out;
    kaze_tape_node_t *n;
    int64_t dims[KAZE_TENSOR_MAX_DIMS];
    int64_t rows, wa, wb, r, j;
    int32_t i;

    if (tape == NULL || arena == NULL || a == NULL || b == NULL || a->rank != b->rank) {
        tape_fail("kaze_tape_concat needs two tensors of equal rank");
        return NULL;
    }
    for (i = 0; i < a->rank - 1; i++) {
        if (a->shape[i] != b->shape[i]) {
            tape_fail("kaze_tape_concat needs equal shapes except the last axis");
            return NULL;
        }
        dims[i] = a->shape[i];
    }
    wa = a->shape[a->rank - 1];
    wb = b->shape[b->rank - 1];
    dims[a->rank - 1] = wa + wb;
    out = kaze_tensor_alloc(arena, KAZE_DTYPE_F32, a->rank, dims);
    if (out == NULL) {
        return NULL;
    }
    rows = kaze_tensor_numel(a) / wa;
    for (r = 0; r < rows; r++) {
        for (j = 0; j < wa; j++) {
            kaze_tensor_set(out, r * (wa + wb) + j, kaze_tensor_get(a, r * wa + j));
        }
        for (j = 0; j < wb; j++) {
            kaze_tensor_set(out, r * (wa + wb) + wa + j, kaze_tensor_get(b, r * wb + j));
        }
    }
    n = tape_push(tape, KAZE_TAPE_CONCAT);
    if (n == NULL) {
        return NULL;
    }
    n->out = out;
    n->a = a;
    n->b = b;
    return out;
}

kaze_tensor_t *kaze_tape_sum(kaze_tape_t *tape, kaze_arena_t *arena,
                             const kaze_tensor_t *x)
{
    kaze_tensor_t *out;
    kaze_tape_node_t *n;
    int64_t shape[1] = { 1 };
    double total = 0.0;
    int64_t i, cnt;

    if (tape == NULL || arena == NULL || x == NULL) {
        tape_fail("kaze_tape_sum needs a tape, an arena and a tensor");
        return NULL;
    }
    cnt = kaze_tensor_numel(x);
    for (i = 0; i < cnt; i++) {
        total += (double)kaze_tensor_get(x, i);
    }
    out = kaze_tensor_zeros(arena, KAZE_DTYPE_F32, 1, shape);
    if (out == NULL) {
        return NULL;
    }
    kaze_tensor_set(out, 0, (kaze_float_t)total);
    n = tape_push(tape, KAZE_TAPE_SUM);
    if (n == NULL) {
        return NULL;
    }
    n->out = out;
    n->a = x;
    return out;
}

kaze_tensor_t *kaze_tape_mean(kaze_tape_t *tape, kaze_arena_t *arena,
                              const kaze_tensor_t *x)
{
    kaze_tensor_t *out = kaze_tape_sum(tape, arena, x);
    int64_t cnt;
    if (out == NULL) {
        return NULL;
    }
    cnt = kaze_tensor_numel(x);
    if (cnt < 1) {
        return NULL;
    }
    tape->nodes[tape->count - 1].op = KAZE_TAPE_MEAN;
    kaze_tensor_set(out, 0, (kaze_float_t)((double)kaze_tensor_get(out, 0) / (double)cnt));
    return out;
}

kaze_tensor_t *kaze_tape_scale(kaze_tape_t *tape, kaze_arena_t *arena,
                               const kaze_tensor_t *x, float s)
{
    kaze_tensor_t *out;
    kaze_tape_node_t *n;
    int64_t i, cnt;

    if (tape == NULL || arena == NULL || x == NULL) {
        tape_fail("kaze_tape_scale needs a tape, an arena and a tensor");
        return NULL;
    }
    out = kaze_tensor_alloc(arena, KAZE_DTYPE_F32, x->rank, x->shape);
    if (out == NULL) {
        return NULL;
    }
    cnt = kaze_tensor_numel(x);
    for (i = 0; i < cnt; i++) {
        kaze_tensor_set(out, i, (kaze_float_t)((double)kaze_tensor_get(x, i) * (double)s));
    }
    n = tape_push(tape, KAZE_TAPE_SCALE);
    if (n == NULL) {
        return NULL;
    }
    n->out = out;
    n->a = x;
    n->eps = s;
    return out;
}

kaze_tensor_t *kaze_tape_embedding(kaze_tape_t *tape, kaze_arena_t *arena,
                                   const kaze_tensor_t *table,
                                   const kaze_tensor_t *ids)
{
    kaze_tensor_t *out;
    kaze_tape_node_t *n;
    int64_t dims[KAZE_TENSOR_MAX_DIMS];
    int64_t vocab, width, rows, r, j;

    if (tape == NULL || arena == NULL || table == NULL || ids == NULL ||
        table->rank < 2 || ids->rank < 1 || ids->rank + 1 > KAZE_TENSOR_MAX_DIMS) {
        tape_fail("kaze_tape_embedding needs a [V, D] table and an index tensor");
        return NULL;
    }
    vocab = table->shape[0];
    width = table->shape[1];
    for (r = 0; r < ids->rank; r++) {
        dims[r] = ids->shape[r];
    }
    dims[ids->rank] = width;
    out = kaze_tensor_alloc(arena, KAZE_DTYPE_F32, ids->rank + 1, dims);
    if (out == NULL) {
        return NULL;
    }
    rows = kaze_tensor_numel(ids);
    for (r = 0; r < rows; r++) {
        int64_t id = (int64_t)kaze_tensor_get(ids, r);
        if (id < 0 || id >= vocab) {
            (void)kaze_trap(KAZE_ERR_BADARG, "kaze_tape_embedding index is outside the table");
            return NULL;
        }
        for (j = 0; j < width; j++) {
            kaze_tensor_set(out, r * width + j, kaze_tensor_get(table, id * width + j));
        }
    }
    n = tape_push(tape, KAZE_TAPE_EMBEDDING);
    if (n == NULL) {
        return NULL;
    }
    n->out = out;
    n->a = table;
    n->b = ids;
    return out;
}

kaze_tensor_t *kaze_tape_dropout(kaze_tape_t *tape, kaze_arena_t *arena,
                                 const kaze_tensor_t *x, float p,
                                 int32_t training, uint64_t seed)
{
    kaze_tensor_t *out, *mask;
    kaze_tape_node_t *n;
    int64_t i, cnt;
    double keep, scale;

    if (tape == NULL || arena == NULL || x == NULL) {
        tape_fail("kaze_tape_dropout needs a tape, an arena and a tensor");
        return NULL;
    }
    if (!(p >= 0.0f && p < 1.0f)) {
        tape_fail("kaze_tape_dropout probability must be in [0, 1)");
        return NULL;
    }
    out = kaze_tensor_alloc(arena, KAZE_DTYPE_F32, x->rank, x->shape);
    mask = kaze_tensor_alloc(arena, KAZE_DTYPE_F32, x->rank, x->shape);
    if (out == NULL || mask == NULL) {
        return NULL;
    }
    keep = 1.0 - (double)p;
    scale = 1.0 / keep;
    cnt = kaze_tensor_numel(x);
    if (training == 0 || p == 0.0f) {
        for (i = 0; i < cnt; i++) {
            kaze_tensor_set(out, i, kaze_tensor_get(x, i));
            kaze_tensor_set(mask, i, (kaze_float_t)1.0);
        }
    } else {
        uint64_t state = seed * 6364136223846793005ULL + 1442695040888963407ULL;
        for (i = 0; i < cnt; i++) {
            double u;
            state = state * 6364136223846793005ULL + 1442695040888963407ULL;
            u = (double)(state >> 11) / 9007199254740992.0;
            if (u < keep) {
                kaze_tensor_set(mask, i, (kaze_float_t)scale);
                kaze_tensor_set(out, i, (kaze_float_t)((double)kaze_tensor_get(x, i) * scale));
            } else {
                kaze_tensor_set(mask, i, (kaze_float_t)0.0);
                kaze_tensor_set(out, i, (kaze_float_t)0.0);
            }
        }
    }
    n = tape_push(tape, KAZE_TAPE_DROPOUT);
    if (n == NULL) {
        return NULL;
    }
    n->out = out;
    n->a = x;
    n->c = mask;
    return out;
}

kaze_tensor_t *kaze_tape_batch_norm(kaze_tape_t *tape, kaze_arena_t *arena,
                                    const kaze_tensor_t *x,
                                    const kaze_tensor_t *gamma,
                                    const kaze_tensor_t *beta,
                                    kaze_tensor_t *running_mean,
                                    kaze_tensor_t *running_var,
                                    int32_t training, float momentum, float eps)
{
    kaze_tensor_t *out;
    kaze_tape_node_t *n;
    int64_t b, d, rows, width;

    if (tape == NULL || arena == NULL || x == NULL || gamma == NULL || beta == NULL ||
        x->rank != 2) {
        tape_fail("kaze_tape_batch_norm needs a [B, D] tensor, gamma and beta");
        return NULL;
    }
    rows = x->shape[0];
    width = x->shape[1];
    if (kaze_tensor_numel(gamma) != width || kaze_tensor_numel(beta) != width) {
        tape_fail("kaze_tape_batch_norm gamma/beta width does not match the features");
        return NULL;
    }
    out = kaze_tensor_alloc(arena, KAZE_DTYPE_F32, 2, x->shape);
    if (out == NULL) {
        return NULL;
    }
    for (d = 0; d < width; d++) {
        double mean = 0.0, var = 0.0;
        if (training != 0) {
            for (b = 0; b < rows; b++) {
                mean += (double)kaze_tensor_get(x, b * width + d);
            }
            mean /= (double)rows;
            for (b = 0; b < rows; b++) {
                double v = (double)kaze_tensor_get(x, b * width + d) - mean;
                var += v * v;
            }
            var /= (double)rows;
            if (running_mean != NULL && kaze_tensor_numel(running_mean) == width) {
                double rm = (double)kaze_tensor_get(running_mean, d);
                kaze_tensor_set(running_mean, d, (kaze_float_t)((1.0 - (double)momentum) * rm + (double)momentum * mean));
            }
            if (running_var != NULL && kaze_tensor_numel(running_var) == width) {
                double rv = (double)kaze_tensor_get(running_var, d);
                kaze_tensor_set(running_var, d, (kaze_float_t)((1.0 - (double)momentum) * rv + (double)momentum * var));
            }
        } else {
            mean = (running_mean != NULL) ? (double)kaze_tensor_get(running_mean, d) : 0.0;
            var = (running_var != NULL) ? (double)kaze_tensor_get(running_var, d) : 1.0;
        }
        {
            double inv = 1.0 / sqrt(var + (double)eps);
            double g = (double)kaze_tensor_get(gamma, d);
            double be = (double)kaze_tensor_get(beta, d);
            for (b = 0; b < rows; b++) {
                double xv = (double)kaze_tensor_get(x, b * width + d);
                kaze_tensor_set(out, b * width + d,
                                (kaze_float_t)(g * (xv - mean) * inv + be));
            }
        }
    }
    n = tape_push(tape, KAZE_TAPE_BATCH_NORM);
    if (n == NULL) {
        return NULL;
    }
    n->out = out;
    n->a = x;
    n->b = gamma;
    n->c = beta;
    n->eps = eps;
    n->i0 = training;
    return out;
}

kaze_tensor_t *kaze_tape_im2col(kaze_tape_t *tape, kaze_arena_t *arena,
                                const kaze_tensor_t *x, int32_t kh, int32_t kw,
                                int32_t stride, int32_t pad)
{
    kaze_tensor_t *out;
    kaze_tape_node_t *n;
    int64_t dims[2];
    int64_t B, C, H, W, OH, OW, b, c, oh, ow, i, j;

    if (tape == NULL || arena == NULL || x == NULL || x->rank != 4 ||
        kh < 1 || kw < 1 || stride < 1 || pad < 0) {
        tape_fail("kaze_tape_im2col needs [B, C, H, W] and positive kernel/stride");
        return NULL;
    }
    B = x->shape[0];
    C = x->shape[1];
    H = x->shape[2];
    W = x->shape[3];
    OH = (H + 2 * pad - kh) / stride + 1;
    OW = (W + 2 * pad - kw) / stride + 1;
    if (OH < 1 || OW < 1) {
        tape_fail("kaze_tape_im2col kernel is larger than the padded image");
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
                                v = (double)kaze_tensor_get(x, ((b * C + c) * H + y) * W + z);
                            }
                            kaze_tensor_set(out, row * dims[1] + (c * kh + i) * kw + j, (kaze_float_t)v);
                        }
                    }
                }
            }
        }
    }
    n = tape_push(tape, KAZE_TAPE_IM2COL);
    if (n == NULL) {
        return NULL;
    }
    n->out = out;
    n->a = x;
    n->i0 = kh;
    n->i1 = kw;
    n->i2 = stride;
    n->i3 = pad;
    return out;
}

kaze_tensor_t *kaze_tape_maxpool2d(kaze_tape_t *tape, kaze_arena_t *arena,
                                   const kaze_tensor_t *x, int32_t k, int32_t stride)
{
    kaze_tensor_t *out;
    kaze_tape_node_t *n;
    int64_t dims[KAZE_TENSOR_MAX_DIMS];
    int64_t B, C, H, W, OH, OW, b, c, oh, ow, i, j;

    if (tape == NULL || arena == NULL || x == NULL || x->rank != 4 ||
        k < 1 || stride < 1) {
        tape_fail("kaze_tape_maxpool2d needs [B, C, H, W], k >= 1 and stride >= 1");
        return NULL;
    }
    B = x->shape[0]; C = x->shape[1]; H = x->shape[2]; W = x->shape[3];
    OH = (H - k) / stride + 1;
    OW = (W - k) / stride + 1;
    if (OH < 1 || OW < 1) {
        tape_fail("kaze_tape_maxpool2d kernel is larger than the image");
        return NULL;
    }
    dims[0] = B; dims[1] = C; dims[2] = OH; dims[3] = OW;
    out = kaze_tensor_alloc(arena, KAZE_DTYPE_F32, 4, dims);
    if (out == NULL) {
        return NULL;
    }
    for (b = 0; b < B; b++) {
        for (c = 0; c < C; c++) {
            for (oh = 0; oh < OH; oh++) {
                for (ow = 0; ow < OW; ow++) {
                    double best = -HUGE_VAL;
                    for (i = 0; i < k; i++) {
                        for (j = 0; j < k; j++) {
                            double v = (double)kaze_tensor_get(x, ((b * C + c) * H + (oh * stride + i)) * W + (ow * stride + j));
                            if (v > best) {
                                best = v;
                            }
                        }
                    }
                    kaze_tensor_set(out, ((b * C + c) * OH + oh) * OW + ow, (kaze_float_t)best);
                }
            }
        }
    }
    n = tape_push(tape, KAZE_TAPE_MAXPOOL2D);
    if (n == NULL) {
        return NULL;
    }
    n->out = out;
    n->a = x;
    n->i0 = k;
    n->i1 = stride;
    return out;
}

kaze_tensor_t *kaze_tape_avgpool2d(kaze_tape_t *tape, kaze_arena_t *arena,
                                   const kaze_tensor_t *x, int32_t k, int32_t stride)
{
    kaze_tensor_t *out;
    kaze_tape_node_t *n;
    int64_t dims[KAZE_TENSOR_MAX_DIMS];
    int64_t B, C, H, W, OH, OW, b, c, oh, ow, i, j;

    if (tape == NULL || arena == NULL || x == NULL || x->rank != 4 ||
        k < 1 || stride < 1) {
        tape_fail("kaze_tape_avgpool2d needs [B, C, H, W], k >= 1 and stride >= 1");
        return NULL;
    }
    B = x->shape[0]; C = x->shape[1]; H = x->shape[2]; W = x->shape[3];
    OH = (H - k) / stride + 1;
    OW = (W - k) / stride + 1;
    if (OH < 1 || OW < 1) {
        tape_fail("kaze_tape_avgpool2d kernel is larger than the image");
        return NULL;
    }
    dims[0] = B; dims[1] = C; dims[2] = OH; dims[3] = OW;
    out = kaze_tensor_alloc(arena, KAZE_DTYPE_F32, 4, dims);
    if (out == NULL) {
        return NULL;
    }
    for (b = 0; b < B; b++) {
        for (c = 0; c < C; c++) {
            for (oh = 0; oh < OH; oh++) {
                for (ow = 0; ow < OW; ow++) {
                    double sum = 0.0;
                    for (i = 0; i < k; i++) {
                        for (j = 0; j < k; j++) {
                            sum += (double)kaze_tensor_get(x, ((b * C + c) * H + (oh * stride + i)) * W + (ow * stride + j));
                        }
                    }
                    kaze_tensor_set(out, ((b * C + c) * OH + oh) * OW + ow,
                                    (kaze_float_t)(sum / (double)(k * k)));
                }
            }
        }
    }
    n = tape_push(tape, KAZE_TAPE_AVGPOOL2D);
    if (n == NULL) {
        return NULL;
    }
    n->out = out;
    n->a = x;
    n->i0 = k;
    n->i1 = stride;
    return out;
}

/* ------------------------------------------------------------------------- */
/* Backward pass                                                              */
/* ------------------------------------------------------------------------- */

static kaze_tensor_t *elem_mask_positive(kaze_arena_t *arena, const kaze_tensor_t *x)
{
    kaze_tensor_t *mask = kaze_tensor_alloc(arena, KAZE_DTYPE_F32, x->rank, x->shape);
    int64_t i, n;
    if (mask == NULL) {
        return NULL;
    }
    n = kaze_tensor_numel(x);
    for (i = 0; i < n; i++) {
        kaze_float_t v = kaze_tensor_get(x, i);
        kaze_tensor_set(mask, i, v > 0.0f ? 1.0f : 0.0f);
    }
    return mask;
}

static kaze_tensor_t *elem_deriv_silu(kaze_arena_t *arena, const kaze_tensor_t *x)
{
    kaze_tensor_t *d = kaze_tensor_alloc(arena, KAZE_DTYPE_F32, x->rank, x->shape);
    int64_t i, n;
    if (d == NULL) {
        return NULL;
    }
    n = kaze_tensor_numel(x);
    for (i = 0; i < n; i++) {
        double v = (double)kaze_tensor_get(x, i);
        double s = 1.0 / (1.0 + exp(-v));
        kaze_tensor_set(d, i, (kaze_float_t)(s * (1.0 + v * (1.0 - s))));
    }
    return d;
}

static kaze_tensor_t *elem_deriv_gelu(kaze_arena_t *arena, const kaze_tensor_t *x)
{
    kaze_tensor_t *d = kaze_tensor_alloc(arena, KAZE_DTYPE_F32, x->rank, x->shape);
    int64_t i, n;
    if (d == NULL) {
        return NULL;
    }
    n = kaze_tensor_numel(x);
    for (i = 0; i < n; i++) {
        double v = (double)kaze_tensor_get(x, i);
        double cdf = 0.5 * (1.0 + erf(v * 0.70710678118654752440));
        double pdf = exp(-0.5 * v * v) / 2.50662827463100050240;
        kaze_tensor_set(d, i, (kaze_float_t)(cdf + v * pdf));
    }
    return d;
}

static kaze_tensor_t *colsum_into_width(kaze_arena_t *arena, const kaze_tensor_t *g,
                                        int64_t width)
{
    int64_t shape[1];
    int64_t rows, r, j;
    kaze_tensor_t *sum;

    if (g->rank < 1 || g->shape[g->rank - 1] != width) {
        tape_fail("bias gradient needs the last dimension to match the bias");
        return NULL;
    }
    shape[0] = width;
    sum = kaze_tensor_zeros(arena, KAZE_DTYPE_F32, 1, shape);
    if (sum == NULL) {
        return NULL;
    }
    rows = width == 0 ? 0 : kaze_tensor_numel(g) / width;
    for (r = 0; r < rows; r++) {
        for (j = 0; j < width; j++) {
            kaze_tensor_set(sum, j, kaze_tensor_get(sum, j) +
                                     kaze_tensor_get(g, r * width + j));
        }
    }
    return sum;
}

static kaze_tensor_t *softmax_jacobian(kaze_arena_t *arena, const kaze_tensor_t *y,
                                       const kaze_tensor_t *g)
{
    kaze_tensor_t *dx;
    int64_t width, rows, r, j;
    int64_t n;

    if (y->rank < 1 || !same_shape(y, g)) {
        tape_fail("softmax gradient needs matching shapes");
        return NULL;
    }
    width = y->shape[y->rank - 1];
    n = kaze_tensor_numel(y);
    rows = width == 0 ? 0 : n / width;
    dx = kaze_tensor_alloc(arena, KAZE_DTYPE_F32, y->rank, y->shape);
    if (dx == NULL) {
        return NULL;
    }
    for (r = 0; r < rows; r++) {
        double dot = 0.0;
        for (j = 0; j < width; j++) {
            dot += (double)kaze_tensor_get(y, r * width + j) *
                   (double)kaze_tensor_get(g, r * width + j);
        }
        for (j = 0; j < width; j++) {
            double yi = (double)kaze_tensor_get(y, r * width + j);
            double gi = (double)kaze_tensor_get(g, r * width + j);
            kaze_tensor_set(dx, r * width + j, (kaze_float_t)(yi * (gi - dot)));
        }
    }
    return dx;
}

static bool rms_backward(kaze_tape_t *tape, kaze_tape_node_t *n,
                         const kaze_tensor_t *g)
{
    kaze_arena_t *arena = tape->arena;
    const kaze_tensor_t *x = n->a;
    const kaze_tensor_t *w = n->b;
    kaze_tensor_t *dx;
    kaze_tensor_t *dw;
    int64_t width, rows, r, j;
    int64_t shape[1];

    if (x->rank < 1 || w->rank != 1 || w->shape[0] != x->shape[x->rank - 1] ||
        !same_shape(g, n->out)) {
        tape_fail("rms_norm gradient has inconsistent shapes");
        return false;
    }
    width = x->shape[x->rank - 1];
    rows = width == 0 ? 0 : kaze_tensor_numel(x) / width;
    dx = kaze_tensor_alloc(arena, KAZE_DTYPE_F32, x->rank, x->shape);
    shape[0] = width;
    dw = kaze_tensor_zeros(arena, KAZE_DTYPE_F32, 1, shape);
    if (dx == NULL || dw == NULL) {
        return false;
    }
    if (kaze_gpu_want(kaze_tensor_numel(x))) {
        if (kaze_gpu_hooks.rms_norm_backward != NULL &&
            kaze_gpu_hooks.rms_norm_backward((const float *)x->data,
                                             (const float *)w->data,
                                             (const float *)g->data,
                                             (float *)dx->data,
                                             (float *)dw->data,
                                             rows, width, n->eps) == 0) {
            kaze_gpu_trace("rms_norm_backward");
            grad_accumulate(tape, tape_find(tape, x), dx);
            grad_accumulate(tape, tape_find(tape, w), dw);
            return true;
        }
        kaze_gpu_fallback("rms_norm_backward");
    }
    for (r = 0; r < rows; r++) {
        double mean_sq = 0.0, inv, inv3, sum_gwx = 0.0, eps = (double)n->eps;
        for (j = 0; j < width; j++) {
            double xv = (double)kaze_tensor_get(x, r * width + j);
            mean_sq += xv * xv;
        }
        mean_sq = mean_sq / (double)width + eps;
        if (!(mean_sq > 0.0) || !isfinite(mean_sq)) {
            (void)kaze_trap(KAZE_ERR_MATH, "rms_norm gradient variance is not finite");
            return false;
        }
        inv = 1.0 / sqrt(mean_sq);
        inv3 = inv * inv * inv;
        for (j = 0; j < width; j++) {
            double xv = (double)kaze_tensor_get(x, r * width + j);
            double wv = (double)kaze_tensor_get(w, j);
            double gv = (double)kaze_tensor_get(g, r * width + j);
            sum_gwx += gv * wv * xv;
            kaze_tensor_set(dw, j, (kaze_float_t)((double)kaze_tensor_get(dw, j) +
                                                   gv * xv * inv));
        }
        for (j = 0; j < width; j++) {
            double xv = (double)kaze_tensor_get(x, r * width + j);
            double wv = (double)kaze_tensor_get(w, j);
            double gv = (double)kaze_tensor_get(g, r * width + j);
            double val = inv * wv * gv - inv3 * xv * sum_gwx / (double)width;
            kaze_tensor_set(dx, r * width + j, (kaze_float_t)val);
        }
    }
    grad_accumulate(tape, tape_find(tape, x), dx);
    grad_accumulate(tape, tape_find(tape, w), dw);
    return true;
}

static bool layer_backward(kaze_tape_t *tape, kaze_tape_node_t *n,
                           const kaze_tensor_t *g)
{
    kaze_arena_t *arena = tape->arena;
    const kaze_tensor_t *x = n->a;
    const kaze_tensor_t *w = n->b;
    const kaze_tensor_t *bias = n->c;
    kaze_tensor_t *dx;
    kaze_tensor_t *dw;
    kaze_tensor_t *db;
    int64_t width, rows, r, j;
    int64_t wshape[1];

    if (x->rank < 1 || w->rank != 1 || w->shape[0] != x->shape[x->rank - 1] ||
        !same_shape(g, n->out)) {
        tape_fail("layer_norm gradient has inconsistent shapes");
        return false;
    }
    width = x->shape[x->rank - 1];
    rows = width == 0 ? 0 : kaze_tensor_numel(x) / width;
    dx = kaze_tensor_alloc(arena, KAZE_DTYPE_F32, x->rank, x->shape);
    wshape[0] = width;
    dw = kaze_tensor_zeros(arena, KAZE_DTYPE_F32, 1, wshape);
    db = kaze_tensor_zeros(arena, KAZE_DTYPE_F32, 1, wshape);
    if (dx == NULL || dw == NULL || db == NULL) {
        return false;
    }
    for (r = 0; r < rows; r++) {
        double mean = 0.0, var = 0.0, inv;
        double sum_gw = 0.0, sum_gwz = 0.0;

        for (j = 0; j < width; j++) {
            mean += (double)kaze_tensor_get(x, r * width + j);
        }
        mean /= (double)width;
        for (j = 0; j < width; j++) {
            double d = (double)kaze_tensor_get(x, r * width + j) - mean;
            var += d * d;
        }
        var = var / (double)width + (double)n->eps;
        if (!(var > 0.0) || !isfinite(var)) {
            (void)kaze_trap(KAZE_ERR_MATH, "layer_norm gradient variance is not finite");
            return false;
        }
        inv = 1.0 / sqrt(var);
        for (j = 0; j < width; j++) {
            double z = ((double)kaze_tensor_get(x, r * width + j) - mean) * inv;
            double gv = (double)kaze_tensor_get(g, r * width + j);
            double wv = (double)kaze_tensor_get(w, j);
            sum_gw += gv * wv;
            sum_gwz += gv * wv * z;
            kaze_tensor_set(dw, j, (kaze_float_t)((double)kaze_tensor_get(dw, j) + gv * z));
            if (bias != NULL) {
                kaze_tensor_set(db, j, (kaze_float_t)((double)kaze_tensor_get(db, j) + gv));
            }
        }
        for (j = 0; j < width; j++) {
            double z = ((double)kaze_tensor_get(x, r * width + j) - mean) * inv;
            double gv = (double)kaze_tensor_get(g, r * width + j);
            double wv = (double)kaze_tensor_get(w, j);
            double val = inv * wv * gv - sum_gw * inv / (double)width -
                         z * sum_gwz * inv / (double)width;
            kaze_tensor_set(dx, r * width + j, (kaze_float_t)val);
        }
    }
    grad_accumulate(tape, tape_find(tape, x), dx);
    grad_accumulate(tape, tape_find(tape, w), dw);
    if (bias != NULL) {
        grad_accumulate(tape, tape_find(tape, bias), db);
    }
    return true;
}

/* ------------------------------------------------------------------------- */
/* Plan 19.8: differentiable math, reductions, indexing and sequences          */
/* ------------------------------------------------------------------------- */

kaze_tensor_t *kaze_tape_matmul_t(kaze_tape_t *tape, kaze_arena_t *arena,
                                  const kaze_tensor_t *a, const kaze_tensor_t *b)
{
    kaze_tensor_t *out;
    kaze_tape_node_t *n;

    if (tape == NULL || arena == NULL || a == NULL || b == NULL) {
        tape_fail("kaze_tape_matmul_t needs a tape, an arena and two tensors");
        return NULL;
    }
    out = kaze_tensor_matmul_t(arena, a, b);
    if (out == NULL) {
        return NULL;
    }
    n = tape_push(tape, KAZE_TAPE_MATMUL_T);
    if (n == NULL) {
        return NULL;
    }
    n->out = out;
    n->a = a;
    n->b = b;
    return out;
}

kaze_tensor_t *kaze_tape_neg(kaze_tape_t *tape, kaze_arena_t *arena,
                             const kaze_tensor_t *a)
{
    return tape_unary(tape, arena, KAZE_TAPE_NEG, a, kaze_tensor_neg);
}

kaze_tensor_t *kaze_tape_div(kaze_tape_t *tape, kaze_arena_t *arena,
                             const kaze_tensor_t *a, const kaze_tensor_t *b)
{
    return tape_binary(tape, arena, KAZE_TAPE_DIV, a, b, kaze_tensor_div);
}

kaze_tensor_t *kaze_tape_exp(kaze_tape_t *tape, kaze_arena_t *arena,
                             const kaze_tensor_t *a)
{
    return tape_unary(tape, arena, KAZE_TAPE_EXP, a, kaze_tensor_exp);
}

kaze_tensor_t *kaze_tape_log(kaze_tape_t *tape, kaze_arena_t *arena,
                             const kaze_tensor_t *a)
{
    return tape_unary(tape, arena, KAZE_TAPE_LOG, a, kaze_tensor_log);
}

kaze_tensor_t *kaze_tape_sqrt(kaze_tape_t *tape, kaze_arena_t *arena,
                              const kaze_tensor_t *a)
{
    return tape_unary(tape, arena, KAZE_TAPE_SQRT, a, kaze_tensor_sqrt);
}

kaze_tensor_t *kaze_tape_tanh(kaze_tape_t *tape, kaze_arena_t *arena,
                              const kaze_tensor_t *a)
{
    return tape_unary(tape, arena, KAZE_TAPE_TANH, a, kaze_tensor_tanh);
}

kaze_tensor_t *kaze_tape_sigmoid(kaze_tape_t *tape, kaze_arena_t *arena,
                                 const kaze_tensor_t *a)
{
    return tape_unary(tape, arena, KAZE_TAPE_SIGMOID, a, kaze_tensor_sigmoid);
}

kaze_tensor_t *kaze_tape_sin(kaze_tape_t *tape, kaze_arena_t *arena,
                             const kaze_tensor_t *a)
{
    return tape_unary(tape, arena, KAZE_TAPE_SIN, a, kaze_tensor_sin);
}

kaze_tensor_t *kaze_tape_cos(kaze_tape_t *tape, kaze_arena_t *arena,
                             const kaze_tensor_t *a)
{
    return tape_unary(tape, arena, KAZE_TAPE_COS, a, kaze_tensor_cos);
}

kaze_tensor_t *kaze_tape_pow(kaze_tape_t *tape, kaze_arena_t *arena,
                             const kaze_tensor_t *a, float p)
{
    kaze_tensor_t *out;
    kaze_tape_node_t *n;

    if (tape == NULL || arena == NULL || a == NULL) {
        tape_fail("kaze_tape_pow needs a tape, an arena and a tensor");
        return NULL;
    }
    out = kaze_tensor_pow(arena, a, p);
    if (out == NULL) {
        return NULL;
    }
    n = tape_push(tape, KAZE_TAPE_POW);
    if (n == NULL) {
        return NULL;
    }
    n->out = out;
    n->a = a;
    n->eps = p;
    return out;
}

kaze_tensor_t *kaze_tape_clamp(kaze_tape_t *tape, kaze_arena_t *arena,
                               const kaze_tensor_t *a, float lo, float hi)
{
    kaze_tensor_t *out;
    kaze_tape_node_t *n;

    if (tape == NULL || arena == NULL || a == NULL) {
        tape_fail("kaze_tape_clamp needs a tape, an arena and a tensor");
        return NULL;
    }
    out = kaze_tensor_clamp(arena, a, lo, hi);
    if (out == NULL) {
        return NULL;
    }
    n = tape_push(tape, KAZE_TAPE_CLAMP);
    if (n == NULL) {
        return NULL;
    }
    n->out = out;
    n->a = a;
    n->lo = lo;
    n->hi = hi;
    return out;
}

static kaze_tensor_t *tape_axis_reduce(kaze_tape_t *tape, kaze_arena_t *arena,
                                       kaze_tape_op_t op, const kaze_tensor_t *a,
                                       int32_t axis, int32_t keepdim,
                                       kaze_tensor_t *(*forward)(kaze_arena_t *,
                                                                 const kaze_tensor_t *,
                                                                 int32_t, int32_t))
{
    kaze_tensor_t *out;
    kaze_tape_node_t *n;
    int32_t norm = axis;

    if (tape == NULL || arena == NULL || a == NULL) {
        tape_fail("a taped axis reduction needs a tape, an arena and a tensor");
        return NULL;
    }
    if (norm < 0) {
        norm += a->rank;
    }
    out = forward(arena, a, norm, keepdim);
    if (out == NULL) {
        return NULL;
    }
    n = tape_push(tape, op);
    if (n == NULL) {
        return NULL;
    }
    n->out = out;
    n->a = a;
    n->i0 = norm;
    n->i1 = keepdim;
    return out;
}

kaze_tensor_t *kaze_tape_sum_axis(kaze_tape_t *tape, kaze_arena_t *arena,
                                  const kaze_tensor_t *a, int32_t axis,
                                  int32_t keepdim)
{
    return tape_axis_reduce(tape, arena, KAZE_TAPE_SUM_AXIS, a, axis, keepdim,
                            kaze_tensor_sum_axis);
}

kaze_tensor_t *kaze_tape_mean_axis(kaze_tape_t *tape, kaze_arena_t *arena,
                                   const kaze_tensor_t *a, int32_t axis,
                                   int32_t keepdim)
{
    return tape_axis_reduce(tape, arena, KAZE_TAPE_MEAN_AXIS, a, axis, keepdim,
                            kaze_tensor_mean_axis);
}

kaze_tensor_t *kaze_tape_max_axis(kaze_tape_t *tape, kaze_arena_t *arena,
                                  const kaze_tensor_t *a, int32_t axis,
                                  int32_t keepdim)
{
    return tape_axis_reduce(tape, arena, KAZE_TAPE_MAX_AXIS, a, axis, keepdim,
                            kaze_tensor_max_axis);
}

kaze_tensor_t *kaze_tape_bce_with_logits(kaze_tape_t *tape, kaze_arena_t *arena,
                                         const kaze_tensor_t *logits,
                                         const kaze_tensor_t *targets)
{
    kaze_tensor_t *out;
    kaze_tape_node_t *n;

    if (tape == NULL || arena == NULL || logits == NULL || targets == NULL) {
        tape_fail("kaze_tape_bce_with_logits needs logits and targets");
        return NULL;
    }
    out = kaze_tensor_bce_with_logits(arena, logits, targets);
    if (out == NULL) {
        return NULL;
    }
    n = tape_push(tape, KAZE_TAPE_BCE_LOGITS);
    if (n == NULL) {
        return NULL;
    }
    n->out = out;
    n->a = logits;
    n->b = targets;
    return out;
}

kaze_tensor_t *kaze_tape_huber(kaze_tape_t *tape, kaze_arena_t *arena,
                               const kaze_tensor_t *pred,
                               const kaze_tensor_t *target, float delta)
{
    kaze_tensor_t *out;
    kaze_tape_node_t *n;

    if (tape == NULL || arena == NULL || pred == NULL || target == NULL) {
        tape_fail("kaze_tape_huber needs a prediction and a target");
        return NULL;
    }
    out = kaze_tensor_huber(arena, pred, target, delta);
    if (out == NULL) {
        return NULL;
    }
    n = tape_push(tape, KAZE_TAPE_HUBER);
    if (n == NULL) {
        return NULL;
    }
    n->out = out;
    n->a = pred;
    n->b = target;
    n->eps = delta;
    return out;
}

kaze_tensor_t *kaze_tape_gather(kaze_tape_t *tape, kaze_arena_t *arena,
                                const kaze_tensor_t *src,
                                const kaze_tensor_t *idx, int32_t axis)
{
    kaze_tensor_t *out;
    kaze_tape_node_t *n;

    if (tape == NULL || arena == NULL || src == NULL || idx == NULL) {
        tape_fail("kaze_tape_gather needs a source and an index tensor");
        return NULL;
    }
    out = kaze_tensor_gather(arena, src, idx, axis);
    if (out == NULL) {
        return NULL;
    }
    n = tape_push(tape, KAZE_TAPE_GATHER);
    if (n == NULL) {
        return NULL;
    }
    n->out = out;
    n->a = src;
    n->b = idx;
    n->i0 = axis;
    return out;
}

kaze_tensor_t *kaze_tape_scatter_add(kaze_tape_t *tape, kaze_arena_t *arena,
                                     const kaze_tensor_t *dst,
                                     const kaze_tensor_t *idx,
                                     const kaze_tensor_t *src, int32_t axis)
{
    kaze_tensor_t *out;
    kaze_tape_node_t *n;

    if (tape == NULL || arena == NULL || dst == NULL || idx == NULL || src == NULL) {
        tape_fail("kaze_tape_scatter_add needs a destination, indices and a source");
        return NULL;
    }
    out = kaze_tensor_scatter_add(arena, dst, idx, src, axis);
    if (out == NULL) {
        return NULL;
    }
    n = tape_push(tape, KAZE_TAPE_SCATTER_ADD);
    if (n == NULL) {
        return NULL;
    }
    n->out = out;
    n->a = dst;
    n->b = idx;
    n->c = src;
    n->i0 = axis;
    return out;
}

kaze_tensor_t *kaze_tape_rope(kaze_tape_t *tape, kaze_arena_t *arena,
                              const kaze_tensor_t *x, int32_t heads,
                              int32_t head_dim, int64_t pos0, float theta)
{
    kaze_tensor_t *out;
    kaze_tape_node_t *n;

    if (tape == NULL || arena == NULL || x == NULL) {
        tape_fail("kaze_tape_rope needs a tape, an arena and a tensor");
        return NULL;
    }
    out = kaze_tensor_rope(arena, x, heads, head_dim, (size_t)pos0, theta);
    if (out == NULL) {
        return NULL;
    }
    n = tape_push(tape, KAZE_TAPE_ROPE);
    if (n == NULL) {
        return NULL;
    }
    n->out = out;
    n->a = x;
    n->i0 = heads;
    n->i1 = head_dim;
    n->off = pos0;
    n->eps = theta;
    return out;
}

kaze_tensor_t *kaze_tape_slice_last(kaze_tape_t *tape, kaze_arena_t *arena,
                                    const kaze_tensor_t *x, int64_t start,
                                    int64_t len)
{
    kaze_tensor_t *out;
    kaze_tape_node_t *n;
    int64_t dims[KAZE_TENSOR_MAX_DIMS];
    int64_t rows, width, r, j;
    int32_t d;

    if (tape == NULL || arena == NULL || x == NULL || x->rank < 1) {
        tape_fail("kaze_tape_slice_last needs a tape, an arena and a tensor");
        return NULL;
    }
    width = x->shape[x->rank - 1];
    if (start < 0 || len < 1 || start + len > width) {
        tape_fail("kaze_tape_slice_last range is outside the last axis");
        return NULL;
    }
    for (d = 0; d < x->rank; d++) {
        dims[d] = x->shape[d];
    }
    dims[x->rank - 1] = len;
    out = kaze_tensor_alloc(arena, KAZE_DTYPE_F32, x->rank, dims);
    if (out == NULL) {
        return NULL;
    }
    rows = width == 0 ? 0 : kaze_tensor_numel(x) / width;
    for (r = 0; r < rows; r++) {
        for (j = 0; j < len; j++) {
            kaze_tensor_set(out, r * len + j, kaze_tensor_get(x, r * width + start + j));
        }
    }
    n = tape_push(tape, KAZE_TAPE_SLICE_LAST);
    if (n == NULL) {
        return NULL;
    }
    n->out = out;
    n->a = x;
    n->i0 = (int32_t)start;
    return out;
}

/* Plan 19.9: cast a tensor to f16/bf16 (or back to f32) and keep the tape
 * edge.  The gradient is always F32 in the tape, so the backward copy is an
 * identity in value space; the cast only changes storage precision. */
kaze_tensor_t *kaze_tape_cast(kaze_tape_t *tape, kaze_arena_t *arena,
                              const kaze_tensor_t *x, int32_t dtype)
{
    kaze_tensor_t *out;
    kaze_tape_node_t *n;
    int64_t i, cnt;

    if (tape == NULL || arena == NULL || x == NULL) {
        tape_fail("kaze_tape_cast needs a tape, an arena and a tensor");
        return NULL;
    }
    if (dtype != KAZE_DTYPE_F32 && dtype != KAZE_DTYPE_F16 &&
        dtype != KAZE_DTYPE_BF16) {
        tape_fail("kaze_tape_cast supports f32, f16 and bf16");
        return NULL;
    }
    out = kaze_tensor_alloc(arena, (kaze_dtype_t)dtype, x->rank, x->shape);
    if (out == NULL) {
        return NULL;
    }
    cnt = kaze_tensor_numel(x);
    for (i = 0; i < cnt; i++) {
        kaze_tensor_set(out, i, kaze_tensor_get(x, i));
    }
    n = tape_push(tape, KAZE_TAPE_CAST);
    if (n == NULL) {
        return NULL;
    }
    n->out = out;
    n->a = x;
    n->i0 = dtype;
    return out;
}

kaze_tensor_t *kaze_tape_masked_fill(kaze_tape_t *tape, kaze_arena_t *arena,
                                     const kaze_tensor_t *x,
                                     const kaze_tensor_t *mask, float value)
{
    kaze_tensor_t *out;
    kaze_tape_node_t *n;

    if (tape == NULL || arena == NULL || x == NULL || mask == NULL) {
        tape_fail("kaze_tape_masked_fill needs an input and a mask");
        return NULL;
    }
    out = kaze_tensor_masked_fill(arena, x, mask, value);
    if (out == NULL) {
        return NULL;
    }
    n = tape_push(tape, KAZE_TAPE_MASKED_FILL);
    if (n == NULL) {
        return NULL;
    }
    n->out = out;
    n->a = x;
    n->b = mask;
    return out;
}

kaze_tensor_t *kaze_tape_conv1d(kaze_tape_t *tape, kaze_arena_t *arena,
                                const kaze_tensor_t *x, const kaze_tensor_t *w,
                                const kaze_tensor_t *bias, int32_t stride,
                                int32_t pad)
{
    kaze_tensor_t *out;
    kaze_tape_node_t *n;

    if (tape == NULL || arena == NULL || x == NULL || w == NULL) {
        tape_fail("kaze_tape_conv1d needs a tape, an arena, an input and a kernel");
        return NULL;
    }
    out = kaze_tensor_conv1d(arena, x, w, bias, stride, pad);
    if (out == NULL) {
        return NULL;
    }
    n = tape_push(tape, KAZE_TAPE_CONV1D);
    if (n == NULL) {
        return NULL;
    }
    n->out = out;
    n->a = x;
    n->b = w;
    n->c = bias;
    n->i0 = stride;
    n->i1 = pad;
    return out;
}

kaze_tensor_t *kaze_tape_conv_transpose2d(kaze_tape_t *tape, kaze_arena_t *arena,
                                          const kaze_tensor_t *x,
                                          const kaze_tensor_t *w,
                                          const kaze_tensor_t *bias,
                                          int32_t stride, int32_t pad)
{
    kaze_tensor_t *out;
    kaze_tape_node_t *n;

    if (tape == NULL || arena == NULL || x == NULL || w == NULL) {
        tape_fail("kaze_tape_conv_transpose2d needs a tape, an arena, an input and a kernel");
        return NULL;
    }
    out = kaze_tensor_conv_transpose2d(arena, x, w, bias, stride, pad);
    if (out == NULL) {
        return NULL;
    }
    n = tape_push(tape, KAZE_TAPE_CONV_TRANSPOSE2D);
    if (n == NULL) {
        return NULL;
    }
    n->out = out;
    n->a = x;
    n->b = w;
    n->c = bias;
    n->i0 = stride;
    n->i1 = pad;
    return out;
}

/* Sum a broadcasted delta back to the shape of its input. */
static kaze_tensor_t *unbroadcast_sum(kaze_arena_t *arena,
                                      const kaze_tensor_t *delta,
                                      const kaze_tensor_t *target)
{
    kaze_tensor_t *out;
    int64_t stride[KAZE_TENSOR_MAX_DIMS];
    int64_t n, i;
    int32_t d;

    if (kaze_tensor_same_shape(delta, target)) {
        return (kaze_tensor_t *)delta;
    }
    if (target->rank > delta->rank) {
        tape_fail("a broadcast gradient has fewer dimensions than its input");
        return NULL;
    }
    out = kaze_tensor_zeros(arena, KAZE_DTYPE_F32, target->rank, target->shape);
    if (out == NULL) {
        return NULL;
    }
    {
        int64_t step = 1;
        for (d = target->rank - 1; d >= 0; d--) {
            stride[d] = step;
            step *= target->shape[d];
        }
    }
    n = kaze_tensor_numel(delta);
    for (i = 0; i < n; i++) {
        int64_t rem = i, off = 0;
        for (d = delta->rank - 1; d >= 0; d--) {
            int64_t c = rem % delta->shape[d];
            int32_t td = d - (delta->rank - target->rank);
            rem /= delta->shape[d];
            if (td >= 0 && target->shape[td] != 1) {
                off += c * stride[td];
            }
        }
        kaze_tensor_set(out, off,
                        (kaze_float_t)((double)kaze_tensor_get(out, off) +
                                       (double)kaze_tensor_get(delta, i)));
    }
    return out;
}

/* Scatter a reduced gradient back along an axis. mode: 0 sum, 1 mean, 2 max. */
static kaze_tensor_t *axis_backward(kaze_arena_t *arena, const kaze_tensor_t *a,
                                    const kaze_tensor_t *g, int32_t axis,
                                    int mode)
{
    kaze_tensor_t *out;
    int64_t inner = 1, outer = 1, ax, o, i, j;
    int32_t d;

    for (d = axis + 1; d < a->rank; d++) {
        inner *= a->shape[d];
    }
    for (d = 0; d < axis; d++) {
        outer *= a->shape[d];
    }
    ax = a->shape[axis];
    out = kaze_tensor_zeros(arena, KAZE_DTYPE_F32, a->rank, a->shape);
    if (out == NULL) {
        return NULL;
    }
    for (o = 0; o < outer; o++) {
        for (i = 0; i < inner; i++) {
            int64_t pick = 0;
            double v = (double)kaze_tensor_get(g, o * inner + i);
            if (mode == 2) {
                double best = -HUGE_VAL;
                for (j = 0; j < ax; j++) {
                    double cand = (double)kaze_tensor_get(a, (o * ax + j) * inner + i);
                    if (cand > best) {
                        best = cand;
                        pick = j;
                    }
                }
            }
            if (mode == 1 && ax > 0) {
                v /= (double)ax;
            }
            if (mode == 2) {
                kaze_tensor_set(out, (o * ax + pick) * inner + i, (kaze_float_t)v);
            } else {
                for (j = 0; j < ax; j++) {
                    kaze_tensor_set(out, (o * ax + j) * inner + i, (kaze_float_t)v);
                }
            }
        }
    }
    return out;
}

static kaze_tensor_t *masked_fill_backward(kaze_arena_t *arena,
                                           const kaze_tensor_t *x,
                                           const kaze_tensor_t *mask,
                                           const kaze_tensor_t *g)
{
    kaze_tensor_t *out;
    int64_t stride[KAZE_TENSOR_MAX_DIMS];
    int64_t n, i;
    int32_t d, md;

    out = kaze_tensor_alloc(arena, KAZE_DTYPE_F32, x->rank, x->shape);
    if (out == NULL) {
        return NULL;
    }
    {
        int64_t step = 1;
        for (md = mask->rank - 1; md >= 0; md--) {
            stride[md] = step;
            step *= mask->shape[md];
        }
    }
    n = kaze_tensor_numel(x);
    for (i = 0; i < n; i++) {
        int64_t rem = i, moff = 0;
        for (d = x->rank - 1; d >= 0; d--) {
            int64_t c = rem % x->shape[d];
            int32_t md2 = d - (x->rank - mask->rank);
            rem /= x->shape[d];
            if (md2 >= 0 && mask->shape[md2] != 1) {
                moff += c * stride[md2];
            }
        }
        kaze_tensor_set(out, i, kaze_tensor_get(mask, moff) != 0.0f
                                    ? (kaze_float_t)0.0
                                    : kaze_tensor_get(g, i));
    }
    return out;
}

static kaze_tensor_t *rope_backward(kaze_arena_t *arena, const kaze_tensor_t *x,
                                    const kaze_tensor_t *g, int32_t heads,
                                    int32_t head_dim, int64_t pos0, float theta)
{
    kaze_tensor_t *out;
    int64_t seq = x->shape[0], row = x->shape[1], p;
    int32_t h, i;

    out = kaze_tensor_alloc(arena, KAZE_DTYPE_F32, x->rank, x->shape);
    if (out == NULL) {
        return NULL;
    }
    for (p = 0; p < seq; p++) {
        for (h = 0; h < heads; h++) {
            for (i = 0; i < head_dim / 2; i++) {
                double inv = pow((double)theta,
                                 -2.0 * (double)i / (double)head_dim);
                double ang = ((double)pos0 + (double)p) * inv;
                double c = cos(ang);
                double s = sin(ang);
                int64_t i0 = p * row + (int64_t)h * head_dim + 2 * i;
                int64_t i1 = i0 + 1;
                double y0 = (double)kaze_tensor_get(g, i0);
                double y1 = (double)kaze_tensor_get(g, i1);
                kaze_tensor_set(out, i0, (kaze_float_t)(y0 * c + y1 * s));
                kaze_tensor_set(out, i1, (kaze_float_t)(-y0 * s + y1 * c));
            }
        }
    }
    return out;
}

static bool conv1d_backward(kaze_tape_t *tape, kaze_tape_node_t *n,
                            const kaze_tensor_t *g)
{
    kaze_arena_t *arena = tape->arena;
    const kaze_tensor_t *x = n->a, *w = n->b, *bias = n->c;
    int64_t B = x->shape[0], C = x->shape[1], L = x->shape[2];
    int64_t O = w->shape[0], K = w->shape[2], OL = g->shape[2];
    int64_t stride = n->i0, pad = n->i1;
    int64_t b, o, l, c, k;
    kaze_tensor_t *dx = kaze_tensor_zeros(arena, KAZE_DTYPE_F32, x->rank, x->shape);
    kaze_tensor_t *dw = kaze_tensor_zeros(arena, KAZE_DTYPE_F32, w->rank, w->shape);
    kaze_tensor_t *db = NULL;
    if (dx == NULL || dw == NULL) {
        return false;
    }
    if (bias != NULL) {
        db = kaze_tensor_zeros(arena, KAZE_DTYPE_F32, bias->rank, bias->shape);
        if (db == NULL) {
            return false;
        }
    }
    for (b = 0; b < B; b++) {
        for (o = 0; o < O; o++) {
            for (l = 0; l < OL; l++) {
                double gy = (double)kaze_tensor_get(g, (b * O + o) * OL + l);
                if (db != NULL) {
                    kaze_tensor_set(db, o, (kaze_float_t)((double)kaze_tensor_get(db, o) + gy));
                }
                for (c = 0; c < C; c++) {
                    for (k = 0; k < K; k++) {
                        int64_t at = l * stride - pad + k;
                        if (at < 0 || at >= L) {
                            continue;
                        }
                        kaze_tensor_set(dw, (o * C + c) * K + k,
                                        (kaze_float_t)((double)kaze_tensor_get(dw, (o * C + c) * K + k) +
                                                       gy * (double)kaze_tensor_get(x, (b * C + c) * L + at)));
                    }
                }
                for (c = 0; c < C; c++) {
                    for (k = 0; k < K; k++) {
                        int64_t at = l * stride - pad + k;
                        if (at < 0 || at >= L) {
                            continue;
                        }
                        kaze_tensor_set(dx, (b * C + c) * L + at,
                                        (kaze_float_t)((double)kaze_tensor_get(dx, (b * C + c) * L + at) +
                                                       gy * (double)kaze_tensor_get(w, (o * C + c) * K + k)));
                    }
                }
            }
        }
    }
    grad_accumulate(tape, tape_find(tape, x), dx);
    grad_accumulate(tape, tape_find(tape, w), dw);
    if (bias != NULL) {
        grad_accumulate(tape, tape_find(tape, bias), db);
    }
    return true;
}

static bool conv_transpose2d_backward(kaze_tape_t *tape, kaze_tape_node_t *n,
                                      const kaze_tensor_t *g)
{
    kaze_arena_t *arena = tape->arena;
    const kaze_tensor_t *x = n->a, *w = n->b, *bias = n->c;
    int64_t B = x->shape[0], C = x->shape[1], H = x->shape[2], W = x->shape[3];
    int64_t O = w->shape[1], KH = w->shape[2], KW = w->shape[3];
    int64_t OH = g->shape[2], OW = g->shape[3];
    int64_t stride = n->i0, pad = n->i1;
    int64_t b, o, c, kh, kw, ih, iw;
    kaze_tensor_t *dx = kaze_tensor_zeros(arena, KAZE_DTYPE_F32, x->rank, x->shape);
    kaze_tensor_t *dw = kaze_tensor_zeros(arena, KAZE_DTYPE_F32, w->rank, w->shape);
    kaze_tensor_t *db = NULL;
    if (dx == NULL || dw == NULL) {
        return false;
    }
    if (bias != NULL) {
        db = kaze_tensor_zeros(arena, KAZE_DTYPE_F32, bias->rank, bias->shape);
        if (db == NULL) {
            return false;
        }
    }
    for (b = 0; b < B; b++) {
        for (o = 0; o < O; o++) {
            for (ih = 0; ih < H; ih++) {
                for (iw = 0; iw < W; iw++) {
                    for (kh = 0; kh < KH; kh++) {
                        int64_t oh = ih * stride - pad + kh;
                        if (oh < 0 || oh >= OH) {
                            continue;
                        }
                        for (kw = 0; kw < KW; kw++) {
                            int64_t ow = iw * stride - pad + kw;
                            if (ow < 0 || ow >= OW) {
                                continue;
                            }
                            for (c = 0; c < C; c++) {
                                double gy = (double)kaze_tensor_get(g, ((b * O + o) * OH + oh) * OW + ow);
                                kaze_tensor_set(dx, ((b * C + c) * H + ih) * W + iw,
                                                (kaze_float_t)((double)kaze_tensor_get(dx, ((b * C + c) * H + ih) * W + iw) +
                                                               gy * (double)kaze_tensor_get(w, ((c * O + o) * KH + kh) * KW + kw)));
                                kaze_tensor_set(dw, ((c * O + o) * KH + kh) * KW + kw,
                                                (kaze_float_t)((double)kaze_tensor_get(dw, ((c * O + o) * KH + kh) * KW + kw) +
                                                               gy * (double)kaze_tensor_get(x, ((b * C + c) * H + ih) * W + iw)));
                            }
                        }
                    }
                }
            }
            if (db != NULL) {
                double s = 0.0;
                int64_t p;
                for (p = 0; p < OH * OW; p++) {
                    s += (double)kaze_tensor_get(g, ((b * O + o) * OH * OW) + p);
                }
                kaze_tensor_set(db, o, (kaze_float_t)((double)kaze_tensor_get(db, o) + s));
            }
        }
    }
    grad_accumulate(tape, tape_find(tape, x), dx);
    grad_accumulate(tape, tape_find(tape, w), dw);
    if (bias != NULL) {
        grad_accumulate(tape, tape_find(tape, bias), db);
    }
    return true;
}

bool kaze_tape_backward(kaze_tape_t *tape, const kaze_tensor_t *loss)
{
    kaze_tape_node_t *loss_node;
    size_t idx;
    int64_t i, n;

    if (tape == NULL || loss == NULL) {
        tape_fail("kaze_tape_backward needs a tape and a loss tensor");
        return false;
    }
    loss_node = tape_find(tape, loss);
    if (loss_node == NULL) {
        tape_fail("the loss tensor is not on the tape");
        return false;
    }
    {
        kaze_tensor_t *seed = node_grad(tape, loss_node);
        if (seed == NULL) {
            return false;
        }
        n = kaze_tensor_numel(seed);
        for (i = 0; i < n; i++) {
            kaze_tensor_set(seed, i, 1.0f);
        }
    }
    for (idx = tape->count; idx > 0; idx--) {
        kaze_tape_node_t *node = &tape->nodes[idx - 1];
        kaze_arena_t *arena = tape->arena;
        const kaze_tensor_t *g = node->grad;
        kaze_tape_node_t *na;
        kaze_tape_node_t *nb;

        if (g == NULL || node->op == KAZE_TAPE_LEAF) {
            continue;
        }
        na = tape_find(tape, node->a);
        nb = tape_find(tape, node->b);
        switch (node->op) {
        case KAZE_TAPE_ADD:
            grad_accumulate(tape, na, g);
            grad_accumulate(tape, nb, g);
            break;
        case KAZE_TAPE_SUB: {
            kaze_tensor_t *neg = kaze_tensor_scale(arena, g, -1.0f);
            grad_accumulate(tape, na, g);
            grad_accumulate(tape, nb, neg);
            break;
        }
        case KAZE_TAPE_MUL: {
            kaze_tensor_t *ga = elem_mul_broadcast(arena, g, node->b);
            kaze_tensor_t *gb = elem_mul_broadcast(arena, g, node->a);
            grad_accumulate(tape, na, ga);
            grad_accumulate(tape, nb, gb);
            break;
        }
        case KAZE_TAPE_MATMUL: {
            kaze_tensor_t *ga;
            kaze_tensor_t *gb;
            kaze_tensor_t *at;
            kaze_tensor_t *bt;
            /* Metal computes dX and dW in one dispatch. It is used only for
             * dense F32 rank-2 operands, and any failure falls through to the
             * portable products below. */
            if (node->a->rank == 2 && node->b->rank == 2 &&
                kaze_gpu_active() &&
                node->a->dtype == KAZE_DTYPE_F32 &&
                node->b->dtype == KAZE_DTYPE_F32 &&
                g->dtype == KAZE_DTYPE_F32) {
                int64_t rb = node->a->shape[0];
                int64_t depth = node->a->shape[1];
                int64_t outs = node->b->shape[1];
                int64_t dims_a[2], dims_b[2];
                kaze_tensor_t *dx = NULL, *dw = NULL;
                dims_a[0] = rb; dims_a[1] = depth;
                dims_b[0] = depth; dims_b[1] = outs;
                dx = kaze_tensor_alloc(arena, KAZE_DTYPE_F32, 2, dims_a);
                dw = kaze_tensor_alloc(arena, KAZE_DTYPE_F32, 2, dims_b);
                if (dx != NULL && dw != NULL &&
                    kaze_gpu_hooks.matmul_backward != NULL &&
                    kaze_gpu_hooks.matmul_backward(
                        (const float *)node->a->data, (const float *)node->b->data,
                        (const float *)g->data, (float *)dx->data, (float *)dw->data,
                        rb, depth, outs) == 0) {
                    kaze_gpu_trace("matmul_backward");
                    grad_accumulate(tape, na, dx);
                    grad_accumulate(tape, nb, dw);
                    break;
                }
            }
            bt = kaze_tensor_transpose(arena, node->b, node->b->rank - 2,
                                       node->b->rank - 1);
            ga = bt != NULL ? kaze_tensor_matmul(arena, g, bt) : NULL;
            if (ga != NULL) {
                ga = unbroadcast_sum(arena, ga, node->a);
            }
            at = kaze_tensor_transpose(arena, node->a, node->a->rank - 2,
                                       node->a->rank - 1);
            gb = at != NULL ? kaze_tensor_matmul(arena, at, g) : NULL;
            if (gb != NULL) {
                gb = unbroadcast_sum(arena, gb, node->b);
            }
            if (ga == NULL || gb == NULL) {
                return false;
            }
            grad_accumulate(tape, na, ga);
            grad_accumulate(tape, nb, gb);
            break;
        }
        case KAZE_TAPE_ADD_BIAS: {
            int64_t width = node->b->shape[0];
            int64_t rows = width == 0 ? 0 : kaze_tensor_numel(g) / width;
            if (kaze_gpu_want(kaze_tensor_numel(g))) {
                kaze_tensor_t *dx = kaze_tensor_alloc(arena, KAZE_DTYPE_F32,
                                                      g->rank, g->shape);
                kaze_tensor_t *db = kaze_tensor_zeros(arena, KAZE_DTYPE_F32, 1,
                                                      &width);
                if (dx != NULL && db != NULL &&
                    kaze_gpu_hooks.add_bias_backward != NULL &&
                    kaze_gpu_hooks.add_bias_backward((const float *)g->data,
                                                     (float *)dx->data,
                                                     (float *)db->data,
                                                     rows, width) == 0) {
                    kaze_gpu_trace("add_bias_backward");
                    grad_accumulate(tape, na, dx);
                    grad_accumulate(tape, nb, db);
                    break;
                }
                kaze_gpu_fallback("add_bias_backward");
            }
            kaze_tensor_t *gb = colsum_into_width(arena, g, width);
            grad_accumulate(tape, na, g);
            grad_accumulate(tape, nb, gb);
            break;
        }
        case KAZE_TAPE_RELU: {
            if (kaze_gpu_want(kaze_tensor_numel(g))) {
                kaze_tensor_t *dx = kaze_tensor_alloc(arena, KAZE_DTYPE_F32,
                                                      g->rank, g->shape);
                if (dx != NULL && kaze_gpu_hooks.relu_backward != NULL &&
                    kaze_gpu_hooks.relu_backward((const float *)node->a->data,
                                                 (const float *)g->data,
                                                 (float *)dx->data,
                                                 kaze_tensor_numel(g)) == 0) {
                    kaze_gpu_trace("relu_backward");
                    grad_accumulate(tape, na, dx);
                    break;
                }
                kaze_gpu_fallback("relu_backward");
            }
            kaze_tensor_t *mask = elem_mask_positive(arena, node->a);
            kaze_tensor_t *dx = elem_mul_broadcast(arena, g, mask);
            grad_accumulate(tape, na, dx);
            break;
        }
        case KAZE_TAPE_SILU: {
            if (kaze_gpu_want(kaze_tensor_numel(g))) {
                kaze_tensor_t *dx = kaze_tensor_alloc(arena, KAZE_DTYPE_F32,
                                                      g->rank, g->shape);
                if (dx != NULL && kaze_gpu_hooks.silu_backward != NULL &&
                    kaze_gpu_hooks.silu_backward((const float *)node->a->data,
                                                 (const float *)g->data,
                                                 (float *)dx->data,
                                                 kaze_tensor_numel(g)) == 0) {
                    kaze_gpu_trace("silu_backward");
                    grad_accumulate(tape, na, dx);
                    break;
                }
                kaze_gpu_fallback("silu_backward");
            }
            kaze_tensor_t *d = elem_deriv_silu(arena, node->a);
            kaze_tensor_t *dx = elem_mul_broadcast(arena, g, d);
            grad_accumulate(tape, na, dx);
            break;
        }
        case KAZE_TAPE_GELU: {
            kaze_tensor_t *d = elem_deriv_gelu(arena, node->a);
            kaze_tensor_t *dx = elem_mul_broadcast(arena, g, d);
            grad_accumulate(tape, na, dx);
            break;
        }
        case KAZE_TAPE_SOFTMAX: {
            int64_t width = node->out->shape[node->out->rank - 1];
            int64_t rows = width == 0 ? 0 : kaze_tensor_numel(node->out) / width;
            if (kaze_gpu_want(kaze_tensor_numel(node->out))) {
                kaze_tensor_t *dx = kaze_tensor_alloc(arena, KAZE_DTYPE_F32,
                                                      g->rank, g->shape);
                if (dx != NULL && kaze_gpu_hooks.softmax_backward != NULL &&
                    kaze_gpu_hooks.softmax_backward((const float *)node->out->data,
                                                    (const float *)g->data,
                                                    (float *)dx->data,
                                                    rows, width) == 0) {
                    kaze_gpu_trace("softmax_backward");
                    grad_accumulate(tape, na, dx);
                    break;
                }
                kaze_gpu_fallback("softmax_backward");
            }
            kaze_tensor_t *dx = softmax_jacobian(arena, node->out, g);
            grad_accumulate(tape, na, dx);
            break;
        }
        case KAZE_TAPE_RMS_NORM:
            if (!rms_backward(tape, node, g)) {
                return false;
            }
            break;
        case KAZE_TAPE_LAYER_NORM:
            if (!layer_backward(tape, node, g)) {
                return false;
            }
            break;
        case KAZE_TAPE_MSE_LOSS: {
            kaze_tensor_t *dx;
            double scale;
            int64_t count = kaze_tensor_numel(node->a);
            if (count <= 0) {
                break;
            }
            scale = 2.0 * (double)kaze_tensor_get(g, 0) / (double)count;
            dx = kaze_tensor_alloc(arena, KAZE_DTYPE_F32, node->a->rank,
                                   node->a->shape);
            if (dx == NULL) {
                return false;
            }
            if (kaze_gpu_want(count)) {
                if (kaze_gpu_hooks.mse_backward != NULL &&
                    kaze_gpu_hooks.mse_backward((const float *)node->a->data,
                                                (const float *)node->b->data,
                                                (const float *)g->data,
                                                (float *)dx->data, count) == 0) {
                    kaze_gpu_trace("mse_backward");
                    grad_accumulate(tape, na, dx);
                    break;
                }
                kaze_gpu_fallback("mse_backward");
            }
            for (i = 0; i < count; i++) {
                double d = (double)kaze_tensor_get(node->a, i) -
                           (double)kaze_tensor_get(node->b, i);
                kaze_tensor_set(dx, i, (kaze_float_t)(scale * d));
            }
            grad_accumulate(tape, na, dx);
            break;
        }
        case KAZE_TAPE_CROSS_ENTROPY: {
            kaze_tensor_t *dx;
            int64_t width = node->a->shape[node->a->rank - 1];
            double maxv = -HUGE_VAL, sum = 0.0, gscale;
            for (i = 0; i < width; i++) {
                double v = (double)kaze_tensor_get(node->a, i);
                if (v > maxv) {
                    maxv = v;
                }
            }
            for (i = 0; i < width; i++) {
                sum += exp((double)kaze_tensor_get(node->a, i) - maxv);
            }
            gscale = (double)kaze_tensor_get(g, 0);
            dx = kaze_tensor_alloc(arena, KAZE_DTYPE_F32, node->a->rank,
                                   node->a->shape);
            if (dx == NULL) {
                return false;
            }
            for (i = 0; i < width; i++) {
                double p = exp((double)kaze_tensor_get(node->a, i) - maxv) / sum;
                double onehot = (i == node->target) ? 1.0 : 0.0;
                kaze_tensor_set(dx, i, (kaze_float_t)(gscale * (p - onehot)));
            }
            grad_accumulate(tape, na, dx);
            break;
        }
        case KAZE_TAPE_CROSS_ENTROPY_BATCH: {
            kaze_tensor_t *dx;
            int64_t width = node->a->shape[node->a->rank - 1];
            int64_t rows = kaze_tensor_numel(node->a) / width;
            int64_t r, j, valid = 0;
            double gscale = (double)kaze_tensor_get(g, 0);

            for (r = 0; r < rows; r++) {
                int64_t t = (int64_t)kaze_tensor_get(node->b, r);
                if (node->target >= 0 && t == (int64_t)node->target) {
                    continue;
                }
                valid++;
            }
            if (valid == 0) {
                break;
            }
            dx = kaze_tensor_alloc(arena, KAZE_DTYPE_F32, node->a->rank,
                                   node->a->shape);
            if (dx == NULL) {
                return false;
            }
            for (r = 0; r < rows; r++) {
                int64_t t = (int64_t)kaze_tensor_get(node->b, r);
                double maxv = -HUGE_VAL, sum = 0.0;

                if (node->target >= 0 && t == (int64_t)node->target) {
                    for (j = 0; j < width; j++) {
                        kaze_tensor_set(dx, r * width + j, (kaze_float_t)0.0);
                    }
                    continue;
                }
                for (j = 0; j < width; j++) {
                    double v = (double)kaze_tensor_get(node->a, r * width + j);
                    if (v > maxv) {
                        maxv = v;
                    }
                }
                for (j = 0; j < width; j++) {
                    sum += exp((double)kaze_tensor_get(node->a, r * width + j) - maxv);
                }
                for (j = 0; j < width; j++) {
                    double p = exp((double)kaze_tensor_get(node->a, r * width + j) - maxv) / sum;
                    double onehot = (j == t) ? 1.0 : 0.0;
                    kaze_tensor_set(dx, r * width + j,
                                    (kaze_float_t)(gscale * (p - onehot) / (double)valid));
                }
            }
            grad_accumulate(tape, na, dx);
            break;
        }
        case KAZE_TAPE_TRANSPOSE: {
            kaze_tensor_t *dx = kaze_tensor_transpose(arena, g, node->i0, node->i1);
            if (dx == NULL) {
                return false;
            }
            grad_accumulate(tape, na, dx);
            break;
        }
        case KAZE_TAPE_RESHAPE: {
            kaze_tensor_t *dx = kaze_tensor_alloc(arena, KAZE_DTYPE_F32,
                                                  node->a->rank, node->a->shape);
            if (dx == NULL) {
                return false;
            }
            memcpy(dx->data, g->data, (size_t)kaze_tensor_numel(dx) * sizeof(float));
            grad_accumulate(tape, na, dx);
            break;
        }
        case KAZE_TAPE_SLICE: {
            kaze_tensor_t *dx = kaze_tensor_zeros(arena, KAZE_DTYPE_F32,
                                                  node->a->rank, node->a->shape);
            int64_t rows = node->a->shape[0];
            int64_t row = rows == 0 ? 0 : kaze_tensor_numel(node->a) / rows;
            if (dx == NULL) {
                return false;
            }
            memcpy((float *)dx->data + (int64_t)node->target * row, g->data,
                   (size_t)(kaze_tensor_numel(g)) * sizeof(float));
            grad_accumulate(tape, na, dx);
            break;
        }
        case KAZE_TAPE_CONCAT: {
            int64_t wa = node->a->shape[node->a->rank - 1];
            int64_t wb = node->b->shape[node->b->rank - 1];
            int64_t rows = kaze_tensor_numel(node->a) / wa;
            kaze_tensor_t *ga = kaze_tensor_alloc(arena, KAZE_DTYPE_F32,
                                                  node->a->rank, node->a->shape);
            kaze_tensor_t *gb = kaze_tensor_alloc(arena, KAZE_DTYPE_F32,
                                                  node->b->rank, node->b->shape);
            int64_t r, j;
            if (ga == NULL || gb == NULL) {
                return false;
            }
            for (r = 0; r < rows; r++) {
                for (j = 0; j < wa; j++) {
                    kaze_tensor_set(ga, r * wa + j, kaze_tensor_get(g, r * (wa + wb) + j));
                }
                for (j = 0; j < wb; j++) {
                    kaze_tensor_set(gb, r * wb + j, kaze_tensor_get(g, r * (wa + wb) + wa + j));
                }
            }
            grad_accumulate(tape, na, ga);
            grad_accumulate(tape, nb, gb);
            break;
        }
        case KAZE_TAPE_SUM:
        case KAZE_TAPE_MEAN: {
            kaze_tensor_t *dx = kaze_tensor_alloc(arena, KAZE_DTYPE_F32,
                                                  node->a->rank, node->a->shape);
            int64_t cnt = kaze_tensor_numel(node->a);
            double v = (double)kaze_tensor_get(g, 0);
            int64_t k;
            if (dx == NULL) {
                return false;
            }
            if (node->op == KAZE_TAPE_MEAN && cnt > 0) {
                v /= (double)cnt;
            }
            for (k = 0; k < cnt; k++) {
                kaze_tensor_set(dx, k, (kaze_float_t)v);
            }
            grad_accumulate(tape, na, dx);
            break;
        }
        case KAZE_TAPE_SCALE: {
            kaze_tensor_t *dx = kaze_tensor_alloc(arena, KAZE_DTYPE_F32,
                                                  node->a->rank, node->a->shape);
            int64_t cnt = kaze_tensor_numel(node->a);
            int64_t k;
            if (dx == NULL) {
                return false;
            }
            for (k = 0; k < cnt; k++) {
                kaze_tensor_set(dx, k, (kaze_float_t)((double)kaze_tensor_get(g, k) * (double)node->eps));
            }
            grad_accumulate(tape, na, dx);
            break;
        }
        case KAZE_TAPE_EMBEDDING: {
            int64_t vocab = node->a->shape[0];
            int64_t width = node->a->shape[1];
            int64_t rows = kaze_tensor_numel(node->b);
            kaze_tensor_t *dt = kaze_tensor_zeros(arena, KAZE_DTYPE_F32,
                                                  node->a->rank, node->a->shape);
            int64_t r, j;
            if (dt == NULL) {
                return false;
            }
            for (r = 0; r < rows; r++) {
                int64_t id = (int64_t)kaze_tensor_get(node->b, r);
                if (id < 0 || id >= vocab) {
                    continue;
                }
                for (j = 0; j < width; j++) {
                    kaze_tensor_set(dt, id * width + j,
                                    (kaze_float_t)((double)kaze_tensor_get(dt, id * width + j) +
                                                   (double)kaze_tensor_get(g, r * width + j)));
                }
            }
            grad_accumulate(tape, na, dt);
            break;
        }
        case KAZE_TAPE_DROPOUT: {
            kaze_tensor_t *dx = kaze_tensor_alloc(arena, KAZE_DTYPE_F32,
                                                  node->a->rank, node->a->shape);
            int64_t cnt = kaze_tensor_numel(node->a);
            int64_t k;
            if (dx == NULL || node->c == NULL) {
                return false;
            }
            for (k = 0; k < cnt; k++) {
                kaze_tensor_set(dx, k, (kaze_float_t)((double)kaze_tensor_get(g, k) *
                                                      (double)kaze_tensor_get(node->c, k)));
            }
            grad_accumulate(tape, na, dx);
            break;
        }
        case KAZE_TAPE_BATCH_NORM: {
            const kaze_tensor_t *x = node->a;
            const kaze_tensor_t *gamma = node->b;
            kaze_tensor_t *dx = kaze_tensor_alloc(arena, KAZE_DTYPE_F32,
                                                  x->rank, x->shape);
            kaze_tensor_t *dg = kaze_tensor_zeros(arena, KAZE_DTYPE_F32,
                                                  gamma->rank, gamma->shape);
            int64_t rows = x->shape[0];
            int64_t width = x->shape[1];
            int64_t b2, d2;
            if (dx == NULL || dg == NULL) {
                return false;
            }
            for (d2 = 0; d2 < width; d2++) {
                double mean = 0.0, var = 0.0, inv, gsum = 0.0, gxhat = 0.0;
                double gv = (double)kaze_tensor_get(gamma, d2);
                for (b2 = 0; b2 < rows; b2++) {
                    mean += (double)kaze_tensor_get(x, b2 * width + d2);
                }
                mean /= (double)rows;
                for (b2 = 0; b2 < rows; b2++) {
                    double v = (double)kaze_tensor_get(x, b2 * width + d2) - mean;
                    var += v * v;
                }
                var /= (double)rows;
                inv = 1.0 / sqrt(var + (double)node->eps);
                for (b2 = 0; b2 < rows; b2++) {
                    double xhat = ((double)kaze_tensor_get(x, b2 * width + d2) - mean) * inv;
                    double dy = (double)kaze_tensor_get(g, b2 * width + d2);
                    gsum += dy;
                    gxhat += dy * xhat;
                }
                for (b2 = 0; b2 < rows; b2++) {
                    double xhat = ((double)kaze_tensor_get(x, b2 * width + d2) - mean) * inv;
                    double dy = (double)kaze_tensor_get(g, b2 * width + d2);
                    double val = gv * inv * ((double)rows * dy - gsum - xhat * gxhat) / (double)rows;
                    kaze_tensor_set(dx, b2 * width + d2, (kaze_float_t)val);
                    kaze_tensor_set(dg, d2, (kaze_float_t)((double)kaze_tensor_get(dg, d2) + dy * xhat));
                }
            }
            grad_accumulate(tape, na, dx);
            grad_accumulate(tape, tape_find(tape, gamma), dg);
            {
                kaze_tensor_t *db = kaze_tensor_zeros(arena, KAZE_DTYPE_F32,
                                                      node->c->rank, node->c->shape);
                if (db == NULL) {
                    return false;
                }
                for (d2 = 0; d2 < width; d2++) {
                    double s = 0.0;
                    for (b2 = 0; b2 < rows; b2++) {
                        s += (double)kaze_tensor_get(g, b2 * width + d2);
                    }
                    kaze_tensor_set(db, d2, (kaze_float_t)s);
                }
                grad_accumulate(tape, tape_find(tape, node->c), db);
            }
            break;
        }
        case KAZE_TAPE_IM2COL: {
            const kaze_tensor_t *x = node->a;
            kaze_tensor_t *dx = kaze_tensor_zeros(arena, KAZE_DTYPE_F32, x->rank, x->shape);
            int64_t B = x->shape[0], C = x->shape[1], H = x->shape[2], W = x->shape[3];
            int64_t kh = node->i0, kw = node->i1, stride = node->i2, pad = node->i3;
            int64_t OH = (H + 2 * pad - kh) / stride + 1;
            int64_t OW = (W + 2 * pad - kw) / stride + 1;
            int64_t b2, c2, oh, ow, i2, j2;
            if (dx == NULL) {
                return false;
            }
            if (kaze_gpu_want(kaze_tensor_numel(x))) {
                if (kaze_gpu_hooks.col2im != NULL &&
                    kaze_gpu_hooks.col2im((const float *)g->data, (float *)dx->data,
                                          B, C, H, W, kh, kw, stride, pad,
                                          OH, OW) == 0) {
                    kaze_gpu_trace("col2im");
                    grad_accumulate(tape, na, dx);
                    break;
                }
                kaze_gpu_fallback("col2im");
            }
            for (b2 = 0; b2 < B; b2++) {
                for (oh = 0; oh < OH; oh++) {
                    for (ow = 0; ow < OW; ow++) {
                        int64_t row = (b2 * OH + oh) * OW + ow;
                        for (c2 = 0; c2 < C; c2++) {
                            for (i2 = 0; i2 < kh; i2++) {
                                for (j2 = 0; j2 < kw; j2++) {
                                    int64_t y = oh * stride + i2 - pad;
                                    int64_t z = ow * stride + j2 - pad;
                                    if (y < 0 || y >= H || z < 0 || z >= W) {
                                        continue;
                                    }
                                    kaze_tensor_set(dx, ((b2 * C + c2) * H + y) * W + z,
                                                    (kaze_float_t)((double)kaze_tensor_get(dx, ((b2 * C + c2) * H + y) * W + z) +
                                                                   (double)kaze_tensor_get(g, row * (C * kh * kw) + (c2 * kh + i2) * kw + j2)));
                                }
                            }
                        }
                    }
                }
            }
            grad_accumulate(tape, na, dx);
            break;
        }
        case KAZE_TAPE_MAXPOOL2D: {
            const kaze_tensor_t *x = node->a;
            kaze_tensor_t *dx = kaze_tensor_zeros(arena, KAZE_DTYPE_F32, x->rank, x->shape);
            int64_t B = x->shape[0], C = x->shape[1], H = x->shape[2], W = x->shape[3];
            int64_t k = node->i0, stride = node->i1;
            int64_t OH = (H - k) / stride + 1, OW = (W - k) / stride + 1;
            int64_t b2, c2, oh, ow, i2, j2;
            if (dx == NULL) {
                return false;
            }
            if (kaze_gpu_want(kaze_tensor_numel(x))) {
                if (kaze_gpu_hooks.maxpool_backward != NULL &&
                    kaze_gpu_hooks.maxpool_backward((const float *)x->data,
                                                    (const float *)g->data,
                                                    (float *)dx->data,
                                                    B, C, H, W, k, stride,
                                                    OH, OW) == 0) {
                    kaze_gpu_trace("maxpool_backward");
                    grad_accumulate(tape, na, dx);
                    break;
                }
                kaze_gpu_fallback("maxpool_backward");
            }
            for (b2 = 0; b2 < B; b2++) {
                for (c2 = 0; c2 < C; c2++) {
                    for (oh = 0; oh < OH; oh++) {
                        for (ow = 0; ow < OW; ow++) {
                            double best = -HUGE_VAL;
                            int64_t by = 0, bz = 0;
                            for (i2 = 0; i2 < k; i2++) {
                                for (j2 = 0; j2 < k; j2++) {
                                    double v = (double)kaze_tensor_get(x, ((b2 * C + c2) * H + (oh * stride + i2)) * W + (ow * stride + j2));
                                    if (v > best) {
                                        best = v;
                                        by = oh * stride + i2;
                                        bz = ow * stride + j2;
                                    }
                                }
                            }
                            kaze_tensor_set(dx, ((b2 * C + c2) * H + by) * W + bz,
                                            (kaze_float_t)((double)kaze_tensor_get(dx, ((b2 * C + c2) * H + by) * W + bz) +
                                                           (double)kaze_tensor_get(g, ((b2 * C + c2) * OH + oh) * OW + ow)));
                        }
                    }
                }
            }
            grad_accumulate(tape, na, dx);
            break;
        }
        case KAZE_TAPE_AVGPOOL2D: {
            const kaze_tensor_t *x = node->a;
            kaze_tensor_t *dx = kaze_tensor_zeros(arena, KAZE_DTYPE_F32, x->rank, x->shape);
            int64_t B = x->shape[0], C = x->shape[1], H = x->shape[2], W = x->shape[3];
            int64_t k = node->i0, stride = node->i1;
            int64_t OH = (H - k) / stride + 1, OW = (W - k) / stride + 1;
            int64_t b2, c2, oh, ow, i2, j2;
            double share = 1.0 / (double)(k * k);
            if (dx == NULL) {
                return false;
            }
            for (b2 = 0; b2 < B; b2++) {
                for (c2 = 0; c2 < C; c2++) {
                    for (oh = 0; oh < OH; oh++) {
                        for (ow = 0; ow < OW; ow++) {
                            double gv = (double)kaze_tensor_get(g, ((b2 * C + c2) * OH + oh) * OW + ow) * share;
                            for (i2 = 0; i2 < k; i2++) {
                                for (j2 = 0; j2 < k; j2++) {
                                    int64_t p = ((b2 * C + c2) * H + (oh * stride + i2)) * W + (ow * stride + j2);
                                    kaze_tensor_set(dx, p, (kaze_float_t)((double)kaze_tensor_get(dx, p) + gv));
                                }
                            }
                        }
                    }
                }
            }
            grad_accumulate(tape, na, dx);
            break;
        }
        case KAZE_TAPE_MATMUL_FROZEN: {
            kaze_tensor_t *x = (kaze_tensor_t *)node->a;
            const kaze_tensor_t *w = node->b;
            int64_t rows = g->shape[0];
            int64_t outs = g->shape[1];
            int64_t depth = w->shape[1];
            kaze_tensor_t *dx;
            float *row = NULL;
            int64_t i, j, d2;

            dx = kaze_tensor_alloc(arena, KAZE_DTYPE_F32, x->rank, x->shape);
            if (dx == NULL) {
                return false;
            }
            for (i = 0; i < (int64_t)kaze_tensor_numel(dx); i++) {
                kaze_tensor_set(dx, i, (kaze_float_t)0.0);
            }
            if (w->dtype != KAZE_DTYPE_F32) {
                row = (float *)malloc((size_t)depth * sizeof(float));
                if (row == NULL) {
                    return false;
                }
            }
            for (i = 0; i < rows; i++) {
                for (j = 0; j < outs; j++) {
                    double dy = (double)kaze_tensor_get(g, i * outs + j);
                    if (dy == 0.0) {
                        continue;
                    }
                    if (w->dtype == KAZE_DTYPE_F32) {
                        const float *wrow = (const float *)w->data + j * depth;
                        for (d2 = 0; d2 < depth; d2++) {
                            kaze_tensor_set(dx, i * depth + d2,
                                            (kaze_float_t)((double)kaze_tensor_get(dx, i * depth + d2) +
                                                           dy * (double)wrow[d2]));
                        }
                    } else {
                        kaze_quant_dequant_row(w, j, row, depth);
                        for (d2 = 0; d2 < depth; d2++) {
                            kaze_tensor_set(dx, i * depth + d2,
                                            (kaze_float_t)((double)kaze_tensor_get(dx, i * depth + d2) +
                                                           dy * (double)row[d2]));
                        }
                    }
                }
            }
            if (row != NULL) {
                free(row);
            }
            grad_accumulate(tape, na, dx);
            break;
        }
        case KAZE_TAPE_NEG: {
            kaze_tensor_t *dx = kaze_tensor_scale(arena, g, -1.0f);
            if (dx == NULL) {
                return false;
            }
            grad_accumulate(tape, na, dx);
            break;
        }
        case KAZE_TAPE_DIV: {
            kaze_tensor_t *ga = kaze_tensor_div(arena, g, node->b);
            kaze_tensor_t *b2 = kaze_tensor_mul(arena, node->b, node->b);
            kaze_tensor_t *num = kaze_tensor_mul(arena, g, node->a);
            kaze_tensor_t *gb = num != NULL && b2 != NULL
                ? kaze_tensor_scale(arena, kaze_tensor_div(arena, num, b2), -1.0f)
                : NULL;
            ga = ga != NULL ? unbroadcast_sum(arena, ga, node->a) : NULL;
            gb = gb != NULL ? unbroadcast_sum(arena, gb, node->b) : NULL;
            if (ga == NULL || gb == NULL) {
                return false;
            }
            grad_accumulate(tape, na, ga);
            grad_accumulate(tape, nb, gb);
            break;
        }
        case KAZE_TAPE_EXP: {
            kaze_tensor_t *dx = kaze_tensor_mul(arena, g, node->out);
            if (dx == NULL) {
                return false;
            }
            grad_accumulate(tape, na, dx);
            break;
        }
        case KAZE_TAPE_LOG: {
            kaze_tensor_t *dx = kaze_tensor_div(arena, g, node->a);
            if (dx == NULL) {
                return false;
            }
            grad_accumulate(tape, na, dx);
            break;
        }
        case KAZE_TAPE_SQRT: {
            kaze_tensor_t *dx = kaze_tensor_scale(arena,
                kaze_tensor_div(arena, g, node->out), 0.5f);
            if (dx == NULL) {
                return false;
            }
            grad_accumulate(tape, na, dx);
            break;
        }
        case KAZE_TAPE_POW: {
            kaze_tensor_t *d = kaze_tensor_pow(arena, node->a, node->eps - 1.0f);
            kaze_tensor_t *dx = d != NULL
                ? kaze_tensor_scale(arena, kaze_tensor_mul(arena, g, d), node->eps)
                : NULL;
            if (dx == NULL) {
                return false;
            }
            grad_accumulate(tape, na, dx);
            break;
        }
        case KAZE_TAPE_TANH: {
            kaze_tensor_t *dx = kaze_tensor_alloc(arena, KAZE_DTYPE_F32,
                                                  node->a->rank, node->a->shape);
            int64_t cnt = kaze_tensor_numel(node->a), k;
            if (dx == NULL) {
                return false;
            }
            for (k = 0; k < cnt; k++) {
                double y = (double)kaze_tensor_get(node->out, k);
                kaze_tensor_set(dx, k, (kaze_float_t)((double)kaze_tensor_get(g, k) *
                                                      (1.0 - y * y)));
            }
            grad_accumulate(tape, na, dx);
            break;
        }
        case KAZE_TAPE_SIGMOID: {
            kaze_tensor_t *dx = kaze_tensor_alloc(arena, KAZE_DTYPE_F32,
                                                  node->a->rank, node->a->shape);
            int64_t cnt = kaze_tensor_numel(node->a), k;
            if (dx == NULL) {
                return false;
            }
            for (k = 0; k < cnt; k++) {
                double y = (double)kaze_tensor_get(node->out, k);
                kaze_tensor_set(dx, k, (kaze_float_t)((double)kaze_tensor_get(g, k) *
                                                      y * (1.0 - y)));
            }
            grad_accumulate(tape, na, dx);
            break;
        }
        case KAZE_TAPE_SIN: {
            kaze_tensor_t *d = kaze_tensor_cos(arena, node->a);
            kaze_tensor_t *dx = d != NULL ? kaze_tensor_mul(arena, g, d) : NULL;
            if (dx == NULL) {
                return false;
            }
            grad_accumulate(tape, na, dx);
            break;
        }
        case KAZE_TAPE_COS: {
            kaze_tensor_t *d = kaze_tensor_sin(arena, node->a);
            kaze_tensor_t *dx = d != NULL
                ? kaze_tensor_scale(arena, kaze_tensor_mul(arena, g, d), -1.0f)
                : NULL;
            if (dx == NULL) {
                return false;
            }
            grad_accumulate(tape, na, dx);
            break;
        }
        case KAZE_TAPE_CLAMP: {
            kaze_tensor_t *dx = kaze_tensor_alloc(arena, KAZE_DTYPE_F32,
                                                  node->a->rank, node->a->shape);
            int64_t cnt = kaze_tensor_numel(node->a), k;
            if (dx == NULL) {
                return false;
            }
            for (k = 0; k < cnt; k++) {
                double v = (double)kaze_tensor_get(node->a, k);
                kaze_tensor_set(dx, k, v < (double)node->lo || v > (double)node->hi
                                        ? (kaze_float_t)0.0
                                        : kaze_tensor_get(g, k));
            }
            grad_accumulate(tape, na, dx);
            break;
        }
        case KAZE_TAPE_SUM_AXIS:
        case KAZE_TAPE_MEAN_AXIS:
        case KAZE_TAPE_MAX_AXIS: {
            kaze_tensor_t *dx = axis_backward(arena, node->a, g, node->i0,
                node->op == KAZE_TAPE_MAX_AXIS ? 2 : (node->op == KAZE_TAPE_MEAN_AXIS ? 1 : 0));
            if (dx == NULL) {
                return false;
            }
            grad_accumulate(tape, na, dx);
            break;
        }
        case KAZE_TAPE_BCE_LOGITS: {
            kaze_tensor_t *dx;
            int64_t cnt = kaze_tensor_numel(node->a), k;
            double gs = cnt > 0 ? (double)kaze_tensor_get(g, 0) / (double)cnt : 0.0;
            dx = kaze_tensor_alloc(arena, KAZE_DTYPE_F32, node->a->rank, node->a->shape);
            if (dx == NULL) {
                return false;
            }
            for (k = 0; k < cnt; k++) {
                double z = (double)kaze_tensor_get(node->a, k);
                double t = (double)kaze_tensor_get(node->b, k);
                double sig = z >= 0.0 ? 1.0 / (1.0 + exp(-z))
                                     : exp(z) / (1.0 + exp(z));
                kaze_tensor_set(dx, k, (kaze_float_t)(gs * (sig - t)));
            }
            grad_accumulate(tape, na, dx);
            break;
        }
        case KAZE_TAPE_HUBER: {
            kaze_tensor_t *dx;
            int64_t cnt = kaze_tensor_numel(node->a), k;
            double gs = cnt > 0 ? (double)kaze_tensor_get(g, 0) / (double)cnt : 0.0;
            dx = kaze_tensor_alloc(arena, KAZE_DTYPE_F32, node->a->rank, node->a->shape);
            if (dx == NULL) {
                return false;
            }
            for (k = 0; k < cnt; k++) {
                double d = (double)kaze_tensor_get(node->a, k) -
                           (double)kaze_tensor_get(node->b, k);
                double ad = fabs(d);
                double slope = ad <= (double)node->eps
                    ? d : ((double)node->eps * (d < 0.0 ? -1.0 : 1.0));
                kaze_tensor_set(dx, k, (kaze_float_t)(gs * slope));
            }
            grad_accumulate(tape, na, dx);
            break;
        }
        case KAZE_TAPE_GATHER: {
            kaze_tensor_t *zero = kaze_tensor_zeros(arena, KAZE_DTYPE_F32,
                                                    node->a->rank, node->a->shape);
            kaze_tensor_t *dx = zero != NULL
                ? kaze_tensor_scatter_add(arena, zero, node->b, g, node->i0)
                : NULL;
            if (dx == NULL) {
                return false;
            }
            grad_accumulate(tape, na, dx);
            break;
        }
        case KAZE_TAPE_SCATTER_ADD: {
            kaze_tensor_t *dsrc = kaze_tensor_gather(arena, g, node->b, node->i0);
            if (dsrc == NULL) {
                return false;
            }
            grad_accumulate(tape, na, g);
            grad_accumulate(tape, tape_find(tape, node->c), dsrc);
            break;
        }
        case KAZE_TAPE_ROPE: {
            kaze_tensor_t *dx = rope_backward(arena, node->a, g, node->i0,
                                              node->i1, node->off, node->eps);
            if (dx == NULL) {
                return false;
            }
            grad_accumulate(tape, na, dx);
            break;
        }
        case KAZE_TAPE_SLICE_LAST: {
            kaze_tensor_t *dx = kaze_tensor_zeros(arena, KAZE_DTYPE_F32,
                                                  node->a->rank, node->a->shape);
            int64_t width = node->a->shape[node->a->rank - 1];
            int64_t rows = width == 0 ? 0 : kaze_tensor_numel(node->a) / width;
            int64_t ow = node->out->shape[node->out->rank - 1];
            int64_t r, j;
            if (dx == NULL) {
                return false;
            }
            for (r = 0; r < rows; r++) {
                for (j = 0; j < ow; j++) {
                    kaze_tensor_set(dx, r * width + node->i0 + j,
                                    kaze_tensor_get(g, r * ow + j));
                }
            }
            grad_accumulate(tape, na, dx);
            break;
        }
        case KAZE_TAPE_CAST: {
            kaze_tensor_t *dx = kaze_tensor_copy(arena, g);
            if (dx == NULL) {
                return false;
            }
            grad_accumulate(tape, na, dx);
            break;
        }
        case KAZE_TAPE_MASKED_FILL: {
            kaze_tensor_t *dx = masked_fill_backward(arena, node->a, node->b, g);
            if (dx == NULL) {
                return false;
            }
            grad_accumulate(tape, na, dx);
            break;
        }
        case KAZE_TAPE_CONV1D:
            if (!conv1d_backward(tape, node, g)) {
                return false;
            }
            break;
        case KAZE_TAPE_CONV_TRANSPOSE2D:
            if (!conv_transpose2d_backward(tape, node, g)) {
                return false;
            }
            break;
        case KAZE_TAPE_MATMUL_T: {
            kaze_tensor_t *ga;
            kaze_tensor_t *gb;
            kaze_tensor_t *gt;
            ga = kaze_tensor_matmul(arena, g, node->b);
            if (ga != NULL) {
                ga = unbroadcast_sum(arena, ga, node->a);
            }
            gt = kaze_tensor_transpose(arena, g, g->rank - 2, g->rank - 1);
            gb = gt != NULL ? kaze_tensor_matmul(arena, gt, node->a) : NULL;
            if (gb != NULL) {
                gb = unbroadcast_sum(arena, gb, node->b);
            }
            if (ga == NULL || gb == NULL) {
                return false;
            }
            grad_accumulate(tape, na, ga);
            grad_accumulate(tape, nb, gb);
            break;
        }
        case KAZE_TAPE_LEAF:
            break;
        default:
            break;
        }
    }
    return true;
}

const kaze_tensor_t *kaze_tape_grad(const kaze_tape_t *tape, const kaze_tensor_t *leaf)
{
    size_t i;

    if (tape == NULL || leaf == NULL) {
        return NULL;
    }
    for (i = tape->count; i > 0; i--) {
        if (tape->nodes[i - 1].out == leaf) {
            return tape->nodes[i - 1].grad;
        }
    }
    return NULL;
}

/* ------------------------------------------------------------------------- */
/* AdamW                                                                      */
/* ------------------------------------------------------------------------- */

bool kaze_opt_adamw(kaze_tensor_t *leaf, const kaze_tensor_t *grad,
                    kaze_tensor_t *m, kaze_tensor_t *v, float lr,
                    float beta1, float beta2, float eps,
                    float weight_decay, int64_t step)
{
    int64_t i, n;
    double b1c, b2c;

    if (leaf == NULL || grad == NULL || m == NULL || v == NULL ||
        !kaze_tensor_same_shape(leaf, grad) ||
        !kaze_tensor_same_shape(leaf, m) || !kaze_tensor_same_shape(leaf, v)) {
        tape_fail("AdamW needs four tensors of the same shape");
        return false;
    }
    if (step < 1) {
        tape_fail("AdamW step must start at 1");
        return false;
    }
    n = kaze_tensor_numel(leaf);
    /* Metal AdamW keeps p, m and v in place. Same three-argument arithmetic as
     * the loop below; a failure falls through to it. */
    if (kaze_gpu_active() &&
        n >= KAZE_GPU_MIN_ELEMS &&
        kaze_gpu_hooks.adamw != NULL &&
        leaf->dtype == KAZE_DTYPE_F32 && grad->dtype == KAZE_DTYPE_F32 &&
        m->dtype == KAZE_DTYPE_F32 && v->dtype == KAZE_DTYPE_F32 &&
        kaze_gpu_hooks.adamw((float *)leaf->data, (const float *)grad->data,
                             (float *)m->data, (float *)v->data, n,
                             lr, beta1, beta2, eps, weight_decay, step) == 0) {
        kaze_gpu_trace("adamw");
        return true;
    }
    b1c = 1.0 - pow((double)beta1, (double)step);
    b2c = 1.0 - pow((double)beta2, (double)step);
    for (i = 0; i < n; i++) {
        double g = (double)kaze_tensor_get(grad, i);
        double mi = (double)beta1 * (double)kaze_tensor_get(m, i) + (1.0 - (double)beta1) * g;
        double vi = (double)beta2 * (double)kaze_tensor_get(v, i) + (1.0 - (double)beta2) * g * g;
        double mh = mi / b1c;
        double vh = vi / b2c;
        double p = (double)kaze_tensor_get(leaf, i);
        double update = mh / (sqrt(vh) + (double)eps) + (double)weight_decay * p;
        kaze_tensor_set(m, i, (kaze_float_t)mi);
        kaze_tensor_set(v, i, (kaze_float_t)vi);
        kaze_tensor_set(leaf, i, (kaze_float_t)(p - (double)lr * update));
    }
    return true;
}


/* Plan 19.9: mixed-precision AdamW.  `grad_lowp` may be f16/bf16; it is read
 * through kaze_tensor_get (which widens), scaled by 1/loss_scale, and checked
 * for non-finite values before any state is touched.  A skipped step returns
 * false and leaves master/m/v/param unchanged, which is how dynamic loss
 * scaling recovers instead of poisoning the run. */
bool kaze_opt_adamw_amp(kaze_tensor_t *master, kaze_tensor_t *param_lowp,
                        const kaze_tensor_t *grad_lowp,
                        kaze_tensor_t *m, kaze_tensor_t *v,
                        float loss_scale, float lr, float beta1, float beta2,
                        float eps, float weight_decay, int64_t step)
{
    int64_t i, n;
    double b1c, b2c, scale;

    if (master == NULL || param_lowp == NULL || grad_lowp == NULL ||
        m == NULL || v == NULL ||
        !kaze_tensor_same_shape(master, grad_lowp) ||
        !kaze_tensor_same_shape(master, param_lowp) ||
        !kaze_tensor_same_shape(master, m) ||
        !kaze_tensor_same_shape(master, v)) {
        tape_fail("AdamW AMP needs master, low-precision parameter, gradient and moments of one shape");
        return false;
    }
    if (step < 1) {
        tape_fail("AdamW AMP step must start at 1");
        return false;
    }
    n = kaze_tensor_numel(master);
    scale = (loss_scale > 0.0f) ? (1.0 / (double)loss_scale) : 1.0;
    for (i = 0; i < n; i++) {
        double g = (double)kaze_tensor_get(grad_lowp, i) * scale;
        if (!isfinite(g)) {
            return false;
        }
    }
    b1c = 1.0 - pow((double)beta1, (double)step);
    b2c = 1.0 - pow((double)beta2, (double)step);
    for (i = 0; i < n; i++) {
        double g = (double)kaze_tensor_get(grad_lowp, i) * scale;
        double mi = (double)beta1 * (double)kaze_tensor_get(m, i) + (1.0 - (double)beta1) * g;
        double vi = (double)beta2 * (double)kaze_tensor_get(v, i) + (1.0 - (double)beta2) * g * g;
        double mh = mi / b1c;
        double vh = vi / b2c;
        double p = (double)kaze_tensor_get(master, i);
        double update = mh / (sqrt(vh) + (double)eps) + (double)weight_decay * p;
        kaze_tensor_set(m, i, (kaze_float_t)mi);
        kaze_tensor_set(v, i, (kaze_float_t)vi);
        kaze_tensor_set(master, i, (kaze_float_t)(p - (double)lr * update));
        kaze_tensor_set(param_lowp, i, kaze_tensor_get(master, i));
    }
    return true;
}

bool kaze_grad_accum_zero(kaze_tensor_t *acc)
{
    int64_t i, n;

    if (acc == NULL) {
        tape_fail("grad_accum_zero needs an accumulation buffer");
        return false;
    }
    n = kaze_tensor_numel(acc);
    for (i = 0; i < n; i++) {
        kaze_tensor_set(acc, i, (kaze_float_t)0.0);
    }
    return true;
}

bool kaze_grad_accum_add(kaze_tensor_t *acc, const kaze_tensor_t *grad)
{
    int64_t i, n;

    if (acc == NULL || grad == NULL || !kaze_tensor_same_shape(acc, grad)) {
        tape_fail("grad_accum_add needs two tensors of the same shape");
        return false;
    }
    n = kaze_tensor_numel(acc);
    for (i = 0; i < n; i++) {
        kaze_tensor_set(acc, i, (kaze_float_t)((double)kaze_tensor_get(acc, i) +
                                               (double)kaze_tensor_get(grad, i)));
    }
    return true;
}

bool kaze_grad_accum_scale(kaze_tensor_t *acc, float inv_steps)
{
    int64_t i, n;

    if (acc == NULL) {
        tape_fail("grad_accum_scale needs an accumulation buffer");
        return false;
    }
    n = kaze_tensor_numel(acc);
    for (i = 0; i < n; i++) {
        kaze_tensor_set(acc, i, (kaze_float_t)((double)kaze_tensor_get(acc, i) *
                                               (double)inv_steps));
    }
    return true;
}
