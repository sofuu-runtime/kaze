/* kaze_ext_redis.c -- Redis RESP client over TCP. */
#include "kaze_ext_redis.h"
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

#define REDIS_MAX 8
#define REDIS_TAG 0x66u

typedef struct { int fd; } RedisSock;

static kz_kir_ext_fn g_prev = NULL;
static KzExtSlot g_slots[REDIS_MAX];
static uint32_t g_next = 1;

static int redis_wait(int fd, int ev, int64_t timeout_ms)
{
    struct pollfd p;
    int rc;
    if (timeout_ms <= 0) return -1;
    p.fd = fd;
    p.events = (short)ev;
    p.revents = 0;
    rc = poll(&p, 1, (int)timeout_ms);
    return rc > 0 ? 0 : -1;
}

static int redis_send_all(int fd, const char *p, size_t n)
{
    size_t off = 0;
    while (off < n) {
        ssize_t w = send(fd, p + off, n - off, 0);
        if (w <= 0) return 0;
        off += (size_t)w;
    }
    return 1;
}

static int redis_connect_fd(const char *host, int port, int64_t timeout_ms)
{
    struct addrinfo hints, *res = NULL;
    char portbuf[16];
    int fd, flags, rc, err = 0;
    socklen_t elen = sizeof err;
    if (!host || !host[0] || port <= 0 || timeout_ms <= 0) return -1;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    snprintf(portbuf, sizeof portbuf, "%d", port);
    if (getaddrinfo(host, portbuf, &hints, &res) != 0 || !res) return -1;
    fd = socket(res->ai_family, SOCK_STREAM, 0);
    if (fd < 0) { freeaddrinfo(res); return -1; }
    flags = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    rc = connect(fd, res->ai_addr, res->ai_addrlen);
    freeaddrinfo(res);
    if (rc != 0 && errno != EINPROGRESS) { close(fd); return -1; }
    if (rc != 0) {
        if (redis_wait(fd, POLLOUT, timeout_ms) != 0 ||
            getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &elen) != 0 || err != 0) {
            close(fd);
            return -1;
        }
    }
    fcntl(fd, F_SETFL, flags);
    return fd;
}

static int redis_read_line(int fd, char *buf, size_t cap, int64_t timeout_ms)
{
    size_t n = 0;
    while (n + 1 < cap) {
        char c;
        ssize_t r;
        if (redis_wait(fd, POLLIN, timeout_ms) != 0) return 0;
        r = recv(fd, &c, 1, 0);
        if (r <= 0) return 0;
        buf[n++] = c;
        if (n >= 2 && buf[n - 2] == '\r' && buf[n - 1] == '\n') {
            buf[n - 2] = 0;
            return 1;
        }
    }
    return 0;
}

static int redis_dispatch(const char *name, int64_t nargs, KzKirVal *args, KzKirVal *out)
{
    if (!name || strncmp(name, "redis_", 6) != 0) {
        if (g_prev) return g_prev(name, nargs, args, out);
        return 0;
    }
    kz_ext_require_cap("net");
    if (strcmp(name, "redis_connect") == 0 && nargs >= 3) {
        int fd = redis_connect_fd(kz_ext_cstr(args[0]), (int)kz_ext_i64(args[1]), kz_ext_i64(args[2]));
        RedisSock *s;
        int64_t h;
        if (fd < 0) {
            kz_ext_recover("E_EXT_REDIS_FAIL");
            *out = kz_kir_i64(0);
            return 1;
        }
        s = (RedisSock *)calloc(1, sizeof *s);
        if (!s) {
            close(fd);
            kz_ext_recover("E_EXT_REDIS_FAIL");
            *out = kz_kir_i64(0);
            return 1;
        }
        s->fd = fd;
        h = kz_ext_slot_put(g_slots, REDIS_MAX, &g_next, REDIS_TAG, s);
        if (!h) {
            close(fd); free(s);
            kz_ext_recover("E_EXT_REDIS_FAIL");
            *out = kz_kir_i64(0);
            return 1;
        }
        *out = kz_kir_i64(h);
        return 1;
    }
    if (strcmp(name, "redis_ping") == 0 && nargs >= 1) {
        RedisSock *s = (RedisSock *)kz_ext_slot_get(g_slots, REDIS_MAX, REDIS_TAG, kz_ext_i64(args[0]));
        char line[128];
        const char *cmd = "*1\r\n$4\r\nPING\r\n";
        if (!s || !redis_send_all(s->fd, cmd, strlen(cmd)) || !redis_read_line(s->fd, line, sizeof line, 2000) ||
            strcmp(line, "+PONG") != 0) {
            kz_ext_recover("E_EXT_REDIS_FAIL");
            *out = kz_kir_bool(0);
            return 1;
        }
        *out = kz_kir_bool(1);
        return 1;
    }
    if (strcmp(name, "redis_set") == 0 && nargs >= 3) {
        RedisSock *s = (RedisSock *)kz_ext_slot_get(g_slots, REDIS_MAX, REDIS_TAG, kz_ext_i64(args[0]));
        const char *key = kz_ext_cstr(args[1]);
        const char *val = kz_ext_cstr(args[2]);
        char cmd[1024];
        char line[128];
        int n;
        if (!s || !key || !val) {
            kz_ext_recover("E_EXT_REDIS_FAIL");
            *out = kz_kir_bool(0);
            return 1;
        }
        n = snprintf(cmd, sizeof cmd, "*3\r\n$3\r\nSET\r\n$%lu\r\n%s\r\n$%lu\r\n%s\r\n",
                     (unsigned long)strlen(key), key, (unsigned long)strlen(val), val);
        if (n <= 0 || !redis_send_all(s->fd, cmd, (size_t)n) || !redis_read_line(s->fd, line, sizeof line, 2000) ||
            strcmp(line, "+OK") != 0) {
            kz_ext_recover("E_EXT_REDIS_FAIL");
            *out = kz_kir_bool(0);
            return 1;
        }
        *out = kz_kir_bool(1);
        return 1;
    }
    if (strcmp(name, "redis_get") == 0 && nargs >= 2) {
        RedisSock *s = (RedisSock *)kz_ext_slot_get(g_slots, REDIS_MAX, REDIS_TAG, kz_ext_i64(args[0]));
        const char *key = kz_ext_cstr(args[1]);
        char cmd[512];
        char line[128];
        char buf[4096];
        int n, len;
        if (!s || !key) {
            kz_ext_recover("E_EXT_REDIS_FAIL");
            *out = kz_kir_str("");
            return 1;
        }
        n = snprintf(cmd, sizeof cmd, "*2\r\n$3\r\nGET\r\n$%lu\r\n%s\r\n", (unsigned long)strlen(key), key);
        if (n <= 0 || !redis_send_all(s->fd, cmd, (size_t)n) || !redis_read_line(s->fd, line, sizeof line, 2000)) {
            kz_ext_recover("E_EXT_REDIS_FAIL");
            *out = kz_kir_str("");
            return 1;
        }
        if (strcmp(line, "$-1") == 0) {
            *out = kz_kir_str("");
            return 1;
        }
        if (line[0] != '$') {
            kz_ext_recover("E_EXT_REDIS_FAIL");
            *out = kz_kir_str("");
            return 1;
        }
        len = atoi(line + 1);
        if (len < 0 || len >= (int)sizeof buf) {
            kz_ext_recover("E_EXT_REDIS_FAIL");
            *out = kz_kir_str("");
            return 1;
        }
        {
            int off = 0;
            while (off < len + 2) {
                ssize_t r;
                if (redis_wait(s->fd, POLLIN, 2000) != 0) {
                    kz_ext_recover("E_EXT_REDIS_FAIL");
                    *out = kz_kir_str("");
                    return 1;
                }
                r = recv(s->fd, buf + off, (size_t)(len + 2 - off), 0);
                if (r <= 0) {
                    kz_ext_recover("E_EXT_REDIS_FAIL");
                    *out = kz_kir_str("");
                    return 1;
                }
                off += (int)r;
            }
        }
        *out = kz_ext_str_n(buf, (size_t)len);
        return 1;
    }
    if (strcmp(name, "redis_close") == 0 && nargs >= 1) {
        RedisSock *s = (RedisSock *)kz_ext_slot_close(g_slots, REDIS_MAX, REDIS_TAG, kz_ext_i64(args[0]));
        if (!s) { *out = kz_kir_bool(0); return 1; }
        close(s->fd);
        free(s);
        *out = kz_kir_bool(1);
        return 1;
    }
    if (g_prev) return g_prev(name, nargs, args, out);
    return 0;
}

static void redis_shutdown(void) {}

void kz_ext_register_redis(void)
{
    KzExtDesc d;
    g_prev = kz_kir_rt_get_ext();
    d.abi_version = KAZE_EXT_ABI_VERSION;
    d.name = "redis";
    d.required_cap = "net";
    d.dispatch = redis_dispatch;
    d.shutdown = redis_shutdown;
    kz_ext_register(&d);
}
