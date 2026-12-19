/* kaze_bitfield.h — generic uint64_t bitplane buffers and AND+POPCNT kernels.
 *
 * Plan 24 (`docs/kaze-plan/24-BINARY-IO-MMAP-AND-BITPLANE-KERNEL.md`), workstream
 * 2. This unit is domain-agnostic: it knows rows, columns of bits, a padded
 * stride, and 64-bit words. It knows nothing about any model, container or
 * application name. It is the hardware layer behind `std/bit`.
 *
 * Design contract:
 *   - A bitplane is `rows` rows of `cols_bits` bits. Each row occupies
 *     `stride_u64` words; the padding words and the bits after `cols_bits` in
 *     the last word are always zero, so a whole-row popcount needs no mask.
 *   - `kaze_bp_set` / `kaze_bp_load` maintain that invariant. A caller that
 *     writes words directly (a mapped container) must call
 *     `kaze_bp_mask_tail` once after the load.
 *   - Out-of-range reads answer 0 and out-of-range writes are refused; there
 *     is no undefined behaviour and no trap.
 *   - The SIMD, the compiler builtin and the C99 SWAR paths are bit-exact by
 *     construction: all three count the same `a & b` bits, only the loop shape
 *     differs. That is what makes the arm64 == x86_64 == CI parity gate real.
 *
 * The structure may own its words (`owns_words != 0`) or view memory owned by
 * someone else (a `std/bin` buffer or an mmap). Freeing a view never frees the
 * viewed memory.
 */
#ifndef KAZE_BITFIELD_H
#define KAZE_BITFIELD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* NVMe, the OS page size and the container format all agree on this. */
#define KAZE_BITFIELD_BLOCK_BYTES 4096

typedef struct kaze_bitplane {
    int64_t rows;        /* logical rows                                        */
    int64_t cols_bits;   /* logical bits per row                                */
    int64_t stride_u64;  /* words per row, including SIMD/4 KiB padding          */
    uint64_t *words;     /* rows * stride_u64 words                              */
    int owns_words;      /* 1 when this handle allocated `words`                 */
    int words_aligned;   /* 1 when `words` came from the 4 KiB allocator        */
    /* 1 when `words` is a read-only view (an mmap opened PROT_READ). Tail
     * masking and every mutator refuse rather than fault the process. */
    int readonly;
} kaze_bitplane_t;

/* Allocate a zeroed plane with a stride padded for 256-bit loads and, when the
 * plane is large enough, for 4 KiB block alignment. NULL on failure. */
kaze_bitplane_t *kaze_bp_new(int64_t rows, int64_t cols_bits);

/* View caller-owned words. `stride_u64` may be wider than the logical width.
 * The view does not own the memory. `kaze_bp_mask_tail` is applied. */
kaze_bitplane_t *kaze_bp_wrap(int64_t rows, int64_t cols_bits, int64_t stride_u64,
                              uint64_t *words);

/* View read-only caller-owned words (for example a `bin_mmap` page). The view
 * never masks the tail and every mutator is refused, so a mapped PROT_READ
 * buffer cannot be written by accident. Tail bits must already be zero in the
 * mapped image; the container writes them that way. */
kaze_bitplane_t *kaze_bp_wrap_ro(int64_t rows, int64_t cols_bits,
                                 int64_t stride_u64, uint64_t *words);

/* Release the plane; a view leaves `words` untouched. Safe on NULL. */
void kaze_bp_free(kaze_bitplane_t *bp);

/* Zero every logical bit (padding is already zero; this keeps it so). */
void kaze_bp_clear(kaze_bitplane_t *bp);

/* Zero the bits at and after `cols_bits` in the last word of every row. Call
 * once after mapping or reading a plane whose tail bytes came from a file. */
void kaze_bp_mask_tail(kaze_bitplane_t *bp);

/* Geometry. `kaze_bp_row_bytes` is the padded bytes per row, which is the
 * value a container stores: it is always a multiple of 8. */
int64_t kaze_bp_stride_u64(const kaze_bitplane_t *bp);
int64_t kaze_bp_row_bytes(const kaze_bitplane_t *bp);
int64_t kaze_bp_total_bytes(const kaze_bitplane_t *bp);

/* Element access. Set refuses out-of-range coordinates; get answers 0. */
bool kaze_bp_set(kaze_bitplane_t *bp, int64_t row, int64_t col, int bit);
int kaze_bp_get(const kaze_bitplane_t *bp, int64_t row, int64_t col);

/* Popcount of one row. */
int64_t kaze_bp_popcount_row(const kaze_bitplane_t *bp, int64_t row);

/* Popcount of `row & mask`, where `mask` is one row of `mask_stride` words.
 * This is the primitive a masked E/I split needs: one weight plane, two masks. */
int64_t kaze_bp_popcount_masked(const kaze_bitplane_t *bp, int64_t row,
                                const uint64_t *mask, int64_t mask_stride);

/* `popcount(row & pos) - popcount(row & neg)` in one pass. */
int64_t kaze_bp_popcount_diff(const kaze_bitplane_t *bp, int64_t row,
                              const uint64_t *pos, const uint64_t *neg,
                              int64_t mask_stride);

/* Batch kernels over an explicit candidate set. `mask` is one row of weights
 * (row 0); `plane` supplies one row per id. `out` has `n` entries and is
 * written in order, so the caller can compare backends element by element. */
void kaze_bitplane_popcnt_dot(const kaze_bitplane_t *mask,
                              const kaze_bitplane_t *plane,
                              const int32_t *row_ids, int32_t n,
                              uint32_t *out);
/* `fired` is one row (row 0); `pos`/`neg` supply one row per id. */
void kaze_bitplane_popcnt_diff(const kaze_bitplane_t *fired,
                               const kaze_bitplane_t *pos,
                               const kaze_bitplane_t *neg,
                               const int32_t *row_ids, int32_t n,
                               int64_t *out);

/* Raw word kernels, used directly by the emitted Kaze runtime. The SWAR form
 * is always available so the parity gate can compare it with the native path
 * in the same process; define KAZE_BP_FORCE_SWAR to compile the whole unit on
 * the portable path. */
int64_t kaze_popcount64(uint64_t x);
int64_t kaze_popcount64_swar(uint64_t x);
int64_t kaze_popcount_and(const uint64_t *a, const uint64_t *b, int64_t nwords);
int64_t kaze_popcount_diff_words(const uint64_t *a, const uint64_t *pos,
                                 const uint64_t *neg, int64_t nwords);

/* Padded byte image size for a geometry, or -1 when it overflows. */
int64_t kaze_bp_bytes_for(int64_t rows, int64_t cols_bits);

/* Serialize/deserialize the padded byte image. `len` must be at least
 * kaze_bp_total_bytes; a short buffer is a refused, not a partial copy. */
bool kaze_bp_store(const kaze_bitplane_t *bp, uint8_t *dst, size_t len);
bool kaze_bp_load(kaze_bitplane_t *bp, const uint8_t *src, size_t len);

/* A stable, human message for the last failure in this unit. */
const char *kaze_bitfield_error(void);

/* ---- opaque numeric handles -------------------------------------------- *
 *
 * The emitted Kaze program carries an integer, never a pointer. The table is
 * process-wide and fixed-size; a stale or double-freed handle answers NULL /
 * false instead of touching freed memory.
 */
#define KAZE_BP_MAX_HANDLES 4096

int kaze_bp_handle_new(kaze_bitplane_t *bp);
kaze_bitplane_t *kaze_bp_handle_get(int handle);
bool kaze_bp_handle_free(int handle);
int64_t kaze_bp_handle_count(void);

#ifdef __cplusplus
}
#endif

#endif /* KAZE_BITFIELD_H */
