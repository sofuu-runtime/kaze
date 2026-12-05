/* kaze_image.h -- Plan 19.10 self-contained image decoders.
 *
 * Zero external libraries: baseline PNG (zlib/DEFLATE + scanline filters),
 * baseline JPEG, and MNIST/CIFAR IDX.  Decoding is format-detected from the
 * bytes, and every failure leaves a short reason in the caller's buffer.
 */
#ifndef KAZE_IMAGE_H
#define KAZE_IMAGE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "kaze_tensor.h"

typedef enum kaze_image_format_t {
    KAZE_IMAGE_UNKNOWN = 0,
    KAZE_IMAGE_PNG = 1,
    KAZE_IMAGE_JPEG = 2,
    KAZE_IMAGE_IDX = 3
} kaze_image_format_t;

/* Decoded pixels are 8-bit and tightly packed, row-major.  Grayscale images
 * report channels == 1; RGB/RGBA images report 3 with alpha dropped. */
typedef struct kaze_image_t {
    int32_t width;
    int32_t height;
    int32_t channels;
    uint8_t *pixels;
} kaze_image_t;

/* fmt == KAZE_IMAGE_UNKNOWN asks the decoder to detect PNG/JPEG/IDX from the
 * leading bytes.  Returns false and fills err on a malformed image. */
bool kaze_image_decode_memory(const uint8_t *data, size_t len,
                              kaze_image_format_t fmt, kaze_image_t *out,
                              char *err, size_t errlen);
bool kaze_image_decode_file(const char *path, kaze_image_format_t fmt,
                            kaze_image_t *out, char *err, size_t errlen);

/* IDX: one file holds count images.  count returns -1 when the header is
 * malformed; decode_index selects one 0-based image. */
int64_t kaze_image_idx_count(const uint8_t *data, size_t len);
bool kaze_image_decode_idx_index(const uint8_t *data, size_t len,
                                 int64_t index, kaze_image_t *out,
                                 char *err, size_t errlen);

void kaze_image_free(kaze_image_t *img);

/* .png/.jpg/.jpeg/.idx or KAZE_IMAGE_UNKNOWN. */
kaze_image_format_t kaze_image_format_of_path(const char *path);

/* Deterministic rank-4 [B,C,H,W] float transforms.  Resize/crop/hflip/jitter
 * never touch the input and allocate their output from arena.  Random choices
 * are derived from seed and the batch index, so two runs with the same seed
 * produce identical tensors. */
kaze_tensor_t *kaze_image_resize_bilinear(kaze_arena_t *arena,
                                          const kaze_tensor_t *x,
                                          int32_t out_h, int32_t out_w);
kaze_tensor_t *kaze_image_normalize(kaze_arena_t *arena,
                                    const kaze_tensor_t *x,
                                    const kaze_tensor_t *mean,
                                    const kaze_tensor_t *std);
kaze_tensor_t *kaze_image_random_crop(kaze_arena_t *arena,
                                      const kaze_tensor_t *x,
                                      int32_t out_h, int32_t out_w,
                                      int32_t pad, uint64_t seed);
kaze_tensor_t *kaze_image_random_hflip(kaze_arena_t *arena,
                                       const kaze_tensor_t *x,
                                       float prob, uint64_t seed);
kaze_tensor_t *kaze_image_color_jitter(kaze_arena_t *arena,
                                       const kaze_tensor_t *x,
                                       float strength, uint64_t seed);

#endif /* KAZE_IMAGE_H */
