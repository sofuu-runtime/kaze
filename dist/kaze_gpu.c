/* kaze_gpu.c -- storage and policy for the optional GPU hook table. */
#include "kaze_gpu.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

kaze_gpu_hooks_t kaze_gpu_hooks;

/* Phase 18: a build can link more than one named backend (Metal, Vulkan and
 * WebGPU all register from constructors). Each named backend lands in this
 * registry instead of overwriting the table, so KAZE_GPU can pick the one the
 * operator asked for. Unnamed tables (the Phase 19 stub tests) install
 * directly in kaze_gpu_hooks as before. */
#define KAZE_GPU_BACKENDS_MAX 8
typedef struct kaze_gpu_backend_entry {
    char name[16];
    kaze_gpu_hooks_t hooks;
} kaze_gpu_backend_entry;

static kaze_gpu_backend_entry g_backends[KAZE_GPU_BACKENDS_MAX];
static size_t g_nbackends;
static kaze_gpu_hooks_t g_direct_hooks;
static int g_direct_install;

static int kaze_gpu_generic_on(const char *on)
{
    return strcmp(on, "1") == 0 || strcmp(on, "on") == 0 ||
           strcmp(on, "true") == 0 || strcmp(on, "yes") == 0;
}

static const kaze_gpu_backend_entry *kaze_gpu_find(const char *name)
{
    size_t i;
    for (i = 0; i < g_nbackends; i++) {
        if (strcmp(g_backends[i].name, name) == 0) {
            return &g_backends[i];
        }
    }
    return NULL;
}

void kaze_gpu_register(const kaze_gpu_hooks_t *hooks)
{
    size_t i;
    if (hooks == NULL) {
        memset(&kaze_gpu_hooks, 0, sizeof(kaze_gpu_hooks));
        memset(&g_direct_hooks, 0, sizeof(g_direct_hooks));
        g_direct_install = 0;
        return;
    }
    if (hooks->name != NULL && hooks->name[0] != '\0') {
        kaze_gpu_backend_entry *entry = NULL;
        for (i = 0; i < g_nbackends; i++) {
            if (strcmp(g_backends[i].name, hooks->name) == 0) {
                entry = &g_backends[i];
                break;
            }
        }
        if (entry == NULL && g_nbackends < KAZE_GPU_BACKENDS_MAX) {
            entry = &g_backends[g_nbackends++];
            snprintf(entry->name, sizeof entry->name, "%s", hooks->name);
        }
        if (entry != NULL) {
            entry->hooks = *hooks;
            entry->hooks.name = entry->name;
        }
        return;
    }
    g_direct_hooks = *hooks;
    kaze_gpu_hooks = *hooks;
    g_direct_install = 1;
}

bool kaze_gpu_strict(void)
{
    const char *v = getenv("KAZE_GPU_CPU_FALLBACKS");
    return v != NULL && v[0] == '0' && v[1] == '\0';
}

/* Called by every op that has no backend dispatch.  In strict mode this stops
 * the run: a gate that asked for zero CPU fallbacks must not silently get a
 * CPU result for one op. */
void kaze_gpu_fallback(const char *what)
{
    if (!kaze_gpu_strict()) {
        return;
    }
    fprintf(stderr, "E_KAZE_GPU_FALLBACK: %s ran on the CPU under KAZE_GPU_CPU_FALLBACKS=0\n",
            what != NULL ? what : "an operation");
    exit(70);
}

const char *kaze_gpu_backend_name(void)
{
    return kaze_gpu_hooks.name;
}

bool kaze_gpu_cpu_requested(void)
{
    const char *on = getenv("KAZE_GPU");
    if (on == NULL || on[0] == '\0') {
        return false;
    }
    if ((on[0] == '0' && on[1] == '\0') || strcmp(on, "cpu") == 0) {
        return true;
    }
    return false;
}

/* Resolve KAZE_GPU against the installed tables. Returns the table that should
 * serve this process, or NULL for the CPU path. An unset/0/cpu request never
 * selects a backend; a named request needs a backend of that name; a generic
 * request (KAZE_GPU=1/on/true/yes) prefers the direct stub, then Metal,
 * Vulkan, WebGPU, matching Phase 19's Metal-on-Apple behaviour. */
static int kaze_gpu_pick(void)
{
    static const char *generic_order[] = { "metal", "vulkan", "wgpu" };
    const char *on = getenv("KAZE_GPU");
    size_t i;

    if (on == NULL || on[0] == '\0' || (on[0] == '0' && on[1] == '\0') ||
        strcmp(on, "cpu") == 0) {
        return 0;
    }
    if (!kaze_gpu_generic_on(on)) {
        const kaze_gpu_backend_entry *entry = kaze_gpu_find(on);
        if (entry != NULL) {
            kaze_gpu_hooks = entry->hooks;
            return 1;
        }
        return 0;
    }
    if (g_direct_install && g_direct_hooks.available != NULL) {
        kaze_gpu_hooks = g_direct_hooks;
        return 1;
    }
    for (i = 0; i < sizeof generic_order / sizeof generic_order[0]; i++) {
        const kaze_gpu_backend_entry *entry = kaze_gpu_find(generic_order[i]);
        if (entry != NULL && entry->hooks.available != NULL) {
            kaze_gpu_hooks = entry->hooks;
            return 1;
        }
    }
    return 0;
}

bool kaze_gpu_active(void)
{
    if (!kaze_gpu_pick()) {
        return false;
    }
    if (kaze_gpu_hooks.available == NULL) {
        return false;
    }
    return kaze_gpu_hooks.available();
}

void kaze_gpu_flush_caches(void)
{
    size_t i;
    for (i = 0; i < g_nbackends; i++) {
        if (g_backends[i].hooks.flush_cache != NULL) {
            g_backends[i].hooks.flush_cache();
        }
    }
    if (g_direct_install && g_direct_hooks.flush_cache != NULL) {
        g_direct_hooks.flush_cache();
    }
}

/* A gate that only compares two loss numbers cannot tell "the GPU ran and
 * agreed" from "the GPU was never used". KAZE_GPU_TRACE=1 makes each backend
 * announce its first dispatch of an operation on stderr, so a test can assert
 * the GPU path was actually taken. */
bool kaze_gpu_want(int64_t elements)
{
    if (!kaze_gpu_active()) {
        return false;
    }
    return kaze_gpu_strict() || elements >= KAZE_GPU_MIN_ELEMS;
}

void kaze_gpu_trace(const char *what)
{
    static const char *seen[32];
    static size_t count;

    if (getenv("KAZE_GPU_TRACE") == NULL || what == NULL) {
        return;
    }
    /* Announce each distinct operation once per process: a training step
     * dispatches the same GEMM thousands of times and a flood of identical
     * lines would hide the one op that never reached the backend. */
    {
        size_t i;
        for (i = 0; i < count; i++) {
            if (strcmp(seen[i], what) == 0) {
                return;
            }
        }
        if (count < sizeof seen / sizeof seen[0]) {
            seen[count++] = what;
        }
    }
    fprintf(stderr, "kaze-gpu: %s dispatched\n", what);
}
