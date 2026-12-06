/* kaze_dataset.h — streaming dataset readers for the Plan 19 training loop.
 *
 * Gate 19.3/19.4 of Plan 19 needs training data without ever holding a corpus in
 * RAM: every reader here streams its source and materialises one batch at a
 * time. Peak memory is O(batch) (plus one record of parser scratch space), not
 * O(file). The 200k-row stream in tests/phase19/test_dataset.c is the standing
 * proof: it reports peak RSS while iterating.
 *
 * Contract shared by every reader:
 *   - open returns a handle or NULL. A NULL return leaves a message in
 *     dataset_error(NULL) (the process-wide slot for failed opens).
 *   - Tensors returned by dataset_batch_x / dataset_batch_y come from one arena
 *     owned by the handle. The arena is reset at the start of every
 *     dataset_next_batch, so a batch pointer is valid only until the next call
 *     (or dataset_reset / dataset_close). Copy out what you keep.
 *   - dataset_next_batch returns true when it produced at least one row. The
 *     final batch of an epoch may be short; ask dataset_batch_rows for the
 *     count. Shapes are already trimmed to that count.
 *   - dataset_reset(handle, seed) starts a new epoch. The same seed replays the
 *     same order, a different seed gives a different one. Shuffling is a
 *     bounded window shuffle (the TensorFlow shuffle-buffer algorithm): records
 *     enter a buffer of max(4 * batch, 256) slots, an occupied slot is picked
 *     uniformly at random and refilled with the next record from the stream, so
 *     every record is emitted exactly once per epoch while memory stays
 *     O(buffer * record) rather than O(records). Token shards buffer window
 *     indices (not tokens, which are re-read by fseek) and image sets, already
 *     indexed by their directory listing, get an exact Fisher-Yates
 *     permutation.
 *   - Nothing here aborts or traps. Every failure path returns false/NULL and
 *     leaves a human message in dataset_error(handle).
 *
 * CSV rules (dataset_csv_open):
 *   - The first record is a header and is skipped. Quoted fields are supported,
 *     including commas and CR/LF inside quotes ("" is a literal quote); CRLF and
 *     LF record terminators are both accepted; blank records are ignored.
 *   - Features are the first feature_cols columns, in order. label_col >= 0
 *     selects a numeric label column (y is F32 [B, 1]); label_col < 0 means the
 *     last column holds an integer class id in [0, C) and y is a one-hot F32
 *     [B, C], with C = (highest class in the file) + 1. A middle label column is
 *     still a feature column as far as "first feature_cols columns" is
 *     concerned, so keep labels at the end or past the feature span.
 *   - A missing or unparseable field becomes NaN (empty string, NA, N/A, nan,
 *     null, "-", or any text). A missing class label is an error, because there
 *     is no sensible one-hot to emit.
 *   - Every record must have the same number of fields as the header.
 *
 * Token shard rules (dataset_tokens_open / dataset_tokens_open_width):
 *   - A shard is a raw sequence of little-endian uint16 or uint32 token ids, or a
 *     numpy .npy file of integer dtype. Width detection order:
 *       1. a .npy magic + header (dtype descr and data offset are honoured);
 *       2. an explicit width from dataset_tokens_open_width (2 or 4);
 *       3. a .u16/.i16/.u32/.i32 path suffix;
 *       4. content: if every sampled 32-bit word is < 65536 the shard is uint32,
 *          otherwise it is uint16 (a uint16 stream read as uint32 puts its second
 *          token in the high half and exceeds 65536 for any vocabulary wider
 *          than 256; pass an explicit width to override this heuristic);
 *       5. anything else is an error.
 *   - x is F32 [B, S] holding S consecutive ids from a window, y is F32 [B, S]
 *     holding the same window shifted left by one (next-token targets). The last
 *     (n_tokens - 1) % (S + 1) ids cannot fill a full window and are skipped.
 *
 * JSONL rules (dataset_jsonl_open):
 *   - One JSON record per line, consumed in file order (tokenisation stays in
 *     Kaze). batch is the number of records per dataset_next_batch call. With
 *     batch == 1 every call advances one record, so dataset_line is simply the
 *     current record; with a larger batch, dataset_line is the first record of
 *     the batch, dataset_line_at indexes the rest and dataset_line_count is the
 *     batch size. Text is NUL-terminated and valid until the next
 *     next_batch / reset / close.
 *   - dataset_batch_x / dataset_batch_y are NULL for a JSONL handle.
 *
 * JSONL-to-tokens rules (dataset_jsonl_tokens_open):
 *   - path is JSONL, gguf_path a model GGUF whose tokenizer metadata is the
 *     gpt2 byte-level BPE this dist's tokenizer reads, and field is the name of
 *     a top-level string member of each record. Records are tokenised one at a
 *     time and the ids are packed end to end into one token stream, so a
 *     training corpus is any JSONL with a text column ("text", "prompt", ...).
 *   - x is F32 [B, S] and y is F32 [B, S] with y[t] = x[t+1], exactly the
 *     windowing dataset_tokens_open uses: window k covers ids
 *     [k*(S+1), k*(S+1)+S] of the packed stream, so windows do not overlap, the
 *     last id of every window is the first target of the next one, and a
 *     trailing partial window is dropped. A window may span a record boundary:
 *     this is the packed-corpus shape fine-tuning uses, and the record text
 *     itself is never retained.
 *   - Memory is O(batch * seq) for the batch plus one record of parser and
 *     tokeniser scratch; the tokeniser's scratch arena is reset on every
 *     next_batch, so a 10 GB JSONL runs in the same footprint as a 10 kB one.
 *   - dataset_reset rewinds the file and restarts the stream. Order is file
 *     order (a text stream cannot be sought by window index), so seed is
 *     recorded but does not permute the epoch.
 *   - The open fails with a message in dataset_error(NULL) when the GGUF has no
 *     usable vocabulary, when the field is missing from a record, or when the
 *     field holds something other than a JSON string. dataset_batch_x/_y are
 *     the only batch accessors that apply; dataset_line is NULL.
 *
 * Image rules (dataset_images_open):
 *   - path is a directory of binary PPM/PGM files. P6 (RGB, channels must be 3)
 *     and P5 (grayscale, channels must be 1) are supported, 8- or 16-bit
 *     samples; files are read in sorted name order, one image at a time * one
 *     row of scratch, so RAM is O(batch * C * H * W) and never the directory.
 *   - x is F32 [B, C, H, W] normalised to [0, 1] by maxval; y is NULL.
 *
 * Platform note: the readers are ANSI C99 plus the POSIX file APIs the rest of
 * dist already targets (<dirent.h> for image directory listing, fseeko/ftello
 * for shards past 2 GiB, exactly like kaze_gguf.c's mmap ingestion).
 */
#ifndef KAZE_DATASET_H
#define KAZE_DATASET_H

#include "kaze_tensor.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Opaque handle; the batch tensors live in the handle's arena. */
typedef struct kaze_dataset_t kaze_dataset_t;

typedef enum kaze_dataset_kind_t {
    KAZE_DATASET_CSV = 0,
    KAZE_DATASET_TOKENS = 1,
    KAZE_DATASET_JSONL = 2,
    KAZE_DATASET_IMAGES = 3,
    /* JSONL text tokenised with a GGUF vocabulary and packed into token
     * windows: the streaming fine-tuning reader. */
    KAZE_DATASET_JSONL_TOKENS = 4,
    /* JSONL objects with numeric feature and label arrays: multi-target
     * classification/regression without a separate tokeniser. */
    KAZE_DATASET_JSONL_TARGETS = 5
} kaze_dataset_kind_t;

/* ---- CSV ----------------------------------------------------------------- */

kaze_dataset_t *dataset_csv_open(const char *path, int32_t batch_size,
                                 int32_t feature_cols, int32_t label_col);

/* Plan 23 raw-categorical reader. Columns are chosen by their header names in
 * any order. The label column is mapped through label_names: when that list is
 * non-empty its index is the class id and an unknown string is an open-time
 * error; when it is empty the column is parsed as a non-negative integer.
 * Feature cells are ordinary numeric CSV cells (missing values stay NaN). */
kaze_dataset_t *dataset_csv_named_open(const char *path, int32_t batch_size,
                                       const char *const *feature_cols,
                                       int32_t n_features,
                                       const char *label_col,
                                       const char *const *label_names,
                                       int32_t n_labels);

/* Apply a train-fit z-score to every feature as it is read. The handle copies
 * both arrays, so the caller may reuse them immediately. */
bool dataset_csv_set_scaler(kaze_dataset_t *d, const double *means,
                            const double *stds, int32_t n_features);

/* Numeric multi-target CSV: y is [B, label_cols], read from the consecutive
 * columns first_label_col .. first_label_col + label_cols - 1. */
kaze_dataset_t *dataset_csv_targets_open(const char *path, int32_t batch_size,
                                         int32_t feature_cols,
                                         int32_t first_label_col,
                                         int32_t label_cols);

/* ---- token shards -------------------------------------------------------- */

/* Auto-detected width; see the detection order above. */
kaze_dataset_t *dataset_tokens_open(const char *path, int32_t batch, int32_t seq);
/* Explicit raw-shard width: 2 or 4 bytes per token. width 0 means auto. */
kaze_dataset_t *dataset_tokens_open_width(const char *path, int32_t batch,
                                          int32_t seq, int32_t width);

/* ---- JSONL --------------------------------------------------------------- */

kaze_dataset_t *dataset_jsonl_open(const char *path, int32_t batch);

/* JSONL objects whose named members are arrays of numbers: x is [B, F] and y
 * is [B, L], with F and L fixed by the first record. */
kaze_dataset_t *dataset_jsonl_targets_open(const char *path, int32_t batch,
                                           const char *features_field,
                                           const char *labels_field);

/* ---- JSONL text -> token windows ---------------------------------------- */

/* Tokenise the named text field of every record with the GGUF vocabulary and
 * emit [batch, seq] x/y token windows. See the JSONL-to-tokens rules above. */
kaze_dataset_t *dataset_jsonl_tokens_open(const char *path, const char *gguf_path,
                                          int32_t batch, int32_t seq,
                                          const char *field);

/* ---- images -------------------------------------------------------------- */

kaze_dataset_t *dataset_images_open(const char *path, int32_t batch,
                                    int32_t channels, int32_t height,
                                    int32_t width);

/* ---- iteration ----------------------------------------------------------- */

/* Load the next batch into the handle arena. true when at least one row was
 * produced; false at the end of the epoch or on error (check dataset_error). */
bool dataset_next_batch(kaze_dataset_t *d);

kaze_tensor_t *dataset_batch_x(kaze_dataset_t *d);
kaze_tensor_t *dataset_batch_y(kaze_dataset_t *d);
/* A rank-1 view of the current batch's class ids.  batch_y is [B, 1] for a
 * numeric CSV label; losses such as cross-entropy document [B].  The view is a
 * header in the dataset arena, so it lives exactly as long as the batch it
 * describes and costs no tape.  A one-hot label (width > 1) is returned as-is:
 * flattening it would silently mislabel every row. */
kaze_tensor_t *dataset_batch_y_1d(kaze_dataset_t *d);
/* Rows in the current batch (0 before the first successful next_batch). */
int32_t dataset_batch_rows(const kaze_dataset_t *d);

/* Start a new epoch with a deterministic shuffle seed. */
bool dataset_reset(kaze_dataset_t *d, uint64_t seed);

/* ---- introspection ------------------------------------------------------- */

kaze_dataset_kind_t dataset_kind(const kaze_dataset_t *d);
/* Records in the epoch: CSV rows, token windows, image files; -1 for JSONL,
 * whose length is not known without consuming it. */
int64_t dataset_num_records(const kaze_dataset_t *d);
/* Records emitted since the last dataset_reset. */
int64_t dataset_records_seen(const kaze_dataset_t *d);
/* 1 for a numeric CSV label, C for one-hot, 0 when the source has no labels. */
int32_t dataset_label_width(const kaze_dataset_t *d);
/* feature_cols for CSV, 0 for the other readers. */
int32_t dataset_feature_cols(const kaze_dataset_t *d);
uint64_t dataset_seed(const kaze_dataset_t *d);

/* ---- current JSONL record ------------------------------------------------ */

/* First record of the current batch (NULL for non-JSONL handles or no batch). */
const char *dataset_line(const kaze_dataset_t *d);
/* i-th record of the current batch; NULL when out of range. */
const char *dataset_line_at(const kaze_dataset_t *d, int32_t index);
int32_t dataset_line_count(const kaze_dataset_t *d);

/* ---- one-shot raw CSV preparation --------------------------------------- */

/* Read a raw categorical CSV, resolve the named feature and target columns,
 * split it (optionally stratified by class), fit mean/pstdev on the train split
 * only, optionally normalise both splits, and atomically write a clean header
 * plus rows to train_out/test_out.
 *
 *   feature_cols/n_features  feature columns, in output order
 *   target_col               label column name
 *   label_names/n_labels     string classes; n_labels == 0 means numeric ids
 *   header_out/n_header      output header; n_header == 0 reuses the input names
 *   test_fraction            share of each class (stratified) or of all rows
 *   stratify/normalize       booleans, 1 = yes
 *   out_means/out_stds       caller arrays of n_features doubles, may be NULL
 *
 * Returns true on success. On failure dataset_prepare_error() says why. */
bool dataset_prepare_csv(const char *in_path, const char *train_out,
                         const char *test_out,
                         const char *const *feature_cols, int32_t n_features,
                         const char *target_col,
                         const char *const *label_names, int32_t n_labels,
                         const char *const *header_out, int32_t n_header,
                         double test_fraction, int32_t stratify,
                         int32_t normalize, uint64_t seed,
                         int32_t *out_train_rows, int32_t *out_test_rows,
                         int32_t *out_classes, double *out_means,
                         double *out_stds);

const char *dataset_prepare_error(void);

/* ---- lifecycle and errors ------------------------------------------------ */

void dataset_close(kaze_dataset_t *d);

/* Message for the last failure on this handle. An empty string means no error.
 * dataset_error(NULL) returns the message from the most recent failed open in
 * this process (a single slot: the readers are not thread-safe by design). */
const char *dataset_error(const kaze_dataset_t *d);

#ifdef __cplusplus
}
#endif

#endif /* KAZE_DATASET_H */
