/* kaze_data.h -- Plan 19: KzValue bridge for the streaming dataset and
 * SafeTensors modules. Included at the end of the tensor preamble, after
 * kz_num / kz_bool / kz_tensor_wrap / kz_text_cstr exist.
 *
 * A dataset handle travels in a KzValue number exactly like a tensor handle.
 * Batches are produced directly as dense F32 tensors in the step arena, so a
 * dataset never becomes a boxed Kaze list.
 */
#ifndef KAZE_DATA_H
#define KAZE_DATA_H

#include "kaze_dataset.h"
#include "kaze_safetensors.h"

KZ_MAYBE_UNUSED static inline KzValue kz_ds_wrap(kaze_dataset_t *d)
{
    union { kaze_dataset_t *p; size_t u; } c;
    c.p = d;
    return kz_num((kaze_float_t)c.u);
}

KZ_MAYBE_UNUSED static inline kaze_dataset_t *kz_ds_unwrap(KzValue v)
{
    union { kaze_dataset_t *p; size_t u; } c;
    c.u = (size_t)((v.kind == KZ_VAL_NUM) ? v.as.number : 0.0);
    return c.p;
}

/* ---- open ---------------------------------------------------------------- */

KZ_MAYBE_UNUSED static KzValue kz_dataset_csv(KzValue path, KzValue batch,
                                              KzValue features, KzValue label)
{
    return kz_ds_wrap(dataset_csv_open(kz_text_cstr(path), (int32_t)kz_f32(batch),
                                       (int32_t)kz_f32(features), (int32_t)kz_f32(label)));
}

KZ_MAYBE_UNUSED static KzValue kz_dataset_tokens(KzValue path, KzValue batch,
                                                 KzValue seq, KzValue width)
{
    return kz_ds_wrap(dataset_tokens_open_width(kz_text_cstr(path), (int32_t)kz_f32(batch),
                                                (int32_t)kz_f32(seq), (int32_t)kz_f32(width)));
}

KZ_MAYBE_UNUSED static KzValue kz_dataset_jsonl(KzValue path, KzValue batch)
{
    return kz_ds_wrap(dataset_jsonl_open(kz_text_cstr(path), (int32_t)kz_f32(batch)));
}

/* Text-to-token batches: the named JSON field of every record is tokenised with
 * the GGUF vocabulary and packed into [batch, seq] x/y windows, so a
 * fine-tuning step streams tokens without ever building a Kaze string list. */
KZ_MAYBE_UNUSED static KzValue kz_dataset_jsonl_tokens(KzValue path, KzValue gguf,
                                                       KzValue batch, KzValue seq,
                                                       KzValue field)
{
    return kz_ds_wrap(dataset_jsonl_tokens_open(
        kz_text_cstr(path), kz_text_cstr(gguf), (int32_t)kz_f32(batch),
        (int32_t)kz_f32(seq), kz_text_cstr(field)));
}

KZ_MAYBE_UNUSED static KzValue kz_dataset_images(KzValue path, KzValue batch,
                                                 KzValue c, KzValue h, KzValue w)
{
    return kz_ds_wrap(dataset_images_open(kz_text_cstr(path), (int32_t)kz_f32(batch),
                                          (int32_t)kz_f32(c), (int32_t)kz_f32(h),
                                          (int32_t)kz_f32(w)));
}

/* ---- iteration ----------------------------------------------------------- */

KZ_MAYBE_UNUSED static KzValue kz_dataset_next(KzValue d)
{
    kaze_dataset_t *ds = kz_ds_unwrap(d);
    if (ds == NULL) {
        return kz_bool(false);
    }
    return kz_bool(dataset_next_batch(ds));
}

KZ_MAYBE_UNUSED static KzValue kz_dataset_x(KzValue d)
{
    kaze_dataset_t *ds = kz_ds_unwrap(d);
    if (ds == NULL) {
        return kz_nil();
    }
    return kz_tensor_wrap(dataset_batch_x(ds));
}

KZ_MAYBE_UNUSED static KzValue kz_dataset_y(KzValue d)
{
    kaze_dataset_t *ds = kz_ds_unwrap(d);
    if (ds == NULL) {
        return kz_nil();
    }
    return kz_tensor_wrap(dataset_batch_y(ds));
}

KZ_MAYBE_UNUSED static KzValue kz_dataset_reset(KzValue d, KzValue seed)
{
    kaze_dataset_t *ds = kz_ds_unwrap(d);
    if (ds == NULL) {
        return kz_bool(false);
    }
    return kz_bool(dataset_reset(ds, (uint64_t)kz_f32(seed)));
}

KZ_MAYBE_UNUSED static KzValue kz_dataset_rows(KzValue d)
{
    kaze_dataset_t *ds = kz_ds_unwrap(d);
    return kz_num(ds == NULL ? 0.0 : (kaze_float_t)dataset_batch_rows(ds));
}

KZ_MAYBE_UNUSED static KzValue kz_dataset_seen(KzValue d)
{
    kaze_dataset_t *ds = kz_ds_unwrap(d);
    return kz_num(ds == NULL ? 0.0 : (kaze_float_t)dataset_records_seen(ds));
}

KZ_MAYBE_UNUSED static KzValue kz_dataset_records(KzValue d)
{
    kaze_dataset_t *ds = kz_ds_unwrap(d);
    return kz_num(ds == NULL ? 0.0 : (kaze_float_t)dataset_num_records(ds));
}

KZ_MAYBE_UNUSED static KzValue kz_dataset_label_width(KzValue d)
{
    kaze_dataset_t *ds = kz_ds_unwrap(d);
    return kz_num(ds == NULL ? 0.0 : (kaze_float_t)dataset_label_width(ds));
}

KZ_MAYBE_UNUSED static KzValue kz_dataset_features(KzValue d)
{
    kaze_dataset_t *ds = kz_ds_unwrap(d);
    return kz_num(ds == NULL ? 0.0 : (kaze_float_t)dataset_feature_cols(ds));
}

KZ_MAYBE_UNUSED static KzValue kz_dataset_close(KzValue d)
{
    kaze_dataset_t *ds = kz_ds_unwrap(d);
    if (ds != NULL) {
        dataset_close(ds);
    }
    return kz_num(0.0);
}

KZ_MAYBE_UNUSED static KzValue kz_dataset_error(KzValue d)
{
    const char *e = dataset_error(kz_ds_unwrap(d));
    return kz_str(e == NULL ? "" : e);
}

KZ_MAYBE_UNUSED static KzValue kz_dataset_line(KzValue d)
{
    const char *l = dataset_line(kz_ds_unwrap(d));
    return kz_str(l == NULL ? "" : l);
}

/* ---- SafeTensors --------------------------------------------------------- */

#define KZ_SAVE_MAX_TENSORS 32

KZ_MAYBE_UNUSED static KzValue kz_save_safetensors(KzValue path, KzValue names,
                                                   KzValue tensors, KzValue metadata)
{
    const char *cnames[KZ_SAVE_MAX_TENSORS];
    const kaze_tensor_t *ctensors[KZ_SAVE_MAX_TENSORS];
    size_t i, n;

    if (names.kind != KZ_VAL_LIST || tensors.kind != KZ_VAL_LIST ||
        names.as.list == NULL || tensors.as.list == NULL) {
        return kz_bool(false);
    }
    n = names.as.list->len;
    if (n == 0 || n > KZ_SAVE_MAX_TENSORS || tensors.as.list->len != n) {
        return kz_bool(false);
    }
    for (i = 0; i < n; i++) {
        cnames[i] = kz_text_cstr(names.as.list->items[i]);
        ctensors[i] = kz_tensor_unwrap(tensors.as.list->items[i]);
        if (cnames[i] == NULL || ctensors[i] == NULL) {
            return kz_bool(false);
        }
    }
    return kz_bool(save_safetensors(kz_text_cstr(path), cnames, ctensors, n,
                                    kz_text_cstr(metadata)));
}

KZ_MAYBE_UNUSED static KzValue kz_load_safetensors(KzValue path, KzValue name)
{
    return kz_tensor_wrap(load_safetensors(kz_param_scratch(), kz_text_cstr(path),
                                           kz_text_cstr(name)));
}

KZ_MAYBE_UNUSED static KzValue kz_safetensors_error(void)
{
    const char *e = safetensors_last_error();
    return kz_str(e == NULL ? "" : e);
}

#endif /* KAZE_DATA_H */
