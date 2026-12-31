/* kaze_ext_netiface.c -- getifaddrs. */
#include "kaze_ext_netiface.h"
#include "kaze_ext_abi.h"

#include <arpa/inet.h>
#include <ifaddrs.h>
#include <netinet/in.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static kz_kir_ext_fn g_prev = NULL;

static int netiface_dispatch(const char *name, int64_t nargs, KzKirVal *args, KzKirVal *out)
{
    if (!name || strncmp(name, "netiface_", 9) != 0) {
        if (g_prev) return g_prev(name, nargs, args, out);
        return 0;
    }
    kz_ext_require_cap("net");
    if (strcmp(name, "netiface_list") == 0) {
        struct ifaddrs *ifa = NULL, *p;
        KzKirVal vec = kz_kir_vec_new(0);
        char seen[64][64];
        int nseen = 0, i;
        if (getifaddrs(&ifa) != 0) {
            kz_ext_recover("E_EXT_IFACE_FAIL");
            *out = vec;
            return 1;
        }
        for (p = ifa; p && nseen < 64; p = p->ifa_next) {
            int dup = 0;
            if (!p->ifa_name) continue;
            for (i = 0; i < nseen; i++) if (strcmp(seen[i], p->ifa_name) == 0) dup = 1;
            if (dup) continue;
            snprintf(seen[nseen], sizeof seen[nseen], "%s", p->ifa_name);
            kz_kir_vec_push(vec, kz_kir_str(p->ifa_name));
            nseen++;
        }
        freeifaddrs(ifa);
        *out = vec;
        return 1;
    }
    if (strcmp(name, "netiface_addr") == 0 && nargs >= 1) {
        const char *want = kz_ext_cstr(args[0]);
        struct ifaddrs *ifa = NULL, *p;
        char buf[128];
        buf[0] = 0;
        if (!want || getifaddrs(&ifa) != 0) {
            kz_ext_recover("E_EXT_IFACE_FAIL");
            *out = kz_kir_str("");
            return 1;
        }
        for (p = ifa; p; p = p->ifa_next) {
            if (!p->ifa_name || strcmp(p->ifa_name, want) != 0 || !p->ifa_addr) continue;
            if (p->ifa_addr->sa_family == AF_INET) {
                inet_ntop(AF_INET, &((struct sockaddr_in *)p->ifa_addr)->sin_addr, buf, sizeof buf);
                break;
            }
        }
        freeifaddrs(ifa);
        *out = kz_kir_str(buf);
        return 1;
    }
    if (g_prev) return g_prev(name, nargs, args, out);
    return 0;
}

static void netiface_shutdown(void) {}

void kz_ext_register_netiface(void)
{
    KzExtDesc d;
    g_prev = kz_kir_rt_get_ext();
    d.abi_version = KAZE_EXT_ABI_VERSION;
    d.name = "netiface";
    d.required_cap = "net";
    d.dispatch = netiface_dispatch;
    d.shutdown = netiface_shutdown;
    kz_ext_register(&d);
}
