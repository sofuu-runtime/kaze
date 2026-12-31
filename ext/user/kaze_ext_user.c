/* kaze_ext_user.c -- uid/gid/home. */
#include "kaze_ext_user.h"
#include "kaze_ext_abi.h"

#include <pwd.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>

static kz_kir_ext_fn g_prev = NULL;

static int user_dispatch(const char *name, int64_t nargs, KzKirVal *args, KzKirVal *out)
{
    if (!name || strncmp(name, "user_", 5) != 0) {
        if (g_prev) return g_prev(name, nargs, args, out);
        return 0;
    }
    kz_ext_require_cap("memory");
    if (strcmp(name, "user_uid") == 0) {
        *out = kz_kir_i64((int64_t)getuid());
        return 1;
    }
    if (strcmp(name, "user_gid") == 0) {
        *out = kz_kir_i64((int64_t)getgid());
        return 1;
    }
    if (strcmp(name, "user_name") == 0 || strcmp(name, "user_home") == 0) {
        struct passwd *pw = getpwuid(getuid());
        const char *v;
        if (!pw) {
            kz_ext_recover("E_EXT_USER_FAIL");
            *out = kz_kir_str("");
            return 1;
        }
        v = (strcmp(name, "user_name") == 0) ? pw->pw_name : pw->pw_dir;
        if (!v || !v[0]) {
            kz_ext_recover("E_EXT_USER_FAIL");
            *out = kz_kir_str("");
            return 1;
        }
        *out = kz_kir_str(v);
        return 1;
    }
    if (g_prev) return g_prev(name, nargs, args, out);
    return 0;
}

static void user_shutdown(void) {}

void kz_ext_register_user(void)
{
    KzExtDesc d;
    g_prev = kz_kir_rt_get_ext();
    d.abi_version = KAZE_EXT_ABI_VERSION;
    d.name = "user";
    d.required_cap = "memory";
    d.dispatch = user_dispatch;
    d.shutdown = user_shutdown;
    kz_ext_register(&d);
}
