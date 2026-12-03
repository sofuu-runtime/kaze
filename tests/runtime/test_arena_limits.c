/* tests/runtime/test_arena_limits.c — the arena reports exhaustion through the
 * trap handler and returns NULL; it never calls exit() from library code
 * (RT-F-7). A trap must not consume the remaining walkable space either.
 */
#include "rt_common.h"

static void test_caller_arena(void)
{
    unsigned char storage[1000];
    kaze_arena_t arena;
    void *a;
    void *b;
    void *c;

    kaze_arena_init(&arena, storage, sizeof storage);
    rt_forget_trap();
    a = kmalloc(&arena, 400);
    b = kmalloc(&arena, 400);
    RT_CHECK(a != NULL && b != NULL, "two modest allocations fit the arena");
    c = kmalloc(&arena, 400);
    RT_CHECK(c == NULL, "the third allocation is refused");
    RT_CHECK(strcmp(rt_last_code, "E_KAZE_OOM") == 0,
             "exhaustion is reported as E_KAZE_OOM");
    RT_CHECK(kaze_arena_failed(&arena), "the arena records that it failed");
    RT_CHECK(kmalloc(&arena, 32) != NULL,
             "a smaller request still succeeds after the refusal");
}

static void test_heap_cap(void)
{
    kaze_arena_t arena;

    if (setenv("KAZE_ARENA_MAX_BYTES", "1024", 1) != 0) {
        fprintf(stderr, "arena: could not set KAZE_ARENA_MAX_BYTES\n");
        exit(2);
    }
    rt_forget_trap();
    RT_CHECK(kaze_arena_init_heap(&arena, 256), "a tiny heap arena initialises");
    RT_CHECK(kmalloc(&arena, 4096) == NULL,
             "a growth past KAZE_ARENA_MAX_BYTES is refused");
    RT_CHECK(strcmp(rt_last_code, "E_KAZE_OOM") == 0,
             "the cap is reported as E_KAZE_OOM, not exit(70)");
    kaze_arena_free(&arena);
    (void)unsetenv("KAZE_ARENA_MAX_BYTES");
}

int main(void)
{
    rt_install_sink();
    test_caller_arena();
    test_heap_cap();
    return rt_report("test_arena_limits");
}
