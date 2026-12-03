/* tests/runtime/rt_common.h — shared assertions for the Wave 1 runtime harness.
 *
 * Every driver in this directory is built with ASan and UBSan by
 * scripts/rt-check.sh. The trap sink makes a trapped runtime call observable:
 * the default handler prints and the call continues, which is exactly the
 * contract the harness wants to check.
 */
#ifndef KAZE_RT_COMMON_H
#define KAZE_RT_COMMON_H

#include "kaze_rt.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int rt_checks = 0;
static int rt_failures = 0;
static char rt_last_code[64];

static inline int rt_trap_sink(const char *code, const char *message)
{
    (void)snprintf(rt_last_code, sizeof rt_last_code, "%s", code);
    (void)message;
    return 1;
}

static inline void rt_install_sink(void)
{
    rt_last_code[0] = '\0';
    kaze_set_fallback_handler(rt_trap_sink);
}

static inline void rt_forget_trap(void)
{
    rt_last_code[0] = '\0';
}

#define RT_CHECK(cond, msg) do { \
    rt_checks++; \
    if (!(cond)) { \
        printf("FAIL %s (line %d)\n", msg, __LINE__); \
        rt_failures++; \
    } \
} while (0)

static inline void rt_near(float got, float want, float tol, const char *msg)
{
    rt_checks++;
    if (!(got - want <= tol && want - got <= tol)) {
        printf("FAIL %s: got %.9g want %.9g (line %d)\n",
               msg, (double)got, (double)want, __LINE__);
        rt_failures++;
    }
}

static inline int rt_report(const char *name)
{
    if (rt_failures == 0) {
        printf("%s: %d checks passed\n", name, rt_checks);
        return 0;
    }
    printf("%s: %d of %d checks failed\n", name, rt_failures, rt_checks);
    return 1;
}

/* --- in-memory binary fixture builder ------------------------------------ */

typedef struct rt_buf_t {
    unsigned char *p;
    size_t n;
    size_t cap;
} rt_buf_t;

static inline void rt_buf_need(rt_buf_t *b, size_t extra)
{
    size_t want = b->n + extra;
    size_t next;
    unsigned char *p;

    if (want <= b->cap) {
        return;
    }
    next = b->cap == 0 ? 256 : b->cap;
    while (next < want) {
        next *= 2;
    }
    p = (unsigned char *)realloc(b->p, next);
    if (p == NULL) {
        fprintf(stderr, "fixture builder is out of memory\n");
        exit(2);
    }
    b->p = p;
    b->cap = next;
}

static inline void rt_b_u8(rt_buf_t *b, unsigned v)
{
    rt_buf_need(b, 1);
    b->p[b->n++] = (unsigned char)(v & 0xFFu);
}

static inline void rt_b_u32(rt_buf_t *b, unsigned long v)
{
    int i;
    for (i = 0; i < 4; i++) {
        rt_b_u8(b, (unsigned)(v >> (8 * i)));
    }
}

static inline void rt_b_u64(rt_buf_t *b, unsigned long long v)
{
    int i;
    for (i = 0; i < 8; i++) {
        rt_b_u8(b, (unsigned)(v >> (8 * i)));
    }
}

static inline void rt_b_bytes(rt_buf_t *b, const void *src, size_t n)
{
    rt_buf_need(b, n);
    memcpy(b->p + b->n, src, n);
    b->n += n;
}

static inline void rt_b_str(rt_buf_t *b, const char *s)
{
    size_t n = strlen(s);
    rt_b_u64(b, (unsigned long long)n);
    rt_b_bytes(b, s, n);
}

/* A GGUF metadata entry, written the way parse_gguf reads it. */
static inline void rt_kv_str(rt_buf_t *b, const char *key, const char *value)
{
    rt_b_str(b, key);
    rt_b_u32(b, 8); /* GGUF_METADATA_VALUE_TYPE_STRING */
    rt_b_str(b, value);
}

static inline void rt_kv_i64(rt_buf_t *b, const char *key, long long value)
{
    unsigned long long u = (unsigned long long)value;
    rt_b_str(b, key);
    rt_b_u32(b, 11); /* INT64 */
    rt_b_u64(b, u);
}

static inline void rt_kv_str_array(rt_buf_t *b, const char *key,
                            const char *const *items, size_t count)
{
    size_t i;
    rt_b_str(b, key);
    rt_b_u32(b, 9); /* ARRAY */
    rt_b_u32(b, 8); /* of STRING */
    rt_b_u64(b, (unsigned long long)count);
    for (i = 0; i < count; i++) {
        rt_b_str(b, items[i]);
    }
}

static inline void rt_kv_i32_array(rt_buf_t *b, const char *key,
                            const int *items, size_t count)
{
    size_t i;
    rt_b_str(b, key);
    rt_b_u32(b, 9); /* ARRAY */
    rt_b_u32(b, 5); /* of INT32 */
    rt_b_u64(b, (unsigned long long)count);
    for (i = 0; i < count; i++) {
        rt_b_u32(b, (unsigned long)(unsigned int)items[i]);
    }
}

static inline void rt_gguf_header(rt_buf_t *b, unsigned version,
                           unsigned long long n_tensors,
                           unsigned long long n_kv)
{
    rt_b_bytes(b, "GGUF", 4);
    rt_b_u32(b, version);
    rt_b_u64(b, n_tensors);
    rt_b_u64(b, n_kv);
}

/* Create a scratch directory and path inside it. Returns 0 on success. */
static inline int rt_scratch_dir(char *out, size_t cap)
{
    const char *tmp = getenv("TMPDIR");
    int n;

    if (tmp == NULL || tmp[0] == '\0') {
        tmp = "/tmp";
    }
    n = snprintf(out, cap, "%s/kaze-rt-XXXXXX", tmp);
    if (n < 0 || (size_t)n >= cap) {
        return -1;
    }
    return mkdtemp(out) == NULL ? -1 : 0;
}

static inline int rt_write_file(const char *dir, const char *name,
                         const void *data, size_t n, char *path, size_t cap)
{
    FILE *f;
    int w = snprintf(path, cap, "%s/%s", dir, name);

    if (w < 0 || (size_t)w >= cap) {
        return -1;
    }
    f = fopen(path, "wb");
    if (f == NULL) {
        return -1;
    }
    if (n > 0 && fwrite(data, 1, n, f) != n) {
        (void)fclose(f);
        return -1;
    }
    return fclose(f) == 0 ? 0 : -1;
}

static inline void rt_buf_clear(rt_buf_t *b)
{
    b->n = 0;
}

static inline void rt_buf_free(rt_buf_t *b)
{
    free(b->p);
    b->p = NULL;
    b->n = 0;
    b->cap = 0;
}

#endif /* KAZE_RT_COMMON_H */
