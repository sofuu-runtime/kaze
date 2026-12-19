/* kaze_bitfield.c — see kaze_bitfield.h for the contract. C99, no traps. */
#include "kaze_bitfield.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__aarch64__) && defined(__ARM_NEON) && !defined(KAZE_BP_FORCE_SWAR)
#include <arm_neon.h>
#define KZ_BP_NEON 1
#else
#define KZ_BP_NEON 0
#endif

#define KZ_BP_ERROR_CAP 256

static char g_bp_error[KZ_BP_ERROR_CAP];

static void bp_clear_error(void)
{
    g_bp_error[0] = '\0';
}

static void bp_error(const char *msg)
{
    (void)snprintf(g_bp_error, sizeof g_bp_error, "%s", msg);
}

const char *kaze_bitfield_error(void)
{
    return g_bp_error;
}

/* ---- word kernels ------------------------------------------------------- */

/* Portable SWAR popcount: no table, no builtin, deterministic on every target. */
int64_t kaze_popcount64_swar(uint64_t x)
{
    x = x - ((x >> 1) & UINT64_C(0x5555555555555555));
    x = (x & UINT64_C(0x3333333333333333)) +
        ((x >> 2) & UINT64_C(0x3333333333333333));
    x = (x + (x >> 4)) & UINT64_C(0x0F0F0F0F0F0F0F0F);
    return (int64_t)((x * UINT64_C(0x0101010101010101)) >> 56);
}

int64_t kaze_popcount64(uint64_t x)
{
#if defined(KAZE_BP_FORCE_SWAR)
    return kaze_popcount64_swar(x);
#elif defined(__GNUC__) || defined(__clang__)
    return (int64_t)__builtin_popcountll(x);
#else
    return kaze_popcount64_swar(x);
#endif
}

#if KZ_BP_NEON
/* 16 bytes per iteration. The u16 accumulator can hold 8191 words of 8 bits
 * before it saturates, so it is folded into the scalar result every 2048
 * words; that keeps the kernel correct for any width, not only zone rows. */
static int64_t bp_and_neon(const uint64_t *a, const uint64_t *b, int64_t n)
{
    uint16x8_t acc = vdupq_n_u16(0);
    int64_t total = 0;
    int64_t i = 0;
    int64_t since_fold = 0;

    for (; i + 2 <= n; i += 2) {
        uint8x16_t va = vld1q_u8((const uint8_t *)(a + i));
        uint8x16_t vb = vld1q_u8((const uint8_t *)(b + i));
        uint8x16_t bits = vcntq_u8(vandq_u8(va, vb));
        acc = vpadalq_u8(acc, bits);
        since_fold += 2;
        if (since_fold >= 2048) {
            total += (int64_t)vaddvq_u16(acc);
            acc = vdupq_n_u16(0);
            since_fold = 0;
        }
    }
    total += (int64_t)vaddvq_u16(acc);
    for (; i < n; ++i) {
        total += kaze_popcount64(a[i] & b[i]);
    }
    return total;
}

static void bp_diff_neon(const uint64_t *a, const uint64_t *p, const uint64_t *n,
                         int64_t words, int64_t *out_pos, int64_t *out_neg)
{
    uint16x8_t accp = vdupq_n_u16(0);
    uint16x8_t accn = vdupq_n_u16(0);
    int64_t pos = 0;
    int64_t neg = 0;
    int64_t i = 0;
    int64_t since_fold = 0;

    for (; i + 2 <= words; i += 2) {
        uint8x16_t v = vld1q_u8((const uint8_t *)(a + i));
        uint8x16_t vp = vld1q_u8((const uint8_t *)(p + i));
        uint8x16_t vn = vld1q_u8((const uint8_t *)(n + i));
        accp = vpadalq_u8(accp, vcntq_u8(vandq_u8(v, vp)));
        accn = vpadalq_u8(accn, vcntq_u8(vandq_u8(v, vn)));
        since_fold += 2;
        if (since_fold >= 2048) {
            pos += (int64_t)vaddvq_u16(accp);
            neg += (int64_t)vaddvq_u16(accn);
            accp = vdupq_n_u16(0);
            accn = vdupq_n_u16(0);
            since_fold = 0;
        }
    }
    pos += (int64_t)vaddvq_u16(accp);
    neg += (int64_t)vaddvq_u16(accn);
    for (; i < words; ++i) {
        pos += kaze_popcount64(a[i] & p[i]);
        neg += kaze_popcount64(a[i] & n[i]);
    }
    *out_pos = pos;
    *out_neg = neg;
}
#endif /* KZ_BP_NEON */

int64_t kaze_popcount_and(const uint64_t *a, const uint64_t *b, int64_t nwords)
{
    if (nwords <= 0) {
        return 0;
    }
#if KZ_BP_NEON
    return bp_and_neon(a, b, nwords);
#else
    int64_t total = 0;
    int64_t i = 0;
    /* Four independent accumulators let the compiler schedule POPCNT back to
     * back on x86_64; the result is identical to the one-at-a-time form. */
    for (; i + 4 <= nwords; i += 4) {
        total += kaze_popcount64(a[i] & b[i]);
        total += kaze_popcount64(a[i + 1] & b[i + 1]);
        total += kaze_popcount64(a[i + 2] & b[i + 2]);
        total += kaze_popcount64(a[i + 3] & b[i + 3]);
    }
    for (; i < nwords; ++i) {
        total += kaze_popcount64(a[i] & b[i]);
    }
    return total;
#endif
}

int64_t kaze_popcount_diff_words(const uint64_t *a, const uint64_t *pos,
                                 const uint64_t *neg, int64_t nwords)
{
    if (nwords <= 0) {
        return 0;
    }
#if KZ_BP_NEON
    {
        int64_t ptotal = 0;
        int64_t ntotal = 0;
        bp_diff_neon(a, pos, neg, nwords, &ptotal, &ntotal);
        return ptotal - ntotal;
    }
#else
    int64_t ptotal = 0;
    int64_t ntotal = 0;
    int64_t i = 0;
    for (; i + 4 <= nwords; i += 4) {
        ptotal += kaze_popcount64(a[i] & pos[i]);
        ntotal += kaze_popcount64(a[i] & neg[i]);
        ptotal += kaze_popcount64(a[i + 1] & pos[i + 1]);
        ntotal += kaze_popcount64(a[i + 1] & neg[i + 1]);
        ptotal += kaze_popcount64(a[i + 2] & pos[i + 2]);
        ntotal += kaze_popcount64(a[i + 2] & neg[i + 2]);
        ptotal += kaze_popcount64(a[i + 3] & pos[i + 3]);
        ntotal += kaze_popcount64(a[i + 3] & neg[i + 3]);
    }
    for (; i < nwords; ++i) {
        ptotal += kaze_popcount64(a[i] & pos[i]);
        ntotal += kaze_popcount64(a[i] & neg[i]);
    }
    return ptotal - ntotal;
#endif
}

/* ---- geometry ----------------------------------------------------------- */

/* One row is padded to 32 bytes (four words): that is the widest single load
 * the kernels issue and it keeps every row 16-byte aligned for NEON. */
static int64_t bp_stride_for(int64_t cols_bits)
{
    int64_t words;

    if (cols_bits <= 0) {
        return 0;
    }
    words = (cols_bits + 63) / 64;
    words = (words + 3) & ~(int64_t)3;
    return words;
}

int64_t kaze_bp_stride_u64(const kaze_bitplane_t *bp)
{
    return bp != NULL ? bp->stride_u64 : 0;
}

int64_t kaze_bp_row_bytes(const kaze_bitplane_t *bp)
{
    return bp != NULL ? bp->stride_u64 * 8 : 0;
}

int64_t kaze_bp_total_bytes(const kaze_bitplane_t *bp)
{
    return bp != NULL ? bp->rows * bp->stride_u64 * 8 : 0;
}

int64_t kaze_bp_bytes_for(int64_t rows, int64_t cols_bits)
{
    int64_t stride;

    if (rows <= 0 || cols_bits <= 0) {
        return -1;
    }
    stride = bp_stride_for(cols_bits);
    if (stride <= 0 || rows > (INT64_MAX / (stride * 8))) {
        return -1;
    }
    return rows * stride * 8;
}

static uint64_t *bp_alloc_words(int64_t words, int *used_aligned)
{
    size_t bytes;
    void *p = NULL;

    *used_aligned = 0;
    if (words <= 0) {
        return NULL;
    }
    bytes = (size_t)words * sizeof(uint64_t);

    /* A container row block that is already 4 KiB-sized gets 4 KiB alignment,
     * which is what O_DIRECT and mmap-backed streaming want. Small zones stay
     * on the ordinary heap: rounding a 128-byte row up to 4 KiB would waste
     * 32x the memory the format exists to save. */
    if (bytes >= KAZE_BITFIELD_BLOCK_BYTES) {
        size_t rounded = ((bytes + KAZE_BITFIELD_BLOCK_BYTES - 1u) /
                          KAZE_BITFIELD_BLOCK_BYTES) *
                         KAZE_BITFIELD_BLOCK_BYTES;
#if defined(_WIN32)
        p = _aligned_malloc(rounded, KAZE_BITFIELD_BLOCK_BYTES);
#else
        if (posix_memalign(&p, KAZE_BITFIELD_BLOCK_BYTES, rounded) != 0) {
            p = NULL;
        }
#endif
        if (p != NULL) {
            memset(p, 0, rounded);
            *used_aligned = 1;
            return (uint64_t *)p;
        }
    }
    p = calloc((size_t)words, sizeof(uint64_t));
    return (uint64_t *)p;
}

static void bp_release_words(uint64_t *words, int aligned)
{
    if (words == NULL) {
        return;
    }
#if defined(_WIN32)
    if (aligned) {
        _aligned_free(words);
        return;
    }
#endif
    (void)aligned;
    free(words);
}

kaze_bitplane_t *kaze_bp_new(int64_t rows, int64_t cols_bits)
{
    kaze_bitplane_t *bp;
    int64_t stride;
    int aligned = 0;

    bp_clear_error();
    if (rows <= 0 || cols_bits <= 0) {
        bp_error("bitplane: rows and cols_bits must be positive");
        return NULL;
    }
    stride = bp_stride_for(cols_bits);
    if (stride <= 0 || rows > (INT64_MAX / stride)) {
        bp_error("bitplane: geometry overflows");
        return NULL;
    }
    bp = (kaze_bitplane_t *)calloc(1, sizeof *bp);
    if (bp == NULL) {
        bp_error("bitplane: cannot allocate the header");
        return NULL;
    }
    bp->rows = rows;
    bp->cols_bits = cols_bits;
    bp->stride_u64 = stride;
    bp->words = bp_alloc_words(rows * stride, &aligned);
    if (bp->words == NULL) {
        free(bp);
        bp_error("bitplane: cannot allocate the words");
        return NULL;
    }
    bp->owns_words = 1;
    bp->words_aligned = aligned;
    return bp;
}

kaze_bitplane_t *kaze_bp_wrap(int64_t rows, int64_t cols_bits, int64_t stride_u64,
                              uint64_t *words)
{
    kaze_bitplane_t *bp = kaze_bp_wrap_ro(rows, cols_bits, stride_u64, words);
    if (bp == NULL) {
        return NULL;
    }
    bp->readonly = 0;
    kaze_bp_mask_tail(bp);
    return bp;
}

kaze_bitplane_t *kaze_bp_wrap_ro(int64_t rows, int64_t cols_bits,
                                 int64_t stride_u64, uint64_t *words)
{
    kaze_bitplane_t *bp;
    int64_t minimum;

    bp_clear_error();
    if (rows <= 0 || cols_bits <= 0 || words == NULL) {
        bp_error("bitplane: wrap needs rows, cols_bits and words");
        return NULL;
    }
    minimum = bp_stride_for(cols_bits);
    if (stride_u64 < minimum) {
        bp_error("bitplane: stride is narrower than the logical width");
        return NULL;
    }
    bp = (kaze_bitplane_t *)calloc(1, sizeof *bp);
    if (bp == NULL) {
        bp_error("bitplane: cannot allocate the header");
        return NULL;
    }
    bp->rows = rows;
    bp->cols_bits = cols_bits;
    bp->stride_u64 = stride_u64;
    bp->words = words;
    bp->owns_words = 0;
    bp->readonly = 1;
    return bp;
}

void kaze_bp_free(kaze_bitplane_t *bp)
{
    if (bp == NULL) {
        return;
    }
    if (bp->owns_words) {
        bp_release_words(bp->words, bp->words_aligned);
    }
    free(bp);
}

void kaze_bp_clear(kaze_bitplane_t *bp)
{
    if (bp == NULL || bp->words == NULL || bp->readonly) {
        return;
    }
    memset(bp->words, 0, (size_t)(bp->rows * bp->stride_u64 * 8));
}

void kaze_bp_mask_tail(kaze_bitplane_t *bp)
{
    int64_t tail;
    int64_t r;

    if (bp == NULL || bp->words == NULL || bp->readonly) {
        return;
    }
    tail = bp->cols_bits & 63;
    if (tail == 0) {
        return;
    }
    {
        uint64_t keep = (UINT64_C(1) << tail) - 1u;
        int64_t last_word = (bp->cols_bits - 1) / 64;
        for (r = 0; r < bp->rows; ++r) {
            bp->words[r * bp->stride_u64 + last_word] &= keep;
        }
    }
}

/* ---- element access ----------------------------------------------------- */

bool kaze_bp_set(kaze_bitplane_t *bp, int64_t row, int64_t col, int bit)
{
    int64_t word;
    uint64_t mask;

    if (bp == NULL || bp->words == NULL) {
        bp_error("bitplane: unset handle");
        return false;
    }
    if (bp->readonly) {
        bp_error("bitplane: handle is a read-only view");
        return false;
    }
    if (row < 0 || row >= bp->rows || col < 0 || col >= bp->cols_bits) {
        bp_error("bitplane: coordinate out of range");
        return false;
    }
    word = col >> 6;
    mask = UINT64_C(1) << (col & 63);
    if (bit) {
        bp->words[row * bp->stride_u64 + word] |= mask;
    } else {
        bp->words[row * bp->stride_u64 + word] &= ~mask;
    }
    return true;
}

int kaze_bp_get(const kaze_bitplane_t *bp, int64_t row, int64_t col)
{
    if (bp == NULL || bp->words == NULL) {
        return 0;
    }
    if (row < 0 || row >= bp->rows || col < 0 || col >= bp->cols_bits) {
        return 0;
    }
    return (int)((bp->words[row * bp->stride_u64 + (col >> 6)] >>
                  (col & 63)) & 1u);
}

int64_t kaze_bp_popcount_row(const kaze_bitplane_t *bp, int64_t row)
{
    int64_t used_words;

    if (bp == NULL || bp->words == NULL || row < 0 || row >= bp->rows) {
        return 0;
    }
    used_words = (bp->cols_bits + 63) / 64;
    return kaze_popcount_and(bp->words + row * bp->stride_u64,
                             bp->words + row * bp->stride_u64, used_words);
}

int64_t kaze_bp_popcount_masked(const kaze_bitplane_t *bp, int64_t row,
                                const uint64_t *mask, int64_t mask_stride)
{
    int64_t used_words;

    if (bp == NULL || bp->words == NULL || mask == NULL || row < 0 ||
        row >= bp->rows || mask_stride <= 0) {
        return 0;
    }
    used_words = (bp->cols_bits + 63) / 64;
    if (mask_stride < used_words) {
        return 0;
    }
    return kaze_popcount_and(bp->words + row * bp->stride_u64, mask, used_words);
}

int64_t kaze_bp_popcount_diff(const kaze_bitplane_t *bp, int64_t row,
                              const uint64_t *pos, const uint64_t *neg,
                              int64_t mask_stride)
{
    int64_t used_words;

    if (bp == NULL || bp->words == NULL || pos == NULL || neg == NULL ||
        row < 0 || row >= bp->rows || mask_stride <= 0) {
        return 0;
    }
    used_words = (bp->cols_bits + 63) / 64;
    if (mask_stride < used_words) {
        return 0;
    }
    return kaze_popcount_diff_words(bp->words + row * bp->stride_u64, pos, neg,
                                    used_words);
}

/* ---- serialization ------------------------------------------------------ */

bool kaze_bp_store(const kaze_bitplane_t *bp, uint8_t *dst, size_t len)
{
    size_t need;

    bp_clear_error();
    if (bp == NULL || bp->words == NULL || dst == NULL) {
        bp_error("bitplane: store needs a plane and a destination");
        return false;
    }
    need = (size_t)kaze_bp_total_bytes(bp);
    if (len < need) {
        bp_error("bitplane: destination is shorter than the plane");
        return false;
    }
    memcpy(dst, bp->words, need);
    return true;
}

bool kaze_bp_load(kaze_bitplane_t *bp, const uint8_t *src, size_t len)
{
    size_t need;

    bp_clear_error();
    if (bp == NULL || bp->words == NULL || src == NULL) {
        bp_error("bitplane: load needs a plane and a source");
        return false;
    }
    if (bp->readonly) {
        bp_error("bitplane: cannot load into a read-only view");
        return false;
    }
    need = (size_t)kaze_bp_total_bytes(bp);
    if (len < need) {
        bp_error("bitplane: source is shorter than the plane");
        return false;
    }
    memcpy(bp->words, src, need);
    kaze_bp_mask_tail(bp);
    return true;
}

/* ---- opaque numeric handles -------------------------------------------- */

static kaze_bitplane_t *g_bp_handles[KAZE_BP_MAX_HANDLES];
static int64_t g_bp_handle_live = 0;

int kaze_bp_handle_new(kaze_bitplane_t *bp)
{
    int i;

    if (bp == NULL) {
        bp_error("bitplane: cannot register a NULL plane");
        return 0;
    }
    for (i = 1; i < KAZE_BP_MAX_HANDLES; ++i) {
        if (g_bp_handles[i] == NULL) {
            g_bp_handles[i] = bp;
            g_bp_handle_live += 1;
            return i;
        }
    }
    bp_error("bitplane: the handle table is full");
    return 0;
}

kaze_bitplane_t *kaze_bp_handle_get(int handle)
{
    if (handle <= 0 || handle >= KAZE_BP_MAX_HANDLES ||
        g_bp_handles[handle] == NULL) {
        bp_error("bitplane: handle is not live");
        return NULL;
    }
    return g_bp_handles[handle];
}

bool kaze_bp_handle_free(int handle)
{
    if (handle <= 0 || handle >= KAZE_BP_MAX_HANDLES ||
        g_bp_handles[handle] == NULL) {
        bp_error("bitplane: handle is not live");
        return false;
    }
    kaze_bp_free(g_bp_handles[handle]);
    g_bp_handles[handle] = NULL;
    g_bp_handle_live -= 1;
    return true;
}

int64_t kaze_bp_handle_count(void)
{
    return g_bp_handle_live;
}

/* ---- batch kernels over explicit row ids --------------------------------- */

void kaze_bitplane_popcnt_dot(const kaze_bitplane_t *mask,
                              const kaze_bitplane_t *plane,
                              const int32_t *row_ids, int32_t n,
                              uint32_t *out)
{
    int32_t i;
    int64_t stride;
    int64_t used;

    if (out == NULL || n <= 0) {
        return;
    }
    if (mask == NULL || plane == NULL || row_ids == NULL || mask->words == NULL ||
        plane->words == NULL) {
        for (i = 0; i < n; ++i) out[i] = 0u;
        return;
    }
    stride = mask->stride_u64 < plane->stride_u64 ? mask->stride_u64
                                                  : plane->stride_u64;
    used = mask->cols_bits < plane->cols_bits ? mask->cols_bits
                                              : plane->cols_bits;
    used = (used + 63) / 64;
    if (stride > used) stride = used;
    for (i = 0; i < n; ++i) {
        int64_t r = row_ids[i];
        if (r < 0 || r >= plane->rows) {
            out[i] = 0u;
            continue;
        }
        out[i] = (uint32_t)kaze_popcount_and(
            plane->words + (size_t)r * (size_t)plane->stride_u64,
            mask->words, stride);
    }
}

void kaze_bitplane_popcnt_diff(const kaze_bitplane_t *fired,
                               const kaze_bitplane_t *pos,
                               const kaze_bitplane_t *neg,
                               const int32_t *row_ids, int32_t n,
                               int64_t *out)
{
    int32_t i;
    int64_t used;

    if (out == NULL || n <= 0) {
        return;
    }
    if (fired == NULL || pos == NULL || neg == NULL || row_ids == NULL ||
        fired->words == NULL || pos->words == NULL || neg->words == NULL) {
        for (i = 0; i < n; ++i) out[i] = 0;
        return;
    }
    /* The row offset uses each plane's own stride; only the number of words
     * actually compared is shared. Reducing the offset stride to `used` would
     * read row 0's padding as row 1. */
    used = fired->cols_bits;
    if (pos->cols_bits < used) used = pos->cols_bits;
    if (neg->cols_bits < used) used = neg->cols_bits;
    used = (used + 63) / 64;
    if (fired->stride_u64 < used) used = fired->stride_u64;
    if (pos->stride_u64 < used) used = pos->stride_u64;
    if (neg->stride_u64 < used) used = neg->stride_u64;
    for (i = 0; i < n; ++i) {
        int64_t r = row_ids[i];
        if (r < 0 || r >= pos->rows || r >= neg->rows) {
            out[i] = 0;
            continue;
        }
        out[i] = kaze_popcount_diff_words(
            fired->words, pos->words + (size_t)r * (size_t)pos->stride_u64,
            neg->words + (size_t)r * (size_t)neg->stride_u64, used);
    }
}
