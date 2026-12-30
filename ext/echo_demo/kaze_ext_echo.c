/* kaze_ext_echo.c -- tiny Plan 36 E0 extension: echo, recoverable trap, shutdown. */
#include "kaze_ext_echo.h"
#include "kaze_ext_abi.h"

#include <string.h>

static kz_kir_ext_fn g_prev = NULL;
static int g_echo_live = 0;
static int g_echo_shutdowns = 0;

static int echo_dispatch(const char *name, int64_t nargs, KzKirVal *args, KzKirVal *out)
{
    if (name == NULL) return 0;
    if (strcmp(name, "echo_ping") == 0) {
        g_echo_live = 1;
        *out = (nargs >= 1) ? args[0] : kz_kir_str("");
        return 1;
    }
    if (strcmp(name, "echo_fail") == 0) {
        g_echo_live = 1;
        kz_ext_recover("E_EXT_ECHO_FAIL");
        *out = KZ_KIR_TAG_UNIT;
        return 1;
    }
    if (strcmp(name, "echo_shutdowns") == 0) {
        *out = kz_kir_i64((int64_t)g_echo_shutdowns);
        return 1;
    }
    if (g_prev != NULL) return g_prev(name, nargs, args, out);
    return 0;
}

static void echo_shutdown(void)
{
    g_echo_live = 0;
    g_echo_shutdowns += 1;
}

void kz_ext_register_echo(void)
{
    KzExtDesc d;
    g_prev = kz_kir_rt_get_ext();
    d.abi_version = KAZE_EXT_ABI_VERSION;
    d.name = "echo";
    d.required_cap = "";
    d.dispatch = echo_dispatch;
    d.shutdown = echo_shutdown;
    kz_ext_register(&d);
}
