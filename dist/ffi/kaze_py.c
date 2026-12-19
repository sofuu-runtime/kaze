/* kaze_py.c -- pure C99 CPython extension embedding the Kaze engine in-process.
 *
 * The module links the self-hosted compiler (kaze_embed.c), the resumable
 * bytecode VM (kaze_vm.c) and the arena runtime (kaze_rt.c) directly into the
 * interpreter: no Rust toolchain, no subprocess and no temp files.
 *
 * Bidirectional capability enforcement:
 *   Kaze -> host: every capability call is gated by the program's declared
 *     `needs:` line and by the host's grant set before the Python
 *     `authorise`/`cap_dispatch` callbacks run.  A denied call raises
 *     E_CAP_DENIED (or E_CAP_UNDECLARED) and is uncatchable by `otherwise`.
 *   host -> Kaze: the Python host answers through `cap_dispatch`; an answer
 *     can be returned inline or deferred with the ASYNC sentinel and resumed
 *     through VM.supply().  With no host installed the VM fails closed with
 *     E_CAP_MISSING.
 *
 * Build and test: scripts/build-ffi.sh
 */
#define PY_SSIZE_T_CLEAN
#include <Python.h>

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "kaze_embed.h"

static PyObject *g_json_dumps = NULL;
static PyObject *g_json_loads = NULL;
static PyObject *g_async_marker = NULL;
static PyObject *g_kaze_error = NULL;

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

/* ── shared marshalling ──────────────────────────────────────────────── */

static PyObject *py_str_from(const char *s, size_t len)
{
    PyObject *out;
    if (s == NULL) {
        s = "";
        len = 0;
    }
    out = PyUnicode_DecodeUTF8(s, (Py_ssize_t)len, "replace");
    if (out == NULL) {
        PyErr_Clear();
        out = PyUnicode_FromString("");
    }
    return out;
}

/* The result dict every compile/check entry returns:
 *   {"ok": bool, "text": str, "err_code": str|None, "err_line": int} */
static PyObject *py_result_dict(kz_embed_result_t r, const char *fallback_code)
{
    PyObject *d = PyDict_New();
    PyObject *v;
    if (d == NULL) return NULL;

    v = PyBool_FromLong(r.ok ? 1 : 0);
    if (v == NULL || PyDict_SetItemString(d, "ok", v) != 0) { Py_XDECREF(v); Py_DECREF(d); return NULL; }
    Py_DECREF(v);

    v = py_str_from(r.text, r.len);
    if (v == NULL || PyDict_SetItemString(d, "text", v) != 0) { Py_XDECREF(v); Py_DECREF(d); return NULL; }
    Py_DECREF(v);

    if (r.ok) {
        v = Py_None;
        Py_INCREF(v);
    } else {
        v = PyUnicode_FromString(r.err_code != NULL ? r.err_code : fallback_code);
    }
    if (v == NULL || PyDict_SetItemString(d, "err_code", v) != 0) { Py_XDECREF(v); Py_DECREF(d); return NULL; }
    Py_DECREF(v);

    v = PyLong_FromLong((long)r.err_line);
    if (v == NULL || PyDict_SetItemString(d, "err_line", v) != 0) { Py_XDECREF(v); Py_DECREF(d); return NULL; }
    Py_DECREF(v);
    return d;
}

static char *py_json_encode(PyObject *value)
{
    PyObject *text;
    const char *s;
    Py_ssize_t n;
    char *copy;
    text = PyObject_CallFunctionObjArgs(g_json_dumps, value, NULL);
    if (text == NULL) return NULL;
    s = PyUnicode_AsUTF8AndSize(text, &n);
    if (s == NULL) { Py_DECREF(text); return NULL; }
    copy = (char *)malloc((size_t)n + 1u);
    if (copy == NULL) {
        Py_DECREF(text);
        PyErr_NoMemory();
        return NULL;
    }
    memcpy(copy, s, (size_t)n);
    copy[n] = 0;
    Py_DECREF(text);
    return copy;
}

static PyObject *py_json_decode(const char *text)
{
    PyObject *str;
    PyObject *value;
    if (text == NULL || text[0] == 0) text = "null";
    str = PyUnicode_FromString(text);
    if (str == NULL) return NULL;
    value = PyObject_CallFunctionObjArgs(g_json_loads, str, NULL);
    Py_DECREF(str);
    return value;
}

/* Format the active Python exception as "CODE: message" and clear it.  A
 * message that already starts with an E_ code is passed through unchanged so
 * a host can raise a specific Kaze error. */
static void py_take_exception(char *out, size_t cap, const char *code)
{
    PyObject *ptype = NULL, *pvalue = NULL, *ptb = NULL;
    char *text = NULL;
    PyErr_Fetch(&ptype, &pvalue, &ptb);
    PyErr_NormalizeException(&ptype, &pvalue, &ptb);
    if (pvalue != NULL) {
        PyObject *s = PyObject_Str(pvalue);
        if (s != NULL) {
            const char *u = PyUnicode_AsUTF8(s);
            if (u != NULL) text = kz_dup(u);
            Py_DECREF(s);
        }
    }
    Py_XDECREF(ptype);
    Py_XDECREF(pvalue);
    Py_XDECREF(ptb);
    PyErr_Clear();
    if (out == NULL || cap == 0) {
        free(text);
        return;
    }
    if (text != NULL && text[0] == 'E' && strchr(text, ':') != NULL) {
        snprintf(out, cap, "%s", text);
    } else if (text != NULL) {
        snprintf(out, cap, "%s: %s", code, text);
    } else {
        snprintf(out, cap, "%s", code);
    }
    free(text);
}

/* ── Compiler handle ─────────────────────────────────────────────────── */

typedef struct {
    PyObject_HEAD
    kz_compiler_t *c;
} PyCompiler;

static void py_compiler_dealloc(PyObject *self)
{
    PyCompiler *c = (PyCompiler *)self;
    if (c->c != NULL) {
        kz_embed_compiler_free(c->c);
        c->c = NULL;
    }
    Py_TYPE(self)->tp_free(self);
}

static PyObject *py_compiler_new(PyTypeObject *type, PyObject *args, PyObject *kwds)
{
    static char *kwlist[] = { "arena_bytes", NULL };
    unsigned long long arena_bytes = 0;
    PyCompiler *self;
    if (!PyArg_ParseTupleAndKeywords(args, kwds, "|K", kwlist, &arena_bytes)) {
        return NULL;
    }
    self = (PyCompiler *)type->tp_alloc(type, 0);
    if (self == NULL) return NULL;
    self->c = kz_embed_compiler_new((size_t)arena_bytes);
    if (self->c == NULL) {
        Py_DECREF(self);
        PyErr_SetString(PyExc_MemoryError, "kz_embed_compiler_new failed");
        return NULL;
    }
    return (PyObject *)self;
}

static PyObject *py_compiler_check(PyObject *self, PyObject *args, PyObject *kwds)
{
    static char *kwlist[] = { "source", NULL };
    const char *src = NULL;
    Py_ssize_t len = 0;
    if (!PyArg_ParseTupleAndKeywords(args, kwds, "s#", kwlist, &src, &len)) return NULL;
    return py_result_dict(kz_embed_check(((PyCompiler *)self)->c, src, (size_t)len), "E_KAZE_CHECK");
}

static PyObject *py_compiler_check_path(PyObject *self, PyObject *args, PyObject *kwds)
{
    static char *kwlist[] = { "path", NULL };
    const char *path = NULL;
    Py_ssize_t len = 0;
    if (!PyArg_ParseTupleAndKeywords(args, kwds, "s#", kwlist, &path, &len)) return NULL;
    return py_result_dict(kz_embed_check_path(((PyCompiler *)self)->c, path, (size_t)len), "E_KAZE_CHECK");
}

static PyObject *py_compiler_compile(PyObject *self, PyObject *args, PyObject *kwds)
{
    static char *kwlist[] = { "source", NULL };
    const char *src = NULL;
    Py_ssize_t len = 0;
    if (!PyArg_ParseTupleAndKeywords(args, kwds, "s#", kwlist, &src, &len)) return NULL;
    return py_result_dict(kz_embed_compile(((PyCompiler *)self)->c, src, (size_t)len), "E_KAZE_COMPILE");
}

static PyObject *py_compiler_emit_c(PyObject *self, PyObject *args, PyObject *kwds)
{
    static char *kwlist[] = { "source", "standalone", NULL };
    const char *src = NULL;
    Py_ssize_t len = 0;
    int standalone = 1;
    if (!PyArg_ParseTupleAndKeywords(args, kwds, "s#|p", kwlist, &src, &len, &standalone)) return NULL;
    return py_result_dict(kz_embed_emit_c(((PyCompiler *)self)->c, src, (size_t)len,
                                          standalone ? true : false), "E_KAZE_EMIT");
}

static PyObject *py_compiler_to_machine(PyObject *self, PyObject *args, PyObject *kwds)
{
    static char *kwlist[] = { "source", NULL };
    const char *src = NULL;
    Py_ssize_t len = 0;
    if (!PyArg_ParseTupleAndKeywords(args, kwds, "s#", kwlist, &src, &len)) return NULL;
    return py_result_dict(kz_embed_to_machine(((PyCompiler *)self)->c, src, (size_t)len), "E_KAZE_MACHINE");
}

static PyObject *py_compiler_to_human(PyObject *self, PyObject *args, PyObject *kwds)
{
    static char *kwlist[] = { "source", NULL };
    const char *src = NULL;
    Py_ssize_t len = 0;
    if (!PyArg_ParseTupleAndKeywords(args, kwds, "s#", kwlist, &src, &len)) return NULL;
    return py_result_dict(kz_embed_to_human(((PyCompiler *)self)->c, src, (size_t)len), "E_KAZE_HUMAN");
}

static PyObject *py_compiler_version(PyObject *self, PyObject *ignored)
{
    (void)ignored;
    return py_result_dict(kz_embed_version(((PyCompiler *)self)->c), "E_KAZE_VERSION");
}

static PyMethodDef py_compiler_methods[] = {
    { "check", (PyCFunction)(void (*)(void))py_compiler_check, METH_VARARGS | METH_KEYWORDS, "Check Kaze source." },
    { "check_path", (PyCFunction)(void (*)(void))py_compiler_check_path, METH_VARARGS | METH_KEYWORDS, "Check a Kaze file with imports." },
    { "compile", (PyCFunction)(void (*)(void))py_compiler_compile, METH_VARARGS | METH_KEYWORDS, "Compile Kaze source to hex bytecode." },
    { "emit_c", (PyCFunction)(void (*)(void))py_compiler_emit_c, METH_VARARGS | METH_KEYWORDS, "Emit C99 for Kaze source." },
    { "to_machine", (PyCFunction)(void (*)(void))py_compiler_to_machine, METH_VARARGS | METH_KEYWORDS, "Convert to machine syntax." },
    { "to_human", (PyCFunction)(void (*)(void))py_compiler_to_human, METH_VARARGS | METH_KEYWORDS, "Convert to human syntax." },
    { "version", py_compiler_version, METH_NOARGS, "Return the engine version string." },
    { NULL, NULL, 0, NULL }
};

static PyTypeObject PyCompilerType = {
    PyVarObject_HEAD_INIT(NULL, 0)
    .tp_name = "kaze_py.Compiler",
    .tp_basicsize = sizeof(PyCompiler),
    .tp_dealloc = py_compiler_dealloc,
    .tp_flags = Py_TPFLAGS_DEFAULT,
    .tp_doc = "Stateful Kaze compiler handle.",
    .tp_methods = py_compiler_methods,
    .tp_new = py_compiler_new,
};

/* ── VM handle with Python CapHost delegation ────────────────────────── */

typedef struct {
    PyObject_HEAD
    kz_vm_t *vm;
    PyObject *authorise;
    PyObject *dispatch;
    PyObject *deadline;
    char **grants;
    Py_ssize_t ngranted;
    int enforce_grants;
} PyVm;

static int py_vm_has_need(PyVm *self, const char *family)
{
    size_t i, n;
    if (self->vm == NULL || family == NULL) return 0;
    n = kz_vm_needs_count(self->vm);
    for (i = 0; i < n; i++) {
        const char *need = kz_vm_need(self->vm, i);
        if (need != NULL && strcmp(need, family) == 0) return 1;
    }
    return 0;
}

static int py_vm_has_grant(PyVm *self, const char *family)
{
    Py_ssize_t i;
    if (!self->enforce_grants) return 1;
    for (i = 0; i < self->ngranted; i++) {
        if (strcmp(self->grants[i], family) == 0) return 1;
    }
    return 0;
}

/* Host -> Kaze direction: the program's declared needs and the host's grants
 * bound the capability envelope before any Python callback sees the call. */
static int py_bridge_check_envelope(PyVm *self, const char *family,
                                    char *out_err, size_t err_cap)
{
    if (!py_vm_has_need(self, family)) {
        snprintf(out_err, err_cap,
                 "E_CAP_UNDECLARED: capability '%s' is not declared by the program's needs: line",
                 family != NULL ? family : "");
        return 0;
    }
    if (!py_vm_has_grant(self, family)) {
        snprintf(out_err, err_cap,
                 "E_CAP_DENIED: capability '%s' is not granted by the host",
                 family != NULL ? family : "");
        return 0;
    }
    return 1;
}

static int py_host_authorise(void *ctx, const char *family, const char *verb,
                             const char *args_json, char *out_err, size_t err_cap)
{
    PyVm *self = (PyVm *)ctx;
    PyObject *res;
    int truth;
    if (self == NULL) return 0;
    if (!py_bridge_check_envelope(self, family, out_err, err_cap)) return 0;
    if (self->authorise == NULL) return 1;
    res = PyObject_CallFunction(self->authorise, "sss",
                                family != NULL ? family : "",
                                verb != NULL ? verb : "",
                                args_json != NULL ? args_json : "[]");
    if (res == NULL) {
        py_take_exception(out_err, err_cap, "E_CAP_DENIED");
        return 0;
    }
    if (PyUnicode_Check(res)) {
        const char *u = PyUnicode_AsUTF8(res);
        if (u != NULL && strncmp(u, "E_", 2) == 0) {
            snprintf(out_err, err_cap, "%s", u);
            Py_DECREF(res);
            return 0;
        }
    }
    truth = PyObject_IsTrue(res);
    Py_DECREF(res);
    if (truth < 0) {
        py_take_exception(out_err, err_cap, "E_CAP_DENIED");
        return 0;
    }
    if (!truth) {
        snprintf(out_err, err_cap,
                 "E_CAP_DENIED: host authorise refused %s.%s",
                 family != NULL ? family : "?", verb != NULL ? verb : "?");
        return 0;
    }
    return 1;
}

static kz_cap_status_t py_host_dispatch(void *ctx, const char *family, const char *verb,
                                        const char *args_json, char *out_json,
                                        size_t out_cap, size_t *out_len,
                                        char *out_err, size_t err_cap)
{
    PyVm *self = (PyVm *)ctx;
    PyObject *res;
    char *encoded;
    size_t n = 0;
    if (self == NULL) return KZ_CAP_FAILED;
    if (!py_bridge_check_envelope(self, family, out_err, err_cap)) return KZ_CAP_FAILED;
    if (self->dispatch == NULL) {
        snprintf(out_err, err_cap,
                 "E_CAP_MISSING: no Python cap_dispatch callback for %s.%s",
                 family != NULL ? family : "?", verb != NULL ? verb : "?");
        return KZ_CAP_FAILED;
    }
    res = PyObject_CallFunction(self->dispatch, "sss",
                                family != NULL ? family : "",
                                verb != NULL ? verb : "",
                                args_json != NULL ? args_json : "[]");
    if (res == NULL) {
        py_take_exception(out_err, err_cap, "E_KAZE_HOST");
        return KZ_CAP_FAILED;
    }
    if (res == g_async_marker) {
        Py_DECREF(res);
        return KZ_CAP_ASYNC;
    }
    encoded = py_json_encode(res);
    Py_DECREF(res);
    if (encoded == NULL) {
        py_take_exception(out_err, err_cap, "E_KAZE_HOST");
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

static int py_host_deadline(void *ctx)
{
    PyVm *self = (PyVm *)ctx;
    PyObject *res;
    int truth;
    if (self == NULL || self->deadline == NULL) return 0;
    res = PyObject_CallObject(self->deadline, NULL);
    if (res == NULL) {
        PyErr_Clear();
        return 1;
    }
    truth = PyObject_IsTrue(res);
    Py_DECREF(res);
    if (truth < 0) {
        PyErr_Clear();
        return 1;
    }
    return truth;
}

static void py_vm_clear_host(PyVm *self)
{
    Py_ssize_t i;
    Py_CLEAR(self->authorise);
    Py_CLEAR(self->dispatch);
    Py_CLEAR(self->deadline);
    if (self->grants != NULL) {
        for (i = 0; i < self->ngranted; i++) free(self->grants[i]);
        free(self->grants);
        self->grants = NULL;
    }
    self->ngranted = 0;
    self->enforce_grants = 0;
    if (self->vm != NULL) kz_vm_set_host(self->vm, NULL);
}

static void py_vm_dealloc(PyObject *self)
{
    PyVm *vm = (PyVm *)self;
    py_vm_clear_host(vm);
    if (vm->vm != NULL) {
        kz_vm_destroy(vm->vm);
        vm->vm = NULL;
    }
    Py_TYPE(self)->tp_free(self);
}

/* Look up a callable on a host object (attribute) or dict (key).  Returns a
 * new reference, or NULL with no exception set when it is absent. */
static PyObject *py_host_callable(PyObject *host, const char *name)
{
    PyObject *attr = NULL;
    if (host == NULL || host == Py_None) return NULL;
    if (PyDict_Check(host)) {
        attr = PyDict_GetItemString(host, name);
        if (attr == NULL) return NULL;
        Py_INCREF(attr);
    } else {
        if (!PyObject_HasAttrString(host, name)) return NULL;
        attr = PyObject_GetAttrString(host, name);
        if (attr == NULL) return NULL;
    }
    if (!PyCallable_Check(attr)) {
        Py_DECREF(attr);
        PyErr_Format(PyExc_TypeError, "host.%s is not callable", name);
        return NULL;
    }
    return attr;
}

static PyObject *py_host_attr(PyObject *host, const char *name)
{
    if (host == NULL || host == Py_None) return NULL;
    if (PyDict_Check(host)) {
        PyObject *v = PyDict_GetItemString(host, name);
        if (v == NULL) return NULL;
        Py_INCREF(v);
        return v;
    }
    if (!PyObject_HasAttrString(host, name)) return NULL;
    return PyObject_GetAttrString(host, name);
}

static int py_vm_install_host(PyVm *self, PyObject *host, PyObject *grants)
{
    PyObject *auth = NULL, *disp = NULL, *dead = NULL;
    PyObject *grants_obj = NULL;
    char **list = NULL;
    Py_ssize_t n = 0, i;
    kz_host_cbs_t cbs;

    if (host == NULL || host == Py_None) {
        py_vm_clear_host(self);
        return 0;
    }
    auth = py_host_callable(host, "authorise");
    if (auth == NULL && PyErr_Occurred()) return -1;
    disp = py_host_callable(host, "cap_dispatch");
    if (disp == NULL && PyErr_Occurred()) { Py_XDECREF(auth); return -1; }
    if (disp == NULL) {
        disp = py_host_callable(host, "dispatch");
        if (disp == NULL && PyErr_Occurred()) { Py_XDECREF(auth); return -1; }
    }
    dead = py_host_callable(host, "poll_deadline");
    if (dead == NULL && PyErr_Occurred()) { Py_XDECREF(auth); Py_XDECREF(disp); return -1; }

    if (grants != NULL && grants != Py_None) {
        grants_obj = grants;
        Py_INCREF(grants_obj);
    } else {
        grants_obj = py_host_attr(host, "grants");
        if (grants_obj == NULL && PyErr_Occurred()) {
            Py_XDECREF(auth); Py_XDECREF(disp); Py_XDECREF(dead);
            return -1;
        }
    }
    if (grants_obj != NULL && grants_obj != Py_None) {
        PyObject *seq = PySequence_Fast(grants_obj, "grants must be a sequence of capability names");
        if (seq == NULL) {
            Py_XDECREF(auth); Py_XDECREF(disp); Py_XDECREF(dead); Py_XDECREF(grants_obj);
            return -1;
        }
        n = PySequence_Fast_GET_SIZE(seq);
        list = (char **)calloc((size_t)(n > 0 ? n : 1), sizeof(char *));
        if (list == NULL) {
            Py_DECREF(seq);
            Py_XDECREF(auth); Py_XDECREF(disp); Py_XDECREF(dead); Py_XDECREF(grants_obj);
            PyErr_NoMemory();
            return -1;
        }
        for (i = 0; i < n; i++) {
            PyObject *item = PySequence_Fast_GET_ITEM(seq, i);
            const char *u;
            if (!PyUnicode_Check(item)) {
                Py_DECREF(seq);
                goto grants_fail;
            }
            u = PyUnicode_AsUTF8(item);
            if (u == NULL) {
                Py_DECREF(seq);
                goto grants_fail;
            }
            list[i] = kz_dup(u);
            if (list[i] == NULL) {
                Py_DECREF(seq);
                PyErr_NoMemory();
                goto grants_fail;
            }
        }
        Py_DECREF(seq);
        goto grants_done;
grants_fail:
        {
            Py_ssize_t k;
            for (k = 0; k < i; k++) free(list[k]);
            free(list);
            list = NULL;
            n = 0;
            Py_XDECREF(auth); Py_XDECREF(disp); Py_XDECREF(dead); Py_XDECREF(grants_obj);
            if (PyErr_Occurred() == NULL) {
                PyErr_SetString(PyExc_TypeError, "grants items must be capability names (strings)");
            }
            return -1;
        }
grants_done:
        ;
    }
    Py_XDECREF(grants_obj);

    py_vm_clear_host(self);
    self->authorise = auth;
    self->dispatch = disp;
    self->deadline = dead;
    self->grants = list;
    self->ngranted = n;
    /* A supplied grants container, even an empty one, is an explicit host
     * envelope and is enforced. */
    self->enforce_grants = (list != NULL || (grants != NULL && grants != Py_None)) ? 1 : 0;

    memset(&cbs, 0, sizeof cbs);
    cbs.ctx = self;
    cbs.authorise = py_host_authorise;
    cbs.cap_dispatch = py_host_dispatch;
    if (dead != NULL) cbs.poll_deadline = py_host_deadline;
    kz_vm_set_host(self->vm, &cbs);
    return 0;
}

static PyObject *py_hex_decode(const char *hex, size_t len)
{
    PyObject *out;
    char *buf;
    size_t i;
    if ((len % 2u) != 0u) {
        PyErr_SetString(PyExc_ValueError, "hex bytecode has an odd length");
        return NULL;
    }
    out = PyBytes_FromStringAndSize(NULL, (Py_ssize_t)(len / 2u));
    if (out == NULL) return NULL;
    buf = PyBytes_AS_STRING(out);
    for (i = 0; i < len / 2u; i++) {
        int hi, lo;
        char a = hex[i * 2u], b = hex[i * 2u + 1u];
        hi = (a >= '0' && a <= '9') ? a - '0' : (a >= 'a' && a <= 'f') ? a - 'a' + 10 : (a >= 'A' && a <= 'F') ? a - 'A' + 10 : -1;
        lo = (b >= '0' && b <= '9') ? b - '0' : (b >= 'a' && b <= 'f') ? b - 'a' + 10 : (b >= 'A' && b <= 'F') ? b - 'A' + 10 : -1;
        if (hi < 0 || lo < 0) {
            Py_DECREF(out);
            PyErr_SetString(PyExc_ValueError, "hex bytecode has a non-hex character");
            return NULL;
        }
        buf[i] = (char)((hi << 4) | lo);
    }
    return out;
}

static int py_vm_init(PyObject *self, PyObject *args, PyObject *kwds)
{
    static char *kwlist[] = { "bytecode", "arena_bytes", "fuel_limit", NULL };
    PyVm *vm = (PyVm *)self;
    PyObject *src = NULL;
    unsigned long long arena_bytes = 0, fuel_limit = 0;
    if (!PyArg_ParseTupleAndKeywords(args, kwds, "O|KK", kwlist, &src, &arena_bytes, &fuel_limit)) {
        return -1;
    }
    if (vm->vm != NULL) {
        PyErr_SetString(PyExc_RuntimeError, "VM is already initialised");
        return -1;
    }
    if (PyUnicode_Check(src)) {
        const char *u = PyUnicode_AsUTF8(src);
        PyObject *hexbytes;
        if (u == NULL) return -1;
        hexbytes = py_hex_decode(u, strlen(u));
        if (hexbytes == NULL) return -1;
        vm->vm = kz_vm_create((const unsigned char *)PyBytes_AS_STRING(hexbytes),
                              (size_t)PyBytes_GET_SIZE(hexbytes),
                              (size_t)arena_bytes, (uint64_t)fuel_limit);
        Py_DECREF(hexbytes);
    } else if (PyBytes_Check(src)) {
        vm->vm = kz_vm_create((const unsigned char *)PyBytes_AS_STRING(src),
                              (size_t)PyBytes_GET_SIZE(src),
                              (size_t)arena_bytes, (uint64_t)fuel_limit);
    } else {
        Py_buffer view;
        if (PyObject_GetBuffer(src, &view, PyBUF_SIMPLE) != 0) {
            PyErr_SetString(PyExc_TypeError, "bytecode must be bytes, a buffer, or a hex string");
            return -1;
        }
        vm->vm = kz_vm_create((const unsigned char *)view.buf, (size_t)view.len,
                              (size_t)arena_bytes, (uint64_t)fuel_limit);
        PyBuffer_Release(&view);
    }
    if (vm->vm == NULL) {
        PyErr_Format(PyExc_RuntimeError, "kz_vm_create failed: %s", kz_vm_last_error());
        return -1;
    }
    return 0;
}

static PyObject *py_vm_set_host(PyObject *self, PyObject *args, PyObject *kwds)
{
    static char *kwlist[] = { "host", "grants", NULL };
    PyObject *host = Py_None;
    PyObject *grants = Py_None;
    if (!PyArg_ParseTupleAndKeywords(args, kwds, "O|O", kwlist, &host, &grants)) return NULL;
    if (py_vm_install_host((PyVm *)self, host, grants) != 0) return NULL;
    Py_RETURN_TRUE;
}

static PyObject *py_vm_start(PyObject *self, PyObject *args, PyObject *kwds)
{
    static char *kwlist[] = { "item", "args", NULL };
    PyVm *vm = (PyVm *)self;
    PyObject *item = NULL;
    PyObject *pyargs = Py_None;
    size_t idx = 0;
    char *args_json = NULL;
    int started;
    if (!PyArg_ParseTupleAndKeywords(args, kwds, "O|O", kwlist, &item, &pyargs)) return NULL;
    if (PyLong_Check(item)) {
        long v = PyLong_AsLong(item);
        if (v < 0 && PyErr_Occurred()) return NULL;
        idx = (size_t)v;
    } else if (PyUnicode_Check(item)) {
        const char *name = PyUnicode_AsUTF8(item);
        size_t i, n;
        int found = 0;
        if (name == NULL) return NULL;
        n = kz_vm_item_count(vm->vm);
        for (i = 0; i < n; i++) {
            const char *nm = kz_vm_item_name(vm->vm, i);
            if (nm != NULL && strcmp(nm, name) == 0) { idx = i; found = 1; break; }
        }
        if (!found) {
            PyErr_Format(PyExc_ValueError, "no such routine '%s'", name);
            return NULL;
        }
    } else {
        PyErr_SetString(PyExc_TypeError, "item must be an index or a name");
        return NULL;
    }
    if (pyargs != Py_None) {
        if (PyUnicode_Check(pyargs)) {
            const char *u = PyUnicode_AsUTF8(pyargs);
            if (u == NULL) return NULL;
            args_json = kz_dup(u);
            if (args_json == NULL) return PyErr_NoMemory();
        } else {
            args_json = py_json_encode(pyargs);
            if (args_json == NULL) return NULL;
        }
    }
    started = kz_vm_start(vm->vm, idx, args_json);
    free(args_json);
    return PyBool_FromLong(started ? 1 : 0);
}

static PyObject *py_vm_step(PyObject *self, PyObject *args, PyObject *kwds)
{
    static char *kwlist[] = { "max_steps", NULL };
    unsigned long long steps = 256;
    const char *f = NULL, *v = NULL, *a = NULL;
    kz_slice_status_t st;
    if (!PyArg_ParseTupleAndKeywords(args, kwds, "|K", kwlist, &steps)) return NULL;
    st = kz_vm_step_slice(((PyVm *)self)->vm, (size_t)steps, &f, &v, &a);
    return PyLong_FromLong((long)st);
}

static PyObject *py_vm_pending(PyObject *self, PyObject *ignored)
{
    const char *f, *v, *a;
    PyObject *d;
    (void)ignored;
    f = kz_vm_pending_family(((PyVm *)self)->vm);
    v = kz_vm_pending_verb(((PyVm *)self)->vm);
    a = kz_vm_pending_args_json(((PyVm *)self)->vm);
    if ((f == NULL || f[0] == 0) && (v == NULL || v[0] == 0)) Py_RETURN_NONE;
    d = PyDict_New();
    if (d == NULL) return NULL;
    {
        PyObject *val;
        val = PyUnicode_FromString(f != NULL ? f : "");
        if (val == NULL || PyDict_SetItemString(d, "family", val) != 0) { Py_XDECREF(val); Py_DECREF(d); return NULL; }
        Py_DECREF(val);
        val = PyUnicode_FromString(v != NULL ? v : "");
        if (val == NULL || PyDict_SetItemString(d, "verb", val) != 0) { Py_XDECREF(val); Py_DECREF(d); return NULL; }
        Py_DECREF(val);
        val = PyUnicode_FromString(a != NULL ? a : "[]");
        if (val == NULL || PyDict_SetItemString(d, "args_json", val) != 0) { Py_XDECREF(val); Py_DECREF(d); return NULL; }
        Py_DECREF(val);
        val = PyLong_FromUnsignedLong((unsigned long)kz_vm_pending_line(((PyVm *)self)->vm));
        if (val == NULL || PyDict_SetItemString(d, "line", val) != 0) { Py_XDECREF(val); Py_DECREF(d); return NULL; }
        Py_DECREF(val);
    }
    return d;
}

static PyObject *py_vm_supply(PyObject *self, PyObject *args, PyObject *kwds)
{
    static char *kwlist[] = { "result", "error", NULL };
    PyObject *result = Py_None;
    PyObject *error = Py_None;
    char *json = NULL;
    char *err = NULL;
    bool ok;
    if (!PyArg_ParseTupleAndKeywords(args, kwds, "|OO", kwlist, &result, &error)) return NULL;
    if (error != Py_None) {
        const char *u = PyUnicode_AsUTF8(error);
        if (u == NULL) return NULL;
        err = kz_dup(u);
        if (err == NULL) return PyErr_NoMemory();
    } else if (result == Py_None) {
        json = kz_dup("null");
        if (json == NULL) return PyErr_NoMemory();
    } else {
        json = py_json_encode(result);
        if (json == NULL) return NULL;
    }
    ok = kz_vm_supply_cap_result(((PyVm *)self)->vm, json, err);
    free(json);
    free(err);
    return PyBool_FromLong(ok ? 1 : 0);
}

/* The outcome dict: ok, text, value, json, error_code, error_message,
 * error_line, fuel_used, instructions. */
static PyObject *py_vm_outcome(PyObject *self, PyObject *ignored)
{
    PyVm *vm = (PyVm *)self;
    kz_embed_result_t r;
    PyObject *d;
    PyObject *val;
    (void)ignored;
    r = kz_vm_finish(vm->vm);
    d = PyDict_New();
    if (d == NULL) return NULL;

    val = PyBool_FromLong(r.ok ? 1 : 0);
    if (val == NULL || PyDict_SetItemString(d, "ok", val) != 0) { Py_XDECREF(val); Py_DECREF(d); return NULL; }
    Py_DECREF(val);

    val = py_str_from(r.text, r.len);
    if (val == NULL || PyDict_SetItemString(d, "text", val) != 0) { Py_XDECREF(val); Py_DECREF(d); return NULL; }
    Py_DECREF(val);

    if (r.ok) {
        const char *vj = kz_vm_value_json(vm->vm);
        PyObject *parsed;
        val = PyUnicode_FromString(vj != NULL ? vj : "null");
        if (val == NULL || PyDict_SetItemString(d, "json", val) != 0) { Py_XDECREF(val); Py_DECREF(d); return NULL; }
        Py_DECREF(val);
        parsed = py_json_decode(vj != NULL ? vj : "null");
        if (parsed == NULL) { PyErr_Clear(); parsed = Py_None; Py_INCREF(parsed); }
        if (PyDict_SetItemString(d, "value", parsed) != 0) { Py_DECREF(parsed); Py_DECREF(d); return NULL; }
        Py_DECREF(parsed);
        val = Py_None;
        Py_INCREF(val);
        if (PyDict_SetItemString(d, "error_code", val) != 0) { Py_DECREF(val); Py_DECREF(d); return NULL; }
        Py_DECREF(val);
        val = PyLong_FromLong(0);
        if (val == NULL || PyDict_SetItemString(d, "error_line", val) != 0) { Py_XDECREF(val); Py_DECREF(d); return NULL; }
        Py_DECREF(val);
    } else {
        val = Py_None;
        Py_INCREF(val);
        if (PyDict_SetItemString(d, "value", val) != 0) { Py_DECREF(val); Py_DECREF(d); return NULL; }
        Py_DECREF(val);
        val = PyUnicode_FromString("null");
        if (val == NULL || PyDict_SetItemString(d, "json", val) != 0) { Py_XDECREF(val); Py_DECREF(d); return NULL; }
        Py_DECREF(val);
        val = PyUnicode_FromString(r.err_code != NULL && r.err_code[0] ? r.err_code : "E_KAZE_TRAP");
        if (val == NULL || PyDict_SetItemString(d, "error_code", val) != 0) { Py_XDECREF(val); Py_DECREF(d); return NULL; }
        Py_DECREF(val);
        val = PyLong_FromLong((long)r.err_line);
        if (val == NULL || PyDict_SetItemString(d, "error_line", val) != 0) { Py_XDECREF(val); Py_DECREF(d); return NULL; }
        Py_DECREF(val);
    }
    val = py_str_from(r.ok ? "" : r.text, r.ok ? 0 : r.len);
    if (val == NULL || PyDict_SetItemString(d, "error_message", val) != 0) { Py_XDECREF(val); Py_DECREF(d); return NULL; }
    Py_DECREF(val);
    val = PyLong_FromUnsignedLongLong((unsigned long long)kz_vm_fuel_used(vm->vm));
    if (val == NULL || PyDict_SetItemString(d, "fuel_used", val) != 0) { Py_XDECREF(val); Py_DECREF(d); return NULL; }
    Py_DECREF(val);
    val = PyLong_FromUnsignedLongLong((unsigned long long)kz_vm_instructions(vm->vm));
    if (val == NULL || PyDict_SetItemString(d, "instructions", val) != 0) { Py_XDECREF(val); Py_DECREF(d); return NULL; }
    Py_DECREF(val);
    return d;
}

static PyObject *py_vm_get_needs(PyObject *self, void *closure)
{
    size_t i, n;
    PyObject *list;
    (void)closure;
    n = kz_vm_needs_count(((PyVm *)self)->vm);
    list = PyList_New((Py_ssize_t)n);
    if (list == NULL) return NULL;
    for (i = 0; i < n; i++) {
        PyObject *s = PyUnicode_FromString(kz_vm_need(((PyVm *)self)->vm, i));
        if (s == NULL) { Py_DECREF(list); return NULL; }
        PyList_SET_ITEM(list, (Py_ssize_t)i, s);
    }
    return list;
}

static PyObject *py_vm_get_items(PyObject *self, void *closure)
{
    PyVm *vm = (PyVm *)self;
    size_t i, n;
    PyObject *list;
    (void)closure;
    n = kz_vm_item_count(vm->vm);
    list = PyList_New((Py_ssize_t)n);
    if (list == NULL) return NULL;
    for (i = 0; i < n; i++) {
        PyObject *d = PyDict_New();
        PyObject *v;
        PyObject *params;
        size_t p, np;
        if (d == NULL) { Py_DECREF(list); return NULL; }
        v = PyUnicode_FromString(kz_vm_item_name(vm->vm, i));
        if (v == NULL || PyDict_SetItemString(d, "name", v) != 0) { Py_XDECREF(v); Py_DECREF(d); Py_DECREF(list); return NULL; }
        Py_DECREF(v);
        v = PyUnicode_FromString(kz_vm_item_tag(vm->vm, i));
        if (v == NULL || PyDict_SetItemString(d, "tag", v) != 0) { Py_XDECREF(v); Py_DECREF(d); Py_DECREF(list); return NULL; }
        Py_DECREF(v);
        np = kz_vm_item_param_count(vm->vm, i);
        params = PyList_New((Py_ssize_t)np);
        if (params == NULL) { Py_DECREF(d); Py_DECREF(list); return NULL; }
        for (p = 0; p < np; p++) {
            PyObject *s = PyUnicode_FromString(kz_vm_item_param_name(vm->vm, i, p));
            if (s == NULL) { Py_DECREF(params); Py_DECREF(d); Py_DECREF(list); return NULL; }
            PyList_SET_ITEM(params, (Py_ssize_t)p, s);
        }
        if (PyDict_SetItemString(d, "params", params) != 0) { Py_DECREF(params); Py_DECREF(d); Py_DECREF(list); return NULL; }
        Py_DECREF(params);
        v = PyFloat_FromDouble(kz_vm_item_period_ms(vm->vm, i));
        if (v == NULL || PyDict_SetItemString(d, "period_ms", v) != 0) { Py_XDECREF(v); Py_DECREF(d); Py_DECREF(list); return NULL; }
        Py_DECREF(v);
        v = PyLong_FromUnsignedLong((unsigned long)kz_vm_item_line(vm->vm, i));
        if (v == NULL || PyDict_SetItemString(d, "line", v) != 0) { Py_XDECREF(v); Py_DECREF(d); Py_DECREF(list); return NULL; }
        Py_DECREF(v);
        PyList_SET_ITEM(list, (Py_ssize_t)i, d);
    }
    return list;
}

static PyObject *py_vm_get_fuel(PyObject *self, void *closure)
{
    (void)closure;
    return PyLong_FromUnsignedLongLong((unsigned long long)kz_vm_fuel_used(((PyVm *)self)->vm));
}

static PyObject *py_vm_get_instr(PyObject *self, void *closure)
{
    (void)closure;
    return PyLong_FromUnsignedLongLong((unsigned long long)kz_vm_instructions(((PyVm *)self)->vm));
}

static PyObject *py_vm_get_error_code(PyObject *self, void *closure)
{
    (void)closure;
    return PyUnicode_FromString(kz_vm_error_code(((PyVm *)self)->vm));
}

static PyObject *py_vm_get_error_message(PyObject *self, void *closure)
{
    (void)closure;
    return PyUnicode_FromString(kz_vm_error_message(((PyVm *)self)->vm));
}

static PyObject *py_vm_get_error_line(PyObject *self, void *closure)
{
    (void)closure;
    return PyLong_FromLong((long)kz_vm_error_line(((PyVm *)self)->vm));
}

static PyObject *py_vm_get_value_json(PyObject *self, void *closure)
{
    (void)closure;
    return PyUnicode_FromString(kz_vm_value_json(((PyVm *)self)->vm));
}

static PyGetSetDef py_vm_getset[] = {
    { "needs", py_vm_get_needs, NULL, "Declared needs: capability envelope.", NULL },
    { "items", py_vm_get_items, NULL, "Routine descriptors in the module.", NULL },
    { "fuel_used", py_vm_get_fuel, NULL, "Fuel consumed so far.", NULL },
    { "instructions", py_vm_get_instr, NULL, "Instructions executed so far.", NULL },
    { "error_code", py_vm_get_error_code, NULL, "Last VM error code.", NULL },
    { "error_message", py_vm_get_error_message, NULL, "Last VM error message.", NULL },
    { "error_line", py_vm_get_error_line, NULL, "Last VM error line.", NULL },
    { "value_json", py_vm_get_value_json, NULL, "Final value encoded as JSON.", NULL },
    { NULL, NULL, NULL, NULL, NULL }
};

static PyMethodDef py_vm_methods[] = {
    { "set_host", (PyCFunction)(void (*)(void))py_vm_set_host, METH_VARARGS | METH_KEYWORDS, "Install a Python CapHost object and optional grants." },
    { "start", (PyCFunction)(void (*)(void))py_vm_start, METH_VARARGS | METH_KEYWORDS, "Start a routine by index or name." },
    { "step", (PyCFunction)(void (*)(void))py_vm_step, METH_VARARGS | METH_KEYWORDS, "Step a slice and return the slice status." },
    { "pending", py_vm_pending, METH_NOARGS, "The capability request the VM is paused on, or None." },
    { "supply", (PyCFunction)(void (*)(void))py_vm_supply, METH_VARARGS | METH_KEYWORDS, "Supply the result or error for a paused capability." },
    { "finish", py_vm_outcome, METH_NOARGS, "Return the outcome dict for the finished VM." },
    { NULL, NULL, 0, NULL }
};

static PyTypeObject PyVmType = {
    PyVarObject_HEAD_INIT(NULL, 0)
    .tp_name = "kaze_py.VM",
    .tp_basicsize = sizeof(PyVm),
    .tp_dealloc = py_vm_dealloc,
    .tp_flags = Py_TPFLAGS_DEFAULT,
    .tp_doc = "Resumable fuel-metered Kaze bytecode VM.",
    .tp_methods = py_vm_methods,
    .tp_getset = py_vm_getset,
    .tp_init = py_vm_init,
    .tp_new = PyType_GenericNew,
};

/* ── module-level convenience functions ──────────────────────────────── */

static PyObject *py_mod_check(PyObject *self, PyObject *args, PyObject *kwds)
{
    static char *kwlist[] = { "source", NULL };
    const char *src = NULL;
    Py_ssize_t len = 0;
    kz_compiler_t *c;
    kz_embed_result_t r;
    PyObject *out;
    (void)self;
    if (!PyArg_ParseTupleAndKeywords(args, kwds, "s#", kwlist, &src, &len)) return NULL;
    c = kz_embed_compiler_new(0);
    if (c == NULL) return PyErr_NoMemory();
    r = kz_embed_check(c, src, (size_t)len);
    out = py_result_dict(r, "E_KAZE_CHECK");
    kz_embed_compiler_free(c);
    return out;
}

static PyObject *py_mod_compile(PyObject *self, PyObject *args, PyObject *kwds)
{
    static char *kwlist[] = { "source", NULL };
    const char *src = NULL;
    Py_ssize_t len = 0;
    kz_compiler_t *c;
    kz_embed_result_t r;
    PyObject *out;
    (void)self;
    if (!PyArg_ParseTupleAndKeywords(args, kwds, "s#", kwlist, &src, &len)) return NULL;
    c = kz_embed_compiler_new(0);
    if (c == NULL) return PyErr_NoMemory();
    r = kz_embed_compile(c, src, (size_t)len);
    out = py_result_dict(r, "E_KAZE_COMPILE");
    kz_embed_compiler_free(c);
    return out;
}

static PyObject *py_mod_version(PyObject *self, PyObject *ignored)
{
    kz_compiler_t *c;
    kz_embed_result_t r;
    PyObject *out;
    (void)self;
    (void)ignored;
    c = kz_embed_compiler_new(0);
    if (c == NULL) return PyErr_NoMemory();
    r = kz_embed_version(c);
    out = py_result_dict(r, "E_KAZE_VERSION");
    kz_embed_compiler_free(c);
    return out;
}

static PyObject *py_mod_compile_bytes(PyObject *self, PyObject *args, PyObject *kwds)
{
    static char *kwlist[] = { "source", NULL };
    const char *src = NULL;
    Py_ssize_t len = 0;
    kz_compiler_t *c;
    kz_embed_result_t r;
    PyObject *out;
    (void)self;
    if (!PyArg_ParseTupleAndKeywords(args, kwds, "s#", kwlist, &src, &len)) return NULL;
    c = kz_embed_compiler_new(0);
    if (c == NULL) return PyErr_NoMemory();
    r = kz_embed_compile(c, src, (size_t)len);
    if (!r.ok) {
        PyObject *msg = py_str_from(r.text, r.len);
        PyObject *code = PyUnicode_FromString(r.err_code != NULL ? r.err_code : "E_KAZE_COMPILE");
        kz_embed_compiler_free(c);
        if (msg != NULL && code != NULL && g_kaze_error != NULL) {
            PyObject *exc = PyObject_CallFunctionObjArgs(g_kaze_error, msg, NULL);
            if (exc != NULL) {
                PyObject *line_obj = PyLong_FromLong((long)r.err_line);
                PyObject_SetAttrString(exc, "code", code);
                if (line_obj != NULL) {
                    PyObject_SetAttrString(exc, "line", line_obj);
                    Py_DECREF(line_obj);
                }
                PyErr_SetObject(g_kaze_error, exc);
                Py_DECREF(exc);
                Py_DECREF(code);
                Py_DECREF(msg);
                return NULL;
            }
        }
        Py_XDECREF(code);
        Py_XDECREF(msg);
        PyErr_SetString(PyExc_RuntimeError, "Kaze compile failed");
        return NULL;
    }
    out = py_hex_decode(r.text != NULL ? r.text : "", r.len);
    kz_embed_compiler_free(c);
    return out;
}

static PyObject *py_pending_dict(PyVm *vm)
{
    PyObject *d = PyDict_New();
    PyObject *v;
    if (d == NULL) return NULL;
    v = PyUnicode_FromString(kz_vm_pending_family(vm->vm));
    if (v == NULL || PyDict_SetItemString(d, "family", v) != 0) { Py_XDECREF(v); Py_DECREF(d); return NULL; }
    Py_DECREF(v);
    v = PyUnicode_FromString(kz_vm_pending_verb(vm->vm));
    if (v == NULL || PyDict_SetItemString(d, "verb", v) != 0) { Py_XDECREF(v); Py_DECREF(d); return NULL; }
    Py_DECREF(v);
    v = PyUnicode_FromString(kz_vm_pending_args_json(vm->vm));
    if (v == NULL || PyDict_SetItemString(d, "args_json", v) != 0) { Py_XDECREF(v); Py_DECREF(d); return NULL; }
    Py_DECREF(v);
    return d;
}

/* Compile and run one routine synchronously with an optional Python host.
 * Returns the VM outcome dict; when a host defers (ASYNC) the dict carries
 * error_code E_KAZE_ASYNC plus the pending request, and the caller can use
 * the VM class to resume. */
static PyObject *py_mod_run(PyObject *self, PyObject *args, PyObject *kwds)
{
    static char *kwlist[] = { "source", "item", "args", "fuel_limit", "arena_bytes",
                              "host", "grants", "compiler_arena", NULL };
    const char *src = NULL;
    const char *item_name = "main";
    PyObject *pyargs = Py_None;
    unsigned long long fuel_limit = 0, arena_bytes = 0, compiler_arena = 0;
    PyObject *host = Py_None;
    PyObject *grants = Py_None;
    kz_compiler_t *c = NULL;
    kz_embed_result_t cr;
    PyObject *hexbytes = NULL;
    PyObject *vmobj = NULL;
    PyObject *out = NULL;
    PyVm *vm;
    char *args_json = NULL;
    size_t idx = 0, i, n;
    int found = 0;
    kz_slice_status_t st = KZ_SLICE_DONE;
    int guard;
    (void)self;
    if (!PyArg_ParseTupleAndKeywords(args, kwds, "s|sOKKOOK", kwlist, &src, &item_name,
                                     &pyargs, &fuel_limit, &arena_bytes, &host, &grants,
                                     &compiler_arena)) {
        return NULL;
    }
    c = kz_embed_compiler_new((size_t)compiler_arena);
    if (c == NULL) return PyErr_NoMemory();
    cr = kz_embed_compile(c, src, strlen(src));
    if (!cr.ok) {
        out = PyDict_New();
        if (out != NULL) {
            PyObject *v = PyBool_FromLong(0);
            if (v == NULL || PyDict_SetItemString(out, "ok", v) != 0) { Py_XDECREF(v); Py_CLEAR(out); }
            Py_XDECREF(v);
        }
        if (out != NULL) {
            PyObject *v = py_str_from(cr.text, cr.len);
            if (v == NULL || PyDict_SetItemString(out, "error_message", v) != 0) { Py_XDECREF(v); Py_CLEAR(out); }
            Py_XDECREF(v);
        }
        if (out != NULL) {
            PyObject *v = PyUnicode_FromString(cr.err_code != NULL ? cr.err_code : "E_KAZE_COMPILE");
            if (v == NULL || PyDict_SetItemString(out, "error_code", v) != 0) { Py_XDECREF(v); Py_CLEAR(out); }
            Py_XDECREF(v);
        }
        if (out != NULL) {
            PyObject *v = PyLong_FromLong((long)cr.err_line);
            if (v == NULL || PyDict_SetItemString(out, "error_line", v) != 0) { Py_XDECREF(v); Py_CLEAR(out); }
            Py_XDECREF(v);
        }
        kz_embed_compiler_free(c);
        return out;
    }
    hexbytes = py_hex_decode(cr.text != NULL ? cr.text : "", cr.len);
    kz_embed_compiler_free(c);
    if (hexbytes == NULL) return NULL;
    n = (size_t)PyBytes_GET_SIZE(hexbytes);
    vmobj = PyVmType.tp_alloc(&PyVmType, 0);
    if (vmobj != NULL) {
        vm = (PyVm *)vmobj;
        vm->vm = kz_vm_create((const unsigned char *)PyBytes_AS_STRING(hexbytes), n,
                              (size_t)arena_bytes, (uint64_t)fuel_limit);
        if (vm->vm == NULL) {
            Py_DECREF(vmobj);
            vmobj = NULL;
            PyErr_Format(PyExc_RuntimeError, "kz_vm_create failed: %s", kz_vm_last_error());
        }
    }
    Py_DECREF(hexbytes);
    if (vmobj == NULL) return NULL;
    vm = (PyVm *)vmobj;
    if (host != Py_None) {
        if (py_vm_install_host(vm, host, grants) != 0) {
            Py_DECREF(vmobj);
            return NULL;
        }
    }
    n = kz_vm_item_count(vm->vm);
    for (i = 0; i < n; i++) {
        const char *nm = kz_vm_item_name(vm->vm, i);
        if (nm != NULL && strcmp(nm, item_name) == 0) { idx = i; found = 1; break; }
    }
    if (!found) {
        out = PyDict_New();
        if (out != NULL) {
            PyObject *v = PyBool_FromLong(0);
            if (v == NULL || PyDict_SetItemString(out, "ok", v) != 0) { Py_XDECREF(v); Py_CLEAR(out); }
            Py_XDECREF(v);
            if (out != NULL) {
                v = PyUnicode_FromString("E_KAZE_ENTRY");
                if (v == NULL || PyDict_SetItemString(out, "error_code", v) != 0) { Py_XDECREF(v); Py_CLEAR(out); }
                Py_XDECREF(v);
            }
            if (out != NULL) {
                v = PyUnicode_FromFormat("no such routine '%s'", item_name);
                if (v == NULL || PyDict_SetItemString(out, "error_message", v) != 0) { Py_XDECREF(v); Py_CLEAR(out); }
                Py_XDECREF(v);
            }
        }
        Py_DECREF(vmobj);
        return out;
    }
    if (pyargs != Py_None) {
        if (PyUnicode_Check(pyargs)) {
            const char *u = PyUnicode_AsUTF8(pyargs);
            if (u == NULL) { Py_DECREF(vmobj); return NULL; }
            args_json = kz_dup(u);
        } else {
            args_json = py_json_encode(pyargs);
        }
        if (args_json == NULL) { Py_DECREF(vmobj); return NULL; }
    }
    if (!kz_vm_start(vm->vm, idx, args_json)) {
        free(args_json);
        out = py_vm_outcome(vmobj, NULL);
        Py_DECREF(vmobj);
        return out;
    }
    free(args_json);
    for (guard = 0; guard < 100000; guard++) {
        const char *f = NULL, *v = NULL, *a = NULL;
        st = kz_vm_step_slice(vm->vm, 4096, &f, &v, &a);
        if (st == KZ_SLICE_DONE || st == KZ_SLICE_ERR || st == KZ_SLICE_CAP_REQ) break;
    }
    if (st == KZ_SLICE_CAP_REQ) {
        out = PyDict_New();
        if (out != NULL) {
            PyObject *v = PyBool_FromLong(0);
            if (v == NULL || PyDict_SetItemString(out, "ok", v) != 0) { Py_XDECREF(v); Py_CLEAR(out); }
            Py_XDECREF(v);
            if (out != NULL) {
                v = PyUnicode_FromString("E_KAZE_ASYNC");
                if (v == NULL || PyDict_SetItemString(out, "error_code", v) != 0) { Py_XDECREF(v); Py_CLEAR(out); }
                Py_XDECREF(v);
            }
            if (out != NULL) {
                v = py_pending_dict(vm);
                if (v == NULL || PyDict_SetItemString(out, "pending", v) != 0) { Py_XDECREF(v); Py_CLEAR(out); }
                Py_XDECREF(v);
            }
        }
        Py_DECREF(vmobj);
        return out;
    }
    out = py_vm_outcome(vmobj, NULL);
    Py_DECREF(vmobj);
    return out;
}

static PyMethodDef kaze_py_methods[] = {
    { "check", (PyCFunction)(void (*)(void))py_mod_check, METH_VARARGS | METH_KEYWORDS, "Check Kaze source; returns a result dict." },
    { "compile", (PyCFunction)(void (*)(void))py_mod_compile, METH_VARARGS | METH_KEYWORDS, "Compile Kaze source to hex bytecode; returns a result dict." },
    { "compile_bytes", (PyCFunction)(void (*)(void))py_mod_compile_bytes, METH_VARARGS | METH_KEYWORDS, "Compile Kaze source to raw bytecode bytes." },
    { "version", py_mod_version, METH_NOARGS, "Return the engine version result dict." },
    { "run", (PyCFunction)(void (*)(void))py_mod_run, METH_VARARGS | METH_KEYWORDS, "Compile and run a routine synchronously with an optional Python host." },
    { NULL, NULL, 0, NULL }
};

static struct PyModuleDef kaze_py_module = {
    PyModuleDef_HEAD_INIT,
    "kaze_py",
    "In-process Kaze compiler and resumable VM with Python CapHost delegation.",
    -1,
    kaze_py_methods,
    NULL, NULL, NULL, NULL
};

PyMODINIT_FUNC PyInit_kaze_py(void)
{
    PyObject *m;
    PyObject *json_mod;

    if (PyType_Ready(&PyCompilerType) < 0) return NULL;
    if (PyType_Ready(&PyVmType) < 0) return NULL;

    json_mod = PyImport_ImportModule("json");
    if (json_mod == NULL) return NULL;
    g_json_dumps = PyObject_GetAttrString(json_mod, "dumps");
    g_json_loads = PyObject_GetAttrString(json_mod, "loads");
    Py_DECREF(json_mod);
    if (g_json_dumps == NULL || g_json_loads == NULL) return NULL;

    g_async_marker = PyObject_CallObject((PyObject *)&PyBaseObject_Type, NULL);
    if (g_async_marker == NULL) return NULL;

    g_kaze_error = PyErr_NewException("kaze_py.KazeError", PyExc_RuntimeError, NULL);
    if (g_kaze_error == NULL) return NULL;

    m = PyModule_Create(&kaze_py_module);
    if (m == NULL) return NULL;
    Py_INCREF(&PyCompilerType);
    if (PyModule_AddObject(m, "Compiler", (PyObject *)&PyCompilerType) != 0) {
        Py_DECREF(&PyCompilerType);
        Py_DECREF(m);
        return NULL;
    }
    Py_INCREF(&PyVmType);
    if (PyModule_AddObject(m, "VM", (PyObject *)&PyVmType) != 0) {
        Py_DECREF(&PyVmType);
        Py_DECREF(m);
        return NULL;
    }
    Py_INCREF(g_async_marker);
    if (PyModule_AddObject(m, "ASYNC", g_async_marker) != 0) {
        Py_DECREF(g_async_marker);
        Py_DECREF(m);
        return NULL;
    }
    Py_INCREF(g_kaze_error);
    if (PyModule_AddObject(m, "KazeError", g_kaze_error) != 0) {
        Py_DECREF(g_kaze_error);
        Py_DECREF(m);
        return NULL;
    }
    if (PyModule_AddIntConstant(m, "SLICE_DONE", (long)KZ_SLICE_DONE) != 0 ||
        PyModule_AddIntConstant(m, "SLICE_YIELD", (long)KZ_SLICE_YIELD) != 0 ||
        PyModule_AddIntConstant(m, "SLICE_CAP_REQ", (long)KZ_SLICE_CAP_REQ) != 0 ||
        PyModule_AddIntConstant(m, "SLICE_ERR", (long)KZ_SLICE_ERR) != 0) {
        Py_DECREF(m);
        return NULL;
    }
    return m;
}
