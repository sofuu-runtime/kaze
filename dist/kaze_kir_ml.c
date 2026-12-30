/* kaze_kir_ml.c — optional hosted ML/tensor/autograd/dataset/GGUF/SafeTensors
 * bridge for Plan 35 KIR runtime.
 *
 * Zero kernel duplication: delegates directly to dist/kaze_tensor.c,
 * dist/kaze_llama.c, dist/kaze_autograd.c, dist/kaze_dataset.c,
 * dist/kaze_safetensors.c, and dist/kaze_gguf.c (libkaze_tensor.a), chaining
 * onto any previously registered extension dispatcher.
 */
#include "kaze_kir_ml.h"
#include "kaze_kir_rt.h"
#include "kaze_tensor.h"
#include "kaze_dataset.h"
#include "kaze_safetensors.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define KZ_ML_MAX_TENSORS  8192
#define KZ_ML_MAX_MODELS   256
#define KZ_ML_MAX_TAPES    256
#define KZ_ML_MAX_DATASETS 256

#define KZ_ML_TAG_MODEL    0x20000000ULL
#define KZ_ML_TAG_TAPE     0x30000000ULL
#define KZ_ML_TAG_TENSOR   0x40000000ULL
#define KZ_ML_TAG_DATASET  0x50000000ULL
#define KZ_ML_TAG_MASK     0x70000000ULL

static kz_kir_ext_fn g_prev_ext = NULL;
static kaze_llama_t   *g_models[KZ_ML_MAX_MODELS];
static kaze_tape_t    *g_tapes[KZ_ML_MAX_TAPES];
static kaze_tensor_t  *g_tensors[KZ_ML_MAX_TENSORS];
static kaze_dataset_t *g_datasets[KZ_ML_MAX_DATASETS];
static size_t g_next_tensor = 1u;

static kaze_arena_t g_step_arena;
static int g_step_ready = 0;
static kaze_arena_t g_param_arena;
static int g_param_ready = 0;

static kaze_arena_t *ml_step_arena(void)
{
    if (!g_step_ready) {
        if (!kaze_arena_init_heap(&g_step_arena, (size_t)(16u * 1024u * 1024u))) {
            kz_kir_trap("Fatal", "E_KAZE_OOM", 0);
            return kz_kir_rt_arena();
        }
        g_step_ready = 1;
    }
    return &g_step_arena;
}

static kaze_arena_t *ml_param_arena(void)
{
    if (!g_param_ready) {
        if (!kaze_arena_init_heap(&g_param_arena, (size_t)(8u * 1024u * 1024u))) {
            kz_kir_trap("Fatal", "E_KAZE_OOM", 0);
            return kz_kir_rt_arena();
        }
        g_param_ready = 1;
    }
    return &g_param_arena;
}

static KzKirVal ml_wrap_tensor(kaze_tensor_t *t)
{
    size_t i;
    if (!t) {
        kz_kir_trap("Recoverable", "E_KAZE_TENSOR", 0);
        return KZ_KIR_TAG_UNIT;
    }
    for (i = 0; i < KZ_ML_MAX_TENSORS; i++) {
        size_t idx = (g_next_tensor + i) % KZ_ML_MAX_TENSORS;
        if (idx == 0u) continue;
        if (g_tensors[idx] == NULL) {
            g_tensors[idx] = t;
            g_next_tensor = idx + 1u;
            return kz_kir_i64((int64_t)(idx | KZ_ML_TAG_TENSOR));
        }
    }
    kz_kir_trap("Fatal", "E_KAZE_OOM", 0);
    return KZ_KIR_TAG_UNIT;
}

static kaze_tensor_t *ml_unwrap_tensor(KzKirVal v)
{
    int64_t h = kz_kir_as_i64(v);
    if (((uint64_t)h & KZ_ML_TAG_MASK) != KZ_ML_TAG_TENSOR) return NULL;
    h &= ~(int64_t)KZ_ML_TAG_MASK;
    if (h <= 0 || h >= KZ_ML_MAX_TENSORS) return NULL;
    return g_tensors[h];
}

static KzKirVal ml_wrap_model(kaze_llama_t *m)
{
    size_t i;
    if (!m) { kz_kir_trap("Recoverable", "E_KAZE_MODEL_OPEN", 0); return KZ_KIR_TAG_UNIT; }
    for (i = 1; i < KZ_ML_MAX_MODELS; i++) {
        if (g_models[i] == NULL) { g_models[i] = m; return kz_kir_i64((int64_t)(i | KZ_ML_TAG_MODEL)); }
    }
    kaze_llama_close(m);
    kz_kir_trap("Fatal", "E_KAZE_OOM", 0);
    return KZ_KIR_TAG_UNIT;
}

static int ml_model_slot(KzKirVal v)
{
    int64_t h = kz_kir_as_i64(v);
    if (((uint64_t)h & KZ_ML_TAG_MASK) != KZ_ML_TAG_MODEL) return 0;
    h &= ~(int64_t)KZ_ML_TAG_MASK;
    return (h > 0 && h < KZ_ML_MAX_MODELS) ? (int)h : 0;
}

static KzKirVal ml_wrap_tape(kaze_tape_t *tp)
{
    size_t i;
    if (!tp) { kz_kir_trap("Recoverable", "E_KAZE_TENSOR", 0); return KZ_KIR_TAG_UNIT; }
    for (i = 1; i < KZ_ML_MAX_TAPES; i++) {
        if (g_tapes[i] == NULL) { g_tapes[i] = tp; return kz_kir_i64((int64_t)(i | KZ_ML_TAG_TAPE)); }
    }
    kz_kir_trap("Fatal", "E_KAZE_OOM", 0);
    return KZ_KIR_TAG_UNIT;
}

static kaze_tape_t *ml_unwrap_tape(KzKirVal v)
{
    int64_t h = kz_kir_as_i64(v);
    if (((uint64_t)h & KZ_ML_TAG_MASK) != KZ_ML_TAG_TAPE) return NULL;
    h &= ~(int64_t)KZ_ML_TAG_MASK;
    return (h > 0 && h < KZ_ML_MAX_TAPES) ? g_tapes[h] : NULL;
}

static KzKirVal ml_wrap_dataset(kaze_dataset_t *ds)
{
    size_t i;
    if (!ds) return kz_kir_i64(0);
    for (i = 1; i < KZ_ML_MAX_DATASETS; i++) {
        if (g_datasets[i] == NULL) { g_datasets[i] = ds; return kz_kir_i64((int64_t)(i | KZ_ML_TAG_DATASET)); }
    }
    dataset_close(ds);
    return kz_kir_i64(0);
}

static int ml_dataset_slot(KzKirVal v)
{
    int64_t h = kz_kir_as_i64(v);
    if (((uint64_t)h & KZ_ML_TAG_MASK) != KZ_ML_TAG_DATASET) return 0;
    h &= ~(int64_t)KZ_ML_TAG_MASK;
    return (h > 0 && h < KZ_ML_MAX_DATASETS) ? (int)h : 0;
}

static int32_t ml_dims_of(KzKirVal shape, int64_t *dims)
{
    KzKirObj *so = ((shape & KZ_KIR_TAG_MASK) == KZ_KIR_TAG_OBJ) ? (KzKirObj *)(uintptr_t)(shape & KZ_KIR_PAY_MASK) : NULL;
    size_t i;
    if (!so || so->kind != KZ_KIR_VEC || !so->as.v || so->as.v->len == 0 || so->as.v->len > KAZE_TENSOR_MAX_DIMS) return 0;
    for (i = 0; i < so->as.v->len; i++) dims[i] = kz_kir_as_i64(so->as.v->items[i]);
    return (int32_t)so->as.v->len;
}

static kaze_tensor_t *ml_make_tensor(kaze_arena_t *a, KzKirVal values, KzKirVal shape)
{
    int64_t dims[KAZE_TENSOR_MAX_DIMS];
    int32_t rank = ml_dims_of(shape, dims);
    size_t i, n;
    kaze_tensor_t *t;
    KzKirObj *vo = ((values & KZ_KIR_TAG_MASK) == KZ_KIR_TAG_OBJ) ? (KzKirObj *)(uintptr_t)(values & KZ_KIR_PAY_MASK) : NULL;
    if (rank == 0 || !vo || vo->kind != KZ_KIR_VEC || !vo->as.v) {
        kz_kir_trap("Recoverable", "E_KAZE_BADARG", 0);
        return NULL;
    }
    t = kaze_tensor_alloc(a, KAZE_DTYPE_F32, rank, dims);
    if (!t) { kz_kir_trap("Recoverable", "E_KAZE_TENSOR", 0); return NULL; }
    n = (size_t)kaze_tensor_numel(t);
    for (i = 0; i < n && i < vo->as.v->len; i++) {
        kaze_tensor_set(t, (int64_t)i, (float)kz_kir_as_f64(vo->as.v->items[i]));
    }
    return t;
}

static uint64_t g_ml_pcg_state = 0x853c49e6748fea9bULL;
static uint64_t g_ml_pcg_inc = 0xda3e39cb94b95bdbULL;

static uint32_t ml_pcg_next(void)
{
    uint64_t old = g_ml_pcg_state;
    uint32_t xs, rot;
    g_ml_pcg_state = old * 6364136223846793005ULL + g_ml_pcg_inc;
    xs = (uint32_t)(((old >> 18u) ^ old) >> 27u);
    rot = (uint32_t)(old >> 59u);
    return (xs >> rot) | (xs << ((-rot) & 31));
}

static void ml_pcg_seed(double seed)
{
    uint64_t s = (uint64_t)seed;
    g_ml_pcg_state = 0;
    g_ml_pcg_inc = (s << 1u) | 1u;
    (void)ml_pcg_next();
    g_ml_pcg_state += s;
    (void)ml_pcg_next();
}

static double ml_pcg_uniform(void) { return (double)ml_pcg_next() / 4294967296.0; }

static double ml_pcg_gauss(void)
{
    double u1 = ml_pcg_uniform(), u2 = ml_pcg_uniform();
    if (u1 < 1e-12) u1 = 1e-12;
    return sqrt(-2.0 * log(u1)) * cos(6.283185307179586 * u2);
}

static int kz_kir_ml_dispatch(const char *name, int64_t nargs, KzKirVal *args, KzKirVal *out)
{
    kaze_arena_t *a = ml_step_arena();
    kaze_arena_t *pa = ml_param_arena();

    /* ---- GGUF / LLaMA inference (dist/kaze_llama.c) ---- */
    if (strcmp(name, "model_open") == 0 && nargs >= 1) { *out = ml_wrap_model(kaze_llama_open(kz_kir_as_cstr(args[0]))); return 1; }
    if (strcmp(name, "model_close") == 0 && nargs >= 1) {
        int s = ml_model_slot(args[0]);
        if (s > 0 && g_models[s]) { kaze_llama_close(g_models[s]); g_models[s] = NULL; *out = kz_kir_bool(1); return 1; }
        *out = kz_kir_bool(0); return 1;
    }
    if (strcmp(name, "model_forward") == 0 && nargs >= 2) {
        int s = ml_model_slot(args[0]);
        kaze_llama_t *m = (s > 0) ? g_models[s] : NULL;
        KzKirObj *to = ((args[1] & KZ_KIR_TAG_MASK) == KZ_KIR_TAG_OBJ) ? (KzKirObj *)(uintptr_t)(args[1] & KZ_KIR_PAY_MASK) : NULL;
        if (!m || !to || to->kind != KZ_KIR_VEC || !to->as.v || to->as.v->len == 0) {
            kz_kir_trap("Recoverable", "E_KAZE_BADARG", 0); *out = KZ_KIR_TAG_UNIT; return 1;
        }
        {
            size_t n_tok = to->as.v->len, n_vocab = kaze_llama_n_vocab(m), i;
            int32_t *toks = (int32_t *)malloc(n_tok * sizeof *toks);
            float *logits = (float *)malloc(n_vocab * sizeof *logits);
            int64_t dims[2] = { 1, (int64_t)n_vocab };
            bool ok = false;
            if (toks && logits) {
                for (i = 0; i < n_tok; i++) toks[i] = (int32_t)kz_kir_as_i64(to->as.v->items[i]);
                ok = kaze_llama_forward(m, toks, n_tok, kaze_llama_pos(m), logits);
            }
            if (ok) {
                kaze_tensor_t *t = kaze_tensor_from_f32(a, logits, 2, dims, "logits");
                free(toks); free(logits); *out = ml_wrap_tensor(t); return 1;
            }
            free(toks); free(logits);
            kz_kir_trap("Recoverable", "E_KAZE_MODEL_FORWARD", 0); *out = KZ_KIR_TAG_UNIT; return 1;
        }
    }

    /* ---- Arena step / tensor constructors & queries ---- */
    if (strcmp(name, "tensor_step") == 0) {
        if (g_step_ready) kaze_arena_reset(&g_step_arena);
        memset(g_tensors, 0, sizeof g_tensors);
        g_next_tensor = 1u;
        *out = kz_kir_bool(1);
        return 1;
    }
    if (strcmp(name, "tensor_numel") == 0 && nargs >= 1) {
        kaze_tensor_t *t = ml_unwrap_tensor(args[0]);
        if (t) { *out = kz_kir_i64(kaze_tensor_numel(t)); return 1; }
    }
    if (strcmp(name, "argmax") == 0 && nargs >= 1) {
        kaze_tensor_t *t = ml_unwrap_tensor(args[0]);
        if (t) { *out = kz_kir_i64(kaze_tensor_argmax_last(t)); return 1; }
    }
    if (strcmp(name, "tensor") == 0 && nargs >= 2) { *out = ml_wrap_tensor(ml_make_tensor(a, args[0], args[1])); return 1; }
    if (strcmp(name, "zeros") == 0 && nargs >= 1) {
        int64_t dims[KAZE_TENSOR_MAX_DIMS];
        int32_t rank = ml_dims_of(args[0], dims);
        *out = ml_wrap_tensor(rank > 0 ? kaze_tensor_zeros(a, KAZE_DTYPE_F32, rank, dims) : NULL);
        return 1;
    }
    if (strcmp(name, "tensor_get") == 0 && nargs >= 2) {
        kaze_tensor_t *t = ml_unwrap_tensor(args[0]);
        if (t) { *out = kz_kir_f64((double)kaze_tensor_get(t, kz_kir_as_i64(args[1]))); return 1; }
    }
    if (strcmp(name, "tensor_shape") == 0 && nargs >= 1) {
        kaze_tensor_t *t = ml_unwrap_tensor(args[0]);
        if (t) {
            KzKirVal vec = kz_kir_vec_new((int64_t)t->rank);
            int32_t d;
            for (d = 0; d < t->rank; d++) kz_kir_vec_push(vec, kz_kir_i64(t->shape[d]));
            *out = vec; return 1;
        }
    }
    if (strcmp(name, "matmul") == 0 && nargs >= 2) { *out = ml_wrap_tensor(kaze_tensor_matmul(a, ml_unwrap_tensor(args[0]), ml_unwrap_tensor(args[1]))); return 1; }
    if (strcmp(name, "matmul_t") == 0 && nargs >= 2) { *out = ml_wrap_tensor(kaze_tensor_matmul_t(a, ml_unwrap_tensor(args[0]), ml_unwrap_tensor(args[1]))); return 1; }
    if (strcmp(name, "add_bias") == 0 && nargs >= 2) { *out = ml_wrap_tensor(kaze_tensor_add_bias(a, ml_unwrap_tensor(args[0]), ml_unwrap_tensor(args[1]))); return 1; }
    if (strcmp(name, "tensor_add") == 0 && nargs >= 2) { *out = ml_wrap_tensor(kaze_tensor_add(a, ml_unwrap_tensor(args[0]), ml_unwrap_tensor(args[1]))); return 1; }
    if (strcmp(name, "tensor_sub") == 0 && nargs >= 2) { *out = ml_wrap_tensor(kaze_tensor_sub(a, ml_unwrap_tensor(args[0]), ml_unwrap_tensor(args[1]))); return 1; }
    if (strcmp(name, "tensor_mul") == 0 && nargs >= 2) { *out = ml_wrap_tensor(kaze_tensor_mul(a, ml_unwrap_tensor(args[0]), ml_unwrap_tensor(args[1]))); return 1; }
    if (strcmp(name, "tensor_div") == 0 && nargs >= 2) { *out = ml_wrap_tensor(kaze_tensor_div(a, ml_unwrap_tensor(args[0]), ml_unwrap_tensor(args[1]))); return 1; }
    if (strcmp(name, "tensor_neg") == 0 && nargs >= 1) { *out = ml_wrap_tensor(kaze_tensor_neg(a, ml_unwrap_tensor(args[0]))); return 1; }
    if (strcmp(name, "tensor_scale") == 0 && nargs >= 2) { *out = ml_wrap_tensor(kaze_tensor_scale(a, ml_unwrap_tensor(args[0]), (float)kz_kir_as_f64(args[1]))); return 1; }
    if (strcmp(name, "tensor_sum") == 0 && nargs >= 1) { *out = ml_wrap_tensor(kaze_tensor_sum_last(a, ml_unwrap_tensor(args[0]))); return 1; }
    if (strcmp(name, "tensor_mean") == 0 && nargs >= 1) { *out = ml_wrap_tensor(kaze_tensor_mean_last(a, ml_unwrap_tensor(args[0]))); return 1; }
    if (strcmp(name, "transpose") == 0 && nargs >= 1) { *out = ml_wrap_tensor(kaze_tensor_transpose(a, ml_unwrap_tensor(args[0]), nargs >= 3 ? (int32_t)kz_kir_as_i64(args[1]) : 0, nargs >= 3 ? (int32_t)kz_kir_as_i64(args[2]) : 1)); return 1; }
    if (strcmp(name, "reshape") == 0 && nargs >= 2) {
        int64_t dims[KAZE_TENSOR_MAX_DIMS];
        int32_t rank = ml_dims_of(args[1], dims);
        *out = ml_wrap_tensor(rank > 0 ? kaze_tensor_reshape(a, ml_unwrap_tensor(args[0]), rank, dims) : NULL);
        return 1;
    }
    if (strcmp(name, "softmax") == 0 && nargs >= 1) { *out = ml_wrap_tensor(kaze_tensor_softmax(a, ml_unwrap_tensor(args[0]))); return 1; }
    if (strcmp(name, "gelu") == 0 && nargs >= 1) { *out = ml_wrap_tensor(kaze_tensor_gelu(a, ml_unwrap_tensor(args[0]))); return 1; }
    if (strcmp(name, "silu") == 0 && nargs >= 1) { *out = ml_wrap_tensor(kaze_tensor_silu(a, ml_unwrap_tensor(args[0]))); return 1; }
    if (strcmp(name, "relu") == 0 && nargs >= 1) { *out = ml_wrap_tensor(kaze_tensor_relu(a, ml_unwrap_tensor(args[0]))); return 1; }
    if (strcmp(name, "rms_norm") == 0 && nargs >= 3) { *out = ml_wrap_tensor(kaze_tensor_rms_norm(a, ml_unwrap_tensor(args[0]), ml_unwrap_tensor(args[1]), (float)kz_kir_as_f64(args[2]))); return 1; }
    if (strcmp(name, "layer_norm") == 0 && nargs >= 4) { *out = ml_wrap_tensor(kaze_tensor_layer_norm(a, ml_unwrap_tensor(args[0]), ml_unwrap_tensor(args[1]), ml_unwrap_tensor(args[2]), (float)kz_kir_as_f64(args[3]))); return 1; }
    if (strcmp(name, "zeros_like") == 0 && nargs >= 1) { *out = ml_wrap_tensor(kaze_tensor_zeros_like(a, ml_unwrap_tensor(args[0]))); return 1; }
    if (strcmp(name, "ones_like") == 0 && nargs >= 1) { *out = ml_wrap_tensor(kaze_tensor_ones_like(a, ml_unwrap_tensor(args[0]))); return 1; }
    if (strcmp(name, "reshape_like") == 0 && nargs >= 2) { *out = ml_wrap_tensor(kaze_tensor_reshape_like(a, ml_unwrap_tensor(args[0]), ml_unwrap_tensor(args[1]))); return 1; }
    if (strcmp(name, "sum_rows") == 0 && nargs >= 1) { *out = ml_wrap_tensor(kaze_tensor_sum_rows(a, ml_unwrap_tensor(args[0]))); return 1; }
    if (strcmp(name, "step_mask") == 0 && nargs >= 1) { *out = ml_wrap_tensor(kaze_tensor_step_mask(a, ml_unwrap_tensor(args[0]))); return 1; }
    if (strcmp(name, "im2col") == 0 && nargs >= 5) { *out = ml_wrap_tensor(kaze_tensor_im2col(a, ml_unwrap_tensor(args[0]), (int32_t)kz_kir_as_i64(args[1]), (int32_t)kz_kir_as_i64(args[2]), (int32_t)kz_kir_as_i64(args[3]), (int32_t)kz_kir_as_i64(args[4]))); return 1; }
    if (strcmp(name, "col2im") == 0 && nargs >= 6) { *out = ml_wrap_tensor(kaze_tensor_col2im(a, ml_unwrap_tensor(args[0]), ml_unwrap_tensor(args[1]), (int32_t)kz_kir_as_i64(args[2]), (int32_t)kz_kir_as_i64(args[3]), (int32_t)kz_kir_as_i64(args[4]), (int32_t)kz_kir_as_i64(args[5]))); return 1; }

    /* ---- Persistent parameters (live across tensor_step) ---- */
    if (strcmp(name, "param_zeros") == 0 && nargs >= 1) {
        int64_t dims[KAZE_TENSOR_MAX_DIMS];
        int32_t rank = ml_dims_of(args[0], dims);
        *out = ml_wrap_tensor(rank > 0 ? kaze_tensor_zeros(pa, KAZE_DTYPE_F32, rank, dims) : NULL);
        return 1;
    }
    if (strcmp(name, "param_tensor") == 0 && nargs >= 2) { *out = ml_wrap_tensor(ml_make_tensor(pa, args[0], args[1])); return 1; }
    if (strcmp(name, "param_randn") == 0 && nargs >= 4) {
        int64_t dims[KAZE_TENSOR_MAX_DIMS];
        int32_t rank = ml_dims_of(args[0], dims);
        kaze_tensor_t *t = rank > 0 ? kaze_tensor_zeros(pa, KAZE_DTYPE_F32, rank, dims) : NULL;
        if (t) {
            double mean = kz_kir_as_f64(args[1]), std = kz_kir_as_f64(args[2]);
            int64_t i, n = kaze_tensor_numel(t);
            ml_pcg_seed(kz_kir_as_f64(args[3]));
            for (i = 0; i < n; i++) kaze_tensor_set(t, i, (float)(mean + std * ml_pcg_gauss()));
        }
        *out = ml_wrap_tensor(t); return 1;
    }
    if (strcmp(name, "param_xavier") == 0 && nargs >= 2) {
        int64_t dims[KAZE_TENSOR_MAX_DIMS];
        int32_t rank = ml_dims_of(args[0], dims);
        kaze_tensor_t *t = rank > 0 ? kaze_tensor_zeros(pa, KAZE_DTYPE_F32, rank, dims) : NULL;
        if (t) {
            double fi = (double)t->shape[0], fo = t->rank >= 2 ? (double)t->shape[1] : 1.0, b = sqrt(6.0 / (fi + fo));
            int64_t i, n = kaze_tensor_numel(t);
            ml_pcg_seed(kz_kir_as_f64(args[1]));
            for (i = 0; i < n; i++) kaze_tensor_set(t, i, (float)((ml_pcg_uniform() * 2.0 - 1.0) * b));
        }
        *out = ml_wrap_tensor(t); return 1;
    }
    if (strcmp(name, "param_kaiming") == 0 && nargs >= 2) {
        int64_t dims[KAZE_TENSOR_MAX_DIMS];
        int32_t rank = ml_dims_of(args[0], dims);
        kaze_tensor_t *t = rank > 0 ? kaze_tensor_zeros(pa, KAZE_DTYPE_F32, rank, dims) : NULL;
        if (t) {
            double fi = (double)t->shape[0], b = sqrt(6.0 / (fi < 1.0 ? 1.0 : fi));
            int64_t i, n = kaze_tensor_numel(t);
            ml_pcg_seed(kz_kir_as_f64(args[1]));
            for (i = 0; i < n; i++) kaze_tensor_set(t, i, (float)((ml_pcg_uniform() * 2.0 - 1.0) * b));
        }
        *out = ml_wrap_tensor(t); return 1;
    }

    /* ---- Reverse-mode autograd tape & optimizers (dist/kaze_autograd.c) ---- */
    if (strcmp(name, "tape_new") == 0) { *out = ml_wrap_tape(kaze_tape_new_owned()); return 1; }
    if (strcmp(name, "tape_nodes") == 0) { *out = kz_kir_i64((int64_t)kaze_tape_nodes_allocated()); return 1; }
    if (strcmp(name, "tape_reset") == 0 && nargs >= 1) { kaze_tape_t *tp = ml_unwrap_tape(args[0]); if (tp) kaze_tape_reset(tp); *out = kz_kir_bool(tp != NULL); return 1; }
    if (strcmp(name, "tape_clear") == 0 && nargs >= 1) { kaze_tape_t *tp = ml_unwrap_tape(args[0]); if (tp) kaze_tape_clear(tp); *out = kz_kir_bool(tp != NULL); return 1; }
    if (strcmp(name, "tape_watch") == 0 && nargs >= 2) { *out = ml_wrap_tensor(kaze_tape_watch(ml_unwrap_tape(args[0]), ml_unwrap_tensor(args[1]))); return 1; }
    if (strcmp(name, "tape_backward") == 0 && nargs >= 2) { *out = kz_kir_bool(kaze_tape_backward(ml_unwrap_tape(args[0]), ml_unwrap_tensor(args[1]))); return 1; }
    if (strcmp(name, "tape_grad") == 0 && nargs >= 2) { *out = ml_wrap_tensor((kaze_tensor_t *)kaze_tape_grad(ml_unwrap_tape(args[0]), ml_unwrap_tensor(args[1]))); return 1; }
    if (strcmp(name, "tape_add") == 0 && nargs >= 3) { *out = ml_wrap_tensor(kaze_tape_add(ml_unwrap_tape(args[0]), a, ml_unwrap_tensor(args[1]), ml_unwrap_tensor(args[2]))); return 1; }
    if (strcmp(name, "tape_sub") == 0 && nargs >= 3) { *out = ml_wrap_tensor(kaze_tape_sub(ml_unwrap_tape(args[0]), a, ml_unwrap_tensor(args[1]), ml_unwrap_tensor(args[2]))); return 1; }
    if (strcmp(name, "tape_mul") == 0 && nargs >= 3) { *out = ml_wrap_tensor(kaze_tape_mul(ml_unwrap_tape(args[0]), a, ml_unwrap_tensor(args[1]), ml_unwrap_tensor(args[2]))); return 1; }
    if (strcmp(name, "tape_div") == 0 && nargs >= 3) { *out = ml_wrap_tensor(kaze_tape_div(ml_unwrap_tape(args[0]), a, ml_unwrap_tensor(args[1]), ml_unwrap_tensor(args[2]))); return 1; }
    if (strcmp(name, "tape_neg") == 0 && nargs >= 2) { *out = ml_wrap_tensor(kaze_tape_neg(ml_unwrap_tape(args[0]), a, ml_unwrap_tensor(args[1]))); return 1; }
    if (strcmp(name, "tape_matmul") == 0 && nargs >= 3) { *out = ml_wrap_tensor(kaze_tape_matmul(ml_unwrap_tape(args[0]), a, ml_unwrap_tensor(args[1]), ml_unwrap_tensor(args[2]))); return 1; }
    if (strcmp(name, "tape_matmul_t") == 0 && nargs >= 3) { *out = ml_wrap_tensor(kaze_tape_matmul_t(ml_unwrap_tape(args[0]), a, ml_unwrap_tensor(args[1]), ml_unwrap_tensor(args[2]))); return 1; }
    if (strcmp(name, "tape_matmul_frozen") == 0 && nargs >= 3) { *out = ml_wrap_tensor(kaze_tape_matmul_frozen(ml_unwrap_tape(args[0]), a, ml_unwrap_tensor(args[1]), ml_unwrap_tensor(args[2]))); return 1; }
    if (strcmp(name, "tape_add_bias") == 0 && nargs >= 3) { *out = ml_wrap_tensor(kaze_tape_add_bias(ml_unwrap_tape(args[0]), a, ml_unwrap_tensor(args[1]), ml_unwrap_tensor(args[2]))); return 1; }
    if (strcmp(name, "tape_relu") == 0 && nargs >= 2) { *out = ml_wrap_tensor(kaze_tape_relu(ml_unwrap_tape(args[0]), a, ml_unwrap_tensor(args[1]))); return 1; }
    if (strcmp(name, "tape_silu") == 0 && nargs >= 2) { *out = ml_wrap_tensor(kaze_tape_silu(ml_unwrap_tape(args[0]), a, ml_unwrap_tensor(args[1]))); return 1; }
    if (strcmp(name, "tape_gelu") == 0 && nargs >= 2) { *out = ml_wrap_tensor(kaze_tape_gelu(ml_unwrap_tape(args[0]), a, ml_unwrap_tensor(args[1]))); return 1; }
    if (strcmp(name, "tape_softmax") == 0 && nargs >= 2) { *out = ml_wrap_tensor(kaze_tape_softmax(ml_unwrap_tape(args[0]), a, ml_unwrap_tensor(args[1]))); return 1; }
    if (strcmp(name, "tape_rms_norm") == 0 && nargs >= 4) { *out = ml_wrap_tensor(kaze_tape_rms_norm(ml_unwrap_tape(args[0]), a, ml_unwrap_tensor(args[1]), ml_unwrap_tensor(args[2]), (float)kz_kir_as_f64(args[3]))); return 1; }
    if (strcmp(name, "tape_layer_norm") == 0 && nargs >= 5) { *out = ml_wrap_tensor(kaze_tape_layer_norm(ml_unwrap_tape(args[0]), a, ml_unwrap_tensor(args[1]), ml_unwrap_tensor(args[2]), ml_unwrap_tensor(args[3]), (float)kz_kir_as_f64(args[4]))); return 1; }
    if (strcmp(name, "tape_mse") == 0 && nargs >= 3) { *out = ml_wrap_tensor(kaze_tape_mse(ml_unwrap_tape(args[0]), a, ml_unwrap_tensor(args[1]), ml_unwrap_tensor(args[2]))); return 1; }
    if (strcmp(name, "tape_cross_entropy") == 0 && nargs >= 3) { *out = ml_wrap_tensor(kaze_tape_cross_entropy(ml_unwrap_tape(args[0]), a, ml_unwrap_tensor(args[1]), (int32_t)kz_kir_as_i64(args[2]))); return 1; }
    if (strcmp(name, "tape_cross_entropy_batch") == 0 && nargs >= 4) { *out = ml_wrap_tensor(kaze_tape_cross_entropy_batch(ml_unwrap_tape(args[0]), a, ml_unwrap_tensor(args[1]), ml_unwrap_tensor(args[2]), (int32_t)kz_kir_as_i64(args[3]))); return 1; }
    if (strcmp(name, "tape_transpose") == 0 && nargs >= 4) { *out = ml_wrap_tensor(kaze_tape_transpose(ml_unwrap_tape(args[0]), a, ml_unwrap_tensor(args[1]), (int32_t)kz_kir_as_i64(args[2]), (int32_t)kz_kir_as_i64(args[3]))); return 1; }
    if (strcmp(name, "tape_reshape") == 0 && nargs >= 3) {
        int64_t dims[KAZE_TENSOR_MAX_DIMS];
        int32_t rank = ml_dims_of(args[2], dims);
        *out = ml_wrap_tensor(rank > 0 ? kaze_tape_reshape(ml_unwrap_tape(args[0]), a, ml_unwrap_tensor(args[1]), rank, dims) : NULL);
        return 1;
    }
    if (strcmp(name, "tape_slice") == 0 && nargs >= 4) { *out = ml_wrap_tensor(kaze_tape_slice(ml_unwrap_tape(args[0]), a, ml_unwrap_tensor(args[1]), kz_kir_as_i64(args[2]), kz_kir_as_i64(args[3]))); return 1; }
    if (strcmp(name, "tape_slice_last") == 0 && nargs >= 4) { *out = ml_wrap_tensor(kaze_tape_slice_last(ml_unwrap_tape(args[0]), a, ml_unwrap_tensor(args[1]), kz_kir_as_i64(args[2]), kz_kir_as_i64(args[3]))); return 1; }
    if (strcmp(name, "tape_concat") == 0 && nargs >= 3) { *out = ml_wrap_tensor(kaze_tape_concat(ml_unwrap_tape(args[0]), a, ml_unwrap_tensor(args[1]), ml_unwrap_tensor(args[2]))); return 1; }
    if (strcmp(name, "tape_sum") == 0 && nargs >= 2) { *out = ml_wrap_tensor(kaze_tape_sum(ml_unwrap_tape(args[0]), a, ml_unwrap_tensor(args[1]))); return 1; }
    if (strcmp(name, "tape_mean") == 0 && nargs >= 2) { *out = ml_wrap_tensor(kaze_tape_mean(ml_unwrap_tape(args[0]), a, ml_unwrap_tensor(args[1]))); return 1; }
    if (strcmp(name, "tape_scale") == 0 && nargs >= 3) { *out = ml_wrap_tensor(kaze_tape_scale(ml_unwrap_tape(args[0]), a, ml_unwrap_tensor(args[1]), (float)kz_kir_as_f64(args[2]))); return 1; }
    if (strcmp(name, "tape_embedding") == 0 && nargs >= 3) { *out = ml_wrap_tensor(kaze_tape_embedding(ml_unwrap_tape(args[0]), a, ml_unwrap_tensor(args[1]), ml_unwrap_tensor(args[2]))); return 1; }
    if (strcmp(name, "tape_dropout") == 0 && nargs >= 5) { *out = ml_wrap_tensor(kaze_tape_dropout(ml_unwrap_tape(args[0]), a, ml_unwrap_tensor(args[1]), (float)kz_kir_as_f64(args[2]), (int32_t)kz_kir_as_i64(args[3]), (uint64_t)kz_kir_as_i64(args[4]))); return 1; }
    if (strcmp(name, "tape_exp") == 0 && nargs >= 2) { *out = ml_wrap_tensor(kaze_tape_exp(ml_unwrap_tape(args[0]), a, ml_unwrap_tensor(args[1]))); return 1; }
    if (strcmp(name, "tape_log") == 0 && nargs >= 2) { *out = ml_wrap_tensor(kaze_tape_log(ml_unwrap_tape(args[0]), a, ml_unwrap_tensor(args[1]))); return 1; }
    if (strcmp(name, "tape_sqrt") == 0 && nargs >= 2) { *out = ml_wrap_tensor(kaze_tape_sqrt(ml_unwrap_tape(args[0]), a, ml_unwrap_tensor(args[1]))); return 1; }
    if (strcmp(name, "tape_pow") == 0 && nargs >= 3) { *out = ml_wrap_tensor(kaze_tape_pow(ml_unwrap_tape(args[0]), a, ml_unwrap_tensor(args[1]), (float)kz_kir_as_f64(args[2]))); return 1; }
    if (strcmp(name, "tape_tanh") == 0 && nargs >= 2) { *out = ml_wrap_tensor(kaze_tape_tanh(ml_unwrap_tape(args[0]), a, ml_unwrap_tensor(args[1]))); return 1; }
    if (strcmp(name, "tape_sigmoid") == 0 && nargs >= 2) { *out = ml_wrap_tensor(kaze_tape_sigmoid(ml_unwrap_tape(args[0]), a, ml_unwrap_tensor(args[1]))); return 1; }
    if (strcmp(name, "tape_sin") == 0 && nargs >= 2) { *out = ml_wrap_tensor(kaze_tape_sin(ml_unwrap_tape(args[0]), a, ml_unwrap_tensor(args[1]))); return 1; }
    if (strcmp(name, "tape_cos") == 0 && nargs >= 2) { *out = ml_wrap_tensor(kaze_tape_cos(ml_unwrap_tape(args[0]), a, ml_unwrap_tensor(args[1]))); return 1; }
    if (strcmp(name, "tape_clamp") == 0 && nargs >= 4) { *out = ml_wrap_tensor(kaze_tape_clamp(ml_unwrap_tape(args[0]), a, ml_unwrap_tensor(args[1]), (float)kz_kir_as_f64(args[2]), (float)kz_kir_as_f64(args[3]))); return 1; }
    if (strcmp(name, "tape_cast") == 0 && nargs >= 3) { *out = ml_wrap_tensor(kaze_tape_cast(ml_unwrap_tape(args[0]), a, ml_unwrap_tensor(args[1]), (int32_t)kz_kir_as_i64(args[2]))); return 1; }
    if (strcmp(name, "tape_bce_with_logits") == 0 && nargs >= 3) { *out = ml_wrap_tensor(kaze_tape_bce_with_logits(ml_unwrap_tape(args[0]), a, ml_unwrap_tensor(args[1]), ml_unwrap_tensor(args[2]))); return 1; }
    if (strcmp(name, "tape_huber") == 0 && nargs >= 4) { *out = ml_wrap_tensor(kaze_tape_huber(ml_unwrap_tape(args[0]), a, ml_unwrap_tensor(args[1]), ml_unwrap_tensor(args[2]), (float)kz_kir_as_f64(args[3]))); return 1; }
    if (strcmp(name, "tape_gather") == 0 && nargs >= 4) { *out = ml_wrap_tensor(kaze_tape_gather(ml_unwrap_tape(args[0]), a, ml_unwrap_tensor(args[1]), ml_unwrap_tensor(args[2]), (int32_t)kz_kir_as_i64(args[3]))); return 1; }
    if (strcmp(name, "tape_scatter_add") == 0 && nargs >= 5) { *out = ml_wrap_tensor(kaze_tape_scatter_add(ml_unwrap_tape(args[0]), a, ml_unwrap_tensor(args[1]), ml_unwrap_tensor(args[2]), ml_unwrap_tensor(args[3]), (int32_t)kz_kir_as_i64(args[4]))); return 1; }
    if (strcmp(name, "tape_rope") == 0 && nargs >= 6) { *out = ml_wrap_tensor(kaze_tape_rope(ml_unwrap_tape(args[0]), a, ml_unwrap_tensor(args[1]), (int32_t)kz_kir_as_i64(args[2]), (int32_t)kz_kir_as_i64(args[3]), kz_kir_as_i64(args[4]), (float)kz_kir_as_f64(args[5]))); return 1; }
    if (strcmp(name, "tape_masked_fill") == 0 && nargs >= 4) { *out = ml_wrap_tensor(kaze_tape_masked_fill(ml_unwrap_tape(args[0]), a, ml_unwrap_tensor(args[1]), ml_unwrap_tensor(args[2]), (float)kz_kir_as_f64(args[3]))); return 1; }
    if (strcmp(name, "opt_adamw_step") == 0 && nargs >= 10) {
        *out = kz_kir_bool(kaze_opt_adamw(ml_unwrap_tensor(args[0]), ml_unwrap_tensor(args[1]), ml_unwrap_tensor(args[2]), ml_unwrap_tensor(args[3]),
                                          (float)kz_kir_as_f64(args[4]), (float)kz_kir_as_f64(args[5]), (float)kz_kir_as_f64(args[6]),
                                          (float)kz_kir_as_f64(args[7]), (float)kz_kir_as_f64(args[8]), kz_kir_as_i64(args[9])));
        return 1;
    }
    if (strcmp(name, "opt_adamw_amp") == 0 && nargs >= 12) {
        *out = kz_kir_bool(kaze_opt_adamw_amp(ml_unwrap_tensor(args[0]), ml_unwrap_tensor(args[1]), ml_unwrap_tensor(args[2]),
                                              ml_unwrap_tensor(args[3]), ml_unwrap_tensor(args[4]), (float)kz_kir_as_f64(args[5]),
                                              (float)kz_kir_as_f64(args[6]), (float)kz_kir_as_f64(args[7]), (float)kz_kir_as_f64(args[8]),
                                              (float)kz_kir_as_f64(args[9]), (float)kz_kir_as_f64(args[10]), kz_kir_as_i64(args[11])));
        return 1;
    }
    if (strcmp(name, "grad_accum_zero") == 0 && nargs >= 1) { *out = kz_kir_bool(kaze_grad_accum_zero(ml_unwrap_tensor(args[0]))); return 1; }
    if (strcmp(name, "grad_accum_add") == 0 && nargs >= 2) { *out = kz_kir_bool(kaze_grad_accum_add(ml_unwrap_tensor(args[0]), ml_unwrap_tensor(args[1]))); return 1; }
    if (strcmp(name, "grad_accum_scale") == 0 && nargs >= 2) { *out = kz_kir_bool(kaze_grad_accum_scale(ml_unwrap_tensor(args[0]), (float)kz_kir_as_f64(args[1]))); return 1; }

    /* ---- Datasets (dist/kaze_dataset.c) ---- */
    if (strcmp(name, "dataset_csv_open") == 0 && nargs >= 4) { *out = ml_wrap_dataset(dataset_csv_open(kz_kir_as_cstr(args[0]), (int32_t)kz_kir_as_i64(args[1]), (int32_t)kz_kir_as_i64(args[2]), (int32_t)kz_kir_as_i64(args[3]))); return 1; }
    if (strcmp(name, "dataset_csv_targets_open") == 0 && nargs >= 5) { *out = ml_wrap_dataset(dataset_csv_targets_open(kz_kir_as_cstr(args[0]), (int32_t)kz_kir_as_i64(args[1]), (int32_t)kz_kir_as_i64(args[2]), (int32_t)kz_kir_as_i64(args[3]), (int32_t)kz_kir_as_i64(args[4]))); return 1; }
    if (strcmp(name, "dataset_tokens_open") == 0 && nargs >= 3) { *out = ml_wrap_dataset(dataset_tokens_open(kz_kir_as_cstr(args[0]), (int32_t)kz_kir_as_i64(args[1]), (int32_t)kz_kir_as_i64(args[2]))); return 1; }
    if (strcmp(name, "dataset_jsonl_open") == 0 && nargs >= 2) { *out = ml_wrap_dataset(dataset_jsonl_open(kz_kir_as_cstr(args[0]), (int32_t)kz_kir_as_i64(args[1]))); return 1; }
    if (strcmp(name, "dataset_jsonl_targets_open") == 0 && nargs >= 4) { *out = ml_wrap_dataset(dataset_jsonl_targets_open(kz_kir_as_cstr(args[0]), (int32_t)kz_kir_as_i64(args[1]), kz_kir_as_cstr(args[2]), kz_kir_as_cstr(args[3]))); return 1; }
    if (strcmp(name, "dataset_jsonl_tokens_open") == 0 && nargs >= 5) { *out = ml_wrap_dataset(dataset_jsonl_tokens_open(kz_kir_as_cstr(args[0]), kz_kir_as_cstr(args[1]), (int32_t)kz_kir_as_i64(args[2]), (int32_t)kz_kir_as_i64(args[3]), kz_kir_as_cstr(args[4]))); return 1; }
    if (strcmp(name, "dataset_images_open") == 0 && nargs >= 5) { *out = ml_wrap_dataset(dataset_images_open(kz_kir_as_cstr(args[0]), (int32_t)kz_kir_as_i64(args[1]), (int32_t)kz_kir_as_i64(args[2]), (int32_t)kz_kir_as_i64(args[3]), (int32_t)kz_kir_as_i64(args[4]))); return 1; }
    if (strcmp(name, "dataset_next") == 0 && nargs >= 1) { int s = ml_dataset_slot(args[0]); *out = kz_kir_bool(s > 0 && g_datasets[s] ? dataset_next_batch(g_datasets[s]) : false); return 1; }
    if (strcmp(name, "dataset_x") == 0 && nargs >= 1) { int s = ml_dataset_slot(args[0]); *out = ml_wrap_tensor(s > 0 && g_datasets[s] ? dataset_batch_x(g_datasets[s]) : NULL); return 1; }
    if (strcmp(name, "dataset_y") == 0 && nargs >= 1) { int s = ml_dataset_slot(args[0]); *out = ml_wrap_tensor(s > 0 && g_datasets[s] ? dataset_batch_y(g_datasets[s]) : NULL); return 1; }
    if (strcmp(name, "dataset_y_1d") == 0 && nargs >= 1) { int s = ml_dataset_slot(args[0]); *out = ml_wrap_tensor(s > 0 && g_datasets[s] ? dataset_batch_y_1d(g_datasets[s]) : NULL); return 1; }
    if (strcmp(name, "dataset_rows") == 0 && nargs >= 1) { int s = ml_dataset_slot(args[0]); *out = kz_kir_i64(s > 0 && g_datasets[s] ? dataset_batch_rows(g_datasets[s]) : 0); return 1; }
    if (strcmp(name, "dataset_reset") == 0 && nargs >= 2) { int s = ml_dataset_slot(args[0]); *out = kz_kir_bool(s > 0 && g_datasets[s] ? dataset_reset(g_datasets[s], (uint64_t)kz_kir_as_i64(args[1])) : false); return 1; }
    if (strcmp(name, "dataset_records") == 0 && nargs >= 1) { int s = ml_dataset_slot(args[0]); *out = kz_kir_i64(s > 0 && g_datasets[s] ? dataset_num_records(g_datasets[s]) : 0); return 1; }
    if (strcmp(name, "dataset_seen") == 0 && nargs >= 1) { int s = ml_dataset_slot(args[0]); *out = kz_kir_i64(s > 0 && g_datasets[s] ? dataset_records_seen(g_datasets[s]) : 0); return 1; }
    if (strcmp(name, "dataset_label_width") == 0 && nargs >= 1) { int s = ml_dataset_slot(args[0]); *out = kz_kir_i64(s > 0 && g_datasets[s] ? dataset_label_width(g_datasets[s]) : 0); return 1; }
    if (strcmp(name, "dataset_features") == 0 && nargs >= 1) { int s = ml_dataset_slot(args[0]); *out = kz_kir_i64(s > 0 && g_datasets[s] ? dataset_feature_cols(g_datasets[s]) : 0); return 1; }
    if (strcmp(name, "dataset_line") == 0 && nargs >= 1) { int s = ml_dataset_slot(args[0]); const char *ln = (s > 0 && g_datasets[s]) ? dataset_line(g_datasets[s]) : NULL; *out = kz_kir_str(ln ? ln : ""); return 1; }
    if (strcmp(name, "dataset_error") == 0 && nargs >= 1) { int s = ml_dataset_slot(args[0]); const char *e = dataset_error(s > 0 ? g_datasets[s] : NULL); *out = kz_kir_str(e ? e : ""); return 1; }
    if (strcmp(name, "dataset_close") == 0 && nargs >= 1) {
        int s = ml_dataset_slot(args[0]);
        if (s > 0 && g_datasets[s]) { dataset_close(g_datasets[s]); g_datasets[s] = NULL; *out = kz_kir_bool(1); return 1; }
        *out = kz_kir_bool(0); return 1;
    }
    if (strcmp(name, "csv_prepare_error") == 0) { const char *e = dataset_prepare_error(); *out = kz_kir_str(e ? e : ""); return 1; }

    /* ---- SafeTensors & GGUF persistence ---- */
    if (strcmp(name, "safetensors_error") == 0) { const char *e = safetensors_last_error(); *out = kz_kir_str(e ? e : ""); return 1; }
    if (strcmp(name, "gguf_save_error") == 0) { const char *e = kaze_gguf_save_error(); *out = kz_kir_str(e ? e : ""); return 1; }
    if (strcmp(name, "load_safetensors") == 0 && nargs >= 2) {
        *out = ml_wrap_tensor(load_safetensors(pa, kz_kir_as_cstr(args[0]), kz_kir_as_cstr(args[1])));
        return 1;
    }
    if (strcmp(name, "save_safetensors") == 0 && nargs >= 3) {
        const char *meta = nargs >= 4 ? kz_kir_as_cstr(args[3]) : NULL;
        *out = kz_kir_bool(save_safetensors_tensor(kz_kir_as_cstr(args[0]), kz_kir_as_cstr(args[1]), ml_unwrap_tensor(args[2]), (meta && meta[0]) ? meta : NULL));
        return 1;
    }
    if (strcmp(name, "save_gguf") == 0 && nargs >= 3) {
        const char *tn = kz_kir_as_cstr(args[1]);
        const kaze_tensor_t *tp = ml_unwrap_tensor(args[2]);
        *out = kz_kir_bool(tp ? kaze_gguf_save(kz_kir_as_cstr(args[0]), &tn, &tp, 1u, NULL, NULL, 0u) : false);
        return 1;
    }

    if (g_prev_ext != NULL) return g_prev_ext(name, nargs, args, out);
    return 0;
}

void kz_kir_ml_register(void)
{
    kz_kir_ext_fn cur = kz_kir_rt_get_ext();
    if (cur != kz_kir_ml_dispatch) {
        g_prev_ext = cur;
        kz_kir_rt_set_ext(kz_kir_ml_dispatch);
    }
}
