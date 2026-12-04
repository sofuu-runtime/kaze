#!/usr/bin/env python3
"""wave5-qbe-check.py -- A-7: names in the vendored QBE subset stay bounded.

The emitter already shortens Kaze identifiers to 56 bytes plus two hashes; this
gate proves the emitted IL agrees, then checks the three cited fixed-buffer
copies in the vendored subset were made explicitly bounded. The runtime half
(the shortened names still execute) is `backend-diff --only long_identifier`,
which fails if two 300-byte names collapse into one.

    python3 scripts/wave5-qbe-check.py
"""
import os
import re
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BIN = os.environ.get("KAZE_BIN") or os.path.join(ROOT, "bin", "kaze")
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


def read(rel):
    with open(os.path.join(ROOT, rel), encoding="utf-8") as f:
        return f.read()


src = os.path.join(ROOT, "tests", "native", "cases", "long_identifier.kaze")
r = subprocess.run([BIN, "emit-qbe", src], capture_output=True, text=True)
ids = sorted(set(re.findall(r"[$%][A-Za-z0-9_.]+", r.stdout)))
longest = max((len(i) for i in ids), default=0)
expect("A-7 emitted names bounded", r.returncode == 0 and 0 < longest <= 79,
       "longest=%d, ids=%d" % (longest, len(ids)))

params = [i for i in ids if i.startswith("%p_value_")]
expect("A-7 prefix collision broken", len(params) == 2 and params[0] != params[1],
       params[0][:40] if params else "no shortened parameters")

rv = read("dist/qbe/rv64/isel.c")
amd = read("dist/qbe/amd64/isel.c")
expect("A-7 isel snprintf", "snprintf(buf, sizeof buf" in rv and "snprintf(buf, sizeof buf" in amd
       and "sprintf(buf," not in rv and "sprintf(buf," not in amd)

parse = read("dist/qbe/parse.c")
expect("A-7 parse name copy", 'strcpy(curf->tmp[t].name' not in parse
       and 'snprintf(curf->tmp[t].name, NString' in parse)

util = read("dist/qbe/util.c")
expect("A-7 intern copy", "memcpy(b->str[n], s, len)" in util
       and "strcpy(b->str[n], s)" not in util)

print()
if FAILED:
    print("wave5-qbe-check: %d of %d probes failed" % (FAILED, FAILED + PASSED))
    sys.exit(1)
print("wave5-qbe-check: %d of %d probes passed" % (PASSED, PASSED))
