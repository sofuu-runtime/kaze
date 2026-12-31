/* kaze_ext_xattr.c -- getxattr/setxattr/listxattr. */
#include "kaze_ext_xattr.h"
#include "kaze_ext_abi.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/xattr.h>

static kz_kir_ext_fn g_prev = NULL;

static int xattr_dispatch(const char *name, int64_t nargs, KzKirVal *args, KzKirVal *out)
{
    if (!name || strncmp(name, "xattr_", 6) != 0) {
        if (g_prev) return g_prev(name, nargs, args, out);
        return 0;
    }
    kz_ext_require_cap("memory");
    if (strcmp(name, "xattr_set") == 0 && nargs >= 3) {
        const char *path = kz_ext_cstr(args[0]);
        const char *key = kz_ext_cstr(args[1]);
        const char *val = kz_ext_cstr(args[2]);
        int rc;
        if (!path || !key || !val) {
            kz_ext_recover("E_EXT_XATTR_FAIL");
            *out = kz_kir_bool(0);
            return 1;
        }
#if defined(__APPLE__)
        rc = setxattr(path, key, val, strlen(val), 0, 0);
#else
        rc = setxattr(path, key, val, strlen(val), 0);
#endif
        if (rc != 0) {
            kz_ext_recover("E_EXT_XATTR_FAIL");
            *out = kz_kir_bool(0);
            return 1;
        }
        *out = kz_kir_bool(1);
        return 1;
    }
    if (strcmp(name, "xattr_get") == 0 && nargs >= 2) {
        const char *path = kz_ext_cstr(args[0]);
        const char *key = kz_ext_cstr(args[1]);
        char buf[4096];
        ssize_t n;
#if defined(__APPLE__)
        n = getxattr(path, key, buf, sizeof buf - 1u, 0, 0);
#else
        n = getxattr(path, key, buf, sizeof buf - 1u);
#endif
        if (n < 0) {
            kz_ext_recover("E_EXT_XATTR_FAIL");
            *out = kz_kir_str("");
            return 1;
        }
        buf[n] = 0;
        *out = kz_ext_str_n(buf, (size_t)n);
        return 1;
    }
    if (strcmp(name, "xattr_list") == 0 && nargs >= 1) {
        const char *path = kz_ext_cstr(args[0]);
        char buf[8192];
        ssize_t n, i = 0;
        KzKirVal vec = kz_kir_vec_new(0);
#if defined(__APPLE__)
        n = listxattr(path, buf, sizeof buf, 0);
#else
        n = listxattr(path, buf, sizeof buf);
#endif
        if (n < 0) {
            kz_ext_recover("E_EXT_XATTR_FAIL");
            *out = vec;
            return 1;
        }
        while (i < n) {
            kz_kir_vec_push(vec, kz_kir_str(buf + i));
            i += (ssize_t)strlen(buf + i) + 1;
        }
        *out = vec;
        return 1;
    }
    if (g_prev) return g_prev(name, nargs, args, out);
    return 0;
}

static void xattr_shutdown(void) {}

void kz_ext_register_xattr(void)
{
    KzExtDesc d;
    g_prev = kz_kir_rt_get_ext();
    d.abi_version = KAZE_EXT_ABI_VERSION;
    d.name = "xattr";
    d.required_cap = "memory";
    d.dispatch = xattr_dispatch;
    d.shutdown = xattr_shutdown;
    kz_ext_register(&d);
}
