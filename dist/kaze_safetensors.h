/* kaze_safetensors.h — SafeTensors writer and arena-copy reader (Plan 19).
 *
 * The on-disk format is the one Hugging Face ships: an 8-byte little-endian
 * header length, a JSON header padded with spaces so it ends on an 8-byte
 * boundary, then raw little-endian tensor bytes. Files written here load in
 * Python's safetensors package and in kaze_safetensors_open (dist/kaze_gguf.c)
 * without a translation step.
 *
 * Why a second reader when kaze_gguf.c already mmaps SafeTensors: training and
 * evaluation want the values *in an arena* next to the rest of the step's
 * tensors, and they want conversion of the 16-bit dtypes. This module writes
 * atomically (path.tmp + rename), so a crashed checkpoint never replaces a good
 * one, and copies loaded tensors into the caller's arena, so a checkpoint can be
 * closed before the tensor is used.
 *
 * Failure policy matches the dataset readers: no traps, no aborts. Every call
 * returns false/NULL and leaves a message in safetensors_last_error().
 *
 * Format support: F32 is the workhorse on both sides. F16 and BF16 are written
 * byte-for-byte and converted to F32 on load; F64 files are read and narrowed to
 * F32. Any other dtype (integers, BOOL, quant blocks) is rejected with a message
 * rather than silently misinterpreted.
 */
#ifndef KAZE_SAFETENSORS_H
#define KAZE_SAFETENSORS_H

#include "kaze_tensor.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Write count tensors as one SafeTensors file. names[i] must be unique and
 * non-empty, and tensors[i] must be dense and contiguous with rank <= 8.
 * metadata_json is embedded verbatim as the "__metadata__" object (pass NULL for
 * none). It must be a JSON object whose values are strings, which is what the
 * Python loader returns. The file is written to "<path>.tmp" and renamed into
 * place only after every byte has been flushed. */
bool save_safetensors(const char *path, const char *const *names,
                      const kaze_tensor_t *const *tensors, size_t count,
                      const char *metadata_json);

/* Single-tensor convenience wrapper around save_safetensors. */
bool save_safetensors_tensor(const char *path, const char *name,
                             const kaze_tensor_t *tensor,
                             const char *metadata_json);

/* Read the tensor called name into arena memory (header, name copy and data).
 * The result is dense F32; F16/BF16/F64 payloads are converted. Returns NULL
 * when the file, the header or the name is missing, or the arena is full. */
kaze_tensor_t *load_safetensors(kaze_arena_t *arena, const char *path,
                                const char *name);

/* Round-trip helper: write tensor to path, load it back into arena, compare the
 * dtype, rank, shape and every value bit-for-bit (each F16/BF16 element is
 * compared after conversion). *mismatches, when non-NULL, receives the number of
 * differing elements. The file is left on disk. */
bool safetensors_roundtrip(kaze_arena_t *arena, const char *path,
                           const char *name, const kaze_tensor_t *tensor,
                           size_t *mismatches);

/* Message for the most recent failure; an empty string when the last call
 * succeeded. One process-wide slot: this module is not thread-safe by design. */
const char *safetensors_last_error(void);

#ifdef __cplusplus
}
#endif

#endif /* KAZE_SAFETENSORS_H */
