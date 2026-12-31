/* kaze_ext_syslog.c -- openlog/syslog/closelog. */
#include "kaze_ext_syslog.h"
#include "kaze_ext_abi.h"

#include <stdint.h>
#include <string.h>
#include <syslog.h>

static kz_kir_ext_fn g_prev = NULL;
static int g_open = 0;

static int syslog_dispatch(const char *name, int64_t nargs, KzKirVal *args, KzKirVal *out)
{
    if (!name || strncmp(name, "syslog_", 7) != 0) {
        if (g_prev) return g_prev(name, nargs, args, out);
        return 0;
    }
    kz_ext_require_cap("memory");
    if (strcmp(name, "syslog_open") == 0 && nargs >= 1) {
        const char *ident = kz_ext_cstr(args[0]);
        if (!ident || !ident[0]) {
            kz_ext_recover("E_EXT_SYSLOG_FAIL");
            *out = kz_kir_bool(0);
            return 1;
        }
        openlog(ident, LOG_PID, LOG_USER);
        g_open = 1;
        *out = kz_kir_bool(1);
        return 1;
    }
    if (strcmp(name, "syslog_write") == 0 && nargs >= 2) {
        int pri = (int)kz_ext_i64(args[0]);
        const char *msg = kz_ext_cstr(args[1]);
        if (!g_open || pri < 0 || pri > 7 || !msg) {
            kz_ext_recover("E_EXT_SYSLOG_FAIL");
            *out = kz_kir_bool(0);
            return 1;
        }
        syslog(pri, "%s", msg);
        *out = kz_kir_bool(1);
        return 1;
    }
    if (strcmp(name, "syslog_close") == 0) {
        if (g_open) closelog();
        g_open = 0;
        *out = kz_kir_bool(1);
        return 1;
    }
    if (g_prev) return g_prev(name, nargs, args, out);
    return 0;
}

static void syslog_shutdown(void)
{
    if (g_open) closelog();
    g_open = 0;
}

void kz_ext_register_syslog(void)
{
    KzExtDesc d;
    g_prev = kz_kir_rt_get_ext();
    d.abi_version = KAZE_EXT_ABI_VERSION;
    d.name = "syslog";
    d.required_cap = "memory";
    d.dispatch = syslog_dispatch;
    d.shutdown = syslog_shutdown;
    kz_ext_register(&d);
}
