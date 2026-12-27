/* kaze_bc_verify.h — static, ahead-of-time Kaze bytecode verifier (Plan 30).
 *
 * Every .kazebc module is checked before opcode 0 executes: container and
 * table bounds, opcode/operand legality, instruction-boundary jumps, CFG stack
 * depth and try balance, termination, and capability manifest/grant checks.
 * The checker is pure C99, makes no OS calls and does no dynamic allocation.
 *
 *   kz_vm_verify()         uses a bounded static workspace under KAZE_NO_HEAP
 *                            (KZ_VERIFY_STATIC_BYTES, 1 MiB by default; define
 *                            your own value for smaller embedded targets)
 *   kz_vm_verify_arena()   uses caller-provided arena workspace (the VM passes
 *                            its own arena from kz_vm_create and rewinds it)
 *
 * Returns 1 when the module is valid, 0 otherwise. On failure out_diag (when
 * non-NULL) carries the code, the item index (KZ_VERIFY_NO_ITEM for
 * module-level errors), the word offset inside the item's code stream
 * (byte offset for module-level errors), the source line when known, the
 * offending opcode (has_opcode is 1 only when it names the offending
 * instruction) and a deterministic message.
 */
#ifndef KAZE_BC_VERIFY_H
#define KAZE_BC_VERIFY_H

#include <stddef.h>
#include <stdint.h>

#include "kaze_rt.h"

#ifdef __cplusplus
extern "C" {
#endif

#define KZ_VERIFY_NO_ITEM 0xFFFFFFFFu

#ifndef KZ_VERIFY_STATIC_BYTES
#define KZ_VERIFY_STATIC_BYTES (1u << 20)
#endif

typedef struct kz_verify_diag {
    char code[48];       /* e.g. "E_KAZE_BADCODE", "E_KAZE_CAP_DENIED" */
    uint32_t item_index; /* routine index in module */
    uint32_t offset;     /* word offset in item code, or byte offset in module */
    uint8_t opcode;      /* offending opcode when has_opcode is non-zero */
    uint8_t has_opcode;  /* 1 when opcode names the offending instruction */
    char message[256];   /* deterministic human/agent-readable explanation */
    uint32_t line;       /* source line when known, else 0 */
} kz_verify_diag_t;

int kz_vm_verify(const uint8_t *bc, size_t bc_len,
                  const char *const *granted_caps, size_t n_granted_caps,
                  kz_verify_diag_t *out_diag);

int kz_vm_verify_arena(const uint8_t *bc, size_t bc_len,
                        const char *const *granted_caps, size_t n_granted_caps,
                        kz_verify_diag_t *out_diag, kaze_arena_t *arena);

#ifdef __cplusplus
}
#endif

#endif /* KAZE_BC_VERIFY_H */
