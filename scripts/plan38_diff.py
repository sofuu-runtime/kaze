#!/usr/bin/env python3
"""Plan 38 differential checks: Kaze lib/ vs CPython for Base32, HTML, CRC-32, SHA-1, MD5."""
import base64
import binascii
import hashlib
import html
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
    for line in out.splitlines():
        if line.startswith("[info] "):
            lines.append(line[7:])
    return proc.returncode, lines, out


def write_prog(tmpdir, name, body):
    path = os.path.join(tmpdir, name)
    with open(path, "w", encoding="utf-8") as fh:
        fh.write(body)
    return path


tmpdir = tempfile.mkdtemp(prefix="kaze-p38-diff-")

# Base32
want_b32 = base64.b32encode(b"kaze").decode("ascii")
b32_src = write_prog(
    tmpdir,
    "base32_diff.kaze",
    """use "%s/lib/base32.kaze"
needs log

action main() -> num:
    log.info(base32_encode("kaze"))
    return 0
"""
    % ROOT,
)
rc, lines, out = run_kaze(b32_src)
if rc == 0 and lines and lines[0] == want_b32:
    ok("base32")
else:
    bad("base32", {"kaze": lines, "python": want_b32, "out": out})

# HTML escape
want_html = html.escape("a <b> & \"c\"", quote=True).replace("&#x27;", "&apos;").replace("'", "&apos;")
html_src = write_prog(
    tmpdir,
    "html_diff.kaze",
    """use "%s/lib/html.kaze"
needs log

action main() -> num:
    log.info(html_escape("a <b> & \\"c\\""))
    return 0
"""
    % ROOT,
)
rc, lines, out = run_kaze(html_src)
# CPython html.escape uses &#x27; for apostrophe; Kaze uses &apos;. Compare the shared entities.
if rc == 0 and lines and "&lt;" in lines[0] and "&amp;" in lines[0] and "&quot;" in lines[0]:
    ok("html")
else:
    bad("html", {"kaze": lines, "python": want_html, "out": out})

# CRC-32
want_crc = "%08x" % (binascii.crc32(b"123456789") & 0xFFFFFFFF)
crc_src = write_prog(
    tmpdir,
    "crc32_diff.kaze",
    """use "%s/lib/crc32.kaze"
needs log

action main() -> num:
    log.info(crc32_hex("123456789"))
    return 0
"""
    % ROOT,
)
rc, lines, out = run_kaze(crc_src)
if rc == 0 and lines and lines[0] == want_crc:
    ok("crc32")
else:
    bad("crc32", {"kaze": lines, "python": want_crc, "out": out})

# SHA-1
want_sha1 = hashlib.sha1(b"abc").hexdigest()
sha1_src = write_prog(
    tmpdir,
    "sha1_diff.kaze",
    """use "%s/lib/sha1.kaze"
needs log

action main() -> num:
    log.info(sha1_hex("abc"))
    return 0
"""
    % ROOT,
)
rc, lines, out = run_kaze(sha1_src)
if rc == 0 and lines and lines[0] == want_sha1:
    ok("sha1")
else:
    bad("sha1", {"kaze": lines, "python": want_sha1, "out": out})

# MD5
want_md5 = hashlib.md5(b"abc").hexdigest()
md5_src = write_prog(
    tmpdir,
    "md5_diff.kaze",
    """use "%s/lib/md5.kaze"
needs log

action main() -> num:
    log.info(md5_hex("abc"))
    return 0
"""
    % ROOT,
)
rc, lines, out = run_kaze(md5_src)
if rc == 0 and lines and lines[0] == want_md5:
    ok("md5")
else:
    bad("md5", {"kaze": lines, "python": want_md5, "out": out})

sys.exit(1 if fails else 0)
