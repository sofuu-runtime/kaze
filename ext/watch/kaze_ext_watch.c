/* kaze_ext_watch.c -- directory change notifications. */
#include "kaze_ext_watch.h"
#include "kaze_ext_abi.h"

#include <fcntl.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifdef __APPLE__
#include <sys/event.h>
#include <sys/time.h>
#endif
#ifdef __linux__
#include <sys/inotify.h>
#endif

#define WATCH_MAX 16
#define WATCH_TAG 0x31u

typedef struct {
    int fd;
    int wd;
} Watch;

static kz_kir_ext_fn g_prev = NULL;
static KzExtSlot g_slots[WATCH_MAX];
static uint32_t g_next = 1;

static int watch_dispatch(const char *name, int64_t nargs, KzKirVal *args, KzKirVal *out)
{
    if (!name || strncmp(name, "watch_", 6) != 0) {
        if (g_prev) return g_prev(name, nargs, args, out);
        return 0;
    }
    kz_ext_require_cap("memory");
    if (strcmp(name, "watch_open") == 0 && nargs >= 1) {
        Watch *w = (Watch *)calloc(1, sizeof *w);
        int64_t h;
        const char *path = kz_ext_cstr(args[0]);
        if (!w || !path || !path[0]) {
            free(w);
            kz_ext_recover("E_EXT_WATCH_FAIL");
            *out = kz_kir_i64(0);
            return 1;
        }
#ifdef __APPLE__
        w->fd = kqueue();
        if (w->fd < 0) {
            free(w);
            kz_ext_recover("E_EXT_WATCH_FAIL");
            *out = kz_kir_i64(0);
            return 1;
        }
        w->wd = open(path, O_EVTONLY);
        if (w->wd < 0) {
            close(w->fd);
            free(w);
            kz_ext_recover("E_EXT_WATCH_FAIL");
            *out = kz_kir_i64(0);
            return 1;
        }
        {
            struct kevent ke;
            EV_SET(&ke, (uintptr_t)w->wd, EVFILT_VNODE, EV_ADD | EV_CLEAR,
                   NOTE_WRITE | NOTE_DELETE | NOTE_RENAME | NOTE_EXTEND, 0, NULL);
            if (kevent(w->fd, &ke, 1, NULL, 0, NULL) < 0) {
                close(w->wd);
                close(w->fd);
                free(w);
                kz_ext_recover("E_EXT_WATCH_FAIL");
                *out = kz_kir_i64(0);
                return 1;
            }
        }
#elif defined(__linux__)
        w->fd = inotify_init1(IN_NONBLOCK);
        if (w->fd < 0) {
            free(w);
            kz_ext_recover("E_EXT_WATCH_FAIL");
            *out = kz_kir_i64(0);
            return 1;
        }
        w->wd = inotify_add_watch(w->fd, path, IN_MODIFY | IN_CREATE | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO);
        if (w->wd < 0) {
            close(w->fd);
            free(w);
            kz_ext_recover("E_EXT_WATCH_FAIL");
            *out = kz_kir_i64(0);
            return 1;
        }
#else
        free(w);
        kz_ext_recover("E_EXT_WATCH_UNSUPPORTED");
        *out = kz_kir_i64(0);
        return 1;
#endif
        h = kz_ext_slot_put(g_slots, WATCH_MAX, &g_next, WATCH_TAG, w);
        if (!h) {
            close(w->wd);
            close(w->fd);
            free(w);
            kz_ext_recover("E_EXT_WATCH_FAIL");
            *out = kz_kir_i64(0);
            return 1;
        }
        *out = kz_kir_i64(h);
        return 1;
    }
    if (strcmp(name, "watch_poll") == 0 && nargs >= 1) {
        Watch *w = (Watch *)kz_ext_slot_get(g_slots, WATCH_MAX, WATCH_TAG, kz_ext_i64(args[0]));
        if (!w) {
            kz_ext_recover("E_EXT_WATCH_HANDLE");
            *out = kz_kir_bool(0);
            return 1;
        }
#ifdef __APPLE__
        {
            struct kevent ke;
            struct timespec ts;
            ts.tv_sec = 0;
            ts.tv_nsec = 100000000;
            *out = kz_kir_bool(kevent(w->fd, NULL, 0, &ke, 1, &ts) > 0);
            return 1;
        }
#elif defined(__linux__)
        {
            char buf[256];
            *out = kz_kir_bool(read(w->fd, buf, sizeof buf) > 0);
            return 1;
        }
#else
        *out = kz_kir_bool(0);
        return 1;
#endif
    }
    if (strcmp(name, "watch_close") == 0 && nargs >= 1) {
        Watch *w = (Watch *)kz_ext_slot_close(g_slots, WATCH_MAX, WATCH_TAG, kz_ext_i64(args[0]));
        if (!w) {
            kz_ext_recover("E_EXT_WATCH_HANDLE");
            *out = kz_kir_bool(0);
            return 1;
        }
        if (w->wd >= 0) close(w->wd);
        if (w->fd >= 0) close(w->fd);
        free(w);
        *out = kz_kir_bool(1);
        return 1;
    }
    if (g_prev) return g_prev(name, nargs, args, out);
    return 0;
}

static void watch_shutdown(void)
{
    uint32_t i;
    for (i = 0; i < WATCH_MAX; i++) {
        Watch *w = (Watch *)g_slots[i].ptr;
        if (!w) continue;
        if (w->wd >= 0) close(w->wd);
        if (w->fd >= 0) close(w->fd);
        free(w);
        g_slots[i].ptr = NULL;
    }
}

void kz_ext_register_watch(void)
{
    KzExtDesc d;
    g_prev = kz_kir_rt_get_ext();
    d.abi_version = KAZE_EXT_ABI_VERSION;
    d.name = "watch";
    d.required_cap = "memory";
    d.dispatch = watch_dispatch;
    d.shutdown = watch_shutdown;
    kz_ext_register(&d);
}
