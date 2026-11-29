/* embed-loop-probe.c -- Plan 17 gate: the embedded compiler must not grow.
 *
 * Runs kz_embed_check on the same source N times through one handle and reports
 * the resident set after the first iteration and after the last. A per-call arena
 * reset makes the two numbers equal; anything that leaks shows up as monotonic
 * growth, which is what an LSP or agent session would accumulate.
 *
 *   cc -std=c99 -O2 -I kaze/dist embed-loop-probe.c \
 *      kaze/dist/kaze_embed.c kaze/dist/kaze_vm.c kaze/dist/kaze_rt.c -lm -o probe
 *   ./probe <source.kaze> [iterations]
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(__APPLE__)
#include <mach/mach.h>
#endif

#include "kaze_embed.h"

static size_t rss_kb(void)
{
#if defined(__APPLE__)
    struct mach_task_basic_info info;
    mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
    if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO, (task_info_t)&info, &count) == KERN_SUCCESS) {
        return (size_t)(info.resident_size / 1024u);
    }
    return 0;
#else
    long pages = 0, rss = 0;
    FILE *f = fopen("/proc/self/statm", "r");
    if (f == NULL) return 0;
    if (fscanf(f, "%ld %ld", &pages, &rss) != 2) rss = 0;
    fclose(f);
    return (size_t)rss * 4u;
#endif
}

int main(int argc, char **argv)
{
    FILE *f;
    long n = 0;
    char *src;
    int iterations = 100;
    int i;
    size_t first = 0, mid = 0, last = 0, peak = 0;
    long ok_count = 0;
    kz_compiler_t *c;

    if (argc < 2) {
        fprintf(stderr, "usage: %s <source.kaze> [iterations]\n", argv[0]);
        return 2;
    }
    if (argc >= 3) iterations = atoi(argv[2]);
    if (iterations < 2) iterations = 2;

    f = fopen(argv[1], "rb");
    if (f == NULL) { fprintf(stderr, "cannot read %s\n", argv[1]); return 2; }
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n <= 0) { fclose(f); fprintf(stderr, "empty source\n"); return 2; }
    src = (char *)malloc((size_t)n);
    if (src == NULL) { fclose(f); return 2; }
    if (fread(src, 1, (size_t)n, f) != (size_t)n) { free(src); fclose(f); return 2; }
    fclose(f);

    c = kz_embed_compiler_new(16u * 1024u * 1024u);
    if (c == NULL) { free(src); fprintf(stderr, "no compiler handle\n"); return 2; }

    for (i = 0; i < iterations; i++) {
        kz_embed_result_t r = kz_embed_check(c, src, (size_t)n);
        size_t now = rss_kb();
        if (r.ok) ok_count++;
        if (i == 0) first = now;
        if (i == iterations / 2) mid = now;
        last = now;
        if (now > peak) peak = now;
    }

    /* Drift is measured from the midpoint to the end: the first iterations page in
     * the arena, and a session that reaches steady state is what matters. */
    printf("embed-loop: iterations=%d ok=%ld first_kb=%zu mid_kb=%zu last_kb=%zu peak_kb=%zu steady_pct=%.1f\n",
           iterations, ok_count, first, mid, last, peak,
           mid > 0 ? (100.0 * ((double)last - (double)mid) / (double)mid) : 0.0);

    kz_embed_compiler_free(c);
    free(src);
    return 0;
}
