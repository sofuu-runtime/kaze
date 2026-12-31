/* kaze_kir_rt.h — shared NaN-boxed runtime ABI for ALL Plan 35 KIR backends.
 *
 * One runtime implementation linked against dist/kaze_rt.c and used identically
 * by:
 *   - KIR -> C99      (compiler/kir_to_c99.kaze)
 *   - KIR -> QBE      (compiler/kir_to_qbe.kaze)
 *   - KIR -> KazeBC2  (compiler/kir_to_bc.kaze + dist/kaze_kir_bc.c)
 *
 * Representation: NaN-boxed 64-bit value (`typedef uint64_t KzKirVal`).
 *   - Raw IEEE-754 double (including -0.0, +0.0, Inf, -Inf, subnormals, qNaN):
 *     stored unboxed directly in the 64 bits — ZERO arena allocations!
 *   - Tagged quiet-NaN space (top 16 bits 0xFFF9..0xFFFC):
 *       0xFFF9_0000_0000_0000 : UNIT
 *       0xFFFA_0000_0000_000b : BOOL
 *       0xFFFB_xxxx_xxxx_xxxx : signed 48-bit inline i64 (zero alloc!)
 *       0xFFFC_xxxx_xxxx_xxxx : 48-bit pointer to arena KzKirObj*
 *                               (STR, VEC, REC, BUF, VBUF, NUMS, SLOT, ERR,
 *                                boxed big i64 outside ±2^47, FIBER, CHAN)
 *   - Single uniform 64-bit scalar register (QBE `l`, C `uint64_t`, wasm `i64`):
 *     zero aggregate-return ABI drift and zero boxing churn on numeric code.
 *   - Zero setjmp/longjmp. Pure ANSI C99. Compiles under -Wall -Wextra -Werror
 *     and -DKAZE_NO_HEAP.
 */
#ifndef KAZE_KIR_RT_H
#define KAZE_KIR_RT_H

#include <stddef.h>
#include <stdint.h>

#include "kaze_rt.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef uint64_t KzKirVal;

/* NaN-box tags */
#define KZ_KIR_QNAN_CANON  ((uint64_t)0x7FF8000000000000ULL)
#define KZ_KIR_TAG_MASK    ((uint64_t)0xFFFF000000000000ULL)
#define KZ_KIR_PAY_MASK    ((uint64_t)0x0000FFFFFFFFFFFFULL)
#define KZ_KIR_TAG_UNIT    ((uint64_t)0xFFF9000000000000ULL)
#define KZ_KIR_TAG_BOOL    ((uint64_t)0xFFFA000000000000ULL)
#define KZ_KIR_TAG_I48     ((uint64_t)0xFFFB000000000000ULL)
#define KZ_KIR_TAG_OBJ     ((uint64_t)0xFFFC000000000000ULL)

typedef enum KzKirKind {
    KZ_KIR_UNIT   = 0,
    KZ_KIR_BOOL   = 1,
    KZ_KIR_I64    = 2,
    KZ_KIR_F64    = 3,
    KZ_KIR_STR    = 4,
    KZ_KIR_VEC    = 5,
    KZ_KIR_SLOT   = 6,
    KZ_KIR_ERR    = 7,
    KZ_KIR_REC    = 8,
    KZ_KIR_BUF    = 9,
    KZ_KIR_VBUF   = 10,
    KZ_KIR_NUMS   = 11,
    KZ_KIR_MAP    = 12,
    KZ_KIR_FIBER  = 13,
    KZ_KIR_CHAN   = 14
} KzKirKind;

typedef struct KzKirVec {
    KzKirVal *items;
    size_t len;
    size_t cap;
} KzKirVec;

typedef struct KzKirRec {
    const char *type_name;
    const char **keys;
    KzKirVal *vals;
    size_t count;
} KzKirRec;

typedef struct KzKirBuf {
    char *data;
    size_t len;
    size_t cap;
} KzKirBuf;

typedef struct KzKirNums {
    double *items;
    size_t len;
    size_t cap;
} KzKirNums;

typedef struct KzKirChan {
    KzKirVal *ring;
    size_t head;
    size_t tail;
    size_t count;
    size_t cap;
} KzKirChan;

typedef struct KzKirObj {
    int32_t kind;
    int32_t flags;
    union {
        int64_t    i;
        struct { const char *ptr; size_t len; } s;
        KzKirVec  *v;
        KzKirRec  *rec;
        KzKirBuf  *buf;
        KzKirNums *nums;
        KzKirVal  *slot;
        KzKirChan *chan;
        struct { int64_t id; int64_t state; int64_t done; int64_t cancelled; KzKirVal ret; } fiber;
        struct { const char *code; const char *msg; } err;
    } as;
} KzKirObj;

/* Optional hosted extension hook (dist/kaze_kir_ext.c / kaze_kir_ml.c / kaze_kir_http.c). */
typedef int (*kz_kir_ext_fn)(const char *name, int64_t nargs, KzKirVal *args, KzKirVal *out);
void kz_kir_rt_set_ext(kz_kir_ext_fn fn);
kz_kir_ext_fn kz_kir_rt_get_ext(void);

/* Optional board-sim / bare-metal MMIO hook. */
typedef uint32_t (*kz_kir_mmio_fn)(uint32_t addr, int width, int is_write, uint32_t value);
void kz_kir_rt_set_mmio(kz_kir_mmio_fn fn);

/* Reentrant embed API support (compiler/embed_api_c.c) */
typedef struct KzKirSavedState {
    kaze_arena_t arena;
    kaze_arena_t scratch;
    kaze_arena_t *home;
    int scratch_ready;
    int ready;
    uint64_t fuel_limit;
    uint64_t fuel_used;
    int64_t depth;
    int exit_code;
    int argc;
    char **argv;
    char source_path[4096];
    char file_err[256];
    int try_depth;
    int err_active;
    KzKirVal err_val;
    kaze_path_hook_fn path_hook;
    void *path_hook_ctx;
} KzKirSavedState;

void kz_kir_rt_enter_embed(KzKirSavedState *saved, kaze_arena_t *arena,
                           kaze_path_hook_fn hook, void *hook_ctx);
void kz_kir_rt_leave_embed(KzKirSavedState *saved, kaze_arena_t *arena,
                           int *out_exit_code);
void kz_kir_rt_set_source_path(const char *path);

/* Lifecycle (uses kaze_rt.c arena) */
void kz_kir_rt_init(void);
void kz_kir_rt_set_args(int argc, char **argv);
void kz_kir_rt_shutdown(void);
void kz_kir_rt_add_shutdown(void (*fn)(void));
kaze_arena_t *kz_kir_rt_arena(void);
void kz_kir_rt_set_fuel(uint64_t limit);
KzKirVal kz_kir_param(const char *fn_name, const char *name,
                      const char *ty, int64_t pos_idx);
int kz_kir_entry_finish(KzKirVal v);
int kz_kir_no_main(void);

/* Stack-slot & static-literal fast paths for C99 (zero arena allocations!). */
static inline KzKirVal kz_kir_slot_stack(KzKirObj *o, KzKirVal *cell)
{
    o->kind = KZ_KIR_SLOT;
    o->flags = 0;
    o->as.slot = cell;
    return KZ_KIR_TAG_OBJ | ((uint64_t)(uintptr_t)o & KZ_KIR_PAY_MASK);
}

static inline KzKirVal kz_kir_str_lit(KzKirObj *o, const char *s, size_t n)
{
    if (o->as.s.ptr == NULL) {
        o->kind = KZ_KIR_STR;
        o->flags = 1;
        o->as.s.ptr = s;
        o->as.s.len = n;
    }
    return KZ_KIR_TAG_OBJ | ((uint64_t)(uintptr_t)o & KZ_KIR_PAY_MASK);
}

/* Constants & slots */
KzKirVal kz_kir_unit(void);
KzKirVal kz_kir_bool(int64_t b);
KzKirVal kz_kir_i64(int64_t n);
KzKirVal kz_kir_f64(double d);
KzKirVal kz_kir_str(const char *s);
KzKirVal kz_kir_str_n(const char *s, size_t n);
KzKirVal kz_kir_slot_alloc(int64_t region_id, int64_t bytes, int64_t align);
void     kz_kir_store(KzKirVal slot, KzKirVal val);
KzKirVal kz_kir_load(KzKirVal slot);
void     kz_kir_secret_zero(KzKirVal slot, int64_t bytes);

/* Checked / wrapping / saturating i64 arithmetic */
KzKirVal kz_kir_iadd_checked(KzKirVal a, KzKirVal b, int64_t line);
KzKirVal kz_kir_isub_checked(KzKirVal a, KzKirVal b, int64_t line);
KzKirVal kz_kir_imul_checked(KzKirVal a, KzKirVal b, int64_t line);
KzKirVal kz_kir_idiv_checked(KzKirVal a, KzKirVal b, int64_t line);
KzKirVal kz_kir_imod_checked(KzKirVal a, KzKirVal b, int64_t line);
KzKirVal kz_kir_iadd_wrap(KzKirVal a, KzKirVal b);
KzKirVal kz_kir_isub_wrap(KzKirVal a, KzKirVal b);
KzKirVal kz_kir_imul_wrap(KzKirVal a, KzKirVal b);
KzKirVal kz_kir_iadd_sat(KzKirVal a, KzKirVal b);
KzKirVal kz_kir_isub_sat(KzKirVal a, KzKirVal b);
KzKirVal kz_kir_imul_sat(KzKirVal a, KzKirVal b);

/* f64 arithmetic & finiteness */
KzKirVal kz_kir_fadd(KzKirVal a, KzKirVal b);
KzKirVal kz_kir_fsub(KzKirVal a, KzKirVal b);
KzKirVal kz_kir_fmul(KzKirVal a, KzKirVal b);
KzKirVal kz_kir_fdiv(KzKirVal a, KzKirVal b);
void     kz_kir_fassert_finite(KzKirVal v, int64_t line);

/* Generic / polymorphic operators */
KzKirVal kz_kir_add(KzKirVal a, KzKirVal b, int64_t line);
KzKirVal kz_kir_sub(KzKirVal a, KzKirVal b, int64_t line);
KzKirVal kz_kir_mul(KzKirVal a, KzKirVal b, int64_t line);
KzKirVal kz_kir_div(KzKirVal a, KzKirVal b, int64_t line);
KzKirVal kz_kir_mod(KzKirVal a, KzKirVal b, int64_t line);
KzKirVal kz_kir_pow(KzKirVal a, KzKirVal b, int64_t line);
KzKirVal kz_kir_bit_and(KzKirVal a, KzKirVal b);
KzKirVal kz_kir_bit_or(KzKirVal a, KzKirVal b);
KzKirVal kz_kir_bit_xor(KzKirVal a, KzKirVal b);
KzKirVal kz_kir_bit_not(KzKirVal a);
KzKirVal kz_kir_bit_shl(KzKirVal a, KzKirVal b);
KzKirVal kz_kir_bit_shr(KzKirVal a, KzKirVal b);
KzKirVal kz_kir_bit_shl_checked(KzKirVal a, KzKirVal b, int64_t line);
KzKirVal kz_kir_bit_shr_checked(KzKirVal a, KzKirVal b, int64_t line);

/* Plan 33 R1/R2/R3: explicit conversions, finiteness, Option/Result, clone_into */
KzKirVal kz_kir_to_f64(KzKirVal a);
KzKirVal kz_kir_floor_i64(KzKirVal a, int64_t line);
KzKirVal kz_kir_round_i64(KzKirVal a, int64_t line);
KzKirVal kz_kir_trunc_i64(KzKirVal a, int64_t line);
KzKirVal kz_kir_is_finite(KzKirVal a);
KzKirVal kz_kir_option_some(KzKirVal v);
KzKirVal kz_kir_option_none(void);
KzKirVal kz_kir_result_ok_val(KzKirVal v);
KzKirVal kz_kir_result_err_val(KzKirVal code, KzKirVal msg);
KzKirVal kz_kir_clone_into(KzKirVal v);

/* Comparisons & truthiness */
int64_t  kz_kir_truthy(KzKirVal v);
KzKirVal kz_kir_is_truthy(KzKirVal v);
KzKirVal kz_kir_eq(KzKirVal a, KzKirVal b);
KzKirVal kz_kir_ne(KzKirVal a, KzKirVal b);
KzKirVal kz_kir_lt(KzKirVal a, KzKirVal b);
KzKirVal kz_kir_le(KzKirVal a, KzKirVal b);
KzKirVal kz_kir_gt(KzKirVal a, KzKirVal b);
KzKirVal kz_kir_ge(KzKirVal a, KzKirVal b);
KzKirVal kz_kir_and(KzKirVal a, KzKirVal b);
KzKirVal kz_kir_or(KzKirVal a, KzKirVal b);
KzKirVal kz_kir_not(KzKirVal a);

/* Collections, records & strings */
KzKirVal kz_kir_vec_new(int64_t n);
void     kz_kir_vec_push(KzKirVal vec, KzKirVal item);
KzKirVal kz_kir_add_own(KzKirVal acc, KzKirVal part, int64_t line);
KzKirVal kz_kir_list_append_own(KzKirVal acc, KzKirVal item);
KzKirVal kz_kir_len(KzKirVal v);
void     kz_kir_bounds_check(KzKirVal idx, KzKirVal len, int64_t line);
KzKirVal kz_kir_index_get(KzKirVal coll, KzKirVal idx, int64_t line);
KzKirVal kz_kir_record_new(const char *type_name, int64_t nfields,
                           const char **keys, KzKirVal *vals);
KzKirVal kz_kir_field_get(KzKirVal obj, const char *field);
KzKirVal kz_kir_iter_has_next(KzKirVal src, KzKirVal cnt_slot);
KzKirVal kz_kir_iter_next(KzKirVal src, KzKirVal cnt_slot);
KzKirVal kz_kir_result_ok(KzKirVal v);
KzKirVal kz_kir_to_text(KzKirVal v);

/* Runtime guards & traps (Plan 31/35 boundary outcomes) */
void kz_kir_loop_tick(KzKirVal cnt_slot, int64_t bound, int64_t line);
void kz_kir_frame_enter(int64_t bound, const char *fn_name, int64_t line);
void kz_kir_frame_leave(void);
void kz_kir_fuel_tick(int64_t line);
void kz_kir_trap(const char *outcome, const char *code, int64_t line);

/* Builtins & capabilities (uniform across C99, QBE, KazeBC2) */
KzKirVal kz_kir_call_cap(const char *family, const char *verb,
                         const char *effect, int64_t nargs, KzKirVal *args);
KzKirVal kz_kir_builtin(const char *name, int64_t nargs, KzKirVal *args);

/* Test-only declarative capability mock registry (zero cost when empty) */
void    kz_kir_mock_clear(void);
void    kz_kir_mock_set(const char *family, const char *verb, KzKirVal val);
void    kz_kir_mock_set_pat(const char *family, const char *verb, const char *arg_pat, KzKirVal val);
void    kz_kir_mock_fail(const char *family, const char *verb, const char *code);
void    kz_kir_mock_fail_pat(const char *family, const char *verb, const char *arg_pat, const char *code);
int64_t kz_kir_mock_calls(const char *family, const char *verb);

/* Deterministic SplitMix64 property-test PRNG, generators, and shrinking helpers */
int64_t  kz_kir_prop_seed(int64_t default_seed);
KzKirVal kz_kir_prop_gen_num(int64_t seed, int64_t trial, int64_t lo, int64_t hi);
KzKirVal kz_kir_prop_gen_bool(int64_t seed, int64_t trial);
KzKirVal kz_kir_prop_gen_text(int64_t seed, int64_t trial, int64_t max_len);
KzKirVal kz_kir_prop_gen_list(int64_t seed, int64_t trial, int64_t max_len);
KzKirVal kz_kir_prop_shrink_num(int64_t cur);
KzKirVal kz_kir_prop_shrink_text(KzKirVal cur, int64_t step);
KzKirVal kz_kir_prop_shrink_list(KzKirVal cur, int64_t step);
void     kz_kir_prop_report(const char *name, int64_t seed, KzKirVal orig, KzKirVal shrunk, const char *err);

/* Monotonic clock helper (ms) for structured `within <duration>:` guards */
int64_t  kz_kir_now_ms(void);

/* Constant-time & volatile zeroization primitives (Plan 34 S4) */
void     kz_kir_memzero(void *ptr, size_t n);
KzKirVal kz_kir_ct_eq(KzKirVal a, KzKirVal b);
KzKirVal kz_kir_ct_select(KzKirVal cond, KzKirVal a, KzKirVal b);

/* Small helpers for entry printing / formatting / extension bridges */
void        kz_kir_print_val(KzKirVal v);
int         kz_kir_exit_code(KzKirVal v);
double      kz_kir_as_f64(KzKirVal v);
int64_t     kz_kir_as_i64(KzKirVal v);
const char *kz_kir_as_cstr(KzKirVal v);
int         kz_kir_kind_of(KzKirVal v);

/* Fixed-arity call wrappers for dumb QBE encoder */
KzKirVal kz_kir_builtin0(const char *name);
KzKirVal kz_kir_builtin1(const char *name, KzKirVal a0);
KzKirVal kz_kir_builtin2(const char *name, KzKirVal a0, KzKirVal a1);
KzKirVal kz_kir_builtin3(const char *name, KzKirVal a0, KzKirVal a1, KzKirVal a2);
KzKirVal kz_kir_cap0(const char *fam, const char *verb, const char *eff);
KzKirVal kz_kir_cap1(const char *fam, const char *verb, const char *eff, KzKirVal a0);
KzKirVal kz_kir_cap2(const char *fam, const char *verb, const char *eff, KzKirVal a0, KzKirVal a1);

#ifdef __cplusplus
}
#endif

#endif /* KAZE_KIR_RT_H */
