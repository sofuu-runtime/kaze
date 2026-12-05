/* tests/phase19/test_amp_rss_199.c -- Plan 19 gate 19.9b, memory half.
 *
 * 500 bf16 AMP steps against fixed [4,2] data.  The parameter arena lives for
 * the whole run and the step arena is reset every iteration, matching
 * tensor_step(); the tape owns its nodes and is reset with kaze_tape_reset().
 *
 * ru_maxrss is sampled after a 100-step warm-up and again at step 500.  Any
 * per-step leak in the tape, gradient or optimizer path shows up as growth
 * between the two samples; an allocator that grows because the live set is
 * actually flat stays inside the tolerance.
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/resource.h>

#include "kaze_tensor.h"

static long rss_kb(void)
{
    struct rusage usage;

    if (getrusage(RUSAGE_SELF, &usage) != 0) {
        return -1;
    }
#ifdef __APPLE__
    return usage.ru_maxrss / 1024;
#else
    return usage.ru_maxrss;
#endif
}

int main(void)
{
    enum { STEPS = 500, WARMUP = 100 };
    kaze_arena_t params, scratch;
    kaze_tape_t *tape;
    kaze_tensor_t *x, *y, *master, *lowp, *m, *v;
    int64_t s42[2] = { 4, 2 }, s41[2] = { 4, 1 }, s21[2] = { 2, 1 };
    float xv[8] = { 0.0f, 1.0f, 1.0f, 0.0f, 0.5f, 0.5f, 1.0f, 1.0f };
    float yv[4] = { 1.0f, 3.0f, 2.0f, 4.0f };
    float wv[2] = { 0.3f, -0.2f };
    double first = 0.0, last = 0.0;
    long rss_warm = 0, rss_end = 0;
    int step, failed = 0;

    if (!kaze_arena_init_heap(&params, 1u << 20) ||
        !kaze_arena_init_heap(&scratch, 4u << 20)) {
        fprintf(stderr, "FAIL arena allocation\n");
        return 1;
    }
    tape = kaze_tape_new_owned();
    x = kaze_tensor_from_f32(&params, xv, 2, s42, "x");
    y = kaze_tensor_from_f32(&params, yv, 2, s41, "y");
    master = kaze_tensor_from_f32(&params, wv, 2, s21, "master");
    lowp = kaze_tensor_zeros(&params, KAZE_DTYPE_BF16, 2, s21);
    m = kaze_tensor_zeros(&params, KAZE_DTYPE_F32, 2, s21);
    v = kaze_tensor_zeros(&params, KAZE_DTYPE_F32, 2, s21);
    if (tape == NULL || x == NULL || y == NULL || master == NULL ||
        lowp == NULL || m == NULL || v == NULL) {
        fprintf(stderr, "FAIL parameter allocation\n");
        return 1;
    }
    kaze_tensor_set(lowp, 0, kaze_tensor_get(master, 0));
    kaze_tensor_set(lowp, 1, kaze_tensor_get(master, 1));

    for (step = 1; step <= STEPS; step++) {
        kaze_tensor_t *tw, *pred, *loss, *gb;
        const kaze_tensor_t *g;
        double now;

        kaze_arena_reset(&scratch);
        kaze_tape_reset(tape);
        tw = kaze_tape_watch(tape, lowp);
        pred = kaze_tape_matmul(tape, &scratch, x, tw);
        loss = kaze_tape_mse(tape, &scratch, pred, y);
        if (pred == NULL || loss == NULL || !kaze_tape_backward(tape, loss)) {
            fprintf(stderr, "FAIL step %d forward/backward\n", step);
            failed = 1;
            break;
        }
        now = (double)kaze_tensor_get(loss, 0);
        if (step == 1) {
            first = now;
        }
        last = now;
        g = kaze_tape_grad(tape, tw);
        gb = kaze_tape_cast(tape, &scratch, g, KAZE_DTYPE_BF16);
        if (gb == NULL ||
            !kaze_opt_adamw_amp(master, lowp, gb, m, v, 64.0f, 0.02f,
                                0.9f, 0.999f, 1e-8f, 0.0f, step)) {
            fprintf(stderr, "FAIL step %d optimizer\n", step);
            failed = 1;
            break;
        }
        if (step == WARMUP) {
            rss_warm = rss_kb();
        }
    }
    rss_end = rss_kb();
    if (!failed) {
        printf("PASS rss warm=%ld KiB end=%ld KiB growth=%ld KiB, "
               "loss %.6g -> %.6g\n", rss_warm, rss_end,
               rss_end - rss_warm, first, last);
        if (rss_warm < 0 || rss_end < 0) {
            fprintf(stderr, "FAIL getrusage unavailable\n");
            failed = 1;
        } else if (rss_end - rss_warm > 512) {
            fprintf(stderr, "FAIL RSS grew by %ld KiB over %d steps\n",
                    rss_end - rss_warm, STEPS - WARMUP);
            failed = 1;
        }
        if (!(last < first * 0.01)) {
            fprintf(stderr, "FAIL AMP loss did not converge: %.6g -> %.6g\n",
                    first, last);
            failed = 1;
        }
    }

    kaze_arena_free(&params);
    kaze_arena_free(&scratch);
    return failed ? 1 : 0;
}
