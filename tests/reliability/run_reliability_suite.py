#!/usr/bin/env python3
"""Plan 33 Extreme Reliability Verification Suite (R1–R5).

Exercises every exit gate end-to-end against bin/kaze, dist/kaze_kir_rt.c,
dist/kaze_kir_verify.c, and dist/kaze_rt.c (ASan/UBSan + debug poison):
  R1: Exact i64 vs f64, (1<<60)|1 != (1<<60), checked overflow (INT64_MAX+1,
      INT64_MIN/-1, INT64_MIN%-1), wrap/sat, shift range 0..63, NaN/Inf traps,
      --edition=2027 mixing refusal, kaze migrate hints, Python differential oracle
  R2: Option<T> / Result<T, Fault> tagged sums (Plan 31 7-outcome taxonomy),
      exhaustive check under --edition=2027 (E_KAZE_NON_EXHAUSTIVE), zero setjmp
  R3: Lexical arena region escape (E_KAZE_REGION_ESCAPE), clone_into promotion,
      debug-build rewind 0xDD poisoning under ASan/UBSan
  R4: Vacuous contract refusal (E_KAZE_VACUOUS_CONTRACT), unit boundary checks
  R5: Post-opt KIR verifier rejects 6 synthetic injected bugs (ASan/UBSan)
"""
import os
import re
import subprocess
import sys
import tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
KAZE = os.path.join(ROOT, "bin", "kaze")
PASS = 0
FAIL = 0


def ok(name, cond, detail=""):
    global PASS, FAIL
    if cond:
        PASS += 1
        print(f"PASS  {name}")
    else:
        FAIL += 1
        print(f"FAIL  {name}: {detail}")


def run(args, cwd=None, env=None, timeout=30):
    e = os.environ.copy()
    if env:
        e.update(env)
    return subprocess.run(args, cwd=cwd, env=e, text=True, capture_output=True, timeout=timeout)


def write(td, name, content):
    p = os.path.join(td, name)
    os.makedirs(os.path.dirname(p), exist_ok=True)
    with open(p, "w") as f:
        f.write(content)
    return p


def main():
    with tempfile.TemporaryDirectory() as td:
        # ── R1: Exact i64 vs f64, overflow, shift, finite, edition 2027 ────
        p_r1 = write(td, "r1_bits.kaze", """action main() -> num:
    let base = i64_shl(1, 60)
    let modv = i64_or(base, 1)
    if modv == base:
        return 1
    if i64_and(modv, 1) != 1:
        return 2
    let hi = i64_max()
    if add_wrap(hi, 1) != i64_min():
        return 3
    if add_sat(hi, 10) != hi:
        return 4
    let lo = i64_min()
    if sub_sat(lo, 10) != lo:
        return 5
    if mul_sat(hi, 2) != hi:
        return 6
    if is_finite(f64_nan()):
        return 7
    if is_finite(f64_inf()):
        return 8
    if is_finite(to_f64(42)) == false:
        return 9
    if floor_i64(3.9) != 3:
        return 10
    if round_i64(3.6) != 4:
        return 11
    if trunc_i64(0 - 3.9) != (0 - 3):
        return 12
    return 0
""")
        r = run([KAZE, "run", p_r1])
        ok("R1_exact_i64_wrap_sat_finite_run", r.returncode == 0, r.stdout + r.stderr)

        # Runtime checked traps (overflow, INT64_MIN/-1, INT64_MIN%-1, shift range, NaN)
        for label, body, expect_err in [
            ("add_overflow", "i64_add(i64_max(), 1)", "E_KAZE_OVERFLOW"),
            ("div_min_neg1", "i64_div(i64_min(), 0 - 1)", "E_KAZE_OVERFLOW"),
            ("mod_min_neg1", "i64_mod(i64_min(), 0 - 1)", "E_KAZE_OVERFLOW"),
            ("shift_64_rt", "let s = 64\n    i64_shl(1, s)", "E_KAZE_SHIFT_RANGE"),
            ("assert_nan", "assert_finite(f64_nan())", "E_KAZE_NONFINITE"),
            ("floor_inf", "floor_i64(f64_inf())", "E_KAZE_NONFINITE"),
        ]:
            pt = write(td, f"r1_trap_{label}.kaze", f"action main() -> num:\n    {body}\n    return 0\n")
            rt = run([KAZE, "run", pt])
            out = rt.stdout + rt.stderr
            ok(f"R1_trap_{label}", rt.returncode != 0 and expect_err in out, f"rc={rt.returncode} {out[:200]}")

        # Compile-time shift range check (E_KAZE_SHIFT_RANGE)
        p_sh = write(td, "r1_sh_bad.kaze", "action main() -> num:\n    return i64_shl(1, 64)\n")
        rs = run([KAZE, "check", "--no-cache", p_sh])
        ok("R1_compile_shift_range", rs.returncode != 0 and "E_KAZE_SHIFT_RANGE" in (rs.stdout + rs.stderr), rs.stdout + rs.stderr)

        # Edition 2027 forbids implicit i64 + f64 mixing
        p_mix = write(td, "r1_mix.kaze", "action bad(a: i64, b: f64) -> f64:\n    return a + b\n")
        rm1 = run([KAZE, "check", "--no-cache", "--edition=2027", p_mix])
        ok("R1_edition2027_no_implicit_mix", rm1.returncode != 0 and "E_KAZE_TYPE" in (rm1.stdout + rm1.stderr), rm1.stdout + rm1.stderr)

        # Edition 2027 rejects non-finite into finite param & out-of-range percent
        p_nf = write(td, "r1_nf.kaze", """action take_f(x: finite) -> f64:
    return x

action take_p(p: percent) -> percent:
    return p

action main() -> num:
    let d = take_p(150)
    return take_f(f64_nan())
""")
        rnf = run([KAZE, "check", "--no-cache", "--edition=2027", p_nf])
        out_nf = rnf.stdout + rnf.stderr
        ok("R1_edition2027_nonfinite_and_percent",
           rnf.returncode != 0 and "E_KAZE_NONFINITE" in out_nf and "E_KAZE_RANGE" in out_nf, out_nf)

        # kaze migrate --edition=2027
        p_mig = write(td, "r1_mig.kaze", "action f(x: num) -> num:\n    return x\n")
        rmig = run([KAZE, "migrate", "--edition=2027", p_mig])
        ok("R1_migrate_hints", rmig.returncode == 0 and "hint[edition-2027]" in rmig.stdout, rmig.stdout + rmig.stderr)

        # ── R2: Option/Result, exhaustive check, zero setjmp ───────────────
        p_r2 = write(td, "r2_res.kaze", """action main() -> num:
    let a = Option_Some(7)
    let b = Option_None()
    if is_some(a) == false:
        return 1
    if is_none(b) == false:
        return 2
    if unwrap_or(a, 0) != 7:
        return 3
    if unwrap_or(b, 99) != 99:
        return 4
    let r1 = Result_Ok(123)
    let r2 = Result_Err("Denied", "blocked")
    if is_ok(r1) == false:
        return 5
    if is_err(r2) == false:
        return 6
    if unwrap_or(r1, 0) != 123:
        return 7
    if unwrap_or(r2, 55) != 55:
        return 8
    return 0
""")
        rr2 = run([KAZE, "run", p_r2])
        ok("R2_option_result_runtime", rr2.returncode == 0, rr2.stdout + rr2.stderr)

        p_ex = write(td, "r2_ex.kaze", """action bad(r: num) -> num:
    if is_ok(r):
        return 1
    return 0
""")
        rex = run([KAZE, "check", "--no-cache", "--edition=2027", p_ex])
        ok("R2_edition2027_non_exhaustive", rex.returncode != 0 and "E_KAZE_NON_EXHAUSTIVE" in (rex.stdout + rex.stderr), rex.stdout + rex.stderr)

        # Zero setjmp/longjmp in emitted C99
        rc99 = run([KAZE, "emit-kir-c", p_r2])
        hits = re.findall(r'\b(setjmp|longjmp)\s*\(', rc99.stdout)
        ok("R2_zero_setjmp_emitted_c99", rc99.returncode == 0 and len(hits) == 0, str(hits))

        # ── R3: Region escape & debug rewind poison ────────────────────────
        p_esc = write(td, "r3_esc.kaze", """action bad(x: region<scratch>) -> num:
    return x
""")
        resc = run([KAZE, "check", "--no-cache", p_esc])
        ok("R3_region_escape_refused", resc.returncode != 0 and "E_KAZE_REGION_ESCAPE" in (resc.stdout + resc.stderr), resc.stdout + resc.stderr)

        p_ok_esc = write(td, "r3_ok.kaze", """action good(x: region<scratch>) -> num:
    return clone_into(x)
""")
        rok = run([KAZE, "check", "--no-cache", p_ok_esc])
        ok("R3_region_clone_into_allowed", rok.returncode == 0, rok.stdout + rok.stderr)

        # Debug poison 0xDD probe under ASan/UBSan
        c_poison = write(td, "r3_poison.c", r'''
#include <assert.h>
#include <stdio.h>
#include "kaze_rt.h"
int main(void) {
    kaze_arena_t a;
    assert(kaze_arena_init_heap(&a, 4096));
    kaze_arena_mark_t m = kaze_arena_mark(&a);
    unsigned char *p = (unsigned char *)kmalloc(&a, 64);
    assert(p != NULL);
    for (int i = 0; i < 64; i++) p[i] = 0xAA;
    assert(kaze_arena_rewind(&a, m));
    for (int i = 0; i < 64; i++) assert(p[i] == 0xDD);
    kaze_arena_free(&a);
    puts("POISON_OK");
    return 0;
}
''')
        bp = os.path.join(td, "r3_poison")
        cp = run(["cc", "-std=c99", "-fsanitize=address,undefined", f"-I{ROOT}/dist",
                  c_poison, f"{ROOT}/dist/kaze_rt.c", "-lm", "-o", bp])
        rp = run([bp]) if cp.returncode == 0 else cp
        ok("R3_debug_arena_rewind_poison_asan", cp.returncode == 0 and rp.returncode == 0 and "POISON_OK" in rp.stdout,
           cp.stderr + rp.stdout + rp.stderr)

        # ── R4: Vacuous contract detection ─────────────────────────────────
        for label, clause in [
            ("true", "requires true"),
            ("self_eq", "requires x == x"),
            ("one_eq_one", "ensures 1 == 1"),
            ("len_ge_zero", "ensures length of result >= 0"),
        ]:
            pv = write(td, f"r4_{label}.kaze", f"action f(x: num) -> num:\n    {clause}\n    return x\n")
            rv = run([KAZE, "check", "--no-cache", pv])
            ok(f"R4_vacuous_{label}", rv.returncode != 0 and "E_KAZE_VACUOUS_CONTRACT" in (rv.stdout + rv.stderr),
               rv.stdout + rv.stderr)

        # ── R5: Post-opt KIR verifier negative mutation suite (ASan/UBSan) ─
        c_ver = write(td, "r5_verify_neg.c", r'''
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "kaze_kir_verify.h"
static int must_fail(const char *name, const char *kir, unsigned int want_rule) {
    kz_kir_diag_t d;
    int ok = kz_kir_verify(kir, strlen(kir), &d);
    if (ok != 0) {
        fprintf(stderr, "EXPECTED FAIL %s but verifier passed!\n", name);
        return 1;
    }
    if (want_rule != 0 && d.rule != want_rule) {
        fprintf(stderr, "WRONG RULE %s: got %u want %u (%s)\n", name, d.rule, want_rule, d.message);
        return 1;
    }
    printf("REJECTED %s (rule %u: %s)\n", name, d.rule, d.message);
    return 0;
}
int main(void) {
    int bad = 0;
    /* 1. Stripped unchecked idiv */
    bad += must_fail("raw_idiv",
        "kir 1\nfunc f kind=action ret=i64 bound=0 region=0\n  block b0():\n    %v0:i64 = const_i64 10 @1\n    %v1:i64 = idiv %v0 %v0 @2\n    ret %v1 @3\nendfunc\n", 8);
    /* 2. Forbidden setjmp */
    bad += must_fail("setjmp",
        "kir 1\nfunc f kind=action ret=void bound=0 region=0\n  block b0():\n    setjmp @1\n    ret @2\nendfunc\n", 7);
    /* 3. Undeclared capability call_cap */
    bad += must_fail("cap_missing",
        "kir 1\nfunc f kind=action ret=void bound=0 region=0\n  block b0():\n    call_cap drone arm Irreversible @1\n    ret @2\nendfunc\n", 3);
    /* 4. Invalid trap outcome */
    bad += must_fail("bad_outcome",
        "kir 1\nfunc f kind=action ret=void bound=0 region=0\n  block b0():\n    trap MadeUp @1\nendfunc\n", 3);
    /* 5. Region escape store */
    bad += must_fail("region_escape",
        "kir 1\nfunc f kind=action ret=void bound=0 region=0\n  block b0():\n    %out:ptr:r0 = arena_alloc r0 8 @1\n    %in:ptr:r2 = arena_alloc r2 8 @2\n    call __kz_store %out %in @3\n    ret @4\nendfunc\n", 5);
    /* 6. Unterminated block / missing ret */
    bad += must_fail("no_terminator",
        "kir 1\nfunc f kind=action ret=void bound=0 region=0\n  block b0():\n    %v0:i64 = const_i64 1 @1\nendfunc\n", 2);
    if (bad != 0) return 1;
    puts("VERIFY_NEG_OK");
    return 0;
}
''')
        bv = os.path.join(td, "r5_verify_neg")
        cv = run(["cc", "-std=c99", "-fsanitize=address,undefined", f"-I{ROOT}/dist",
                  c_ver, f"{ROOT}/dist/kaze_kir_verify.c", f"{ROOT}/dist/kaze_rt.c", "-lm", "-o", bv])
        rv = run([bv]) if cv.returncode == 0 else cv
        ok("R5_kir_verifier_rejects_6_injected_bugs", cv.returncode == 0 and rv.returncode == 0 and "VERIFY_NEG_OK" in rv.stdout,
           cv.stderr + rv.stdout + rv.stderr)

        # ── R2b: First-class match + ? propagation + dual-syntax round-trip ─
        p_m = write(td, "r2_match.kaze", """action double_ok(r: num) -> num:
    let v = r?
    return Result_Ok(v * 2)

action unwrap_res(r: num) -> num:
    match r:
        Ok(v):
            return v
        Err(e):
            return 0 - 1

action unwrap_opt(o: num) -> num:
    match o:
        Some(v):
            return v
        None:
            return 42

action main() -> num:
    if unwrap_res(double_ok(Result_Ok(21))) != 42:
        return 1
    if unwrap_res(double_ok(Result_Err("Denied", "no"))) != (0 - 1):
        return 2
    if unwrap_opt(Option_Some(9)) != 9:
        return 3
    if unwrap_opt(Option_None()) != 42:
        return 4
    return 0
""")
        rm_run = run([KAZE, "run", p_m])
        ok("R2_match_and_question_prop_run", rm_run.returncode == 0, rm_run.stdout + rm_run.stderr)

        # Non-exhaustive match must fail with E_KAZE_NON_EXHAUSTIVE
        p_mb = write(td, "r2_match_bad.kaze", """action bad(r: num) -> num:
    match r:
        Ok(v):
            return v
""")
        rmb = run([KAZE, "check", "--no-cache", p_mb])
        ok("R2_match_non_exhaustive_refused", rmb.returncode != 0 and "E_KAZE_NON_EXHAUSTIVE" in (rmb.stdout + rmb.stderr),
           rmb.stdout + rmb.stderr)

        # Dual-syntax round-trip (to-machine -> to-human -> --ast-hash equality)
        r_tm = run([KAZE, "to-machine", p_m])
        pm = write(td, "r2_match.mkaze", r_tm.stdout)
        r_th = run([KAZE, "to-human", pm])
        ph = write(td, "r2_match_rt.kaze", r_th.stdout)
        h1 = run([KAZE, "check", "--ast-hash", p_m]).stdout.split()
        h2 = run([KAZE, "check", "--ast-hash", ph]).stdout.split()
        ok("R2_match_and_prop_dual_syntax_roundtrip",
           r_tm.returncode == 0 and r_th.returncode == 0 and len(h1) > 0 and len(h2) > 0 and h1[0] == h2[0],
           f"tm={r_tm.returncode} th={r_th.returncode} h1={h1} h2={h2}\n{r_th.stdout[:200]}")

        # ── R5b: 2,000-case adversarial KIR verifier fuzz (ASan/UBSan) ────
        c_fuzz = write(td, "r5_kir_fuzz.c", r'''
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "kaze_kir_verify.h"
static uint64_t rng = 0x9E3779B97F4A7C15ULL;
static uint64_t next_u64(void) {
    uint64_t x = rng;
    x ^= x >> 12; x ^= x << 25; x ^= x >> 27;
    rng = x;
    return x * 0x2545F4914F6CDD1DULL;
}
int main(void) {
    const char *toks[] = {
        "kir 1\n", "func f kind=action ret=i64 bound=0 region=0\n",
        "  block b0():\n", "  block b1():\n", "endfunc\n",
        "    %v0:i64 = const_i64 1 @1\n", "    %v1:i64 = idiv %v0 %v0 @2\n",
        "    %v2:ptr:r2 = arena_alloc r2 8 @3\n", "    call __kz_store %v0 %v2 @4\n",
        "    call_cap drone arm Irreversible @5\n", "    secret_zero %v0 @6\n",
        "    setjmp @7\n", "    br b1 @8\n", "    cond_br %v0 b0 b1 @9\n",
        "    ret %v0 @10\n", "    trap Invalid @11\n", "    trap Bogus @12\n",
        "    loop_tick %v0 100 @13\n", "    \xff\xfe\x00\n", "    "
    };
    int nt = (int)(sizeof(toks)/sizeof(toks[0]));
    char buf[4096];
    for (int i = 0; i < 2000; i++) {
        size_t pos = 0;
        int lines = (int)(next_u64() % 18u) + 1;
        for (int j = 0; j < lines && pos + 80 < sizeof(buf); j++) {
            const char *t = toks[next_u64() % (uint64_t)nt];
            size_t tl = strlen(t);
            memcpy(buf + pos, t, tl);
            pos += tl;
        }
        buf[pos] = '\0';
        kz_kir_diag_t d;
        (void)kz_kir_verify(buf, pos, &d);
    }
    puts("KIR_FUZZ_2000_OK");
    return 0;
}
''')
        bf = os.path.join(td, "r5_kir_fuzz")
        cf = run(["cc", "-std=c99", "-fsanitize=address,undefined", f"-I{ROOT}/dist",
                  c_fuzz, f"{ROOT}/dist/kaze_kir_verify.c", f"{ROOT}/dist/kaze_rt.c", "-lm", "-o", bf])
        rf = run([bf]) if cf.returncode == 0 else cf
        ok("R5_kir_verifier_fuzz_2000_asan", cf.returncode == 0 and rf.returncode == 0 and "KIR_FUZZ_2000_OK" in rf.stdout,
           cf.stderr + rf.stdout + rf.stderr)

        # Differential oracle: compare Kaze exact i64 ops against Python 64-bit two's complement
        c_ora = write(td, "r5_oracle.c", r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include "kaze_kir_rt.h"
int main(void) {
    kz_kir_rt_init();
    int64_t vals[] = { 0, 1, -1, 42, (1LL<<60), (1LL<<60)|1LL, INT64_MAX, INT64_MIN };
    int n = (int)(sizeof(vals)/sizeof(vals[0]));
    for (int i = 0; i < n; i++) {
        for (int j = 0; j < n; j++) {
            KzKirVal a = kz_kir_i64(vals[i]), b = kz_kir_i64(vals[j]);
            uint64_t ua = (uint64_t)vals[i], ub = (uint64_t)vals[j];
            assert(kz_kir_as_i64(kz_kir_iadd_wrap(a, b)) == (int64_t)(ua + ub));
            assert(kz_kir_as_i64(kz_kir_isub_wrap(a, b)) == (int64_t)(ua - ub));
            assert(kz_kir_as_i64(kz_kir_imul_wrap(a, b)) == (int64_t)(ua * ub));
            assert(kz_kir_as_i64(kz_kir_bit_and(a, b)) == (vals[i] & vals[j]));
            assert(kz_kir_as_i64(kz_kir_bit_or(a, b)) == (vals[i] | vals[j]));
            assert(kz_kir_as_i64(kz_kir_bit_xor(a, b)) == (vals[i] ^ vals[j]));
            assert(kz_kir_truthy(kz_kir_eq(a, b)) == (vals[i] == vals[j] ? 1 : 0));
            assert(kz_kir_truthy(kz_kir_lt(a, b)) == (vals[i] < vals[j] ? 1 : 0));
            __int128 sum = (__int128)vals[i] + (__int128)vals[j];
            int64_t sat_add = sum > INT64_MAX ? INT64_MAX : (sum < INT64_MIN ? INT64_MIN : (int64_t)sum);
            __int128 diff = (__int128)vals[i] - (__int128)vals[j];
            int64_t sat_sub = diff > INT64_MAX ? INT64_MAX : (diff < INT64_MIN ? INT64_MIN : (int64_t)diff);
            __int128 prod = (__int128)vals[i] * (__int128)vals[j];
            int64_t sat_mul = prod > INT64_MAX ? INT64_MAX : (prod < INT64_MIN ? INT64_MIN : (int64_t)prod);
            assert(kz_kir_as_i64(kz_kir_iadd_sat(a, b)) == sat_add);
            assert(kz_kir_as_i64(kz_kir_isub_sat(a, b)) == sat_sub);
            assert(kz_kir_as_i64(kz_kir_imul_sat(a, b)) == sat_mul);
        }
    }
    kz_kir_rt_shutdown();
    puts("ORACLE_OK");
    return 0;
}
''')
        bo = os.path.join(td, "r5_oracle")
        co = run(["cc", "-std=c99", "-O2", "-fsanitize=address,undefined", f"-I{ROOT}/dist",
                  c_ora, f"{ROOT}/dist/kaze_kir_rt.c", f"{ROOT}/dist/kaze_rt.c", "-lm", "-o", bo])
        ro = run([bo]) if co.returncode == 0 else co
        ok("R5_i64_differential_oracle_asan", co.returncode == 0 and ro.returncode == 0 and "ORACLE_OK" in ro.stdout,
           co.stderr + ro.stdout + ro.stderr)

    print(f"\nSUMMARY {PASS} passed, {FAIL} failed")
    return 0 if FAIL == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
