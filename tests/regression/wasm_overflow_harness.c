/* Regression harness for the Batch 2 kaze_wasm.c SIZE_MAX overflow fix.
 *
 * The old board layer aligned with `(n + 7u) & ~7u` and bounded a carve with
 * `off + capacity > sizeof pool`. Both wrap for huge values: align8(SIZE_MAX)
 * became 0 and, after a small carve, a capacity near SIZE_MAX made the sum
 * wrap below the pool size, so the arena was handed a capacity far larger
 * than its storage. This harness includes kaze_wasm.c so it can assert the
 * overflow-safe arithmetic directly, then exercises the public init path.
 *
 * Build (from the repo root):
 *   cc -std=c99 -O2 -DKAZE_NO_HEAP -I dist \
 *      tests/regression/wasm_overflow_harness.c dist/kaze_rt.c -lm -o harness
 */
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include "kaze_rt.h"
#include "kaze_wasm.c"

static int fails;

static void ck(int cond, const char *label)
{
    if (cond) {
        printf("PASS %s\n", label);
    } else {
        printf("FAIL %s\n", label);
        fails++;
    }
}

int main(void)
{
    kaze_arena_t a;
    memset(&a, 0, sizeof a);

    ck(kz_wasm_align8(0) == 0, "align8(0)");
    ck(kz_wasm_align8(1) == 8, "align8(1) == 8");
    ck(kz_wasm_align8(8) == 8, "align8(8) == 8");
    ck(kz_wasm_align8(9) == 16, "align8(9) == 16");
    ck(kz_wasm_align8((size_t)-1) == (size_t)-1,
       "align8(SIZE_MAX) saturates instead of wrapping to 0");
    ck(kz_wasm_align8((size_t)-8) == (size_t)-8,
       "align8(SIZE_MAX-7) is already aligned");

    ck(!kaze_arena_init_heap(NULL, 64), "init(NULL) refused");
    ck(!kaze_arena_init_heap(&a, 0), "init(0) refused");
    ck(!kaze_arena_init_heap(&a, (size_t)-1), "init(SIZE_MAX) refused");
    ck(!kaze_arena_init_heap(&a, sizeof kz_wasm_pool + 1),
       "init(pool + 1) refused");
    ck(kaze_arena_init_heap(&a, 4096), "init(4096) succeeds");
    kaze_arena_free(&a);

    /* After a carve, off + capacity must not wrap: the old check accepted a
       capacity that overflowed the sum and returned a bogus arena. */
    ck(!kaze_arena_init_heap(&a, (size_t)-1),
       "init(SIZE_MAX) after a carve refused");
    ck(!kaze_arena_init_heap(&a, (size_t)-1 - 4095),
       "init(SIZE_MAX-4095) after a carve refused");
    ck(!kaze_arena_init_heap(&a, sizeof kz_wasm_pool),
       "init(pool) after a carve refused");
    ck(kaze_arena_init_heap(&a, 64), "init(64) after a carve succeeds");
    kaze_arena_free(&a);

    /* Force the alignment itself to overflow, not just the capacity sum. */
    kz_wasm_used = (size_t)-3;
    ck(!kaze_arena_init_heap(&a, 8192),
       "init(8192) with used near SIZE_MAX refused");
    kz_wasm_used = 0;

    printf("wasm-overflow: %s\n", fails ? "FAIL" : "PASS");
    return fails ? 1 : 0;
}
