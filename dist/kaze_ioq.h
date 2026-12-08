/* kaze_ioq.h — fixed-slot asynchronous 4 KiB block I/O queue (Plan 24, ws 3).
 *
 * A bounded pool of POSIX workers turns NVMe latency into overlap instead of a
 * stall: the caller submits `(offset, len, destination)` and keeps computing;
 * a later `kaze_ioq_wait` blocks only for the block it actually needs. The
 * unit is domain-agnostic and knows nothing about the container that uses it.
 *
 * Contract:
 *   - the caller owns every destination/source buffer and keeps it alive
 *     until the matching wait/poll has returned;
 *   - `submit` never blocks: a full queue answers -1 and the caller decides;
 *   - `poll` consumes one completed tag or answers -1;
 *   - `wait` consumes the named tag and is safe to call after `poll` has
 *     already consumed it (it answers false);
 *   - `close` drains in-flight requests, joins every worker and frees the
 *     queue; no request is left half-written.
 *
 * On a platform without pthreads the queue refuses to open and the caller
 * falls back to synchronous `std/bin` positioned reads.
 */
#ifndef KAZE_IOQ_H
#define KAZE_IOQ_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define KAZE_IOQ_BLOCK_BYTES 4096
#define KAZE_IOQ_MAX_WORKERS 16
#define KAZE_IOQ_MAX_DEPTH 1024

typedef struct kaze_ioq kaze_ioq_t;

/* Open a queue over an already-open, readable descriptor. `workers` is clamped
 * to [1, KAZE_IOQ_MAX_WORKERS] and `depth` to [1, KAZE_IOQ_MAX_DEPTH]. */
kaze_ioq_t *kaze_ioq_open(int fd, int workers, int depth);

/* Submit one positioned read into `dst`. Answers a non-negative tag, or -1. */
int kaze_ioq_submit(kaze_ioq_t *q, int64_t offset, size_t len, void *dst);
int kaze_ioq_submit_read(kaze_ioq_t *q, int64_t offset, size_t len, void *dst);

/* Submit one positioned write from `src`. The source bytes are copied by the
 * worker before the tag completes; the caller may reuse the buffer after the
 * matching wait/poll, but not before. */
int kaze_ioq_submit_write(kaze_ioq_t *q, int64_t offset, size_t len,
                          const void *src);

/* Consume one completed tag, or -1 when none is ready. */
int kaze_ioq_poll(kaze_ioq_t *q);

/* Block until `tag` completes. Answers false for an unknown/consumed tag,
 * a failed read, or a closed queue. */
bool kaze_ioq_wait(kaze_ioq_t *q, int tag);

/* True when the request named by `tag` succeeded; meaningful after wait. */
bool kaze_ioq_ok(const kaze_ioq_t *q, int tag);

/* Drain, join and free. Safe on NULL. */
bool kaze_ioq_close(kaze_ioq_t *q);

/* Number of completed-but-unconsumed slots. */
int64_t kaze_ioq_ready(const kaze_ioq_t *q);

/* Number of slots currently in flight (queued + running). */
int64_t kaze_ioq_inflight(const kaze_ioq_t *q);

/* Last failure message, "" when the last call succeeded. */
const char *kaze_ioq_error(const kaze_ioq_t *q);

/* ---- opaque numeric handles -------------------------------------------- *
 *
 * A `.kaze` program holds an integer. The table is process-wide and fixed;
 * closing frees the queue and retires the handle, and any stale handle then
 * resolves to NULL rather than a freed pointer.
 */
#define KAZE_IOQ_MAX_HANDLES 1024

int kaze_ioq_handle_new(kaze_ioq_t *q);
kaze_ioq_t *kaze_ioq_handle_get(int handle);
bool kaze_ioq_handle_free(int handle);
int64_t kaze_ioq_handle_count(void);

#ifdef __cplusplus
}
#endif

#endif /* KAZE_IOQ_H */
