/* kaze_ext_osinfo.c -- uname, hostname, CPU count, memory. */
#include "kaze_ext_osinfo.h"
#include "kaze_ext_abi.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/utsname.h>
#include <unistd.h>

#if defined(__APPLE__)
#include <sys/sysctl.h>
#elif defined(__linux__)
#include <sys/sysinfo.h>
#endif

static kz_kir_ext_fn g_prev = NULL;

static int osinfo_dispatch(const char *name, int64_t nargs, KzKirVal *args, KzKirVal *out)
{
    if (!name || strncmp(name, "osinfo_", 7) != 0) {
        if (g_prev) return g_prev(name, nargs, args, out);
        return 0;
    }
    kz_ext_require_cap("memory");
    if (strcmp(name, "osinfo_uname") == 0) {
        struct utsname u;
        if (uname(&u) != 0) {
            kz_ext_recover("E_EXT_OSINFO_FAIL");
            *out = kz_kir_str("");
            return 1;
        }
        *out = kz_kir_str(u.sysname);
        return 1;
    }
    if (strcmp(name, "osinfo_arch") == 0) {
        struct utsname u;
        if (uname(&u) != 0) {
            kz_ext_recover("E_EXT_OSINFO_FAIL");
            *out = kz_kir_str("");
            return 1;
        }
        *out = kz_kir_str(u.machine);
        return 1;
    }
    if (strcmp(name, "osinfo_hostname") == 0) {
        char buf[256];
        if (gethostname(buf, sizeof buf) != 0) {
            kz_ext_recover("E_EXT_OSINFO_FAIL");
            *out = kz_kir_str("");
            return 1;
        }
        buf[sizeof buf - 1u] = 0;
        *out = kz_kir_str(buf);
        return 1;
    }
    if (strcmp(name, "osinfo_cpus") == 0) {
        long n = sysconf(_SC_NPROCESSORS_ONLN);
        if (n < 1) {
            kz_ext_recover("E_EXT_OSINFO_FAIL");
            *out = kz_kir_i64(0);
            return 1;
        }
        *out = kz_kir_i64((int64_t)n);
        return 1;
    }
    if (strcmp(name, "osinfo_mem_bytes") == 0) {
        int64_t mem = 0;
#if defined(__APPLE__)
        uint64_t v = 0;
        size_t n = sizeof v;
        if (sysctlbyname("hw.memsize", &v, &n, NULL, 0) != 0) {
            kz_ext_recover("E_EXT_OSINFO_FAIL");
            *out = kz_kir_i64(0);
            return 1;
        }
        mem = (int64_t)v;
#elif defined(__linux__)
        struct sysinfo si;
        if (sysinfo(&si) != 0) {
            kz_ext_recover("E_EXT_OSINFO_FAIL");
            *out = kz_kir_i64(0);
            return 1;
        }
        mem = (int64_t)si.totalram * (int64_t)si.mem_unit;
#else
        kz_ext_recover("E_EXT_OSINFO_FAIL");
        *out = kz_kir_i64(0);
        return 1;
#endif
        *out = kz_kir_i64(mem);
        return 1;
    }
    (void)nargs;
    (void)args;
    if (g_prev) return g_prev(name, nargs, args, out);
    return 0;
}

static void osinfo_shutdown(void) {}

void kz_ext_register_osinfo(void)
{
    KzExtDesc d;
    g_prev = kz_kir_rt_get_ext();
    d.abi_version = KAZE_EXT_ABI_VERSION;
    d.name = "osinfo";
    d.required_cap = "memory";
    d.dispatch = osinfo_dispatch;
    d.shutdown = osinfo_shutdown;
    kz_ext_register(&d);
}
