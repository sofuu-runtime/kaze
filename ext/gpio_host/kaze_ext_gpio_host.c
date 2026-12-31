/* kaze_ext_gpio_host.c -- Linux sysfs GPIO; fail closed elsewhere. */
#include "kaze_ext_gpio_host.h"
#include "kaze_ext_abi.h"

#include <stdio.h>
#include <string.h>

#ifdef __linux__
#include <unistd.h>
#endif

static kz_kir_ext_fn g_prev = NULL;

static int gpio_dispatch(const char *name, int64_t nargs, KzKirVal *args, KzKirVal *out)
{
    if (!name || strncmp(name, "gpio_", 5) != 0) {
        if (g_prev) return g_prev(name, nargs, args, out);
        return 0;
    }
    kz_ext_require_cap("regs");
    if (strcmp(name, "gpio_available") == 0) {
#ifdef __linux__
        *out = kz_kir_bool(access("/sys/class/gpio", F_OK) == 0);
#else
        *out = kz_kir_bool(0);
#endif
        return 1;
    }
    if (strcmp(name, "gpio_export") == 0 || strcmp(name, "gpio_write") == 0 || strcmp(name, "gpio_read") == 0) {
#ifdef __linux__
        int pin = nargs >= 1 ? (int)kz_ext_i64(args[0]) : -1;
        char path[128];
        FILE *f;
        if (pin < 0 || pin > 1024) {
            kz_ext_recover("E_EXT_GPIO_UNAVAILABLE");
            *out = kz_kir_i64(-1);
            return 1;
        }
        if (strcmp(name, "gpio_export") == 0) {
            f = fopen("/sys/class/gpio/export", "w");
            if (!f) { kz_ext_recover("E_EXT_GPIO_UNAVAILABLE"); *out = kz_kir_bool(0); return 1; }
            fprintf(f, "%d", pin);
            fclose(f);
            *out = kz_kir_bool(1);
            return 1;
        }
        snprintf(path, sizeof path, "/sys/class/gpio/gpio%d/value", pin);
        if (strcmp(name, "gpio_write") == 0 && nargs >= 2) {
            f = fopen(path, "w");
            if (!f) { kz_ext_recover("E_EXT_GPIO_UNAVAILABLE"); *out = kz_kir_bool(0); return 1; }
            fprintf(f, "%d", kz_ext_i64(args[1]) ? 1 : 0);
            fclose(f);
            *out = kz_kir_bool(1);
            return 1;
        }
        f = fopen(path, "r");
        if (!f) { kz_ext_recover("E_EXT_GPIO_UNAVAILABLE"); *out = kz_kir_i64(-1); return 1; }
        {
            int v = 0;
            if (fscanf(f, "%d", &v) != 1) v = -1;
            fclose(f);
            *out = kz_kir_i64(v);
            return 1;
        }
#else
        (void)nargs; (void)args;
        kz_ext_recover("E_EXT_GPIO_UNAVAILABLE");
        *out = kz_kir_bool(0);
        return 1;
#endif
    }
    if (g_prev) return g_prev(name, nargs, args, out);
    return 0;
}

static void gpio_shutdown(void) {}

void kz_ext_register_gpio_host(void)
{
    KzExtDesc d;
    g_prev = kz_kir_rt_get_ext();
    d.abi_version = KAZE_EXT_ABI_VERSION;
    d.name = "gpio_host";
    d.required_cap = "regs";
    d.dispatch = gpio_dispatch;
    d.shutdown = gpio_shutdown;
    kz_ext_register(&d);
}
