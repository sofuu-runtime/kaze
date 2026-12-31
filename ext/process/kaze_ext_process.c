/* kaze_ext_process.c -- posix_spawn, no implicit shell, mandatory wait timeout. */
#include "kaze_ext_process.h"
#include "kaze_ext_abi.h"

#include <errno.h>
#include <signal.h>
#include <spawn.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

#define PROC_MAX 16
#define PROC_TAG 0x41u

typedef struct {
    pid_t pid;
    int reaped;
    int status;
} Proc;

static kz_kir_ext_fn g_prev = NULL;
static KzExtSlot g_slots[PROC_MAX];
static uint32_t g_next = 1;

static int path_denied(const char *prog)
{
    if (!prog || !prog[0]) return 1;
    if (strstr(prog, "..") != NULL) return 1;
    if (strcmp(prog, "/bin/sh") == 0 || strcmp(prog, "/bin/bash") == 0 ||
        strcmp(prog, "/usr/bin/sh") == 0 || strcmp(prog, "/usr/bin/bash") == 0 ||
        strcmp(prog, "sh") == 0 || strcmp(prog, "bash") == 0)
        return 1;
    return 0;
}

static int proc_dispatch(const char *name, int64_t nargs, KzKirVal *args, KzKirVal *out)
{
    if (!name || strncmp(name, "proc_", 5) != 0) {
        if (g_prev) return g_prev(name, nargs, args, out);
        return 0;
    }
    kz_ext_require_cap("proc");
    if (strcmp(name, "proc_spawn") == 0 && nargs >= 1) {
        const char *prog = kz_ext_cstr(args[0]);
        char *argv[8];
        int argc = 0;
        pid_t pid = 0;
        Proc *p;
        int64_t h;
        int i;
        if (path_denied(prog)) {
            kz_ext_recover("E_EXT_PROC_DENIED");
            *out = kz_kir_i64(0);
            return 1;
        }
        argv[argc++] = (char *)prog;
        for (i = 1; i < nargs && argc < 7; i++) {
            const char *a = kz_ext_cstr(args[i]);
            if (a && strcmp(a, "-c") == 0 && path_denied(prog)) {
                kz_ext_recover("E_EXT_PROC_DENIED");
                *out = kz_kir_i64(0);
                return 1;
            }
            argv[argc++] = (char *)(a ? a : "");
        }
        argv[argc] = NULL;
        if (posix_spawn(&pid, prog, NULL, NULL, argv, environ) != 0) {
            kz_ext_recover("E_EXT_PROC_SPAWN");
            *out = kz_kir_i64(0);
            return 1;
        }
        p = (Proc *)calloc(1, sizeof *p);
        if (!p) {
            kill(pid, SIGKILL);
            waitpid(pid, NULL, 0);
            kz_ext_recover("E_EXT_PROC_SPAWN");
            *out = kz_kir_i64(0);
            return 1;
        }
        p->pid = pid;
        h = kz_ext_slot_put(g_slots, PROC_MAX, &g_next, PROC_TAG, p);
        if (!h) {
            kill(pid, SIGKILL);
            waitpid(pid, NULL, 0);
            free(p);
            kz_ext_recover("E_EXT_PROC_SPAWN");
            *out = kz_kir_i64(0);
            return 1;
        }
        *out = kz_kir_i64(h);
        return 1;
    }
    if (strcmp(name, "proc_spawn_shell") == 0) {
        kz_ext_recover("E_EXT_PROC_DENIED");
        *out = kz_kir_i64(0);
        return 1;
    }
    if (strcmp(name, "proc_wait") == 0 && nargs >= 2) {
        Proc *p = (Proc *)kz_ext_slot_get(g_slots, PROC_MAX, PROC_TAG, kz_ext_i64(args[0]));
        int64_t timeout_ms = kz_ext_i64(args[1]);
        int64_t waited = 0;
        if (!p) {
            kz_ext_recover("E_EXT_PROC_HANDLE");
            *out = kz_kir_i64(-1);
            return 1;
        }
        if (timeout_ms <= 0) {
            kz_ext_recover("E_EXT_PROC_TIMEOUT");
            *out = kz_kir_i64(-1);
            return 1;
        }
        if (p->reaped) {
            *out = kz_kir_i64(WIFEXITED(p->status) ? WEXITSTATUS(p->status) : 70);
            return 1;
        }
        while (waited <= timeout_ms) {
            pid_t r = waitpid(p->pid, &p->status, WNOHANG);
            if (r == p->pid) {
                p->reaped = 1;
                *out = kz_kir_i64(WIFEXITED(p->status) ? WEXITSTATUS(p->status) : 70);
                return 1;
            }
            if (r < 0 && errno != EINTR) {
                kz_ext_recover("E_EXT_PROC_WAIT");
                *out = kz_kir_i64(-1);
                return 1;
            }
            {
                struct timespec ts;
                ts.tv_sec = 0;
                ts.tv_nsec = 10 * 1000 * 1000;
                nanosleep(&ts, NULL);
            }
            waited += 10;
        }
        kill(p->pid, SIGKILL);
        waitpid(p->pid, &p->status, 0);
        p->reaped = 1;
        kz_ext_recover("E_EXT_PROC_TIMEOUT");
        *out = kz_kir_i64(-1);
        return 1;
    }
    if (strcmp(name, "proc_close") == 0 && nargs >= 1) {
        Proc *p = (Proc *)kz_ext_slot_close(g_slots, PROC_MAX, PROC_TAG, kz_ext_i64(args[0]));
        if (p) {
            if (!p->reaped) {
                kill(p->pid, SIGKILL);
                waitpid(p->pid, NULL, 0);
            }
            free(p);
        }
        *out = kz_kir_bool(1);
        return 1;
    }
    if (g_prev) return g_prev(name, nargs, args, out);
    return 0;
}

static void proc_shutdown(void)
{
    uint32_t i;
    for (i = 0; i < PROC_MAX; i++) {
        Proc *p = (Proc *)g_slots[i].ptr;
        if (!p) continue;
        if (!p->reaped) {
            kill(p->pid, SIGKILL);
            waitpid(p->pid, NULL, 0);
        }
        free(p);
        g_slots[i].ptr = NULL;
    }
}

void kz_ext_register_process(void)
{
    KzExtDesc d;
    g_prev = kz_kir_rt_get_ext();
    d.abi_version = KAZE_EXT_ABI_VERSION;
    d.name = "process";
    d.required_cap = "proc";
    d.dispatch = proc_dispatch;
    d.shutdown = proc_shutdown;
    kz_ext_register(&d);
}
