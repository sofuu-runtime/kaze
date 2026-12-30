/* kaze_kir_ext.h — optional hosted extension bridge for Plan 35 KIR runtime.
 *
 * Connects KIR programs directly to the existing tested C libraries in dist/
 * (kaze_fs.c, kaze_bitfield.c, kaze_ioq.c) without duplicating a single line
 * of implementation or bloating bare-metal/wasm builds of kaze_kir_rt.c.
 */
#ifndef KAZE_KIR_EXT_H
#define KAZE_KIR_EXT_H

#ifdef __cplusplus
extern "C" {
#endif

/* Register all hosted std/bin, std/bit, and std/ioq builtins on kaze_kir_rt. */
void kz_kir_ext_register(void);

#ifdef __cplusplus
}
#endif

#endif /* KAZE_KIR_EXT_H */
