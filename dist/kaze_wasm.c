/* kaze_wasm.c -- the wasm32 board layer for a KAZE_NO_HEAP build.
 *
 * KAZE_NO_HEAP keeps the arena free of malloc: kaze_rt.c then has no
 * kaze_arena_init_heap / kaze_arena_free / kaze_arena_adopt, and kaze_rt.h
 * declares them as the board layer's job. On a microcontroller that layer is
 * the silicon linker script; under WebAssembly it is a static linear-memory
 * pool defined here.
 *
 * The pool is a monotonic carve of one static byte array. An arena that is
 * freed (the tensor step arena is freed and reopened every step) keeps its
 * storage: kaze_arena_free marks the slot reusable and the next init for a
 * request that fits re-binds it instead of carving again. Without that, a
 * training loop would exhaust linear memory one step at a time.
 *
 * Compiled with no KAZE_NO_HEAP this file defines nothing, so it can be listed
 * in every link.
 */
#include "kaze_rt.h"

#ifdef KAZE_NO_HEAP

#ifndef KAZE_STATIC_POOL_BYTES
#define KAZE_STATIC_POOL_BYTES ((size_t)32u * 1024u * 1024u)
#endif

#define KZ_WASM_SLOTS 16

static unsigned char kz_wasm_pool[KAZE_STATIC_POOL_BYTES];

typedef struct {
    unsigned char *base;
    size_t cap;
    int live;
} kz_wasm_slot;

static kz_wasm_slot kz_wasm_slots[KZ_WASM_SLOTS];
static size_t kz_wasm_used;

static size_t kz_wasm_align8(size_t n)
{
    size_t pad = (8u - (n & 7u)) & 7u;
    if (n > (size_t)-1 - pad) return (size_t)-1;
    return n + pad;
}

bool kaze_arena_init_heap(kaze_arena_t *arena, size_t capacity)
{
    size_t i;
    unsigned char *base = NULL;
    if (arena == NULL || capacity == 0 || capacity > sizeof kz_wasm_pool) return false;
    /* Reuse a freed slot that is large enough. */
    for (i = 0; i < KZ_WASM_SLOTS; i++) {
        if (!kz_wasm_slots[i].live && kz_wasm_slots[i].base != NULL &&
            kz_wasm_slots[i].cap >= capacity) {
            base = kz_wasm_slots[i].base;
            kz_wasm_slots[i].live = 1;
            break;
        }
    }
    if (base == NULL) {
        size_t off = kz_wasm_align8(kz_wasm_used);
        size_t slot = KZ_WASM_SLOTS;
        if (off > sizeof kz_wasm_pool || capacity > sizeof kz_wasm_pool - off) return false;
        for (i = 0; i < KZ_WASM_SLOTS; i++) {
            if (kz_wasm_slots[i].base == NULL) { slot = i; break; }
        }
        if (slot == KZ_WASM_SLOTS) return false;
        base = kz_wasm_pool + off;
        kz_wasm_used = off + capacity;
        kz_wasm_slots[slot].base = base;
        kz_wasm_slots[slot].cap = capacity;
        kz_wasm_slots[slot].live = 1;
    }
    kaze_arena_init(arena, base, capacity);
    return true;
}

void kaze_arena_free(kaze_arena_t *arena)
{
    size_t i;
    if (arena == NULL) return;
    for (i = 0; i < KZ_WASM_SLOTS; i++) {
        if (kz_wasm_slots[i].base == arena->base) kz_wasm_slots[i].live = 0;
    }
    memset(arena, 0, sizeof *arena);
}

/* No worker slices exist in a no-heap wasm build (pthreads are compiled out).
 * kaze_arena_adopt is already defined by kaze_rt.c's no-heap branch. */

/* ---- JS stdout/stdin bindings ------------------------------------------
 * stdout/stderr go through Emscripten's libc. Input is a linear buffer the JS
 * host writes before a run; exported so the worker can call it directly. */
static const char *kz_wasm_input;
static size_t kz_wasm_input_len;

void kaze_wasm_set_input(const char *text, size_t len)
{
    kz_wasm_input = text;
    kz_wasm_input_len = len;
}

size_t kaze_wasm_input_size(void)
{
    return kz_wasm_input_len;
}

const char *kaze_wasm_input_data(void)
{
    return kz_wasm_input != NULL ? kz_wasm_input : "";
}

#else /* !KAZE_NO_HEAP */

/* Keep the translation unit C99-valid and empty. */
typedef int kz_wasm_unused;

#endif /* KAZE_NO_HEAP */
