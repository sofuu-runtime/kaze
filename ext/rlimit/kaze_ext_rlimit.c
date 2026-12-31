/* kaze_ext_rlimit.c -- getrlimit/setrlimit. */
#include "kaze_ext_rlimit.h"
#include "kaze_ext_abi.h"

#include <stdint.h>
#include <string.h>
#include <sys/resource.h>

static kz_kir_ext_fn g_prev = NULL;

static int rlimit_which(const char *name)
{
    if (!name) return -1;
    if (strcmp(name, "nofile") == 0) return RLIMIT_NOFILE;
    if (strcmp(name, "nproc") == 0) return RLIMIT_NPROC;
    if (strcmp(name, "as") == 0) return RLIMIT_AS;
    return -1;
}

static int rlimit_dispatch(const char *name, int64_t nargs, KzKirVal *args, KzKirVal *out)
{
    if (!name || strncmp(name, "rlimit_", 7) != 0) {
        if (g_prev) return g_prev(name, nargs, args, out);
        return 0;
    }
    kz_ext_require_cap("memory");
    if (strcmp(name, "rlimit_get") == 0 && nargs >= 1) {
        int which = rlimit_which(kz_ext_cstr(args[0]));
        struct rlimit rl;
        if (which < 0) {
            *out = kz_kir_i64(-1);
            return 1;
        }
        if (getrlimit(which, &rl) != 0) {
            kz_ext_recover("E_EXT_RLIMIT_FAIL");
            *out = kz_kir_i64(-1);
            return 1;
        }
        if (rl.rlim_cur == RLIM_INFINITY) *out = kz_kir_i64(-1);
        else *out = kz_kir_i64((int64_t)rl.rlim_cur);
        return 1;
    }
    if (strcmp(name, "rlimit_set") == 0 && nargs >= 2) {
        int which = rlimit_which(kz_ext_cstr(args[0]));
        struct rlimit rl;
        int64_t v = kz_ext_i64(args[1]);
        if (which < 0 || getrlimit(which, &rl) != 0 || v < 0) {
            kz_ext_recover("E_EXT_RLIMIT_FAIL");
            *out = kz_kir_bool(0);
            return 1;
        }
        rl.rlim_cur = (rlim_t)v;
        if (rl.rlim_max != RLIM_INFINITY && rl.rlim_cur > rl.rlim_max) {
            kz_ext_recover("E_EXT_RLIMIT_FAIL");
            *out = kz_kir_bool(0);
            return 1;
        }
        if (setrlimit(which, &rl) != 0) {
            kz_ext_recover("E_EXT_RLIMIT_FAIL");
            *out = kz_kir_bool(0);
            return 1;
        }
        *out = kz_kir_bool(1);
        return 1;
    }
    if (g_prev) return g_prev(name, nargs, args, out);
    return 0;
}

static void rlimit_shutdown(void) {}

void kz_ext_register_rlimit(void)
{
    KzExtDesc d;
    g_prev = kz_kir_rt_get_ext();
    d.abi_version = KAZE_EXT_ABI_VERSION;
    d.name = "rlimit";
    d.required_cap = "memory";
    d.dispatch = rlimit_dispatch;
    d.shutdown = rlimit_shutdown;
    kz_ext_register(&d);
}
