/* kaze_ext_flock.c -- exclusive flock handles. */
#include "kaze_ext_flock.h"
#include "kaze_ext_abi.h"

#include <fcntl.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <unistd.h>

#define FLOCK_MAX 16
#define FLOCK_TAG 0x63u

typedef struct { int fd; } FlockFd;

static kz_kir_ext_fn g_prev = NULL;
static KzExtSlot g_slots[FLOCK_MAX];
static uint32_t g_next = 1;

static int flock_dispatch(const char *name, int64_t nargs, KzKirVal *args, KzKirVal *out)
{
    if (!name || strncmp(name, "flock_", 6) != 0) {
        if (g_prev) return g_prev(name, nargs, args, out);
        return 0;
    }
    kz_ext_require_cap("memory");
    if (strcmp(name, "flock_lock") == 0 && nargs >= 1) {
        const char *path = kz_ext_cstr(args[0]);
        int fd;
        FlockFd *s;
        int64_t h;
        if (!path || !path[0]) {
            kz_ext_recover("E_EXT_FLOCK_FAIL");
            *out = kz_kir_i64(0);
            return 1;
        }
        fd = open(path, O_RDWR | O_CREAT, 0644);
        if (fd < 0 || flock(fd, LOCK_EX | LOCK_NB) != 0) {
            if (fd >= 0) close(fd);
            kz_ext_recover("E_EXT_FLOCK_FAIL");
            *out = kz_kir_i64(0);
            return 1;
        }
        s = (FlockFd *)calloc(1, sizeof *s);
        if (!s) {
            close(fd);
            kz_ext_recover("E_EXT_FLOCK_FAIL");
            *out = kz_kir_i64(0);
            return 1;
        }
        s->fd = fd;
        h = kz_ext_slot_put(g_slots, FLOCK_MAX, &g_next, FLOCK_TAG, s);
        if (!h) {
            close(fd);
            free(s);
            kz_ext_recover("E_EXT_FLOCK_FAIL");
            *out = kz_kir_i64(0);
            return 1;
        }
        *out = kz_kir_i64(h);
        return 1;
    }
    if (strcmp(name, "flock_unlock") == 0 && nargs >= 1) {
        FlockFd *s = (FlockFd *)kz_ext_slot_close(g_slots, FLOCK_MAX, FLOCK_TAG, kz_ext_i64(args[0]));
        if (!s) {
            *out = kz_kir_bool(0);
            return 1;
        }
        flock(s->fd, LOCK_UN);
        close(s->fd);
        free(s);
        *out = kz_kir_bool(1);
        return 1;
    }
    if (g_prev) return g_prev(name, nargs, args, out);
    return 0;
}

static void flock_shutdown(void) {}

void kz_ext_register_flock(void)
{
    KzExtDesc d;
    g_prev = kz_kir_rt_get_ext();
    d.abi_version = KAZE_EXT_ABI_VERSION;
    d.name = "flock";
    d.required_cap = "memory";
    d.dispatch = flock_dispatch;
    d.shutdown = flock_shutdown;
    kz_ext_register(&d);
}
