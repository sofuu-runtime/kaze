/* test_bitfield.c -- Plan 24 bitplane parity and safety gate.
 *
 * The same source is built twice by phase24-gates.sh: once for the host (NEON
 * on arm64, POPCNT on x86_64) and once with -DKAZE_BP_FORCE_SWAR. Both print a
 * digest of every result; the gate requires the two transcripts to be
 * byte-identical. Inside one process the native kernel is also compared with
 * an independent SWAR reference, so a broken SIMD path cannot agree with
 * itself and pass.
 *
 * Every allocation is released and every geometry is bounds checked, which is
 * what lets the ASan/UBSan gate say "0 leaks, 0 UB".
 */
#include "kaze_bitfield.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_checks = 0;
static int g_failures = 0;
static unsigned long long g_digest = 1469598103934665603ULL;

static void mix(unsigned long long v)
{
    g_digest ^= v;
    g_digest *= 1099511628211ULL;
}

static void check(int ok, const char *what, long long a, long long b)
{
    g_checks++;
    if (!ok) {
        g_failures++;
        printf("FAIL %s: got %lld want %lld\n", what, a, b);
    }
}

static const int32_t g_widths[] = {
    1, 2, 3, 4, 5, 7, 8, 9, 15, 16, 17, 31, 32, 33, 63, 64, 65,
    95, 96, 97, 127, 128, 129, 191, 192, 193, 255, 256, 257,
    383, 384, 385, 511, 512, 513, 767, 768, 769, 1023, 1024, 1025,
    1535, 1536, 1537, 2047, 2048, 2049, 3071, 3072, 3073,
    4095, 4096, 4097, 6143, 6144, 6145, 8191, 8192, 8193,
    12287, 12288, 12289, 16383, 16384
};

#define WIDTH_COUNT ((int)(sizeof g_widths / sizeof g_widths[0]))

static int pattern(int row, int col)
{
    unsigned x = (unsigned)(row * 131 + col * 17 + (col >> 3));
    return (x % 7u) < 3u;
}

static unsigned long long swar_and(const uint64_t *a, const uint64_t *b, int64_t n)
{
    unsigned long long total = 0;
    int64_t i;
    for (i = 0; i < n; i++) {
        total += (unsigned long long)kaze_popcount64_swar(a[i] & b[i]);
    }
    return total;
}

static void one_width(int cols)
{
    const int rows = 3;
    kaze_bitplane_t *mask = kaze_bp_new(1, cols);
    kaze_bitplane_t *plane = kaze_bp_new(rows, cols);
    kaze_bitplane_t *pos = kaze_bp_new(rows, cols);
    kaze_bitplane_t *neg = kaze_bp_new(rows, cols);
    kaze_bitplane_t *loaded = kaze_bp_new(rows, cols);
    int r, c;
    int64_t used = (cols + 63) / 64;
    int32_t ids[3] = { 0, 1, 2 };
    uint32_t dots[3];
    int64_t diffs[3];

    if (mask == NULL || plane == NULL || pos == NULL || neg == NULL ||
        loaded == NULL) {
        printf("FAIL allocation at width %d\n", cols);
        g_failures++;
        kaze_bp_free(mask);
        kaze_bp_free(plane);
        kaze_bp_free(pos);
        kaze_bp_free(neg);
        kaze_bp_free(loaded);
        return;
    }

    for (c = 0; c < cols; c++) {
        kaze_bp_set(mask, 0, c, pattern(0, c));
    }
    for (r = 0; r < rows; r++) {
        for (c = 0; c < cols; c++) {
            kaze_bp_set(plane, r, c, pattern(r + 1, c));
            kaze_bp_set(pos, r, c, pattern(r + 4, c));
            kaze_bp_set(neg, r, c, pattern(r + 7, c));
        }
    }

    for (r = 0; r < rows; r++) {
        uint64_t native = (uint64_t)kaze_popcount_and(
            plane->words + (size_t)r * (size_t)plane->stride_u64,
            mask->words, used);
        uint64_t ref = swar_and(
            plane->words + (size_t)r * (size_t)plane->stride_u64,
            mask->words, used);
        uint64_t scalar = (uint64_t)kaze_bp_popcount_masked(
            plane, r, mask->words, mask->stride_u64);
        uint64_t posref = swar_and(
            plane->words + (size_t)r * (size_t)plane->stride_u64,
            pos->words + (size_t)r * (size_t)pos->stride_u64, used);
        uint64_t negref = swar_and(
            plane->words + (size_t)r * (size_t)plane->stride_u64,
            neg->words + (size_t)r * (size_t)neg->stride_u64, used);
        int64_t diff = kaze_bp_popcount_diff(
            plane, r, pos->words + (size_t)r * (size_t)pos->stride_u64,
            neg->words + (size_t)r * (size_t)neg->stride_u64,
            pos->stride_u64);
        check((int)(native == ref), "native AND+POPCNT == SWAR", (long long)native, (long long)ref);
        check((int)(scalar == ref), "masked kernel == SWAR", (long long)scalar, (long long)ref);
        check((int)(diff == (int64_t)posref - (int64_t)negref),
              "difference kernel == SWAR", (long long)diff,
              (long long)((int64_t)posref - (int64_t)negref));
        mix(native);
        mix(scalar);
        mix((unsigned long long)diff);
    }

    kaze_bitplane_popcnt_dot(mask, plane, ids, 3, dots);
    kaze_bitplane_popcnt_diff(mask, pos, neg, ids, 3, diffs);
    for (r = 0; r < rows; r++) {
        uint64_t ref = swar_and(
            plane->words + (size_t)r * (size_t)plane->stride_u64,
            mask->words, used);
        uint64_t posref = swar_and(
            mask->words, pos->words + (size_t)r * (size_t)pos->stride_u64, used);
        uint64_t negref = swar_and(
            mask->words, neg->words + (size_t)r * (size_t)neg->stride_u64, used);
        check((int)(dots[r] == ref), "batch dot == SWAR", (long long)dots[r], (long long)ref);
        check(diffs[r] == (int64_t)posref - (int64_t)negref,
              "batch diff == SWAR", (long long)diffs[r],
              (long long)((int64_t)posref - (int64_t)negref));
        mix(dots[r]);
        mix((unsigned long long)diffs[r]);
    }

    /* Serialization is a memcpy of the padded image. */
    {
        size_t bytes = (size_t)kaze_bp_total_bytes(plane);
        uint8_t *img = (uint8_t *)malloc(bytes == 0u ? 1u : bytes);
        check(img != NULL, "serialization allocation", bytes, 0);
        if (img != NULL) {
            check(kaze_bp_store(plane, img, bytes) == true, "store", 1, 1);
            check(kaze_bp_load(loaded, img, bytes) == true, "load", 1, 1);
            for (r = 0; r < rows; r++) {
                for (c = 0; c < cols; c++) {
                    if (kaze_bp_get(plane, r, c) != kaze_bp_get(loaded, r, c)) {
                        check(0, "serialization bit", c, r);
                        r = rows;
                        break;
                    }
                }
            }
            check(kaze_bp_store(plane, img, bytes - 1) == false,
                  "short store is refused", 1, 0);
            free(img);
        }
    }

    /* Out-of-range access is defined and answers 0/false. */
    check(kaze_bp_get(plane, -1, 0) == 0, "get row -1", 0, 0);
    check(kaze_bp_get(plane, 0, -1) == 0, "get col -1", 0, 0);
    check(kaze_bp_get(plane, rows, 0) == 0, "get row end", 0, 0);
    check(kaze_bp_get(plane, 0, cols) == 0, "get col end", 0, 0);
    check(kaze_bp_set(plane, -1, 0, 1) == false, "set row -1", 1, 0);
    check(kaze_bp_set(plane, 0, cols, 1) == false, "set col end", 1, 0);

    kaze_bp_free(mask);
    kaze_bp_free(plane);
    kaze_bp_free(pos);
    kaze_bp_free(neg);
    kaze_bp_free(loaded);
}

int main(void)
{
    int i;
    unsigned long long x = 0x9e3779b97f4a7c15ULL;

    for (i = 0; i < 200000; i++) {
        x ^= x >> 12;
        x ^= x << 25;
        x ^= x >> 27;
        check(kaze_popcount64(x) == kaze_popcount64_swar(x),
              "word popcount == SWAR", (long long)kaze_popcount64(x),
              (long long)kaze_popcount64_swar(x));
        mix((unsigned long long)kaze_popcount64(x));
    }

    for (i = 0; i < WIDTH_COUNT; i++) {
        one_width(g_widths[i]);
    }

    {
        int h = kaze_bp_handle_new(kaze_bp_new(2, 64));
        check(h > 0, "handle registration", h, 1);
        check(kaze_bp_handle_get(h) != NULL, "handle resolves", 1, 1);
        check(kaze_bp_handle_count() == 1, "handle count", (long long)kaze_bp_handle_count(), 1);
        check(kaze_bp_handle_free(h) == true, "handle free", 1, 1);
        check(kaze_bp_handle_free(h) == false, "double free refused", 1, 0);
        check(kaze_bp_handle_count() == 0, "handle count after free", (long long)kaze_bp_handle_count(), 0);
    }

    printf("bitfield: checks=%d failures=%d digest=%016llx\n",
           g_checks, g_failures, g_digest);
    return g_failures != 0;
}
