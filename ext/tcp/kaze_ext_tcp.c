/* kaze_ext_tcp.c -- POSIX TCP with mandatory timeouts. */
#include "kaze_ext_tcp.h"
#include "kaze_ext_abi.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define TCP_MAX 16
#define TCP_TAG 0x61u

typedef struct {
    int fd;
    int listener;
} TcpSock;

static kz_kir_ext_fn g_prev = NULL;
static KzExtSlot g_slots[TCP_MAX];
static uint32_t g_next = 1;

static int tcp_wait(int fd, int events, int64_t timeout_ms)
{
    struct pollfd p;
    int rc;
    if (timeout_ms <= 0) return -2;
    p.fd = fd;
    p.events = (short)events;
    p.revents = 0;
    rc = poll(&p, 1, (int)timeout_ms);
    if (rc == 0) return -2;
    if (rc < 0) return -1;
    return 0;
}

static int64_t tcp_put(int fd, int listener)
{
    TcpSock *s = (TcpSock *)calloc(1, sizeof *s);
    int64_t h;
    if (!s) {
        close(fd);
        return 0;
    }
    s->fd = fd;
    s->listener = listener;
    h = kz_ext_slot_put(g_slots, TCP_MAX, &g_next, TCP_TAG, s);
    if (!h) {
        close(fd);
        free(s);
    }
    return h;
}

static int tcp_resolve(const char *host, int port, struct sockaddr_storage *out, socklen_t *olen)
{
    struct addrinfo hints, *res = NULL;
    char portbuf[16];
    if (!host || !host[0] || port < 0 || port > 65535) return 0;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    snprintf(portbuf, sizeof portbuf, "%d", port);
    if (getaddrinfo(host, portbuf, &hints, &res) != 0 || res == NULL) return 0;
    memcpy(out, res->ai_addr, res->ai_addrlen);
    *olen = (socklen_t)res->ai_addrlen;
    freeaddrinfo(res);
    return 1;
}

static int tcp_dispatch(const char *name, int64_t nargs, KzKirVal *args, KzKirVal *out)
{
    if (!name || strncmp(name, "tcp_", 4) != 0) {
        if (g_prev) return g_prev(name, nargs, args, out);
        return 0;
    }
    kz_ext_require_cap("net");
    if (strcmp(name, "tcp_listen") == 0 && nargs >= 2) {
        const char *host = kz_ext_cstr(args[0]);
        int port = (int)kz_ext_i64(args[1]);
        struct sockaddr_storage addr;
        socklen_t alen = 0;
        int fd, on = 1;
        if (!tcp_resolve(host, port, &addr, &alen)) {
            kz_ext_recover("E_EXT_TCP_FAIL");
            *out = kz_kir_i64(0);
            return 1;
        }
        fd = socket(addr.ss_family, SOCK_STREAM, 0);
        if (fd < 0) {
            kz_ext_recover("E_EXT_TCP_FAIL");
            *out = kz_kir_i64(0);
            return 1;
        }
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on);
        if (bind(fd, (struct sockaddr *)&addr, alen) != 0 || listen(fd, 8) != 0) {
            close(fd);
            kz_ext_recover("E_EXT_TCP_FAIL");
            *out = kz_kir_i64(0);
            return 1;
        }
        *out = kz_kir_i64(tcp_put(fd, 1));
        return 1;
    }
    if (strcmp(name, "tcp_port") == 0 && nargs >= 1) {
        TcpSock *s = (TcpSock *)kz_ext_slot_get(g_slots, TCP_MAX, TCP_TAG, kz_ext_i64(args[0]));
        struct sockaddr_storage addr;
        socklen_t alen = sizeof addr;
        int port = 0;
        if (!s || getsockname(s->fd, (struct sockaddr *)&addr, &alen) != 0) {
            kz_ext_recover("E_EXT_TCP_FAIL");
            *out = kz_kir_i64(0);
            return 1;
        }
        if (addr.ss_family == AF_INET) port = ntohs(((struct sockaddr_in *)&addr)->sin_port);
        else if (addr.ss_family == AF_INET6) port = ntohs(((struct sockaddr_in6 *)&addr)->sin6_port);
        *out = kz_kir_i64(port);
        return 1;
    }
    if (strcmp(name, "tcp_accept") == 0 && nargs >= 2) {
        TcpSock *s = (TcpSock *)kz_ext_slot_get(g_slots, TCP_MAX, TCP_TAG, kz_ext_i64(args[0]));
        int64_t timeout_ms = kz_ext_i64(args[1]);
        int fd, w;
        if (!s || !s->listener) {
            kz_ext_recover("E_EXT_TCP_FAIL");
            *out = kz_kir_i64(0);
            return 1;
        }
        w = tcp_wait(s->fd, POLLIN, timeout_ms);
        if (w != 0) {
            kz_ext_recover(w == -2 ? "E_EXT_TCP_TIMEOUT" : "E_EXT_TCP_FAIL");
            *out = kz_kir_i64(0);
            return 1;
        }
        fd = accept(s->fd, NULL, NULL);
        if (fd < 0) {
            kz_ext_recover("E_EXT_TCP_FAIL");
            *out = kz_kir_i64(0);
            return 1;
        }
        *out = kz_kir_i64(tcp_put(fd, 0));
        return 1;
    }
    if (strcmp(name, "tcp_connect") == 0 && nargs >= 3) {
        const char *host = kz_ext_cstr(args[0]);
        int port = (int)kz_ext_i64(args[1]);
        int64_t timeout_ms = kz_ext_i64(args[2]);
        struct sockaddr_storage addr;
        socklen_t alen = 0;
        int fd, flags, rc, err = 0;
        socklen_t elen = sizeof err;
        if (!tcp_resolve(host, port, &addr, &alen) || timeout_ms <= 0) {
            kz_ext_recover(timeout_ms <= 0 ? "E_EXT_TCP_TIMEOUT" : "E_EXT_TCP_FAIL");
            *out = kz_kir_i64(0);
            return 1;
        }
        fd = socket(addr.ss_family, SOCK_STREAM, 0);
        if (fd < 0) {
            kz_ext_recover("E_EXT_TCP_FAIL");
            *out = kz_kir_i64(0);
            return 1;
        }
        flags = fcntl(fd, F_GETFL, 0);
        fcntl(fd, F_SETFL, flags | O_NONBLOCK);
        rc = connect(fd, (struct sockaddr *)&addr, alen);
        if (rc != 0 && errno != EINPROGRESS) {
            close(fd);
            kz_ext_recover("E_EXT_TCP_FAIL");
            *out = kz_kir_i64(0);
            return 1;
        }
        if (rc != 0) {
            int w = tcp_wait(fd, POLLOUT, timeout_ms);
            if (w != 0 || getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &elen) != 0 || err != 0) {
                close(fd);
                kz_ext_recover(w == -2 ? "E_EXT_TCP_TIMEOUT" : "E_EXT_TCP_FAIL");
                *out = kz_kir_i64(0);
                return 1;
            }
        }
        fcntl(fd, F_SETFL, flags);
        *out = kz_kir_i64(tcp_put(fd, 0));
        return 1;
    }
    if (strcmp(name, "tcp_send") == 0 && nargs >= 2) {
        TcpSock *s = (TcpSock *)kz_ext_slot_get(g_slots, TCP_MAX, TCP_TAG, kz_ext_i64(args[0]));
        const char *msg = kz_ext_cstr(args[1]);
        size_t n = msg ? strlen(msg) : 0;
        ssize_t w;
        if (!s || s->listener) {
            kz_ext_recover("E_EXT_TCP_FAIL");
            *out = kz_kir_bool(0);
            return 1;
        }
        w = send(s->fd, msg ? msg : "", n, 0);
        if (w < 0 || (size_t)w != n) {
            kz_ext_recover("E_EXT_TCP_FAIL");
            *out = kz_kir_bool(0);
            return 1;
        }
        *out = kz_kir_bool(1);
        return 1;
    }
    if (strcmp(name, "tcp_recv") == 0 && nargs >= 2) {
        TcpSock *s = (TcpSock *)kz_ext_slot_get(g_slots, TCP_MAX, TCP_TAG, kz_ext_i64(args[0]));
        int64_t timeout_ms = kz_ext_i64(args[1]);
        char buf[4096];
        ssize_t n;
        int w;
        if (!s || s->listener) {
            kz_ext_recover("E_EXT_TCP_FAIL");
            *out = kz_kir_str("");
            return 1;
        }
        w = tcp_wait(s->fd, POLLIN, timeout_ms);
        if (w != 0) {
            kz_ext_recover(w == -2 ? "E_EXT_TCP_TIMEOUT" : "E_EXT_TCP_FAIL");
            *out = kz_kir_str("");
            return 1;
        }
        n = recv(s->fd, buf, sizeof buf - 1u, 0);
        if (n < 0) {
            kz_ext_recover("E_EXT_TCP_FAIL");
            *out = kz_kir_str("");
            return 1;
        }
        buf[n] = 0;
        *out = kz_ext_str_n(buf, (size_t)n);
        return 1;
    }
    if (strcmp(name, "tcp_close") == 0 && nargs >= 1) {
        TcpSock *s = (TcpSock *)kz_ext_slot_close(g_slots, TCP_MAX, TCP_TAG, kz_ext_i64(args[0]));
        if (!s) {
            *out = kz_kir_bool(0);
            return 1;
        }
        close(s->fd);
        free(s);
        *out = kz_kir_bool(1);
        return 1;
    }
    if (g_prev) return g_prev(name, nargs, args, out);
    return 0;
}

static void tcp_shutdown(void) {}

void kz_ext_register_tcp(void)
{
    KzExtDesc d;
    g_prev = kz_kir_rt_get_ext();
    d.abi_version = KAZE_EXT_ABI_VERSION;
    d.name = "tcp";
    d.required_cap = "net";
    d.dispatch = tcp_dispatch;
    d.shutdown = tcp_shutdown;
    kz_ext_register(&d);
}
