/* tests/runtime/test_tape_lifecycle.c — an owned tape survives reset and node
 * growth, and reset never leaves a capacity that the next push cannot back
 * (RT-F-8). ASan is the real assertion: a stale pointer or a write through a
 * NULL node table is a crash here, not a wrong number.
 */
#include "rt_common.h"
#include "kaze_tensor.h"

static void test_reset_and_growth(void)
{
    static unsigned char work_buffer[8 * 1024 * 1024];
    kaze_arena_t work;
    kaze_tape_t *tape;
    int64_t shape[1];
    int step;
    int i;

    shape[0] = 4;
    tape = kaze_tape_new_owned();
    RT_CHECK(tape != NULL, "an owned tape allocates");
    if (tape == NULL) {
        return;
    }
    for (step = 0; step < 3; step++) {
        kaze_tensor_t *a;
        kaze_tensor_t *b;
        kaze_tensor_t *sum;

        kaze_arena_init(&work, work_buffer, sizeof work_buffer);
        for (i = 0; i < 200; i++) {
            kaze_tensor_t *leaf = kaze_tape_leaf(tape, &work, 1, shape);
            RT_CHECK(leaf != NULL, "a leaf tensor appends to the tape");
            if (leaf == NULL) {
                break;
            }
            kaze_tensor_fill(leaf, (float)i);
        }
        a = kaze_tape_leaf(tape, &work, 1, shape);
        b = kaze_tape_leaf(tape, &work, 1, shape);
        RT_CHECK(a != NULL && b != NULL, "operands allocate after growth");
        if (a != NULL && b != NULL) {
            kaze_tensor_fill(a, 1.0f);
            kaze_tensor_fill(b, 2.0f);
            sum = kaze_tape_add(tape, &work, a, b);
            RT_CHECK(sum != NULL, "the tape records an add");
            if (sum != NULL) {
                rt_near(kaze_tensor_get(sum, 0), 3.0f, 0.0f, "add value after growth");
            }
        }
        kaze_tape_reset(tape);
    }
    kaze_arena_free(&work); /* caller-owned storage: nothing to free, but cheap */
}

int main(void)
{
    rt_install_sink();
    test_reset_and_growth();
    return rt_report("test_tape_lifecycle");
}
