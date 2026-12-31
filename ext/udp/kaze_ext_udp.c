/* kaze_ext_udp.c -- POSIX UDP with mandatory timeouts. */
#include "kaze_ext_udp.h"
#include "kaze_ext_abi.h"

#include <arpa/inet.h>
#include <netdb.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define UDP_MAX 16
#define UDP_TAG 0x62u

typedef struct { int fd; } UdpSock;

static kz_kir_ext_fn g_prev = NULL;
static KzExtSlot g_slots[UDP_MAX];
static uint32_t g_next = 1;

static int udp_wait(int fd, int64_t timeout_ms)
{
    struct pollfd p;
    int rc;
    if (timeout_ms <= 0) return -2;
    p.fd = fd;
    p.events = POLLIN;
    p.revents = 0;
    rc = poll(&p, 1, (int)timeout_ms);
    if (rc == 0) return -2;
    if (rc < 0) return -1;
    return 0;
}

static int udp_resolve(const char *host, int port, struct sockaddr_storage *out, socklen_t *olen)
{
    struct addrinfo hints, *res = NULL;
    char portbuf[16];
    if (!host || !host[0] || port < 0 || port > 65535) return 0;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_DGRAM;
    snprintf(portbuf, sizeof portbuf, "%d", port);
    if (getaddrinfo(host, portbuf, &hints, &res) != 0 || res == NULL) return 0;
    memcpy(out, res->ai_addr, res->ai_addrlen);
    *olen = (socklen_t)res->ai_addrlen;
    freeaddrinfo(res);
    return 1;
}

static int64_t udp_put(int fd)
{
    UdpSock *s = (UdpSock *)calloc(1, sizeof *s);
    int64_t h;
    if (!s) { close(fd); return 0; }
    s->fd = fd;
    h = kz_ext_slot_put(g_slots, UDP_MAX, &g_next, UDP_TAG, s);
    if (!h) { close(fd); free(s); }
    return h;
}

static int udp_dispatch(const char *name, int64_t nargs, KzKirVal *args, KzKirVal *out)
{
    if (!name || strncmp(name, "udp_", 4) != 0) {
        if (g_prev) return g_prev(name, nargs, args, out);
        return 0;
    }
    kz_ext_require_cap("net");
    if (strcmp(name, "udp_bind") == 0 && nargs >= 2) {
        struct sockaddr_storage addr;
        socklen_t alen = 0;
        int fd, on = 1;
        if (!udp_resolve(kz_ext_cstr(args[0]), (int)kz_ext_i64(args[1]), &addr, &alen)) {
            kz_ext_recover("E_EXT_UDP_FAIL");
            *out = kz_kir_i64(0);
            return 1;
        }
        fd = socket(addr.ss_family, SOCK_DGRAM, 0);
        if (fd < 0) {
            kz_ext_recover("E_EXT_UDP_FAIL");
            *out = kz_kir_i64(0);
            return 1;
        }
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on);
        if (bind(fd, (struct sockaddr *)&addr, alen) != 0) {
            close(fd);
            kz_ext_recover("E_EXT_UDP_FAIL");
            *out = kz_kir_i64(0);
            return 1;
        }
        *out = kz_kir_i64(udp_put(fd));
        return 1;
    }
    if (strcmp(name, "udp_port") == 0 && nargs >= 1) {
        UdpSock *s = (UdpSock *)kz_ext_slot_get(g_slots, UDP_MAX, UDP_TAG, kz_ext_i64(args[0]));
        struct sockaddr_storage addr;
        socklen_t alen = sizeof addr;
        int port = 0;
        if (!s || getsockname(s->fd, (struct sockaddr *)&addr, &alen) != 0) {
            kz_ext_recover("E_EXT_UDP_FAIL");
            *out = kz_kir_i64(0);
            return 1;
        }
        if (addr.ss_family == AF_INET) port = ntohs(((struct sockaddr_in *)&addr)->sin_port);
        else if (addr.ss_family == AF_INET6) port = ntohs(((struct sockaddr_in6 *)&addr)->sin6_port);
        *out = kz_kir_i64(port);
        return 1;
    }
    if (strcmp(name, "udp_sendto") == 0 && nargs >= 4) {
        UdpSock *s = (UdpSock *)kz_ext_slot_get(g_slots, UDP_MAX, UDP_TAG, kz_ext_i64(args[0]));
        struct sockaddr_storage addr;
        socklen_t alen = 0;
        const char *msg = kz_ext_cstr(args[3]);
        size_t n = msg ? strlen(msg) : 0;
        ssize_t w;
        if (!s || !udp_resolve(kz_ext_cstr(args[1]), (int)kz_ext_i64(args[2]), &addr, &alen)) {
            kz_ext_recover("E_EXT_UDP_FAIL");
            *out = kz_kir_bool(0);
            return 1;
        }
        w = sendto(s->fd, msg ? msg : "", n, 0, (struct sockaddr *)&addr, alen);
        if (w < 0 || (size_t)w != n) {
            kz_ext_recover("E_EXT_UDP_FAIL");
            *out = kz_kir_bool(0);
            return 1;
        }
        *out = kz_kir_bool(1);
        return 1;
    }
    if (strcmp(name, "udp_recvfrom") == 0 && nargs >= 2) {
        UdpSock *s = (UdpSock *)kz_ext_slot_get(g_slots, UDP_MAX, UDP_TAG, kz_ext_i64(args[0]));
        char buf[4096];
        ssize_t n;
        int w;
        if (!s) {
            kz_ext_recover("E_EXT_UDP_FAIL");
            *out = kz_kir_str("");
            return 1;
        }
        w = udp_wait(s->fd, kz_ext_i64(args[1]));
        if (w != 0) {
            kz_ext_recover(w == -2 ? "E_EXT_UDP_TIMEOUT" : "E_EXT_UDP_FAIL");
            *out = kz_kir_str("");
            return 1;
        }
        n = recvfrom(s->fd, buf, sizeof buf - 1u, 0, NULL, NULL);
        if (n < 0) {
            kz_ext_recover("E_EXT_UDP_FAIL");
            *out = kz_kir_str("");
            return 1;
        }
        *out = kz_ext_str_n(buf, (size_t)n);
        return 1;
    }
    if (strcmp(name, "udp_close") == 0 && nargs >= 1) {
        UdpSock *s = (UdpSock *)kz_ext_slot_close(g_slots, UDP_MAX, UDP_TAG, kz_ext_i64(args[0]));
        if (!s) { *out = kz_kir_bool(0); return 1; }
        close(s->fd);
        free(s);
        *out = kz_kir_bool(1);
        return 1;
    }
    if (g_prev) return g_prev(name, nargs, args, out);
    return 0;
}

static void udp_shutdown(void) {}

void kz_ext_register_udp(void)
{
    KzExtDesc d;
    g_prev = kz_kir_rt_get_ext();
    d.abi_version = KAZE_EXT_ABI_VERSION;
    d.name = "udp";
    d.required_cap = "net";
    d.dispatch = udp_dispatch;
    d.shutdown = udp_shutdown;
    kz_ext_register(&d);
}
