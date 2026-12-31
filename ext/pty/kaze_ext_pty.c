/* kaze_ext_pty.c -- posix_openpt master. */
#include "kaze_ext_pty.h"
#include "kaze_ext_abi.h"

#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define PTY_MAX 8
#define PTY_TAG 0x64u

typedef struct { int fd; char name[128]; } PtyFd;

static kz_kir_ext_fn g_prev = NULL;
static KzExtSlot g_slots[PTY_MAX];
static uint32_t g_next = 1;

static int pty_dispatch(const char *name, int64_t nargs, KzKirVal *args, KzKirVal *out)
{
    if (!name || strncmp(name, "pty_", 4) != 0) {
        if (g_prev) return g_prev(name, nargs, args, out);
        return 0;
    }
    kz_ext_require_cap("memory");
    if (strcmp(name, "pty_open") == 0) {
        int fd = posix_openpt(O_RDWR | O_NOCTTY);
        PtyFd *s;
        int64_t h;
        const char *slave;
        if (fd < 0 || grantpt(fd) != 0 || unlockpt(fd) != 0) {
            if (fd >= 0) close(fd);
            kz_ext_recover("E_EXT_PTY_FAIL");
            *out = kz_kir_i64(0);
            return 1;
        }
        slave = ptsname(fd);
        s = (PtyFd *)calloc(1, sizeof *s);
        if (!s || !slave) {
            close(fd);
            free(s);
            kz_ext_recover("E_EXT_PTY_FAIL");
            *out = kz_kir_i64(0);
            return 1;
        }
        s->fd = fd;
        snprintf(s->name, sizeof s->name, "%s", slave);
        h = kz_ext_slot_put(g_slots, PTY_MAX, &g_next, PTY_TAG, s);
        if (!h) {
            close(fd);
            free(s);
            kz_ext_recover("E_EXT_PTY_FAIL");
            *out = kz_kir_i64(0);
            return 1;
        }
        *out = kz_kir_i64(h);
        return 1;
    }
    if (strcmp(name, "pty_name") == 0 && nargs >= 1) {
        PtyFd *s = (PtyFd *)kz_ext_slot_get(g_slots, PTY_MAX, PTY_TAG, kz_ext_i64(args[0]));
        if (!s) {
            kz_ext_recover("E_EXT_PTY_FAIL");
            *out = kz_kir_str("");
            return 1;
        }
        *out = kz_kir_str(s->name);
        return 1;
    }
    if (strcmp(name, "pty_write") == 0 && nargs >= 2) {
        PtyFd *s = (PtyFd *)kz_ext_slot_get(g_slots, PTY_MAX, PTY_TAG, kz_ext_i64(args[0]));
        const char *msg = kz_ext_cstr(args[1]);
        size_t n = msg ? strlen(msg) : 0;
        if (!s || write(s->fd, msg ? msg : "", n) != (ssize_t)n) {
            kz_ext_recover("E_EXT_PTY_FAIL");
            *out = kz_kir_bool(0);
            return 1;
        }
        *out = kz_kir_bool(1);
        return 1;
    }
    if (strcmp(name, "pty_read") == 0 && nargs >= 2) {
        PtyFd *s = (PtyFd *)kz_ext_slot_get(g_slots, PTY_MAX, PTY_TAG, kz_ext_i64(args[0]));
        struct pollfd p;
        char buf[1024];
        ssize_t n;
        int64_t timeout_ms = kz_ext_i64(args[1]);
        if (!s || timeout_ms <= 0) {
            kz_ext_recover("E_EXT_PTY_FAIL");
            *out = kz_kir_str("");
            return 1;
        }
        p.fd = s->fd;
        p.events = POLLIN;
        p.revents = 0;
        if (poll(&p, 1, (int)timeout_ms) <= 0) {
            kz_ext_recover("E_EXT_PTY_FAIL");
            *out = kz_kir_str("");
            return 1;
        }
        n = read(s->fd, buf, sizeof buf);
        if (n < 0) {
            kz_ext_recover("E_EXT_PTY_FAIL");
            *out = kz_kir_str("");
            return 1;
        }
        *out = kz_ext_str_n(buf, (size_t)n);
        return 1;
    }
    if (strcmp(name, "pty_close") == 0 && nargs >= 1) {
        PtyFd *s = (PtyFd *)kz_ext_slot_close(g_slots, PTY_MAX, PTY_TAG, kz_ext_i64(args[0]));
        if (!s) { *out = kz_kir_bool(0); return 1; }
        close(s->fd);
        free(s);
        *out = kz_kir_bool(1);
        return 1;
    }
    if (g_prev) return g_prev(name, nargs, args, out);
    return 0;
}

static void pty_shutdown(void) {}

void kz_ext_register_pty(void)
{
    KzExtDesc d;
    g_prev = kz_kir_rt_get_ext();
    d.abi_version = KAZE_EXT_ABI_VERSION;
    d.name = "pty";
    d.required_cap = "memory";
    d.dispatch = pty_dispatch;
    d.shutdown = pty_shutdown;
    kz_ext_register(&d);
}
