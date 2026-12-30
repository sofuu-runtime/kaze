/* kaze_kir_ml.h — optional hosted ML/tensor/GGUF bridge for Plan 35 KIR runtime. */
#ifndef KAZE_KIR_ML_H
#define KAZE_KIR_ML_H

#ifdef __cplusplus
extern "C" {
#endif

/* Register ML/tensor/llama builtins on top of any already-registered
 * extension dispatcher (chains cleanly with kz_kir_ext_register()). */
void kz_kir_ml_register(void);

#ifdef __cplusplus
}
#endif

#endif /* KAZE_KIR_ML_H */
