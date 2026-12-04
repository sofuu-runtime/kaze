#!/usr/bin/env python3
"""wave5-lib-check.py -- the library half of Plan 21 Wave 5.

The four suites are run end to end (compile with the real emitter, link the
runtime, execute), so a comment-only change cannot satisfy the gate. The last
group reads sources where the contract has no runtime surface: a deleted
private copy, a doc sentence that contradicted the ceiling, and the search
shape that replaced per-match slicing.

    python3 scripts/wave5-lib-check.py
    KAZE_BIN=/path/to/pre-fix/kaze python3 scripts/wave5-lib-check.py
"""
import os
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BIN = os.environ.get("KAZE_BIN") or os.path.join(ROOT, "bin", "kaze")
CC = os.environ.get("CC", "cc")
TMP = tempfile.mkdtemp(prefix="kaze-wave5-lib.")
FAILED = 0
PASSED = 0


def expect(name, ok, detail=""):
    global FAILED, PASSED
    if ok:
        PASSED += 1
        print("PASS  %-28s %s" % (name, detail[:80] if detail else "ok"))
    else:
        FAILED += 1
        print("FAIL  %-28s %s" % (name, detail[:160]))


def run(args):
    return subprocess.run(args, capture_output=True, text=True)


def run_suite(name):
    src = os.path.join(ROOT, "tests", "stdlib", name + "_test.kaze")
    c = os.path.join(TMP, name + ".c")
    exe = os.path.join(TMP, name)
    r = run([BIN, "emit-c", src])
    if r.returncode != 0:
        expect("LIB suite " + name, False, (r.stdout + r.stderr).strip().splitlines()[-1] if (r.stdout + r.stderr).strip() else "emit-c failed")
        return
    with open(c, "w") as f:
        f.write(r.stdout)
    cc = run([CC, "-std=c99", "-O1", "-I", os.path.join(ROOT, "dist"), c,
              os.path.join(ROOT, "dist", "kaze_rt.c"), "-lm", "-o", exe])
    if cc.returncode != 0:
        expect("LIB suite " + name, False, cc.stderr.strip().splitlines()[-1] if cc.stderr.strip() else "cc failed")
        return
    x = run([exe])
    out = (x.stdout + x.stderr).strip().splitlines()
    ok = x.returncode == 0 and any("OK" in line for line in out)
    detail = next((line for line in reversed(out) if "OK" in line), out[-1] if out else "no output")
    expect("LIB suite " + name, ok, detail)


for suite in ("text", "regex", "protobuf", "json"):
    run_suite(suite)


def read(rel):
    with open(os.path.join(ROOT, rel), encoding="utf-8") as f:
        return f.read()


http = read("lib/http.kaze")
expect("LIB1-F-10 one trim", "action http_trim" not in http and "text_trim(" in http)

textlib = read("lib/text.kaze")
expect("LIB1-F-10 CR and LF trim",
       "action text_is_space" in textlib and "code(ch)" in textlib
       and "b == 13" in textlib and "b == 10" in textlib)

b64 = read("lib/base64.kaze")
expect("LIB1-F-8 real ceiling text",
       "stops with E_KAZE_LOOP_BOUND" not in b64 and "returns nil" in b64)

regex = read("lib/regex.kaze")
try:
    rep = regex[regex.index("action regex_replace_limited"):regex.index("action regex_find_all_limited")]
    find = regex[regex.index("action regex_find_all_limited"):regex.index("action regex_is_utf8_boundary")]
    offset_ok = ("regex_search_from(re, text, at" in rep and "regex_search_from(re, text, at" in find
                 and "rx_slice_from" not in rep and "rx_slice_from" not in find)
except ValueError:
    offset_ok = False
expect("LIB1-F-5 offset search", offset_ok)

jsonlib = read("lib/json.kaze")
expect("LIB1-F-6 depth 64",
       jsonlib.count("if depth > 64:") == 2 and "nest_arrays(65)" in read("tests/stdlib/json_test.kaze"))

proto = read("lib/protobuf.kaze")
try:
    write = proto[proto.index("action write_tags"):proto.index("action read_tags")]
except ValueError:
    write = ""
expect("LIB1-F-7 drop unsupported wire",
       "((f).wire == 0) or ((f).wire == 2)" in write
       and "unsupported wire type is dropped" in read("tests/stdlib/protobuf_test.kaze"))

print()
if FAILED:
    print("wave5-lib-check: %d of %d probes failed" % (FAILED, FAILED + PASSED))
    sys.exit(1)
print("wave5-lib-check: %d of %d probes passed" % (PASSED, PASSED))
