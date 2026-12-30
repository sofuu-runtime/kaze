/* kaze_kir_bc.h — KAZEBC2 (format 6) binary encoder, verifier & VM (Plan 35 U4).
 *
 * Serializes verified KIR1 (or numeric `kirbc 6` text from
 * compiler/kir_to_bc.kaze) into a compact binary `KAZEBC2\0` format-6 module,
 * verifies every opcode (0..40) and target statically, and executes directly
 * on the SAME shared dist/kaze_kir_rt.c + dist/kaze_rt.c runtime as C99 & QBE.
 *
 * Legacy KAZEBC1 (format 5, opcodes 0..71) in dist/kaze_vm.c stays frozen and
 * untouched during the migration window.
 */
#ifndef KAZE_KIR_BC_H
#define KAZE_KIR_BC_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define KAZE_BC2_VERSION 6u
#define KAZE_BC2_MAGIC   "KAZEBC2"

/* Encode KIR1 text into a newly malloc'd binary KAZEBC2 module.
 * Returns 1 on success (caller frees *out_buf), 0 on error. */
int kz_bc2_encode_kir(const char *kir, size_t kir_len,
                      uint8_t **out_buf, size_t *out_len,
                      char *err, size_t err_cap);

/* Execute a binary KAZEBC2 (format 6) module on dist/kaze_kir_rt.c.
 * Verifies header, version, bounds, and opcodes (0..40) before opcode 0 runs.
 * Writes main()'s exit code into *out_rc. Returns 1 on success, 0 on error. */
int kz_bc2_run(const uint8_t *buf, size_t len, uint64_t fuel_limit,
               int *out_rc, char *err, size_t err_cap);

/* Same as kz_bc2_run, forwarding argv (argc/argv[0]=prog) for 12-factor
 * entry parameter binding (`--arg name=val`, `AGENT_<NAME>`, positionals). */
int kz_bc2_run_args(const uint8_t *buf, size_t len, uint64_t fuel_limit,
                    int argc, char **argv,
                    int *out_rc, char *err, size_t err_cap);

#ifdef __cplusplus
}
#endif

#endif /* KAZE_KIR_BC_H */
