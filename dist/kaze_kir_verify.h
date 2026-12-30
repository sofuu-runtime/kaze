/* kaze_kir_verify.h — standalone zero-heap post-optimization KIR verifier (Plan 35 U1).
 *
 * Parses canonical KIR1 text produced by compiler/kir.kaze (or any optimizer)
 * and enforces all seven invariants of Plan 35 section 3.3 BEFORE any target
 * encoder (QBE, C99, KazeBC v6) runs:
 *
 *   1. Single-definition SSA, dominator-checked uses, valid KIR types.
 *   2. Every basic block terminates cleanly (br, cond_br, switch, ret, trap);
 *      every branch target names an existing block; no dead tail after term.
 *   3. Every call_cap names a module-declared `need` family and a valid
 *      kaze-boundary-v1 SideEffectClass.
 *   4. Every secret-flagged slot executes secret_zero on ALL ret/trap exits.
 *   5. Every region_id satisfies r_src <= r_dst on stores (__kz_store).
 *   6. Every recursive call-graph cycle executes frame_enter/frame_leave;
 *      every CFG loop cycle executes loop_tick.
 *   7. Zero raw setjmp/longjmp primitives anywhere in KIR.
 *
 * Pure ANSI C99, zero OS calls, zero malloc/free. Works under -DKAZE_NO_HEAP
 * using a bounded static workspace (or caller-provided kaze_arena_t).
 */
#ifndef KAZE_KIR_VERIFY_H
#define KAZE_KIR_VERIFY_H

#include <stddef.h>
#include <stdint.h>

#include "kaze_rt.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct kz_kir_diag {
    char code[48];       /* e.g. "E_KAZE_IR_INVALID" */
    uint32_t line;       /* 1-based line in the KIR1 text, or 0 */
    uint32_t rule;       /* 1..7 for Plan 35 §3.3 rule, or 0 for parse error */
    char func[64];       /* offending function name if known */
    char message[256];   /* deterministic explanation */
} kz_kir_diag_t;

/* Verify KIR1 text using caller-owned arena (rewound on exit) or bounded
 * static workspace when arena is NULL. Returns 1 on valid KIR, 0 otherwise. */
int kz_kir_verify(const char *kir, size_t len, kz_kir_diag_t *out_diag);
int kz_kir_verify_arena(const char *kir, size_t len,
                        kz_kir_diag_t *out_diag, kaze_arena_t *arena);

#ifdef __cplusplus
}
#endif

#endif /* KAZE_KIR_VERIFY_H */
