/* kaze_node.c -- pure C99 Node-API addon embedding the Kaze engine in-process.
 *
 * The addon links the self-hosted compiler (kaze_embed.c), the resumable
 * bytecode VM (kaze_vm.c) and the arena runtime (kaze_rt.c) into the Node
 * process: no Rust toolchain, no subprocess and no temp files.
 *
 * Bidirectional capability enforcement:
 *   Kaze -> host: every capability call is gated by the program's declared
 *     `needs:` line and by the host's grant set before the JavaScript
 *     `authorise`/`cap_dispatch` callbacks run.  A denied call raises
 *     E_CAP_DENIED (or E_CAP_UNDECLARED) and is uncatchable by `otherwise`.
 *   host -> Kaze: the JavaScript host answers through `cap_dispatch`; an
 *     answer can be returned inline or deferred by returning `kaze.ASYNC`
 *     and resumed through VM.supply().  With no host installed the VM fails
 *     closed with E_CAP_MISSING.
 *
 * Build and test: scripts/build-ffi.sh
 */
#define NAPI_VERSION 8
#include <node_api.h>

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "kaze_embed.h"

/* ── small helpers ───────────────────────────────────────────────────── */

static char *kz_dup(const char *s)
{
    size_t n;
    char *out;
    if (s == NULL) s = "";
    n = strlen(s);
    out = (char *)malloc(n + 1u);
    if (out == NULL) return NULL;
    memcpy(out, s, n);
    out[n] = 0;
    return out;
}

/* Read a JS string as a malloc'ed C string. */
static char *js_string(napi_env env, napi_value value)
{
    size_t len = 0;
    char *buf;
    if (value == NULL) return NULL;
    if (napi_get_value_string_utf8(env, value, NULL, 0, &len) != napi_ok) return NULL;
    buf = (char *)malloc(len + 1u);
    if (buf == NULL) return NULL;
    if (napi_get_value_string_utf8(env, value, buf, len + 1u, &len) != napi_ok) {
        free(buf);
        return NULL;
    }
    return buf;
}

static napi_value js_string_new(napi_env env, const char *s)
{
    napi_value out = NULL;
    if (s == NULL) s = "";
    if (napi_create_string_utf8(env, s, NAPI_AUTO_LENGTH, &out) != napi_ok) return NULL;
    return out;
}

static void js_set(napi_env env, napi_value obj, const char *key, napi_value value)
{
    if (obj != NULL && value != NULL) {
        (void)napi_set_named_property(env, obj, key, value);
    }
}

static napi_value js_bool(napi_env env, int v)
{
    napi_value out = NULL;
    (void)napi_get_boolean(env, v ? true : false, &out);
    return out;
}

static napi_value js_num(napi_env env, double v)
{
    napi_value out = NULL;
    (void)napi_create_double(env, v, &out);
    return out;
}

static napi_value js_u64(napi_env env, uint64_t v)
{
    napi_value out = NULL;
    (void)napi_create_int64(env, (int64_t)v, &out);
    return out;
}

static napi_value js_null(napi_env env)
{
    napi_value out = NULL;
    (void)napi_get_null(env, &out);
    return out;
}

/* Call the global JSON.stringify(value) and return a malloc'ed string. */
static char *js_json_stringify(napi_env env, napi_value value)
{
    napi_value global, json, fn, result;
    if (napi_get_global(env, &global) != napi_ok) return NULL;
    if (napi_get_named_property(env, global, "JSON", &json) != napi_ok) return NULL;
    if (napi_get_named_property(env, json, "stringify", &fn) != napi_ok) return NULL;
    if (napi_call_function(env, json, fn, 1, &value, &result) != napi_ok) return NULL;
    return js_string(env, result);
}

/* Call the global JSON.parse(text).  Returns NULL with an exception pending
 * on malformed input. */
static napi_value js_json_parse(napi_env env, const char *text)
{
    napi_value global, json, fn, arg, result = NULL;
    if (napi_get_global(env, &global) != napi_ok) return NULL;
    if (napi_get_named_property(env, global, "JSON", &json) != napi_ok) return NULL;
    if (napi_get_named_property(env, json, "parse", &fn) != napi_ok) return NULL;
    arg = js_string_new(env, text);
    if (arg == NULL) return NULL;
    if (napi_call_function(env, json, fn, 1, &arg, &result) != napi_ok) return NULL;
    return result;
}

/* Convert the pending exception to "CODE: message" and clear it. */
static void js_take_exception(napi_env env, char *out, size_t cap, const char *code)
{
    napi_value exc = NULL;
    napi_value text = NULL;
    char *msg = NULL;
    bool pending = false;
    if (napi_is_exception_pending(env, &pending) != napi_ok || !pending) {
        if (out != NULL && cap > 0) snprintf(out, cap, "%s", code);
        return;
    }
    if (napi_get_and_clear_last_exception(env, &exc) == napi_ok && exc != NULL) {
        if (napi_coerce_to_string(env, exc, &text) == napi_ok && text != NULL) {
            msg = js_string(env, text);
        }
    }
    if (out == NULL || cap == 0) {
        free(msg);
        return;
    }
    if (msg != NULL && msg[0] == 'E' && strchr(msg, ':') != NULL) {
        snprintf(out, cap, "%s", msg);
    } else if (msg != NULL) {
        snprintf(out, cap, "%s: %s", code, msg);
    } else {
        snprintf(out, cap, "%s", code);
    }
    free(msg);
}

/* Throw a JS Error carrying `code` and `line` properties.  Always returns
 * NULL so callers can `return js_throw(...)`. */
static napi_value js_throw(napi_env env, const char *code, const char *message, int line)
{
    napi_value msg, err;
    if (napi_create_string_utf8(env, message != NULL ? message : "", NAPI_AUTO_LENGTH, &msg) != napi_ok) {
        return NULL;
    }
    if (napi_create_error(env, NULL, msg, &err) != napi_ok) return NULL;
    js_set(env, err, "code", js_string_new(env, code != NULL ? code : "E_KAZE"));
    js_set(env, err, "line", js_num(env, (double)line));
    (void)napi_throw(env, err);
    return NULL;
}

static int js_is_function(napi_env env, napi_value v)
{
    napi_valuetype t = napi_undefined;
    if (v == NULL) return 0;
    if (napi_typeof(env, v, &t) != napi_ok) return 0;
    return t == napi_function;
}

static int js_is_number(napi_env env, napi_value v)
{
    napi_valuetype t = napi_undefined;
    if (v == NULL) return 0;
    if (napi_typeof(env, v, &t) != napi_ok) return 0;
    return t == napi_number;
}

/* ── Compiler class ─────────────────────────────────────────────────── */

typedef struct {
    kz_compiler_t *c;
} node_compiler_t;

static void compiler_finalize(napi_env env, void *data, void *hint)
{
    node_compiler_t *st = (node_compiler_t *)data;
    (void)env;
    (void)hint;
    if (st == NULL) return;
    if (st->c != NULL) kz_embed_compiler_free(st->c);
    free(st);
}

static napi_value compiler_ctor(napi_env env, napi_callback_info info)
{
    size_t argc = 1;
    napi_value argv[1] = { NULL };
    napi_value self = NULL;
    unsigned long long arena_bytes = 0;
    node_compiler_t *st;
    if (napi_get_cb_info(env, info, &argc, argv, &self, NULL) != napi_ok || self == NULL) {
        return NULL;
    }
    if (argc > 0 && js_is_number(env, argv[0])) {
        double d = 0;
        (void)napi_get_value_double(env, argv[0], &d);
        if (d > 0) arena_bytes = (unsigned long long)d;
    }
    st = (node_compiler_t *)calloc(1u, sizeof *st);
    if (st == NULL) return js_throw(env, "E_KAZE_MEMORY", "out of memory", 0);
    st->c = kz_embed_compiler_new((size_t)arena_bytes);
    if (st->c == NULL) {
        free(st);
        return js_throw(env, "E_KAZE_MEMORY", "kz_embed_compiler_new failed", 0);
    }
    if (napi_wrap(env, self, st, compiler_finalize, NULL, NULL) != napi_ok) {
        compiler_finalize(env, st, NULL);
        return js_throw(env, "E_KAZE_STATE", "cannot wrap the compiler handle", 0);
    }
    return self;
}

/* Fetch `this` and unwrap the compiler state; NULL when the receiver is not a
 * compiler handle. */
static node_compiler_t *compiler_this(napi_env env, napi_callback_info info,
                                     size_t *argc, napi_value *argv, size_t cap)
{
    napi_value self = NULL;
    node_compiler_t *st = NULL;
    size_t n = cap;
    if (napi_get_cb_info(env, info, &n, argv, &self, NULL) != napi_ok || self == NULL) return NULL;
    if (napi_unwrap(env, self, (void **)&st) != napi_ok) return NULL;
    if (argc != NULL) *argc = n;
    return st;
}

static napi_value result_object(napi_env env, kz_embed_result_t r, const char *fallback)
{
    napi_value obj = NULL;
    if (napi_create_object(env, &obj) != napi_ok) return NULL;
    js_set(env, obj, "ok", js_bool(env, r.ok ? 1 : 0));
    js_set(env, obj, "text", js_string_new(env, r.text != NULL ? r.text : ""));
    js_set(env, obj, "err_code", r.ok ? js_null(env)
                                     : js_string_new(env, r.err_code != NULL ? r.err_code : fallback));
    js_set(env, obj, "err_line", js_num(env, (double)r.err_line));
    return obj;
}

/* A compiler method with one string argument. */
static napi_value compiler_check(napi_env env, napi_callback_info info)
{
    size_t argc = 1;
    napi_value argv[1] = { NULL };
    node_compiler_t *st = compiler_this(env, info, &argc, argv, 1);
    char *src;
    napi_value out;
    if (st == NULL || argc < 1) return js_throw(env, "E_KAZE_PARAM", "check expects a source string", 0);
    src = js_string(env, argv[0]);
    if (src == NULL) return js_throw(env, "E_KAZE_PARAM", "source must be a string", 0);
    out = result_object(env, kz_embed_check(st->c, src, strlen(src)), "E_KAZE_CHECK");
    free(src);
    return out;
}

static napi_value compiler_check_path(napi_env env, napi_callback_info info)
{
    size_t argc = 1;
    napi_value argv[1] = { NULL };
    node_compiler_t *st = compiler_this(env, info, &argc, argv, 1);
    char *path;
    napi_value out;
    if (st == NULL || argc < 1) return js_throw(env, "E_KAZE_PARAM", "checkPath expects a path string", 0);
    path = js_string(env, argv[0]);
    if (path == NULL) return js_throw(env, "E_KAZE_PARAM", "path must be a string", 0);
    out = result_object(env, kz_embed_check_path(st->c, path, strlen(path)), "E_KAZE_CHECK");
    free(path);
    return out;
}

static napi_value compiler_compile(napi_env env, napi_callback_info info)
{
    size_t argc = 1;
    napi_value argv[1] = { NULL };
    node_compiler_t *st = compiler_this(env, info, &argc, argv, 1);
    char *src;
    napi_value out;
    if (st == NULL || argc < 1) return js_throw(env, "E_KAZE_PARAM", "compile expects a source string", 0);
    src = js_string(env, argv[0]);
    if (src == NULL) return js_throw(env, "E_KAZE_PARAM", "source must be a string", 0);
    out = result_object(env, kz_embed_compile(st->c, src, strlen(src)), "E_KAZE_COMPILE");
    free(src);
    return out;
}

static napi_value compiler_emit_c(napi_env env, napi_callback_info info)
{
    size_t argc = 2;
    napi_value argv[2] = { NULL, NULL };
    node_compiler_t *st = compiler_this(env, info, &argc, argv, 2);
    char *src;
    int standalone = 1;
    napi_value out;
    if (st == NULL || argc < 1) return js_throw(env, "E_KAZE_PARAM", "emitC expects a source string", 0);
    src = js_string(env, argv[0]);
    if (src == NULL) return js_throw(env, "E_KAZE_PARAM", "source must be a string", 0);
    if (argc > 1 && argv[1] != NULL) {
        napi_value coerced = NULL;
        bool b = true;
        if (napi_coerce_to_bool(env, argv[1], &coerced) == napi_ok &&
            napi_get_value_bool(env, coerced, &b) == napi_ok) {
            standalone = b ? 1 : 0;
        }
    }
    out = result_object(env, kz_embed_emit_c(st->c, src, strlen(src), standalone ? true : false),
                        "E_KAZE_EMIT");
    free(src);
    return out;
}

static napi_value compiler_to_machine(napi_env env, napi_callback_info info)
{
    size_t argc = 1;
    napi_value argv[1] = { NULL };
    node_compiler_t *st = compiler_this(env, info, &argc, argv, 1);
    char *src;
    napi_value out;
    if (st == NULL || argc < 1) return js_throw(env, "E_KAZE_PARAM", "toMachine expects a source string", 0);
    src = js_string(env, argv[0]);
    if (src == NULL) return js_throw(env, "E_KAZE_PARAM", "source must be a string", 0);
    out = result_object(env, kz_embed_to_machine(st->c, src, strlen(src)), "E_KAZE_MACHINE");
    free(src);
    return out;
}

static napi_value compiler_to_human(napi_env env, napi_callback_info info)
{
    size_t argc = 1;
    napi_value argv[1] = { NULL };
    node_compiler_t *st = compiler_this(env, info, &argc, argv, 1);
    char *src;
    napi_value out;
    if (st == NULL || argc < 1) return js_throw(env, "E_KAZE_PARAM", "toHuman expects a source string", 0);
    src = js_string(env, argv[0]);
    if (src == NULL) return js_throw(env, "E_KAZE_PARAM", "source must be a string", 0);
    out = result_object(env, kz_embed_to_human(st->c, src, strlen(src)), "E_KAZE_HUMAN");
    free(src);
    return out;
}

static napi_value compiler_version(napi_env env, napi_callback_info info)
{
    node_compiler_t *st = compiler_this(env, info, NULL, NULL, 0);
    if (st == NULL) return js_throw(env, "E_KAZE_STATE", "not a compiler handle", 0);
    return result_object(env, kz_embed_version(st->c), "E_KAZE_VERSION");
}

/* ── VM class with JavaScript CapHost delegation ────────────────────── */

typedef struct {
    kz_vm_t *vm;
    napi_env env;
    napi_ref authorise;
    napi_ref dispatch;
    napi_ref deadline;
    char **grants;
    size_t ngranted;
    int enforce_grants;
} node_vm_t;

static void vm_release_host(node_vm_t *st)
{
    size_t i;
    if (st->env != NULL) {
        if (st->authorise != NULL) { (void)napi_delete_reference(st->env, st->authorise); st->authorise = NULL; }
        if (st->dispatch != NULL) { (void)napi_delete_reference(st->env, st->dispatch); st->dispatch = NULL; }
        if (st->deadline != NULL) { (void)napi_delete_reference(st->env, st->deadline); st->deadline = NULL; }
    }
    if (st->grants != NULL) {
        for (i = 0; i < st->ngranted; i++) free(st->grants[i]);
        free(st->grants);
        st->grants = NULL;
    }
    st->ngranted = 0;
    st->enforce_grants = 0;
    if (st->vm != NULL) kz_vm_set_host(st->vm, NULL);
}

static void vm_finalize(napi_env env, void *data, void *hint)
{
    node_vm_t *st = (node_vm_t *)data;
    (void)hint;
    if (st == NULL) return;
    st->env = env;
    vm_release_host(st);
    if (st->vm != NULL) kz_vm_destroy(st->vm);
    free(st);
}

static node_vm_t *vm_this(napi_env env, napi_callback_info info, size_t *argc,
                          napi_value *argv, size_t cap)
{
    napi_value self = NULL;
    node_vm_t *st = NULL;
    size_t n = cap;
    if (napi_get_cb_info(env, info, &n, argv, &self, NULL) != napi_ok || self == NULL) return NULL;
    if (napi_unwrap(env, self, (void **)&st) != napi_ok) return NULL;
    if (argc != NULL) *argc = n;
    return st;
}

static int vm_has_need(node_vm_t *st, const char *family)
{
    size_t i, n;
    if (st->vm == NULL || family == NULL) return 0;
    n = kz_vm_needs_count(st->vm);
    for (i = 0; i < n; i++) {
        const char *need = kz_vm_need(st->vm, i);
        if (need != NULL && strcmp(need, family) == 0) return 1;
    }
    return 0;
}

static int vm_has_grant(node_vm_t *st, const char *family)
{
    size_t i;
    if (!st->enforce_grants) return 1;
    for (i = 0; i < st->ngranted; i++) {
        if (strcmp(st->grants[i], family) == 0) return 1;
    }
    return 0;
}

/* Host -> Kaze direction: the program's declared needs and the host's grants
 * bound the capability envelope before any JavaScript callback sees the call. */
static int bridge_envelope(node_vm_t *st, const char *family, char *out_err, size_t err_cap)
{
    if (!vm_has_need(st, family)) {
        snprintf(out_err, err_cap,
                 "E_CAP_UNDECLARED: capability '%s' is not declared by the program's needs: line",
                 family != NULL ? family : "");
        return 0;
    }
    if (!vm_has_grant(st, family)) {
        snprintf(out_err, err_cap,
                 "E_CAP_DENIED: capability '%s' is not granted by the host",
                 family != NULL ? family : "");
        return 0;
    }
    return 1;
}

static napi_value call_ref(napi_env env, napi_ref ref, size_t argc, napi_value *argv)
{
    napi_value fn = NULL, global = NULL, result = NULL;
    if (ref == NULL) return NULL;
    if (napi_get_reference_value(env, ref, &fn) != napi_ok || fn == NULL) return NULL;
    if (napi_get_global(env, &global) != napi_ok) return NULL;
    if (napi_call_function(env, global, fn, argc, argv, &result) != napi_ok) return NULL;
    return result;
}

static int host_authorise(void *ctx, const char *family, const char *verb,
                          const char *args_json, char *out_err, size_t err_cap)
{
    node_vm_t *st = (node_vm_t *)ctx;
    napi_value argv[3], res;
    napi_valuetype t = napi_undefined;
    bool truth = false;
    if (st == NULL) return 0;
    if (!bridge_envelope(st, family, out_err, err_cap)) return 0;
    if (st->authorise == NULL) return 1;
    argv[0] = js_string_new(st->env, family);
    argv[1] = js_string_new(st->env, verb);
    argv[2] = js_string_new(st->env, args_json != NULL ? args_json : "[]");
    res = call_ref(st->env, st->authorise, 3, argv);
    if (res == NULL) {
        js_take_exception(st->env, out_err, err_cap, "E_CAP_DENIED");
        return 0;
    }
    (void)napi_typeof(st->env, res, &t);
    if (t == napi_string) {
        char *s = js_string(st->env, res);
        if (s != NULL && strncmp(s, "E_", 2) == 0) {
            snprintf(out_err, err_cap, "%s", s);
            free(s);
            return 0;
        }
        free(s);
    }
    if (napi_coerce_to_bool(st->env, res, &res) != napi_ok ||
        napi_get_value_bool(st->env, res, &truth) != napi_ok) {
        js_take_exception(st->env, out_err, err_cap, "E_CAP_DENIED");
        return 0;
    }
    if (!truth) {
        snprintf(out_err, err_cap, "E_CAP_DENIED: host authorise refused %s.%s",
                 family != NULL ? family : "?", verb != NULL ? verb : "?");
        return 0;
    }
    return 1;
}

/* The ASYNC sentinel is any object carrying __kazeAsync = true; the module's
 * ASYNC export is exactly such a frozen object. */
static int js_is_async_marker(napi_env env, napi_value v)
{
    bool has = false;
    napi_value flag = NULL;
    bool truth = false;
    if (v == NULL) return 0;
    if (napi_has_named_property(env, v, "__kazeAsync", &has) != napi_ok || !has) return 0;
    if (napi_get_named_property(env, v, "__kazeAsync", &flag) != napi_ok) return 0;
    if (napi_coerce_to_bool(env, flag, &flag) != napi_ok) return 0;
    if (napi_get_value_bool(env, flag, &truth) != napi_ok) return 0;
    return truth ? 1 : 0;
}

static kz_cap_status_t host_dispatch(void *ctx, const char *family, const char *verb,
                                     const char *args_json, char *out_json,
                                     size_t out_cap, size_t *out_len,
                                     char *out_err, size_t err_cap)
{
    node_vm_t *st = (node_vm_t *)ctx;
    napi_value argv[3], res;
    char *encoded;
    size_t n;
    if (st == NULL) return KZ_CAP_FAILED;
    if (!bridge_envelope(st, family, out_err, err_cap)) return KZ_CAP_FAILED;
    if (st->dispatch == NULL) {
        snprintf(out_err, err_cap, "E_CAP_MISSING: no JavaScript cap_dispatch callback for %s.%s",
                 family != NULL ? family : "?", verb != NULL ? verb : "?");
        return KZ_CAP_FAILED;
    }
    argv[0] = js_string_new(st->env, family);
    argv[1] = js_string_new(st->env, verb);
    argv[2] = js_string_new(st->env, args_json != NULL ? args_json : "[]");
    res = call_ref(st->env, st->dispatch, 3, argv);
    if (res == NULL) {
        js_take_exception(st->env, out_err, err_cap, "E_KAZE_HOST");
        return KZ_CAP_FAILED;
    }
    if (js_is_async_marker(st->env, res)) return KZ_CAP_ASYNC;
    {
        napi_valuetype rt = napi_undefined;
        (void)napi_typeof(st->env, res, &rt);
        if (rt == napi_undefined || rt == napi_null) encoded = kz_dup("null");
        else encoded = js_json_stringify(st->env, res);
    }
    if (encoded == NULL) {
        js_take_exception(st->env, out_err, err_cap, "E_KAZE_HOST");
        return KZ_CAP_FAILED;
    }
    n = strlen(encoded);
    if (n + 1u > out_cap) {
        free(encoded);
        snprintf(out_err, err_cap, "E_KAZE_MEMORY: capability result exceeded %lu bytes",
                 (unsigned long)out_cap);
        return KZ_CAP_FAILED;
    }
    memcpy(out_json, encoded, n);
    out_json[n] = 0;
    if (out_len != NULL) *out_len = n;
    free(encoded);
    return KZ_CAP_OK;
}

static int host_deadline(void *ctx)
{
    node_vm_t *st = (node_vm_t *)ctx;
    napi_value res;
    bool truth = false;
    if (st == NULL || st->deadline == NULL) return 0;
    res = call_ref(st->env, st->deadline, 0, NULL);
    if (res == NULL) {
        js_take_exception(st->env, NULL, 0, "E_KAZE_HOST");
        return 1;
    }
    if (napi_coerce_to_bool(st->env, res, &res) != napi_ok ||
        napi_get_value_bool(st->env, res, &truth) != napi_ok) {
        return 1;
    }
    return truth ? 1 : 0;
}

static int vm_init_from_value(node_vm_t *st, napi_value src,
                              unsigned long long arena_bytes, unsigned long long fuel_limit)
{
    if (src == NULL) return -1;
    {
        napi_valuetype t = napi_undefined;
        (void)napi_typeof(st->env, src, &t);
        if (t == napi_string) {
            char *hex = js_string(st->env, src);
            size_t len, i;
            char *buf;
            int bad = 0;
            if (hex == NULL) return -1;
            len = strlen(hex);
            if ((len % 2u) != 0u) { free(hex); return -1; }
            buf = (char *)malloc(len / 2u + 1u);
            if (buf == NULL) { free(hex); return -1; }
            for (i = 0; i < len / 2u; i++) {
                char a = hex[i * 2u], b = hex[i * 2u + 1u];
                int hi = (a >= '0' && a <= '9') ? a - '0' : (a >= 'a' && a <= 'f') ? a - 'a' + 10 : (a >= 'A' && a <= 'F') ? a - 'A' + 10 : -1;
                int lo = (b >= '0' && b <= '9') ? b - '0' : (b >= 'a' && b <= 'f') ? b - 'a' + 10 : (b >= 'A' && b <= 'F') ? b - 'A' + 10 : -1;
                if (hi < 0 || lo < 0) { bad = 1; break; }
                buf[i] = (char)((hi << 4) | lo);
            }
            free(hex);
            if (bad) { free(buf); return -1; }
            st->vm = kz_vm_create((const unsigned char *)buf, len / 2u,
                                  (size_t)arena_bytes, (uint64_t)fuel_limit);
            free(buf);
            return st->vm != NULL ? 0 : -1;
        }
    }
    {
        bool is_buffer = false;
        void *data = NULL;
        size_t len = 0;
        if (napi_is_buffer(st->env, src, &is_buffer) == napi_ok && is_buffer) {
            if (napi_get_buffer_info(st->env, src, &data, &len) != napi_ok) return -1;
            st->vm = kz_vm_create((const unsigned char *)data, len,
                                  (size_t)arena_bytes, (uint64_t)fuel_limit);
            return st->vm != NULL ? 0 : -1;
        }
    }
    {
        bool is_ta = false;
        napi_typedarray_type type = napi_uint8_array;
        size_t length = 0;
        void *data = NULL;
        napi_value ab = NULL;
        size_t offset = 0;
        if (napi_is_typedarray(st->env, src, &is_ta) == napi_ok && is_ta) {
            if (napi_get_typedarray_info(st->env, src, &type, &length, &data, &ab, &offset) != napi_ok) return -1;
            st->vm = kz_vm_create((const unsigned char *)data, length,
                                  (size_t)arena_bytes, (uint64_t)fuel_limit);
            return st->vm != NULL ? 0 : -1;
        }
    }
    return -1;
}

static napi_value vm_ctor(napi_env env, napi_callback_info info)
{
    size_t argc = 3;
    napi_value argv[3] = { NULL, NULL, NULL };
    napi_value self = NULL;
    unsigned long long arena_bytes = 0, fuel_limit = 0;
    node_vm_t *st;
    if (napi_get_cb_info(env, info, &argc, argv, &self, NULL) != napi_ok || self == NULL) return NULL;
    if (argc < 1) return js_throw(env, "E_KAZE_PARAM", "VM expects bytecode as its first argument", 0);
    if (argc > 1 && js_is_number(env, argv[1])) {
        double d = 0;
        (void)napi_get_value_double(env, argv[1], &d);
        if (d > 0) arena_bytes = (unsigned long long)d;
    }
    if (argc > 2 && js_is_number(env, argv[2])) {
        double d = 0;
        (void)napi_get_value_double(env, argv[2], &d);
        if (d > 0) fuel_limit = (unsigned long long)d;
    }
    st = (node_vm_t *)calloc(1u, sizeof *st);
    if (st == NULL) return js_throw(env, "E_KAZE_MEMORY", "out of memory", 0);
    st->env = env;
    if (vm_init_from_value(st, argv[0], arena_bytes, fuel_limit) != 0) {
        free(st);
        return js_throw(env, "E_KAZE_PARAM", kz_vm_last_error(), 0);
    }
    if (napi_wrap(env, self, st, vm_finalize, NULL, NULL) != napi_ok) {
        vm_finalize(env, st, NULL);
        return js_throw(env, "E_KAZE_STATE", "cannot wrap the VM handle", 0);
    }
    return self;
}

static int vm_install_host(node_vm_t *st, napi_value host, napi_value grants)
{
    napi_value auth = NULL, disp = NULL, dead = NULL, grants_val = NULL;
    kz_host_cbs_t cbs;
    size_t i, n = 0;
    char **list = NULL;

    if (host == NULL) {
        vm_release_host(st);
        return 0;
    }
    {
        napi_valuetype t = napi_undefined;
        (void)napi_typeof(st->env, host, &t);
        if (t == napi_undefined || t == napi_null) {
            vm_release_host(st);
            return 0;
        }
        if (t != napi_object && t != napi_function) {
            return -1;
        }
    }
    if (napi_get_named_property(st->env, host, "authorise", &auth) != napi_ok ||
        !js_is_function(st->env, auth)) {
        auth = NULL;
    }
    if (napi_get_named_property(st->env, host, "cap_dispatch", &disp) != napi_ok ||
        !js_is_function(st->env, disp)) {
        disp = NULL;
        if (napi_get_named_property(st->env, host, "dispatch", &disp) != napi_ok ||
            !js_is_function(st->env, disp)) {
            disp = NULL;
        }
    }
    if (napi_get_named_property(st->env, host, "poll_deadline", &dead) != napi_ok ||
        !js_is_function(st->env, dead)) {
        dead = NULL;
    }

    if (grants != NULL) {
        napi_valuetype t = napi_undefined;
        (void)napi_typeof(st->env, grants, &t);
        if (t != napi_undefined && t != napi_null) grants_val = grants;
    }
    if (grants_val == NULL) {
        bool present = false;
        if (napi_has_named_property(st->env, host, "grants", &present) == napi_ok && present) {
            if (napi_get_named_property(st->env, host, "grants", &grants_val) != napi_ok) grants_val = NULL;
        }
    }
    if (grants_val != NULL) {
        bool is_array = false;
        uint32_t len = 0;
        if (napi_is_array(st->env, grants_val, &is_array) != napi_ok || !is_array) return -1;
        if (napi_get_array_length(st->env, grants_val, &len) != napi_ok) return -1;
        n = (size_t)len;
        list = (char **)calloc(n > 0 ? n : 1, sizeof(char *));
        if (list == NULL) return -1;
        for (i = 0; i < n; i++) {
            napi_value item = NULL;
            napi_valuetype t = napi_undefined;
            if (napi_get_element(st->env, grants_val, (uint32_t)i, &item) != napi_ok) goto grants_fail;
            (void)napi_typeof(st->env, item, &t);
            if (t != napi_string) goto grants_fail;
            list[i] = js_string(st->env, item);
            if (list[i] == NULL) goto grants_fail;
        }
    }
    goto grants_done;
grants_fail:
    for (i = 0; i < n; i++) free(list[i]);
    free(list);
    return -1;
grants_done:
    vm_release_host(st);
    if (auth != NULL) (void)napi_create_reference(st->env, auth, 1, &st->authorise);
    if (disp != NULL) (void)napi_create_reference(st->env, disp, 1, &st->dispatch);
    if (dead != NULL) (void)napi_create_reference(st->env, dead, 1, &st->deadline);
    st->grants = list;
    st->ngranted = n;
    st->enforce_grants = (list != NULL || grants_val != NULL) ? 1 : 0;

    memset(&cbs, 0, sizeof cbs);
    cbs.ctx = st;
    cbs.authorise = host_authorise;
    cbs.cap_dispatch = host_dispatch;
    if (dead != NULL) cbs.poll_deadline = host_deadline;
    kz_vm_set_host(st->vm, &cbs);
    return 0;
}

static napi_value vm_set_host(napi_env env, napi_callback_info info)
{
    size_t argc = 2;
    napi_value argv[2] = { NULL, NULL };
    node_vm_t *st = vm_this(env, info, &argc, argv, 2);
    if (st == NULL) return js_throw(env, "E_KAZE_STATE", "not a VM handle", 0);
    if (argc < 1) return js_throw(env, "E_KAZE_PARAM", "setHost expects a host object", 0);
    if (vm_install_host(st, argv[0], argc > 1 ? argv[1] : NULL) != 0) {
        return js_throw(env, "E_KAZE_PARAM", "grants must be an array of capability names", 0);
    }
    return js_bool(env, 1);
}

static napi_value vm_start(napi_env env, napi_callback_info info)
{
    size_t argc = 2;
    napi_value argv[2] = { NULL, NULL };
    node_vm_t *st = vm_this(env, info, &argc, argv, 2);
    size_t idx = 0;
    char *args_json = NULL;
    int started;
    if (st == NULL) return js_throw(env, "E_KAZE_STATE", "not a VM handle", 0);
    if (argc < 1) return js_throw(env, "E_KAZE_PARAM", "start expects a routine index or name", 0);
    {
        napi_valuetype t = napi_undefined;
        (void)napi_typeof(env, argv[0], &t);
        if (t == napi_number) {
            double d = 0;
            (void)napi_get_value_double(env, argv[0], &d);
            idx = d > 0 ? (size_t)d : 0;
        } else if (t == napi_string) {
            char *name = js_string(env, argv[0]);
            size_t i, n;
            int found = 0;
            if (name == NULL) return js_throw(env, "E_KAZE_PARAM", "routine name is not valid UTF-8", 0);
            n = kz_vm_item_count(st->vm);
            for (i = 0; i < n; i++) {
                const char *nm = kz_vm_item_name(st->vm, i);
                if (nm != NULL && strcmp(nm, name) == 0) { idx = i; found = 1; break; }
            }
            free(name);
            if (!found) return js_throw(env, "E_KAZE_ENTRY", "no such routine", 0);
        } else {
            return js_throw(env, "E_KAZE_PARAM", "start expects a routine index or name", 0);
        }
    }
    if (argc > 1 && argv[1] != NULL) {
        napi_valuetype t = napi_undefined;
        (void)napi_typeof(env, argv[1], &t);
        if (t == napi_string) {
            args_json = js_string(env, argv[1]);
        } else if (t != napi_undefined && t != napi_null) {
            args_json = js_json_stringify(env, argv[1]);
        }
        if ((t != napi_undefined && t != napi_null) && args_json == NULL) {
            return js_throw(env, "E_KAZE_PARAM", "arguments are not JSON-serialisable", 0);
        }
    }
    started = kz_vm_start(st->vm, idx, args_json);
    free(args_json);
    return js_bool(env, started ? 1 : 0);
}

static napi_value vm_step(napi_env env, napi_callback_info info)
{
    size_t argc = 1;
    napi_value argv[1] = { NULL };
    node_vm_t *st = vm_this(env, info, &argc, argv, 1);
    const char *f = NULL, *v = NULL, *a = NULL;
    double steps = 256;
    kz_slice_status_t status;
    napi_value out = NULL;
    if (st == NULL) return js_throw(env, "E_KAZE_STATE", "not a VM handle", 0);
    if (argc > 0 && js_is_number(env, argv[0])) (void)napi_get_value_double(env, argv[0], &steps);
    status = kz_vm_step_slice(st->vm, steps > 0 ? (size_t)steps : 256, &f, &v, &a);
    (void)napi_create_int32(env, (int32_t)status, &out);
    return out;
}

static napi_value build_pending(napi_env env, node_vm_t *st)
{
    const char *f, *v, *a;
    napi_value obj = NULL;
    f = kz_vm_pending_family(st->vm);
    v = kz_vm_pending_verb(st->vm);
    a = kz_vm_pending_args_json(st->vm);
    if ((f == NULL || f[0] == 0) && (v == NULL || v[0] == 0)) return js_null(env);
    if (napi_create_object(env, &obj) != napi_ok) return NULL;
    js_set(env, obj, "family", js_string_new(env, f != NULL ? f : ""));
    js_set(env, obj, "verb", js_string_new(env, v != NULL ? v : ""));
    js_set(env, obj, "args_json", js_string_new(env, a != NULL ? a : "[]"));
    js_set(env, obj, "line", js_num(env, (double)kz_vm_pending_line(st->vm)));
    return obj;
}

static napi_value vm_pending(napi_env env, napi_callback_info info)
{
    node_vm_t *st = vm_this(env, info, NULL, NULL, 0);
    if (st == NULL) return js_throw(env, "E_KAZE_STATE", "not a VM handle", 0);
    return build_pending(env, st);
}

static napi_value vm_supply(napi_env env, napi_callback_info info)
{
    size_t argc = 2;
    napi_value argv[2] = { NULL, NULL };
    node_vm_t *st = vm_this(env, info, &argc, argv, 2);
    char *json = NULL, *err = NULL;
    bool ok;
    if (st == NULL) return js_throw(env, "E_KAZE_STATE", "not a VM handle", 0);
    if (argc > 1 && argv[1] != NULL) {
        napi_valuetype t = napi_undefined;
        (void)napi_typeof(env, argv[1], &t);
        if (t == napi_string) {
            err = js_string(env, argv[1]);
        } else if (t != napi_undefined && t != napi_null) {
            return js_throw(env, "E_KAZE_PARAM", "supply error must be a string", 0);
        }
    }
    if (err == NULL) {
        napi_valuetype t = napi_undefined;
        if (argc > 0 && argv[0] != NULL) (void)napi_typeof(env, argv[0], &t);
        if (t == napi_undefined || t == napi_null) {
            json = kz_dup("null");
        } else {
            /* Every value, including a string, is encoded as JSON: supplying
             * "pong" resumes the call with the JSON string "pong". */
            json = js_json_stringify(env, argv[0]);
        }
        if (json == NULL) return js_throw(env, "E_KAZE_PARAM", "result is not JSON-serialisable", 0);
    }
    ok = kz_vm_supply_cap_result(st->vm, json, err);
    free(json);
    free(err);
    return js_bool(env, ok ? 1 : 0);
}

/* Outcome object: ok, text, value, json, error_code, error_message,
 * error_line, fuel_used, instructions. */
static napi_value build_outcome(napi_env env, node_vm_t *st)
{
    kz_embed_result_t r;
    napi_value obj = NULL;
    r = kz_vm_finish(st->vm);
    if (napi_create_object(env, &obj) != napi_ok) return NULL;
    js_set(env, obj, "ok", js_bool(env, r.ok ? 1 : 0));
    js_set(env, obj, "text", js_string_new(env, r.text != NULL ? r.text : ""));
    if (r.ok) {
        const char *vj = kz_vm_value_json(st->vm);
        napi_value parsed = js_json_parse(env, vj != NULL ? vj : "null");
        js_set(env, obj, "value", parsed != NULL ? parsed : js_null(env));
        js_set(env, obj, "json", js_string_new(env, vj != NULL ? vj : "null"));
        js_set(env, obj, "error_code", js_null(env));
        js_set(env, obj, "error_line", js_num(env, 0));
    } else {
        js_set(env, obj, "value", js_null(env));
        js_set(env, obj, "json", js_string_new(env, "null"));
        js_set(env, obj, "error_code", js_string_new(env, r.err_code != NULL && r.err_code[0] ? r.err_code : "E_KAZE_TRAP"));
        js_set(env, obj, "error_line", js_num(env, (double)r.err_line));
    }
    js_set(env, obj, "error_message", js_string_new(env, r.ok ? "" : (r.text != NULL ? r.text : "")));
    js_set(env, obj, "fuel_used", js_u64(env, kz_vm_fuel_used(st->vm)));
    js_set(env, obj, "instructions", js_u64(env, kz_vm_instructions(st->vm)));
    return obj;
}

static napi_value vm_outcome(napi_env env, napi_callback_info info)
{
    node_vm_t *st = vm_this(env, info, NULL, NULL, 0);
    if (st == NULL) return js_throw(env, "E_KAZE_STATE", "not a VM handle", 0);
    return build_outcome(env, st);
}

static napi_value vm_get_needs(napi_env env, napi_callback_info info)
{
    node_vm_t *st = vm_this(env, info, NULL, NULL, 0);
    size_t i, n;
    napi_value arr = NULL;
    if (st == NULL) return js_throw(env, "E_KAZE_STATE", "not a VM handle", 0);
    n = kz_vm_needs_count(st->vm);
    if (napi_create_array_with_length(env, n, &arr) != napi_ok) return NULL;
    for (i = 0; i < n; i++) {
        (void)napi_set_element(env, arr, (uint32_t)i, js_string_new(env, kz_vm_need(st->vm, i)));
    }
    return arr;
}

static napi_value vm_get_items(napi_env env, napi_callback_info info)
{
    node_vm_t *st = vm_this(env, info, NULL, NULL, 0);
    size_t i, n;
    napi_value arr = NULL;
    if (st == NULL) return js_throw(env, "E_KAZE_STATE", "not a VM handle", 0);
    n = kz_vm_item_count(st->vm);
    if (napi_create_array_with_length(env, n, &arr) != napi_ok) return NULL;
    for (i = 0; i < n; i++) {
        napi_value item = NULL;
        napi_value params = NULL;
        size_t p, np;
        if (napi_create_object(env, &item) != napi_ok) return NULL;
        js_set(env, item, "name", js_string_new(env, kz_vm_item_name(st->vm, i)));
        js_set(env, item, "tag", js_string_new(env, kz_vm_item_tag(st->vm, i)));
        np = kz_vm_item_param_count(st->vm, i);
        if (napi_create_array_with_length(env, np, &params) == napi_ok) {
            for (p = 0; p < np; p++) {
                (void)napi_set_element(env, params, (uint32_t)p,
                                       js_string_new(env, kz_vm_item_param_name(st->vm, i, p)));
            }
        }
        js_set(env, item, "params", params);
        js_set(env, item, "period_ms", js_num(env, kz_vm_item_period_ms(st->vm, i)));
        js_set(env, item, "line", js_num(env, (double)kz_vm_item_line(st->vm, i)));
        (void)napi_set_element(env, arr, (uint32_t)i, item);
    }
    return arr;
}

static napi_value vm_get_fuel(napi_env env, napi_callback_info info)
{
    node_vm_t *st = vm_this(env, info, NULL, NULL, 0);
    if (st == NULL) return js_throw(env, "E_KAZE_STATE", "not a VM handle", 0);
    return js_u64(env, kz_vm_fuel_used(st->vm));
}

static napi_value vm_get_instr(napi_env env, napi_callback_info info)
{
    node_vm_t *st = vm_this(env, info, NULL, NULL, 0);
    if (st == NULL) return js_throw(env, "E_KAZE_STATE", "not a VM handle", 0);
    return js_u64(env, kz_vm_instructions(st->vm));
}

static napi_value vm_get_error_code(napi_env env, napi_callback_info info)
{
    node_vm_t *st = vm_this(env, info, NULL, NULL, 0);
    if (st == NULL) return js_throw(env, "E_KAZE_STATE", "not a VM handle", 0);
    return js_string_new(env, kz_vm_error_code(st->vm));
}

static napi_value vm_get_error_message(napi_env env, napi_callback_info info)
{
    node_vm_t *st = vm_this(env, info, NULL, NULL, 0);
    if (st == NULL) return js_throw(env, "E_KAZE_STATE", "not a VM handle", 0);
    return js_string_new(env, kz_vm_error_message(st->vm));
}

static napi_value vm_get_error_line(napi_env env, napi_callback_info info)
{
    node_vm_t *st = vm_this(env, info, NULL, NULL, 0);
    if (st == NULL) return js_throw(env, "E_KAZE_STATE", "not a VM handle", 0);
    return js_num(env, (double)kz_vm_error_line(st->vm));
}

static napi_value vm_get_value_json(napi_env env, napi_callback_info info)
{
    node_vm_t *st = vm_this(env, info, NULL, NULL, 0);
    if (st == NULL) return js_throw(env, "E_KAZE_STATE", "not a VM handle", 0);
    return js_string_new(env, kz_vm_value_json(st->vm));
}

/* ── module-level convenience functions ─────────────────────────────── */

/* Read the first argument as a string. */
static char *first_string_arg(napi_env env, napi_callback_info info, size_t *argc_out,
                              napi_value *argv, size_t cap)
{
    size_t argc = cap;
    if (napi_get_cb_info(env, info, &argc, argv, NULL, NULL) != napi_ok || argc < 1) return NULL;
    if (argc_out != NULL) *argc_out = argc;
    return js_string(env, argv[0]);
}

static napi_value mod_check(napi_env env, napi_callback_info info)
{
    napi_value argv[1] = { NULL };
    char *src = first_string_arg(env, info, NULL, argv, 1);
    kz_compiler_t *c;
    kz_embed_result_t r;
    napi_value out;
    if (src == NULL) return js_throw(env, "E_KAZE_PARAM", "check expects a source string", 0);
    c = kz_embed_compiler_new(0);
    if (c == NULL) { free(src); return js_throw(env, "E_KAZE_MEMORY", "compiler handle failed", 0); }
    r = kz_embed_check(c, src, strlen(src));
    out = result_object(env, r, "E_KAZE_CHECK");
    kz_embed_compiler_free(c);
    free(src);
    return out;
}

static napi_value mod_compile(napi_env env, napi_callback_info info)
{
    napi_value argv[1] = { NULL };
    char *src = first_string_arg(env, info, NULL, argv, 1);
    kz_compiler_t *c;
    kz_embed_result_t r;
    napi_value out;
    if (src == NULL) return js_throw(env, "E_KAZE_PARAM", "compile expects a source string", 0);
    c = kz_embed_compiler_new(0);
    if (c == NULL) { free(src); return js_throw(env, "E_KAZE_MEMORY", "compiler handle failed", 0); }
    r = kz_embed_compile(c, src, strlen(src));
    out = result_object(env, r, "E_KAZE_COMPILE");
    kz_embed_compiler_free(c);
    free(src);
    return out;
}

static napi_value mod_version(napi_env env, napi_callback_info info)
{
    kz_compiler_t *c;
    kz_embed_result_t r;
    napi_value out;
    (void)info;
    c = kz_embed_compiler_new(0);
    if (c == NULL) return js_throw(env, "E_KAZE_MEMORY", "compiler handle failed", 0);
    r = kz_embed_version(c);
    out = result_object(env, r, "E_KAZE_VERSION");
    kz_embed_compiler_free(c);
    return out;
}

static napi_value mod_compile_bytes(napi_env env, napi_callback_info info)
{
    napi_value argv[1] = { NULL };
    char *src = first_string_arg(env, info, NULL, argv, 1);
    kz_compiler_t *c;
    kz_embed_result_t r;
    napi_value out = NULL;
    if (src == NULL) return js_throw(env, "E_KAZE_PARAM", "compileBytes expects a source string", 0);
    c = kz_embed_compiler_new(0);
    if (c == NULL) { free(src); return js_throw(env, "E_KAZE_MEMORY", "compiler handle failed", 0); }
    r = kz_embed_compile(c, src, strlen(src));
    if (!r.ok) {
        (void)js_throw(env, r.err_code != NULL ? r.err_code : "E_KAZE_COMPILE",
                       r.text != NULL ? r.text : "compile failed", r.err_line);
        kz_embed_compiler_free(c);
        free(src);
        return NULL;
    }
    {
        size_t len = r.len / 2u, i;
        char *buf = (char *)malloc(len > 0 ? len : 1u);
        int bad = 0;
        if (buf == NULL) {
            kz_embed_compiler_free(c);
            free(src);
            return js_throw(env, "E_KAZE_MEMORY", "out of memory", 0);
        }
        for (i = 0; i < len; i++) {
            char a = r.text[i * 2u], b = r.text[i * 2u + 1u];
            int hi = (a >= '0' && a <= '9') ? a - '0' : (a >= 'a' && a <= 'f') ? a - 'a' + 10 : (a >= 'A' && a <= 'F') ? a - 'A' + 10 : -1;
            int lo = (b >= '0' && b <= '9') ? b - '0' : (b >= 'a' && b <= 'f') ? b - 'a' + 10 : (b >= 'A' && b <= 'F') ? b - 'A' + 10 : -1;
            if (hi < 0 || lo < 0) { bad = 1; break; }
            buf[i] = (char)((hi << 4) | lo);
        }
        if (!bad) (void)napi_create_buffer_copy(env, len, buf, NULL, &out);
        free(buf);
    }
    kz_embed_compiler_free(c);
    free(src);
    return out;
}

/* Compile and run one routine synchronously with an optional JS host.
 *
 *   run(source, item?, fuel_limit?, arena_bytes?, host?, grants?)
 *
 * Returns the outcome object; when a host defers with ASYNC the object
 * carries error_code E_KAZE_ASYNC plus the pending request, and the caller
 * resumes through the VM class. */
static napi_value mod_run(napi_env env, napi_callback_info info)
{
    size_t argc = 6;
    napi_value argv[6] = { NULL, NULL, NULL, NULL, NULL, NULL };
    char *src = NULL;
    const char *item_name = "main";
    char *item_owned = NULL;
    unsigned long long fuel_limit = 0, arena_bytes = 0;
    napi_value host = NULL, grants = NULL;
    kz_compiler_t *c = NULL;
    kz_embed_result_t cr;
    node_vm_t st;
    size_t idx = 0, i, n;
    int found = 0;
    kz_slice_status_t status = KZ_SLICE_DONE;
    int guard;
    napi_value out = NULL;

    if (napi_get_cb_info(env, info, &argc, argv, NULL, NULL) != napi_ok || argc < 1) {
        return js_throw(env, "E_KAZE_PARAM", "run expects a source string", 0);
    }
    src = js_string(env, argv[0]);
    if (src == NULL) return js_throw(env, "E_KAZE_PARAM", "source is not a string", 0);
    if (argc > 1 && argv[1] != NULL) {
        napi_valuetype t = napi_undefined;
        (void)napi_typeof(env, argv[1], &t);
        if (t == napi_string) {
            item_owned = js_string(env, argv[1]);
            if (item_owned != NULL) item_name = item_owned;
        }
    }
    if (argc > 2 && js_is_number(env, argv[2])) {
        double d = 0;
        (void)napi_get_value_double(env, argv[2], &d);
        if (d > 0) fuel_limit = (unsigned long long)d;
    }
    if (argc > 3 && js_is_number(env, argv[3])) {
        double d = 0;
        (void)napi_get_value_double(env, argv[3], &d);
        if (d > 0) arena_bytes = (unsigned long long)d;
    }
    if (argc > 4) host = argv[4];
    if (argc > 5) grants = argv[5];

    memset(&st, 0, sizeof st);
    st.env = env;
    c = kz_embed_compiler_new(0);
    if (c == NULL) {
        free(src);
        free(item_owned);
        return js_throw(env, "E_KAZE_MEMORY", "compiler handle failed", 0);
    }
    cr = kz_embed_compile(c, src, strlen(src));
    if (!cr.ok) {
        napi_value o = NULL;
        if (napi_create_object(env, &o) == napi_ok) {
            js_set(env, o, "ok", js_bool(env, 0));
            js_set(env, o, "error_code", js_string_new(env, cr.err_code != NULL ? cr.err_code : "E_KAZE_COMPILE"));
            js_set(env, o, "error_message", js_string_new(env, cr.text != NULL ? cr.text : ""));
            js_set(env, o, "error_line", js_num(env, (double)cr.err_line));
        }
        kz_embed_compiler_free(c);
        free(src);
        free(item_owned);
        return o;
    }
    {
        size_t len = cr.len / 2u;
        char *buf = (char *)malloc(len > 0 ? len : 1u);
        if (buf == NULL) {
            kz_embed_compiler_free(c);
            free(src);
            free(item_owned);
            return js_throw(env, "E_KAZE_MEMORY", "out of memory", 0);
        }
        for (i = 0; i < len; i++) {
            char a = cr.text[i * 2u], b = cr.text[i * 2u + 1u];
            int hi = (a >= '0' && a <= '9') ? a - '0' : (a >= 'a' && a <= 'f') ? a - 'a' + 10 : (a >= 'A' && a <= 'F') ? a - 'A' + 10 : -1;
            int lo = (b >= '0' && b <= '9') ? b - '0' : (b >= 'a' && b <= 'f') ? b - 'a' + 10 : (b >= 'A' && b <= 'F') ? b - 'A' + 10 : -1;
            buf[i] = (char)((hi << 4) | lo);
        }
        st.vm = kz_vm_create((const unsigned char *)buf, len, (size_t)arena_bytes, (uint64_t)fuel_limit);
        free(buf);
    }
    kz_embed_compiler_free(c);
    free(src);
    if (st.vm == NULL) {
        free(item_owned);
        return js_throw(env, "E_KAZE_MEMORY", kz_vm_last_error(), 0);
    }
    if (host != NULL) {
        napi_valuetype t = napi_undefined;
        (void)napi_typeof(env, host, &t);
        if (t != napi_undefined && t != napi_null) {
            if (vm_install_host(&st, host, grants) != 0) {
                vm_release_host(&st);
                kz_vm_destroy(st.vm);
                free(item_owned);
                return js_throw(env, "E_KAZE_PARAM", "grants must be an array of capability names", 0);
            }
        }
    }
    n = kz_vm_item_count(st.vm);
    for (i = 0; i < n; i++) {
        const char *nm = kz_vm_item_name(st.vm, i);
        if (nm != NULL && strcmp(nm, item_name) == 0) { idx = i; found = 1; break; }
    }
    free(item_owned);
    if (!found) {
        napi_value o = NULL;
        if (napi_create_object(env, &o) == napi_ok) {
            js_set(env, o, "ok", js_bool(env, 0));
            js_set(env, o, "error_code", js_string_new(env, "E_KAZE_ENTRY"));
            js_set(env, o, "error_message", js_string_new(env, "no such routine"));
        }
        vm_release_host(&st);
        kz_vm_destroy(st.vm);
        return o;
    }
    if (!kz_vm_start(st.vm, idx, NULL)) {
        out = build_outcome(env, &st);
        vm_release_host(&st);
        kz_vm_destroy(st.vm);
        return out;
    }
    for (guard = 0; guard < 100000; guard++) {
        const char *f = NULL, *v = NULL, *a = NULL;
        status = kz_vm_step_slice(st.vm, 4096, &f, &v, &a);
        if (status == KZ_SLICE_DONE || status == KZ_SLICE_ERR || status == KZ_SLICE_CAP_REQ) break;
    }
    if (status == KZ_SLICE_CAP_REQ) {
        napi_value o = NULL;
        if (napi_create_object(env, &o) == napi_ok) {
            js_set(env, o, "ok", js_bool(env, 0));
            js_set(env, o, "error_code", js_string_new(env, "E_KAZE_ASYNC"));
            js_set(env, o, "pending", build_pending(env, &st));
        }
        out = o;
    } else {
        out = build_outcome(env, &st);
    }
    vm_release_host(&st);
    kz_vm_destroy(st.vm);
    return out;
}

/* ── module registration ────────────────────────────────────────────── */

static napi_value make_function(napi_env env, const char *name, napi_callback cb)
{
    napi_value fn = NULL;
    if (napi_create_function(env, name, NAPI_AUTO_LENGTH, cb, NULL, &fn) != napi_ok) return NULL;
    return fn;
}

NAPI_MODULE_INIT()
{
    napi_value cls = NULL;
    napi_value marker = NULL;
    napi_property_descriptor compiler_props[] = {
        { "check", NULL, compiler_check, NULL, NULL, NULL, napi_default, NULL },
        { "checkPath", NULL, compiler_check_path, NULL, NULL, NULL, napi_default, NULL },
        { "compile", NULL, compiler_compile, NULL, NULL, NULL, napi_default, NULL },
        { "emitC", NULL, compiler_emit_c, NULL, NULL, NULL, napi_default, NULL },
        { "toMachine", NULL, compiler_to_machine, NULL, NULL, NULL, napi_default, NULL },
        { "toHuman", NULL, compiler_to_human, NULL, NULL, NULL, napi_default, NULL },
        { "version", NULL, compiler_version, NULL, NULL, NULL, napi_default, NULL }
    };
    napi_property_descriptor vm_props[] = {
        { "setHost", NULL, vm_set_host, NULL, NULL, NULL, napi_default, NULL },
        { "start", NULL, vm_start, NULL, NULL, NULL, napi_default, NULL },
        { "step", NULL, vm_step, NULL, NULL, NULL, napi_default, NULL },
        { "pending", NULL, vm_pending, NULL, NULL, NULL, napi_default, NULL },
        { "supply", NULL, vm_supply, NULL, NULL, NULL, napi_default, NULL },
        { "finish", NULL, vm_outcome, NULL, NULL, NULL, napi_default, NULL },
        { "needs", NULL, NULL, vm_get_needs, NULL, NULL, napi_default, NULL },
        { "items", NULL, NULL, vm_get_items, NULL, NULL, napi_default, NULL },
        { "fuelUsed", NULL, NULL, vm_get_fuel, NULL, NULL, napi_default, NULL },
        { "instructions", NULL, NULL, vm_get_instr, NULL, NULL, napi_default, NULL },
        { "errorCode", NULL, NULL, vm_get_error_code, NULL, NULL, napi_default, NULL },
        { "errorMessage", NULL, NULL, vm_get_error_message, NULL, NULL, napi_default, NULL },
        { "errorLine", NULL, NULL, vm_get_error_line, NULL, NULL, napi_default, NULL },
        { "valueJson", NULL, NULL, vm_get_value_json, NULL, NULL, napi_default, NULL }
    };

    if (napi_define_class(env, "Compiler", NAPI_AUTO_LENGTH, compiler_ctor, NULL,
                          sizeof compiler_props / sizeof compiler_props[0],
                          compiler_props, &cls) == napi_ok) {
        js_set(env, exports, "Compiler", cls);
    }
    if (napi_define_class(env, "VM", NAPI_AUTO_LENGTH, vm_ctor, NULL,
                          sizeof vm_props / sizeof vm_props[0], vm_props, &cls) == napi_ok) {
        js_set(env, exports, "VM", cls);
    }
    if (napi_create_object(env, &marker) == napi_ok) {
        js_set(env, marker, "__kazeAsync", js_bool(env, 1));
        js_set(env, exports, "ASYNC", marker);
    }
    js_set(env, exports, "check", make_function(env, "check", mod_check));
    js_set(env, exports, "compile", make_function(env, "compile", mod_compile));
    js_set(env, exports, "compileBytes", make_function(env, "compileBytes", mod_compile_bytes));
    js_set(env, exports, "version", make_function(env, "version", mod_version));
    js_set(env, exports, "run", make_function(env, "run", mod_run));
    js_set(env, exports, "SLICE_DONE", js_num(env, (double)KZ_SLICE_DONE));
    js_set(env, exports, "SLICE_YIELD", js_num(env, (double)KZ_SLICE_YIELD));
    js_set(env, exports, "SLICE_CAP_REQ", js_num(env, (double)KZ_SLICE_CAP_REQ));
    js_set(env, exports, "SLICE_ERR", js_num(env, (double)KZ_SLICE_ERR));
    return exports;
}
