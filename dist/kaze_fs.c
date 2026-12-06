/* kaze_fs.c — see kaze_fs.h for the contract. POSIX/C99 only, no traps. */
#include "kaze_fs.h"

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>

#ifdef _WIN32
#include <direct.h>
#include <process.h>
#define kz_mkdir(p) _mkdir(p)
#define kz_getpid() _getpid()
#define kz_unlink(p) _unlink(p)
#else
#include <unistd.h>
#define kz_mkdir(p) mkdir((p), 0777)
#define kz_getpid() getpid()
#define kz_unlink(p) unlink(p)
#endif

#ifndef S_ISDIR
#define S_ISDIR(m) (((m) & 0170000) == 0040000)
#endif

#define KZ_FS_ERROR_CAP 512

static char g_fs_error[KZ_FS_ERROR_CAP];

static void fs_clear_error(void)
{
    g_fs_error[0] = '\0';
}

static void fs_error(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    (void)vsnprintf(g_fs_error, sizeof g_fs_error, fmt, ap);
    va_end(ap);
}

static const char *fs_errno_text(int code)
{
    const char *s = strerror(code);
    return s != NULL ? s : "unknown error";
}

const char *kaze_file_error(void)
{
    return g_fs_error;
}

static bool fs_grow(char **buf, size_t *cap, size_t need)
{
    size_t next = *cap;
    char *p;

    if (need > KAZE_FILE_MAX_BYTES) {
        fs_error("file is larger than the %lu MiB read ceiling",
                 (unsigned long)(KAZE_FILE_MAX_BYTES / (1024u * 1024u)));
        return false;
    }
    while (next < need) {
        if (next > KAZE_FILE_MAX_BYTES / 2u) {
            next = KAZE_FILE_MAX_BYTES;
            break;
        }
        next *= 2u;
    }
    if (next < need) {
        next = need;
    }
    p = (char *)realloc(*buf, next + 1u);
    if (p == NULL) {
        fs_error("cannot allocate %lu bytes for the file",
                 (unsigned long)(next + 1u));
        return false;
    }
    *buf = p;
    *cap = next;
    return true;
}

bool kaze_file_read_alloc(const char *path, char **out_data, size_t *out_len)
{
    FILE *fp;
    char *buf;
    size_t cap = 8192u;
    size_t len = 0;

    fs_clear_error();
    if (out_data == NULL || out_len == NULL) {
        fs_error("file_read: NULL output pointer");
        return false;
    }
    *out_data = NULL;
    *out_len = 0;
    if (path == NULL || path[0] == '\0') {
        fs_error("file_read: empty path");
        return false;
    }
    fp = fopen(path, "rb");
    if (fp == NULL) {
        fs_error("file_read: cannot open %s: %s", path, fs_errno_text(errno));
        return false;
    }
    buf = (char *)malloc(cap + 1u);
    if (buf == NULL) {
        (void)fclose(fp);
        fs_error("file_read: cannot allocate the read buffer");
        return false;
    }
    for (;;) {
        size_t n;
        if (len == cap) {
            if (!fs_grow(&buf, &cap, cap + 1u)) {
                free(buf);
                (void)fclose(fp);
                return false;
            }
        }
        n = fread(buf + len, 1u, cap - len, fp);
        len += n;
        if (n == 0u) {
            break;
        }
    }
    if (ferror(fp)) {
        int code = errno;
        free(buf);
        (void)fclose(fp);
        fs_error("file_read: %s: %s", path, fs_errno_text(code));
        return false;
    }
    if (fclose(fp) != 0) {
        fs_error("file_read: closing %s failed: %s", path, fs_errno_text(errno));
        free(buf);
        return false;
    }
    buf[len] = '\0';
    *out_data = buf;
    *out_len = len;
    return true;
}

#ifndef KAZE_FS_NO_ARENA
bool kaze_file_read(const char *path, kaze_arena_t *arena,
                    const char **out_data, size_t *out_len)
{
    char *raw = NULL;
    size_t len = 0;
    char *copy;

    if (out_data == NULL || out_len == NULL) {
        fs_clear_error();
        fs_error("file_read: NULL output pointer");
        return false;
    }
    *out_data = "";
    *out_len = 0;
    if (arena == NULL) {
        fs_clear_error();
        fs_error("file_read: no arena");
        return false;
    }
    if (!kaze_file_read_alloc(path, &raw, &len)) {
        return false;
    }
    copy = (char *)kmalloc(arena, len + 1u);
    if (copy == NULL) {
        free(raw);
        fs_error("file_read: the %lu byte file did not fit the arena",
                 (unsigned long)(len + 1u));
        return false;
    }
    memcpy(copy, raw, len + 1u);
    free(raw);
    *out_data = copy;
    *out_len = len;
    return true;
}
#endif

static bool fs_write_all(FILE *fp, const char *data, size_t len)
{
    size_t done = 0;
    while (done < len) {
        size_t n = fwrite(data + done, 1u, len - done, fp);
        if (n == 0u) {
            return false;
        }
        done += n;
    }
    return true;
}

bool kaze_file_write(const char *path, const char *data, size_t len)
{
    FILE *fp;
    char *tmp;
    size_t need;
    int n;
    bool ok = true;

    fs_clear_error();
    if (path == NULL || path[0] == '\0') {
        fs_error("file_write: empty path");
        return false;
    }
    if (data == NULL && len != 0u) {
        fs_error("file_write: NULL data with a non-zero length");
        return false;
    }
    need = strlen(path) + 32u;
    tmp = (char *)malloc(need);
    if (tmp == NULL) {
        fs_error("file_write: cannot allocate the temporary path");
        return false;
    }
    n = snprintf(tmp, need, "%s.tmp.%ld", path, (long)kz_getpid());
    if (n < 0 || (size_t)n >= need) {
        free(tmp);
        fs_error("file_write: the temporary path is too long");
        return false;
    }
    fp = fopen(tmp, "wb");
    if (fp == NULL) {
        fs_error("file_write: cannot create %s: %s", tmp, fs_errno_text(errno));
        free(tmp);
        return false;
    }
    if (!fs_write_all(fp, data, len)) {
        fs_error("file_write: writing %s failed: %s", tmp, fs_errno_text(errno));
        ok = false;
    }
    if (ok && fflush(fp) != 0) {
        fs_error("file_write: flushing %s failed: %s", tmp, fs_errno_text(errno));
        ok = false;
    }
    if (fclose(fp) != 0 && ok) {
        fs_error("file_write: closing %s failed: %s", tmp, fs_errno_text(errno));
        ok = false;
    }
    if (ok) {
        if (rename(tmp, path) != 0) {
            fs_error("file_write: cannot rename %s to %s: %s", tmp, path,
                     fs_errno_text(errno));
            ok = false;
        }
    }
    if (!ok) {
        (void)kz_unlink(tmp);
    }
    free(tmp);
    return ok;
}

bool kaze_file_append(const char *path, const char *data, size_t len)
{
    FILE *fp;
    bool ok = true;

    fs_clear_error();
    if (path == NULL || path[0] == '\0') {
        fs_error("file_append: empty path");
        return false;
    }
    if (data == NULL && len != 0u) {
        fs_error("file_append: NULL data with a non-zero length");
        return false;
    }
    fp = fopen(path, "ab");
    if (fp == NULL) {
        fs_error("file_append: cannot open %s: %s", path, fs_errno_text(errno));
        return false;
    }
    if (!fs_write_all(fp, data, len)) {
        fs_error("file_append: writing %s failed: %s", path, fs_errno_text(errno));
        ok = false;
    }
    if (ok && fflush(fp) != 0) {
        fs_error("file_append: flushing %s failed: %s", path, fs_errno_text(errno));
        ok = false;
    }
    if (fclose(fp) != 0 && ok) {
        fs_error("file_append: closing %s failed: %s", path, fs_errno_text(errno));
        ok = false;
    }
    return ok;
}

bool kaze_file_exists(const char *path)
{
    struct stat st;
    fs_clear_error();
    if (path == NULL || path[0] == '\0') {
        return false;
    }
    return stat(path, &st) == 0;
}

int64_t kaze_file_size(const char *path)
{
    struct stat st;
    fs_clear_error();
    if (path == NULL || path[0] == '\0') {
        fs_error("file_size: empty path");
        return -1;
    }
    if (stat(path, &st) != 0) {
        fs_error("file_size: cannot stat %s: %s", path, fs_errno_text(errno));
        return -1;
    }
    return (int64_t)st.st_size;
}

static bool fs_ensure_one(const char *path)
{
    struct stat st;
    if (kz_mkdir(path) == 0) {
        return true;
    }
    if (errno != EEXIST) {
        fs_error("dir_ensure: cannot create %s: %s", path, fs_errno_text(errno));
        return false;
    }
    if (stat(path, &st) != 0) {
        fs_error("dir_ensure: cannot stat %s: %s", path, fs_errno_text(errno));
        return false;
    }
    if (!S_ISDIR(st.st_mode)) {
        fs_error("dir_ensure: %s exists and is not a directory", path);
        return false;
    }
    return true;
}

bool kaze_dir_ensure(const char *path)
{
    char *copy;
    char *p;
    bool ok = true;

    fs_clear_error();
    if (path == NULL || path[0] == '\0') {
        fs_error("dir_ensure: empty path");
        return false;
    }
    copy = (char *)malloc(strlen(path) + 1u);
    if (copy == NULL) {
        fs_error("dir_ensure: cannot allocate the path copy");
        return false;
    }
    strcpy(copy, path);
    /* Walk every separator after the first character so "/a/b" creates "a"
     * relative to the root, not an empty component. A leading "//" is harmless:
     * the first pass sees "/" which is already a directory. */
    p = copy + 1;
    while (*p != '\0' && ok) {
        if (*p == '/' || *p == '\\') {
            char saved = *p;
            *p = '\0';
            if (copy[0] != '\0') {
                ok = fs_ensure_one(copy);
            }
            *p = saved;
        }
        p++;
    }
    if (ok) {
        ok = fs_ensure_one(copy);
    }
    free(copy);
    return ok;
}

bool kaze_dir_ensure_parent(const char *path)
{
    char *copy;
    char *slash;
    bool ok;

    fs_clear_error();
    if (path == NULL || path[0] == '\0') {
        fs_error("dir_ensure_parent: empty path");
        return false;
    }
    copy = (char *)malloc(strlen(path) + 1u);
    if (copy == NULL) {
        fs_error("dir_ensure_parent: cannot allocate the path copy");
        return false;
    }
    strcpy(copy, path);
    slash = strrchr(copy, '/');
    if (slash == NULL) {
        free(copy);
        return true;
    }
    if (slash == copy) {
        slash[1] = '\0'; /* "/name": the root always exists */
    } else {
        *slash = '\0';
    }
    ok = kaze_dir_ensure(copy);
    free(copy);
    return ok;
}
