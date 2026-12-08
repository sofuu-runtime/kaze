/* test_ioq.c -- Plan 24 binary I/O and async block-queue gate.
 *
 * The gate builds this twice: once under ASan/UBSan and once under TSan when
 * the host supports it. The checks are deliberately data-verifying rather than
 * timing-based: every worker completion is compared with the synchronous
 * pread of the same range, so a race that returns a torn or stale block fails
 * the test instead of merely looking slow.
 *
 * Covered: embedded 0x00 round trip, atomic write, exact pread/pwrite, the
 * published CRC32C vectors, short-read and short-write refusal, bounded queue
 * admission, poll-only completion, drain-on-close, and the handle table.
 */
#include "kaze_fs.h"
#include "kaze_ioq.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define NBLOCKS 48
#define BLK 4096

static int g_checks = 0;
static int g_failures = 0;
static unsigned long long g_digest = 1469598103934665603ULL;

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
        printf("FAIL %s\n", what);
    }
}

static void check_u64(unsigned long long a, unsigned long long b, const char *what)
{
    g_checks++;
    if (a != b) {
        g_failures++;
        printf("FAIL %s: got %llu want %llu\n", what, a, b);
    }
    mix(a);
}

int main(void)
{
    const char *path = "/tmp/kaze_phase24_ioq.bin";
    uint8_t *raw;
    uint8_t *slots;
    int *tags;
    int fd, i, round;
    kaze_ioq_t *q;

    raw = (uint8_t *)malloc((size_t)NBLOCKS * BLK);
    slots = (uint8_t *)calloc((size_t)NBLOCKS, BLK);
    tags = (int *)malloc(sizeof(int) * NBLOCKS);
    check(raw != NULL && slots != NULL && tags != NULL, "stress allocation");
    if (raw == NULL || slots == NULL || tags == NULL) {
        return 2;
    }
    for (i = 0; i < NBLOCKS * BLK; i++) {
        raw[i] = (uint8_t)((i * 131u + 7u) & 0xffu);
    }
    raw[0] = 0;
    raw[17] = 0;
    raw[BLK + 3] = 0;
    raw[NBLOCKS * BLK - 1] = 0;

    /* Embedded NULs survive the whole-file path. */
    check(kaze_bin_write_all(path, raw, (size_t)NBLOCKS * BLK) == true, "atomic binary write");
    {
        kaze_bin_buf_t *b = kaze_bin_read_alloc(path);
        check(b != NULL, "binary read allocates");
        if (b != NULL) {
            check_u64(b->len, (unsigned long long)NBLOCKS * BLK, "binary length");
            check(memcmp(b->data, raw, (size_t)NBLOCKS * BLK) == 0, "binary bytes including NULs");
            check_u64(kaze_crc32c(b->data, b->len), kaze_crc32c(raw, (size_t)NBLOCKS * BLK),
                      "file CRC32C");
            kaze_bin_buf_free(b);
        }
    }

    /* Published CRC32C check values. */
    check_u64(kaze_crc32c((const uint8_t *)"", 0), 0x00000000u, "crc32c empty");
    check_u64(kaze_crc32c((const uint8_t *)"123456789", 9), 0xe3069283u, "crc32c check vector");
    {
        uint8_t z[32];
        uint8_t f[32];
        memset(z, 0, sizeof z);
        memset(f, 0xff, sizeof f);
        check_u64(kaze_crc32c(z, 32), 0x8a9136aau, "crc32c 32 x 00");
        check_u64(kaze_crc32c(f, 32), 0x62a8ab43u, "crc32c 32 x ff");
    }

    fd = kaze_bin_open_fd(path, 0);
    check(fd >= 0, "read-only open");
    /* A read-only descriptor refuses a positioned write. */
    check(kaze_bin_pwrite_all(fd, 0, raw, 16) == false, "short/write refusal on read-only fd");
    check(kaze_file_error()[0] != '\0', "write refusal records an error");

    q = kaze_ioq_open(fd, 8, 64);
    check(q != NULL, "queue open");
    if (q == NULL) {
        return 2;
    }
    check_u64((unsigned long long)kaze_ioq_inflight(q), 0, "queue starts empty");

    for (round = 0; round < 10; round++) {
        for (i = 0; i < NBLOCKS; i++) {
            int b = (i * 29 + round * 7) % NBLOCKS;
            tags[i] = kaze_ioq_submit(q, (int64_t)b * BLK, BLK,
                                      slots + (size_t)b * BLK);
            check(tags[i] >= 0, "submit");
        }
        for (i = 0; i < NBLOCKS; i++) {
            check(kaze_ioq_wait(q, tags[i]) == true, "wait");
        }
        check_u64((unsigned long long)kaze_ioq_inflight(q), 0, "queue empty after waits");
        check_u64((unsigned long long)kaze_ioq_ready(q), 0, "no completed slots left");
        for (i = 0; i < NBLOCKS; i++) {
            size_t off = (size_t)((i * 29 + round * 7) % NBLOCKS) * BLK;
            check(memcmp(slots + off, raw + off, BLK) == 0, "async block matches source");
            mix(kaze_crc32c(slots + off, BLK));
        }
        memset(slots, 0, (size_t)NBLOCKS * BLK);
    }

    /* Poll-only progress. */
    {
        int got = 0;
        for (i = 0; i < 8; i++) {
            check(kaze_ioq_submit(q, (int64_t)i * BLK, BLK,
                                  slots + (size_t)i * BLK) >= 0, "poll submit");
        }
        while (got < 8) {
            int tag = kaze_ioq_poll(q);
            if (tag >= 0) got++;
        }
        check_u64((unsigned long long)got, 8, "poll completions");
        check_u64((unsigned long long)kaze_ioq_inflight(q), 0, "poll leaves nothing in flight");
    }

    /* A full queue refuses without blocking, then drains through poll. */
    {
        int n = 0;
        while (kaze_ioq_submit(q, 0, BLK, slots) >= 0) n++;
        check(n > 0 && n <= KAZE_IOQ_MAX_DEPTH, "queue depth bound");
        while (kaze_ioq_inflight(q) > 0) {
            int tag = kaze_ioq_poll(q);
            if (tag < 0) continue;
            (void)tag;
        }
        while (kaze_ioq_poll(q) >= 0) {
            /* release completed slots */
        }
    }

    /* Short read is a failure, never a plausible partial block. */
    {
        int tag = kaze_ioq_submit(q, (int64_t)NBLOCKS * BLK - 128, BLK, slots);
        check(tag >= 0, "short-read submit");
        check(kaze_ioq_wait(q, tag) == false, "short read is refused");
        check(kaze_ioq_error(q)[0] != '\0', "short read records an error");
    }

    /* Async positioned writes: a worker copies the source, the bytes land at
     * the offset and a read-only descriptor refuses the request. */
    {
        int wfd = kaze_bin_open_fd(path, 1);
        kaze_ioq_t *wq;
        uint8_t patch[BLK];
        kaze_bin_buf_t *back;

        check(wfd >= 0, "writable open");
        for (i = 0; i < BLK; i++) {
            patch[i] = (uint8_t)(0xC0u + (unsigned)(i & 0x3Fu));
        }
        patch[0] = 0;
        patch[BLK - 1] = 0;
        wq = kaze_ioq_open(wfd, 4, 16);
        check(wq != NULL, "write queue open");
        if (wq != NULL) {
            int tag = kaze_ioq_submit_write(wq, 4096 + 123, BLK, patch);
            check(tag >= 0, "async write submit");
            check(kaze_ioq_wait(wq, tag) == true, "async write completes");
            check(kaze_ioq_close(wq) == true, "write queue closes");
        }
        check(kaze_bin_fsync(wfd) == true, "write sync");
        back = kaze_bin_pread_alloc(wfd, 4096 + 123, BLK);
        check(back != NULL, "written block reads back");
        if (back != NULL) {
            check(memcmp(back->data, patch, BLK) == 0, "async write is exact");
            check_u64(kaze_crc32c(back->data, BLK), kaze_crc32c(patch, BLK),
                      "async write CRC32C");
            kaze_bin_buf_free(back);
        }
        check(kaze_bin_pwrite_all(wfd, 0, patch, 16) == true, "positioned write on rw fd");
        check(kaze_bin_close_fd(wfd) == true, "writable close");
    }

    /* A read-only descriptor must refuse the write, and the refusal is a
     * failed tag rather than silent success. */
    {
        kaze_ioq_t *roq = kaze_ioq_open(fd, 1, 2);
        uint8_t tiny[16];
        int tag;
        memset(tiny, 0xEE, sizeof tiny);
        check(roq != NULL, "read-only write queue opens");
        tag = kaze_ioq_submit_write(roq, 0, sizeof tiny, tiny);
        check(tag >= 0, "read-only write submit accepted");
        check(kaze_ioq_wait(roq, tag) == false, "read-only write fails");
        check(kaze_ioq_error(roq)[0] != '\0', "read-only write records an error");
        check(kaze_ioq_close(roq) == true, "read-only queue closes");
    }

    /* Drain-on-close with queued work. */
    {
        for (i = 0; i < 16; i++) {
            check(kaze_ioq_submit(q, (int64_t)i * BLK, BLK,
                                  slots + (size_t)i * BLK) >= 0, "drain submit");
        }
        check(kaze_ioq_close(q) == true, "close drains");
    }

    /* Handle table retires a closed queue. */
    {
        kaze_ioq_t *hq = kaze_ioq_open(fd, 1, 4);
        int h;
        check(hq != NULL, "handle queue opens");
        h = kaze_ioq_handle_new(hq);
        check(h > 0, "queue handle registration");
        check_u64((unsigned long long)kaze_ioq_handle_count(), 1, "queue handle count");
        check(kaze_ioq_handle_free(h) == true, "queue handle free");
        check(kaze_ioq_handle_free(h) == false, "queue double free refused");
        check(kaze_ioq_handle_count() == 0, "queue handle count after free");
        check(kaze_ioq_close(hq) == true, "handle queue close");
    }

    check(kaze_bin_close_fd(fd) == true, "descriptor close");
    unlink(path);
    free(tags);
    free(slots);
    free(raw);

    printf("ioq: checks=%d failures=%d digest=%016llx\n",
           g_checks, g_failures, g_digest);
    return g_failures != 0;
}
