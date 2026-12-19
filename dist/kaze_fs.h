/* kaze_fs.h — capability-gated file I/O for Plan 23.
 *
 * The compiler host has always been able to read a source file (`source_read`),
 * but a Kaze program could not write a prepared CSV or read a raw one without a
 * Python helper. These are the user-facing primitives behind `std/fs`:
 *
 *   - reads are bounded (KAZE_FILE_MAX_BYTES) and land in the caller's arena;
 *   - writes go to `<path>.tmp.<pid>` and are renamed into place, so a crash
 *     never leaves a half-written artifact under the final name;
 *   - appends use "ab" and report a short write as a failure;
 *   - mkdir -p ignores EEXIST only when the existing entry really is a
 *     directory, so a regular file in the way is a clean error;
 *   - nothing aborts. Every failure returns false/-1 and leaves a human message
 *     in kaze_file_error(), which is a process-wide single slot like
 *     dataset_error(NULL): these routines are not thread-safe by design.
 *
 * The unit includes only kaze_rt.h for kaze_arena_t; a native-backend build
 * defines KAZE_FS_NO_ARENA and uses only the malloc entry point, because the
 * QBE host does not link kaze_rt.c.
 */
#ifndef KAZE_FS_H
#define KAZE_FS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "kaze_rt.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 512 MiB: the same ceiling the compiler's own source loader uses. A larger
 * file is refused with E_KAZE_OOM rather than taking the process down. */
#define KAZE_FILE_MAX_BYTES ((size_t)512u * 1024u * 1024u)

/* Read the whole file into a malloc'd, NUL-terminated buffer. The caller owns
 * *out_data and frees it with free(). */
bool kaze_file_read_alloc(const char *path, char **out_data, size_t *out_len);

#ifndef KAZE_FS_NO_ARENA
/* Read into the arena. *out_data is NUL-terminated and lives until the arena
 * is reset or freed. */
bool kaze_file_read(const char *path, kaze_arena_t *arena,
                    const char **out_data, size_t *out_len);
#endif

/* Atomic whole-file write: `<path>.tmp.<pid>`, fsync, then rename(). The parent
 * directory is not fsynced, so a power loss can revert the rename but never
 * expose a partially written file under the final name. */
bool kaze_file_write(const char *path, const char *data, size_t len);
/* Append in place, with ferror/fclose checked before reporting success. */
bool kaze_file_append(const char *path, const char *data, size_t len);
bool kaze_file_exists(const char *path);
/* Size in bytes, or -1 on failure. */
int64_t kaze_file_size(const char *path);
/* Recursive mkdir -p. */
bool kaze_dir_ensure(const char *path);
/* mkdir -p for the directory part of a file path (no separator is a no-op). */
bool kaze_dir_ensure_parent(const char *path);

/* ---- Plan 24: length-tagged binary buffers ----------------------------- *
 *
 * A Kaze text value is NUL-terminated for the C boundary, so a file with a
 * 0x00 byte cannot round-trip through `file_read`. These buffers carry an
 * explicit length and never inspect the payload as a C string.
 *
 * `kaze_bin_buf_new` and `kaze_bin_read_alloc` own malloc memory;
 * `kaze_bin_mmap_alloc` owns a read-only mapping. Free every handle with
 * `kaze_bin_buf_free`, which dispatches on the ownership flag.
 */
typedef struct kaze_bin_buf {
    uint8_t *data;
    size_t len;
    size_t cap;
    int owns_data;
    int mapped;
    void *map_base;
    size_t map_len;
} kaze_bin_buf_t;

/* Allocate a zero-filled buffer of `len` bytes; NULL on failure. */
kaze_bin_buf_t *kaze_bin_buf_new(size_t len);
/* Release malloc memory or unmap a mapping. Safe on NULL. */
void kaze_bin_buf_free(kaze_bin_buf_t *buf);
/* Copy `len` bytes from `offset`; a short source is a hard failure. */
kaze_bin_buf_t *kaze_bin_buf_slice(const kaze_bin_buf_t *src, size_t offset,
                                   size_t len);
/* Read a whole file into an owned buffer; preserves 0x00 bytes. */
kaze_bin_buf_t *kaze_bin_read_alloc(const char *path);
/* Atomic whole-file write with the same `<path>.tmp.<pid>` contract as
 * kaze_file_write. */
bool kaze_bin_write_all(const char *path, const uint8_t *data, size_t len);
/* Open a file descriptor for offset I/O. `writable` selects O_RDWR/O_RDONLY. */
int kaze_bin_open_fd(const char *path, bool writable);
bool kaze_bin_close_fd(int fd);
/* Positioned read into a fresh buffer. Reads exactly `len` bytes unless EOF
 * arrives early, in which case the returned buffer holds the bytes read and
 * kaze_file_error() records the short read. */
kaze_bin_buf_t *kaze_bin_pread_alloc(int fd, int64_t offset, size_t len);
/* Positioned write of every byte; a short write is an error, never success. */
bool kaze_bin_pwrite_all(int fd, int64_t offset, const uint8_t *data,
                         size_t len);
/* Positioned read into caller storage; requires the full `len` bytes. */
bool kaze_bin_pread_into(int fd, int64_t offset, uint8_t *dst, size_t dst_len,
                         size_t len);
/* Explicit little-endian fixed-width access. A get answers -1 (and records an
 * error) when the range leaves the buffer; a set answers false. */
int64_t kaze_bin_get_u16(const kaze_bin_buf_t *buf, size_t off);
bool kaze_bin_set_u16(kaze_bin_buf_t *buf, size_t off, uint64_t value);
int64_t kaze_bin_get_u32(const kaze_bin_buf_t *buf, size_t off);
bool kaze_bin_set_u32(kaze_bin_buf_t *buf, size_t off, uint64_t value);
int64_t kaze_bin_get_i32(const kaze_bin_buf_t *buf, size_t off);
bool kaze_bin_set_i32(kaze_bin_buf_t *buf, size_t off, int64_t value);
/* Read-only mapping of `len` bytes at `offset`; `len == 0` maps to EOF. */
kaze_bin_buf_t *kaze_bin_mmap_alloc(const char *path, int64_t offset,
                                    size_t len);
/* CRC32C (Castagnoli), bit-exact on every backend. */
uint32_t kaze_crc32c(const uint8_t *data, size_t len);
/* Flush a writable descriptor to stable storage. */
bool kaze_bin_fsync(int fd);
/* Ask the kernel not to keep this descriptor's pages in the unified cache
 * (F_NOCACHE on macOS, posix_fadvise(DONTNEED) elsewhere). A no-op where the
 * platform has neither. */
bool kaze_bin_set_nocache(int fd, bool on);

/* ---- Plan 24: stable numeric handles for Kaze values ------------------- *
 *
 * A `.kaze` program cannot hold a pointer, so `std/bin` speaks integers. The
 * table is a process-wide fixed array: 4096 slots, handles from 1 upward, no
 * allocation on the hot path. A handle is opaque; freeing it twice is a clean
 * false, not a double free.
 */
#define KAZE_BIN_MAX_HANDLES 4096

/* Register `buf` and answer a handle >= 1, or 0 when the table is full. The
 * table owns the buffer from then on; do not free it directly. */
int kaze_bin_handle_new(kaze_bin_buf_t *buf);
/* Borrow the buffer, or NULL for an unknown/freed handle. */
kaze_bin_buf_t *kaze_bin_handle_get(int handle);
/* Free the buffer and retire the handle. */
bool kaze_bin_handle_free(int handle);
/* Live handles, for leak assertions in the test harness. */
int64_t kaze_bin_handle_count(void);

/* Message for the most recent failure; "" when the last call succeeded. */
const char *kaze_file_error(void);

#ifdef __cplusplus
}
#endif

#endif /* KAZE_FS_H */
