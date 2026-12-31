/* kaze_ext_signal.c -- explicit sigaction handlers. */
#include "kaze_ext_signal.h"
#include "kaze_ext_abi.h"

#include <signal.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>

#define SIG_MAX 8
#define SIG_TAG 0x42u

typedef struct {
    int signo;
} SigWatch;

static kz_kir_ext_fn g_prev = NULL;
static KzExtSlot g_slots[SIG_MAX];
static uint32_t g_next = 1;
static volatile sig_atomic_t g_pending[32];

static void sig_handler(int signo)
{
    if (signo > 0 && signo < 32) g_pending[signo] = 1;
}

static int signo_ok(int signo)
{
    if (signo <= 0 || signo >= 32) return 0;
    if (signo == SIGKILL || signo == SIGSTOP) return 0;
    return 1;
}

static int sig_dispatch(const char *name, int64_t nargs, KzKirVal *args, KzKirVal *out)
{
    if (!name || strncmp(name, "sig_", 4) != 0) {
        if (g_prev) return g_prev(name, nargs, args, out);
        return 0;
    }
    kz_ext_require_cap("proc");
    if (strcmp(name, "sig_usr1") == 0) {
        *out = kz_kir_i64(SIGUSR1);
        return 1;
    }
    if (strcmp(name, "sig_watch") == 0 && nargs >= 1) {
        int signo = (int)kz_ext_i64(args[0]);
        SigWatch *w;
        struct sigaction sa;
        int64_t h;
        if (!signo_ok(signo)) {
            kz_ext_recover("E_EXT_SIGNAL_UNSUPPORTED");
            *out = kz_kir_i64(0);
            return 1;
        }
        memset(&sa, 0, sizeof sa);
        sa.sa_handler = sig_handler;
        sigemptyset(&sa.sa_mask);
        if (sigaction(signo, &sa, NULL) != 0) {
            kz_ext_recover("E_EXT_SIGNAL_UNSUPPORTED");
            *out = kz_kir_i64(0);
            return 1;
        }
        w = (SigWatch *)calloc(1, sizeof *w);
        if (!w) {
            kz_ext_recover("E_EXT_SIGNAL_UNSUPPORTED");
            *out = kz_kir_i64(0);
            return 1;
        }
        w->signo = signo;
        g_pending[signo] = 0;
        h = kz_ext_slot_put(g_slots, SIG_MAX, &g_next, SIG_TAG, w);
        if (!h) {
            free(w);
            kz_ext_recover("E_EXT_SIGNAL_UNSUPPORTED");
            *out = kz_kir_i64(0);
            return 1;
        }
        *out = kz_kir_i64(h);
        return 1;
    }
    if (strcmp(name, "sig_raise") == 0 && nargs >= 1) {
        int signo = (int)kz_ext_i64(args[0]);
        if (!signo_ok(signo) || raise(signo) != 0) {
            kz_ext_recover("E_EXT_SIGNAL_UNSUPPORTED");
            *out = kz_kir_bool(0);
            return 1;
        }
        *out = kz_kir_bool(1);
        return 1;
    }
    if (strcmp(name, "sig_pending") == 0 && nargs >= 1) {
        SigWatch *w = (SigWatch *)kz_ext_slot_get(g_slots, SIG_MAX, SIG_TAG, kz_ext_i64(args[0]));
        int hit;
        if (!w) {
            kz_ext_recover("E_EXT_SIGNAL_HANDLE");
            *out = kz_kir_bool(0);
            return 1;
        }
        hit = g_pending[w->signo] != 0;
        g_pending[w->signo] = 0;
        *out = kz_kir_bool(hit);
        return 1;
    }
    if (strcmp(name, "sig_close") == 0 && nargs >= 1) {
        SigWatch *w = (SigWatch *)kz_ext_slot_close(g_slots, SIG_MAX, SIG_TAG, kz_ext_i64(args[0]));
        if (!w) {
            kz_ext_recover("E_EXT_SIGNAL_HANDLE");
            *out = kz_kir_bool(0);
            return 1;
        }
        signal(w->signo, SIG_DFL);
        free(w);
        *out = kz_kir_bool(1);
        return 1;
    }
    if (g_prev) return g_prev(name, nargs, args, out);
    return 0;
}

static void sig_shutdown(void)
{
    uint32_t i;
    for (i = 0; i < SIG_MAX; i++) {
        SigWatch *w = (SigWatch *)g_slots[i].ptr;
        if (!w) continue;
        signal(w->signo, SIG_DFL);
        free(w);
        g_slots[i].ptr = NULL;
    }
}

void kz_ext_register_signal(void)
{
    KzExtDesc d;
    g_prev = kz_kir_rt_get_ext();
    d.abi_version = KAZE_EXT_ABI_VERSION;
    d.name = "signal";
    d.required_cap = "proc";
    d.dispatch = sig_dispatch;
    d.shutdown = sig_shutdown;
    kz_ext_register(&d);
}
