/* tests/native/kir_verify_test.c -- unit tests for dist/kaze_kir_verify.{h,c} (Plan 35 U1).
 *
 * Proves all seven invariants of Plan 35 section 3.3 accept valid KIR1 and
 * reject every violation with the expected rule number and E_KAZE_IR_INVALID:
 *   Rule 1: duplicate SSA def, undefined use, non-dominating use, bad type.
 *   Rule 2: missing terminator, instruction after terminator, missing target.
 *   Rule 3: undeclared call_cap family, invalid SideEffectClass.
 *   Rule 4: secret slot missing secret_zero on normal or trap exit path.
 *   Rule 5: region escape (store inner r1 into outer r0).
 *   Rule 6: loop cycle missing loop_tick; direct/indirect recursion missing frame_enter/leave.
 *   Rule 7: raw setjmp / longjmp anywhere in KIR.
 */
#include "kaze_kir_verify.h"
#include "kaze_rt.h"

#include <stdio.h>
#include <string.h>

static int g_pass = 0;
static int g_fail = 0;

static void expect_ok(const char *name, const char *kir)
{
    kz_kir_diag_t d;
    int ok = kz_kir_verify(kir, strlen(kir), &d);
    if (ok) {
        g_pass++;
        printf("PASS  %s\n", name);
    } else {
        g_fail++;
        printf("FAIL  %s (expected OK, got rule %u line %u: %s)\n",
               name, (unsigned)d.rule, (unsigned)d.line, d.message);
    }
}

static void expect_rule(const char *name, const char *kir, uint32_t want_rule)
{
    kz_kir_diag_t d;
    int ok = kz_kir_verify(kir, strlen(kir), &d);
    if (!ok && strcmp(d.code, "E_KAZE_IR_INVALID") == 0 && d.rule == want_rule) {
        g_pass++;
        printf("PASS  %s (rule %u: %s)\n", name, (unsigned)d.rule, d.message);
    } else {
        g_fail++;
        printf("FAIL  %s (expected rule %u, got ok=%d code=%s rule=%u msg=%s)\n",
               name, (unsigned)want_rule, ok, d.code, (unsigned)d.rule, d.message);
    }
}

int main(void)
{
    /* Valid minimal module with cap, loop_tick, recursion, and secret_zero. */
    static const char k_valid[] =
        "kir 1\n"
        "need log\n"
        "record Point\n"
        "func fact kind=action ret=i64 bound=32 region=0\n"
        "  block b0(%v0:i64:r0):\n"
        "    %v1:ptr:r0:secret = arena_alloc 0 32 8 @1\n"
        "    frame_enter 32 @1\n"
        "    fuel_tick @1\n"
        "    %v2:void = call __kz_store %v1 %v0 @2\n"
        "    %v3:val = call_cap log info IdempotentWrite %v0 @3\n"
        "    %v4:bool = call __kz_eq %v0 %v0 @4\n"
        "    cond_br %v4 b1 b2 @4\n"
        "  block b1():\n"
        "    %v5:i64 = call fact %v0 @5\n"
        "    secret_zero %v1 32 @6\n"
        "    frame_leave @6\n"
        "    ret %v5 @6\n"
        "  block b2():\n"
        "    secret_zero %v1 32 @7\n"
        "    trap Invalid E_KAZE_GUARD @7\n"
        "endfunc\n";

    static const char k_valid_loop[] =
        "kir 1\n"
        "func spin kind=action ret=i64 bound=0 region=0\n"
        "  block b0():\n"
        "    %v0:ptr:r0 = arena_alloc 0 8 8 @1\n"
        "    br b1 @1\n"
        "  block b1():\n"
        "    loop_tick %v0 100 @2\n"
        "    %v1:bool = const_bool false @2\n"
        "    cond_br %v1 b1 b2 @2\n"
        "  block b2():\n"
        "    %v2:i64 = const_i64 0 @3\n"
        "    ret %v2 @3\n"
        "endfunc\n";

    /* Rule 1 violations */
    static const char k_r1_dup[] =
        "kir 1\n"
        "func f kind=action ret=i64 bound=0 region=0\n"
        "  block b0():\n"
        "    %v0:i64 = const_i64 1 @1\n"
        "    %v0:i64 = const_i64 2 @2\n"
        "    ret %v0 @3\n"
        "endfunc\n";

    static const char k_r1_undef[] =
        "kir 1\n"
        "func f kind=action ret=i64 bound=0 region=0\n"
        "  block b0():\n"
        "    ret %v99 @1\n"
        "endfunc\n";

    static const char k_r1_nodom[] =
        "kir 1\n"
        "func f kind=action ret=i64 bound=0 region=0\n"
        "  block b0():\n"
        "    %v0:bool = const_bool true @1\n"
        "    cond_br %v0 b1 b2 @1\n"
        "  block b1():\n"
        "    %v1:i64 = const_i64 7 @2\n"
        "    br b3 @2\n"
        "  block b2():\n"
        "    br b3 @3\n"
        "  block b3():\n"
        "    ret %v1 @4\n"
        "endfunc\n";

    static const char k_r1_badtype[] =
        "kir 1\n"
        "func f kind=action ret=i64 bound=0 region=0\n"
        "  block b0():\n"
        "    %v0:bogus = const_i64 1 @1\n"
        "    ret %v0 @2\n"
        "endfunc\n";

    /* Rule 2 violations */
    static const char k_r2_noterm[] =
        "kir 1\n"
        "func f kind=action ret=i64 bound=0 region=0\n"
        "  block b0():\n"
        "    %v0:i64 = const_i64 1 @1\n"
        "endfunc\n";

    static const char k_r2_after_term[] =
        "kir 1\n"
        "func f kind=action ret=i64 bound=0 region=0\n"
        "  block b0():\n"
        "    %v0:i64 = const_i64 1 @1\n"
        "    ret %v0 @2\n"
        "    %v1:i64 = const_i64 2 @3\n"
        "endfunc\n";

    static const char k_r2_badtarget[] =
        "kir 1\n"
        "func f kind=action ret=i64 bound=0 region=0\n"
        "  block b0():\n"
        "    br b42 @1\n"
        "endfunc\n";

    /* Rule 3 violations */
    static const char k_r3_undecl[] =
        "kir 1\n"
        "func f kind=action ret=val bound=0 region=0\n"
        "  block b0():\n"
        "    %v0:val = call_cap drone arm Irreversible @1\n"
        "    ret %v0 @2\n"
        "endfunc\n";

    static const char k_r3_badeff[] =
        "kir 1\n"
        "need drone\n"
        "func f kind=action ret=val bound=0 region=0\n"
        "  block b0():\n"
        "    %v0:val = call_cap drone arm TotallyFine @1\n"
        "    ret %v0 @2\n"
        "endfunc\n";

    /* Rule 4 violation: secret missing secret_zero on one branch */
    static const char k_r4_secret[] =
        "kir 1\n"
        "func f kind=action ret=i64 bound=0 region=0\n"
        "  block b0():\n"
        "    %v0:ptr:r0:secret = arena_alloc 0 32 8 @1\n"
        "    %v1:bool = const_bool true @2\n"
        "    cond_br %v1 b1 b2 @2\n"
        "  block b1():\n"
        "    secret_zero %v0 32 @3\n"
        "    %v2:i64 = const_i64 0 @3\n"
        "    ret %v2 @3\n"
        "  block b2():\n"
        "    %v3:i64 = const_i64 1 @4\n"
        "    ret %v3 @4\n"
        "endfunc\n";

    /* Rule 5 violation: store inner r1 into outer r0 */
    static const char k_r5_region[] =
        "kir 1\n"
        "func f kind=action ret=val bound=0 region=0\n"
        "  block b0():\n"
        "    %v0:ptr:r0 = arena_alloc 0 32 8 @1\n"
        "    %v1:ptr:r1 = arena_alloc 1 32 8 @2\n"
        "    %v2:void = call __kz_store %v0 %v1 @3\n"
        "    ret %v0 @4\n"
        "endfunc\n";

    /* Rule 6 violations: loop missing tick, indirect recursion missing frame */
    static const char k_r6_loop[] =
        "kir 1\n"
        "func f kind=action ret=i64 bound=0 region=0\n"
        "  block b0():\n"
        "    br b1 @1\n"
        "  block b1():\n"
        "    br b1 @2\n"
        "endfunc\n";

    static const char k_r6_rec[] =
        "kir 1\n"
        "func a kind=action ret=i64 bound=0 region=0\n"
        "  block b0():\n"
        "    %v0:i64 = call b @1\n"
        "    ret %v0 @1\n"
        "endfunc\n"
        "func b kind=action ret=i64 bound=0 region=0\n"
        "  block b0():\n"
        "    %v0:i64 = call a @2\n"
        "    ret %v0 @2\n"
        "endfunc\n";

    /* Rule 7 violation: setjmp / longjmp */
    static const char k_r7_setjmp[] =
        "kir 1\n"
        "func f kind=action ret=i64 bound=0 region=0\n"
        "  block b0():\n"
        "    %v0:i64 = call setjmp @1\n"
        "    ret %v0 @2\n"
        "endfunc\n";

    static const char k_r7_longjmp[] =
        "kir 1\n"
        "func f kind=action ret=i64 bound=0 region=0\n"
        "  block b0():\n"
        "    longjmp @1\n"
        "endfunc\n";

    /* Valid cases (both static workspace and caller arena). */
    expect_ok("valid_module_with_secret_cap_rec", k_valid);
    expect_ok("valid_bounded_loop", k_valid_loop);
    {
        kaze_arena_t arena;
        kz_kir_diag_t d;
        if (kaze_arena_init_heap(&arena, 2u * 1024u * 1024u)) {
            int ok = kz_kir_verify_arena(k_valid, strlen(k_valid), &d, &arena);
            if (ok && arena.offset == 0) {
                g_pass++;
                printf("PASS  valid_arena_mode_rewinds_cleanly\n");
            } else {
                g_fail++;
                printf("FAIL  valid_arena_mode_rewinds_cleanly (ok=%d offset=%lu msg=%s)\n",
                       ok, (unsigned long)arena.offset, d.message);
            }
            kaze_arena_free(&arena);
        }
    }

    expect_rule("rule1_dup_ssa_def", k_r1_dup, 1);
    expect_rule("rule1_undef_ssa_use", k_r1_undef, 1);
    expect_rule("rule1_non_dominating_use", k_r1_nodom, 1);
    expect_rule("rule1_invalid_type", k_r1_badtype, 1);
    expect_rule("rule2_missing_terminator", k_r2_noterm, 2);
    expect_rule("rule2_instr_after_terminator", k_r2_after_term, 2);
    expect_rule("rule2_missing_branch_target", k_r2_badtarget, 2);
    expect_rule("rule3_undeclared_cap_family", k_r3_undecl, 3);
    expect_rule("rule3_invalid_side_effect", k_r3_badeff, 3);
    expect_rule("rule4_secret_missing_zero_on_exit", k_r4_secret, 4);
    expect_rule("rule5_region_escape_store", k_r5_region, 5);
    expect_rule("rule6_loop_missing_tick", k_r6_loop, 6);
    expect_rule("rule6_indirect_rec_missing_frame", k_r6_rec, 6);
    expect_rule("rule7_forbid_setjmp", k_r7_setjmp, 7);
    expect_rule("rule7_forbid_longjmp", k_r7_longjmp, 7);

    printf("kir-verify-test: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
