/* ioq_stress.c -- Plan 28 stress matrix for the fixed-slot async block queue.
 *
 * The unit under test is dist/kaze_ioq.c over dist/kaze_fs.c. Every cell of
 *
 *     workers in {1, 4, 16} x depth in {1, 8, 1024}
 *
 * is exercised as follows:
 *
 *   1. burst admission: submit one more than the configured depth and verify
 *      that the queue answers -1 for the excess without blocking (the contract
 *      says submit never blocks; the observable is that the call returns -1
 *      while every slot is busy);
 *   2. exact reads: each completed block is compared byte for byte with the
 *      synchronous pread() baseline of the same range, and mixed into a digest;
 *   3. exact writes: blocks written through the queue are read back with
 *      synchronous pread() and compared with the submitted bytes;
 *   4. O_RDONLY refuses a write when the tag is waited on (false + message);
 *   5. drain-on-close: a full queue is closed with every request in flight;
 *      after close returns (it joins every worker) every destination buffer is
 *      compared with the baseline, so a torn or lost block fails the cell.
 *
 * Runs:
 *
 *     cc -std=c99 -O2 -pthread -DKAZE_FS_NO_ARENA -I dist \
 *        scripts/stress/ioq_stress.c dist/kaze_ioq.c dist/kaze_fs.c -lm \
 *        -o /tmp/ioq_stress
 *     /tmp/ioq_stress                          # plain
 *     /tmp/ioq_stress --matrix scripts/stress/ioq_stress.c
 *
 * The --matrix form probes the host for ThreadSanitizer (compile + run a tiny
 * pthread program), prints SKIP when it is unavailable, then builds and runs
 * this same source under plain, ASan+UBSan and TSan. It returns nonzero when a
 * cell or a sanitizer run fails.
 *
 * Temporary files live under $TMPDIR (or /tmp) and are removed on success;
 * a failing run keeps them for post-mortem unless KAZE_KEEP_TMP_ON_FAIL=0.
 */
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE 1
#endif
#define _POSIX_C_SOURCE 200809L

#include "kaze_fs.h"
#include "kaze_ioq.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#define BLK KAZE_IOQ_BLOCK_BYTES
#define NBLOCKS 64
#define FILE_BYTES ((size_t)NBLOCKS * BLK)
#define MAX_DEPTH KAZE_IOQ_MAX_DEPTH
#define WORKERS_COUNT 3
#define DEPTH_COUNT 3

static int g_checks = 0;
static int g_failures = 0;
static unsigned long long g_digest = 1469598103934665603ULL;
static char g_where[160] = "";

static void mix(unsigned long long v)
{
    g_digest ^= v;
    g_digest *= 1099511628211ULL;
}

static void check(int ok, const char *what)
{
    g_checks++;
    if (!ok) {
        g_failures++;
        printf("FAIL [%s] %s\n", g_where, what);
        fflush(stdout);
    }
}

/* ---- build identity ---------------------------------------------------- */

static const char *sanitizer_name(void)
{
#if defined(__SANITIZE_THREAD__)
    return "tsan";
#elif defined(__SANITIZE_ADDRESS__)
    return "asan+ubsan";
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer)
    return "tsan";
#elif __has_feature(address_sanitizer)
    return "asan+ubsan";
#elif __has_feature(undefined_behavior_sanitizer)
    return "ubsan";
#else
    return "plain";
#endif
#else
    return "plain";
#endif
}

/* ---- deterministic content -------------------------------------------- */

static uint8_t block_byte(int block, size_t i)
{
    unsigned x = (unsigned)block * 2654435761u + (unsigned)i * 2246822519u;
    x ^= x >> 15;
    x *= 2246822519u;
    x ^= x >> 13;
    return (uint8_t)(x >> 7);
}

static void fill_block(uint8_t *dst, int block)
{
    size_t i;
    for (i = 0; i < BLK; i++) {
        dst[i] = block_byte(block, i);
    }
    /* Keep embedded NULs in the picture: the queue is byte-transparent. */
    dst[0] = 0;
    dst[BLK / 2] = 0;
    dst[BLK - 1] = 0;
}

/* ---- temp files -------------------------------------------------------- */

static char g_workdir[2048];
static char g_path_ro[2048];
static char g_path_rw[2048];
static uint8_t *g_raw = NULL;

static int setup_files(void)
{
    const char *tmp = getenv("TMPDIR");
    size_t n;
    int i;

    if (tmp == NULL || tmp[0] == 0) {
        tmp = "/tmp";
    }
    n = strlen(tmp);
    if (n + 32 >= sizeof g_workdir) {
        return 0;
    }
    snprintf(g_workdir, sizeof g_workdir, "%s/kaze-ioq-stress.XXXXXX", tmp);
    if (mkdtemp(g_workdir) == NULL) {
        g_workdir[0] = 0;
        return 0;
    }
    snprintf(g_path_ro, sizeof g_path_ro, "%s/read.bin", g_workdir);
    snprintf(g_path_rw, sizeof g_path_rw, "%s/write.bin", g_workdir);

    g_raw = (uint8_t *)malloc(FILE_BYTES);
    if (g_raw == NULL) {
        return 0;
    }
    for (i = 0; i < NBLOCKS; i++) {
        fill_block(g_raw + (size_t)i * BLK, i);
    }
    if (!kaze_bin_write_all(g_path_ro, g_raw, FILE_BYTES)) {
        fprintf(stderr, "ioq-stress: cannot write %s: %s\n", g_path_ro,
                kaze_file_error());
        return 0;
    }
    return 1;
}

static void cleanup_files(int keep)
{
    if (g_workdir[0] == 0) {
        return;
    }
    if (keep) {
        printf("ioq-stress: kept workdir %s\n", g_workdir);
    } else {
        unlink(g_path_ro);
        unlink(g_path_rw);
        rmdir(g_workdir);
    }
    g_workdir[0] = 0;
}

/* ---- one matrix cell --------------------------------------------------- */

static void check_block(const uint8_t *got, int block, const char *what)
{
    size_t off = (size_t)block * BLK;
    int ok = memcmp(got, g_raw + off, BLK) == 0;
    check(ok, what);
    if (!ok) {
        size_t i;
        for (i = 0; i < BLK; i++) {
            if (got[i] != g_raw[off + i]) {
                printf("     first mismatch at byte %zu: got 0x%02x want 0x%02x\n",
                       i, got[i], g_raw[off + i]);
                break;
            }
        }
    }
    mix(kaze_crc32c(got, BLK));
}

static void run_cell(int workers, int depth)
{
    uint8_t *slots = NULL;
    int *tags = NULL;
    kaze_ioq_t *q = NULL;
    int fd = -1;
    int i;
    int extra = depth < MAX_DEPTH ? 8 : 1;

    snprintf(g_where, sizeof g_where, "workers=%d depth=%d", workers, depth);

    slots = (uint8_t *)malloc((size_t)depth * BLK);
    tags = (int *)malloc((size_t)depth * sizeof(int));
    check(slots != NULL && tags != NULL, "cell allocation");
    if (slots == NULL || tags == NULL) {
        goto done;
    }
    memset(slots, 0xA5, (size_t)depth * BLK);

    fd = kaze_bin_open_fd(g_path_ro, false);
    check(fd >= 0, "read-only descriptor opens");
    if (fd < 0) {
        goto done;
    }
    q = kaze_ioq_open(fd, workers, depth);
    check(q != NULL, "queue opens");
    if (q == NULL) {
        goto done;
    }
    check(kaze_ioq_inflight(q) == 0, "queue starts empty");

    /* 1 + 2: burst admission past the depth, then exact read-back. */
    for (i = 0; i < depth; i++) {
        tags[i] = kaze_ioq_submit(q, (int64_t)(i % NBLOCKS) * BLK, BLK,
                                  slots + (size_t)i * BLK);
        check(tags[i] >= 0, "submit within depth");
    }
    for (i = 0; i < extra; i++) {
        int tag = kaze_ioq_submit(q, 0, BLK, slots);
        check(tag == -1, "submit past depth returns -1 (non-blocking backpressure)");
    }
    {
        int64_t inflight = kaze_ioq_inflight(q);
        int64_t ready = kaze_ioq_ready(q);
        /* Workers may already have completed a slot (DONE is not FREE), so
         * the exact sum is racy to observe from here. Each side is bounded by
         * the depth, and the post-wait check below requires both to be zero. */
        check(inflight >= 0 && inflight <= depth, "inflight stays within depth");
        check(ready >= 0 && ready <= depth, "ready stays within depth");
    }
    for (i = 0; i < depth; i++) {
        check(kaze_ioq_wait(q, tags[i]), "wait for submitted read");
    }
    check(kaze_ioq_inflight(q) == 0, "nothing in flight after waits");
    check(kaze_ioq_ready(q) == 0, "no completed slot left after waits");
    for (i = 0; i < depth; i++) {
        check_block(slots + (size_t)i * BLK, i % NBLOCKS, "async read matches pread baseline");
    }

    /* 3: exact positioned writes. Every slot that targets a block writes the
     * same bytes, so any worker order lands on one expected image. */
    {
        int wfd;
        kaze_ioq_t *wq;
        check(kaze_bin_write_all(g_path_rw, g_raw, FILE_BYTES), "reset write scratch");
        wfd = kaze_bin_open_fd(g_path_rw, true);
        check(wfd >= 0, "writable descriptor opens");
        if (wfd >= 0) {
            wq = kaze_ioq_open(wfd, workers, depth);
            check(wq != NULL, "write queue opens");
            if (wq != NULL) {
                for (i = 0; i < depth; i++) {
                    fill_block(slots + (size_t)i * BLK, i % NBLOCKS);
                    tags[i] = kaze_ioq_submit_write(
                        wq, (int64_t)(i % NBLOCKS) * BLK, BLK,
                        slots + (size_t)i * BLK);
                    check(tags[i] >= 0, "write submit within depth");
                }
                for (i = 0; i < extra; i++) {
                    check(kaze_ioq_submit_write(wq, 0, BLK, slots) == -1,
                          "write submit past depth returns -1");
                }
                for (i = 0; i < depth; i++) {
                    check(kaze_ioq_wait(wq, tags[i]), "wait for submitted write");
                }
                check(kaze_bin_fsync(wfd), "written blocks are synced");
                for (i = 0; i < NBLOCKS; i++) {
                    uint8_t back[BLK];
                    uint8_t want[BLK];
                    fill_block(want, i);
                    check(kaze_bin_pread_into(wfd, (int64_t)i * BLK, back,
                                              sizeof back, BLK),
                          "pread written block");
                    check(memcmp(back, want, BLK) == 0,
                          "async write matches the submitted bytes");
                    mix(kaze_crc32c(back, BLK));
                }
                check(kaze_ioq_close(wq), "write queue closes");
            }
            check(kaze_bin_close_fd(wfd), "writable descriptor closes");
        }
    }

    /* 4: a read-only descriptor refuses a write, and the refusal is a failed
     * tag at wait, not silent success. */
    {
        kaze_ioq_t *roq = kaze_ioq_open(fd, 1, 2);
        uint8_t tiny[16];
        int tag;
        memset(tiny, 0xEE, sizeof tiny);
        check(roq != NULL, "read-only write queue opens");
        if (roq != NULL) {
            tag = kaze_ioq_submit_write(roq, 0, sizeof tiny, tiny);
            check(tag >= 0, "read-only write submit is accepted");
            check(kaze_ioq_wait(roq, tag) == false, "read-only write fails at wait");
            check(kaze_ioq_error(roq)[0] != '\0', "read-only write records an error");
            check(kaze_ioq_close(roq), "read-only write queue closes");
        }
    }

    check(kaze_ioq_close(q), "read queue closes");
    q = NULL;
    check(kaze_bin_close_fd(fd), "read-only descriptor closes");
    fd = -1;

    /* 5: drain-on-close. Submit a full queue, close immediately, then verify
     * every destination against the baseline. close joins the workers, so a
     * request that was queued when close began must still have landed. */
    {
        uint8_t *drain = (uint8_t *)calloc((size_t)depth, BLK);
        kaze_ioq_t *dq;
        int dfd = kaze_bin_open_fd(g_path_ro, false);
        check(drain != NULL, "drain allocation");
        check(dfd >= 0, "drain descriptor opens");
        dq = dfd >= 0 ? kaze_ioq_open(dfd, workers, depth) : NULL;
        check(dq != NULL, "drain queue opens");
        if (drain != NULL && dq != NULL) {
            for (i = 0; i < depth; i++) {
                check(kaze_ioq_submit(dq, (int64_t)(i % NBLOCKS) * BLK, BLK,
                                      drain + (size_t)i * BLK) >= 0,
                      "drain submit");
            }
            check(kaze_ioq_close(dq), "close drains the full queue");
            for (i = 0; i < depth; i++) {
                check_block(drain + (size_t)i * BLK, i % NBLOCKS,
                            "drained block is complete and exact");
            }
        }
        if (dfd >= 0) {
            check(kaze_bin_close_fd(dfd), "drain descriptor closes");
        }
        free(drain);
    }

done:
    if (q != NULL) {
        kaze_ioq_close(q);
    }
    if (fd >= 0) {
        kaze_bin_close_fd(fd);
    }
    free(slots);
    free(tags);
}

/* ---- --matrix: build and run this source under each sanitizer ---------- */

static void sh_quote(const char *in, char *out, size_t cap)
{
    size_t o = 0;
    if (cap < 3) {
        out[0] = 0;
        return;
    }
    out[o++] = '\'';
    for (; *in != 0 && o + 5 < cap; in++) {
        if (*in == '\'') {
            memcpy(out + o, "'\\''", 4);
            o += 4;
        } else {
            out[o++] = *in;
        }
    }
    out[o++] = '\'';
    out[o] = 0;
}

static int run_shell(const char *cmd, const char *out_path)
{
    char full[8192];
    char qout[2200];
    int rc;
    sh_quote(out_path, qout, sizeof qout);
    snprintf(full, sizeof full, "%s >%s 2>&1", cmd, qout);
    rc = system(full);
    if (rc == -1) {
        return -1;
    }
    return WIFEXITED(rc) ? WEXITSTATUS(rc) : 128 + (WIFSIGNALED(rc) ? WTERMSIG(rc) : 0);
}

static void print_file_tail(const char *path, int max_lines)
{
    FILE *f = fopen(path, "r");
    char line[1024];
    char *keep[64];
    int n = 0;
    int i;
    if (f == NULL || max_lines > 64) {
        return;
    }
    while (fgets(line, sizeof line, f) != NULL) {
        if (n < max_lines) {
            keep[n] = strdup(line);
            n++;
        } else {
            free(keep[0]);
            memmove(keep, keep + 1, sizeof(keep[0]) * (size_t)(n - 1));
            keep[n - 1] = strdup(line);
        }
    }
    fclose(f);
    for (i = 0; i < n; i++) {
        printf("    %s", keep[i]);
        free(keep[i]);
    }
}

static int tsan_probe(const char *workdir, const char *cc)
{
    char src[2048];
    char bin[2048];
    char cmd[8192];
    char out[2048];
    char qsrc[2100];
    char qbin[2100];
    char qcc[1100];
    FILE *f;
    int rc;

    snprintf(src, sizeof src, "%s/tsan_probe.c", workdir);
    snprintf(bin, sizeof bin, "%s/tsan_probe", workdir);
    snprintf(out, sizeof out, "%s/tsan_probe.log", workdir);
    f = fopen(src, "w");
    if (f == NULL) {
        return 0;
    }
    fputs("#include <pthread.h>\n"
          "static int counter;\n"
          "static void *worker(void *p) { (void)p; counter++; return 0; }\n"
          "int main(void) { pthread_t t; int i;\n"
          "  for (i = 0; i < 4; i++) { if (pthread_create(&t, 0, worker, 0) != 0) return 2; pthread_join(t, 0); }\n"
          "  return counter == 4 ? 0 : 3; }\n",
          f);
    fclose(f);
    sh_quote(src, qsrc, sizeof qsrc);
    sh_quote(bin, qbin, sizeof qbin);
    sh_quote(cc, qcc, sizeof qcc);
    snprintf(cmd, sizeof cmd,
             "%s -std=c99 -O1 -g -fsanitize=thread -pthread %s -o %s",
             qcc, qsrc, qbin);
    rc = run_shell(cmd, out);
    if (rc != 0) {
        return 0;
    }
    snprintf(cmd, sizeof cmd, "%s", qbin);
    rc = run_shell(cmd, out);
    return rc == 0;
}

static int matrix_mode(const char *source, const char *dist)
{
    static const char *names[] = { "plain", "asan+ubsan", "tsan" };
    static const char *flags[] = {
        "-O2",
        "-O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer",
        "-O1 -g -fsanitize=thread"
    };
    const char *tmp = getenv("TMPDIR");
    const char *cc_env = getenv("CC");
    const char *cc = (cc_env != NULL && cc_env[0] != 0) ? cc_env : "cc";
    char workdir[2048];
    char qsrc[4200];
    char qdist[4200];
    char qcc[1100];
    char qwork[4200];
    int tsan_ok;
    int fails = 0;
    int i;

    if (tmp == NULL || tmp[0] == 0) {
        tmp = "/tmp";
    }
    snprintf(workdir, sizeof workdir, "%s/kaze-ioq-matrix.XXXXXX", tmp);
    if (mkdtemp(workdir) == NULL) {
        fprintf(stderr, "ioq-stress: cannot create a workdir under %s\n", tmp);
        return 2;
    }
    sh_quote(source, qsrc, sizeof qsrc);
    sh_quote(dist, qdist, sizeof qdist);
    sh_quote(cc, qcc, sizeof qcc);
    sh_quote(workdir, qwork, sizeof qwork);

    printf("ioq-stress matrix: source=%s dist=%s cc=%s workdir=%s\n",
           source, dist, cc, workdir);
    tsan_ok = tsan_probe(workdir, cc);
    if (!tsan_ok) {
        printf("SKIP  ioq-stress TSan (thread sanitizer unavailable on this host)\n");
    }

    for (i = 0; i < 3; i++) {
        char bin[2048];
        char cmd[8192];
        char out[2048];
        char qbin[2100];
        int rc;

        if (i == 2 && !tsan_ok) {
            continue;
        }
        snprintf(bin, sizeof bin, "%s/ioq_stress.%s", workdir, names[i]);
        snprintf(out, sizeof out, "%s/ioq_stress.%s.log", workdir, names[i]);
        sh_quote(bin, qbin, sizeof qbin);
        snprintf(cmd, sizeof cmd,
                 "%s -std=c99 %s -pthread -DKAZE_FS_NO_ARENA -I %s %s %s/kaze_ioq.c %s/kaze_fs.c -lm -o %s",
                 qcc, flags[i], qdist, qsrc, qdist, qdist, qbin);
        rc = run_shell(cmd, out);
        if (rc != 0) {
            printf("FAIL  ioq-stress %s (build)\n", names[i]);
            print_file_tail(out, 12);
            fails++;
            continue;
        }
        if (i == 1) {
            snprintf(cmd, sizeof cmd,
                     "cd %s && ASAN_OPTIONS=%s:abort_on_error=1 %s",
                     qwork,
#if defined(__APPLE__)
                     "detect_leaks=0",
#else
                     "detect_leaks=1",
#endif
                     qbin);
        } else if (i == 2) {
            snprintf(cmd, sizeof cmd,
                     "cd %s && TSAN_OPTIONS=halt_on_error=1 %s", qwork, qbin);
        } else {
            snprintf(cmd, sizeof cmd,
                     "cd %s && TMPDIR=%s %s", qwork, qwork, qbin);
        }
        rc = run_shell(cmd, out);
        if (rc == 0) {
            printf("PASS  ioq-stress %s\n", names[i]);
        } else {
            printf("FAIL  ioq-stress %s (exit %d)\n", names[i], rc);
            print_file_tail(out, 12);
            fails++;
        }
    }

    if (fails == 0) {
        char cmd[4096];
        snprintf(cmd, sizeof cmd, "rm -rf %s", qwork);
        (void)system(cmd);
        printf("ioq-stress matrix: PASS (plain, asan+ubsan%s)\n",
               tsan_ok ? ", tsan" : "; tsan SKIP");
    } else {
        printf("ioq-stress matrix: FAIL (%d run(s)); workdir kept: %s\n", fails,
               workdir);
    }
    return fails != 0;
}

/* ---- entry ------------------------------------------------------------- */

int main(int argc, char **argv)
{
    static const int workers[WORKERS_COUNT] = { 1, 4, 16 };
    static const int depths[DEPTH_COUNT] = { 1, 8, 1024 };
    int i;
    int j;

    if (argc >= 2 && strcmp(argv[1], "--matrix") == 0) {
        const char *src = argc >= 3 ? argv[2] : "scripts/stress/ioq_stress.c";
        const char *dist = argc >= 4 ? argv[3] : "dist";
        return matrix_mode(src, dist);
    }
    if (argc >= 2 && (strcmp(argv[1], "-h") == 0 || strcmp(argv[1], "--help") == 0)) {
        printf("usage: %s [--matrix <ioq_stress.c> [dist-dir]]\n", argv[0]);
        return 0;
    }

    printf("ioq-stress: sanitizer=%s blocks=%d block_bytes=%d\n",
           sanitizer_name(), NBLOCKS, BLK);
    if (!setup_files()) {
        fprintf(stderr, "ioq-stress: setup failed\n");
        return 2;
    }

    for (i = 0; i < WORKERS_COUNT; i++) {
        for (j = 0; j < DEPTH_COUNT; j++) {
            int before_checks = g_checks;
            int before_failures = g_failures;
            run_cell(workers[i], depths[j]);
            printf("cell workers=%-2d depth=%-4d checks=%-4d failures=%d\n",
                   workers[i], depths[j], g_checks - before_checks,
                   g_failures - before_failures);
        }
    }

    cleanup_files(g_failures != 0 &&
                  (getenv("KAZE_KEEP_TMP_ON_FAIL") == NULL ||
                   strcmp(getenv("KAZE_KEEP_TMP_ON_FAIL"), "0") != 0));
    printf("ioq-stress: checks=%d failures=%d digest=%016llx\n",
           g_checks, g_failures, g_digest);
    return g_failures != 0;
}
