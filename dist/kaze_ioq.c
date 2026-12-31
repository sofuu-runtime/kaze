/* kaze_ioq.c — see kaze_ioq.h for the contract. POSIX/pthreads, no traps. */
#include "kaze_ioq.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#define KZ_IOQ_POSIX 0
#else
#define KZ_IOQ_POSIX 1
#include <pthread.h>
#include <unistd.h>
#endif

#define KZ_IOQ_ERROR_CAP 256

enum {
    KZ_IOQ_FREE = 0,
    KZ_IOQ_QUEUED = 1,
    KZ_IOQ_RUNNING = 2,
    KZ_IOQ_DONE = 3
};

typedef struct {
    int64_t offset;
    size_t len;
    uint8_t *dst;      /* read destination, or write source */
    int tag;
    int state;
    int is_write;
    size_t got;
    int err;
} kz_ioq_slot_t;

struct kaze_ioq {
    int fd;
    int workers;
    int depth;
    kz_ioq_slot_t *slots;
    int next_tag;
    int64_t ready;
    int64_t inflight;
    int running;
    char error[KZ_IOQ_ERROR_CAP];
#if KZ_IOQ_POSIX
    pthread_mutex_t mu;
    pthread_cond_t work_cv;
    pthread_cond_t done_cv;
    pthread_t *threads;
#endif
};

static void ioq_error(kaze_ioq_t *q, const char *msg)
{
    if (q == NULL) {
        return;
    }
    (void)snprintf(q->error, sizeof q->error, "%s", msg);
}

const char *kaze_ioq_error(const kaze_ioq_t *q)
{
    return q != NULL ? q->error : "ioq: null queue";
}

#if KZ_IOQ_POSIX
int64_t kaze_ioq_ready(const kaze_ioq_t *q)
{
    int64_t n;
    if (q == NULL) {
        return 0;
    }
    pthread_mutex_lock((pthread_mutex_t *)&q->mu);
    n = q->ready;
    pthread_mutex_unlock((pthread_mutex_t *)&q->mu);
    return n;
}

int64_t kaze_ioq_inflight(const kaze_ioq_t *q)
{
    int64_t n;
    if (q == NULL) {
        return 0;
    }
    pthread_mutex_lock((pthread_mutex_t *)&q->mu);
    n = q->inflight;
    pthread_mutex_unlock((pthread_mutex_t *)&q->mu);
    return n;
}
#else
int64_t kaze_ioq_ready(const kaze_ioq_t *q)
{
    return q != NULL ? q->ready : 0;
}

int64_t kaze_ioq_inflight(const kaze_ioq_t *q)
{
    return q != NULL ? q->inflight : 0;
}
#endif

#if KZ_IOQ_POSIX

/* Reads exactly `len` bytes unless the file ends first. A short read is a
 * recorded error, never silent success: a partially loaded zone would produce
 * plausible-but-wrong predictions, which is worse than refusing. */
static int ioq_pread_full(int fd, int64_t off, uint8_t *dst, size_t len,
                          size_t *out_got)
{
    size_t done = 0;

    *out_got = 0;
    while (done < len) {
        ssize_t n;
        do {
            n = pread(fd, dst + done, len - done, (off_t)(off + (int64_t)done));
        } while (n < 0 && errno == EINTR);
        if (n < 0) {
            return errno != 0 ? errno : EIO;
        }
        if (n == 0) {
            *out_got = done;
            return EIO;
        }
        done += (size_t)n;
    }
    *out_got = done;
    return 0;
}

/* Writes exactly `len` bytes. A short write is a recorded error: a truncated
 * checkpoint that reported success would reopen as a corrupt model. */
static int ioq_pwrite_full(int fd, int64_t off, const uint8_t *src, size_t len,
                           size_t *out_got)
{
    size_t done = 0;

    *out_got = 0;
    while (done < len) {
        ssize_t n;
        do {
            n = pwrite(fd, src + done, len - done, (off_t)(off + (int64_t)done));
        } while (n < 0 && errno == EINTR);
        if (n <= 0) {
            return n < 0 ? (errno != 0 ? errno : EIO) : EIO;
        }
        done += (size_t)n;
    }
    *out_got = done;
    return 0;
}

static int ioq_find_queued(kaze_ioq_t *q)
{
    int i;
    for (i = 0; i < q->depth; ++i) {
        if (q->slots[i].state == KZ_IOQ_QUEUED) {
            return i;
        }
    }
    return -1;
}

static int ioq_find_tag(const kaze_ioq_t *q, int tag)
{
    int i;
    for (i = 0; i < q->depth; ++i) {
        if (q->slots[i].state != KZ_IOQ_FREE && q->slots[i].tag == tag) {
            return i;
        }
    }
    return -1;
}

static void *ioq_worker(void *arg)
{
    kaze_ioq_t *q = (kaze_ioq_t *)arg;

    for (;;) {
        int idx;
        int64_t off;
        size_t len;
        uint8_t *dst;
        int is_write;
        size_t got = 0;
        int err;

        pthread_mutex_lock(&q->mu);
        /* On close the queue stops accepting submissions but still drains
         * everything already queued: join only returns after every submitted
         * block has been read or has failed, so no caller-visible work is
         * silently dropped. */
        for (;;) {
            idx = ioq_find_queued(q);
            if (idx >= 0) {
                break;
            }
            if (q->running == 0) {
                pthread_mutex_unlock(&q->mu);
                return NULL;
            }
            pthread_cond_wait(&q->work_cv, &q->mu);
        }
        q->slots[idx].state = KZ_IOQ_RUNNING;
        off = q->slots[idx].offset;
        len = q->slots[idx].len;
        dst = q->slots[idx].dst;
        is_write = q->slots[idx].is_write;
        pthread_mutex_unlock(&q->mu);

        if (is_write) {
            err = ioq_pwrite_full(q->fd, off, dst, len, &got);
        } else {
            err = ioq_pread_full(q->fd, off, dst, len, &got);
        }

        pthread_mutex_lock(&q->mu);
        q->slots[idx].got = got;
        q->slots[idx].err = err;
        q->slots[idx].state = KZ_IOQ_DONE;
        q->ready += 1;
        q->inflight -= 1;
        if (err != 0) {
            ioq_error(q, is_write ? "ioq: positioned write failed"
                                  : "ioq: positioned read failed");
        }
        pthread_cond_broadcast(&q->done_cv);
        pthread_mutex_unlock(&q->mu);
    }
    return NULL;
}

kaze_ioq_t *kaze_ioq_open(int fd, int workers, int depth)
{
    kaze_ioq_t *q;
    int i;

    if (fd < 0) {
        return NULL;
    }
    if (workers < 1) {
        workers = 1;
    }
    if (workers > KAZE_IOQ_MAX_WORKERS) {
        workers = KAZE_IOQ_MAX_WORKERS;
    }
    if (depth < 1) {
        depth = 1;
    }
    if (depth > KAZE_IOQ_MAX_DEPTH) {
        depth = KAZE_IOQ_MAX_DEPTH;
    }
    q = (kaze_ioq_t *)calloc(1, sizeof *q);
    if (q == NULL) {
        return NULL;
    }
    q->fd = fd;
    q->workers = workers;
    q->depth = depth;
    q->next_tag = 1;
    q->running = 1;
    q->slots = (kz_ioq_slot_t *)calloc((size_t)depth, sizeof *q->slots);
    q->threads = (pthread_t *)calloc((size_t)workers, sizeof *q->threads);
    if (q->slots == NULL || q->threads == NULL) {
        free(q->slots);
        free(q->threads);
        free(q);
        return NULL;
    }
    if (pthread_mutex_init(&q->mu, NULL) != 0) {
        free(q->slots);
        free(q->threads);
        free(q);
        return NULL;
    }
    if (pthread_cond_init(&q->work_cv, NULL) != 0) {
        pthread_mutex_destroy(&q->mu);
        free(q->slots);
        free(q->threads);
        free(q);
        return NULL;
    }
    if (pthread_cond_init(&q->done_cv, NULL) != 0) {
        pthread_cond_destroy(&q->work_cv);
        pthread_mutex_destroy(&q->mu);
        free(q->slots);
        free(q->threads);
        free(q);
        return NULL;
    }
    for (i = 0; i < workers; ++i) {
        if (pthread_create(&q->threads[i], NULL, ioq_worker, q) != 0) {
            /* Roll back the threads that did start; a half-open queue is a
             * failure, not a degraded success. */
            int j;
            pthread_mutex_lock(&q->mu);
            q->running = 0;
            pthread_cond_broadcast(&q->work_cv);
            pthread_mutex_unlock(&q->mu);
            for (j = 0; j < i; ++j) {
                pthread_join(q->threads[j], NULL);
            }
            pthread_cond_destroy(&q->done_cv);
            pthread_cond_destroy(&q->work_cv);
            pthread_mutex_destroy(&q->mu);
            free(q->slots);
            free(q->threads);
            free(q);
            return NULL;
        }
    }
    return q;
}

static int ioq_submit_common(kaze_ioq_t *q, int64_t offset, size_t len,
                             void *buf, int is_write)
{
    int i;
    int tag;

    if (q == NULL || buf == NULL || len == 0 || offset < 0) {
        return -1;
    }
    pthread_mutex_lock(&q->mu);
    if (q->running == 0) {
        pthread_mutex_unlock(&q->mu);
        ioq_error(q, "ioq: queue is closed");
        return -1;
    }
    for (i = 0; i < q->depth; ++i) {
        if (q->slots[i].state == KZ_IOQ_FREE) {
            break;
        }
    }
    if (i == q->depth) {
        pthread_mutex_unlock(&q->mu);
        return -1;
    }
    tag = q->next_tag++;
    if (q->next_tag <= 0) {
        q->next_tag = 1;
    }
    q->slots[i].offset = offset;
    q->slots[i].len = len;
    q->slots[i].dst = (uint8_t *)buf;
    q->slots[i].tag = tag;
    q->slots[i].is_write = is_write;
    q->slots[i].state = KZ_IOQ_QUEUED;
    q->slots[i].got = 0;
    q->slots[i].err = 0;
    q->inflight += 1;
    q->error[0] = '\0';
    pthread_cond_signal(&q->work_cv);
    pthread_mutex_unlock(&q->mu);
    return tag;
}

int kaze_ioq_submit(kaze_ioq_t *q, int64_t offset, size_t len, void *dst)
{
    return ioq_submit_common(q, offset, len, dst, 0);
}

int kaze_ioq_submit_read(kaze_ioq_t *q, int64_t offset, size_t len, void *dst)
{
    return ioq_submit_common(q, offset, len, dst, 0);
}

int kaze_ioq_submit_write(kaze_ioq_t *q, int64_t offset, size_t len,
                          const void *src)
{
    return ioq_submit_common(q, offset, len, (void *)(uintptr_t)src, 1);
}

int kaze_ioq_poll(kaze_ioq_t *q)
{
    int i;
    int tag;

    if (q == NULL) {
        return -1;
    }
    pthread_mutex_lock(&q->mu);
    for (i = 0; i < q->depth; ++i) {
        if (q->slots[i].state == KZ_IOQ_DONE) {
            tag = q->slots[i].tag;
            q->slots[i].state = KZ_IOQ_FREE;
            q->ready -= 1;
            pthread_mutex_unlock(&q->mu);
            return tag;
        }
    }
    pthread_mutex_unlock(&q->mu);
    return -1;
}

bool kaze_ioq_wait(kaze_ioq_t *q, int tag)
{
    int idx;
    bool ok = false;

    if (q == NULL) {
        return false;
    }
    pthread_mutex_lock(&q->mu);
    for (;;) {
        idx = ioq_find_tag(q, tag);
        if (idx < 0) {
            pthread_mutex_unlock(&q->mu);
            return false;
        }
        if (q->slots[idx].state == KZ_IOQ_DONE) {
            ok = (q->slots[idx].err == 0) && (q->slots[idx].got == q->slots[idx].len);
            if (!ok) {
                ioq_error(q, q->slots[idx].is_write
                                 ? "ioq: short or failed write"
                                 : "ioq: short or failed read");
            }
            q->slots[idx].state = KZ_IOQ_FREE;
            q->ready -= 1;
            pthread_mutex_unlock(&q->mu);
            return ok;
        }
        pthread_cond_wait(&q->done_cv, &q->mu);
        if (q->running == 0) {
            pthread_mutex_unlock(&q->mu);
            return false;
        }
    }
}

bool kaze_ioq_ok(const kaze_ioq_t *q, int tag)
{
    int idx;
    bool ok = false;

    if (q == NULL) {
        return false;
    }
    /* The tag may already have been consumed by wait(); in that case the
     * caller is asking about a request that succeeded (wait returns false on
     * failure), so an unknown tag is not an error here. */
    pthread_mutex_lock((pthread_mutex_t *)&q->mu);
    idx = ioq_find_tag(q, tag);
    if (idx >= 0) {
        ok = (q->slots[idx].err == 0) && (q->slots[idx].got == q->slots[idx].len);
    }
    pthread_mutex_unlock((pthread_mutex_t *)&q->mu);
    return ok;
}

bool kaze_ioq_close(kaze_ioq_t *q)
{
    int i;

    if (q == NULL) {
        return true;
    }
    pthread_mutex_lock(&q->mu);
    q->running = 0;
    pthread_cond_broadcast(&q->work_cv);
    pthread_cond_broadcast(&q->done_cv);
    pthread_mutex_unlock(&q->mu);
    for (i = 0; i < q->workers; ++i) {
        pthread_join(q->threads[i], NULL);
    }
    pthread_cond_destroy(&q->done_cv);
    pthread_cond_destroy(&q->work_cv);
    pthread_mutex_destroy(&q->mu);
    free(q->slots);
    free(q->threads);
    free(q);
    return true;
}

#else /* !KZ_IOQ_POSIX */

kaze_ioq_t *kaze_ioq_open(int fd, int workers, int depth)
{
    (void)fd;
    (void)workers;
    (void)depth;
    return NULL;
}

int kaze_ioq_submit(kaze_ioq_t *q, int64_t offset, size_t len, void *dst)
{
    (void)q;
    (void)offset;
    (void)len;
    (void)dst;
    return -1;
}

int kaze_ioq_submit_read(kaze_ioq_t *q, int64_t offset, size_t len, void *dst)
{
    return kaze_ioq_submit(q, offset, len, dst);
}

int kaze_ioq_submit_write(kaze_ioq_t *q, int64_t offset, size_t len,
                          const void *src)
{
    (void)q;
    (void)offset;
    (void)len;
    (void)src;
    return -1;
}

int kaze_ioq_poll(kaze_ioq_t *q)
{
    (void)q;
    return -1;
}

bool kaze_ioq_wait(kaze_ioq_t *q, int tag)
{
    (void)q;
    (void)tag;
    return false;
}

bool kaze_ioq_ok(const kaze_ioq_t *q, int tag)
{
    (void)q;
    (void)tag;
    return false;
}

bool kaze_ioq_close(kaze_ioq_t *q)
{
    (void)q;
    return true;
}

#endif /* KZ_IOQ_POSIX */

/* ---- opaque numeric handles -------------------------------------------- */

static kaze_ioq_t *g_ioq_handles[KAZE_IOQ_MAX_HANDLES];
static int64_t g_ioq_handle_live = 0;

int kaze_ioq_handle_new(kaze_ioq_t *q)
{
    int i;

    if (q == NULL) {
        return 0;
    }
    for (i = 1; i < KAZE_IOQ_MAX_HANDLES; ++i) {
        if (g_ioq_handles[i] == NULL) {
            g_ioq_handles[i] = q;
            g_ioq_handle_live += 1;
            return i;
        }
    }
    return 0;
}

kaze_ioq_t *kaze_ioq_handle_get(int handle)
{
    if (handle <= 0 || handle >= KAZE_IOQ_MAX_HANDLES) {
        return NULL;
    }
    return g_ioq_handles[handle];
}

bool kaze_ioq_handle_free(int handle)
{
    kaze_ioq_t *q;

    if (handle <= 0 || handle >= KAZE_IOQ_MAX_HANDLES ||
        g_ioq_handles[handle] == NULL) {
        return false;
    }
    q = g_ioq_handles[handle];
    g_ioq_handles[handle] = NULL;
    g_ioq_handle_live -= 1;
    /* Dropping the handle must drain and join. Leaving workers alive lets a
     * later bin_buf_free race with an in-flight pread and abort. */
    return kaze_ioq_close(q);
}

int64_t kaze_ioq_handle_count(void)
{
    return g_ioq_handle_live;
}
