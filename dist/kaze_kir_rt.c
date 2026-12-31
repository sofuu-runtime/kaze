/* kaze_kir_rt.c — single shared NaN-boxed runtime for Plan 35 KIR backends.
 *
 * Linked against dist/kaze_rt.c by KIR->C99, KIR->QBE, and KIR->KazeBC2 (v6).
 * Every f64, bool, unit, and signed 48-bit i64 lives directly inside the
 * 64-bit KzKirVal scalar with ZERO arena allocations. Zero setjmp/longjmp.
 */
#include "kaze_kir_rt.h"

#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <dirent.h>
#include <unistd.h>
#include <fcntl.h>
#include <ctype.h>

#if defined(__EMSCRIPTEN__)
/* Emscripten hides mkstemp under -std=c99 even though libc provides it. */
extern int mkstemp(char *);
#endif

/* Hosted bin/bit/ioq bridge. A weak empty default lets KAZE_NO_HEAP and
 * bare-metal links of kaze_kir_rt.c succeed; kaze_kir_ext.c overrides it. */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((weak)) void kz_kir_ext_register(void) {}
#else
void kz_kir_ext_register(void);
#endif

#define KZ_KIR_CALL_MAX   256
#define KZ_KIR_ARENA_DEF  (16u * 1024u * 1024u)
#define KZ_KIR_I48_MIN    (-((int64_t)1 << 47))
#define KZ_KIR_I48_MAX    (((int64_t)1 << 47) - 1)
#define KZ_KIR_STR_SLACK_MAGIC ((uint32_t)0x4b5a5353u)
#define KZ_KIR_VEC_SLACK_MAGIC ((uint32_t)0x4b5a5653u)

typedef struct KzKirStrHdr { uint32_t magic; uint32_t cap; size_t used; } KzKirStrHdr;
typedef struct KzKirVecHdr { uint32_t magic; uint32_t cap; size_t used; } KzKirVecHdr;

static kaze_arena_t g_kir_arena;
static kaze_arena_t g_kir_scratch;
static kaze_arena_t *g_kir_home = &g_kir_arena;
static int g_kir_scratch_ready = 0;
static int g_kir_ready = 0;
static uint64_t g_kir_fuel_limit = 0;
static uint64_t g_kir_fuel_used = 0;
static const char *g_kir_frames[KZ_KIR_CALL_MAX];
static int64_t g_kir_depth = 0;
static int g_kir_exit_code = 0;
static int g_kir_argc = 0;
static char **g_kir_argv = NULL;
static char g_kir_source_path[4096];
static char g_kir_file_err[256];
static kz_kir_ext_fn g_kir_ext_fn = NULL;
static kz_kir_mmio_fn g_kir_mmio_fn = NULL;
#define KZ_KIR_MAX_SHUTDOWN 16
static void (*g_kir_shutdown_fns[KZ_KIR_MAX_SHUTDOWN])(void);
static int g_kir_nshutdown = 0;

/* Zero-setjmp catchable fault slot (capabilities & OOM stay fatal). */
static int g_kir_try_depth = 0;
static int g_kir_err_active = 0;
static KzKirVal g_kir_err_val = KZ_KIR_TAG_UNIT;

/* Cached empty & 1-byte strings (zero alloc). */
static KzKirObj g_kir_empty_obj;
static KzKirObj g_kir_byte_objs[256];
static char     g_kir_byte_buf[256][2];
static int      g_kir_strs_ready = 0;

/* ── NaN-box helpers ───────────────────────────────────────────────────── */

static inline KzKirVal kz_box_f64(double d)
{
    uint64_t u;
    if (isnan(d)) return KZ_KIR_QNAN_CANON;
    memcpy(&u, &d, sizeof u);
    return u;
}

static inline double kz_unbox_f64(KzKirVal v)
{
    double d;
    memcpy(&d, &v, sizeof d);
    return d;
}

static inline int kz_is_tagged(KzKirVal v)
{
    return (v & KZ_KIR_TAG_MASK) >= KZ_KIR_TAG_UNIT &&
           (v & KZ_KIR_TAG_MASK) <= KZ_KIR_TAG_OBJ;
}

static inline int kz_is_f64(KzKirVal v) { return !kz_is_tagged(v); }
static inline int kz_is_unit(KzKirVal v) { return v == KZ_KIR_TAG_UNIT; }
static inline int kz_is_bool(KzKirVal v) { return (v & KZ_KIR_TAG_MASK) == KZ_KIR_TAG_BOOL; }
static inline int kz_is_i48(KzKirVal v) { return (v & KZ_KIR_TAG_MASK) == KZ_KIR_TAG_I48; }
static inline int kz_is_obj(KzKirVal v) { return (v & KZ_KIR_TAG_MASK) == KZ_KIR_TAG_OBJ; }

static inline KzKirObj *kz_as_obj(KzKirVal v)
{
    return (KzKirObj *)(uintptr_t)(v & KZ_KIR_PAY_MASK);
}

static inline KzKirVal kz_box_obj(KzKirObj *o)
{
    return KZ_KIR_TAG_OBJ | ((uint64_t)(uintptr_t)o & KZ_KIR_PAY_MASK);
}

static inline int64_t kz_unbox_i48(KzKirVal v)
{
    uint64_t p = v & KZ_KIR_PAY_MASK;
    if (p & ((uint64_t)1 << 47)) p |= KZ_KIR_TAG_MASK;
    return (int64_t)p;
}

static inline int kz_kind(KzKirVal v)
{
    if (kz_is_unit(v)) return KZ_KIR_UNIT;
    if (kz_is_bool(v)) return KZ_KIR_BOOL;
    if (kz_is_i48(v)) return KZ_KIR_I64;
    if (kz_is_obj(v)) { KzKirObj *o = kz_as_obj(v); return o ? o->kind : KZ_KIR_UNIT; }
    return KZ_KIR_F64;
}

static void kz_kir_ensure_init(void)
{
    if (!g_kir_ready) {
        if (!kaze_arena_init_heap(&g_kir_arena, KZ_KIR_ARENA_DEF)) {
            fprintf(stderr, "E_KAZE_OOM: cannot initialize KIR runtime arena\n");
            exit(70);
        }
        g_kir_ready = 1;
    }
    if (!g_kir_strs_ready) {
        int i;
        g_kir_empty_obj.kind = KZ_KIR_STR;
        g_kir_empty_obj.flags = 1;
        g_kir_empty_obj.as.s.ptr = "";
        g_kir_empty_obj.as.s.len = 0u;
        for (i = 0; i < 256; i++) {
            g_kir_byte_buf[i][0] = (char)i;
            g_kir_byte_buf[i][1] = '\0';
            g_kir_byte_objs[i].kind = KZ_KIR_STR;
            g_kir_byte_objs[i].flags = 1;
            g_kir_byte_objs[i].as.s.ptr = g_kir_byte_buf[i];
            g_kir_byte_objs[i].as.s.len = 1u;
        }
        g_kir_strs_ready = 1;
    }
}

void kz_kir_rt_set_source_path(const char *path)
{
    if (path && path[0]) snprintf(g_kir_source_path, sizeof g_kir_source_path, "%s", path);
    else g_kir_source_path[0] = '\0';
}

void kz_kir_rt_enter_embed(KzKirSavedState *saved, kaze_arena_t *arena,
                           kaze_path_hook_fn hook, void *hook_ctx)
{
    saved->arena = g_kir_arena;
    saved->scratch = g_kir_scratch;
    saved->home = g_kir_home;
    saved->scratch_ready = g_kir_scratch_ready;
    saved->ready = g_kir_ready;
    saved->fuel_limit = g_kir_fuel_limit;
    saved->fuel_used = g_kir_fuel_used;
    saved->depth = g_kir_depth;
    saved->exit_code = g_kir_exit_code;
    saved->argc = g_kir_argc;
    saved->argv = g_kir_argv;
    memcpy(saved->source_path, g_kir_source_path, sizeof g_kir_source_path);
    memcpy(saved->file_err, g_kir_file_err, sizeof g_kir_file_err);
    saved->try_depth = g_kir_try_depth;
    saved->err_active = g_kir_err_active;
    saved->err_val = g_kir_err_val;
    kaze_rt_get_path_hook(&saved->path_hook, &saved->path_hook_ctx);
    kaze_rt_set_path_hook(hook, hook_ctx);

    g_kir_arena = *arena;
    kaze_arena_reset(&g_kir_arena);
    memset(&g_kir_scratch, 0, sizeof g_kir_scratch);
    g_kir_scratch_ready = 0;
    g_kir_home = &g_kir_arena;
    g_kir_ready = 1;
    g_kir_fuel_limit = 0;
    g_kir_fuel_used = 0;
    g_kir_depth = 0;
    g_kir_exit_code = 0;
    g_kir_argc = 0;
    g_kir_argv = NULL;
    g_kir_source_path[0] = '\0';
    g_kir_file_err[0] = '\0';
    g_kir_try_depth = 0;
    g_kir_err_active = 0;
    g_kir_err_val = KZ_KIR_TAG_UNIT;
    kz_kir_ensure_init();
}

void kz_kir_rt_leave_embed(KzKirSavedState *saved, kaze_arena_t *arena,
                           int *out_exit_code)
{
    if (g_kir_scratch_ready) {
        kaze_arena_free(&g_kir_scratch);
        g_kir_scratch_ready = 0;
    }
    *arena = g_kir_arena;
    if (out_exit_code) *out_exit_code = g_kir_exit_code;

    g_kir_arena = saved->arena;
    g_kir_scratch = saved->scratch;
    g_kir_home = saved->home;
    g_kir_scratch_ready = saved->scratch_ready;
    g_kir_ready = saved->ready;
    g_kir_fuel_limit = saved->fuel_limit;
    g_kir_fuel_used = saved->fuel_used;
    g_kir_depth = saved->depth;
    g_kir_exit_code = saved->exit_code;
    g_kir_argc = saved->argc;
    g_kir_argv = saved->argv;
    memcpy(g_kir_source_path, saved->source_path, sizeof g_kir_source_path);
    memcpy(g_kir_file_err, saved->file_err, sizeof g_kir_file_err);
    g_kir_try_depth = saved->try_depth;
    g_kir_err_active = saved->err_active;
    g_kir_err_val = saved->err_val;
    kaze_rt_set_path_hook(saved->path_hook, saved->path_hook_ctx);
}

void kz_kir_rt_set_ext(kz_kir_ext_fn fn) { g_kir_ext_fn = fn; }
kz_kir_ext_fn kz_kir_rt_get_ext(void) { return g_kir_ext_fn; }
void kz_kir_rt_set_mmio(kz_kir_mmio_fn fn) { g_kir_mmio_fn = fn; }

void kz_kir_rt_init(void)
{
    kz_kir_ensure_init();
    g_kir_home = &g_kir_arena;
    g_kir_fuel_used = 0;
    g_kir_depth = 0;
    g_kir_exit_code = 0;
    g_kir_try_depth = 0;
    g_kir_err_active = 0;
    g_kir_err_val = KZ_KIR_TAG_UNIT;
    g_kir_source_path[0] = '\0';
    g_kir_file_err[0] = '\0';
    kz_kir_ext_register();
}

void kz_kir_rt_set_args(int argc, char **argv)
{
    g_kir_argc = argc;
    g_kir_argv = argv;
}

void kz_kir_rt_add_shutdown(void (*fn)(void))
{
    int i;
    if (fn == NULL) return;
    for (i = 0; i < g_kir_nshutdown; i++) {
        if (g_kir_shutdown_fns[i] == fn) return;
    }
    if (g_kir_nshutdown < KZ_KIR_MAX_SHUTDOWN) {
        g_kir_shutdown_fns[g_kir_nshutdown++] = fn;
    }
}

static void kz_kir_trace_close(void);

void kz_kir_rt_shutdown(void)
{
    int i;
    kz_kir_trace_close();
    for (i = g_kir_nshutdown - 1; i >= 0; i--) {
        if (g_kir_shutdown_fns[i] != NULL) g_kir_shutdown_fns[i]();
        g_kir_shutdown_fns[i] = NULL;
    }
    g_kir_nshutdown = 0;
    if (g_kir_scratch_ready) {
        kaze_arena_free(&g_kir_scratch);
        g_kir_scratch_ready = 0;
    }
    g_kir_home = &g_kir_arena;
    if (g_kir_ready) {
        kaze_arena_free(&g_kir_arena);
        g_kir_ready = 0;
    }
}

kaze_arena_t *kz_kir_rt_arena(void)
{
    kz_kir_ensure_init();
    return g_kir_home;
}

void kz_kir_rt_set_fuel(uint64_t limit)
{
    g_kir_fuel_limit = limit;
    g_kir_fuel_used = 0;
}

static KzKirObj *kz_kir_alloc_obj(int32_t kind)
{
    KzKirObj *o;
    kz_kir_ensure_init();
    o = (KzKirObj *)kmalloc(g_kir_home, sizeof *o);
    if (o == NULL) kz_kir_trap("Fatal", "E_KAZE_OOM", 0);
    memset(o, 0, sizeof *o);
    o->kind = kind;
    return o;
}

double kz_kir_as_f64(KzKirVal v)
{
    if (kz_is_f64(v)) return kz_unbox_f64(v);
    if (kz_is_i48(v)) return (double)kz_unbox_i48(v);
    if (kz_is_bool(v)) return (double)(v & 1u);
    if (kz_is_obj(v)) {
        KzKirObj *o = kz_as_obj(v);
        if (o && o->kind == KZ_KIR_I64) return (double)o->as.i;
    }
    return 0.0;
}

int64_t kz_kir_as_i64(KzKirVal v)
{
    if (kz_is_i48(v)) return kz_unbox_i48(v);
    if (kz_is_f64(v)) return (int64_t)kz_unbox_f64(v);
    if (kz_is_bool(v)) return (int64_t)(v & 1u);
    if (kz_is_obj(v)) {
        KzKirObj *o = kz_as_obj(v);
        if (o && o->kind == KZ_KIR_I64) return o->as.i;
    }
    return 0;
}

const char *kz_kir_as_cstr(KzKirVal v)
{
    if (kz_is_obj(v)) {
        KzKirObj *o = kz_as_obj(v);
        if (o && o->kind == KZ_KIR_STR && o->as.s.ptr) {
            /* If a later persistent slack-append wrote past this alias's len,
             * materialize a NUL-terminated copy so C APIs never see the tail. */
            if ((o->flags & 4) != 0 && o->as.s.ptr[o->as.s.len] != '\0') {
                char *buf = (char *)kmalloc(g_kir_home, o->as.s.len + 1u);
                if (!buf) { kz_kir_trap("Fatal", "E_KAZE_OOM", 0); return ""; }
                memcpy(buf, o->as.s.ptr, o->as.s.len);
                buf[o->as.s.len] = '\0';
                o->as.s.ptr = buf;
                o->flags &= ~4;
            }
            return o->as.s.ptr;
        }
    }
    return "";
}

int kz_kir_kind_of(KzKirVal v)
{
    return kz_kind(v);
}

static void kz_kir_fmt_f64(char *buf, size_t cap, double d)
{
    double r;
    if (d == 0.0) {
        snprintf(buf, cap, "%s", signbit(d) ? "-0" : "0");
        return;
    }
    if (isfinite(d) && d == floor(d) && fabs(d) < 1e15) {
        snprintf(buf, cap, "%.0f", d);
        return;
    }
    snprintf(buf, cap, "%.15g", d);
    r = strtod(buf, NULL);
    if (r == d) return;
    snprintf(buf, cap, "%.16g", d);
    r = strtod(buf, NULL);
    if (r == d) return;
    snprintf(buf, cap, "%.17g", d);
}

static KzKirVal kz_kir_parse_cli_val(const char *raw, const char *ty)
{
    if (ty && strcmp(ty, "bool") == 0) {
        if (strcmp(raw, "true") == 0 || strcmp(raw, "1") == 0) return kz_kir_bool(1);
        return kz_kir_bool(0);
    }
    if (ty && strcmp(ty, "str_view") == 0) return kz_kir_str(raw);
    if (ty && (strcmp(ty, "f64") == 0 || strcmp(ty, "i64") == 0)) {
        char *ep = NULL;
        double d = strtod(raw, &ep);
        if (ep != raw && ep && *ep == '\0') {
            if (d == floor(d) && fabs(d) < 9e15) return kz_kir_i64((int64_t)d);
            return kz_kir_f64(d);
        }
        return kz_kir_f64(0.0);
    }
    if (strcmp(raw, "true") == 0) return kz_kir_bool(1);
    if (strcmp(raw, "false") == 0) return kz_kir_bool(0);
    {
        char *ep = NULL;
        double d = strtod(raw, &ep);
        if (ep != raw && ep && *ep == '\0') {
            if (d == floor(d) && fabs(d) < 9e15) return kz_kir_i64((int64_t)d);
            return kz_kir_f64(d);
        }
    }
    return kz_kir_str(raw);
}

#ifdef KAZE_KIR_COMPILER_MAIN
static KzKirVal kz_kir_read_file_bytes(const char *path, int track_source);
#endif

KzKirVal kz_kir_param(const char *fn_name, const char *name,
                      const char *ty, int64_t pos_idx)
{
    int i, p = 0;
    size_t nlen = name ? strlen(name) : 0;
    const char *raw = NULL;
    char env_key[128];
    for (i = 1; i < g_kir_argc; i++) {
        if (strcmp(g_kir_argv[i], "--arg") == 0 && i + 1 < g_kir_argc) {
            const char *kv = g_kir_argv[++i];
            if (nlen > 0 && strncmp(kv, name, nlen) == 0 && kv[nlen] == '=') {
                raw = kv + nlen + 1;
                break;
            }
        }
    }
    if (raw == NULL && nlen > 0 && nlen + 7 < sizeof env_key) {
        size_t k;
        memcpy(env_key, "AGENT_", 6);
        for (k = 0; k < nlen; k++) {
            char c = name[k];
            env_key[6 + k] = (c >= 'a' && c <= 'z') ? (char)(c - 32) : c;
        }
        env_key[6 + nlen] = '\0';
        raw = getenv(env_key);
    }
    if (raw == NULL && pos_idx >= 0) {
        for (i = 1; i < g_kir_argc; i++) {
            if (strcmp(g_kir_argv[i], "--arg") == 0 && i + 1 < g_kir_argc) { i++; continue; }
            if (g_kir_argv[i][0] == '-') continue;
            if (p == pos_idx) { raw = g_kir_argv[i]; break; }
            p++;
        }
    }
    if (raw == NULL) {
#ifdef KAZE_KIR_COMPILER_MAIN
        return kz_kir_str("");
#else
        const char *ltype = (ty && strcmp(ty, "f64") == 0) ? "num" :
                            (ty && strcmp(ty, "i64") == 0) ? "num" :
                            (ty && strcmp(ty, "str_view") == 0) ? "text" :
                            (ty && strcmp(ty, "bool") == 0) ? "bool" : "value";
        fprintf(stderr, "E_KAZE_PARAM: parameter '%s' of '%s' is declared as %s and has no value; provide --arg %s=<value>, the environment variable AGENT_%s, or \"%s\" in the config file\n",
                name ? name : "?", fn_name ? fn_name : "main", ltype,
                name ? name : "?", name ? name : "?", name ? name : "?");
        kz_kir_rt_shutdown();
        exit(2);
#endif
    }
#ifdef KAZE_KIR_COMPILER_MAIN
    if (pos_idx == 1 && raw[0] != '\0') {
        struct stat st;
        if (stat(raw, &st) == 0 && S_ISREG(st.st_mode)) {
            return kz_kir_read_file_bytes(raw, 1);
        }
    }
#endif
    return kz_kir_parse_cli_val(raw, ty);
}

int kz_kir_entry_finish(KzKirVal v)
{
    int ec = g_kir_exit_code;
    kz_kir_print_val(v);
    kz_kir_rt_shutdown();
    return ec;
}

int kz_kir_no_main(void)
{
    printf("Kaze module loaded (no main entry)\n");
    kz_kir_rt_shutdown();
    return 0;
}

/* ── constants & slots ─────────────────────────────────────────────────── */

KzKirVal kz_kir_unit(void) { return KZ_KIR_TAG_UNIT; }
KzKirVal kz_kir_bool(int64_t b) { return KZ_KIR_TAG_BOOL | (uint64_t)(b ? 1 : 0); }

KzKirVal kz_kir_i64(int64_t n)
{
    if (n >= KZ_KIR_I48_MIN && n <= KZ_KIR_I48_MAX) {
        return KZ_KIR_TAG_I48 | ((uint64_t)n & KZ_KIR_PAY_MASK);
    }
    {
        KzKirObj *o = kz_kir_alloc_obj(KZ_KIR_I64);
        o->as.i = n;
        return kz_box_obj(o);
    }
}

KzKirVal kz_kir_f64(double d) { return kz_box_f64(d); }

KzKirVal kz_kir_str_n(const char *s, size_t n)
{
    KzKirObj *o;
    char *buf;
    kz_kir_ensure_init();
    if (n == 0u) return kz_box_obj(&g_kir_empty_obj);
    if (n == 1u && s != NULL) return kz_box_obj(&g_kir_byte_objs[(unsigned char)s[0]]);
    o = kz_kir_alloc_obj(KZ_KIR_STR);
    buf = (char *)kmalloc(g_kir_home, n + 1u);
    if (buf == NULL) kz_kir_trap("Fatal", "E_KAZE_OOM", 0);
    if (s != NULL) memcpy(buf, s, n);
    buf[n] = '\0';
    o->as.s.ptr = buf;
    o->as.s.len = n;
    return kz_box_obj(o);
}

KzKirVal kz_kir_str(const char *s)
{
    return kz_kir_str_n(s != NULL ? s : "", s != NULL ? strlen(s) : 0u);
}

KzKirVal kz_kir_slot_alloc(int64_t region_id, int64_t bytes, int64_t align)
{
    KzKirObj *s = kz_kir_alloc_obj(KZ_KIR_SLOT);
    KzKirVal *cell;
    (void)region_id; (void)bytes; (void)align;
    cell = (KzKirVal *)kmalloc(g_kir_home, sizeof *cell);
    if (cell == NULL) kz_kir_trap("Fatal", "E_KAZE_OOM", 0);
    *cell = KZ_KIR_TAG_UNIT;
    s->as.slot = cell;
    return kz_box_obj(s);
}

void kz_kir_store(KzKirVal slot, KzKirVal val)
{
    KzKirObj *o = kz_is_obj(slot) ? kz_as_obj(slot) : NULL;
    if (o == NULL || o->kind != KZ_KIR_SLOT || o->as.slot == NULL) {
        kz_kir_trap("Fatal", "E_KAZE_IR_INVALID", 0);
        return;
    }
    *o->as.slot = val;
}

KzKirVal kz_kir_load(KzKirVal slot)
{
    KzKirObj *o = kz_is_obj(slot) ? kz_as_obj(slot) : NULL;
    if (o == NULL || o->kind != KZ_KIR_SLOT || o->as.slot == NULL) return KZ_KIR_TAG_UNIT;
    return *o->as.slot;
}

void kz_kir_memzero(void *ptr, size_t n)
{
    volatile unsigned char *p = (volatile unsigned char *)ptr;
    size_t i;
    if (p == NULL || n == 0) return;
    for (i = 0; i < n; i++) p[i] = 0;
#if defined(__GNUC__) || defined(__clang__)
    __asm__ __volatile__("" : : "r"(p) : "memory");
#endif
}

void kz_kir_secret_zero(KzKirVal slot, int64_t bytes)
{
    KzKirObj *o = kz_is_obj(slot) ? kz_as_obj(slot) : NULL;
    (void)bytes;
    if (o == NULL || o->kind != KZ_KIR_SLOT || o->as.slot == NULL) return;
    if (kz_is_obj(*o->as.slot)) {
        KzKirObj *inner = kz_as_obj(*o->as.slot);
        if (inner != NULL && inner->kind == KZ_KIR_STR && inner->as.s.ptr != NULL && inner->as.s.len > 0) {
            kz_kir_memzero((void *)inner->as.s.ptr, inner->as.s.len);
        }
    }
    kz_kir_memzero(o->as.slot, sizeof *o->as.slot);
}

KzKirVal kz_kir_ct_eq(KzKirVal a, KzKirVal b)
{
    if (kz_is_obj(a) && kz_is_obj(b)) {
        KzKirObj *oa = kz_as_obj(a), *ob = kz_as_obj(b);
        if (oa && ob && oa->kind == KZ_KIR_STR && ob->kind == KZ_KIR_STR) {
            size_t la = oa->as.s.len, lb = ob->as.s.len;
            size_t mx = la > lb ? la : lb;
            unsigned char diff = (unsigned char)((la ^ lb) != 0 ? 1 : 0);
            size_t i;
            for (i = 0; i < mx; i++) {
                unsigned char ba = i < la ? (unsigned char)oa->as.s.ptr[i] : 0u;
                unsigned char bb = i < lb ? (unsigned char)ob->as.s.ptr[i] : 0u;
                diff |= (unsigned char)(ba ^ bb);
            }
            return kz_kir_bool(diff == 0u);
        }
    }
    {
        uint64_t ua = (uint64_t)a, ub = (uint64_t)b;
        uint64_t diff = ua ^ ub;
        return kz_kir_bool(diff == 0ULL);
    }
}

KzKirVal kz_kir_ct_select(KzKirVal cond, KzKirVal a, KzKirVal b)
{
    uint64_t c = (uint64_t)(kz_kir_truthy(cond) != 0);
    uint64_t mask = (uint64_t)0 - c;
    return ((uint64_t)a & mask) | ((uint64_t)b & ~mask);
}

/* ── checked / wrap / sat i64 arithmetic ───────────────────────────────── */

KzKirVal kz_kir_iadd_checked(KzKirVal a, KzKirVal b, int64_t line)
{
    int64_t x = kz_kir_as_i64(a), y = kz_kir_as_i64(b);
    if ((y > 0 && x > INT64_MAX - y) || (y < 0 && x < INT64_MIN - y)) {
        kz_kir_trap("Invalid", "E_KAZE_OVERFLOW", line);
        return KZ_KIR_TAG_UNIT;
    }
    return kz_kir_i64(x + y);
}

KzKirVal kz_kir_isub_checked(KzKirVal a, KzKirVal b, int64_t line)
{
    int64_t x = kz_kir_as_i64(a), y = kz_kir_as_i64(b);
    if ((y < 0 && x > INT64_MAX + y) || (y > 0 && x < INT64_MIN + y)) {
        kz_kir_trap("Invalid", "E_KAZE_OVERFLOW", line);
        return KZ_KIR_TAG_UNIT;
    }
    return kz_kir_i64(x - y);
}

KzKirVal kz_kir_imul_checked(KzKirVal a, KzKirVal b, int64_t line)
{
    int64_t x = kz_kir_as_i64(a), y = kz_kir_as_i64(b);
    if (x != 0 && y != 0) {
        if ((x == -1 && y == INT64_MIN) || (y == -1 && x == INT64_MIN)) {
            kz_kir_trap("Invalid", "E_KAZE_OVERFLOW", line); return KZ_KIR_TAG_UNIT;
        }
        if (x > 0 && y > 0 && x > INT64_MAX / y) { kz_kir_trap("Invalid", "E_KAZE_OVERFLOW", line); return KZ_KIR_TAG_UNIT; }
        if (x > 0 && y < 0 && y < INT64_MIN / x) { kz_kir_trap("Invalid", "E_KAZE_OVERFLOW", line); return KZ_KIR_TAG_UNIT; }
        if (x < 0 && y > 0 && x < INT64_MIN / y) { kz_kir_trap("Invalid", "E_KAZE_OVERFLOW", line); return KZ_KIR_TAG_UNIT; }
        if (x < 0 && y < 0 && x < INT64_MAX / y) { kz_kir_trap("Invalid", "E_KAZE_OVERFLOW", line); return KZ_KIR_TAG_UNIT; }
    }
    if ((x == 0 && y < 0) || (y == 0 && x < 0)) return kz_kir_i64(0);
    return kz_kir_i64(x * y);
}

KzKirVal kz_kir_idiv_checked(KzKirVal a, KzKirVal b, int64_t line)
{
    int64_t x = kz_kir_as_i64(a), y = kz_kir_as_i64(b);
    if (y == 0) { kz_kir_trap("Invalid", "E_KAZE_DIV0", line); return KZ_KIR_TAG_UNIT; }
    if (x == INT64_MIN && y == -1) { kz_kir_trap("Invalid", "E_KAZE_OVERFLOW", line); return KZ_KIR_TAG_UNIT; }
    return kz_kir_i64(x / y);
}

KzKirVal kz_kir_imod_checked(KzKirVal a, KzKirVal b, int64_t line)
{
    int64_t x = kz_kir_as_i64(a), y = kz_kir_as_i64(b);
    if (y == 0) { kz_kir_trap("Invalid", "E_KAZE_DIV0", line); return KZ_KIR_TAG_UNIT; }
    if (x == INT64_MIN && y == -1) { kz_kir_trap("Invalid", "E_KAZE_OVERFLOW", line); return KZ_KIR_TAG_UNIT; }
    return kz_kir_i64(x % y);
}

KzKirVal kz_kir_iadd_wrap(KzKirVal a, KzKirVal b) { return kz_kir_i64((int64_t)((uint64_t)kz_kir_as_i64(a) + (uint64_t)kz_kir_as_i64(b))); }
KzKirVal kz_kir_isub_wrap(KzKirVal a, KzKirVal b) { return kz_kir_i64((int64_t)((uint64_t)kz_kir_as_i64(a) - (uint64_t)kz_kir_as_i64(b))); }
KzKirVal kz_kir_imul_wrap(KzKirVal a, KzKirVal b) { return kz_kir_i64((int64_t)((uint64_t)kz_kir_as_i64(a) * (uint64_t)kz_kir_as_i64(b))); }

KzKirVal kz_kir_iadd_sat(KzKirVal a, KzKirVal b)
{
    int64_t x = kz_kir_as_i64(a), y = kz_kir_as_i64(b);
    if (y > 0 && x > INT64_MAX - y) return kz_kir_i64(INT64_MAX);
    if (y < 0 && x < INT64_MIN - y) return kz_kir_i64(INT64_MIN);
    return kz_kir_i64(x + y);
}

KzKirVal kz_kir_isub_sat(KzKirVal a, KzKirVal b)
{
    int64_t x = kz_kir_as_i64(a), y = kz_kir_as_i64(b);
    if (y < 0 && x > INT64_MAX + y) return kz_kir_i64(INT64_MAX);
    if (y > 0 && x < INT64_MIN + y) return kz_kir_i64(INT64_MIN);
    return kz_kir_i64(x - y);
}

KzKirVal kz_kir_imul_sat(KzKirVal a, KzKirVal b)
{
    int64_t x = kz_kir_as_i64(a), y = kz_kir_as_i64(b);
    if (x != 0 && y != 0) {
        if ((x == -1 && y == INT64_MIN) || (y == -1 && x == INT64_MIN)) return kz_kir_i64(INT64_MAX);
        if (x > 0 && y > 0 && x > INT64_MAX / y) return kz_kir_i64(INT64_MAX);
        if (x > 0 && y < 0 && y < INT64_MIN / x) return kz_kir_i64(INT64_MIN);
        if (x < 0 && y > 0 && x < INT64_MIN / y) return kz_kir_i64(INT64_MIN);
        if (x < 0 && y < 0 && x < INT64_MAX / y) return kz_kir_i64(INT64_MAX);
    }
    return kz_kir_i64(x * y);
}

/* ── f64 arithmetic ────────────────────────────────────────────────────── */

KzKirVal kz_kir_fadd(KzKirVal a, KzKirVal b) { return kz_box_f64(kz_kir_as_f64(a) + kz_kir_as_f64(b)); }
KzKirVal kz_kir_fsub(KzKirVal a, KzKirVal b) { return kz_box_f64(kz_kir_as_f64(a) - kz_kir_as_f64(b)); }
KzKirVal kz_kir_fmul(KzKirVal a, KzKirVal b) { return kz_box_f64(kz_kir_as_f64(a) * kz_kir_as_f64(b)); }
KzKirVal kz_kir_fdiv(KzKirVal a, KzKirVal b) { return kz_box_f64(kz_kir_as_f64(a) / kz_kir_as_f64(b)); }

void kz_kir_fassert_finite(KzKirVal v, int64_t line)
{
    if (!isfinite(kz_kir_as_f64(v))) kz_kir_trap("Invalid", "E_KAZE_NONFINITE", line);
}

/* ── generic operators ─────────────────────────────────────────────────── */

static KzKirVal kz_kir_concat_str(KzKirVal a, KzKirVal b)
{
    KzKirObj *sa = kz_as_obj(kz_kir_to_text(a));
    KzKirObj *sb = kz_as_obj(kz_kir_to_text(b));
    size_t la = sa ? sa->as.s.len : 0u;
    size_t lb = sb ? sb->as.s.len : 0u;
    size_t n = la + lb;
    size_t need = n + 1u;
    if (lb == 0u) return sa ? kz_box_obj(sa) : kz_box_obj(&g_kir_empty_obj);
    if (la == 0u) return sb ? kz_box_obj(sb) : kz_box_obj(&g_kir_empty_obj);
    if ((sa->flags & 4) != 0 && sa->as.s.ptr != NULL &&
        (((sa->flags & 16) != 0) == (g_kir_home == &g_kir_scratch))) {
        KzKirStrHdr *hdr = ((KzKirStrHdr *)sa->as.s.ptr) - 1;
        if (hdr->magic == KZ_KIR_STR_SLACK_MAGIC && hdr->used == la && need <= (size_t)hdr->cap) {
            char *dst = (char *)sa->as.s.ptr;
            memcpy(dst + la, sb->as.s.ptr, lb);
            dst[n] = '\0';
            hdr->used = n;
            {
                KzKirObj *out = kz_kir_alloc_obj(KZ_KIR_STR);
                out->flags = 4 | (g_kir_home == &g_kir_scratch ? 16 : 0);
                out->as.s.ptr = dst;
                out->as.s.len = n;
                return kz_box_obj(out);
            }
        }
    }
    {
        size_t cap = need < 64u ? 64u : (need < (size_t)536870912u ? need * 2u : need);
        KzKirStrHdr *nh;
        char *buf;
        KzKirObj *out;
        kz_kir_ensure_init();
        nh = (KzKirStrHdr *)kmalloc(g_kir_home, sizeof *nh + cap);
        if (nh == NULL) kz_kir_trap("Fatal", "E_KAZE_OOM", 0);
        nh->magic = KZ_KIR_STR_SLACK_MAGIC;
        nh->cap = (uint32_t)cap;
        nh->used = n;
        buf = (char *)(nh + 1);
        memcpy(buf, sa->as.s.ptr, la);
        memcpy(buf + la, sb->as.s.ptr, lb);
        buf[n] = '\0';
        out = kz_kir_alloc_obj(KZ_KIR_STR);
        out->flags = 4 | (g_kir_home == &g_kir_scratch ? 16 : 0);
        out->as.s.ptr = buf;
        out->as.s.len = n;
        return kz_box_obj(out);
    }
}

static KzKirVal kz_kir_vec_concat(KzKirVal a, KzKirVal b)
{
    KzKirObj *oa = kz_as_obj(a), *ob = kz_as_obj(b);
    KzKirVec *va = oa->as.v, *vb = ob->as.v;
    size_t la = va ? va->len : 0u;
    size_t lb = vb ? vb->len : 0u;
    size_t n = la + lb;
    if (lb == 0u) return a;
    if (la == 0u) return b;
    if ((oa->flags & 8) != 0 && va && va->items != NULL &&
        (((oa->flags & 16) != 0) == (g_kir_home == &g_kir_scratch))) {
        KzKirVecHdr *hdr = ((KzKirVecHdr *)va->items) - 1;
        if (hdr->magic == KZ_KIR_VEC_SLACK_MAGIC && hdr->used == la && n <= (size_t)hdr->cap) {
            memcpy(va->items + la, vb->items, lb * sizeof *va->items);
            hdr->used = n;
            {
                KzKirObj *out = kz_kir_alloc_obj(KZ_KIR_VEC);
                KzKirVec *nv = (KzKirVec *)kmalloc(g_kir_home, sizeof *nv);
                if (!nv) kz_kir_trap("Fatal", "E_KAZE_OOM", 0);
                nv->items = va->items;
                nv->len = n;
                nv->cap = (size_t)hdr->cap;
                out->flags = 8 | (g_kir_home == &g_kir_scratch ? 16 : 0);
                out->as.v = nv;
                return kz_box_obj(out);
            }
        }
    }
    {
        size_t cap = n < 8u ? 8u : n * 2u;
        KzKirVecHdr *nh;
        KzKirVal *items;
        KzKirObj *out;
        KzKirVec *nv;
        kz_kir_ensure_init();
        nh = (KzKirVecHdr *)kmalloc(g_kir_home, sizeof *nh + cap * sizeof *items);
        if (!nh) kz_kir_trap("Fatal", "E_KAZE_OOM", 0);
        nh->magic = KZ_KIR_VEC_SLACK_MAGIC;
        nh->cap = (uint32_t)cap;
        nh->used = n;
        items = (KzKirVal *)(nh + 1);
        memcpy(items, va->items, la * sizeof *items);
        memcpy(items + la, vb->items, lb * sizeof *items);
        out = kz_kir_alloc_obj(KZ_KIR_VEC);
        nv = (KzKirVec *)kmalloc(g_kir_home, sizeof *nv);
        if (!nv) kz_kir_trap("Fatal", "E_KAZE_OOM", 0);
        nv->items = items;
        nv->len = n;
        nv->cap = cap;
        out->flags = 8 | (g_kir_home == &g_kir_scratch ? 16 : 0);
        out->as.v = nv;
        return kz_box_obj(out);
    }
}

KzKirVal kz_kir_add(KzKirVal a, KzKirVal b, int64_t line)
{
    int ka, kb;
    (void)line;
    if (!kz_is_obj(a) && !kz_is_obj(b)) return kz_box_f64(kz_kir_as_f64(a) + kz_kir_as_f64(b));
    ka = kz_kind(a);
    kb = kz_kind(b);
    if (ka == KZ_KIR_STR || kb == KZ_KIR_STR) return kz_kir_concat_str(a, b);
    if (ka == KZ_KIR_VEC && kb == KZ_KIR_VEC) return kz_kir_vec_concat(a, b);
    return kz_box_f64(kz_kir_as_f64(a) + kz_kir_as_f64(b));
}

KzKirVal kz_kir_sub(KzKirVal a, KzKirVal b, int64_t line) { (void)line; return kz_box_f64(kz_kir_as_f64(a) - kz_kir_as_f64(b)); }
KzKirVal kz_kir_mul(KzKirVal a, KzKirVal b, int64_t line) { (void)line; return kz_box_f64(kz_kir_as_f64(a) * kz_kir_as_f64(b)); }

KzKirVal kz_kir_div(KzKirVal a, KzKirVal b, int64_t line)
{
    double d = kz_kir_as_f64(b);
    if (d == 0.0) { kz_kir_trap("Invalid", "E_KAZE_DIV0_MSG_DIV", line); return KZ_KIR_TAG_UNIT; }
    return kz_box_f64(kz_kir_as_f64(a) / d);
}

KzKirVal kz_kir_mod(KzKirVal a, KzKirVal b, int64_t line)
{
    double d = kz_kir_as_f64(b);
    if (d == 0.0) { kz_kir_trap("Invalid", "E_KAZE_DIV0_MSG_MOD", line); return KZ_KIR_TAG_UNIT; }
    return kz_box_f64(fmod(kz_kir_as_f64(a), d));
}

KzKirVal kz_kir_pow(KzKirVal a, KzKirVal b, int64_t line)
{
    double r = pow(kz_kir_as_f64(a), kz_kir_as_f64(b));
    if (!isfinite(r)) { kz_kir_trap("Invalid", "E_KAZE_OVERFLOW", line); return KZ_KIR_TAG_UNIT; }
    return kz_box_f64(r);
}

/* Plan 33 R1: exact i64 bitwise ops (no round-trip through IEEE-754 double). */
KzKirVal kz_kir_bit_and(KzKirVal a, KzKirVal b) { return kz_kir_i64(kz_kir_as_i64(a) & kz_kir_as_i64(b)); }
KzKirVal kz_kir_bit_or(KzKirVal a, KzKirVal b)  { return kz_kir_i64(kz_kir_as_i64(a) | kz_kir_as_i64(b)); }
KzKirVal kz_kir_bit_xor(KzKirVal a, KzKirVal b) { return kz_kir_i64(kz_kir_as_i64(a) ^ kz_kir_as_i64(b)); }
KzKirVal kz_kir_bit_not(KzKirVal a)             { return kz_kir_i64(~kz_kir_as_i64(a)); }
KzKirVal kz_kir_bit_shl(KzKirVal a, KzKirVal b) { int64_t s = kz_kir_as_i64(b) & 63; return kz_kir_i64((int64_t)((uint64_t)kz_kir_as_i64(a) << s)); }
KzKirVal kz_kir_bit_shr(KzKirVal a, KzKirVal b) { int64_t s = kz_kir_as_i64(b) & 63; return kz_kir_i64((int64_t)((uint64_t)kz_kir_as_i64(a) >> s)); }

KzKirVal kz_kir_bit_shl_checked(KzKirVal a, KzKirVal b, int64_t line)
{
    int64_t s = kz_kir_as_i64(b);
    if (s < 0 || s > 63) { kz_kir_trap("Invalid", "E_KAZE_SHIFT_RANGE", line); return KZ_KIR_TAG_UNIT; }
    return kz_kir_i64((int64_t)((uint64_t)kz_kir_as_i64(a) << s));
}

KzKirVal kz_kir_bit_shr_checked(KzKirVal a, KzKirVal b, int64_t line)
{
    int64_t s = kz_kir_as_i64(b);
    if (s < 0 || s > 63) { kz_kir_trap("Invalid", "E_KAZE_SHIFT_RANGE", line); return KZ_KIR_TAG_UNIT; }
    return kz_kir_i64((int64_t)((uint64_t)kz_kir_as_i64(a) >> s));
}

/* Plan 33 R1: explicit i64 <-> f64 conversions with finiteness & range traps. */
KzKirVal kz_kir_to_f64(KzKirVal a) { return kz_box_f64(kz_kir_as_f64(a)); }

static KzKirVal kz_kir_f64_to_i64_checked(double d, int64_t line)
{
    if (!isfinite(d)) { kz_kir_trap("Invalid", "E_KAZE_NONFINITE", line); return KZ_KIR_TAG_UNIT; }
    if (d < -9223372036854775808.0 || d >= 9223372036854775808.0) {
        kz_kir_trap("Invalid", "E_KAZE_OVERFLOW", line);
        return KZ_KIR_TAG_UNIT;
    }
    return kz_kir_i64((int64_t)d);
}

KzKirVal kz_kir_floor_i64(KzKirVal a, int64_t line) { return kz_kir_f64_to_i64_checked(floor(kz_kir_as_f64(a)), line); }
KzKirVal kz_kir_round_i64(KzKirVal a, int64_t line) { return kz_kir_f64_to_i64_checked(floor(kz_kir_as_f64(a) + 0.5), line); }
KzKirVal kz_kir_trunc_i64(KzKirVal a, int64_t line) { return kz_kir_f64_to_i64_checked(trunc(kz_kir_as_f64(a)), line); }
KzKirVal kz_kir_is_finite(KzKirVal a) { return kz_kir_bool(isfinite(kz_kir_as_f64(a)) ? 1 : 0); }

/* Plan 33 R2: Option<T> / Result<T, Fault> tagged records (zero setjmp). */
KzKirVal kz_kir_option_some(KzKirVal v)
{
    static const char *keys[2] = { "tag", "value" };
    KzKirVal vals[2];
    vals[0] = kz_kir_str("Some");
    vals[1] = v;
    return kz_kir_record_new("Option", 2, keys, vals);
}

KzKirVal kz_kir_option_none(void)
{
    static const char *keys[2] = { "tag", "value" };
    KzKirVal vals[2];
    vals[0] = kz_kir_str("None");
    vals[1] = KZ_KIR_TAG_UNIT;
    return kz_kir_record_new("Option", 2, keys, vals);
}

static const char *kz_kir_norm_outcome(const char *s)
{
    if (s == NULL || s[0] == '\0') return "Fatal";
    if (strcmp(s, "Ok") == 0 || strcmp(s, "Denied") == 0 || strcmp(s, "Invalid") == 0 ||
        strcmp(s, "Transient") == 0 || strcmp(s, "OutcomeUnknown") == 0 ||
        strcmp(s, "Cancelled") == 0 || strcmp(s, "Fatal") == 0) {
        return s;
    }
    return "Invalid";
}

KzKirVal kz_kir_result_ok_val(KzKirVal v)
{
    static const char *keys[4] = { "tag", "ok", "value", "error" };
    KzKirVal vals[4];
    vals[0] = kz_kir_str("Ok");
    vals[1] = kz_kir_bool(1);
    vals[2] = v;
    vals[3] = kz_kir_str("");
    return kz_kir_record_new("Result", 4, keys, vals);
}

KzKirVal kz_kir_result_err_val(KzKirVal code, KzKirVal msg)
{
    static const char *keys[5] = { "tag", "ok", "outcome", "value", "error" };
    KzKirVal vals[5];
    const char *cs = kz_kir_as_cstr(code);
    vals[0] = kz_kir_str("Err");
    vals[1] = kz_kir_bool(0);
    vals[2] = kz_kir_str(kz_kir_norm_outcome(cs));
    vals[3] = KZ_KIR_TAG_UNIT;
    vals[4] = msg;
    return kz_kir_record_new("Result", 5, keys, vals);
}

/* Plan 33 R3: explicit promotion/copy into the current home arena. */
KzKirVal kz_kir_clone_into(KzKirVal v)
{
    KzKirObj *o;
    if (!kz_is_obj(v)) return v;
    o = kz_as_obj(v);
    if (!o) return v;
    if (o->kind == KZ_KIR_I64) return kz_kir_i64(o->as.i);
    if (o->kind == KZ_KIR_STR) return kz_kir_str_n(o->as.s.ptr, o->as.s.len);
    if (o->kind == KZ_KIR_VEC && o->as.v) {
        KzKirVal out = kz_kir_vec_new((int64_t)o->as.v->len);
        size_t i;
        for (i = 0; i < o->as.v->len; i++) kz_kir_vec_push(out, kz_kir_clone_into(o->as.v->items[i]));
        return out;
    }
    if (o->kind == KZ_KIR_REC && o->as.rec) {
        KzKirRec *r = o->as.rec;
        size_t i;
        KzKirVal *cvals = NULL;
        if (r->count > 0) {
            cvals = (KzKirVal *)kmalloc(g_kir_home, r->count * sizeof *cvals);
            if (!cvals) kz_kir_trap("Fatal", "E_KAZE_OOM", 0);
            for (i = 0; i < r->count; i++) cvals[i] = kz_kir_clone_into(r->vals[i]);
        }
        return kz_kir_record_new(r->type_name, (int64_t)r->count, r->keys, cvals);
    }
    return v;
}

/* ── comparisons & truthiness ──────────────────────────────────────────── */

int64_t kz_kir_truthy(KzKirVal v)
{
    if (kz_is_unit(v)) return 0;
    if (kz_is_bool(v)) return (int64_t)(v & 1u);
    if (kz_is_i48(v)) return kz_unbox_i48(v) != 0;
    if (kz_is_f64(v)) return kz_unbox_f64(v) != 0.0;
    if (kz_is_obj(v)) {
        KzKirObj *o = kz_as_obj(v);
        if (!o || o->kind == KZ_KIR_ERR) return 0;
        if (o->kind == KZ_KIR_I64) return o->as.i != 0;
        if (o->kind == KZ_KIR_STR) return o->as.s.len != 0;
        if (o->kind == KZ_KIR_VEC) return o->as.v && o->as.v->len != 0;
        return 1;
    }
    return 0;
}

KzKirVal kz_kir_is_truthy(KzKirVal v) { return kz_kir_bool(kz_kir_truthy(v)); }

static int kz_kir_eq_raw(KzKirVal a, KzKirVal b)
{
    int ka, kb;
    if (a == b) {
        if (kz_is_f64(a) && isnan(kz_unbox_f64(a))) return 0;
        return 1;
    }
    ka = kz_kind(a);
    kb = kz_kind(b);
    if (ka == KZ_KIR_STR && kb == KZ_KIR_STR) {
        KzKirObj *oa = kz_as_obj(a), *ob = kz_as_obj(b);
        return oa->as.s.len == ob->as.s.len &&
               (oa->as.s.len == 0 || memcmp(oa->as.s.ptr, ob->as.s.ptr, oa->as.s.len) == 0);
    }
    if (ka == KZ_KIR_I64 && kb == KZ_KIR_I64) {
        return kz_kir_as_i64(a) == kz_kir_as_i64(b);
    }
    if ((ka == KZ_KIR_I64 || ka == KZ_KIR_F64) && (kb == KZ_KIR_I64 || kb == KZ_KIR_F64)) {
        return kz_kir_as_f64(a) == kz_kir_as_f64(b);
    }
    if (ka == KZ_KIR_BOOL && kb == KZ_KIR_BOOL) return (a & 1u) == (b & 1u);
    if (ka == KZ_KIR_REC && kb == KZ_KIR_REC) return kz_as_obj(a)->as.rec == kz_as_obj(b)->as.rec;
    return ka == KZ_KIR_UNIT && kb == KZ_KIR_UNIT;
}

KzKirVal kz_kir_eq(KzKirVal a, KzKirVal b) { return kz_kir_bool(kz_kir_eq_raw(a, b)); }
KzKirVal kz_kir_ne(KzKirVal a, KzKirVal b) { return kz_kir_bool(!kz_kir_eq_raw(a, b)); }

KzKirVal kz_kir_lt(KzKirVal a, KzKirVal b)
{
    if (kz_is_obj(a) && kz_is_obj(b)) {
        KzKirObj *oa = kz_as_obj(a), *ob = kz_as_obj(b);
        if (oa->kind == KZ_KIR_STR && ob->kind == KZ_KIR_STR) {
            size_t m = oa->as.s.len < ob->as.s.len ? oa->as.s.len : ob->as.s.len;
            int c = m ? memcmp(oa->as.s.ptr, ob->as.s.ptr, m) : 0;
            return kz_kir_bool(c < 0 || (c == 0 && oa->as.s.len < ob->as.s.len));
        }
    }
    if (kz_kind(a) == KZ_KIR_I64 && kz_kind(b) == KZ_KIR_I64) {
        return kz_kir_bool(kz_kir_as_i64(a) < kz_kir_as_i64(b));
    }
    return kz_kir_bool(kz_kir_as_f64(a) < kz_kir_as_f64(b));
}

KzKirVal kz_kir_le(KzKirVal a, KzKirVal b) { return kz_kir_bool(kz_kir_truthy(kz_kir_lt(a, b)) || kz_kir_eq_raw(a, b)); }
KzKirVal kz_kir_gt(KzKirVal a, KzKirVal b) { return kz_kir_lt(b, a); }
KzKirVal kz_kir_ge(KzKirVal a, KzKirVal b) { return kz_kir_le(b, a); }
KzKirVal kz_kir_and(KzKirVal a, KzKirVal b) { return kz_kir_bool(kz_kir_truthy(a) && kz_kir_truthy(b)); }
KzKirVal kz_kir_or(KzKirVal a, KzKirVal b)  { return kz_kir_bool(kz_kir_truthy(a) || kz_kir_truthy(b)); }
KzKirVal kz_kir_not(KzKirVal a) { return kz_kir_bool(!kz_kir_truthy(a)); }

/* ── collections, records & strings ────────────────────────────────────── */

KzKirVal kz_kir_vec_new(int64_t n)
{
    KzKirObj *o = kz_kir_alloc_obj(KZ_KIR_VEC);
    KzKirVec *vec = (KzKirVec *)kmalloc(g_kir_home, sizeof *vec);
    size_t cap = n > 0 ? (size_t)n : 8u;
    if (!vec) kz_kir_trap("Fatal", "E_KAZE_OOM", 0);
    vec->items = (KzKirVal *)kmalloc(g_kir_home, cap * sizeof *vec->items);
    if (!vec->items) kz_kir_trap("Fatal", "E_KAZE_OOM", 0);
    vec->len = 0;
    vec->cap = cap;
    o->as.v = vec;
    return kz_box_obj(o);
}

void kz_kir_vec_push(KzKirVal v, KzKirVal item)
{
    KzKirObj *o = kz_is_obj(v) ? kz_as_obj(v) : NULL;
    KzKirVec *vec;
    if (!o || o->kind != KZ_KIR_VEC || !o->as.v) return;
    vec = o->as.v;
    if (vec->len >= vec->cap || (o->flags & 8) != 0) {
        size_t ncap = vec->cap ? vec->cap * 2u : 8u;
        KzKirVal *ni = (KzKirVal *)kmalloc(g_kir_home, ncap * sizeof *ni);
        if (!ni) kz_kir_trap("Fatal", "E_KAZE_OOM", 0);
        if (vec->len > 0) memcpy(ni, vec->items, vec->len * sizeof *ni);
        vec->items = ni;
        vec->cap = ncap;
        o->flags &= ~8;
    }
    vec->items[vec->len++] = item;
}

KzKirVal kz_kir_add_own(KzKirVal acc, KzKirVal part, int64_t line) { return kz_kir_add(acc, part, line); }

KzKirVal kz_kir_list_append_own(KzKirVal acc, KzKirVal item)
{
    if (kz_kind(acc) != KZ_KIR_VEC) acc = kz_kir_vec_new(4);
    kz_kir_vec_push(acc, item);
    return acc;
}

KzKirVal kz_kir_len(KzKirVal v)
{
    if (kz_is_obj(v)) {
        KzKirObj *o = kz_as_obj(v);
        if (o->kind == KZ_KIR_STR) return kz_kir_i64((int64_t)o->as.s.len);
        if (o->kind == KZ_KIR_VEC && o->as.v) return kz_kir_i64((int64_t)o->as.v->len);
    }
    return kz_kir_i64(0);
}

void kz_kir_bounds_check(KzKirVal idx, KzKirVal len, int64_t line)
{
    int64_t i = kz_kir_as_i64(idx), n = kz_kir_as_i64(len);
    if (i < 0 || i >= n) kz_kir_trap("Invalid", "E_KAZE_BOUNDS", line);
}

KzKirVal kz_kir_index_get(KzKirVal coll, KzKirVal idx, int64_t line)
{
    int64_t i = kz_kir_as_i64(idx);
    if (kz_is_obj(coll)) {
        KzKirObj *o = kz_as_obj(coll);
        if (o->kind == KZ_KIR_VEC && o->as.v) {
            if (i < 0 || (size_t)i >= o->as.v->len) { kz_kir_trap("Invalid", "E_KAZE_BOUNDS", line); return KZ_KIR_TAG_UNIT; }
            return o->as.v->items[i];
        }
        if (o->kind == KZ_KIR_STR) {
            if (i < 0 || (size_t)i >= o->as.s.len) { kz_kir_trap("Invalid", "E_KAZE_BOUNDS", line); return KZ_KIR_TAG_UNIT; }
            return kz_kir_str_n(o->as.s.ptr + i, 1u);
        }
    }
    kz_kir_trap("Invalid", "E_KAZE_BOUNDS", line);
    return KZ_KIR_TAG_UNIT;
}

KzKirVal kz_kir_record_new(const char *type_name, int64_t nfields,
                           const char **keys, KzKirVal *vals)
{
    KzKirObj *o = kz_kir_alloc_obj(KZ_KIR_REC);
    KzKirRec *rec = (KzKirRec *)kmalloc(g_kir_home, sizeof *rec);
    size_t cnt = nfields > 0 ? (size_t)nfields : 0u, i;
    if (!rec) kz_kir_trap("Fatal", "E_KAZE_OOM", 0);
    rec->type_name = type_name ? type_name : "";
    rec->count = cnt;
    if (cnt > 0) {
        rec->keys = (const char **)kmalloc(g_kir_home, cnt * sizeof *rec->keys);
        rec->vals = (KzKirVal *)kmalloc(g_kir_home, cnt * sizeof *rec->vals);
        if (!rec->keys || !rec->vals) kz_kir_trap("Fatal", "E_KAZE_OOM", 0);
        for (i = 0; i < cnt; i++) {
            size_t kl = (keys && keys[i]) ? strlen(keys[i]) : 0u;
            char *kc = (char *)kmalloc(g_kir_home, kl + 1u);
            if (!kc) kz_kir_trap("Fatal", "E_KAZE_OOM", 0);
            if (kl > 0) memcpy(kc, keys[i], kl);
            kc[kl] = '\0';
            rec->keys[i] = kc;
            rec->vals[i] = vals ? vals[i] : KZ_KIR_TAG_UNIT;
        }
    } else {
        rec->keys = NULL; rec->vals = NULL;
    }
    o->as.rec = rec;
    return kz_box_obj(o);
}

KzKirVal kz_kir_field_get(KzKirVal obj, const char *field)
{
    size_t i;
    if (!kz_is_obj(obj) || field == NULL) return KZ_KIR_TAG_UNIT;
    {
        KzKirObj *o = kz_as_obj(obj);
        if (o->kind == KZ_KIR_REC && o->as.rec) {
            KzKirRec *rec = o->as.rec;
            for (i = 0; i < rec->count; i++) {
                if (rec->keys[i] && strcmp(rec->keys[i], field) == 0) return rec->vals[i];
            }
        }
    }
    return KZ_KIR_TAG_UNIT;
}

KzKirVal kz_kir_iter_has_next(KzKirVal src, KzKirVal cnt_slot)
{
    int64_t idx = kz_kir_as_i64(kz_kir_load(cnt_slot));
    int ks = kz_kind(src);
    if (ks == KZ_KIR_I64 || ks == KZ_KIR_F64) return kz_kir_bool(idx < kz_kir_as_i64(src));
    return kz_kir_bool(idx < kz_kir_as_i64(kz_kir_len(src)));
}

KzKirVal kz_kir_iter_next(KzKirVal src, KzKirVal cnt_slot)
{
    int64_t idx = kz_kir_as_i64(kz_kir_load(cnt_slot));
    kz_kir_store(cnt_slot, kz_kir_i64(idx + 1));
    {
        int ks = kz_kind(src);
        if (ks == KZ_KIR_I64 || ks == KZ_KIR_F64) return kz_kir_i64(idx);
    }
    return kz_kir_index_get(src, kz_kir_i64(idx), 0);
}

KzKirVal kz_kir_result_ok(KzKirVal v)
{
    return kz_kir_bool(kz_kind(v) != KZ_KIR_ERR);
}

KzKirVal kz_kir_to_text(KzKirVal v)
{
    char buf[128];
    if (kz_is_unit(v)) return kz_kir_str("nil");
    if (kz_is_bool(v)) return kz_kir_str((v & 1u) ? "true" : "false");
    if (kz_is_i48(v)) { snprintf(buf, sizeof buf, "%lld", (long long)kz_unbox_i48(v)); return kz_kir_str(buf); }
    if (kz_is_f64(v)) { kz_kir_fmt_f64(buf, sizeof buf, kz_unbox_f64(v)); return kz_kir_str(buf); }
    if (kz_is_obj(v)) {
        KzKirObj *o = kz_as_obj(v);
        if (o->kind == KZ_KIR_STR) return v;
        if (o->kind == KZ_KIR_I64) { snprintf(buf, sizeof buf, "%lld", (long long)o->as.i); return kz_kir_str(buf); }
        if (o->kind == KZ_KIR_ERR) return kz_kir_str(o->as.err.msg ? o->as.err.msg : o->as.err.code);
    }
    return kz_kir_str("<val>");
}

/* ── runtime guards & traps ────────────────────────────────────────────── */

void kz_kir_loop_tick(KzKirVal cnt_slot, int64_t bound, int64_t line)
{
    int64_t c = kz_kir_as_i64(kz_kir_load(cnt_slot));
    if (c >= bound) { kz_kir_trap("Invalid", "E_KAZE_LOOP_BOUND", line); return; }
    kz_kir_store(cnt_slot, kz_kir_i64(c + 1));
}

void kz_kir_frame_enter(int64_t bound, const char *fn_name, int64_t line)
{
    const char *lbl = fn_name ? fn_name : "?";
    if (g_kir_depth >= KZ_KIR_CALL_MAX) { kz_kir_trap("Fatal", "E_KAZE_RECURSION_DEPTH", line); return; }
    if (bound > 0) {
        int64_t i, live = 0;
        for (i = 0; i < g_kir_depth; i++) {
            if (g_kir_frames[i] == lbl || (g_kir_frames[i] && strcmp(g_kir_frames[i], lbl) == 0)) live++;
        }
        if (live >= bound) { kz_kir_trap("Fatal", "E_KAZE_RECURSION_DEPTH", line); return; }
    }
    g_kir_frames[g_kir_depth++] = lbl;
}

void kz_kir_frame_leave(void) { if (g_kir_depth > 0) g_kir_depth--; }

void kz_kir_fuel_tick(int64_t line)
{
    if (g_kir_fuel_limit > 0 && ++g_kir_fuel_used > g_kir_fuel_limit) {
        kz_kir_trap("Cancelled", "E_KAZE_FUEL_EXHAUSTED", line);
    }
}

void kz_kir_trap(const char *outcome, const char *code, int64_t line)
{
    /* Catchable faults inside `try` record an Error object without setjmp.
     * Capabilities, OOM, and Fatal traps always fail closed immediately. */
    if (g_kir_try_depth > 0 && code != NULL &&
        strcmp(code, "E_KAZE_OOM") != 0 &&
        strncmp(code, "E_CAP_", 6) != 0 &&
        (outcome == NULL || strcmp(outcome, "Fatal") != 0)) {
        KzKirObj *eo = kz_kir_alloc_obj(KZ_KIR_ERR);
        eo->as.err.code = code;
        eo->as.err.msg = code;
        g_kir_err_active = 1;
        g_kir_err_val = kz_box_obj(eo);
        return;
    }
    if (code && strcmp(code, "E_KAZE_DIV0_MSG_DIV") == 0) {
        kaze_trace_push(g_kir_depth > 0 ? g_kir_frames[g_kir_depth - 1] : "main", (int)line, "runtime");
        (void)kaze_trap(KAZE_ERR_DIV0, "division by zero");
    } else if (code && strcmp(code, "E_KAZE_DIV0_MSG_MOD") == 0) {
        kaze_trace_push(g_kir_depth > 0 ? g_kir_frames[g_kir_depth - 1] : "main", (int)line, "runtime");
        (void)kaze_trap(KAZE_ERR_DIV0, "remainder by zero");
    } else if (code && strcmp(code, "E_KAZE_GUARD") == 0) {
        fprintf(stderr, "E_KAZE_GUARD: the invariant at line %lld is false\n", (long long)line);
    } else if (code && strcmp(code, "E_KAZE_LOOP_BOUND") == 0) {
        fprintf(stderr, "E_KAZE_LOOP_BOUND: loop exceeded its declared bound\n");
    } else {
        fprintf(stderr, "%s: %s (outcome=%s, line=%lld)\n",
                code ? code : "E_KAZE_TRAP",
                code ? code : "trap",
                outcome ? outcome : "Fatal",
                (long long)line);
    }
    exit(70);
}

/* ── buffers, files & cooperative fibers ───────────────────────────────── */

static KzKirVal kz_kir_buf_new(void)
{
    KzKirObj *o = kz_kir_alloc_obj(KZ_KIR_BUF);
    KzKirBuf *b = (KzKirBuf *)kmalloc(g_kir_home, sizeof *b);
    if (!b) kz_kir_trap("Fatal", "E_KAZE_OOM", 0);
    b->len = 0; b->cap = 256u;
    b->data = (char *)kmalloc(g_kir_home, b->cap);
    if (!b->data) kz_kir_trap("Fatal", "E_KAZE_OOM", 0);
    b->data[0] = '\0';
    o->as.buf = b;
    return kz_box_obj(o);
}

static KzKirVal kz_kir_buf_add(KzKirVal v, KzKirVal s)
{
    KzKirObj *o = kz_is_obj(v) ? kz_as_obj(v) : NULL;
    KzKirBuf *b;
    KzKirObj *sv;
    size_t n;
    if (!o || o->kind != KZ_KIR_BUF || !o->as.buf) return v;
    b = o->as.buf;
    sv = kz_as_obj(kz_kir_to_text(s));
    n = sv ? sv->as.s.len : 0u;
    if (b->len + n + 1u > b->cap) {
        size_t ncap = b->cap ? b->cap : 256u;
        char *d;
        while (ncap < b->len + n + 1u) ncap *= 2u;
        d = (char *)kmalloc(g_kir_home, ncap);
        if (!d) kz_kir_trap("Fatal", "E_KAZE_OOM", 0);
        if (b->len > 0) memcpy(d, b->data, b->len);
        b->data = d; b->cap = ncap;
    }
    if (n > 0 && sv->as.s.ptr) memcpy(b->data + b->len, sv->as.s.ptr, n);
    b->len += n;
    b->data[b->len] = '\0';
    return v;
}

static KzKirVal kz_kir_vbuf_new(void)
{
    KzKirObj *o = kz_kir_alloc_obj(KZ_KIR_VBUF);
    KzKirVec *vec = (KzKirVec *)kmalloc(g_kir_home, sizeof *vec);
    if (!vec) kz_kir_trap("Fatal", "E_KAZE_OOM", 0);
    vec->items = NULL; vec->len = 0; vec->cap = 0;
    o->as.v = vec;
    return kz_box_obj(o);
}

static KzKirVal kz_kir_vbuf_reserve(KzKirVal v, int64_t n)
{
    KzKirObj *o = kz_is_obj(v) ? kz_as_obj(v) : NULL;
    KzKirVec *vec;
    size_t want = n > 0 ? (size_t)n : 0u;
    if (!o || o->kind != KZ_KIR_VBUF || !o->as.v) return v;
    vec = o->as.v;
    if (want < 64u) want = 64u;
    if (want > vec->cap) {
        KzKirVal *ni = (KzKirVal *)kmalloc(g_kir_home, want * sizeof *ni);
        if (!ni) kz_kir_trap("Fatal", "E_KAZE_OOM", 0);
        if (vec->len > 0 && vec->items) memcpy(ni, vec->items, vec->len * sizeof *ni);
        vec->items = ni; vec->cap = want;
    }
    return v;
}

static KzKirVal kz_kir_vbuf_add(KzKirVal v, KzKirVal item)
{
    KzKirObj *o = kz_is_obj(v) ? kz_as_obj(v) : NULL;
    KzKirVec *vec;
    if (!o || o->kind != KZ_KIR_VBUF || !o->as.v) return v;
    vec = o->as.v;
    if (vec->len >= vec->cap) {
        size_t ncap = vec->cap ? vec->cap * 2u : 16u;
        KzKirVal *ni = (KzKirVal *)kmalloc(g_kir_home, ncap * sizeof *ni);
        if (!ni) kz_kir_trap("Fatal", "E_KAZE_OOM", 0);
        if (vec->len > 0 && vec->items) memcpy(ni, vec->items, vec->len * sizeof *ni);
        vec->items = ni; vec->cap = ncap;
    }
    vec->items[vec->len++] = item;
    return v;
}

static KzKirVal kz_kir_nums_new(void)
{
    KzKirObj *o = kz_kir_alloc_obj(KZ_KIR_NUMS);
    KzKirNums *nb = (KzKirNums *)kmalloc(g_kir_home, sizeof *nb);
    if (!nb) kz_kir_trap("Fatal", "E_KAZE_OOM", 0);
    nb->items = NULL; nb->len = 0; nb->cap = 0;
    o->as.nums = nb;
    return kz_box_obj(o);
}

static KzKirVal kz_kir_nums_reserve(KzKirVal v, int64_t n)
{
    KzKirObj *o = kz_is_obj(v) ? kz_as_obj(v) : NULL;
    KzKirNums *nb;
    size_t want = n > 0 ? (size_t)n : 0u;
    if (!o || o->kind != KZ_KIR_NUMS || !o->as.nums) return v;
    nb = o->as.nums;
    if (want < 64u) want = 64u;
    if (want > nb->cap) {
        double *ni = (double *)kmalloc(g_kir_home, want * sizeof *ni);
        if (!ni) kz_kir_trap("Fatal", "E_KAZE_OOM", 0);
        if (nb->len > 0 && nb->items) memcpy(ni, nb->items, nb->len * sizeof *ni);
        nb->items = ni; nb->cap = want;
    }
    return v;
}

static KzKirVal kz_kir_nums_add(KzKirVal v, KzKirVal x)
{
    KzKirObj *o = kz_is_obj(v) ? kz_as_obj(v) : NULL;
    KzKirNums *nb;
    if (!o || o->kind != KZ_KIR_NUMS || !o->as.nums) return v;
    nb = o->as.nums;
    if (nb->len >= nb->cap) {
        size_t ncap = nb->cap ? nb->cap * 2u : 256u;
        double *ni = (double *)kmalloc(g_kir_home, ncap * sizeof *ni);
        if (!ni) kz_kir_trap("Fatal", "E_KAZE_OOM", 0);
        if (nb->len > 0 && nb->items) memcpy(ni, nb->items, nb->len * sizeof *ni);
        nb->items = ni; nb->cap = ncap;
    }
    nb->items[nb->len++] = kz_kir_as_f64(x);
    return v;
}

static KzKirVal kz_kir_read_file_bytes(const char *path, int track_source)
{
    FILE *f; long sz; char *buf; size_t rd;
    if (!path || path[0] == '\0') return kz_kir_str("");
    if (kz_source_path_hook_installed()) {
        path = kz_source_canonical_cstr(path);
        if (!path || path[0] == '\0') return kz_kir_str("");
    }
    f = fopen(path, "rb");
    if (!f) { snprintf(g_kir_file_err, sizeof g_kir_file_err, "%s", strerror(errno)); return kz_kir_str(""); }
    g_kir_file_err[0] = '\0';
    fseek(f, 0, SEEK_END); sz = ftell(f); fseek(f, 0, SEEK_SET);
    if (sz < 0) { fclose(f); return kz_kir_str(""); }
    buf = (char *)kmalloc(g_kir_home, (size_t)sz + 1u);
    if (!buf) { fclose(f); kz_kir_trap("Fatal", "E_KAZE_OOM", 0); return kz_kir_str(""); }
    rd = sz > 0 ? fread(buf, 1, (size_t)sz, f) : 0u;
    buf[rd] = '\0'; fclose(f);
    if (track_source) snprintf(g_kir_source_path, sizeof g_kir_source_path, "%s", path);
    return kz_kir_str_n(buf, rd);
}

static int kz_kir_write_file_mode(const char *path, KzKirVal data, const char *mode)
{
    FILE *f; KzKirObj *sv; size_t wr;
    if (!path || path[0] == '\0') return 0;
    f = fopen(path, mode);
    if (!f) { snprintf(g_kir_file_err, sizeof g_kir_file_err, "%s", strerror(errno)); return 0; }
    sv = kz_as_obj(kz_kir_to_text(data));
    wr = (sv && sv->as.s.len > 0) ? fwrite(sv->as.s.ptr, 1, sv->as.s.len, f) : 0u;
    fclose(f);
    if (!sv || wr != sv->as.s.len) { snprintf(g_kir_file_err, sizeof g_kir_file_err, "short write"); return 0; }
    g_kir_file_err[0] = '\0';
    return 1;
}

static int kz_kir_mkdir_p(const char *path)
{
    char tmp[4096];
    size_t len, i;
    struct stat st;
    if (!path || path[0] == '\0') { snprintf(g_kir_file_err, sizeof g_kir_file_err, "empty path"); return 0; }
    len = strlen(path);
    if (len >= sizeof tmp) { snprintf(g_kir_file_err, sizeof g_kir_file_err, "path too long"); return 0; }
    memcpy(tmp, path, len + 1u);
    while (len > 1u && tmp[len - 1u] == '/') tmp[--len] = '\0';
    for (i = 1u; i < len; i++) {
        if (tmp[i] == '/') {
            tmp[i] = '\0';
            if (stat(tmp, &st) == 0) {
                if (!S_ISDIR(st.st_mode)) { snprintf(g_kir_file_err, sizeof g_kir_file_err, "not a directory"); return 0; }
            } else if (mkdir(tmp, 0755) != 0 && errno != EEXIST) {
                snprintf(g_kir_file_err, sizeof g_kir_file_err, "%s", strerror(errno));
                return 0;
            }
            tmp[i] = '/';
        }
    }
    if (stat(tmp, &st) == 0) {
        if (!S_ISDIR(st.st_mode)) { snprintf(g_kir_file_err, sizeof g_kir_file_err, "not a directory"); return 0; }
    } else if (mkdir(tmp, 0755) != 0 && errno != EEXIST) {
        snprintf(g_kir_file_err, sizeof g_kir_file_err, "%s", strerror(errno));
        return 0;
    }
    g_kir_file_err[0] = '\0';
    return 1;
}

/* ── capabilities & builtins ───────────────────────────────────────────── */

#if defined(KAZE_SITL_LINK) || defined(KAZE_SWARM_LINK)
#ifndef KZ_MAYBE_UNUSED
#define KZ_MAYBE_UNUSED __attribute__((unused))
#endif
#ifndef KZ_EXIT
#define KZ_EXIT(c) exit(c)
#endif
typedef enum { KZ_VAL_NIL = 0, KZ_VAL_BOOL = 1, KZ_VAL_NUM = 2, KZ_VAL_STR = 3, KZ_VAL_POINT = 4 } KzCapValKind;
typedef struct KzCapValue {
    KzCapValKind kind;
    union {
        int boolean;
        double number;
        struct { const char *data; } str;
        struct { double x, y, z; } point;
    } as;
} KzCapValue;
#define KzValue KzCapValue
static inline KzCapValue kz_nil(void) { KzCapValue v; v.kind = KZ_VAL_NIL; v.as.number = 0.0; return v; }
static inline KzCapValue kz_bool(int b) { KzCapValue v; v.kind = KZ_VAL_BOOL; v.as.boolean = b ? 1 : 0; return v; }
static inline KzCapValue kz_num(double d) { KzCapValue v; v.kind = KZ_VAL_NUM; v.as.number = d; return v; }
static inline KzCapValue kz_str(const char *s) { KzCapValue v; v.kind = KZ_VAL_STR; v.as.str.data = s ? s : ""; return v; }
static inline KzCapValue kz_point(KzCapValue x, KzCapValue y, KzCapValue z) {
    KzCapValue v; v.kind = KZ_VAL_POINT;
    v.as.point.x = x.as.number; v.as.point.y = y.as.number; v.as.point.z = z.as.number;
    return v;
}
static KzCapValue kz_kir_to_capv(KzKirVal v)
{
    if (kz_is_unit(v)) return kz_nil();
    if (kz_is_bool(v)) return kz_bool((int)(v & 1u));
    if (kz_is_i48(v)) return kz_num((double)kz_unbox_i48(v));
    if (kz_is_obj(v)) {
        KzKirObj *o = kz_as_obj(v);
        if (o && o->kind == KZ_KIR_I64) return kz_num((double)o->as.i);
        return kz_str(kz_kir_as_cstr(v));
    }
    return kz_num(kz_unbox_f64(v));
}
static KzKirVal kz_capv_to_kir(KzCapValue v)
{
    if (v.kind == KZ_VAL_BOOL) return kz_kir_bool(v.as.boolean);
    if (v.kind == KZ_VAL_NUM) return kz_kir_f64(v.as.number);
    if (v.kind == KZ_VAL_STR) return kz_kir_str(v.as.str.data ? v.as.str.data : "");
    if (v.kind == KZ_VAL_POINT) {
        const char *ks[3] = { "x", "y", "z" };
        KzKirVal vs[3] = { kz_kir_f64(v.as.point.x), kz_kir_f64(v.as.point.y), kz_kir_f64(v.as.point.z) };
        return kz_kir_record_new("Point", 3, ks, vs);
    }
    return KZ_KIR_TAG_UNIT;
}
#endif

#if defined(KAZE_SITL_LINK)
#include <stdarg.h>
static char g_kir_sitl_code[64];
static char g_kir_sitl_msg[256];
static int kz_kir_sitl_fprintf(FILE *stream, const char *fmt, ...)
{
    va_list ap;
    char buf[384];
    int n;
    va_start(ap, fmt);
    n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (g_kir_try_depth > 0 && strncmp(buf, "E_", 2) == 0) {
        size_t i = 0;
        while (i + 1 < sizeof g_kir_sitl_code && buf[i] && buf[i] != ':' && buf[i] != '\n') {
            g_kir_sitl_code[i] = buf[i]; i++;
        }
        g_kir_sitl_code[i] = '\0';
        snprintf(g_kir_sitl_msg, sizeof g_kir_sitl_msg, "%s", buf);
        return n;
    }
    return fprintf(stream, "%s", buf);
}
static void kz_kir_sitl_exit(int code)
{
    if (g_kir_try_depth > 0) {
        kz_kir_trap("Recoverable", g_kir_sitl_code[0] ? g_kir_sitl_code : "E_KAZE_LINK", 0);
        return;
    }
    exit(code);
}
#define fprintf(...) kz_kir_sitl_fprintf(__VA_ARGS__)
#define exit(code) kz_kir_sitl_exit(code)
#include "kaze_sitl_client.c"
#undef fprintf
#undef exit
#endif

#if defined(KAZE_SWARM_LINK)
#include "kaze_swarm.c"
#endif

#if defined(KAZE_SITL_LINK) || defined(KAZE_SWARM_LINK)
#undef KzValue
#endif

/* Test-only declarative capability mock registry (zero heap, zero cost when empty) */
#define KZ_KIR_MAX_MOCKS 32
typedef struct {
    char family[48];
    char verb[48];
    char arg_pat[64];
    char fail_code[64];
    KzKirVal val;
    int64_t calls;
    int is_fail;
} KzKirMockEntry;

static KzKirMockEntry g_kir_mocks[KZ_KIR_MAX_MOCKS];
static int g_kir_mock_count = 0;

static void kz_mock_copy(char *dst, size_t cap, const char *src) {
    size_t n = 0;
    if (src != NULL) {
        n = strlen(src);
        if (n >= cap) n = cap - 1;
        memcpy(dst, src, n);
    }
    dst[n] = '\0';
}

static int kz_mock_is_wild(const char *pat) {
    return (pat == NULL || pat[0] == '\0' || strcmp(pat, "_") == 0 || strcmp(pat, "*") == 0);
}

static int kz_mock_arg_matches(const char *pat, int64_t nargs, KzKirVal *args) {
    if (kz_mock_is_wild(pat)) return 1;
    if (nargs <= 0 || args == NULL) return 0;
    return strcmp(kz_kir_as_cstr(kz_kir_to_text(args[0])), pat) == 0;
}

void kz_kir_mock_clear(void) {
    g_kir_mock_count = 0;
}

void kz_kir_mock_set_pat(const char *family, const char *verb, const char *arg_pat, KzKirVal val) {
    int i;
    const char *pat = arg_pat ? arg_pat : "";
    for (i = 0; i < g_kir_mock_count; i++) {
        if (strcmp(g_kir_mocks[i].family, family ? family : "") == 0 &&
            strcmp(g_kir_mocks[i].verb, verb ? verb : "") == 0 &&
            strcmp(g_kir_mocks[i].arg_pat, pat) == 0) {
            g_kir_mocks[i].val = val;
            g_kir_mocks[i].is_fail = 0;
            g_kir_mocks[i].fail_code[0] = '\0';
            return;
        }
    }
    if (g_kir_mock_count >= KZ_KIR_MAX_MOCKS) return;
    i = g_kir_mock_count++;
    kz_mock_copy(g_kir_mocks[i].family, sizeof g_kir_mocks[i].family, family);
    kz_mock_copy(g_kir_mocks[i].verb, sizeof g_kir_mocks[i].verb, verb);
    kz_mock_copy(g_kir_mocks[i].arg_pat, sizeof g_kir_mocks[i].arg_pat, pat);
    g_kir_mocks[i].fail_code[0] = '\0';
    g_kir_mocks[i].val = val;
    g_kir_mocks[i].calls = 0;
    g_kir_mocks[i].is_fail = 0;
}

void kz_kir_mock_set(const char *family, const char *verb, KzKirVal val) {
    kz_kir_mock_set_pat(family, verb, "", val);
}

void kz_kir_mock_fail_pat(const char *family, const char *verb, const char *arg_pat, const char *code) {
    int i;
    const char *pat = arg_pat ? arg_pat : "";
    for (i = 0; i < g_kir_mock_count; i++) {
        if (strcmp(g_kir_mocks[i].family, family ? family : "") == 0 &&
            strcmp(g_kir_mocks[i].verb, verb ? verb : "") == 0 &&
            strcmp(g_kir_mocks[i].arg_pat, pat) == 0) {
            kz_mock_copy(g_kir_mocks[i].fail_code, sizeof g_kir_mocks[i].fail_code, code);
            g_kir_mocks[i].is_fail = 1;
            g_kir_mocks[i].val = KZ_KIR_TAG_UNIT;
            return;
        }
    }
    if (g_kir_mock_count >= KZ_KIR_MAX_MOCKS) return;
    i = g_kir_mock_count++;
    kz_mock_copy(g_kir_mocks[i].family, sizeof g_kir_mocks[i].family, family);
    kz_mock_copy(g_kir_mocks[i].verb, sizeof g_kir_mocks[i].verb, verb);
    kz_mock_copy(g_kir_mocks[i].arg_pat, sizeof g_kir_mocks[i].arg_pat, pat);
    kz_mock_copy(g_kir_mocks[i].fail_code, sizeof g_kir_mocks[i].fail_code, code);
    g_kir_mocks[i].val = KZ_KIR_TAG_UNIT;
    g_kir_mocks[i].calls = 0;
    g_kir_mocks[i].is_fail = 1;
}

void kz_kir_mock_fail(const char *family, const char *verb, const char *code) {
    kz_kir_mock_fail_pat(family, verb, "", code);
}

int64_t kz_kir_mock_calls(const char *family, const char *verb) {
    int64_t total = 0;
    int i;
    for (i = 0; i < g_kir_mock_count; i++) {
        if (strcmp(g_kir_mocks[i].family, family ? family : "") == 0 &&
            strcmp(g_kir_mocks[i].verb, verb ? verb : "") == 0) {
            total += g_kir_mocks[i].calls;
        }
    }
    return total;
}

/* Deterministic SplitMix64 PRNG for built-in property tests (B4) */
static uint64_t kz_sm64(uint64_t *st) {
    uint64_t z = (*st += 0x9e3779b97f4a7c15ULL);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}

int64_t kz_kir_prop_seed(int64_t default_seed) {
    const char *env = getenv("KAZE_PROP_SEED");
    if (env != NULL && env[0] != '\0') {
        char *end = NULL;
        long long v = strtoll(env, &end, 10);
        if (end != env) return (int64_t)v;
    }
    return default_seed;
}

KzKirVal kz_kir_prop_gen_num(int64_t seed, int64_t trial, int64_t lo, int64_t hi) {
    static const int64_t edge[] = { 0, -1, 1, 2, -2, 7, 8, 16, 100, -100 };
    uint64_t st = (uint64_t)seed ^ ((uint64_t)trial * 0x9e3779b97f4a7c15ULL);
    if (lo > hi) { int64_t t = lo; lo = hi; hi = t; }
    if (trial >= 0 && trial < 10) {
        int64_t v = edge[trial];
        if (v < lo) v = lo;
        if (v > hi) v = hi;
        return kz_kir_i64(v);
    }
    if (trial == 10) return kz_kir_i64(lo);
    if (trial == 11) return kz_kir_i64(hi);
    {
        uint64_t span = (uint64_t)hi - (uint64_t)lo + 1ULL;
        uint64_t r = kz_sm64(&st);
        if (span == 0) return kz_kir_i64(lo);
        return kz_kir_i64(lo + (int64_t)(r % span));
    }
}

KzKirVal kz_kir_prop_gen_bool(int64_t seed, int64_t trial) {
    uint64_t st = (uint64_t)seed ^ ((uint64_t)trial * 0x517cc1b727220a95ULL);
    if (trial == 0) return kz_kir_bool(0);
    if (trial == 1) return kz_kir_bool(1);
    return kz_kir_bool((int)(kz_sm64(&st) & 1ULL));
}

KzKirVal kz_kir_prop_gen_text(int64_t seed, int64_t trial, int64_t max_len) {
    static const char *const edges[] = {
        "", "a", " ", "\n", "\r", "\r\n", "\"\\", "a\rb", "hello world", "\xc3\xa9\xe2\x9c\x93"
    };
    uint64_t st = (uint64_t)seed ^ ((uint64_t)trial * 0x94d049bb133111ebULL);
    if (max_len < 0) max_len = 0;
    if (max_len > 1024) max_len = 1024;
    if (trial >= 0 && trial < 10) {
        const char *e = edges[trial];
        size_t n = strlen(e);
        if ((int64_t)n > max_len) n = (size_t)max_len;
        return kz_kir_str_n(e, n);
    }
    if (max_len == 0) return kz_kir_str_n("", 0);
    {
        int64_t n = (int64_t)(kz_sm64(&st) % (uint64_t)(max_len + 1));
        char buf[1025];
        int64_t i;
        for (i = 0; i < n; i++) {
            uint64_t r = kz_sm64(&st) % 100ULL;
            if (r == 0) buf[i] = '\r';
            else if (r == 1) buf[i] = '\n';
            else if (r == 2) buf[i] = '"';
            else if (r == 3) buf[i] = '\\';
            else buf[i] = (char)(' ' + (kz_sm64(&st) % 95ULL));
        }
        return kz_kir_str_n(buf, (size_t)n);
    }
}

KzKirVal kz_kir_prop_gen_list(int64_t seed, int64_t trial, int64_t max_len) {
    uint64_t st = (uint64_t)seed ^ ((uint64_t)trial * 0xbf58476d1ce4e5b9ULL);
    int64_t n, i;
    KzKirVal v;
    if (max_len < 0) max_len = 0;
    if (max_len > 64) max_len = 64;
    v = kz_kir_vec_new(0);
    if (trial == 0 || max_len == 0) return v;
    if (trial == 1) { kz_kir_vec_push(v, kz_kir_i64(0)); return v; }
    if (trial == 2 && max_len >= 2) {
        kz_kir_vec_push(v, kz_kir_i64(1));
        kz_kir_vec_push(v, kz_kir_i64(1));
        return v;
    }
    n = (int64_t)(kz_sm64(&st) % (uint64_t)(max_len + 1));
    for (i = 0; i < n; i++) {
        int64_t x = (int64_t)(kz_sm64(&st) % 201ULL) - 100;
        kz_kir_vec_push(v, kz_kir_i64(x));
    }
    return v;
}

KzKirVal kz_kir_prop_shrink_num(int64_t cur) {
    if (cur == 0) return kz_kir_i64(0);
    return kz_kir_i64(cur / 2);
}

KzKirVal kz_kir_prop_shrink_text(KzKirVal cur, int64_t step) {
    const char *s = kz_kir_as_cstr(cur);
    size_t n = strlen(s);
    char buf[1025];
    if (n == 0) return cur;
    if (n > 1024) n = 1024;
    if (step == 0 && n > 1) return kz_kir_str_n(s, n / 2);
    if (step == 1 && n > 1) return kz_kir_str_n(s + (n / 2), n - (n / 2));
    {
        size_t idx = (size_t)step % n;
        memcpy(buf, s, idx);
        memcpy(buf + idx, s + idx + 1, n - idx - 1);
        return kz_kir_str_n(buf, n - 1);
    }
}

KzKirVal kz_kir_prop_shrink_list(KzKirVal cur, int64_t step) {
    KzKirObj *o;
    size_t n, i, idx;
    KzKirVal out;
    if (!kz_is_obj(cur)) return cur;
    o = kz_as_obj(cur);
    if (o->kind != KZ_KIR_VEC || !o->as.v || o->as.v->len == 0) return cur;
    n = o->as.v->len;
    out = kz_kir_vec_new(0);
    if (step == 0 && n > 1) {
        for (i = 0; i < n / 2; i++) kz_kir_vec_push(out, o->as.v->items[i]);
        return out;
    }
    idx = (size_t)step % n;
    for (i = 0; i < n; i++) {
        if (i != idx) kz_kir_vec_push(out, o->as.v->items[i]);
    }
    return out;
}

void kz_kir_prop_report(const char *name, int64_t seed, KzKirVal orig, KzKirVal shrunk, const char *err) {
    fprintf(stderr, "FAIL property \"%s\" (seed=%lld)\n", name ? name : "", (long long)seed);
    fprintf(stderr, "  original: %s\n", kz_kir_as_cstr(kz_kir_to_text(orig)));
    fprintf(stderr, "  shrunk:   %s\n", kz_kir_as_cstr(kz_kir_to_text(shrunk)));
    fprintf(stderr, "  reason:   %s\n", err ? err : "assertion failed");
    fprintf(stderr, "  replay:   kaze test --seed %lld\n", (long long)seed);
}

/* Plan 32 K-EXP-2: deterministic record/replay trace hooks (zero cost when off). */
static int g_kir_trace_init = 0;
static FILE *g_kir_rec_fp = NULL;
static FILE *g_kir_rep_fp = NULL;
static int64_t g_kir_trace_seq = 0;

static void kz_kir_trace_ensure(void)
{
    if (g_kir_trace_init) return;
    g_kir_trace_init = 1;
#ifndef KAZE_NO_HEAP
    {
        const char *rec = getenv("KAZE_RECORD_TRACE");
        const char *rep = getenv("KAZE_REPLAY_TRACE");
        if (rec != NULL && rec[0] != '\0') g_kir_rec_fp = fopen(rec, "w");
        if (rep != NULL && rep[0] != '\0') g_kir_rep_fp = fopen(rep, "r");
    }
#endif
}

static void kz_kir_trace_close(void)
{
    if (g_kir_rec_fp) { fclose(g_kir_rec_fp); g_kir_rec_fp = NULL; }
    if (g_kir_rep_fp) { fclose(g_kir_rep_fp); g_kir_rep_fp = NULL; }
    g_kir_trace_init = 0;
    g_kir_trace_seq = 0;
}

static uint64_t kz_kir_trace_args_hash(int64_t nargs, KzKirVal *args)
{
    uint64_t h = 14695981039346656037ULL;
    int64_t i;
    h ^= (uint64_t)nargs;
    h *= 1099511628211ULL;
    for (i = 0; i < nargs && args != NULL; i++) {
        KzKirObj *t = kz_as_obj(kz_kir_to_text(args[i]));
        if (t && t->kind == KZ_KIR_STR && t->as.s.ptr) {
            size_t j;
            for (j = 0; j < t->as.s.len; j++) {
                h ^= (unsigned char)t->as.s.ptr[j];
                h *= 1099511628211ULL;
            }
        }
        h ^= 0xffULL;
        h *= 1099511628211ULL;
    }
    return h;
}

static void kz_kir_trace_record_ex(const char *op, const char *name, const char *arg_hash,
                                   const char *outcome, const char *code, const char *val)
{
    kz_kir_trace_ensure();
    if (!g_kir_rec_fp) return;
    fprintf(g_kir_rec_fp,
            "{\"seq\":%lld,\"op\":\"%s\",\"name\":\"%s\",\"arg\":\"%s\",\"outcome\":\"%s\",\"code\":\"%s\",\"val\":\"",
            (long long)g_kir_trace_seq++, op ? op : "", name ? name : "",
            arg_hash ? arg_hash : "", outcome ? outcome : "Ok", code ? code : "");
    if (val) {
        const unsigned char *p = (const unsigned char *)val;
        while (*p) {
            if (*p == '"' || *p == '\\') { fputc('\\', g_kir_rec_fp); fputc((int)*p, g_kir_rec_fp); }
            else if (*p == '\n') fputs("\\n", g_kir_rec_fp);
            else if (*p == '\r') fputs("\\r", g_kir_rec_fp);
            else if (*p == '\t') fputs("\\t", g_kir_rec_fp);
            else fputc((int)*p, g_kir_rec_fp);
            p++;
        }
    }
    fputs("\"}\n", g_kir_rec_fp);
    fflush(g_kir_rec_fp);
}

static void kz_kir_trace_record(const char *op, const char *name, const char *val)
{
    kz_kir_trace_record_ex(op, name, "", "Ok", "", val);
}

static int kz_kir_trace_replay_ex(const char *op, const char *name, const char *arg_hash,
                                  char *out_outcome, size_t oc_cap,
                                  char *out_code, size_t cd_cap,
                                  char *out_val, size_t cap)
{
    char line[8192];
    char pat[512];
    const char *p;
    size_t bi = 0;
    kz_kir_trace_ensure();
    if (!g_kir_rep_fp) return 0;
    if (!fgets(line, sizeof line, g_kir_rep_fp)) {
        kz_kir_trap("Invalid", "E_KAZE_REPLAY_MISMATCH", 0);
        return -1;
    }
    snprintf(pat, sizeof pat, "\"seq\":%lld,\"op\":\"%s\",\"name\":\"%s\",\"arg\":\"%s\"",
             (long long)g_kir_trace_seq++, op ? op : "", name ? name : "",
             arg_hash ? arg_hash : "");
    p = strstr(line, pat);
    if (!p) {
        kz_kir_trap("Invalid", "E_KAZE_REPLAY_MISMATCH", 0);
        return -1;
    }
    if (out_outcome && oc_cap > 0) {
        const char *optr = strstr(line, "\"outcome\":\"");
        size_t oi = 0;
        if (optr) { optr += 11; while (*optr && *optr != '"' && oi + 1 < oc_cap) out_outcome[oi++] = *optr++; }
        out_outcome[oi] = '\0';
    }
    if (out_code && cd_cap > 0) {
        const char *cptr = strstr(line, "\"code\":\"");
        size_t ci = 0;
        if (cptr) { cptr += 8; while (*cptr && *cptr != '"' && ci + 1 < cd_cap) out_code[ci++] = *cptr++; }
        out_code[ci] = '\0';
    }
    p = strstr(line, "\"val\":\"");
    if (!p) {
        kz_kir_trap("Invalid", "E_KAZE_REPLAY_MISMATCH", 0);
        return -1;
    }
    p += 7;
    while (*p && *p != '"' && bi + 1 < cap) {
        if (*p == '\\' && p[1]) {
            p++;
            if (*p == 'n') out_val[bi++] = '\n';
            else if (*p == 'r') out_val[bi++] = '\r';
            else if (*p == 't') out_val[bi++] = '\t';
            else out_val[bi++] = *p;
        } else {
            out_val[bi++] = *p;
        }
        p++;
    }
    out_val[bi] = '\0';
    return 1;
}

static int kz_kir_trace_replay(const char *op, const char *name, char *out_val, size_t cap)
{
    return kz_kir_trace_replay_ex(op, name, "", NULL, 0, NULL, 0, out_val, cap);
}

int64_t kz_kir_now_ms(void) {
#if defined(CLOCK_MONOTONIC)
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) {
        return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000L);
    }
#endif
    return (int64_t)(clock() * 1000 / (CLOCKS_PER_SEC > 0 ? CLOCKS_PER_SEC : 1));
}

KzKirVal kz_kir_call_cap(const char *family, const char *verb,
                         const char *effect, int64_t nargs, KzKirVal *args)
{
    char cap_full[256];
    char arg_hex[32];
    (void)effect;
    snprintf(cap_full, sizeof cap_full, "%s.%s", family ? family : "", verb ? verb : "");
    snprintf(arg_hex, sizeof arg_hex, "%016llx", (unsigned long long)kz_kir_trace_args_hash(nargs, args));
    {
        char ro[64], rcode[64], rval[4096];
        int rrc = kz_kir_trace_replay_ex("cap", cap_full, arg_hex, ro, sizeof ro, rcode, sizeof rcode, rval, sizeof rval);
        if (rrc == -1) return KZ_KIR_TAG_UNIT;
        if (rrc == 1) {
            if (strcmp(ro, "Ok") != 0 && ro[0] != '\0') {
                kz_kir_trap(ro, rcode[0] ? rcode : "E_CAP_DENIED", 0);
                return KZ_KIR_TAG_UNIT;
            }
            return kz_kir_str(rval);
        }
    }
    if (g_kir_mock_count > 0 && family != NULL && verb != NULL) {
        int mi;
        /* Prefer exact argument-pattern matches over wildcard rules. */
        for (mi = g_kir_mock_count - 1; mi >= 0; mi--) {
            if (kz_mock_is_wild(g_kir_mocks[mi].arg_pat)) continue;
            if (strcmp(g_kir_mocks[mi].family, family) == 0 &&
                strcmp(g_kir_mocks[mi].verb, verb) == 0 &&
                kz_mock_arg_matches(g_kir_mocks[mi].arg_pat, nargs, args)) {
                g_kir_mocks[mi].calls++;
                if (g_kir_mocks[mi].is_fail) {
                    const char *fc = g_kir_mocks[mi].fail_code[0] ? g_kir_mocks[mi].fail_code : "E_MOCK_FAIL";
                    kz_kir_trace_record_ex("cap", cap_full, arg_hex, "Transient", fc, "");
                    kz_kir_trap("Transient", fc, 0);
                    return KZ_KIR_TAG_UNIT;
                }
                kz_kir_trace_record_ex("cap", cap_full, arg_hex, "Ok", "", kz_kir_as_cstr(kz_kir_to_text(g_kir_mocks[mi].val)));
                return g_kir_mocks[mi].val;
            }
        }
        for (mi = g_kir_mock_count - 1; mi >= 0; mi--) {
            if (!kz_mock_is_wild(g_kir_mocks[mi].arg_pat)) continue;
            if (strcmp(g_kir_mocks[mi].family, family) == 0 &&
                strcmp(g_kir_mocks[mi].verb, verb) == 0) {
                g_kir_mocks[mi].calls++;
                if (g_kir_mocks[mi].is_fail) {
                    const char *fc = g_kir_mocks[mi].fail_code[0] ? g_kir_mocks[mi].fail_code : "E_MOCK_FAIL";
                    kz_kir_trace_record_ex("cap", cap_full, arg_hex, "Transient", fc, "");
                    kz_kir_trap("Transient", fc, 0);
                    return KZ_KIR_TAG_UNIT;
                }
                kz_kir_trace_record_ex("cap", cap_full, arg_hex, "Ok", "", kz_kir_as_cstr(kz_kir_to_text(g_kir_mocks[mi].val)));
                return g_kir_mocks[mi].val;
            }
        }
    }
    {
        const char *fi = getenv("KAZE_FAULT_INJECT");
        if (fi != NULL && fi[0] != '\0') {
            if (strcmp(fi, "cap.deny") == 0) {
                kz_kir_trace_record_ex("cap", cap_full, arg_hex, "Denied", "E_CAP_DENIED", "");
                fprintf(stderr, "E_CAP_DENIED: injected capability denial for %s.%s\n",
                        family ? family : "?", verb ? verb : "?");
                kz_kir_rt_shutdown();
                exit(70);
            }
            if (strcmp(fi, "cap.timeout") == 0) {
                kz_kir_trace_record_ex("cap", cap_full, arg_hex, "Transient", "E_KAZE_LINK_TIMEOUT", "");
                kz_kir_trap("Transient", "E_KAZE_LINK_TIMEOUT", 0);
                return KZ_KIR_TAG_UNIT;
            }
            if (strcmp(fi, "cap.post_send_drop") == 0) {
                kz_kir_trace_record_ex("cap", cap_full, arg_hex, "OutcomeUnknown", "E_KAZE_LINK_UNKNOWN", "");
                kz_kir_trap("OutcomeUnknown", "E_KAZE_LINK_UNKNOWN", 0);
                return KZ_KIR_TAG_UNIT;
            }
        }
    }
    if (family != NULL && strcmp(family, "log") == 0) {
        int64_t i;
        kz_kir_trace_record_ex("cap", cap_full, arg_hex, "Ok", "", "");
        fprintf(stdout, "[%s] ", verb ? verb : "info");
        for (i = 0; i < nargs; i++) {
            KzKirObj *t = kz_as_obj(kz_kir_to_text(args[i]));
            if (i > 0) fputc(' ', stdout);
            if (t && t->as.s.len > 0) fwrite(t->as.s.ptr, 1, t->as.s.len, stdout);
        }
        fputc('\n', stdout);
        return KZ_KIR_TAG_UNIT;
    }
    if (family != NULL && strcmp(family, "alert") == 0) {
        int64_t i;
        fprintf(stderr, "[alert] ");
        for (i = 0; i < nargs; i++) {
            KzKirObj *t = kz_as_obj(kz_kir_to_text(args[i]));
            if (i > 0) fputc(' ', stderr);
            if (t && t->as.s.len > 0) fwrite(t->as.s.ptr, 1, t->as.s.len, stderr);
        }
        fputc('\n', stderr);
        return KZ_KIR_TAG_UNIT;
    }
#if defined(KAZE_SWARM_LINK)
    if (family != NULL && strcmp(family, "swarm") == 0) {
        KzCapValue cargs[16];
        int64_t i, cnt = nargs < 16 ? nargs : 16;
        for (i = 0; i < cnt; i++) cargs[i] = kz_kir_to_capv(args[i]);
        return kz_capv_to_kir(kz_swarm_call(verb ? verb : "", (int)cnt, cargs));
    }
#endif
#if defined(KAZE_SITL_LINK)
    if (family != NULL && kz_sitl_enabled() == 1) {
        KzCapValue cargs[16];
        int64_t i, cnt = nargs < 16 ? nargs : 16;
        for (i = 0; i < cnt; i++) cargs[i] = kz_kir_to_capv(args[i]);
        {
            KzCapValue r = kz_sitl_call(family, verb ? verb : "", (int)cnt, cargs);
            if (g_kir_err_active) return KZ_KIR_TAG_UNIT;
            return kz_capv_to_kir(r);
        }
    }
#endif
    fprintf(stderr, "E_CAP_MISSING: the native emitter has no host for %s.%s\n",
            family ? family : "?", verb ? verb : "?");
    kz_kir_rt_shutdown();
    exit(70);
}

KzKirVal kz_kir_builtin(const char *name, int64_t nargs, KzKirVal *args)
{
    if (name == NULL) return KZ_KIR_TAG_UNIT;
    if (strncmp(name, "log.", 4) == 0) return kz_kir_call_cap("log", name + 4, "IdempotentWrite", nargs, args);
    if (strcmp(name, "len") == 0 && nargs >= 1) return kz_kir_len(args[0]);
    if ((strcmp(name, "not") == 0 || strcmp(name, "__kz_not") == 0) && nargs >= 1) return kz_kir_not(args[0]);
    if (strcmp(name, "float_text") == 0 && nargs >= 1) return kz_kir_to_text(args[0]);
    if (strcmp(name, "print") == 0) {
        int64_t i;
        for (i = 0; i < nargs; i++) {
            KzKirObj *t = kz_as_obj(kz_kir_to_text(args[i]));
            if (i > 0) fputc(' ', stdout);
            if (t && t->as.s.len > 0) fwrite(t->as.s.ptr, 1, t->as.s.len, stdout);
        }
        fputc('\n', stdout);
        return KZ_KIR_TAG_UNIT;
    }
    if (strcmp(name, "abs") == 0 && nargs >= 1) {
        if (kz_kind(args[0]) == KZ_KIR_I64) { int64_t x = kz_kir_as_i64(args[0]); return kz_kir_i64(x < 0 ? -x : x); }
        return kz_kir_f64(fabs(kz_kir_as_f64(args[0])));
    }
    if (strcmp(name, "floor") == 0 && nargs >= 1) return kz_kir_i64((int64_t)floor(kz_kir_as_f64(args[0])));
    if (strcmp(name, "sqrt") == 0 && nargs >= 1) return kz_kir_f64(sqrt(kz_kir_as_f64(args[0])));
    if (strcmp(name, "sin") == 0 && nargs >= 1) return kz_kir_f64(sin(kz_kir_as_f64(args[0])));
    if (strcmp(name, "cos") == 0 && nargs >= 1) return kz_kir_f64(cos(kz_kir_as_f64(args[0])));
    if (strcmp(name, "tan") == 0 && nargs >= 1) return kz_kir_f64(tan(kz_kir_as_f64(args[0])));
    if (strcmp(name, "asin") == 0 && nargs >= 1) return kz_kir_f64(asin(kz_kir_as_f64(args[0])));
    if (strcmp(name, "acos") == 0 && nargs >= 1) return kz_kir_f64(acos(kz_kir_as_f64(args[0])));
    if (strcmp(name, "atan2") == 0 && nargs >= 2) return kz_kir_f64(atan2(kz_kir_as_f64(args[0]), kz_kir_as_f64(args[1])));
    if (strcmp(name, "exp") == 0 && nargs >= 1) return kz_kir_f64(exp(kz_kir_as_f64(args[0])));
    if (strcmp(name, "log") == 0 && nargs >= 1) return kz_kir_f64(log(kz_kir_as_f64(args[0])));
    if (strcmp(name, "round") == 0 && nargs >= 1) return kz_kir_i64((int64_t)llround(kz_kir_as_f64(args[0])));
    if (strcmp(name, "ceil") == 0 && nargs >= 1) return kz_kir_i64((int64_t)ceil(kz_kir_as_f64(args[0])));
    if (strcmp(name, "min") == 0 && nargs >= 2) return kz_kir_f64(fmin(kz_kir_as_f64(args[0]), kz_kir_as_f64(args[1])));
    if (strcmp(name, "max") == 0 && nargs >= 2) return kz_kir_f64(fmax(kz_kir_as_f64(args[0]), kz_kir_as_f64(args[1])));
    if (strcmp(name, "__kz_to_radians") == 0 && nargs >= 1) return kz_kir_f64(kz_kir_as_f64(args[0]) * 0.017453292519943295);
    if (strcmp(name, "__kz_to_degrees") == 0 && nargs >= 1) return kz_kir_f64(kz_kir_as_f64(args[0]) * 57.29577951308232);
    if (strcmp(name, "__kz_nonzero") == 0 && nargs >= 1) return kz_kir_bool(kz_kir_as_f64(args[0]) != 0.0);
    if (strcmp(name, "character") == 0 && nargs >= 1) {
        int64_t code = kz_kir_as_i64(args[0]);
        char c;
        if (code <= 0 || code > 255) return kz_kir_str("");
        c = (char)code;
        return kz_kir_str_n(&c, 1u);
    }
    if (strcmp(name, "code") == 0 && nargs >= 1 && kz_is_obj(args[0])) {
        KzKirObj *o = kz_as_obj(args[0]);
        if (o->kind == KZ_KIR_STR && o->as.s.len > 0) return kz_kir_i64((unsigned char)o->as.s.ptr[0]);
    }
    if (strcmp(name, "__kz_is_truthy") == 0 && nargs >= 1) return kz_kir_is_truthy(args[0]);
    if (strcmp(name, "__kz_result_ok") == 0 && nargs >= 1) return kz_kir_result_ok(args[0]);
    if (strcmp(name, "__kz_try_begin") == 0) { g_kir_try_depth++; g_kir_err_active = 0; g_kir_err_val = KZ_KIR_TAG_UNIT; return kz_kir_bool(1); }
    if (strcmp(name, "__kz_try_fault") == 0) return kz_kir_bool(g_kir_err_active != 0);
    if (strcmp(name, "__kz_try_end") == 0) { if (g_kir_try_depth > 0) g_kir_try_depth--; return KZ_KIR_TAG_UNIT; }
    if (strcmp(name, "__kz_try_error") == 0) { if (g_kir_try_depth > 0) g_kir_try_depth--; g_kir_err_active = 0; return g_kir_err_val; }
    if (strcmp(name, "__kz_try_raise") == 0 && nargs >= 1) { g_kir_err_active = 1; g_kir_err_val = args[0]; return KZ_KIR_TAG_UNIT; }
    if (strcmp(name, "__kz_mock_clear") == 0) { kz_kir_mock_clear(); return KZ_KIR_TAG_UNIT; }
    if (strcmp(name, "__kz_mock_set") == 0 && nargs >= 3) {
        kz_kir_mock_set(kz_kir_as_cstr(args[0]), kz_kir_as_cstr(args[1]), args[2]);
        return KZ_KIR_TAG_UNIT;
    }
    if (strcmp(name, "__kz_mock_set_pat") == 0 && nargs >= 4) {
        kz_kir_mock_set_pat(kz_kir_as_cstr(args[0]), kz_kir_as_cstr(args[1]), kz_kir_as_cstr(args[2]), args[3]);
        return KZ_KIR_TAG_UNIT;
    }
    if (strcmp(name, "__kz_mock_fail") == 0 && nargs >= 3) {
        kz_kir_mock_fail(kz_kir_as_cstr(args[0]), kz_kir_as_cstr(args[1]), kz_kir_as_cstr(args[2]));
        return KZ_KIR_TAG_UNIT;
    }
    if (strcmp(name, "__kz_mock_fail_pat") == 0 && nargs >= 4) {
        kz_kir_mock_fail_pat(kz_kir_as_cstr(args[0]), kz_kir_as_cstr(args[1]), kz_kir_as_cstr(args[2]), kz_kir_as_cstr(args[3]));
        return KZ_KIR_TAG_UNIT;
    }
    if (strcmp(name, "mock_calls") == 0 && nargs >= 2) {
        return kz_kir_i64(kz_kir_mock_calls(kz_kir_as_cstr(args[0]), kz_kir_as_cstr(args[1])));
    }
    if (strcmp(name, "__kz_prop_seed") == 0 && nargs >= 1) {
        return kz_kir_i64(kz_kir_prop_seed(kz_kir_as_i64(args[0])));
    }
    if (strcmp(name, "__kz_prop_gen_num") == 0 && nargs >= 4) {
        return kz_kir_prop_gen_num(kz_kir_as_i64(args[0]), kz_kir_as_i64(args[1]), kz_kir_as_i64(args[2]), kz_kir_as_i64(args[3]));
    }
    if (strcmp(name, "__kz_prop_gen_bool") == 0 && nargs >= 2) {
        return kz_kir_prop_gen_bool(kz_kir_as_i64(args[0]), kz_kir_as_i64(args[1]));
    }
    if (strcmp(name, "__kz_prop_gen_text") == 0 && nargs >= 3) {
        return kz_kir_prop_gen_text(kz_kir_as_i64(args[0]), kz_kir_as_i64(args[1]), kz_kir_as_i64(args[2]));
    }
    if (strcmp(name, "__kz_prop_gen_list") == 0 && nargs >= 3) {
        return kz_kir_prop_gen_list(kz_kir_as_i64(args[0]), kz_kir_as_i64(args[1]), kz_kir_as_i64(args[2]));
    }
    if (strcmp(name, "__kz_prop_shrink_num") == 0 && nargs >= 1) {
        return kz_kir_prop_shrink_num(kz_kir_as_i64(args[0]));
    }
    if (strcmp(name, "__kz_prop_shrink_text") == 0 && nargs >= 2) {
        return kz_kir_prop_shrink_text(args[0], kz_kir_as_i64(args[1]));
    }
    if (strcmp(name, "__kz_prop_shrink_list") == 0 && nargs >= 2) {
        return kz_kir_prop_shrink_list(args[0], kz_kir_as_i64(args[1]));
    }
    if (strcmp(name, "__kz_prop_report") == 0 && nargs >= 5) {
        kz_kir_prop_report(kz_kir_as_cstr(args[0]), kz_kir_as_i64(args[1]), args[2], args[3], kz_kir_as_cstr(args[4]));
        return KZ_KIR_TAG_UNIT;
    }
    if (strcmp(name, "ack_irreversible") == 0) return KZ_KIR_TAG_UNIT;
    if (strcmp(name, "__kz_now_ms") == 0) {
        char rv[128];
        int rc = kz_kir_trace_replay("clock", "now_ms", rv, sizeof rv);
        if (rc == 1) return kz_kir_i64(strtoll(rv, NULL, 10));
        if (rc == -1) return kz_kir_i64(0);
        {
            int64_t ms = kz_kir_now_ms();
            snprintf(rv, sizeof rv, "%lld", (long long)ms);
            kz_kir_trace_record("clock", "now_ms", rv);
            return kz_kir_i64(ms);
        }
    }
    if (strcmp(name, "ct_eq") == 0 && nargs >= 2) {
        return kz_kir_ct_eq(args[0], args[1]);
    }
    if (strcmp(name, "ct_select") == 0 && nargs >= 3) {
        return kz_kir_ct_select(args[0], args[1], args[2]);
    }
    if (strcmp(name, "declassify_for_wire") == 0 && nargs >= 1) {
        return args[0];
    }
    /* Plan 33 R1/R2/R3 builtins */
    if (strcmp(name, "i64_add") == 0 && nargs >= 2) return kz_kir_iadd_checked(args[0], args[1], 0);
    if (strcmp(name, "i64_sub") == 0 && nargs >= 2) return kz_kir_isub_checked(args[0], args[1], 0);
    if (strcmp(name, "i64_mul") == 0 && nargs >= 2) return kz_kir_imul_checked(args[0], args[1], 0);
    if (strcmp(name, "i64_div") == 0 && nargs >= 2) return kz_kir_idiv_checked(args[0], args[1], 0);
    if (strcmp(name, "i64_mod") == 0 && nargs >= 2) return kz_kir_imod_checked(args[0], args[1], 0);
    if (strcmp(name, "add_wrap") == 0 && nargs >= 2) return kz_kir_iadd_wrap(args[0], args[1]);
    if (strcmp(name, "sub_wrap") == 0 && nargs >= 2) return kz_kir_isub_wrap(args[0], args[1]);
    if (strcmp(name, "mul_wrap") == 0 && nargs >= 2) return kz_kir_imul_wrap(args[0], args[1]);
    if (strcmp(name, "add_sat") == 0 && nargs >= 2) return kz_kir_iadd_sat(args[0], args[1]);
    if (strcmp(name, "sub_sat") == 0 && nargs >= 2) return kz_kir_isub_sat(args[0], args[1]);
    if (strcmp(name, "mul_sat") == 0 && nargs >= 2) return kz_kir_imul_sat(args[0], args[1]);
    if (strcmp(name, "i64_and") == 0 && nargs >= 2) return kz_kir_bit_and(args[0], args[1]);
    if (strcmp(name, "i64_or") == 0 && nargs >= 2) return kz_kir_bit_or(args[0], args[1]);
    if (strcmp(name, "i64_xor") == 0 && nargs >= 2) return kz_kir_bit_xor(args[0], args[1]);
    if (strcmp(name, "i64_not") == 0 && nargs >= 1) return kz_kir_bit_not(args[0]);
    if (strcmp(name, "i64_shl") == 0 && nargs >= 2) return kz_kir_bit_shl_checked(args[0], args[1], 0);
    if (strcmp(name, "i64_shr") == 0 && nargs >= 2) return kz_kir_bit_shr_checked(args[0], args[1], 0);
    if (strcmp(name, "i64_max") == 0) return kz_kir_i64(INT64_MAX);
    if (strcmp(name, "i64_min") == 0) return kz_kir_i64(INT64_MIN);
    if (strcmp(name, "f64_nan") == 0) return kz_box_f64(0.0 / 0.0);
    if (strcmp(name, "f64_inf") == 0) return kz_box_f64(1.0 / 0.0);
    if (strcmp(name, "to_f64") == 0 && nargs >= 1) return kz_kir_to_f64(args[0]);
    if (strcmp(name, "floor_i64") == 0 && nargs >= 1) return kz_kir_floor_i64(args[0], 0);
    if (strcmp(name, "round_i64") == 0 && nargs >= 1) return kz_kir_round_i64(args[0], 0);
    if (strcmp(name, "trunc_i64") == 0 && nargs >= 1) return kz_kir_trunc_i64(args[0], 0);
    if (strcmp(name, "is_finite") == 0 && nargs >= 1) return kz_kir_is_finite(args[0]);
    if (strcmp(name, "assert_finite") == 0 && nargs >= 1) { kz_kir_fassert_finite(args[0], 0); return args[0]; }
    if (strcmp(name, "Option_Some") == 0 && nargs >= 1) return kz_kir_option_some(args[0]);
    if (strcmp(name, "Option_None") == 0) return kz_kir_option_none();
    if (strcmp(name, "Result_Ok") == 0 && nargs >= 1) return kz_kir_result_ok_val(args[0]);
    if (strcmp(name, "Result_Err") == 0 && nargs >= 2) return kz_kir_result_err_val(args[0], args[1]);
    if (strcmp(name, "is_some") == 0 && nargs >= 1) {
        const char *tg = kz_kir_as_cstr(kz_kir_field_get(args[0], "tag"));
        return kz_kir_bool(strcmp(tg, "Some") == 0);
    }
    if (strcmp(name, "is_none") == 0 && nargs >= 1) {
        const char *tg = kz_kir_as_cstr(kz_kir_field_get(args[0], "tag"));
        return kz_kir_bool(strcmp(tg, "None") == 0);
    }
    if (strcmp(name, "is_ok") == 0 && nargs >= 1) {
        const char *tg = kz_kir_as_cstr(kz_kir_field_get(args[0], "tag"));
        return kz_kir_bool(strcmp(tg, "Ok") == 0);
    }
    if (strcmp(name, "is_err") == 0 && nargs >= 1) {
        const char *tg = kz_kir_as_cstr(kz_kir_field_get(args[0], "tag"));
        return kz_kir_bool(strcmp(tg, "Err") == 0);
    }
    if (strcmp(name, "unwrap_or") == 0 && nargs >= 2) {
        const char *tg = kz_kir_as_cstr(kz_kir_field_get(args[0], "tag"));
        if (strcmp(tg, "Some") == 0 || strcmp(tg, "Ok") == 0) return kz_kir_field_get(args[0], "value");
        return args[1];
    }
    if (strcmp(name, "clone_into") == 0 && nargs >= 1) return kz_kir_clone_into(args[0]);
    if (strcmp(name, "__kz_json_get_str") == 0 && nargs >= 2) {
        const char *json = kz_kir_as_cstr(args[0]);
        const char *key = kz_kir_as_cstr(args[1]);
        char pat[160];
        const char *p;
        snprintf(pat, sizeof pat, "\"%s\"", key ? key : "");
        p = json ? strstr(json, pat) : NULL;
        if (p == NULL) { kz_kir_trap("Invalid", "E_JSON_INVALID", 0); return kz_kir_str_n("", 0); }
        p += strlen(pat);
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
        if (*p != ':') { kz_kir_trap("Invalid", "E_JSON_INVALID", 0); return kz_kir_str_n("", 0); }
        p++;
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
        if (*p != '"') { kz_kir_trap("Invalid", "E_JSON_INVALID", 0); return kz_kir_str_n("", 0); }
        p++;
        {
            char buf[4096];
            size_t bi = 0;
            while (*p != '\0' && *p != '"' && bi + 1 < sizeof buf) {
                if (*p == '\\' && p[1] != '\0') {
                    p++;
                    if (*p == 'n') buf[bi++] = '\n';
                    else if (*p == 'r') buf[bi++] = '\r';
                    else if (*p == 't') buf[bi++] = '\t';
                    else buf[bi++] = *p;
                } else {
                    buf[bi++] = *p;
                }
                p++;
            }
            if (*p != '"') { kz_kir_trap("Invalid", "E_JSON_INVALID", 0); return kz_kir_str_n("", 0); }
            buf[bi] = '\0';
            return kz_kir_str_n(buf, bi);
        }
    }
    if (strcmp(name, "__kz_json_get_num") == 0 && nargs >= 2) {
        const char *json = kz_kir_as_cstr(args[0]);
        const char *key = kz_kir_as_cstr(args[1]);
        char pat[160];
        const char *p;
        char *end = NULL;
        double v;
        snprintf(pat, sizeof pat, "\"%s\"", key ? key : "");
        p = json ? strstr(json, pat) : NULL;
        if (p == NULL) { kz_kir_trap("Invalid", "E_JSON_INVALID", 0); return kz_kir_i64(0); }
        p += strlen(pat);
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
        if (*p != ':') { kz_kir_trap("Invalid", "E_JSON_INVALID", 0); return kz_kir_i64(0); }
        p++;
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
        v = strtod(p, &end);
        if (end == p) { kz_kir_trap("Invalid", "E_JSON_INVALID", 0); return kz_kir_i64(0); }
        if (floor(v) == v && v >= (double)KZ_KIR_I48_MIN && v <= (double)KZ_KIR_I48_MAX) {
            return kz_kir_i64((int64_t)v);
        }
        return kz_kir_f64(v);
    }
    if (strcmp(name, "__kz_json_get_bool") == 0 && nargs >= 2) {
        const char *json = kz_kir_as_cstr(args[0]);
        const char *key = kz_kir_as_cstr(args[1]);
        char pat[160];
        const char *p;
        snprintf(pat, sizeof pat, "\"%s\"", key ? key : "");
        p = json ? strstr(json, pat) : NULL;
        if (p == NULL) { kz_kir_trap("Invalid", "E_JSON_INVALID", 0); return kz_kir_bool(0); }
        p += strlen(pat);
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
        if (*p != ':') { kz_kir_trap("Invalid", "E_JSON_INVALID", 0); return kz_kir_bool(0); }
        p++;
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
        if (strncmp(p, "true", 4) == 0) return kz_kir_bool(1);
        if (strncmp(p, "false", 5) == 0) return kz_kir_bool(0);
        kz_kir_trap("Invalid", "E_JSON_INVALID", 0);
        return kz_kir_bool(0);
    }
    if (strcmp(name, "__kz_eq") == 0 && nargs >= 2) return kz_kir_eq(args[0], args[1]);
    if (strcmp(name, "__kz_ne") == 0 && nargs >= 2) return kz_kir_ne(args[0], args[1]);
    if (strcmp(name, "__kz_lt") == 0 && nargs >= 2) return kz_kir_lt(args[0], args[1]);
    if (strcmp(name, "__kz_le") == 0 && nargs >= 2) return kz_kir_le(args[0], args[1]);
    if (strcmp(name, "__kz_gt") == 0 && nargs >= 2) return kz_kir_gt(args[0], args[1]);
    if (strcmp(name, "__kz_ge") == 0 && nargs >= 2) return kz_kir_ge(args[0], args[1]);
    if (strcmp(name, "__kz_and") == 0 && nargs >= 2) return kz_kir_and(args[0], args[1]);
    if (strcmp(name, "__kz_or") == 0 && nargs >= 2) return kz_kir_or(args[0], args[1]);
    if (strcmp(name, "__kz_add") == 0 && nargs >= 2) return kz_kir_add(args[0], args[1], 0);
    if (strcmp(name, "__kz_sub") == 0 && nargs >= 2) return kz_kir_sub(args[0], args[1], 0);
    if (strcmp(name, "__kz_mul") == 0 && nargs >= 2) return kz_kir_mul(args[0], args[1], 0);
    if (strcmp(name, "__kz_div") == 0 && nargs >= 2) return kz_kir_div(args[0], args[1], 0);
    if (strcmp(name, "__kz_mod") == 0 && nargs >= 2) return kz_kir_mod(args[0], args[1], 0);
    if (strcmp(name, "__kz_pow") == 0 && nargs >= 2) return kz_kir_pow(args[0], args[1], 0);
    if (strcmp(name, "__kz_bit_and") == 0 && nargs >= 2) return kz_kir_bit_and(args[0], args[1]);
    if (strcmp(name, "__kz_bit_or") == 0 && nargs >= 2) return kz_kir_bit_or(args[0], args[1]);
    if (strcmp(name, "__kz_bit_xor") == 0 && nargs >= 2) return kz_kir_bit_xor(args[0], args[1]);
    if (strcmp(name, "__kz_bit_shl") == 0 && nargs >= 2) return kz_kir_bit_shl(args[0], args[1]);
    if (strcmp(name, "__kz_bit_shr") == 0 && nargs >= 2) return kz_kir_bit_shr(args[0], args[1]);
    if (strcmp(name, "__kz_add_own") == 0 && nargs >= 2) return kz_kir_add_own(args[0], args[1], 0);
    if (strcmp(name, "__kz_list_append_own") == 0 && nargs >= 2) return kz_kir_list_append_own(args[0], args[1]);
    if (strcmp(name, "__kz_len") == 0 && nargs >= 1) return kz_kir_len(args[0]);
    if (strcmp(name, "__kz_index_get") == 0 && nargs >= 2) return kz_kir_index_get(args[0], args[1], 0);
    if (strcmp(name, "__kz_in_bounds") == 0 && nargs >= 2) {
        int64_t i = kz_kir_as_i64(args[1]);
        if (kz_is_obj(args[0])) {
            KzKirObj *o = kz_as_obj(args[0]);
            if (o->kind == KZ_KIR_VEC && o->as.v) return kz_kir_bool(i >= 0 && (size_t)i < o->as.v->len);
            if (o->kind == KZ_KIR_STR) return kz_kir_bool(i >= 0 && (size_t)i < o->as.s.len);
        }
        return kz_kir_bool(0);
    }
    if (strcmp(name, "__kz_list_new") == 0) {
        int64_t i;
        KzKirVal vec = kz_kir_vec_new(nargs);
        for (i = 0; i < nargs; i++) kz_kir_vec_push(vec, args[i]);
        return vec;
    }
    if (strcmp(name, "__kz_iter_has_next") == 0 && nargs >= 2) return kz_kir_iter_has_next(args[0], args[1]);
    if (strcmp(name, "__kz_iter_next") == 0 && nargs >= 2) return kz_kir_iter_next(args[0], args[1]);
    if (strcmp(name, "__kz_record_new") == 0 && nargs >= 1) {
        const char *tname = kz_kir_as_cstr(args[0]);
        int64_t nf = (nargs - 1) / 2;
        if (nf <= 0) return kz_kir_record_new(tname, 0, NULL, NULL);
        {
            const char *ks[128];
            KzKirVal vs[128];
            int64_t i, cap = nf < 128 ? nf : 128;
            for (i = 0; i < cap; i++) {
                ks[i] = kz_kir_as_cstr(args[1 + i * 2]);
                vs[i] = args[2 + i * 2];
            }
            return kz_kir_record_new(tname, cap, ks, vs);
        }
    }
    /* Cooperative fibers & bounded channels (zero setjmp) */
    if (strcmp(name, "__kz_fiber_spawn") == 0) {
        KzKirObj *f = kz_kir_alloc_obj(KZ_KIR_FIBER);
        static int64_t next_fid = 1;
        f->as.fiber.id = next_fid++;
        f->as.fiber.state = 0; f->as.fiber.done = 0; f->as.fiber.cancelled = 0;
        f->as.fiber.ret = KZ_KIR_TAG_UNIT;
        return kz_box_obj(f);
    }
    if (strcmp(name, "__kz_fiber_yield") == 0) return nargs >= 1 ? args[0] : KZ_KIR_TAG_UNIT;
    if (strcmp(name, "__kz_fiber_join") == 0 && nargs >= 1 && kz_is_obj(args[0])) {
        KzKirObj *f = kz_as_obj(args[0]);
        if (f->kind == KZ_KIR_FIBER) { f->as.fiber.done = 1; return f->as.fiber.ret; }
    }
    if (strcmp(name, "__kz_fiber_cancel") == 0 && nargs >= 1 && kz_is_obj(args[0])) {
        KzKirObj *f = kz_as_obj(args[0]);
        if (f->kind == KZ_KIR_FIBER) f->as.fiber.cancelled = 1;
        return KZ_KIR_TAG_UNIT;
    }
    if (strcmp(name, "__kz_chan_new") == 0) {
        KzKirObj *o = kz_kir_alloc_obj(KZ_KIR_CHAN);
        KzKirChan *ch = (KzKirChan *)kmalloc(g_kir_home, sizeof *ch);
        size_t cap = (nargs >= 1 && kz_kir_as_i64(args[0]) > 0) ? (size_t)kz_kir_as_i64(args[0]) : 64u;
        if (!ch) kz_kir_trap("Fatal", "E_KAZE_OOM", 0);
        ch->ring = (KzKirVal *)kmalloc(g_kir_home, cap * sizeof *ch->ring);
        if (!ch->ring) kz_kir_trap("Fatal", "E_KAZE_OOM", 0);
        ch->head = 0; ch->tail = 0; ch->count = 0; ch->cap = cap;
        o->as.chan = ch;
        return kz_box_obj(o);
    }
    if (strcmp(name, "__kz_chan_send") == 0 && nargs >= 2 && kz_is_obj(args[1])) {
        KzKirObj *o = kz_as_obj(args[1]);
        if (o->kind == KZ_KIR_CHAN && o->as.chan && o->as.chan->count < o->as.chan->cap) {
            KzKirChan *ch = o->as.chan;
            ch->ring[ch->tail] = args[0];
            ch->tail = (ch->tail + 1u) % ch->cap;
            ch->count++;
        }
        return KZ_KIR_TAG_UNIT;
    }
    if (strcmp(name, "__kz_chan_recv") == 0 && nargs >= 1 && kz_is_obj(args[0])) {
        KzKirObj *o = kz_as_obj(args[0]);
        if (o->kind == KZ_KIR_CHAN && o->as.chan && o->as.chan->count > 0) {
            KzKirChan *ch = o->as.chan;
            KzKirVal val = ch->ring[ch->head];
            ch->head = (ch->head + 1u) % ch->cap;
            ch->count--;
            return val;
        }
        return KZ_KIR_TAG_UNIT;
    }
    /* Buffers */
    if (strcmp(name, "buf_new") == 0) return kz_kir_buf_new();
    if (strcmp(name, "buf_add") == 0 && nargs >= 2) return kz_kir_buf_add(args[0], args[1]);
    if (strcmp(name, "buf_text") == 0 && nargs >= 1 && kz_is_obj(args[0])) {
        KzKirObj *o = kz_as_obj(args[0]);
        if (o->kind == KZ_KIR_BUF && o->as.buf) return kz_kir_str_n(o->as.buf->data, o->as.buf->len);
    }
    if (strcmp(name, "buf_len") == 0 && nargs >= 1 && kz_is_obj(args[0])) {
        KzKirObj *o = kz_as_obj(args[0]);
        if (o->kind == KZ_KIR_BUF && o->as.buf) return kz_kir_i64((int64_t)o->as.buf->len);
    }
    if (strcmp(name, "buf_clear") == 0 && nargs >= 1) {
        if (kz_is_obj(args[0])) {
            KzKirObj *o = kz_as_obj(args[0]);
            if (o->kind == KZ_KIR_BUF && o->as.buf) { o->as.buf->len = 0; if (o->as.buf->data) o->as.buf->data[0] = '\0'; }
        }
        return args[0];
    }
    if (strcmp(name, "vbuf_new") == 0) return kz_kir_vbuf_new();
    if (strcmp(name, "vbuf_reserve") == 0 && nargs >= 2) return kz_kir_vbuf_reserve(args[0], kz_kir_as_i64(args[1]));
    if (strcmp(name, "vbuf_add") == 0 && nargs >= 2) return kz_kir_vbuf_add(args[0], args[1]);
    if (strcmp(name, "vbuf_list") == 0 && nargs >= 1) {
        if (kz_is_obj(args[0]) && kz_as_obj(args[0])->kind == KZ_KIR_VBUF && kz_as_obj(args[0])->as.v) {
            KzKirVec *src = kz_as_obj(args[0])->as.v;
            KzKirVal nv = kz_kir_vec_new((int64_t)src->len);
            size_t i;
            for (i = 0; i < src->len; i++) kz_kir_vec_push(nv, src->items[i]);
            return nv;
        }
        return kz_kir_vec_new(0);
    }
    if (strcmp(name, "vbuf_len") == 0 && nargs >= 1) {
        return kz_kir_i64((kz_is_obj(args[0]) && kz_as_obj(args[0])->kind == KZ_KIR_VBUF && kz_as_obj(args[0])->as.v) ? (int64_t)kz_as_obj(args[0])->as.v->len : 0);
    }
    if (strcmp(name, "vbuf_clear") == 0 && nargs >= 1) {
        if (kz_is_obj(args[0]) && kz_as_obj(args[0])->kind == KZ_KIR_VBUF && kz_as_obj(args[0])->as.v) kz_as_obj(args[0])->as.v->len = 0;
        return args[0];
    }
    if (strcmp(name, "vbuf_at") == 0 && nargs >= 2) {
        int64_t i = kz_kir_as_i64(args[1]);
        if (kz_is_obj(args[0]) && kz_as_obj(args[0])->kind == KZ_KIR_VBUF && kz_as_obj(args[0])->as.v && i >= 0 && (size_t)i < kz_as_obj(args[0])->as.v->len) {
            return kz_as_obj(args[0])->as.v->items[i];
        }
        return KZ_KIR_TAG_UNIT;
    }
    if (strcmp(name, "vbuf_set") == 0 && nargs >= 3) {
        int64_t i = kz_kir_as_i64(args[1]);
        if (kz_is_obj(args[0]) && kz_as_obj(args[0])->kind == KZ_KIR_VBUF && kz_as_obj(args[0])->as.v && i >= 0 && (size_t)i < kz_as_obj(args[0])->as.v->len) {
            kz_as_obj(args[0])->as.v->items[i] = args[2];
        }
        return args[0];
    }
    if (strcmp(name, "nums_new") == 0) return kz_kir_nums_new();
    if (strcmp(name, "nums_reserve") == 0 && nargs >= 2) return kz_kir_nums_reserve(args[0], kz_kir_as_i64(args[1]));
    if (strcmp(name, "nums_add") == 0 && nargs >= 2) return kz_kir_nums_add(args[0], args[1]);
    if (strcmp(name, "nums_len") == 0 && nargs >= 1) {
        return kz_kir_i64((kz_is_obj(args[0]) && kz_as_obj(args[0])->kind == KZ_KIR_NUMS && kz_as_obj(args[0])->as.nums) ? (int64_t)kz_as_obj(args[0])->as.nums->len : 0);
    }
    if (strcmp(name, "nums_at") == 0 && nargs >= 2) {
        int64_t i = kz_kir_as_i64(args[1]);
        if (kz_is_obj(args[0]) && kz_as_obj(args[0])->kind == KZ_KIR_NUMS && kz_as_obj(args[0])->as.nums && i >= 0 && (size_t)i < kz_as_obj(args[0])->as.nums->len) {
            return kz_kir_f64(kz_as_obj(args[0])->as.nums->items[i]);
        }
        return kz_kir_f64(0.0);
    }
    if (strcmp(name, "nums_set") == 0 && nargs >= 3) {
        int64_t i = kz_kir_as_i64(args[1]);
        if (kz_is_obj(args[0]) && kz_as_obj(args[0])->kind == KZ_KIR_NUMS && kz_as_obj(args[0])->as.nums && i >= 0 && (size_t)i < kz_as_obj(args[0])->as.nums->len) {
            kz_as_obj(args[0])->as.nums->items[i] = kz_kir_as_f64(args[2]);
        }
        return args[0];
    }
    /* Strings / lists */
    if (strcmp(name, "slice") == 0 && nargs >= 3 && kz_is_obj(args[0])) {
        KzKirObj *o = kz_as_obj(args[0]);
        if (o->kind == KZ_KIR_STR) {
            int64_t st = kz_kir_as_i64(args[1]), en = kz_kir_as_i64(args[2]), n = (int64_t)o->as.s.len;
            if (st < 0) st = 0;
            if (en > n) en = n;
            if (en <= st) return kz_kir_str("");
            return kz_kir_str_n(o->as.s.ptr + st, (size_t)(en - st));
        }
        return kz_kir_str("");
    }
    if (strcmp(name, "byte_at") == 0 && nargs >= 2) {
        int64_t i = kz_kir_as_i64(args[1]);
        if (kz_is_obj(args[0])) {
            KzKirObj *o = kz_as_obj(args[0]);
            if (o->kind == KZ_KIR_STR && i >= 0 && (size_t)i < o->as.s.len) return kz_kir_i64((unsigned char)o->as.s.ptr[i]);
            if (o->kind == KZ_KIR_VEC && o->as.v && i >= 0 && (size_t)i < o->as.v->len) return kz_kir_i64(kz_kir_as_i64(o->as.v->items[i]));
        }
        return kz_kir_i64(-1);
    }
    if (strcmp(name, "list_push") == 0 && nargs >= 2) {
        if (kz_kind(args[0]) == KZ_KIR_VEC) {
            kz_kir_vec_push(args[0], args[1]);
            return kz_kir_i64((int64_t)kz_as_obj(args[0])->as.v->len);
        }
        return kz_kir_i64(0);
    }
    /* Env / exit / scratch / source */
    if (strcmp(name, "env_text") == 0 && nargs >= 2) {
        const char *ek = kz_kir_as_cstr(args[0]);
        char rv[4096];
        int rc = kz_kir_trace_replay("env", ek, rv, sizeof rv);
        if (rc == 1) return kz_kir_str(rv);
        if (rc == -1) return args[1];
        {
            const char *ev = getenv(ek);
            KzKirVal res = ev ? kz_kir_str(ev) : args[1];
            kz_kir_trace_record("env", ek, kz_kir_as_cstr(res));
            return res;
        }
    }
    if (strcmp(name, "env_num") == 0 && nargs >= 2) {
        const char *ev = getenv(kz_kir_as_cstr(args[0]));
        if (ev && ev[0]) { char *ep = NULL; double d = strtod(ev, &ep); if (ep != ev && ep && *ep == '\0') return kz_kir_f64(d); }
        return args[1];
    }
    if (strcmp(name, "exit_code") == 0 && nargs >= 1) {
        if (kz_is_bool(args[0])) g_kir_exit_code = (args[0] & 1u) ? 1 : 0;
        else g_kir_exit_code = (int)kz_kir_as_i64(args[0]);
        return args[0];
    }
    if (strcmp(name, "scratch_begin") == 0) {
        kz_kir_ensure_init();
        if (g_kir_scratch_ready) { kaze_arena_reset(&g_kir_scratch); g_kir_home = &g_kir_scratch; return kz_kir_i64(0); }
        if (kaze_arena_init_heap(&g_kir_scratch, (size_t)(2u * 1024u * 1024u))) { g_kir_scratch_ready = 1; g_kir_home = &g_kir_scratch; }
        return kz_kir_i64(0);
    }
    if (strcmp(name, "scratch_end") == 0) { g_kir_home = &g_kir_arena; return kz_kir_i64(0); }
    if (strcmp(name, "copy_list_home") == 0 && nargs >= 1) return args[0];
    if (strcmp(name, "source_read") == 0 && nargs >= 1) return kz_kir_read_file_bytes(kz_kir_as_cstr(args[0]), 1);
    if (strcmp(name, "source_exists") == 0 && nargs >= 1) {
        FILE *f = fopen(kz_kir_as_cstr(args[0]), "rb");
        if (!f) return kz_kir_bool(0);
        fclose(f); return kz_kir_bool(1);
    }
    if (strcmp(name, "source_path") == 0) return kz_kir_str(g_kir_source_path);
    if (strcmp(name, "source_canonical") == 0 && nargs >= 1) return kz_kir_str(kz_source_canonical_cstr(kz_kir_as_cstr(args[0])));
    if (strcmp(name, "source_hooked") == 0) return kz_kir_i64((int64_t)kz_source_path_hook_installed());
    /* File I/O & clocks */
    if (strcmp(name, "file_read") == 0 && nargs >= 1) return kz_kir_read_file_bytes(kz_kir_as_cstr(args[0]), 0);
    if (strcmp(name, "file_write") == 0 && nargs >= 2) return kz_kir_bool(kz_kir_write_file_mode(kz_kir_as_cstr(args[0]), args[1], "wb"));
    if (strcmp(name, "file_append") == 0 && nargs >= 2) return kz_kir_bool(kz_kir_write_file_mode(kz_kir_as_cstr(args[0]), args[1], "ab"));
    if (strcmp(name, "file_exists") == 0 && nargs >= 1) { struct stat st; return kz_kir_bool(stat(kz_kir_as_cstr(args[0]), &st) == 0); }
    if (strcmp(name, "file_size") == 0 && nargs >= 1) { struct stat st; return stat(kz_kir_as_cstr(args[0]), &st) == 0 ? kz_kir_i64((int64_t)st.st_size) : kz_kir_i64(-1); }
    if (strcmp(name, "file_error") == 0) return kz_kir_str(g_kir_file_err);
    if (strcmp(name, "dir_ensure") == 0 && nargs >= 1) return kz_kir_bool(kz_kir_mkdir_p(kz_kir_as_cstr(args[0])));
    if (strcmp(name, "file_list") == 0 && nargs >= 1) {
        const char *path = kz_kir_as_cstr(args[0]);
        DIR *d = opendir(path);
        KzKirVal vec;
        struct dirent *ent;
        int n = 0;
        if (d == NULL) {
            snprintf(g_kir_file_err, sizeof g_kir_file_err, "%s", strerror(errno));
            return kz_kir_vec_new(0);
        }
        g_kir_file_err[0] = '\0';
        vec = kz_kir_vec_new(0);
        while ((ent = readdir(d)) != NULL && n < 4096) {
            if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
            kz_kir_vec_push(vec, kz_kir_str(ent->d_name));
            n++;
        }
        closedir(d);
        return vec;
    }
    if (strcmp(name, "file_stat_kind") == 0 && nargs >= 1) {
        struct stat st;
        if (lstat(kz_kir_as_cstr(args[0]), &st) != 0) {
            snprintf(g_kir_file_err, sizeof g_kir_file_err, "%s", strerror(errno));
            return kz_kir_str("missing");
        }
        g_kir_file_err[0] = '\0';
        if (S_ISLNK(st.st_mode)) return kz_kir_str("link");
        if (S_ISDIR(st.st_mode)) return kz_kir_str("dir");
        if (S_ISREG(st.st_mode)) return kz_kir_str("file");
        return kz_kir_str("other");
    }
    if (strcmp(name, "file_mtime") == 0 && nargs >= 1) {
        struct stat st;
        if (stat(kz_kir_as_cstr(args[0]), &st) != 0) {
            snprintf(g_kir_file_err, sizeof g_kir_file_err, "%s", strerror(errno));
            return kz_kir_i64(-1);
        }
        g_kir_file_err[0] = '\0';
        return kz_kir_i64((int64_t)st.st_mtime);
    }
    if (strcmp(name, "file_remove") == 0 && nargs >= 1) {
        const char *path = kz_kir_as_cstr(args[0]);
        struct stat st;
        int rc;
        if (lstat(path, &st) != 0) {
            snprintf(g_kir_file_err, sizeof g_kir_file_err, "%s", strerror(errno));
            return kz_kir_bool(0);
        }
        rc = S_ISDIR(st.st_mode) ? rmdir(path) : unlink(path);
        if (rc != 0) {
            snprintf(g_kir_file_err, sizeof g_kir_file_err, "%s", strerror(errno));
            return kz_kir_bool(0);
        }
        g_kir_file_err[0] = '\0';
        return kz_kir_bool(1);
    }
    if (strcmp(name, "file_rename") == 0 && nargs >= 2) {
        if (rename(kz_kir_as_cstr(args[0]), kz_kir_as_cstr(args[1])) != 0) {
            snprintf(g_kir_file_err, sizeof g_kir_file_err, "%s", strerror(errno));
            return kz_kir_bool(0);
        }
        g_kir_file_err[0] = '\0';
        return kz_kir_bool(1);
    }
    if (strcmp(name, "file_copy") == 0 && nargs >= 2) {
        FILE *in = fopen(kz_kir_as_cstr(args[0]), "rb");
        FILE *out;
        char buf[8192];
        size_t n;
        if (in == NULL) {
            snprintf(g_kir_file_err, sizeof g_kir_file_err, "%s", strerror(errno));
            return kz_kir_bool(0);
        }
        out = fopen(kz_kir_as_cstr(args[1]), "wb");
        if (out == NULL) {
            fclose(in);
            snprintf(g_kir_file_err, sizeof g_kir_file_err, "%s", strerror(errno));
            return kz_kir_bool(0);
        }
        while ((n = fread(buf, 1, sizeof buf, in)) > 0) {
            if (fwrite(buf, 1, n, out) != n) {
                fclose(in); fclose(out);
                snprintf(g_kir_file_err, sizeof g_kir_file_err, "short write");
                return kz_kir_bool(0);
            }
        }
        fclose(in); fclose(out);
        g_kir_file_err[0] = '\0';
        return kz_kir_bool(1);
    }
    if (strcmp(name, "file_cwd") == 0) {
        char buf[4096];
        if (getcwd(buf, sizeof buf) == NULL) {
            snprintf(g_kir_file_err, sizeof g_kir_file_err, "%s", strerror(errno));
            return kz_kir_str("");
        }
        g_kir_file_err[0] = '\0';
        return kz_kir_str(buf);
    }
    if (strcmp(name, "file_chdir") == 0 && nargs >= 1) {
        if (chdir(kz_kir_as_cstr(args[0])) != 0) {
            snprintf(g_kir_file_err, sizeof g_kir_file_err, "%s", strerror(errno));
            return kz_kir_bool(0);
        }
        g_kir_file_err[0] = '\0';
        return kz_kir_bool(1);
    }
    if (strcmp(name, "file_temp_dir") == 0) {
        const char *tmp = getenv("TMPDIR");
        if (tmp == NULL || tmp[0] == 0) tmp = "/tmp";
        return kz_kir_str(tmp);
    }
    if (strcmp(name, "file_mode") == 0 && nargs >= 1) {
        struct stat st;
        if (lstat(kz_kir_as_cstr(args[0]), &st) != 0) {
            snprintf(g_kir_file_err, sizeof g_kir_file_err, "%s", strerror(errno));
            return kz_kir_i64(-1);
        }
        g_kir_file_err[0] = '\0';
        return kz_kir_i64((int64_t)(st.st_mode & 07777));
    }
    if (strcmp(name, "file_chmod") == 0 && nargs >= 2) {
        int64_t mode = kz_kir_as_i64(args[1]);
        if (mode < 0 || mode > 07777) {
            snprintf(g_kir_file_err, sizeof g_kir_file_err, "mode out of range");
            return kz_kir_bool(0);
        }
        if (chmod(kz_kir_as_cstr(args[0]), (mode_t)mode) != 0) {
            snprintf(g_kir_file_err, sizeof g_kir_file_err, "%s", strerror(errno));
            return kz_kir_bool(0);
        }
        g_kir_file_err[0] = '\0';
        return kz_kir_bool(1);
    }
    if (strcmp(name, "file_symlink") == 0 && nargs >= 2) {
        if (symlink(kz_kir_as_cstr(args[0]), kz_kir_as_cstr(args[1])) != 0) {
            snprintf(g_kir_file_err, sizeof g_kir_file_err, "%s", strerror(errno));
            return kz_kir_bool(0);
        }
        g_kir_file_err[0] = '\0';
        return kz_kir_bool(1);
    }
    if (strcmp(name, "file_readlink") == 0 && nargs >= 1) {
        char buf[4096];
        ssize_t n = readlink(kz_kir_as_cstr(args[0]), buf, sizeof buf - 1u);
        if (n < 0) {
            snprintf(g_kir_file_err, sizeof g_kir_file_err, "%s", strerror(errno));
            return kz_kir_str("");
        }
        buf[n] = '\0';
        g_kir_file_err[0] = '\0';
        return kz_kir_str(buf);
    }
    if (strcmp(name, "file_temp") == 0 && nargs >= 1) {
        const char *prefix = kz_kir_as_cstr(args[0]);
        const char *tmp = getenv("TMPDIR");
        char tmpl[4096];
        int fd;
        size_t i;
        if (tmp == NULL || tmp[0] == 0) tmp = "/tmp";
        if (prefix == NULL || prefix[0] == 0) prefix = "kaze";
        for (i = 0; prefix[i]; i++) {
            unsigned char c = (unsigned char)prefix[i];
            if (!(isalnum(c) || c == '_' || c == '-')) {
                snprintf(g_kir_file_err, sizeof g_kir_file_err, "bad temp prefix");
                return kz_kir_str("");
            }
        }
        snprintf(tmpl, sizeof tmpl, "%s/%sXXXXXX", tmp, prefix);
        fd = mkstemp(tmpl);
        if (fd < 0) {
            snprintf(g_kir_file_err, sizeof g_kir_file_err, "%s", strerror(errno));
            return kz_kir_str("");
        }
        close(fd);
        g_kir_file_err[0] = '\0';
        return kz_kir_str(tmpl);
    }
    if (strcmp(name, "file_rmdir") == 0 && nargs >= 1) {
        if (rmdir(kz_kir_as_cstr(args[0])) != 0) {
            snprintf(g_kir_file_err, sizeof g_kir_file_err, "%s", strerror(errno));
            return kz_kir_bool(0);
        }
        g_kir_file_err[0] = '\0';
        return kz_kir_bool(1);
    }
    if (strcmp(name, "stdin_read_line") == 0) {
        char buf[4096];
        if (fgets(buf, sizeof buf, stdin) == NULL) return kz_kir_str("");
        {
            size_t n = strlen(buf);
            if (n > 0 && buf[n - 1] == '\n') buf[n - 1] = 0;
        }
        return kz_kir_str(buf);
    }
    if (strcmp(name, "stderr_write") == 0 && nargs >= 1) {
        const char *s = kz_kir_as_cstr(args[0]);
        return kz_kir_bool(fputs(s, stderr) >= 0);
    }
    if (strcmp(name, "stdio_is_tty") == 0) return kz_kir_bool(isatty(STDIN_FILENO));
    if (strcmp(name, "os_random_bytes") == 0 && nargs >= 1) {
        int64_t want = kz_kir_as_i64(args[0]);
        unsigned char buf[256];
        KzKirVal vec;
        int64_t i;
        if (want < 0) want = 0;
        if (want > 256) want = 256;
#if defined(__APPLE__)
        arc4random_buf(buf, (size_t)want);
#elif defined(__linux__)
        {
            FILE *fp = fopen("/dev/urandom", "rb");
            size_t got = 0;
            if (fp == NULL) {
                kz_kir_trap("Fatal", "E_EXT_UUID_ENTROPY", 0);
                return KZ_KIR_TAG_UNIT;
            }
            got = fread(buf, 1, (size_t)want, fp);
            fclose(fp);
            if (got != (size_t)want) {
                kz_kir_trap("Fatal", "E_EXT_UUID_ENTROPY", 0);
                return KZ_KIR_TAG_UNIT;
            }
        }
#else
        kz_kir_trap("Fatal", "E_EXT_UUID_ENTROPY", 0);
        return KZ_KIR_TAG_UNIT;
#endif
        vec = kz_kir_vec_new(want);
        for (i = 0; i < want; i++) kz_kir_vec_push(vec, kz_kir_i64((int64_t)buf[i]));
        return vec;
    }
    if (strcmp(name, "clock_monotonic_ns") == 0) return kz_kir_i64((int64_t)(kaze_time_ms() * 1000000ULL));
    if (strcmp(name, "clock_utc_seconds") == 0) return kz_kir_i64((int64_t)time(NULL));
    if (strcmp(name, "channel") == 0) {
        KzKirObj *o = kz_kir_alloc_obj(KZ_KIR_CHAN);
        KzKirChan *ch = (KzKirChan *)kmalloc(g_kir_home, sizeof *ch);
        size_t cap = (nargs >= 1 && kz_kir_as_i64(args[0]) > 0) ? (size_t)kz_kir_as_i64(args[0]) : 64u;
        if (!ch) kz_kir_trap("Fatal", "E_KAZE_OOM", 0);
        ch->ring = (KzKirVal *)kmalloc(g_kir_home, cap * sizeof *ch->ring);
        if (!ch->ring) kz_kir_trap("Fatal", "E_KAZE_OOM", 0);
        ch->head = 0; ch->tail = 0; ch->count = 0; ch->cap = cap;
        o->as.chan = ch;
        return kz_box_obj(o);
    }
    if (strcmp(name, "list_clear") == 0 && nargs >= 1) {
        if (kz_kind(args[0]) == KZ_KIR_VEC && kz_as_obj(args[0])->as.v) {
            kz_as_obj(args[0])->as.v->len = 0u;
        }
        return args[0];
    }
    if (strcmp(name, "list_shuffle") == 0 && nargs >= 1) {
        if (kz_kind(args[0]) == KZ_KIR_VEC && kz_as_obj(args[0])->as.v) {
            KzKirVec *src = kz_as_obj(args[0])->as.v;
            size_t n = src->len, k;
            KzKirVal out = kz_kir_vec_new((int64_t)n);
            int64_t s = 1;
            for (k = 0; k < n; k++) kz_kir_vec_push(out, src->items[k]);
            if (n >= 2) {
                double seed = (nargs >= 2) ? kz_kir_as_f64(args[1]) : 1.0;
                if (seed == seed) {
                    s = (int64_t)floor(seed) % 2147483646LL;
                    if (s < 0) s = -s;
                    s += 1;
                }
                for (k = n - 1; k > 0; k--) {
                    double u;
                    size_t j;
                    s = (16807LL * s) % 2147483647LL;
                    if (s <= 0) s = 1;
                    u = (double)s / 2147483646.0;
                    if (u >= 1.0) u = 0.999999999;
                    j = (size_t)floor(u * (double)(k + 1));
                    if (j > k) j = k;
                    {
                        KzKirVec *ov = kz_as_obj(out)->as.v;
                        KzKirVal t = ov->items[k];
                        ov->items[k] = ov->items[j];
                        ov->items[j] = t;
                    }
                }
            }
            return out;
        }
        return args[0];
    }
    if (strcmp(name, "radians") == 0 && nargs >= 1) return kz_kir_f64(kz_kir_as_f64(args[0]) * 0.017453292519943295);
    if (strcmp(name, "text_of_num") == 0 && nargs >= 1) return kz_kir_to_text(args[0]);
    if (strcmp(name, "parse_num") == 0 && nargs >= 1) {
        KzKirVal fb = (nargs >= 2) ? args[1] : kz_kir_f64(0.0);
        if (kz_kind(args[0]) == KZ_KIR_STR) {
            const char *s = kz_kir_as_cstr(args[0]);
            char *end = NULL;
            double d = strtod(s, &end);
            if (end != s && end && *end == '\0') return kz_kir_f64(d);
        } else if (kz_is_f64(args[0]) || kz_is_i48(args[0]) || kz_kind(args[0]) == KZ_KIR_I64) {
            return kz_kir_f64(kz_kir_as_f64(args[0]));
        }
        return kz_kir_f64(kz_kir_as_f64(fb));
    }
    if (strcmp(name, "cli_text") == 0 && nargs >= 1) {
        const char *want = kz_kir_as_cstr(args[0]);
        size_t nlen = strlen(want);
        int i;
        for (i = 1; i < g_kir_argc; i++) {
            const char *a = g_kir_argv[i];
            if (strcmp(a, "--arg") == 0 && i + 1 < g_kir_argc) {
                const char *v = g_kir_argv[i + 1];
                if (strncmp(v, want, nlen) == 0 && v[nlen] == '=') return kz_kir_str(v + nlen + 1);
            }
            if (strncmp(a, "--arg=", 6) == 0) {
                const char *v = a + 6;
                if (strncmp(v, want, nlen) == 0 && v[nlen] == '=') return kz_kir_str(v + nlen + 1);
            }
        }
        return (nargs >= 2) ? args[1] : kz_kir_str("");
    }
    if (strcmp(name, "mmio_read8") == 0 && nargs >= 1) {
        if (g_kir_mmio_fn) return kz_kir_i64((int64_t)(g_kir_mmio_fn((uint32_t)kz_kir_as_i64(args[0]), 1, 0, 0) & 0xFFu));
        kz_kir_trap("Fatal", "E_KAZE_MMIO_UNAVAILABLE", 0); return KZ_KIR_TAG_UNIT;
    }
    if (strcmp(name, "mmio_read16") == 0 && nargs >= 1) {
        if (g_kir_mmio_fn) return kz_kir_i64((int64_t)(g_kir_mmio_fn((uint32_t)kz_kir_as_i64(args[0]), 2, 0, 0) & 0xFFFFu));
        kz_kir_trap("Fatal", "E_KAZE_MMIO_UNAVAILABLE", 0); return KZ_KIR_TAG_UNIT;
    }
    if (strcmp(name, "mmio_read32") == 0 && nargs >= 1) {
        if (g_kir_mmio_fn) return kz_kir_i64((int64_t)g_kir_mmio_fn((uint32_t)kz_kir_as_i64(args[0]), 4, 0, 0));
        kz_kir_trap("Fatal", "E_KAZE_MMIO_UNAVAILABLE", 0); return KZ_KIR_TAG_UNIT;
    }
    if (strcmp(name, "mmio_write8") == 0 && nargs >= 2) {
        if (g_kir_mmio_fn) { g_kir_mmio_fn((uint32_t)kz_kir_as_i64(args[0]), 1, 1, (uint32_t)kz_kir_as_i64(args[1])); return args[1]; }
        kz_kir_trap("Fatal", "E_KAZE_MMIO_UNAVAILABLE", 0); return KZ_KIR_TAG_UNIT;
    }
    if (strcmp(name, "mmio_write16") == 0 && nargs >= 2) {
        if (g_kir_mmio_fn) { g_kir_mmio_fn((uint32_t)kz_kir_as_i64(args[0]), 2, 1, (uint32_t)kz_kir_as_i64(args[1])); return args[1]; }
        kz_kir_trap("Fatal", "E_KAZE_MMIO_UNAVAILABLE", 0); return KZ_KIR_TAG_UNIT;
    }
    if (strcmp(name, "mmio_write32") == 0 && nargs >= 2) {
        if (g_kir_mmio_fn) { g_kir_mmio_fn((uint32_t)kz_kir_as_i64(args[0]), 4, 1, (uint32_t)kz_kir_as_i64(args[1])); return args[1]; }
        kz_kir_trap("Fatal", "E_KAZE_MMIO_UNAVAILABLE", 0); return KZ_KIR_TAG_UNIT;
    }
    if (strcmp(name, "mmio_fence") == 0) {
        if (g_kir_mmio_fn) return KZ_KIR_TAG_UNIT;
        kz_kir_trap("Fatal", "E_KAZE_MMIO_UNAVAILABLE", 0); return KZ_KIR_TAG_UNIT;
    }
    if (strcmp(name, "argmax") == 0 && nargs >= 1) {
        if (kz_kind(args[0]) == KZ_KIR_VEC && kz_as_obj(args[0])->as.v && kz_as_obj(args[0])->as.v->len > 0) {
            KzKirVec *vec = kz_as_obj(args[0])->as.v;
            size_t i, best = 0; double bv = kz_kir_as_f64(vec->items[0]);
            for (i = 1; i < vec->len; i++) { double cv = kz_kir_as_f64(vec->items[i]); if (cv > bv) { bv = cv; best = i; } }
            return kz_kir_i64((int64_t)best);
        }
        if (g_kir_ext_fn != NULL) {
            KzKirVal out = KZ_KIR_TAG_UNIT;
            if (g_kir_ext_fn(name, nargs, args, &out)) return out;
        }
        return kz_kir_i64(-1);
    }
    if (strcmp(name, "tensor_numel") == 0 && nargs >= 1) {
        if (kz_kind(args[0]) == KZ_KIR_VEC && kz_as_obj(args[0])->as.v) {
            return kz_kir_i64((int64_t)kz_as_obj(args[0])->as.v->len);
        }
        if (g_kir_ext_fn != NULL) {
            KzKirVal out = KZ_KIR_TAG_UNIT;
            if (g_kir_ext_fn(name, nargs, args, &out)) return out;
        }
        return kz_kir_i64(0);
    }
    /* Optional hosted extension dispatch (dist/kaze_kir_ext.c) */
    if (g_kir_ext_fn != NULL) {
        KzKirVal out = KZ_KIR_TAG_UNIT;
        if (g_kir_ext_fn(name, nargs, args, &out)) return out;
    }
    return KZ_KIR_TAG_UNIT;
}

KzKirVal kz_kir_builtin0(const char *name) { return kz_kir_builtin(name, 0, NULL); }
KzKirVal kz_kir_builtin1(const char *name, KzKirVal a0) { KzKirVal arr[1] = { a0 }; return kz_kir_builtin(name, 1, arr); }
KzKirVal kz_kir_builtin2(const char *name, KzKirVal a0, KzKirVal a1) { KzKirVal arr[2] = { a0, a1 }; return kz_kir_builtin(name, 2, arr); }
KzKirVal kz_kir_builtin3(const char *name, KzKirVal a0, KzKirVal a1, KzKirVal a2) { KzKirVal arr[3] = { a0, a1, a2 }; return kz_kir_builtin(name, 3, arr); }
KzKirVal kz_kir_cap0(const char *fam, const char *verb, const char *eff) { return kz_kir_call_cap(fam, verb, eff, 0, NULL); }
KzKirVal kz_kir_cap1(const char *fam, const char *verb, const char *eff, KzKirVal a0) { KzKirVal arr[1] = { a0 }; return kz_kir_call_cap(fam, verb, eff, 1, arr); }
KzKirVal kz_kir_cap2(const char *fam, const char *verb, const char *eff, KzKirVal a0, KzKirVal a1) { KzKirVal arr[2] = { a0, a1 }; return kz_kir_call_cap(fam, verb, eff, 2, arr); }

void kz_kir_print_val(KzKirVal v)
{
    if (kz_is_unit(v)) return;
    if (kz_is_i48(v)) { printf("%lld\n", (long long)kz_unbox_i48(v)); return; }
    if (kz_is_f64(v)) { char buf[128]; kz_kir_fmt_f64(buf, sizeof buf, kz_unbox_f64(v)); printf("%s\n", buf); return; }
    if (kz_is_bool(v)) { printf("%s\n", (v & 1u) ? "true" : "false"); return; }
    if (kz_is_obj(v)) {
        KzKirObj *o = kz_as_obj(v);
        if (o->kind == KZ_KIR_I64) printf("%lld\n", (long long)o->as.i);
        else if (o->kind == KZ_KIR_STR) {
            if (o->as.s.len > 0) fwrite(o->as.s.ptr, 1, o->as.s.len, stdout);
            fputc('\n', stdout);
        }
    }
}

int kz_kir_exit_code(KzKirVal v)
{
    if (kz_is_unit(v)) return 0;
    if (kz_is_i48(v)) return (int)(kz_unbox_i48(v) & 255);
    if (kz_is_f64(v)) return (int)((int64_t)kz_unbox_f64(v) & 255);
    if (kz_is_bool(v)) return (v & 1u) ? 0 : 1;
    if (kz_is_obj(v) && kz_as_obj(v)->kind == KZ_KIR_I64) return (int)(kz_as_obj(v)->as.i & 255);
    return 0;
}
