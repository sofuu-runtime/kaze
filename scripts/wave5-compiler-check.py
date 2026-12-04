#!/usr/bin/env python3
"""wave5-compiler-check.py -- the compiler half of Plan 21 Wave 5.

Every probe names the finding it pins. The gate drives the compiler the way a
user does (check, emit-c, emit-ir-c, emit-qbe, to-machine, holes), so a fix that
only changes source shape cannot turn it green. The last group reads compiler
sources where the behaviour has no CLI surface (an opcode table that only an
internal caller can violate, a comment scanner whose input the front end
rejects, a dead function the gate wants gone).

    python3 scripts/wave5-compiler-check.py
    KAZE_BIN=/path/to/pre-fix/kaze python3 scripts/wave5-compiler-check.py
"""
import json
import os
import re
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BIN = os.environ.get("KAZE_BIN") or os.path.join(ROOT, "bin", "kaze")
CC = os.environ.get("CC", "cc")
TMP = tempfile.mkdtemp(prefix="kaze-wave5.")
FAILED = 0
PASSED = 0


def source(name, text):
    path = os.path.join(TMP, name + ".kaze")
    with open(path, "w", encoding="utf-8", newline="") as f:
        f.write(text)
    return path


def run(args, **kw):
    return subprocess.run(args, capture_output=True, text=True, **kw)


def expect(name, rc, out, err, code=None, rc_ok=(0,), needle=None, absent=None):
    global FAILED, PASSED
    problems = []
    if rc_ok is not None and rc not in rc_ok:
        problems.append("rc=%s (want %s)" % (rc, ",".join(str(x) for x in rc_ok)))
    if code is not None and code not in (out + err):
        problems.append("missing %s" % code)
    if needle is not None and needle not in (out + err):
        problems.append("missing %r" % needle)
    if absent is not None and absent in (out + err):
        problems.append("still contains %r" % absent)
    if problems:
        FAILED += 1
        print("FAIL  %-24s %s" % (name, "; ".join(problems)))
        tail = (out + err).strip().splitlines()[-3:]
        for line in tail:
            print("      " + line[:160])
    else:
        PASSED += 1
        print("PASS  %-24s %s" % (name, (out + err).strip().splitlines()[0][:80] if (out + err).strip() else "ok"))


def check(name, path):
    r = run([BIN, "check", path])
    return name, r


def emit(name, mode, path):
    r = run([BIN, mode, path])
    return name, r


# ── front end ────────────────────────────────────────────────────────────

p = source("repeat_graph", """action a() -> num:
    repeat 1:
        b()
    return 0
action b() -> num:
    return a()
action main() -> num:
    return a()
""")
r = run([BIN, "check", p])
expect("FE-F-11 repeat graph", r.returncode, r.stdout, r.stderr,
       rc_ok=(1,), code="E_KAZE_RECURSION_UNBOUNDED")

p = source("facts_set", """action main() -> num:
    let xs = [1, 2]
    let i = 1
    if i < len(xs):
        xs = [1]
        return xs[i]
    return 0
""")
r = run([BIN, "check", p])
expect("FE-F-12 set facts", r.returncode, r.stdout, r.stderr,
       rc_ok=(1,), code="E_KAZE_MISSING_FALLBACK")

p = source("neg_divisor", """action main() -> num:
    return 10 / -4
""")
r = run([BIN, "check", p])
expect("FE-F-13 negative literal", r.returncode, r.stdout, r.stderr, rc_ok=(0,))

# 12345 needs more than ten thousand repeated subtractions in the old
# num_text_of; 10000 itself happens to land exactly on the old bound.
p = source("num_text", """action main() -> tensor<f32,[12345]>:
    return tensor([1.0], [12345])
""")
r = run([BIN, "check", p])
expect("FE-F-8 num_text_of", r.returncode, r.stdout, r.stderr,
       rc_ok=(1,), needle="needs 12345 values", absent="E_KAZE_LOOP_BOUND")

# One MB plus a kilobyte: the lexer bound used to stop at 1,000,000 loop
# iterations regardless of how much source was left.
big = "\n" * 1100000 + "action main() -> num:\n    return 7\n"
p = source("big_source", big)
r = run([BIN, "check", p])
expect("FE-F-5 1.1MB source", r.returncode, r.stdout, r.stderr, rc_ok=(0,))

p = source("bad_params", """action f(1: num) -> num:
    return 1
action later() -> num:
    return 2
""")
r = run([BIN, "check", p])
expect("FE-F-6/7 bad params", r.returncode, r.stdout, r.stderr,
       rc_ok=(1,), needle="the parameter list is malformed",
       absent="length of does not apply")

p = source("length_call", """action main() -> num:
    let xs = [1, 2]
    return length(xs)
""")
r = run([BIN, "check", p])
expect("FE-F-9 length()", r.returncode, r.stdout, r.stderr,
       rc_ok=(1,), code="E_KAZE_UNKNOWN_NAME")

p = source("guard_exit", """action main() -> num:
    guard 1 == 2 otherwise:
        return 3
    return 1
""")
r = run([BIN, "check", p])
expect("BE1-F-8 bad guard exit", r.returncode, r.stdout, r.stderr,
       rc_ok=(1,), code="E_KAZE_PARSE")

p = source("reserved", """action main() -> num:
    let _kz_int = 5
    let int = 7
    return int
""")
r = run([BIN, "check", p])
expect("BE1-F-21 _kz_ collision", r.returncode, r.stdout, r.stderr,
       rc_ok=(1,), code="E_KAZE_RESERVED")

p = source("dots", """action main() -> num:
    return 1.2.3
""")
r = run([BIN, "check", p])
expect("FE-F-10 multiple dots", r.returncode, r.stdout, r.stderr,
       rc_ok=(1,), code="E_KAZE_PARSE")

# ── IR lowering ──────────────────────────────────────────────────────────

p = source("bounded", """action main() -> num:
    let i = 0
    while i < 3 bounded n:
        i += 1
    return i
""")
r = run([BIN, "emit-ir-c", p])
expect("BE1-F-10 nonliteral bound", r.returncode, r.stdout, r.stderr,
       rc_ok=(1,), code="E_KAZE_LOOP_UNBOUNDED")

p = source("list_ir", """action main() -> num:
    let xs = [1, 2]
    return 0
""")
r = run([BIN, "emit-ir-c", p])
expect("BE1-F-11 unhandled IR op", r.returncode, r.stdout, r.stderr,
       rc_ok=(1,), code="E_KAZE_IR_UNHANDLED",
       absent="/* IR: unhandled op")

p = source("div_ir", """action main() -> num:
    let d = 0
    let b = 10 / d
    return b
""")
r = run([BIN, "emit-ir-c", p])
expect("BE1-F-13 IR div trap", r.returncode, r.stdout, r.stderr,
       code="E_KAZE_DIV0", needle="if (kz_t_t3) goto kz_L0")

p = source("floor_ir", """action main() -> num:
    let a = floor(2.7)
    return a
""")
r = run([BIN, "emit-ir-c", p])
expect("BE1-F-14 IR math names", r.returncode, r.stdout, r.stderr,
       rc_ok=(0,), needle="floor(", absent="E_KAZE_BACKEND_UNSUPPORTED")

# ── C99 emitter ──────────────────────────────────────────────────────────

p = source("trivial", """action main() -> num:
    return 1
""")
r = run([BIN, "emit-c", p])
cfile = os.path.join(TMP, "trivial.c")
with open(cfile, "w") as f:
    f.write(r.stdout)
if r.returncode == 0:
    c = run([CC, "-std=c99", "-DKAZE_EMBEDDED", "-I", os.path.join(ROOT, "dist"),
             "-Werror=return-type", "-fsyntax-only", cfile])
    expect("BE1-F-15 embedded returns", c.returncode, c.stdout, c.stderr, rc_ok=(0,))
else:
    expect("BE1-F-15 embedded returns", r.returncode, r.stdout, r.stderr, rc_ok=(0,))

p = source("pub_req", """pub action f(x: int) -> num:
    requires x > 0
    return x
action main() -> num:
    return f(5)
""")
r = run([BIN, "emit-c", p])
expect("BE1-F-16 public requires", r.returncode, r.stdout, r.stderr,
       rc_ok=(0,), needle="E_KAZE_CONTRACT")

p = source("scalar_fb", """action inc(b: num) -> num:
    return b + 1
action calc(a: num, b: num) -> num:
    return a / inc(b) otherwise 7
action main() -> num:
    return calc(10, 0)
""")
r = run([BIN, "emit-c", p])
line = next((l for l in r.stdout.splitlines() if "return kz_sfb_div(" in l), "")
expect("BE1-F-12 scalar fallback", 0 if line.count("kaze_u_inc(b)") == 1 else 1,
       line, "", rc_ok=(0,))

p = source("repeat_fiber", """needs: log
fiber worker() -> num:
    let total = 0
    repeat 3:
        total += 1
        yield
    return total
action main() -> num:
    spawn worker() as w
    let r = join w
    log.info(r)
    return 0
""")
r = run([BIN, "emit-c", p])
if r.returncode == 0:
    exe = os.path.join(TMP, "repeat_fiber")
    cfile = os.path.join(TMP, "repeat_fiber.c")
    with open(cfile, "w") as f:
        f.write(r.stdout)
    c = run([CC, "-std=c99", "-O1", "-I", os.path.join(ROOT, "dist"),
             cfile, os.path.join(ROOT, "dist", "kaze_rt.c"),
             "-lm", "-o", exe])
    if c.returncode == 0:
        x = run([exe])
        expect("BE1-F-9 repeat fiber frame", 0 if "[info] 3" in x.stdout else 1,
               x.stdout, x.stderr, rc_ok=(0,))
    else:
        expect("BE1-F-9 repeat fiber frame", c.returncode, c.stdout, c.stderr, rc_ok=(0,))
else:
    expect("BE1-F-9 repeat fiber frame", r.returncode, r.stdout, r.stderr, rc_ok=(0,))

# ── machine forms and QBE ────────────────────────────────────────────────

p = source("machine_forms", """needs: log
action f() -> num:
    needs: log
    return 1
test "adds one":
    return true
""")
r = run([BIN, "to-machine", "--format=1", p])
expect("BE2-F-10 dangling else", r.returncode, r.stdout, r.stderr,
       rc_ok=(0,), absent="(unknown_contract)")
sexp = os.path.join(TMP, "machine_forms.sexp")
with open(sexp, "w") as f:
    f.write(r.stdout)
h = run([BIN, "to-human", sexp])
expect("BE2-F-11 test round-trip", h.returncode, h.stdout, h.stderr,
       rc_ok=(0,), needle='test "adds one":')

p = source("holes_test", """test "has a hole":
    return ?
""")
r = run([BIN, "check", "--holes", p])
try:
    doc = json.loads(r.stdout)
    hole = doc["holes"][0]
    ok = hole["routine"].startswith("__kz_test_") and hole["expected_type"] == "bool"
except Exception:
    ok = False
expect("BE2-F-15 test hole JSON", 0 if ok else 1, r.stdout, r.stderr, rc_ok=(0,))

p = source("duplicate", """action main() -> num:
    return 1
action main() -> num:
    return 2
""")
r = run([BIN, "check", p])
expect("BE2-F-13 duplicate routine", r.returncode, r.stdout, r.stderr,
       rc_ok=(1,), code="E_KAZE_DUPLICATE_ROUTINE")
q = run([BIN, "emit-qbe", p])
expect("BE2-F-13 duplicate in QBE", q.returncode, q.stdout, q.stderr,
       rc_ok=(1,), needle="duplicate routine 'main'")

# ── source shape (no user-visible input reaches the code) ────────────────

def read(rel):
    with open(os.path.join(ROOT, rel), encoding="utf-8") as f:
        return f.read()


qbe = read("compiler/qbe_codegen.kaze")
ok = ("action qbe_op_ty" not in qbe and 'return ""' in qbe
      and "E_KAZE_QBE_UNKNOWN_SLOT" in qbe and "unit store" not in qbe)
expect("BE2-F-12/F-7 QBE types", 0 if ok else 1, "", "", rc_ok=(0,))

mach = read("compiler/machine.kaze")
scan = mach[mach.index("action scan_comments"):]
scan = scan[:scan.index("action fmt_code_lines")]
ok = "character(13)" in scan and '(c == "r")' not in scan
expect("BE2-F-14 comment CR", 0 if ok else 1, "", "", rc_ok=(0,))

isa = read("compiler/isa.kaze")
ok = "domains/kaze_engine/" in isa
expect("BE2-F-8 ISA surface path", 0 if ok else 1, "", "", rc_ok=(0,))

main = read("compiler/main.kaze")
emit = main[main.index("action bc_emit"):]
emit = emit[:emit.index("action bc_wide1")]
ok = emit.count("bc_opcode_known(op)") == 2
expect("BE2-F-9 opcode table check", 0 if ok else 1, "", "", rc_ok=(0,))

print()
if FAILED:
    print("wave5-compiler-check: %d of %d probes failed" % (FAILED, FAILED + PASSED))
    sys.exit(1)
print("wave5-compiler-check: %d of %d probes passed" % (PASSED, PASSED))
