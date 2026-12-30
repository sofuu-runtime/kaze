/* embed_api_c.c — KIR-native reentrant API appended by `kaze emit-lib-c`.
 *
 * Wraps the generated static kfn_api_* routines with per-handle arena and
 * runtime state isolation via kz_kir_rt_enter_embed / kz_kir_rt_leave_embed.
 */
#include "kaze_embed.h"

struct kz_compiler_t {
    kaze_arena_t arena;
    int arena_ready;
    size_t arena_bytes;
    char *out;
    size_t out_cap;
    size_t out_len;
    int trap_code;
    kz_embed_path_resolver_fn path_resolver;
    void *path_resolver_ctx;
};

static kz_embed_result_t kz_embed_empty(const char *code)
{
    kz_embed_result_t r;
    r.ok = false;
    r.text = "";
    r.len = 0;
    r.err_code = code;
    r.err_line = 0;
    return r;
}

static char *kz_embed_source_copy(const char *src, size_t len)
{
    char *p;
    if (src == NULL) len = 0;
    p = (char *)malloc(len + 1u);
    if (p == NULL) return NULL;
    if (len > 0) memcpy(p, src, len);
    p[len] = '\0';
    return p;
}

static int kz_embed_copy(kz_compiler_t *c, const char *p, size_t n)
{
    if (c->out_cap < n + 1u) {
        size_t cap = c->out_cap ? c->out_cap : 256u;
        char *grown;
        while (cap < n + 1u) cap = (cap > ((size_t)-1) / 2u) ? (n + 1u) : (cap * 2u);
        grown = (char *)realloc(c->out, cap);
        if (grown == NULL) return 0;
        c->out = grown;
        c->out_cap = cap;
    }
    if (n > 0) memcpy(c->out, p, n);
    c->out[n] = '\0';
    c->out_len = n;
    return 1;
}

static int kz_embed_copy_value(kz_compiler_t *c, KzKirVal v)
{
    if ((v & KZ_KIR_TAG_MASK) == KZ_KIR_TAG_OBJ) {
        KzKirObj *o = (KzKirObj *)(uintptr_t)(v & KZ_KIR_PAY_MASK);
        if (o && o->kind == KZ_KIR_STR && o->as.s.ptr != NULL) {
            return kz_embed_copy(c, o->as.s.ptr, o->as.s.len);
        }
    }
    {
        const char *s = kz_kir_as_cstr(v);
        if (!s) s = "";
        return kz_embed_copy(c, s, strlen(s));
    }
}

static int kz_embed_enter(kz_compiler_t *c, KzKirSavedState *s)
{
    if (!c->arena_ready) {
        if (!kaze_arena_init_heap(&c->arena, c->arena_bytes)) return 0;
        c->arena_ready = 1;
    }
    kz_kir_rt_enter_embed(s, &c->arena, c->path_resolver, c->path_resolver_ctx);
    c->trap_code = 0;
    return 1;
}

static void kz_embed_leave(kz_compiler_t *c, KzKirSavedState *s)
{
    kz_kir_rt_leave_embed(s, &c->arena, &c->trap_code);
}

static kz_embed_result_t kz_embed_answer(kz_compiler_t *c, int ok, const char *code)
{
    kz_embed_result_t r;
    r.ok = ok != 0;
    r.text = c->out ? c->out : "";
    r.len = c->out_len;
    r.err_code = ok ? NULL : code;
    r.err_line = 0;
    return r;
}

kz_compiler_t *kz_embed_compiler_new(size_t arena_bytes)
{
    kz_compiler_t *c = (kz_compiler_t *)calloc(1u, sizeof(kz_compiler_t));
    if (c == NULL) return NULL;
    if (arena_bytes == 0) arena_bytes = (size_t)16u * 1024u * 1024u;
    if (!kaze_arena_init_heap(&c->arena, arena_bytes)) {
        free(c);
        return NULL;
    }
    c->arena_bytes = arena_bytes;
    c->arena_ready = 1;
    return c;
}

void kz_embed_compiler_reset(kz_compiler_t *c)
{
    if (c == NULL) return;
    if (c->arena_ready) {
        kaze_arena_free(&c->arena);
        c->arena_ready = 0;
    }
    free(c->out);
    c->out = NULL;
    c->out_cap = 0;
    c->out_len = 0;
    c->trap_code = 0;
}

void kz_embed_compiler_free(kz_compiler_t *c)
{
    if (c == NULL) return;
    if (c->arena_ready) kaze_arena_free(&c->arena);
    free(c->out);
    free(c);
}

void kz_embed_set_path_resolver(kz_compiler_t *c,
                                 kz_embed_path_resolver_fn fn,
                                 void *ctx)
{
    if (c == NULL) return;
    c->path_resolver = fn;
    c->path_resolver_ctx = ctx;
}

static kz_embed_result_t kz_embed_check_at(kz_compiler_t *c, const char *src, size_t len,
                                           const char *path)
{
    KzKirSavedState saved;
    char *copy;
    KzKirVal v;
    int ok;
    if (c == NULL) return kz_embed_empty("E_KAZE_STATE");
    copy = kz_embed_source_copy(src, len);
    if (copy == NULL) return kz_embed_empty("E_KAZE_MEMORY");
    if (!kz_embed_enter(c, &saved)) { free(copy); return kz_embed_empty("E_KAZE_MEMORY"); }
    if (path != NULL) kz_kir_rt_set_source_path(path);
    v = kfn_api_check(kz_kir_str(copy));
    (void)kz_embed_copy_value(c, v);
    ok = c->out_len >= 9u && memcmp(c->out, "check: ok", 9u) == 0;
    kz_embed_leave(c, &saved);
    free(copy);
    if (c->trap_code != 0) ok = 0;
    return kz_embed_answer(c, ok, "E_KAZE_CHECK");
}

kz_embed_result_t kz_embed_check(kz_compiler_t *c, const char *src, size_t len)
{
    return kz_embed_check_at(c, src, len, NULL);
}

kz_embed_result_t kz_embed_check_path(kz_compiler_t *c, const char *path, size_t len)
{
    char *copy, *text;
    long n;
    FILE *f;
    kz_embed_result_t result;
    if (c == NULL) return kz_embed_empty("E_KAZE_STATE");
    copy = kz_embed_source_copy(path, len);
    if (copy == NULL) return kz_embed_empty("E_KAZE_MEMORY");
    f = fopen(copy, "rb");
    if (f == NULL) { free(copy); return kz_embed_empty("E_KAZE_IO"); }
    if (fseek(f, 0, SEEK_END) != 0 || (n = ftell(f)) < 0 || fseek(f, 0, SEEK_SET) != 0) {
        fclose(f); free(copy); return kz_embed_empty("E_KAZE_IO");
    }
    text = (char *)malloc((size_t)n + 1u);
    if (text == NULL) { fclose(f); free(copy); return kz_embed_empty("E_KAZE_MEMORY"); }
    if (n > 0 && fread(text, 1u, (size_t)n, f) != (size_t)n) {
        fclose(f); free(text); free(copy); return kz_embed_empty("E_KAZE_IO");
    }
    fclose(f);
    text[n] = '\0';
    result = kz_embed_check_at(c, text, (size_t)n, copy);
    free(text);
    free(copy);
    return result;
}

kz_embed_result_t kz_embed_compile(kz_compiler_t *c, const char *src, size_t len)
{
    KzKirSavedState saved;
    char *copy;
    KzKirVal v;
    int ok;
    if (c == NULL) return kz_embed_empty("E_KAZE_STATE");
    copy = kz_embed_source_copy(src, len);
    if (copy == NULL) return kz_embed_empty("E_KAZE_MEMORY");
    if (!kz_embed_enter(c, &saved)) { free(copy); return kz_embed_empty("E_KAZE_MEMORY"); }
    v = kfn_api_compile(kz_kir_str(copy));
    (void)kz_embed_copy_value(c, v);
    ok = c->out_len > 0u && !(c->out_len >= 8u && memcmp(c->out, "compile:", 8u) == 0) &&
         !(c->out_len >= 6u && memcmp(c->out, "check:", 6u) == 0);
    kz_embed_leave(c, &saved);
    free(copy);
    if (c->trap_code != 0) ok = 0;
    return kz_embed_answer(c, ok, "E_KAZE_COMPILE");
}

kz_embed_result_t kz_embed_emit_c(kz_compiler_t *c, const char *src, size_t len, bool standalone)
{
    KzKirSavedState saved;
    char *copy;
    KzKirVal v;
    int ok;
    if (c == NULL) return kz_embed_empty("E_KAZE_STATE");
    copy = kz_embed_source_copy(src, len);
    if (copy == NULL) return kz_embed_empty("E_KAZE_MEMORY");
    if (!kz_embed_enter(c, &saved)) { free(copy); return kz_embed_empty("E_KAZE_MEMORY"); }
    v = kfn_api_emit_c(kz_kir_str(copy), kz_kir_bool(standalone ? 1 : 0));
    (void)kz_embed_copy_value(c, v);
    ok = c->out_len > 0u && strstr(c->out, "Kaze module resolution failed") == NULL &&
         strstr(c->out, "#error") == NULL;
    kz_embed_leave(c, &saved);
    free(copy);
    if (c->trap_code != 0) ok = 0;
    return kz_embed_answer(c, ok, "E_KAZE_EMIT");
}

kz_embed_result_t kz_embed_to_machine(kz_compiler_t *c, const char *src, size_t len)
{
    KzKirSavedState saved;
    char *copy;
    KzKirVal v;
    if (c == NULL) return kz_embed_empty("E_KAZE_STATE");
    copy = kz_embed_source_copy(src, len);
    if (copy == NULL) return kz_embed_empty("E_KAZE_MEMORY");
    if (!kz_embed_enter(c, &saved)) { free(copy); return kz_embed_empty("E_KAZE_MEMORY"); }
    v = kfn_api_to_machine(kz_kir_str(copy));
    (void)kz_embed_copy_value(c, v);
    kz_embed_leave(c, &saved);
    free(copy);
    return kz_embed_answer(c, c->trap_code == 0, "E_KAZE_MACHINE");
}

kz_embed_result_t kz_embed_to_human(kz_compiler_t *c, const char *src, size_t len)
{
    KzKirSavedState saved;
    char *copy;
    KzKirVal v;
    if (c == NULL) return kz_embed_empty("E_KAZE_STATE");
    copy = kz_embed_source_copy(src, len);
    if (copy == NULL) return kz_embed_empty("E_KAZE_MEMORY");
    if (!kz_embed_enter(c, &saved)) { free(copy); return kz_embed_empty("E_KAZE_MEMORY"); }
    v = kfn_api_to_human(kz_kir_str(copy));
    (void)kz_embed_copy_value(c, v);
    kz_embed_leave(c, &saved);
    free(copy);
    return kz_embed_answer(c, c->trap_code == 0, "E_KAZE_HUMAN");
}

kz_embed_result_t kz_embed_version(kz_compiler_t *c)
{
    KzKirSavedState saved;
    KzKirVal v;
    if (c == NULL) return kz_embed_empty("E_KAZE_STATE");
    if (!kz_embed_enter(c, &saved)) return kz_embed_empty("E_KAZE_MEMORY");
    v = kfn_api_version();
    (void)kz_embed_copy_value(c, v);
    kz_embed_leave(c, &saved);
    return kz_embed_answer(c, c->trap_code == 0, "E_KAZE_VERSION");
}
