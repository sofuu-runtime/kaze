/* kaze_ext_disk.c -- statvfs. */
#include "kaze_ext_disk.h"
#include "kaze_ext_abi.h"

#include <stdint.h>
#include <string.h>
#include <sys/statvfs.h>

static kz_kir_ext_fn g_prev = NULL;

static int disk_stat(const char *path, struct statvfs *st)
{
    if (!path || !path[0]) return 0;
    return statvfs(path, st) == 0;
}

static int disk_dispatch(const char *name, int64_t nargs, KzKirVal *args, KzKirVal *out)
{
    if (!name || strncmp(name, "disk_", 5) != 0) {
        if (g_prev) return g_prev(name, nargs, args, out);
        return 0;
    }
    kz_ext_require_cap("memory");
    if ((strcmp(name, "disk_total") == 0 || strcmp(name, "disk_free") == 0 || strcmp(name, "disk_avail") == 0) && nargs >= 1) {
        struct statvfs st;
        uint64_t v;
        if (!disk_stat(kz_ext_cstr(args[0]), &st)) {
            kz_ext_recover("E_EXT_DISK_FAIL");
            *out = kz_kir_i64(-1);
            return 1;
        }
        if (strcmp(name, "disk_total") == 0) v = (uint64_t)st.f_blocks * (uint64_t)st.f_frsize;
        else if (strcmp(name, "disk_free") == 0) v = (uint64_t)st.f_bfree * (uint64_t)st.f_frsize;
        else v = (uint64_t)st.f_bavail * (uint64_t)st.f_frsize;
        *out = kz_kir_i64((int64_t)v);
        return 1;
    }
    if (g_prev) return g_prev(name, nargs, args, out);
    return 0;
}

static void disk_shutdown(void) {}

void kz_ext_register_disk(void)
{
    KzExtDesc d;
    g_prev = kz_kir_rt_get_ext();
    d.abi_version = KAZE_EXT_ABI_VERSION;
    d.name = "disk";
    d.required_cap = "memory";
    d.dispatch = disk_dispatch;
    d.shutdown = disk_shutdown;
    kz_ext_register(&d);
}
