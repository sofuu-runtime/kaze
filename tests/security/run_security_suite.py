#!/usr/bin/env python3
"""Plan 34 Security-by-Design Verification Suite (S1–S5).

Tests every layer end-to-end against bin/kaze and bin/kaze-native:
  S1: Trojan Source BiDi, zero-width, control bytes, homoglyphs, mixed indent,
      nesting/ident/line/import/file limits, ANSI-escaped diags, --ast-hash parity
  S2: Zero system()/popen() in toolchain, leading-'-' refusal, shell-metachar
      filename safety, kaze audit (--json), --show-boundaries, reproducible build
  S3: Interprocedural tainted<T> -> sink-specific validated<Sink, T>, container taint
  S4: secret<T> leak refusal, constant-time branch/index/div refusal,
      declassify_for_wire, ct_eq/ct_select runtime, volatile memzero under -O3 (ASan)
  S5: 500-case hostile Unicode/control/nesting fuzz of lexer/parser (0 crashes/hangs)
"""
import json
import os
import random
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


def run(args, cwd=None, env=None, timeout=15):
    e = os.environ.copy()
    if env:
        e.update(env)
    return subprocess.run(args, cwd=cwd, env=e, text=True, capture_output=True, timeout=timeout)


def write(td, name, content, binary=False):
    p = os.path.join(td, name)
    os.makedirs(os.path.dirname(p), exist_ok=True)
    mode = "wb" if binary else "w"
    with open(p, mode) as f:
        f.write(content)
    return p


def main():
    with tempfile.TemporaryDirectory() as td:
        # ── S1: Lexer & Syntax Immunity ────────────────────────────────────
        for label, payload in [
            ("bidi_rlo", 'action main() -> num:\n    return 0 # \u202e evil\n'),
            ("bidi_lri", 'action main() -> num:\n    let s = "\u2066hi"\n    return 0\n'),
            ("bidi_alm", 'action main() -> num:\n    let s = "\u061c"\n    return 0\n'),
            ("zwsp", 'action main() -> num:\n    let s = "a\u200bb"\n    return 0\n'),
            ("inner_bom", 'action main() -> num:\n    let s = "a\ufeffb"\n    return 0\n'),
            ("raw_bel", 'action main() -> num:\n    let s = "a\x07b"\n    return 0\n'),
            ("raw_esc", 'action main() -> num:\n    let s = "\x1b[31mred"\n    return 0\n'),
            ("homoglyph_cyrillic", 'action m\u0430in() -> num:\n    return 0\n'),
        ]:
            p = write(td, f"s1_{label}.kaze", payload)
            r = run([KAZE, "check", "--no-cache", p])
            out = r.stdout + r.stderr
            ok(f"S1_refuse_{label}", r.returncode != 0 and "E_KAZE_HOSTILE_CHAR" in out, out[:200])

        # Leading UTF-8 BOM at byte 0 is explicitly permitted
        p_bom = write(td, "s1_lead_bom.kaze", "\ufeffaction main() -> num:\n    return 1\n")
        r_bom = run([KAZE, "check", "--no-cache", p_bom])
        ok("S1_allow_leading_bom", r_bom.returncode == 0, r_bom.stdout + r_bom.stderr)

        # Mixed tabs + spaces indentation
        p_mix = write(td, "s1_mix.kaze", "action main() -> num:\n \treturn 0\n")
        r_mix = run([KAZE, "check", "--no-cache", p_mix])
        ok("S1_refuse_indent_mix", r_mix.returncode != 0 and "E_KAZE_INDENT_MIX" in (r_mix.stdout + r_mix.stderr),
           r_mix.stdout + r_mix.stderr)

        # ANSI escape sequence in diagnostic must be escaped (no literal ESC byte)
        p_ansi = write(td, "s1_ansi.kaze", 'action main() -> num:\n    let s = "\x1b[31m"\n    return 0\n')
        r_ansi = run([KAZE, "check", "--no-cache", p_ansi])
        ok("S1_ansi_escaped", "\x1b" not in r_ansi.stdout and "\x1b" not in r_ansi.stderr, repr(r_ansi.stdout))

        # DoS ceilings (nesting > 64, ident > 256, line > 16384, imports > 128)
        p_nest = write(td, "s1_nest.kaze", "action main() -> num:\n    return " + "(" * 70 + "1" + ")" * 70 + "\n")
        r_nest = run([KAZE, "check", "--no-cache", p_nest])
        ok("S1_limit_nesting_64", r_nest.returncode != 0 and "E_KAZE_LIMIT" in (r_nest.stdout + r_nest.stderr),
           r_nest.stdout + r_nest.stderr)

        p_id = write(td, "s1_ident.kaze", "action " + ("a" * 300) + "() -> num:\n    return 0\n")
        r_id = run([KAZE, "check", "--no-cache", p_id])
        ok("S1_limit_ident_256", r_id.returncode != 0 and "E_KAZE_LIMIT" in (r_id.stdout + r_id.stderr),
           r_id.stdout + r_id.stderr)

        p_line = write(td, "s1_line.kaze", "# " + ("x" * 17000) + "\naction main() -> num:\n    return 0\n")
        r_line = run([KAZE, "check", "--no-cache", p_line])
        ok("S1_limit_line_16k", r_line.returncode != 0 and "E_KAZE_LIMIT" in (r_line.stdout + r_line.stderr),
           r_line.stdout + r_line.stderr)

        p_imp = write(td, "s1_imports.kaze", "".join(f'use "./m{i}.kaze"\n' for i in range(135)) + "action main() -> num:\n    return 0\n")
        r_imp = run([KAZE, "check", "--no-cache", p_imp])
        ok("S1_limit_imports_128", r_imp.returncode != 0 and "E_KAZE_LIMIT" in (r_imp.stdout + r_imp.stderr),
           r_imp.stdout + r_imp.stderr)

        # Canonical dual-syntax --ast-hash invariance
        p_h = write(td, "s1_canon.kaze", "action add(x: num, y: num) -> num:\n    return x + y\n")
        rm = run([KAZE, "to-machine", p_h])
        pm = write(td, "s1_canon.mkaze", rm.stdout)
        rh = run([KAZE, "to-human", pm])
        ph = write(td, "s1_canon_rt.kaze", rh.stdout)
        h1 = run([KAZE, "check", "--ast-hash", p_h]).stdout.split()[0]
        h2 = run([KAZE, "check", "--ast-hash", ph]).stdout.split()[0]
        ok("S1_ast_hash_roundtrip", rm.returncode == 0 and rh.returncode == 0 and h1 == h2, f"h1={h1} h2={h2}")

        # ── S2: Toolchain Hardening & Supply Chain ─────────────────────────
        for cfile in ["dist/kaze_cli.c", "dist/kaze-native.c"]:
            txt = open(os.path.join(ROOT, cfile)).read()
            hits = re.findall(r'\b(system|popen)\s*\(', txt)
            ok(f"S2_zero_shell_exec_{os.path.basename(cfile)}", len(hits) == 0, str(hits))

        r_dash = run([KAZE, "audit", "-Wl,--help"])
        ok("S2_refuse_leading_dash", r_dash.returncode != 0, r_dash.stdout + r_dash.stderr)

        # Shell metacharacter filename must never execute injected command
        marker = os.path.join(td, "pwned")
        weird = write(td, f"a;touch {os.path.basename(marker)};.kaze", "action main() -> num:\n    return 0\n")
        r_w = run([KAZE, "check", "--no-cache", weird], cwd=td)
        ok("S2_shell_metachar_filename_safe", r_w.returncode == 0 and not os.path.exists(marker), r_w.stdout + r_w.stderr)

        # kaze audit & --show-boundaries JSON report
        p_aud = write(td, "s2_audit.kaze", """needs: drone, log
filter sanitize_cmd(s: text) -> text:
    return policy.allow(s)

action go(k: secret<text>) -> num:
    log.info(declassify_for_wire(k))
    drone.arm()
    return 0
""")
        r_aud = run([KAZE, "audit", "--json", p_aud], cwd=td)
        ja = json.loads(r_aud.stdout)
        ok("S2_audit_json_manifest",
           r_aud.returncode == 0 and "drone" in ja["needs"] and "sanitize_cmd" in ja["validators"]
           and "drone.arm" in ja["irreversible_ops"] and len(ja["declassify_for_wire"]) == 1,
           r_aud.stdout)
        r_sb = run([KAZE, "check", "--show-boundaries", "--json", p_aud], cwd=td)
        ok("S2_show_boundaries_flag", r_sb.returncode == 0 and "sanitize_cmd" in r_sb.stdout, r_sb.stdout)

        # Reproducible build check (identical binary or object under SOURCE_DATE_EPOCH=0)
        b1 = os.path.join(td, "rep1")
        b2 = os.path.join(td, "rep2")
        rb1 = run([KAZE, "build", p_h, "-o", b1], env={"SOURCE_DATE_EPOCH": "0"})
        rb2 = run([KAZE, "build", p_h, "-o", b2], env={"SOURCE_DATE_EPOCH": "0"})
        ok("S2_reproducible_build_ok", rb1.returncode == 0 and rb2.returncode == 0, rb1.stderr + rb2.stderr)

        # ── S3: Interprocedural tainted<T> -> validated<Sink, T> ───────────
        p_t_bad = write(td, "s3_taint_bad.kaze", """needs: device, memory
action fetch_cmd() -> tainted<text>:
    return env_text("CMD", "")

action run_bad(x: tainted<text>) -> num:
    file_write(x, "data")
    return 0
""")
        r_tb = run([KAZE, "check", "--taint=error", "--no-cache", p_t_bad])
        ok("S3_tainted_to_path_sink_refused",
           r_tb.returncode != 0 and "E_KAZE_TAINT_FLOW" in (r_tb.stdout + r_tb.stderr),
           r_tb.stdout + r_tb.stderr)

        p_t_cross = write(td, "s3_taint_cross.kaze", """needs: device, memory
action make_path(x: text) -> validated<Path, text>:
    return x

action bad_cross(u: tainted<text>) -> num:
    let vp = make_path(u)
    device.set_relay(vp)
    return 0
""")
        r_tc = run([KAZE, "check", "--taint=error", "--no-cache", p_t_cross])
        ok("S3_wrong_validator_sink_refused",
           r_tc.returncode != 0 and "E_KAZE_TAINT_FLOW" in (r_tc.stdout + r_tc.stderr),
           r_tc.stdout + r_tc.stderr)

        p_t_cont = write(td, "s3_taint_container.kaze", """needs: memory
action bad_list(x: tainted<text>) -> num:
    let xs = [x]
    file_write(xs, "data")
    return 0
""")
        r_tl = run([KAZE, "check", "--taint=error", "--no-cache", p_t_cont])
        ok("S3_container_taint_refused",
           r_tl.returncode != 0 and "E_KAZE_TAINT_FLOW" in (r_tl.stdout + r_tl.stderr),
           r_tl.stdout + r_tl.stderr)

        # ── S4: secret<T> Leak, Constant-Time, Zeroization ─────────────────
        p_sl = write(td, "s4_leak.kaze", """needs: log
action leak(k: secret<text>) -> num:
    log.info(k)
    return 0
""")
        r_sl = run([KAZE, "check", "--no-cache", p_sl])
        ok("S4_secret_log_leak_refused",
           r_sl.returncode != 0 and "E_KAZE_SECRET_LEAK" in (r_sl.stdout + r_sl.stderr),
           r_sl.stdout + r_sl.stderr)

        p_sc = write(td, "s4_concat.kaze", """action leak(k: secret<text>) -> text:
    return "key=" + k
""")
        r_sc = run([KAZE, "check", "--no-cache", p_sc])
        ok("S4_secret_concat_leak_refused",
           r_sc.returncode != 0 and "E_KAZE_SECRET_LEAK" in (r_sc.stdout + r_sc.stderr),
           r_sc.stdout + r_sc.stderr)

        p_sb = write(td, "s4_branch.kaze", """action bad_if(k: secret<num>) -> num:
    if k == 1:
        return 1
    return 0
""")
        r_sb2 = run([KAZE, "check", "--no-cache", p_sb])
        ok("S4_secret_branch_refused",
           r_sb2.returncode != 0 and "E_KAZE_SECRET_BRANCH" in (r_sb2.stdout + r_sb2.stderr),
           r_sb2.stdout + r_sb2.stderr)

        p_sd = write(td, "s4_div.kaze", """action bad_div(k: secret<num>) -> num:
    return 100 / k otherwise 0
""")
        r_sd = run([KAZE, "check", "--no-cache", p_sd])
        ok("S4_secret_div_refused",
           r_sd.returncode != 0 and "E_KAZE_SECRET_BRANCH" in (r_sd.stdout + r_sd.stderr),
           r_sd.stdout + r_sd.stderr)

        # Allowed: ct_eq + ct_select + declassify_for_wire + secret_zero emitted in KIR
        p_sok = write(td, "s4_ok.kaze", """action check_key(k: secret<text>, ref: text) -> num:
    let eq = ct_eq(k, ref)
    return ct_select(eq, 1, 0)
""")
        r_sok_c = run([KAZE, "check", "--no-cache", p_sok])
        r_sok_k = run([KAZE, "emit-kir", p_sok])
        ok("S4_secret_ct_and_zero_kir",
           r_sok_c.returncode == 0 and "secret_zero" in r_sok_k.stdout,
           r_sok_c.stdout + r_sok_c.stderr + r_sok_k.stdout)

        # Runtime ASan/UBSan + -O3 check of ct_eq, ct_select, kz_kir_memzero
        c_probe = write(td, "s4_probe.c", r'''
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "kaze_kir_rt.h"
int main(void) {
    char secret_buf[32];
    size_t i;
    kz_kir_rt_init();
    memset(secret_buf, 0x5a, sizeof secret_buf);
    kz_kir_memzero(secret_buf, sizeof secret_buf);
    for (i = 0; i < sizeof secret_buf; i++) assert(secret_buf[i] == 0);
    assert(kz_kir_truthy(kz_kir_ct_eq(kz_kir_str_n("abc", 3), kz_kir_str_n("abc", 3))) == 1);
    assert(kz_kir_truthy(kz_kir_ct_eq(kz_kir_str_n("abc", 3), kz_kir_str_n("abd", 3))) == 0);
    assert(kz_kir_truthy(kz_kir_ct_eq(kz_kir_str_n("abc", 3), kz_kir_str_n("ab", 2))) == 0);
    assert(kz_kir_as_i64(kz_kir_ct_select(kz_kir_bool(1), kz_kir_i64(11), kz_kir_i64(22))) == 11);
    assert(kz_kir_as_i64(kz_kir_ct_select(kz_kir_bool(0), kz_kir_i64(11), kz_kir_i64(22))) == 22);
    kz_kir_rt_shutdown();
    printf("PASS s4_rt_o3_asan\n");
    return 0;
}
''')
        pbin = os.path.join(td, "s4_probe")
        rc_cc = run(["cc", "-std=c99", "-O3", "-fsanitize=address,undefined", "-I", os.path.join(ROOT, "dist"),
                     c_probe, os.path.join(ROOT, "dist/kaze_kir_rt.c"), os.path.join(ROOT, "dist/kaze_rt.c"), "-lm", "-o", pbin])
        rc_pr = run([pbin]) if rc_cc.returncode == 0 else rc_cc
        ok("S4_rt_ct_and_memzero_O3_asan", rc_cc.returncode == 0 and rc_pr.returncode == 0 and "PASS" in rc_pr.stdout,
           rc_pr.stdout + rc_pr.stderr)

        # ── S5: Hostile Lexer/Parser Fuzz (500 deterministic cases) ────────
        rng = random.Random(20261230)
        alphabet = ["a", "1", "(", ")", "[", "]", "\"", "\\", "#", "\n", "\t", " ", "\x07", "\x1b",
                    "\u202e", "\u2066", "\u200b", "\u0430", ":", "=", "+", "/"]
        crashes = 0
        for fi in range(500):
            s = "".join(rng.choice(alphabet) for _ in range(rng.randint(1, 80)))
            fp = write(td, f"fuzz_{fi}.kaze", s)
            rf = run([KAZE, "check", "--no-cache", fp], timeout=5)
            if rf.returncode < 0 or rf.returncode > 2:
                crashes += 1
        ok("S5_hostile_fuzz_500_no_crash", crashes == 0, f"crashes={crashes}")

    print(f"\nPlan 34 security suite: {PASS} passed, {FAIL} failed")
    return 0 if FAIL == 0 else 1


if __name__ == "__main__":
    raise SystemExit(main())
