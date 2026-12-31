/* kaze_ext_dns.c -- getaddrinfo with a mandatory timeout. */
#include "kaze_ext_dns.h"
#include "kaze_ext_abi.h"

#include <arpa/inet.h>
#include <netdb.h>
#include <signal.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>

static kz_kir_ext_fn g_prev = NULL;
static volatile sig_atomic_t g_dns_timed_out = 0;

static void dns_alarm(int sig)
{
    (void)sig;
    g_dns_timed_out = 1;
}

static int dns_dispatch(const char *name, int64_t nargs, KzKirVal *args, KzKirVal *out)
{
    if (!name || strncmp(name, "dns_", 4) != 0) {
        if (g_prev) return g_prev(name, nargs, args, out);
        return 0;
    }
    kz_ext_require_cap("net");
    if (strcmp(name, "dns_resolve") == 0 && nargs >= 1) {
        struct addrinfo hints, *res = NULL;
        char buf[128];
        const char *host = kz_ext_cstr(args[0]);
        int64_t timeout_ms = (nargs >= 2) ? kz_ext_i64(args[1]) : 2000;
        unsigned sec;
        struct sigaction sa, old;
        int rc;
        if (!host || !host[0] || timeout_ms <= 0) {
            kz_ext_recover("E_EXT_DNS_TIMEOUT");
            *out = kz_kir_str("");
            return 1;
        }
        memset(&hints, 0, sizeof hints);
        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;
        sec = (unsigned)((timeout_ms + 999) / 1000);
        if (sec == 0) sec = 1;
        g_dns_timed_out = 0;
        memset(&sa, 0, sizeof sa);
        sa.sa_handler = dns_alarm;
        sigaction(SIGALRM, &sa, &old);
        alarm(sec);
        rc = getaddrinfo(host, NULL, &hints, &res);
        alarm(0);
        sigaction(SIGALRM, &old, NULL);
        if (g_dns_timed_out) {
            if (res) freeaddrinfo(res);
            kz_ext_recover("E_EXT_DNS_TIMEOUT");
            *out = kz_kir_str("");
            return 1;
        }
        if (rc != 0 || res == NULL) {
            if (res) freeaddrinfo(res);
            kz_ext_recover("E_EXT_DNS_FAIL");
            *out = kz_kir_str("");
            return 1;
        }
        buf[0] = 0;
        if (res->ai_family == AF_INET)
            inet_ntop(AF_INET, &((struct sockaddr_in *)res->ai_addr)->sin_addr, buf, sizeof buf);
        else if (res->ai_family == AF_INET6)
            inet_ntop(AF_INET6, &((struct sockaddr_in6 *)res->ai_addr)->sin6_addr, buf, sizeof buf);
        freeaddrinfo(res);
        if (buf[0] == 0) {
            kz_ext_recover("E_EXT_DNS_FAIL");
            *out = kz_kir_str("");
            return 1;
        }
        *out = kz_kir_str(buf);
        return 1;
    }
    if (g_prev) return g_prev(name, nargs, args, out);
    return 0;
}

static void dns_shutdown(void) {}

void kz_ext_register_dns(void)
{
    KzExtDesc d;
    g_prev = kz_kir_rt_get_ext();
    d.abi_version = KAZE_EXT_ABI_VERSION;
    d.name = "dns";
    d.required_cap = "net";
    d.dispatch = dns_dispatch;
    d.shutdown = dns_shutdown;
    kz_ext_register(&d);
}
