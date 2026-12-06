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

/* Atomic whole-file write: `<path>.tmp.<pid>` then rename(). */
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

/* Message for the most recent failure; "" when the last call succeeded. */
const char *kaze_file_error(void);

#ifdef __cplusplus
}
#endif

#endif /* KAZE_FS_H */
