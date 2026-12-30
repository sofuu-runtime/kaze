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
    {
        const char *fi = getenv("KAZE_FAULT_INJECT");
        if (fi != NULL && strcmp(fi, "fs.read") == 0) {
            fs_error("E_KAZE_IO: injected fs.read failure for %s", path ? path : "");
            return false;
        }
    }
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
    {
        const char *fi = getenv("KAZE_FAULT_INJECT");
        if (fi != NULL && strcmp(fi, "fs.write") == 0) {
            fs_error("E_KAZE_IO: injected fs.write failure for %s", path ? path : "");
            return false;
        }
    }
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
#ifndef _WIN32
    /* Rename is atomic, but it is not durable by itself: without an fsync the
     * new name can point at unwritten pages after a power loss. Sync the temp
     * before the directory entry moves. The parent directory is not synced, so
     * a crash can still revert the rename, never expose a torn file. */
    if (ok && fsync(fileno(fp)) != 0) {
        fs_error("file_write: syncing %s failed: %s", tmp, fs_errno_text(errno));
        ok = false;
    }
#endif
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

/* ------------------------------------------------------------------------- */
/* Plan 24: length-tagged binary buffers, offset I/O, mmap and CRC32C         */
/* ------------------------------------------------------------------------- */

#include <fcntl.h>

#if !defined(_WIN32)
#include <sys/mman.h>
#endif

#if defined(__aarch64__) && defined(__ARM_FEATURE_CRC32)
#include <arm_acle.h>
#endif
#if defined(__x86_64__) && defined(__SSE4_2__)
#include <nmmintrin.h>
#endif

static kaze_bin_buf_t *fs_bin_alloc_buf(void)
{
    return (kaze_bin_buf_t *)calloc(1u, sizeof(kaze_bin_buf_t));
}

kaze_bin_buf_t *kaze_bin_buf_new(size_t len)
{
    kaze_bin_buf_t *b;
    fs_clear_error();
    if (len > KAZE_FILE_MAX_BYTES) {
        fs_error("bin_buffer: %lu bytes exceeds the %lu MiB ceiling",
                 (unsigned long)len,
                 (unsigned long)(KAZE_FILE_MAX_BYTES / (1024u * 1024u)));
        return NULL;
    }
    b = fs_bin_alloc_buf();
    if (b == NULL) {
        fs_error("bin_buffer: cannot allocate the handle");
        return NULL;
    }
    b->data = (uint8_t *)calloc(len == 0u ? 1u : len, 1u);
    if (b->data == NULL) {
        free(b);
        fs_error("bin_buffer: cannot allocate %lu bytes", (unsigned long)len);
        return NULL;
    }
    b->len = len;
    b->cap = len;
    b->owns_data = 1;
    return b;
}

void kaze_bin_buf_free(kaze_bin_buf_t *b)
{
    if (b == NULL) {
        return;
    }
    if (b->mapped && b->map_base != NULL && b->map_len > 0u) {
#if !defined(_WIN32)
        (void)munmap(b->map_base, b->map_len);
#endif
    } else if (b->owns_data) {
        free(b->data);
    }
    free(b);
}

kaze_bin_buf_t *kaze_bin_buf_slice(const kaze_bin_buf_t *src, size_t offset,
                                   size_t len)
{
    kaze_bin_buf_t *b;
    fs_clear_error();
    if (src == NULL) {
        fs_error("bin_slice: NULL buffer");
        return NULL;
    }
    if (offset > src->len || len > src->len - offset) {
        fs_error("bin_slice: [%lu, %lu) is outside a %lu byte buffer",
                 (unsigned long)offset, (unsigned long)(offset + len),
                 (unsigned long)src->len);
        return NULL;
    }
    b = kaze_bin_buf_new(len);
    if (b == NULL) {
        return NULL;
    }
    if (len != 0u) {
        memcpy(b->data, src->data + offset, len);
    }
    return b;
}

kaze_bin_buf_t *kaze_bin_read_alloc(const char *path)
{
    char *raw = NULL;
    size_t len = 0;
    kaze_bin_buf_t *b;
    if (!kaze_file_read_alloc(path, &raw, &len)) {
        return NULL;
    }
    b = fs_bin_alloc_buf();
    if (b == NULL) {
        free(raw);
        fs_error("bin_read: cannot allocate the handle");
        return NULL;
    }
    b->data = (uint8_t *)raw;
    b->len = len;
    b->cap = len;
    b->owns_data = 1;
    return b;
}

bool kaze_bin_write_all(const char *path, const uint8_t *data, size_t len)
{
    if (data == NULL && len != 0u) {
        fs_clear_error();
        fs_error("bin_write: NULL data with a non-zero length");
        return false;
    }
    return kaze_file_write(path, (const char *)(data != NULL ? data : (const uint8_t *)""), len);
}

int kaze_bin_open_fd(const char *path, bool writable)
{
    int flags;
    int fd;
    fs_clear_error();
    if (path == NULL || path[0] == '\0') {
        fs_error("bin_open: empty path");
        return -1;
    }
    flags = writable ? (O_RDWR | O_CREAT) : O_RDONLY;
#ifdef O_CLOEXEC
    flags |= O_CLOEXEC;
#endif
    fd = open(path, flags, 0666);
    if (fd < 0) {
        fs_error("bin_open: cannot open %s: %s", path, fs_errno_text(errno));
    }
    return fd;
}

bool kaze_bin_close_fd(int fd)
{
    fs_clear_error();
    if (fd < 0) {
        fs_error("bin_close: invalid handle %d", fd);
        return false;
    }
    if (close(fd) != 0) {
        fs_error("bin_close: close(%d) failed: %s", fd, fs_errno_text(errno));
        return false;
    }
    return true;
}

static bool fs_pread_all(int fd, int64_t offset, uint8_t *dst, size_t len,
                         size_t *out_read)
{
    size_t done = 0u;
    *out_read = 0u;
    while (done < len) {
#if defined(_WIN32)
        long got;
        if (_lseeki64(fd, (long long)(offset + (int64_t)done), SEEK_SET) < 0) {
            return false;
        }
        got = (long)_read(fd, (char *)dst + done, (unsigned)(len - done));
        if (got <= 0) {
            break;
        }
        done += (size_t)got;
#else
        ssize_t got = pread(fd, dst + done, len - done,
                            (off_t)(offset + (int64_t)done));
        if (got < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if (got == 0) {
            break;
        }
        done += (size_t)got;
#endif
    }
    *out_read = done;
    return true;
}

kaze_bin_buf_t *kaze_bin_pread_alloc(int fd, int64_t offset, size_t len)
{
    kaze_bin_buf_t *b;
    size_t got = 0u;
    fs_clear_error();
    if (fd < 0 || offset < 0) {
        fs_error("bin_pread: invalid handle or offset");
        return NULL;
    }
    b = kaze_bin_buf_new(len);
    if (b == NULL) {
        return NULL;
    }
    if (!fs_pread_all(fd, offset, b->data, len, &got)) {
        fs_error("bin_pread: read at %lld failed: %s", (long long)offset,
                 fs_errno_text(errno));
        kaze_bin_buf_free(b);
        return NULL;
    }
    if (got < len) {
        fs_error("bin_pread: short read at %lld: %lu of %lu bytes",
                 (long long)offset, (unsigned long)got, (unsigned long)len);
    }
    b->len = got;
    return b;
}

static bool fs_pwrite_all(int fd, int64_t offset, const uint8_t *src,
                          size_t len){
    size_t done = 0u;
    while (done < len) {
#if defined(_WIN32)
        long put;
        if (_lseeki64(fd, (long long)(offset + (int64_t)done), SEEK_SET) < 0) {
            return false;
        }
        put = (long)_write(fd, (const char *)src + done, (unsigned)(len - done));
        if (put <= 0) {
            return false;
        }
        done += (size_t)put;
#else
        ssize_t put = pwrite(fd, src + done, len - done,
                             (off_t)(offset + (int64_t)done));
        if (put < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if (put == 0) {
            return false;
        }
        done += (size_t)put;
#endif
    }
    return true;
}

bool kaze_bin_pwrite_all(int fd, int64_t offset, const uint8_t *data,
                         size_t len)
{
    fs_clear_error();
    if (fd < 0 || offset < 0) {
        fs_error("bin_pwrite: invalid handle or offset");
        return false;
    }
    if (data == NULL && len != 0u) {
        fs_error("bin_pwrite: NULL data with a non-zero length");
        return false;
    }
    if (!fs_pwrite_all(fd, offset, data != NULL ? data : (const uint8_t *)"",
                       len)) {
        fs_error("bin_pwrite: write at %lld failed: %s", (long long)offset,
                 fs_errno_text(errno));
        return false;
    }
    return true;
}

kaze_bin_buf_t *kaze_bin_mmap_alloc(const char *path, int64_t offset,
                                    size_t len)
{
    kaze_bin_buf_t *b;
    fs_clear_error();
    if (path == NULL || path[0] == '\0' || offset < 0) {
        fs_error("bin_mmap: empty path or negative offset");
        return NULL;
    }
    if (len > KAZE_FILE_MAX_BYTES) {
        fs_error("bin_mmap: %lu bytes exceeds the mapping ceiling",
                 (unsigned long)len);
        return NULL;
    }
#if defined(_WIN32)
    {
        /* No portable mapping in the C99 build: return an owned copy. */
        kaze_bin_buf_t *whole = kaze_bin_read_alloc(path);
        if (whole == NULL) {
            return NULL;
        }
        if (offset > (int64_t)whole->len ||
            len > whole->len - (size_t)offset) {
            fs_error("bin_mmap: range is outside %s", path);
            kaze_bin_buf_free(whole);
            return NULL;
        }
        if (len == 0u) len = whole->len - (size_t)offset;
        b = kaze_bin_buf_slice(whole, (size_t)offset, len);
        kaze_bin_buf_free(whole);
        return b;
    }
#else
    {
        int fd = open(path, O_RDONLY);
        struct stat st;
        void *map;
        if (fd < 0) {
            fs_error("bin_mmap: cannot open %s: %s", path, fs_errno_text(errno));
            return NULL;
        }
        if (fstat(fd, &st) != 0 || st.st_size < 0) {
            fs_error("bin_mmap: cannot stat %s: %s", path, fs_errno_text(errno));
            (void)close(fd);
            return NULL;
        }
        if (offset > (int64_t)st.st_size ||
            len > (size_t)((int64_t)st.st_size - offset)) {
            fs_error("bin_mmap: [%lld, %lld) is outside %s",
                     (long long)offset, (long long)(offset + (int64_t)len), path);
            (void)close(fd);
            return NULL;
        }
        if (len == 0u) {
            len = (size_t)((int64_t)st.st_size - offset);
        }
        if (len == 0u) {
            (void)close(fd);
            return kaze_bin_buf_new(0u);
        }
        {
            /* mmap offset must be page aligned. Map the page containing the
             * requested offset and expose the requested window inside it;
             * callers may ask for any byte offset. */
            long page = sysconf(_SC_PAGESIZE);
            size_t page_size = page > 0 ? (size_t)page : 4096u;
            size_t delta = (size_t)((uint64_t)offset % (uint64_t)page_size);
            size_t map_len = len + delta;
            if (map_len < len) {
                fs_error("bin_mmap: range overflows");
                (void)close(fd);
                return NULL;
            }
            map = mmap(NULL, map_len, PROT_READ, MAP_PRIVATE, fd,
                       (off_t)(offset - (int64_t)delta));
            (void)close(fd);
            if (map == MAP_FAILED) {
                fs_error("bin_mmap: mmap %s failed: %s", path, fs_errno_text(errno));
                return NULL;
            }
            b = fs_bin_alloc_buf();
            if (b == NULL) {
                (void)munmap(map, map_len);
                fs_error("bin_mmap: cannot allocate the handle");
                return NULL;
            }
            b->data = (uint8_t *)map + delta;
            b->len = len;
            b->cap = len;
            b->mapped = 1;
            b->map_base = map;
            b->map_len = map_len;
            return b;
        }
    }
#endif
}

#if defined(KAZE_CRC32C_FORCE_SOFT) || \
    (!(defined(__aarch64__) && defined(__ARM_FEATURE_CRC32)) && \
     !(defined(__x86_64__) && defined(__SSE4_2__)))
static uint32_t fs_crc32c_table[256];
static int fs_crc32c_ready = 0;

static void fs_crc32c_fill(void)
{
    uint32_t i;
    for (i = 0u; i < 256u; i++) {
        uint32_t c = i;
        int k;
        for (k = 0; k < 8; k++) {
            c = (c & 1u) ? (0x82f63b78u ^ (c >> 1u)) : (c >> 1u);
        }
        fs_crc32c_table[i] = c;
    }
    fs_crc32c_ready = 1;
}

#endif

uint32_t kaze_crc32c(const uint8_t *data, size_t len)
{
    uint32_t crc = 0xffffffffu;
    size_t i = 0u;
    if (data == NULL && len != 0u) {
        return 0u;
    }
#if !defined(KAZE_CRC32C_FORCE_SOFT) && defined(__aarch64__) && defined(__ARM_FEATURE_CRC32)
    while (i + 8u <= len) {
        uint64_t word;
        memcpy(&word, data + i, 8u);
        crc = __crc32cd(crc, word);
        i += 8u;
    }
    while (i < len) {
        crc = __crc32cb(crc, data[i]);
        i++;
    }
#elif !defined(KAZE_CRC32C_FORCE_SOFT) && defined(__x86_64__) && defined(__SSE4_2__)
    while (i + 8u <= len) {
        uint64_t word;
        memcpy(&word, data + i, 8u);
        crc = (uint32_t)_mm_crc32_u64((uint64_t)crc, word);
        i += 8u;
    }
    while (i < len) {
        crc = (uint32_t)_mm_crc32_u8(crc, data[i]);
        i++;
    }
#else
    if (!fs_crc32c_ready) {
        fs_crc32c_fill();
    }
    while (i < len) {
        crc = fs_crc32c_table[(crc ^ data[i]) & 0xffu] ^ (crc >> 8u);
        i++;
    }
#endif
    return crc ^ 0xffffffffu;
}

/* ---- Plan 24: durable writes and the handle table ---------------------- */

bool kaze_bin_fsync(int fd)
{
    fs_clear_error();
    if (fd < 0) {
        fs_error("bin_sync: invalid handle %d", fd);
        return false;
    }
#if defined(_WIN32)
    if (_commit(fd) != 0) {
        fs_error("bin_sync: _commit(%d) failed: %s", fd, fs_errno_text(errno));
        return false;
    }
#else
    if (fsync(fd) != 0) {
        fs_error("bin_sync: fsync(%d) failed: %s", fd, fs_errno_text(errno));
        return false;
    }
#endif
    return true;
}

bool kaze_bin_set_nocache(int fd, bool on)
{
    fs_clear_error();
    if (fd < 0) {
        fs_error("bin_nocache: invalid handle %d", fd);
        return false;
    }
#if defined(__APPLE__) && !defined(_WIN32)
    if (fcntl(fd, F_NOCACHE, on ? 1 : 0) == -1) {
        fs_error("bin_nocache: F_NOCACHE failed: %s", fs_errno_text(errno));
        return false;
    }
    return true;
#elif defined(POSIX_FADV_DONTNEED) && !defined(_WIN32)
    if (!on) {
        return true;
    }
    if (posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED) != 0) {
        fs_error("bin_nocache: posix_fadvise failed");
        return false;
    }
    return true;
#else
    (void)on;
    return true;
#endif
}

static kaze_bin_buf_t *g_bin_handles[KAZE_BIN_MAX_HANDLES];
static int64_t g_bin_handle_live = 0;

int kaze_bin_handle_new(kaze_bin_buf_t *buf)
{
    int i;
    fs_clear_error();
    if (buf == NULL) {
        fs_error("bin_handle: NULL buffer");
        return 0;
    }
    for (i = 1; i < KAZE_BIN_MAX_HANDLES; ++i) {
        if (g_bin_handles[i] == NULL) {
            g_bin_handles[i] = buf;
            g_bin_handle_live += 1;
            return i;
        }
    }
    fs_error("bin_handle: the handle table (%d) is full", KAZE_BIN_MAX_HANDLES);
    return 0;
}

kaze_bin_buf_t *kaze_bin_handle_get(int handle)
{
    fs_clear_error();
    if (handle <= 0 || handle >= KAZE_BIN_MAX_HANDLES ||
        g_bin_handles[handle] == NULL) {
        fs_error("bin_handle: %d is not a live handle", handle);
        return NULL;
    }
    return g_bin_handles[handle];
}

bool kaze_bin_handle_free(int handle)
{
    fs_clear_error();
    if (handle <= 0 || handle >= KAZE_BIN_MAX_HANDLES ||
        g_bin_handles[handle] == NULL) {
        fs_error("bin_handle: %d is not a live handle", handle);
        return false;
    }
    kaze_bin_buf_free(g_bin_handles[handle]);
    g_bin_handles[handle] = NULL;
    g_bin_handle_live -= 1;
    return true;
}

int64_t kaze_bin_handle_count(void)
{
    return g_bin_handle_live;
}

bool kaze_bin_pread_into(int fd, int64_t offset, uint8_t *dst, size_t dst_len,
                         size_t len)
{
    size_t got = 0u;
    fs_clear_error();
    if (fd < 0 || offset < 0 || (dst == NULL && len != 0u)) {
        fs_error("bin_pread_into: invalid descriptor, offset or destination");
        return false;
    }
    if (len > dst_len) {
        fs_error("bin_pread_into: %lu bytes do not fit in %lu",
                 (unsigned long)len, (unsigned long)dst_len);
        return false;
    }
    if (!fs_pread_all(fd, offset, dst, len, &got)) {
        fs_error("bin_pread_into: read at %lld failed: %s", (long long)offset,
                 fs_errno_text(errno));
        return false;
    }
    if (got != len) {
        fs_error("bin_pread_into: short read at %lld: %lu of %lu bytes",
                 (long long)offset, (unsigned long)got, (unsigned long)len);
        return false;
    }
    return true;
}

static bool fs_bin_range(const kaze_bin_buf_t *b, size_t off, size_t n)
{
    fs_clear_error();
    if (b == NULL) {
        fs_error("bin_le: NULL buffer");
        return false;
    }
    if (off > b->len || n > b->len - off) {
        fs_error("bin_le: [%lu, %lu) is outside a %lu byte buffer",
                 (unsigned long)off, (unsigned long)(off + n),
                 (unsigned long)b->len);
        return false;
    }
    return true;
}

int64_t kaze_bin_get_u16(const kaze_bin_buf_t *b, size_t off)
{
    if (!fs_bin_range(b, off, 2u)) {
        return -1;
    }
    return (int64_t)((uint64_t)b->data[off] |
                     ((uint64_t)b->data[off + 1u] << 8));
}

bool kaze_bin_set_u16(kaze_bin_buf_t *b, size_t off, uint64_t value)
{
    if (!fs_bin_range(b, off, 2u)) {
        return false;
    }
    b->data[off] = (uint8_t)(value & 0xffu);
    b->data[off + 1u] = (uint8_t)((value >> 8) & 0xffu);
    return true;
}

int64_t kaze_bin_get_u32(const kaze_bin_buf_t *b, size_t off)
{
    if (!fs_bin_range(b, off, 4u)) {
        return -1;
    }
    return (int64_t)((uint64_t)b->data[off] |
                     ((uint64_t)b->data[off + 1u] << 8) |
                     ((uint64_t)b->data[off + 2u] << 16) |
                     ((uint64_t)b->data[off + 3u] << 24));
}

bool kaze_bin_set_u32(kaze_bin_buf_t *b, size_t off, uint64_t value)
{
    if (!fs_bin_range(b, off, 4u)) {
        return false;
    }
    b->data[off] = (uint8_t)(value & 0xffu);
    b->data[off + 1u] = (uint8_t)((value >> 8) & 0xffu);
    b->data[off + 2u] = (uint8_t)((value >> 16) & 0xffu);
    b->data[off + 3u] = (uint8_t)((value >> 24) & 0xffu);
    return true;
}

int64_t kaze_bin_get_i32(const kaze_bin_buf_t *b, size_t off)
{
    int64_t raw = kaze_bin_get_u32(b, off);
    if (raw < 0) {
        return raw;
    }
    if (raw >= 0x80000000LL) {
        return raw - 0x100000000LL;
    }
    return raw;
}

bool kaze_bin_set_i32(kaze_bin_buf_t *b, size_t off, int64_t value)
{
    return kaze_bin_set_u32(b, off, (uint64_t)value & UINT64_C(0xffffffff));
}
