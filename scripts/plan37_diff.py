#!/usr/bin/env python3
"""Plan 37 differential checks: Kaze lib/ vs CPython for jsonl, ini, semver, bytes hex."""
import json
import os
import subprocess
import sys
import tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
KAZE = os.environ.get("KAZE", os.path.join(ROOT, "bin", "kaze"))
fails = 0


def ok(name):
    print("PASS  %s" % name)


def bad(name, detail):
    global fails
    fails += 1
    print("FAIL  %s: %s" % (name, detail))


def run_kaze(src):
    proc = subprocess.run(
        [KAZE, "run", src],
        cwd=ROOT,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    out = (proc.stdout or "") + (proc.stderr or "")
    lines = []
    collecting = False
    for line in out.splitlines():
        if line.startswith("[info] "):
            lines.append(line[7:])
            collecting = True
        elif collecting and line and line not in ("0", "1") and not line.startswith("check:"):
            lines.append(line)
        elif line in ("0", "1"):
            collecting = False
    return proc.returncode, lines, out


def write_prog(tmpdir, name, body):
    path = os.path.join(tmpdir, name)
    with open(path, "w", encoding="utf-8") as fh:
        fh.write(body)
    return path


tmpdir = tempfile.mkdtemp(prefix="kaze-p37-diff-")

# jsonl
raw = '{"a":1}\n{"b":2}\n'
py_rows = [json.loads(line) for line in raw.splitlines() if line]
jsonl_src = write_prog(
    tmpdir,
    "jsonl_diff.kaze",
    """use "%s/lib/jsonl.kaze"
use "%s/lib/json.kaze"
needs log

action main() -> num:
    let doc = jsonl_parse("{\\"a\\":1}\\n{\\"b\\":2}\\n")
    log.info(jsonl_format((doc).items))
    return 0
"""
    % (ROOT, ROOT),
)
rc, lines, out = run_kaze(jsonl_src)
kaze_rows = [json.loads(line) for line in lines if line.startswith("{")]
if rc == 0 and kaze_rows == py_rows:
    ok("jsonl")
else:
    bad("jsonl", {"kaze": kaze_rows, "python": py_rows, "out": out})

# ini
ini = "[s]\nk=v\n"
ini_src = write_prog(
    tmpdir,
    "ini_diff.kaze",
    """use "%s/lib/ini.kaze"
needs log

action main() -> num:
    let doc = ini_parse("[s]\\nk=v\\n")
    log.info(ini_get(doc, "s.k", ""))
    return 0
"""
    % ROOT,
)
rc, lines, out = run_kaze(ini_src)
if rc == 0 and lines and lines[0] == "v":
    ok("ini")
else:
    bad("ini", {"kaze": lines, "out": out})

# semver
semver_src = write_prog(
    tmpdir,
    "semver_diff.kaze",
    """use "%s/lib/semver.kaze"
needs log

action main() -> num:
    let a = semver_parse("1.2.3")
    let b = semver_parse("1.2.4")
    log.info(semver_compare(a, b))
    return 0
"""
    % ROOT,
)
rc, lines, out = run_kaze(semver_src)
if rc == 0 and lines and lines[0] in ("-1", "-1.0"):
    ok("semver")
else:
    bad("semver", {"kaze": lines, "out": out})

# bytes hex
want_hex = bytes([0, 15, 16]).hex()
bytes_src = write_prog(
    tmpdir,
    "bytes_diff.kaze",
    """use "%s/lib/bytes.kaze"
needs log

action main() -> num:
    log.info(bytes_hex([0, 15, 16]))
    return 0
"""
    % ROOT,
)
rc, lines, out = run_kaze(bytes_src)
if rc == 0 and lines and lines[0] == want_hex:
    ok("bytes-hex")
else:
    bad("bytes-hex", {"kaze": lines, "python": want_hex, "out": out})

sys.exit(1 if fails else 0)
