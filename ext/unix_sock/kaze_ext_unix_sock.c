/* kaze_ext_unix_sock.c -- AF_UNIX listen/connect/send/recv. */
#include "kaze_ext_unix_sock.h"
#include "kaze_ext_abi.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#define SOCK_MAX 16
#define SOCK_TAG 0x51u

typedef struct {
    int fd;
    int listener;
} UnixSock;

static kz_kir_ext_fn g_prev = NULL;
static KzExtSlot g_slots[SOCK_MAX];
static uint32_t g_next = 1;

static int unix_path_ok(const char *path)
{
    return path && path[0] && strlen(path) < sizeof(((struct sockaddr_un *)0)->sun_path) && strstr(path, "..") == NULL;
}

static int64_t unix_put(int fd, int listener)
{
    UnixSock *s = (UnixSock *)calloc(1, sizeof *s);
    int64_t h;
    if (!s) {
        close(fd);
        return 0;
    }
    s->fd = fd;
    s->listener = listener;
    h = kz_ext_slot_put(g_slots, SOCK_MAX, &g_next, SOCK_TAG, s);
    if (!h) {
        close(fd);
        free(s);
    }
    return h;
}

static int unix_dispatch(const char *name, int64_t nargs, KzKirVal *args, KzKirVal *out)
{
    if (!name || strncmp(name, "unix_", 5) != 0) {
        if (g_prev) return g_prev(name, nargs, args, out);
        return 0;
    }
    kz_ext_require_cap("net");
    if (strcmp(name, "unix_listen") == 0 && nargs >= 1) {
        const char *path = kz_ext_cstr(args[0]);
        int fd;
        struct sockaddr_un addr;
        if (!unix_path_ok(path)) {
            kz_ext_recover("E_EXT_SOCK_FAIL");
            *out = kz_kir_i64(0);
            return 1;
        }
        unlink(path);
        fd = socket(AF_UNIX, SOCK_STREAM, 0);
        if (fd < 0) {
            kz_ext_recover("E_EXT_SOCK_FAIL");
            *out = kz_kir_i64(0);
            return 1;
        }
        memset(&addr, 0, sizeof addr);
        addr.sun_family = AF_UNIX;
        snprintf(addr.sun_path, sizeof addr.sun_path, "%s", path);
        if (bind(fd, (struct sockaddr *)&addr, sizeof addr) != 0 || listen(fd, 4) != 0) {
            close(fd);
            kz_ext_recover("E_EXT_SOCK_FAIL");
            *out = kz_kir_i64(0);
            return 1;
        }
        *out = kz_kir_i64(unix_put(fd, 1));
        return 1;
    }
    if (strcmp(name, "unix_connect") == 0 && nargs >= 1) {
        const char *path = kz_ext_cstr(args[0]);
        int fd;
        struct sockaddr_un addr;
        if (!unix_path_ok(path)) {
            kz_ext_recover("E_EXT_SOCK_FAIL");
            *out = kz_kir_i64(0);
            return 1;
        }
        fd = socket(AF_UNIX, SOCK_STREAM, 0);
        if (fd < 0) {
            kz_ext_recover("E_EXT_SOCK_FAIL");
            *out = kz_kir_i64(0);
            return 1;
        }
        memset(&addr, 0, sizeof addr);
        addr.sun_family = AF_UNIX;
        snprintf(addr.sun_path, sizeof addr.sun_path, "%s", path);
        if (connect(fd, (struct sockaddr *)&addr, sizeof addr) != 0) {
            close(fd);
            kz_ext_recover("E_EXT_SOCK_FAIL");
            *out = kz_kir_i64(0);
            return 1;
        }
        *out = kz_kir_i64(unix_put(fd, 0));
        return 1;
    }
    if (strcmp(name, "unix_accept") == 0 && nargs >= 1) {
        UnixSock *s = (UnixSock *)kz_ext_slot_get(g_slots, SOCK_MAX, SOCK_TAG, kz_ext_i64(args[0]));
        int cfd;
        if (!s || !s->listener) {
            kz_ext_recover("E_EXT_SOCK_HANDLE");
            *out = kz_kir_i64(0);
            return 1;
        }
        cfd = accept(s->fd, NULL, NULL);
        if (cfd < 0) {
            kz_ext_recover("E_EXT_SOCK_FAIL");
            *out = kz_kir_i64(0);
            return 1;
        }
        *out = kz_kir_i64(unix_put(cfd, 0));
        return 1;
    }
    if (strcmp(name, "unix_send") == 0 && nargs >= 2) {
        UnixSock *s = (UnixSock *)kz_ext_slot_get(g_slots, SOCK_MAX, SOCK_TAG, kz_ext_i64(args[0]));
        const char *msg = kz_ext_cstr(args[1]);
        size_t n = msg ? strlen(msg) : 0;
        if (!s) {
            kz_ext_recover("E_EXT_SOCK_HANDLE");
            *out = kz_kir_bool(0);
            return 1;
        }
        *out = kz_kir_bool(send(s->fd, msg ? msg : "", n, 0) == (ssize_t)n);
        return 1;
    }
    if (strcmp(name, "unix_recv") == 0 && nargs >= 1) {
        UnixSock *s = (UnixSock *)kz_ext_slot_get(g_slots, SOCK_MAX, SOCK_TAG, kz_ext_i64(args[0]));
        char buf[4096];
        ssize_t n;
        if (!s) {
            kz_ext_recover("E_EXT_SOCK_HANDLE");
            *out = kz_kir_str("");
            return 1;
        }
        n = recv(s->fd, buf, sizeof buf - 1, 0);
        if (n < 0) {
            kz_ext_recover("E_EXT_SOCK_FAIL");
            *out = kz_kir_str("");
            return 1;
        }
        buf[n] = 0;
        *out = kz_ext_str_n(buf, (size_t)n);
        return 1;
    }
    if (strcmp(name, "unix_close") == 0 && nargs >= 1) {
        UnixSock *s = (UnixSock *)kz_ext_slot_close(g_slots, SOCK_MAX, SOCK_TAG, kz_ext_i64(args[0]));
        if (s) {
            close(s->fd);
            free(s);
        }
        *out = kz_kir_bool(1);
        return 1;
    }
    if (g_prev) return g_prev(name, nargs, args, out);
    return 0;
}

static void unix_shutdown(void)
{
    uint32_t i;
    for (i = 0; i < SOCK_MAX; i++) {
        UnixSock *s = (UnixSock *)g_slots[i].ptr;
        if (!s) continue;
        close(s->fd);
        free(s);
        g_slots[i].ptr = NULL;
    }
}

void kz_ext_register_unix_sock(void)
{
    KzExtDesc d;
    g_prev = kz_kir_rt_get_ext();
    d.abi_version = KAZE_EXT_ABI_VERSION;
    d.name = "unix_sock";
    d.required_cap = "net";
    d.dispatch = unix_dispatch;
    d.shutdown = unix_shutdown;
    kz_ext_register(&d);
}
