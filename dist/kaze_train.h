/* kaze_train.h -- Plan 19: the training surface for emitted Kaze programs.
 *
 * This header is included at the END of the tensor preamble, so every helper it
 * uses (kz_tensor_wrap, kz_num, kz_bool, kz_f32, kz_tensor_dims,
 * kz_tensor_make, kz_tensor_scratch) already exists. Everything here is
 * static-inline: a generated program links the existing tensor runtime and
 * needs no extra translation unit.
 *
 * Two arenas, two lifetimes:
 *   kz_tensor_scratch()  activations, tape nodes, gradients -- reset per step
 *   kz_param_scratch()   weights, biases, AdamW moments     -- live for the run
 */
#ifndef KAZE_TRAIN_H
#define KAZE_TRAIN_H

/* ------------------------------------------------------------------------- */
/* Persistent parameter arena                                                 */
/* ------------------------------------------------------------------------- */

/* Defined once in kaze_autograd.c.  Module units compile separately and see
 * KZ_GLOBAL as `extern`; the definitions have to live in a runtime TU so a
 * program whose main unit never includes this header still links. */
extern kaze_arena_t kz_param_arena;
extern int kz_param_arena_ready;

KZ_MAYBE_UNUSED static kaze_arena_t *kz_param_scratch(void)
{
    if (kz_param_arena_ready == 0) {
        kz_param_arena_ready = 1;
        if (!kaze_arena_init_heap(&kz_param_arena, (size_t)8 * 1024 * 1024)) {
            fprintf(stderr, "E_KAZE_OOM: cannot reserve the parameter arena\n");
            KZ_EXIT(70);
        }
    }
    return &kz_param_arena;
}

/* Parameters are ordinary tensors that happen to live in the parameter arena,
 * so every existing tensor op (matmul, add_bias, GGUF views) accepts them. */
KZ_MAYBE_UNUSED static kaze_tensor_t *kz_param_zeros_of(KzValue shape)
{
    int64_t dims[KAZE_TENSOR_MAX_DIMS];
    int rank = kz_tensor_dims(shape, dims);
    if (rank == 0) {
        return NULL;
    }
    return kaze_tensor_zeros(kz_param_scratch(), KAZE_DTYPE_F32, rank, dims);
}

/* Plan 19.9: a low-precision parameter/master pair.  The low-precision tensor
 * lives in the parameter arena so tensor_step() never releases it. */
KZ_MAYBE_UNUSED static kaze_tensor_t *kz_param_lowp_from(const kaze_tensor_t *src, int dtype)
{
    kaze_tensor_t *t;
    int64_t i, n;
    if (src == NULL || (dtype != KAZE_DTYPE_F16 && dtype != KAZE_DTYPE_BF16)) {
        return NULL;
    }
    t = kaze_tensor_zeros(kz_param_scratch(), (kaze_dtype_t)dtype, src->rank, src->shape);
    if (t == NULL) {
        return NULL;
    }
    n = kaze_tensor_numel(src);
    for (i = 0; i < n; i++) {
        kaze_tensor_set(t, i, kaze_tensor_get(src, i));
    }
    return t;
}

KZ_MAYBE_UNUSED static kaze_tensor_t *kz_param_lowp_of(KzValue shape, int dtype)
{
    int64_t dims[KAZE_TENSOR_MAX_DIMS];
    int rank = kz_tensor_dims(shape, dims);
    if (rank == 0 ||
        (dtype != KAZE_DTYPE_F16 && dtype != KAZE_DTYPE_BF16)) {
        return NULL;
    }
    return kaze_tensor_zeros(kz_param_scratch(), (kaze_dtype_t)dtype, rank, dims);
}

KZ_MAYBE_UNUSED static kaze_tensor_t *kz_param_from(KzValue values, KzValue shape)
{
    kaze_tensor_t *tmp = kz_tensor_make(values, shape);
    if (tmp == NULL) {
        return NULL;
    }
    return kaze_tensor_copy(kz_param_scratch(), tmp);
}

/* ------------------------------------------------------------------------- */
/* PCG32 -- deterministic seeding for init, dropout and dataset shuffles      */
/* ------------------------------------------------------------------------- */

extern uint64_t kz_pcg_state;
extern uint64_t kz_pcg_inc;

KZ_MAYBE_UNUSED static uint32_t kz_pcg_next(void)
{
    uint64_t old = kz_pcg_state;
    uint32_t xorshifted;
    uint32_t rot;
    kz_pcg_state = old * 6364136223846793005ULL + kz_pcg_inc;
    xorshifted = (uint32_t)(((old >> 18u) ^ old) >> 27u);
    rot = (uint32_t)(old >> 59u);
    return (xorshifted >> rot) | (xorshifted << ((-rot) & 31));
}

KZ_MAYBE_UNUSED static void kz_pcg_seed(double seed)
{
    uint64_t s = (uint64_t)seed;
    kz_pcg_state = 0;
    kz_pcg_inc = (s << 1u) | 1u;
    (void)kz_pcg_next();
    kz_pcg_state += s;
    (void)kz_pcg_next();
}

KZ_MAYBE_UNUSED static double kz_pcg_uniform(void)
{
    return (double)kz_pcg_next() / 4294967296.0;
}

/* Box-Muller. One normal per call from two uniforms; seeded, so reproducible. */
KZ_MAYBE_UNUSED static double kz_pcg_gauss(void)
{
    double u1 = kz_pcg_uniform();
    double u2 = kz_pcg_uniform();
    if (u1 < 1e-12) {
        u1 = 1e-12;
    }
    return sqrt(-2.0 * log(u1)) * cos(6.283185307179586 * u2);
}

KZ_MAYBE_UNUSED static kaze_tensor_t *kz_param_randn_of(KzValue shape, double mean,
                                                        double std, double seed)
{
    kaze_tensor_t *t = kz_param_zeros_of(shape);
    int64_t i, n;
    if (t == NULL) {
        return NULL;
    }
    kz_pcg_seed(seed);
    n = kaze_tensor_numel(t);
    for (i = 0; i < n; i++) {
        kaze_tensor_set(t, i, (kaze_float_t)(mean + std * kz_pcg_gauss()));
    }
    return t;
}

/* Glorot/Xavier uniform over fan_in + fan_out, the PyTorch default for Linear. */
KZ_MAYBE_UNUSED static kaze_tensor_t *kz_param_xavier_of(KzValue shape, double seed)
{
    kaze_tensor_t *t = kz_param_zeros_of(shape);
    int64_t i, n;
    double fan_in, fan_out, bound;
    if (t == NULL) {
        return NULL;
    }
    fan_in = (double)t->shape[0];
    fan_out = (t->rank >= 2) ? (double)t->shape[1] : 1.0;
    bound = sqrt(6.0 / (fan_in + fan_out));
    kz_pcg_seed(seed);
    n = kaze_tensor_numel(t);
    for (i = 0; i < n; i++) {
        kaze_tensor_set(t, i, (kaze_float_t)((kz_pcg_uniform() * 2.0 - 1.0) * bound));
    }
    return t;
}

/* Kaiming/he normal over fan_in (PyTorch's kaiming_uniform_ with a=sqrt(5)). */
KZ_MAYBE_UNUSED static kaze_tensor_t *kz_param_kaiming_of(KzValue shape, double seed)
{
    kaze_tensor_t *t = kz_param_zeros_of(shape);
    int64_t i, n;
    double fan_in, bound;
    if (t == NULL) {
        return NULL;
    }
    fan_in = (double)t->shape[0];
    if (fan_in < 1.0) {
        fan_in = 1.0;
    }
    bound = sqrt(6.0 / fan_in);
    kz_pcg_seed(seed);
    n = kaze_tensor_numel(t);
    for (i = 0; i < n; i++) {
        kaze_tensor_set(t, i, (kaze_float_t)((kz_pcg_uniform() * 2.0 - 1.0) * bound));
    }
    return t;
}

/* ------------------------------------------------------------------------- */
/* Tape handles and optimizers                                                */
/* ------------------------------------------------------------------------- */

KZ_MAYBE_UNUSED static inline KzValue kz_tape_wrap(kaze_tape_t *t)
{
    union { kaze_tape_t *p; size_t u; } c;
    c.p = t;
    return kz_num((kaze_float_t)c.u);
}

KZ_MAYBE_UNUSED static inline kaze_tape_t *kz_tape_unwrap(KzValue v)
{
    union { kaze_tape_t *p; size_t u; } c;
    c.u = (size_t)((v.kind == KZ_VAL_NUM) ? v.as.number : 0.0);
    return c.p;
}

/* Reshape through a Kaze shape list, so the builtin takes [B, D]. */
KZ_MAYBE_UNUSED static kaze_tensor_t *kz_tape_reshape_of(KzValue tv, KzValue xv, KzValue shape)
{
    int64_t dims[KAZE_TENSOR_MAX_DIMS];
    int rank = kz_tensor_dims(shape, dims);
    if (rank == 0) {
        return NULL;
    }
    return kaze_tape_reshape(kz_tape_unwrap(tv), kz_tensor_scratch(),
                             kz_tensor_unwrap(xv), rank, dims);
}

/* SGD with momentum and decoupled weight decay, in place. vel may be NULL. */
KZ_MAYBE_UNUSED static KzValue kz_opt_sgd(KzValue pv, KzValue gv, KzValue vv,
                                          double lr, double momentum, double weight_decay)
{
    kaze_tensor_t *p = kz_tensor_unwrap(pv);
    kaze_tensor_t *g = kz_tensor_unwrap(gv);
    kaze_tensor_t *v = kz_tensor_unwrap(vv);
    int64_t i, n;

    if (p == NULL || g == NULL || kaze_tensor_numel(p) != kaze_tensor_numel(g)) {
        return kz_bool(false);
    }
    n = kaze_tensor_numel(p);
    for (i = 0; i < n; i++) {
        double grad = (double)kaze_tensor_get(g, i);
        double vel;
        if (weight_decay != 0.0) {
            grad += weight_decay * (double)kaze_tensor_get(p, i);
        }
        vel = grad;
        if (v != NULL && kaze_tensor_numel(v) == n) {
            vel = momentum * (double)kaze_tensor_get(v, i) + grad;
            kaze_tensor_set(v, i, (kaze_float_t)vel);
        }
        kaze_tensor_set(p, i, (kaze_float_t)((double)kaze_tensor_get(p, i) - lr * vel));
    }
    return kz_bool(true);
}

/* Additive causal mask for attention: 0 on and below the diagonal, -1e9 above,
 * shape [seq, seq] in the parameter arena. Add it to the attention scores. */
KZ_MAYBE_UNUSED static kaze_tensor_t *kz_causal_mask(double seq)
{
    int64_t dims[2];
    int64_t i, j, n;
    kaze_tensor_t *t;

    n = (int64_t)seq;
    if (n < 1) {
        return NULL;
    }
    dims[0] = n;
    dims[1] = n;
    t = kaze_tensor_zeros(kz_param_scratch(), KAZE_DTYPE_F32, 2, dims);
    if (t == NULL) {
        return NULL;
    }
    for (i = 0; i < n; i++) {
        for (j = 0; j < n; j++) {
            kaze_tensor_set(t, i * n + j, (kaze_float_t)(j <= i ? 0.0 : -1e9));
        }
    }
    return t;
}

/* Boolean causal mask for masked_fill attention: true strictly above the
 * diagonal, shape [seq, seq] in the parameter arena. */
KZ_MAYBE_UNUSED static kaze_tensor_t *kz_causal_bool_mask(double seq)
{
    int64_t dims[2];
    int64_t i, j, n;
    kaze_tensor_t *t;

    n = (int64_t)seq;
    if (n < 1) {
        return NULL;
    }
    dims[0] = n;
    dims[1] = n;
    t = kaze_tensor_zeros(kz_param_scratch(), KAZE_DTYPE_BOOL, 2, dims);
    if (t == NULL) {
        return NULL;
    }
    for (i = 0; i < n; i++) {
        for (j = 0; j < n; j++) {
            kaze_tensor_set(t, i * n + j, (kaze_float_t)(j > i ? 1.0 : 0.0));
        }
    }
    return t;
}

/* A frozen weight read from a GGUF file, dequantized into F32 in the parameter
 * arena. For a Q4/Q8 tensor this trades the mmap zero-copy for trainability:
 * the tape's matmul is F32-only, so a quantized base is dequantized once and
 * then frozen (never watched, so it never grows gradient or optimizer state).
 * Returns NULL when the file, the tensor name or the arena fails. */
KZ_MAYBE_UNUSED static kaze_tensor_t *kz_gguf_frozen(KzValue path, KzValue name)
{
    kaze_gguf_t *g;
    const kaze_tensor_t *src;
    kaze_tensor_t *copy;

    g = kaze_gguf_open(kz_param_scratch(), kz_text_cstr(path));
    if (g == NULL) {
        return NULL;
    }
    src = kaze_gguf_tensor(g, kz_text_cstr(name));
    copy = (src == NULL) ? NULL : kaze_tensor_copy(kz_param_scratch(), src);
    kaze_gguf_close(g);
    return copy;
}

/* A quantized GGUF tensor kept as an mmap view. The handles are retained so the
 * mapping stays valid for the whole run; this is the zero-copy LoRA base path
 * (no F32 copy of the weights is ever made). */
#define KZ_GGUF_KEEP 8
KZ_GLOBAL kaze_gguf_t *kz_gguf_handles[KZ_GGUF_KEEP];
KZ_GLOBAL int kz_gguf_handle_count;

KZ_MAYBE_UNUSED static kaze_tensor_t *kz_gguf_quant(KzValue path, KzValue name)
{
    kaze_gguf_t *g;
    const kaze_tensor_t *t;

    g = kaze_gguf_open(kz_param_scratch(), kz_text_cstr(path));
    if (g == NULL) {
        return NULL;
    }
    t = kaze_gguf_tensor(g, kz_text_cstr(name));
    if (t == NULL) {
        kaze_gguf_close(g);
        return NULL;
    }
    if (kz_gguf_handle_count < KZ_GGUF_KEEP) {
        kz_gguf_handles[kz_gguf_handle_count++] = g;
    }
    return (kaze_tensor_t *)t;
}

/* First tensor name in a GGUF file, for discovery and diagnostics. */
KZ_MAYBE_UNUSED static KzValue kz_gguf_tensor_name(KzValue path, KzValue index)
{
    kaze_gguf_t *g;
    const kaze_tensor_t *t;
    const char *nm = "";
    g = kaze_gguf_open(kz_param_scratch(), kz_text_cstr(path));
    if (g == NULL) {
        return kz_str("");
    }
    t = kaze_gguf_tensor_at(g, (size_t)kz_f32(index));
    if (t != NULL && t->name != NULL) {
        nm = t->name;
    }
    kaze_gguf_close(g);
    return kz_str(nm);
}

/* L2 norm of a gradient tensor: the input to global-norm clipping. */
KZ_MAYBE_UNUSED static double kz_grad_l2(kaze_tensor_t *g)
{
    double sum = 0.0;
    int64_t i, n;
    if (g == NULL) {
        return 0.0;
    }
    n = kaze_tensor_numel(g);
    for (i = 0; i < n; i++) {
        double v = (double)kaze_tensor_get(g, i);
        sum += v * v;
    }
    return sqrt(sum);
}

/* Scale a gradient in place; returns the norm measured before scaling. */
KZ_MAYBE_UNUSED static KzValue kz_grad_scale(KzValue gv, double s)
{
    kaze_tensor_t *g = kz_tensor_unwrap(gv);
    double norm = kz_grad_l2(g);
    int64_t i, n;
    if (g == NULL) {
        return kz_num(0.0);
    }
    n = kaze_tensor_numel(g);
    for (i = 0; i < n; i++) {
        kaze_tensor_set(g, i, (kaze_float_t)((double)kaze_tensor_get(g, i) * s));
    }
    return kz_num(norm);
}

/* Clip by global norm: scale is 1 when the norm is already small enough. */
KZ_MAYBE_UNUSED static KzValue kz_grad_clip(KzValue gv, double max_norm)
{
    kaze_tensor_t *g = kz_tensor_unwrap(gv);
    double norm = kz_grad_l2(g);
    if (g == NULL || max_norm <= 0.0 || norm <= max_norm) {
        return kz_num(norm);
    }
    return kz_grad_scale(gv, max_norm / norm);
}

#endif /* KAZE_TRAIN_H */
