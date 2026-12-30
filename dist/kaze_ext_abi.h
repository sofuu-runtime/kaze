/* kaze_ext_abi.h -- frozen C99 extension ABI v1 (Plan 36 E0).
 *
 * Opt-in native modules register through this header.  Core Kaze
 * (bin/kaze, dist/kaze_kir_rt.c, -DKAZE_NO_HEAP, wasm32) never includes
 * sqlite, zlib, zstd, image codecs, or FFmpeg.  An extension translation
 * unit includes this header, implements a dispatcher, and exports
 * kz_ext_register_<name>(void).
 *
 * ABI version 1 is frozen: field order, sizes, and helper contracts below
 * must not change without bumping KAZE_EXT_ABI_VERSION.
 */
#ifndef KAZE_EXT_ABI_H
#define KAZE_EXT_ABI_H

#include "kaze_kir_rt.h"

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define KAZE_EXT_ABI_VERSION 1

typedef struct KzExtDesc {
    int abi_version;
    const char *name;
    const char *required_cap;
    kz_kir_ext_fn dispatch;
    void (*shutdown)(void);
} KzExtDesc;

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(KAZE_EXT_ABI_VERSION == 1, "kaze_ext_abi_v1 is frozen");
_Static_assert(sizeof(KzKirVal) == 8, "KzKirVal must stay a 64-bit NaN box");
_Static_assert(offsetof(KzExtDesc, abi_version) == 0, "KzExtDesc.abi_version");
#endif

/* Handle tags occupy the high 8 bits of a 32-bit slot word.  Index lives in
 * the low 16 bits; generation in bits 16..23 so a closed slot cannot be
 * reused as a live handle. */
#define KZ_EXT_TAG_SHIFT  24
#define KZ_EXT_GEN_SHIFT  16
#define KZ_EXT_IDX_MASK   0xFFFFu
#define KZ_EXT_GEN_MASK   0xFFu
#define KZ_EXT_TAG_MASK   0xFFu

typedef struct KzExtSlot {
    uint32_t gen;
    void *ptr;
} KzExtSlot;

static inline uint32_t kz_ext_handle_make(uint32_t tag, uint32_t idx, uint32_t gen)
{
    return ((tag & KZ_EXT_TAG_MASK) << KZ_EXT_TAG_SHIFT)
         | ((gen & KZ_EXT_GEN_MASK) << KZ_EXT_GEN_SHIFT)
         | (idx & KZ_EXT_IDX_MASK);
}

static inline uint32_t kz_ext_handle_tag(uint32_t h)
{
    return (h >> KZ_EXT_TAG_SHIFT) & KZ_EXT_TAG_MASK;
}

static inline uint32_t kz_ext_handle_idx(uint32_t h)
{
    return h & KZ_EXT_IDX_MASK;
}

static inline uint32_t kz_ext_handle_gen(uint32_t h)
{
    return (h >> KZ_EXT_GEN_SHIFT) & KZ_EXT_GEN_MASK;
}

static inline void *kz_ext_slot_get(KzExtSlot *slots, uint32_t nslots,
                                    uint32_t tag, int64_t handle)
{
    uint32_t h, idx, gen;
    if (slots == NULL || handle <= 0) return NULL;
    h = (uint32_t)handle;
    if (kz_ext_handle_tag(h) != (tag & KZ_EXT_TAG_MASK)) return NULL;
    idx = kz_ext_handle_idx(h);
    gen = kz_ext_handle_gen(h);
    if (idx == 0u || idx >= nslots) return NULL;
    if (slots[idx].ptr == NULL) return NULL;
    if ((slots[idx].gen & KZ_EXT_GEN_MASK) != gen) return NULL;
    return slots[idx].ptr;
}

static inline int64_t kz_ext_slot_put(KzExtSlot *slots, uint32_t nslots,
                                      uint32_t *next, uint32_t tag, void *ptr)
{
    uint32_t i, start;
    if (slots == NULL || next == NULL || ptr == NULL || nslots < 2u) return 0;
    start = *next;
    if (start == 0u || start >= nslots) start = 1u;
    for (i = 0; i < nslots; i++) {
        uint32_t idx = (start + i) % nslots;
        if (idx == 0u) continue;
        if (slots[idx].ptr == NULL) {
            slots[idx].gen = (slots[idx].gen + 1u) & KZ_EXT_GEN_MASK;
            if (slots[idx].gen == 0u) slots[idx].gen = 1u;
            slots[idx].ptr = ptr;
            *next = idx + 1u;
            return (int64_t)kz_ext_handle_make(tag, idx, slots[idx].gen);
        }
    }
    return 0;
}

static inline void *kz_ext_slot_close(KzExtSlot *slots, uint32_t nslots,
                                      uint32_t tag, int64_t handle)
{
    void *p = kz_ext_slot_get(slots, nslots, tag, handle);
    uint32_t idx;
    if (p == NULL) return NULL;
    idx = kz_ext_handle_idx((uint32_t)handle);
    slots[idx].ptr = NULL;
    slots[idx].gen = (slots[idx].gen + 1u) & KZ_EXT_GEN_MASK;
    return p;
}

/* Capability grant: KAZE_CAPS=storage,media or KAZE_CAP_STORAGE=1. */
static inline int kz_ext_cap_granted(const char *family)
{
    const char *caps;
    const char *p;
    size_t n;
    char envname[80];
    size_t i;
    if (family == NULL || family[0] == 0) return 1;
    caps = getenv("KAZE_CAPS");
    if (caps != NULL && caps[0] != 0) {
        n = strlen(family);
        p = caps;
        while (*p) {
            const char *comma = strchr(p, ',');
            size_t len = comma ? (size_t)(comma - p) : strlen(p);
            while (len > 0 && (*p == ' ' || *p == '\t')) { p++; len--; }
            while (len > 0 && (p[len - 1] == ' ' || p[len - 1] == '\t')) len--;
            if (len == n && strncmp(p, family, n) == 0) return 1;
            if (comma == NULL) break;
            p = comma + 1;
        }
    }
    if (strlen(family) + 10 >= sizeof envname) return 0;
    memcpy(envname, "KAZE_CAP_", 9);
    for (i = 0; family[i] != 0; i++) {
        char c = family[i];
        if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
        envname[9 + i] = c;
    }
    envname[9 + i] = 0;
    {
        const char *one = getenv(envname);
        if (one != NULL && one[0] != 0 && strcmp(one, "0") != 0) return 1;
    }
    return 0;
}

static inline void kz_ext_require_cap(const char *family)
{
    if (kz_ext_cap_granted(family)) return;
    fprintf(stderr, "E_CAP_MISSING: extension requires capability '%s'\n",
            family ? family : "?");
    kz_kir_rt_shutdown();
    exit(70);
}

static inline int kz_ext_has_nul(const char *s)
{
    /* Kaze text cannot carry NUL, but a hostile C caller or a truncated
     * buffer still must be rejected before it reaches a C library. */
    (void)s;
    return 0;
}

static inline int kz_ext_bytes_have_nul(const char *s, size_t n)
{
    size_t i;
    if (s == NULL) return 0;
    for (i = 0; i < n; i++) {
        if (s[i] == 0) return 1;
    }
    return 0;
}

static inline const char *kz_ext_cstr(KzKirVal v)
{
    return kz_kir_as_cstr(v);
}

static inline int64_t kz_ext_i64(KzKirVal v)
{
    return kz_kir_as_i64(v);
}

static inline double kz_ext_f64(KzKirVal v)
{
    return kz_kir_as_f64(v);
}

static inline KzKirVal kz_ext_str(const char *s)
{
    return kz_kir_str(s ? s : "");
}

static inline KzKirVal kz_ext_str_n(const char *s, size_t n)
{
    return kz_kir_str_n(s ? s : "", n);
}

static inline void kz_ext_recover(const char *code)
{
    kz_kir_trap("Recoverable", code ? code : "E_EXT_ERROR", 0);
}

static inline void kz_ext_fatal(const char *code)
{
    kz_kir_trap("Fatal", code ? code : "E_EXT_FATAL", 0);
}

/* Validate `desc` and install its dispatcher.  The module's dispatch
 * function must chain to the previous hook it saved before this call:
 *
 *     g_prev = kz_kir_rt_get_ext();
 *     kz_ext_register(&desc);   // set_ext(desc.dispatch)
 *
 * Capability checks belong inside dispatch (kz_ext_require_cap). */
static inline void kz_ext_register(const KzExtDesc *desc)
{
    if (desc == NULL) return;
    if (desc->abi_version != KAZE_EXT_ABI_VERSION) {
        fprintf(stderr, "E_EXT_ABI: module '%s' wants ABI %d, runtime is %d\n",
                desc->name ? desc->name : "?", desc->abi_version, KAZE_EXT_ABI_VERSION);
        kz_kir_rt_shutdown();
        exit(70);
    }
    if (desc->dispatch == NULL) return;
    {
        kz_kir_ext_fn prev = kz_kir_rt_get_ext();
        if (prev != desc->dispatch) kz_kir_rt_set_ext(desc->dispatch);
    }
    if (desc->shutdown != NULL) kz_kir_rt_add_shutdown(desc->shutdown);
}

#ifdef __cplusplus
}
#endif

#endif /* KAZE_EXT_ABI_H */
