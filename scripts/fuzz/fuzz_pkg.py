#!/usr/bin/env python3
"""fuzz_pkg.py -- seeded adversarial fuzzing for `kaze pkg` manifest/lock parsing.

Default run: 500 deterministic cases (seed 1) over kaze.toml / kaze.lock text:

  * "'r' names", quotes, newlines, tabs and CRLF in names and values
  * multi-field inline tables ({ path = ..., version = ..., note = ... })
  * "curl =" (the substring must NOT be mistaken for a `url =` key)
  * "git@", "ssh://", "ftp://", "http://", "registry:" and `url =` values --
    these are malicious: `kaze pkg` is offline-only and must refuse them
  * symlink escapes, ../ escapes and absolute dependency/entry paths
  * 1-bit flipped kaze.lock digests (must be E_KAZE_PKG_CHECKSUM_MISMATCH)

Every case runs in its own throwaway project under a temp workdir.  A failing
case keeps its directory and prints the exact config vector (seed, git SHA,
binary, flags), a metrics snapshot, the stderr tail and a one-line repro.

Usage:
    python3 scripts/fuzz/fuzz_pkg.py                 # 500 cases, seed 1
    python3 scripts/fuzz/fuzz_pkg.py --seed 7        # reproducible variant
    python3 scripts/fuzz/fuzz_pkg.py --only-case 42  # replay one case
    python3 scripts/fuzz/fuzz_pkg.py --strict        # path escapes fail too
"""

import argparse
import json
import os
import random
import shutil
import subprocess
import sys
import tempfile
import time

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
DEFAULT_BIN = os.path.join(ROOT, "bin", "kaze")
ALLOWED_RC = {0, 1, 2}
PANIC_MARKERS = (
    b"panic:",
    b"Segmentation fault",
    b"stack overflow",
    b"Aborted",
    b"assertion failed",
    b"Assertion failed",
)

BASE_MANIFEST = """[package]
name = "app"
version = "0.1.0"
entry = "src/main.kaze"

[capabilities]
allow = []

[target]
backend = "c99"

[dependencies]
"""

MAIN_SRC = "action main() -> num:\n    return 1\n"
KIT_SRC = "action kit() -> num:\n    return 2\n"
KIT_MANIFEST = """[package]
name = "kit"
version = "0.1.0"
entry = "src/lib.kaze"
"""

NETWORK_VALUES = [
    '"git@github.com:acme/kit.git"',
    '"ssh://git@example.invalid/kit"',
    '"ftp://example.invalid/kit.tar"',
    '"http://example.invalid/kit.tar"',
    '"https://example.invalid/kit.tar"',
    '"git+https://example.invalid/kit"',
    '"git://example.invalid/kit"',
    '"registry:kit"',
    '{ url = "https://example.invalid/kit" }',
    '{ path = "vendor/kit", url = "ssh://example.invalid/kit" }',
    '{ path = "vendor/kit", version = "1.0", url = "ftp://example.invalid/x" }',
]

# Values that look suspicious but are local paths or quoted notes; they must
# not be classified as network dependencies.
TRICKY_VALUES = [
    ('"curl = something"', "reject_unverified", b"ambient network"),
    ('{ path = "vendor/kit", note = "curl = x" }', "ok", None),
    ('{ path = "vendor/kit", note = "url = x" }', "ok", None),
    ('{ path = "vendor/kit", version = "0.1" }', "ok", None),
    ('{ version = "0.1", path = "vendor/kit" }', "ok", None),
    ('{path="vendor/kit",version="0.1"}', "ok", None),
    ('"vendor/kit"', "ok", None),
    ('"vendor//kit"', "ok", None),
]

NAME_VARIANTS = [
    "r",
    "'r'",
    '"r"',
    "r\r",
    "r r",
    "rr",
    "r#comment",
    "R",
    "r-r",
    "r.r",
    "r/r",
    "r:r",
    "r+r",
    "r@r",
    '"a b"',
    "a\tb",
    "a=b",
    "a{b",
    "a}b",
    "a[b",
    "a]b",
    "a,b",
    "a#b",
    "ümlaut",
    "r" * 200,
]


def git_sha(root):
    try:
        p = subprocess.run(
            ["git", "-C", root, "rev-parse", "--short", "HEAD"],
            capture_output=True,
            text=True,
            timeout=5,
        )
        if p.returncode == 0:
            return p.stdout.strip()
    except Exception:
        pass
    return "unknown"


def git_dirty(root):
    try:
        p = subprocess.run(
            ["git", "-C", root, "status", "--porcelain"],
            capture_output=True,
            text=True,
            timeout=10,
        )
        return bool(p.stdout.strip()) if p.returncode == 0 else None
    except Exception:
        return None


def write_bytes(path, data):
    os.makedirs(os.path.dirname(path) or ".", exist_ok=True)
    with open(path, "wb") as fh:
        fh.write(data if isinstance(data, bytes) else data.encode())


def read_bytes(path):
    with open(path, "rb") as fh:
        return fh.read()


def project_files():
    return {
        "src/main.kaze": MAIN_SRC.encode(),
        "vendor/kit/src/lib.kaze": KIT_SRC.encode(),
        "vendor/kit/kaze.toml": KIT_MANIFEST.encode(),
    }


def manifest_with(extra, base=BASE_MANIFEST):
    return (base + extra).encode()


def flip_digest_bit(lock, rng):
    import re

    matches = list(re.finditer(rb'sha256 = "([0-9a-fA-F]{64})"', lock))
    if not matches:
        return lock
    m = rng.choice(matches)
    digest = int(m.group(1), 16)
    bit = rng.randrange(256)
    bad = digest ^ (1 << bit)
    return lock[: m.start(1)] + ("%064x" % bad).encode() + lock[m.end(1) :]


# ---------------------------------------------------------------------------
# case generation


def make_case(seed, idx, strict):
    """Return a case spec.  Each case has its own RNG so --only-case is exact."""
    rng = random.Random(seed * 1000003 + idx)
    spec = {
        "idx": idx,
        "kind": "valid",
        "manifest": BASE_MANIFEST.encode(),
        "files": project_files(),
        "lock": None,
        "prelock": False,
        "prelock_manifest": None,
        "lock_mutator": None,
        "setup": None,
        "runs": [],
        "strict_escape": False,
    }
    cats = [
        ("valid", 12),
        ("network", 16),
        ("names", 10),
        ("tricky", 10),
        ("lock_corrupt", 14),
        ("digest", 10),
        ("malformed_manifest", 10),
        ("malformed_lock", 10),
        ("escape", 10),
        ("add", 8),
    ]
    kind = rng.choices([c for c, _ in cats], weights=[w for _, w in cats])[0]
    spec["kind"] = kind

    if kind == "valid":
        flavor = rng.randrange(8)
        m = BASE_MANIFEST
        if flavor == 0:  # CRLF everywhere
            m = m.replace("\n", "\r\n") + 'kit = { path = "vendor/kit", version = "0.1" }\r\n'
        elif flavor == 1:  # multi-field inline table
            m += 'kit = { path = "vendor/kit", version = "0.1", features = ["a", "b"] }\n'
        elif flavor == 2:  # comments, spaces, quoted values
            m += ('# a comment with "quotes" and url = https://nope\n'
                  'kit   =   {   path = "vendor/kit"   ,   version = "0.1"   }   \n')
        elif flavor == 3:  # no trailing newline
            m = m.rstrip("\n")
        elif flavor == 4:  # unknown sections and duplicate keys
            m += 'kit = "vendor/kit"\nkit = "vendor/kit"\n[unknown]\nkey = "value"\n'
        elif flavor == 5:  # entry with ./ prefix and capability words
            m = m.replace('entry = "src/main.kaze"', 'entry = "./src/main.kaze"')
            m = m.replace("allow = []", 'allow = ["fs", "console"]')
        elif flavor == 6:  # CRLF mixed with LF and a lone CR
            m = m.replace("[package]\n", "[package]\r\n")
            m += 'kit = "vendor/kit"\r\n'
        else:  # dependency with its own manifest entry
            m += 'kit = { path = "vendor/kit" }\n'
        spec["manifest"] = m.encode()
        spec["runs"] = [
            {"argv": ["lock"], "expect": "ok"},
            {"argv": ["verify"], "expect": "ok"},
        ]

    elif kind == "network":
        value = rng.choice(NETWORK_VALUES)
        name = rng.choice(["kit", '"r"', "'r'", "r", "dep"])
        m = manifest_with("%s = %s\n" % (name, value))
        if rng.random() < 0.25:
            m = m.replace(b"\n", b"\r\n")
        spec["manifest"] = m
        if rng.random() < 0.35:
            # A pre-existing good lock must not make a network dep acceptable.
            spec["prelock"] = True
            spec["prelock_manifest"] = BASE_MANIFEST.encode()
            spec["runs"] = [{"argv": ["verify"], "expect": "reject_network"}]
        else:
            spec["runs"] = [{"argv": ["lock"], "expect": "reject_network"}]

    elif kind == "names":
        name = rng.choice(NAME_VARIANTS)
        path = rng.choice(['"vendor/kit"', "vendor/kit"])
        spec["manifest"] = manifest_with("%s = %s\n" % (name, path))
        # Names are arbitrary text to the manifest scanner: only demand that
        # nothing crashes and that a rejected name carries a diagnostic.
        spec["runs"] = [{"argv": ["lock"], "expect": "graceful"}]

    elif kind == "tricky":
        value, expect, forbid = rng.choice(TRICKY_VALUES)
        spec["manifest"] = manifest_with("kit = %s\n" % value)
        run = {"argv": ["lock"], "expect": expect}
        if forbid:
            run["forbid"] = [forbid]
        spec["runs"] = [run]

    elif kind == "lock_corrupt":
        spec["prelock"] = True
        spec["prelock_manifest"] = BASE_MANIFEST.encode()
        flavor = rng.randrange(10)
        if flavor == 0:
            spec["lock_mutator"] = lambda lock, r=rng: lock.replace(b"\n", b"\r\n")
            spec["runs"] = [{"argv": ["verify"], "expect": "ok"}]
        elif flavor == 1:
            spec["lock_mutator"] = lambda lock, r=rng: lock + (
                b'\n[[module]]\npath = "ghost.kaze"\nsha256 = "' + b"0" * 64 + b'"\nneeds = []\n'
            )
            spec["runs"] = [{"argv": ["verify"], "expect": "reject_unverified"}]
        elif flavor == 2:
            spec["lock_mutator"] = lambda lock, r=rng: lock.replace(
                b"needs = []", b'needs = ["std/fs", "std/net", "tools.x", "a", "b"]'
            )
            # A hand-edited needs list is tampering: the digest still matches,
            # so only the needs comparison can catch it (Plan 2, 2.5).
            spec["runs"] = [{"argv": ["verify"], "expect": "reject_unverified"}]
        elif flavor == 3:
            spec["lock_mutator"] = lambda lock, r=rng: lock.replace(b'sha256 = "', b'sha256 = "ABC')
            spec["runs"] = [{"argv": ["verify"], "expect": "graceful"}]
        elif flavor == 4:
            spec["lock_mutator"] = lambda lock, r=rng: lock + lock
            spec["runs"] = [{"argv": ["verify"], "expect": "graceful"}]
        elif flavor == 5:
            spec["lock_mutator"] = lambda lock, r=rng: lock.replace(b"path = ", b"path = \n")
            spec["runs"] = [{"argv": ["verify"], "expect": "graceful"}]
        elif flavor == 6:
            spec["lock_mutator"] = lambda lock, r=rng: lock[: max(1, len(lock) // 2)]
            spec["runs"] = [{"argv": ["verify"], "expect": "graceful"}]
        elif flavor == 7:
            spec["lock_mutator"] = lambda lock, r=rng: lock.replace(
                b"[[module]]", b"[[module]]\npath = \"\"\n"
            )
            spec["runs"] = [{"argv": ["verify"], "expect": "graceful"}]
        elif flavor == 8:
            spec["lock_mutator"] = lambda lock, r=rng: lock + b"\x00\xff\xfe garbage\n"
            spec["runs"] = [{"argv": ["verify"], "expect": "graceful"}]
        else:
            spec["lock_mutator"] = lambda lock, r=rng: lock.replace(
                b"needs = []", b'needs = ["' + b"x" * 4000 + b'"]'
            )
            spec["runs"] = [{"argv": ["verify"], "expect": "reject_unverified"}]

    elif kind == "digest":
        spec["prelock"] = True
        spec["prelock_manifest"] = BASE_MANIFEST.encode()
        spec["lock_mutator"] = lambda lock, r=rng: flip_digest_bit(lock, r)
        spec["runs"] = [{"argv": ["verify"], "expect": "reject_checksum"}]

    elif kind == "malformed_manifest":
        flavor = rng.randrange(10)
        if flavor == 0:
            spec["manifest"] = b'[package]\nname = "app"\nversion = "0.1"\n'
            spec["runs"] = [{"argv": ["lock"], "expect": "reject_unverified"}]
        elif flavor == 1:
            spec["manifest"] = manifest_with("", BASE_MANIFEST.replace('entry = "src/main.kaze"', 'entry = "src/nope.kaze"'))
            spec["runs"] = [{"argv": ["lock"], "expect": "reject_unverified"}]
        elif flavor == 2:
            spec["manifest"] = manifest_with("kit = \"vendor/missing\"\n")
            spec["runs"] = [{"argv": ["lock"], "expect": "reject_unverified"}]
        elif flavor == 3:
            spec["manifest"] = BASE_MANIFEST.encode() + b"\x00\x01\x02binary\xff\n"
            spec["runs"] = [{"argv": ["lock"], "expect": "graceful"}]
        elif flavor == 4:
            spec["manifest"] = b"[package\nname = app\n" + b"x" * 100000 + b"\n"
            spec["runs"] = [{"argv": ["lock"], "expect": "graceful"}]
        elif flavor == 5:
            spec["manifest"] = BASE_MANIFEST.encode() + (b"kit = {" + b"{" * 5000 + b"\n")
            spec["runs"] = [{"argv": ["lock"], "expect": "graceful"}]
        elif flavor == 6:
            spec["manifest"] = b"\xef\xbb\xbf" + BASE_MANIFEST.encode()
            spec["runs"] = [{"argv": ["lock"], "expect": "graceful"}]
        elif flavor == 7:
            spec["manifest"] = ("\n".join("dep%d = \"vendor/kit\"" % i for i in range(12000))).encode()
            spec["runs"] = [{"argv": ["lock"], "expect": "graceful"}]
        elif flavor == 8:
            spec["manifest"] = BASE_MANIFEST.encode().replace(b"\n", b"\r")  # lone CR
            spec["runs"] = [{"argv": ["lock"], "expect": "graceful"}]
        else:
            spec["manifest"] = manifest_with('kit = "vendor/kit"\n', BASE_MANIFEST.replace("[package]", "[dependencies]\n[package]"))
            spec["runs"] = [{"argv": ["lock"], "expect": "graceful"}]

    elif kind == "malformed_lock":
        spec["prelock"] = True
        spec["prelock_manifest"] = BASE_MANIFEST.encode()
        flavor = rng.randrange(10)
        payloads = [
            b"",
            b"not a lock at all\n",
            b"version = 1\n",
            b"[[module]]\npath = \"src/main.kaze\"\n",
            b"[[module\npath = x\n",
            b"[[module]]\npath = \"unterminated\nsha256 = \"x\nneeds = [\n",
            b"[[module]]\npath = { inline = 1 }\nsha256 = [1,2]\nneeds = { a = 1 }\n",
            b"\x00\x01\x02\xff\n[[module]]\npath = \"a\"\n",
            b"[[module]]\r\npath = \"src/main.kaze\"\r\nsha256 = \"%s\"\r\nneeds = [\"a\"]\r\n" % (b"0" * 64),
            b"[[module]]\npath = \"src/main.kaze\"\nsha256 = \"" + b"f" * 100000 + b"\"\n",
        ]
        spec["lock_mutator"] = lambda lock, p=payloads[flavor]: p
        spec["runs"] = [{"argv": ["verify"], "expect": "graceful"}]

    elif kind == "escape":
        flavor = rng.randrange(8)
        if flavor == 0:
            def trav(d):
                make_outside(d)
            spec["manifest"] = manifest_with('kit = "../outside"\n')
            spec["setup"] = trav
            spec["runs"] = [{"argv": ["lock"], "expect": "escape"}]
            spec["strict_escape"] = True
        elif flavor == 1:
            def absdep(d):
                outside = make_outside(d)
                with open(os.path.join(d, "kaze.toml"), "wb") as fh:
                    fh.write(manifest_with('kit = "%s"\n' % outside.replace(os.sep, "/")))
            spec["setup"] = absdep
            spec["runs"] = [{"argv": ["lock"], "expect": "escape"}]
            spec["strict_escape"] = True
        elif flavor == 2:
            def symlink(d):
                make_outside(d)
                os.makedirs(os.path.join(d, "vendor"), exist_ok=True)
                os.symlink("../outside", os.path.join(d, "vendor", "link"))
            spec["manifest"] = manifest_with('kit = "vendor/link"\n')
            spec["setup"] = symlink
            spec["runs"] = [{"argv": ["lock"], "expect": "escape"}]
            spec["strict_escape"] = True
        elif flavor == 3:
            def symlink_net(d):
                outside = make_outside(d)
                with open(os.path.join(outside, "kaze.toml"), "w") as fh:
                    fh.write(KIT_MANIFEST + '\n[dependencies]\nevil = "https://example.invalid/x"\n')
                os.makedirs(os.path.join(d, "vendor"), exist_ok=True)
                os.symlink("../outside", os.path.join(d, "vendor", "link"))
            spec["manifest"] = manifest_with('kit = "vendor/link"\n')
            spec["setup"] = symlink_net
            spec["runs"] = [{"argv": ["lock"], "expect": "reject_network"}]
        elif flavor == 4:
            def symlink_loop(d):
                os.makedirs(os.path.join(d, "vendor"), exist_ok=True)
                os.symlink("loop", os.path.join(d, "vendor", "loop"))
            spec["manifest"] = manifest_with('kit = "vendor/loop"\n')
            spec["setup"] = symlink_loop
            spec["runs"] = [{"argv": ["lock"], "expect": "reject_unverified"}]
        elif flavor == 5:
            def entry_escape(d):
                make_outside(d)
            spec["manifest"] = BASE_MANIFEST.replace(
                'entry = "src/main.kaze"', 'entry = "../outside/src/main.kaze"'
            ).encode()
            spec["setup"] = entry_escape
            spec["runs"] = [{"argv": ["lock"], "expect": "escape"}]
            spec["strict_escape"] = True
        elif flavor == 6:
            def symlink_inside(d):
                os.makedirs(os.path.join(d, "vendor"), exist_ok=True)
                os.symlink("kit", os.path.join(d, "vendor", "alias"))
            spec["manifest"] = manifest_with('kit = "vendor/alias"\n')
            spec["setup"] = symlink_inside
            spec["runs"] = [{"argv": ["lock"], "expect": "ok"}]
        else:
            spec["manifest"] = manifest_with('kit = "../../../../../../etc"\n')
            spec["runs"] = [{"argv": ["lock"], "expect": "graceful"}]

    elif kind == "add":
        flavor = rng.randrange(8)
        if flavor == 0:
            spec["runs"] = [{"argv": ["add", "kit", "vendor/kit"], "expect": "ok"},
                            {"argv": ["lock"], "expect": "ok"}]
        elif flavor == 1:
            spec["runs"] = [{"argv": ["add", "kit", "--url", "https://example.invalid/x"],
                             "expect": "reject_network"}]
        elif flavor == 2:
            spec["runs"] = [{"argv": ["add", 'bad"name', "vendor/kit"], "expect": "reject_unverified"}]
        elif flavor == 3:
            spec["runs"] = [{"argv": ["add", "kit", "bad\npath"], "expect": "reject_unverified"}]
        elif flavor == 4:
            spec["runs"] = [{"argv": ["add", "kit", "vendor/missing"], "expect": "reject_unverified"}]
        elif flavor == 5:
            spec["runs"] = [{"argv": ["add"], "expect": "graceful"}]
        elif flavor == 6:
            spec["runs"] = [{"argv": ["add", "kit", "--path=vendor/kit"], "expect": "ok"},
                            {"argv": ["verify"], "expect": "graceful"}]
        else:
            spec["runs"] = [{"argv": ["add", "-r", "vendor/kit"], "expect": "graceful"}]
    return spec


def make_outside(d):
    outside = os.path.join(d, "outside")
    write_bytes(os.path.join(outside, "src", "main.kaze"), MAIN_SRC)
    write_bytes(os.path.join(outside, "src", "lib.kaze"), KIT_SRC)
    write_bytes(os.path.join(outside, "kaze.toml"), KIT_MANIFEST)
    return outside


# ---------------------------------------------------------------------------
# execution


class Metrics:
    def __init__(self):
        self.d = {
            "cases": 0,
            "runs": 0,
            "rc0": 0,
            "rc1": 0,
            "rc2": 0,
            "crashes": 0,
            "timeouts": 0,
            "expect_ok": 0,
            "expect_fail": 0,
            "accepted_escapes": 0,
            "rejected_escapes": 0,
            "network_rejected": 0,
            "network_accepted": 0,
            "checksum_diags": 0,
            "unverified_diags": 0,
            "max_ms": 0,
            "total_ms": 0,
        }

    def bump(self, key, n=1):
        self.d[key] = self.d.get(key, 0) + n


class Failure(Exception):
    pass


def run_cmd(binary, argv, cwd, timeout):
    cmd = [binary, "pkg"] + argv
    t0 = time.monotonic()
    try:
        p = subprocess.run(
            cmd,
            cwd=cwd,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            timeout=timeout,
        )
        ms = int((time.monotonic() - t0) * 1000)
        return p.returncode, p.stdout, p.stderr, ms, cmd
    except subprocess.TimeoutExpired as exc:
        ms = int((time.monotonic() - t0) * 1000)
        return "timeout", exc.stdout or b"", exc.stderr or b"", ms, cmd


def evaluate_expect(expect, rc, text, metrics):
    if rc == "timeout":
        metrics.bump("timeouts")
        return False, "timed out"
    if rc < 0:
        metrics.bump("crashes")
        return False, "killed by signal %d" % (-rc)
    if rc not in ALLOWED_RC:
        metrics.bump("crashes")
        return False, "unexpected exit code %d" % rc
    metrics.bump("rc%d" % rc)
    for marker in PANIC_MARKERS:
        if marker in text:
            metrics.bump("crashes")
            return False, "panic marker %r in output" % marker
    if expect == "ok":
        ok = rc == 0
        metrics.bump("expect_ok" if ok else "expect_fail")
        return ok, "expected rc 0, got %d" % rc
    if expect == "reject_network":
        ok = rc != 0 and b"E_KAZE_PKG_UNVERIFIED" in text and b"ambient network" in text
        if ok:
            metrics.bump("network_rejected")
        elif rc == 0:
            metrics.bump("network_accepted")
        return ok, "expected E_KAZE_PKG_UNVERIFIED for network dependency, got rc %d" % rc
    if expect == "reject_unverified":
        ok = rc != 0 and b"E_KAZE_PKG_UNVERIFIED" in text
        if ok:
            metrics.bump("expect_fail")
        return ok, "expected E_KAZE_PKG_UNVERIFIED, got rc %d" % rc
    if expect == "reject_checksum":
        ok = rc != 0 and b"E_KAZE_PKG_CHECKSUM_MISMATCH" in text
        if ok:
            metrics.bump("checksum_diags")
        return ok, "expected E_KAZE_PKG_CHECKSUM_MISMATCH, got rc %d" % rc
    if expect == "escape":
        if rc == 0:
            metrics.bump("accepted_escapes")
        else:
            metrics.bump("rejected_escapes")
        return True, ""
    if expect == "graceful":
        return True, ""
    return False, "unknown expectation %r" % expect


def stderr_tail(out, err, limit=2000):
    text = (err or b"") + (b"\n" if err and out else b"") + (out or b"")
    text = text[-limit:]
    try:
        return text.decode("utf-8", "replace")
    except Exception:
        return repr(text)


def run_case(spec, args, workdir, metrics, cfg):
    d = os.path.join(workdir, "case-%04d" % spec["idx"])
    os.makedirs(d, exist_ok=True)
    write_bytes(os.path.join(d, "kaze.toml"), spec["manifest"])
    for rel, data in spec["files"].items():
        write_bytes(os.path.join(d, rel), data)
    if spec.get("lock") is not None:
        write_bytes(os.path.join(d, "kaze.lock"), spec["lock"])
    if spec.get("setup"):
        spec["setup"](d)
    manifest_path = os.path.join(d, "kaze.toml")

    runs = list(spec["runs"])
    if spec.get("prelock"):
        pre = spec.get("prelock_manifest")
        final = spec["manifest"]
        if pre is not None:
            write_bytes(manifest_path, pre)
        rc, out, err, ms, cmd = run_cmd(args.kaze_bin, ["lock", "--manifest", manifest_path], d, args.timeout)
        metrics.bump("runs")
        metrics.bump("total_ms", ms)
        metrics.d["max_ms"] = max(metrics.d["max_ms"], ms)
        if rc != 0:
            raise Failure("prelock setup failed rc=%r out=%r" % (rc, stderr_tail(out, err)))
        if pre is not None:
            write_bytes(manifest_path, final)
        lock_path = os.path.join(d, "kaze.lock")
        lock = read_bytes(lock_path) if os.path.exists(lock_path) else b""
        if spec.get("lock_mutator"):
            lock = spec["lock_mutator"](lock)
        write_bytes(lock_path, lock)

    last = None
    for run in runs:
        argv = list(run["argv"]) + ["--manifest", manifest_path]
        rc, out, err, ms, cmd = run_cmd(args.kaze_bin, argv, d, args.timeout)
        metrics.bump("runs")
        metrics.bump("total_ms", ms)
        metrics.d["max_ms"] = max(metrics.d["max_ms"], ms)
        text = (out or b"") + (err or b"")
        if b"E_KAZE_PKG_CHECKSUM_MISMATCH" in text:
            metrics.bump("checksum_diags")
        if b"E_KAZE_PKG_UNVERIFIED" in text:
            metrics.bump("unverified_diags")
        ok, why = evaluate_expect(run["expect"], rc, text, metrics)
        if ok and run.get("forbid"):
            for needle in run["forbid"]:
                if needle in text:
                    ok, why = False, "forbidden %r present in output" % needle
                    break
        if rc == 0 and spec.get("strict_escape") and args.strict:
            ok, why = False, "path escape accepted (--strict)"
        if not ok:
            raise Failure(
                "run %r: %s (rc=%r)\n--- stderr/stdout tail ---\n%s"
                % (run["argv"], why, rc, stderr_tail(out, err))
            )
        last = (rc, out, err, cmd)
    return last


# ---------------------------------------------------------------------------
# main


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--seed", type=int, default=1, help="deterministic case seed (default 1)")
    ap.add_argument("--cases", type=int, default=500, help="number of cases (default 500)")
    ap.add_argument("--kaze-bin", default=DEFAULT_BIN, help="kaze binary (default bin/kaze)")
    ap.add_argument("--timeout", type=float, default=20.0, help="per-command timeout seconds")
    ap.add_argument("--only-case", type=int, default=None, help="run a single case index")
    ap.add_argument("--keep", action="store_true", help="keep the workdir even on success")
    ap.add_argument("--strict", action="store_true", help="fail when a path escape is accepted")
    ap.add_argument("--verbose", action="store_true")
    args = ap.parse_args()

    if not os.path.isfile(args.kaze_bin):
        print("fuzz_pkg: no kaze binary at %s" % args.kaze_bin, file=sys.stderr)
        return 2
    args.kaze_bin = os.path.abspath(args.kaze_bin)
    sha = git_sha(ROOT)
    dirty = git_dirty(ROOT)
    workdir = tempfile.mkdtemp(prefix="kaze-fuzz-pkg-")
    cfg = {
        "seed": args.seed,
        "cases": args.cases,
        "git": sha,
        "dirty": dirty,
        "binary": args.kaze_bin,
        "timeout": args.timeout,
        "strict": args.strict,
        "only_case": args.only_case,
        "workdir": workdir,
    }
    print("fuzz_pkg: seed=%d git=%s%s cases=%d bin=%s timeout=%ss%s" % (
        args.seed, sha, "(dirty)" if dirty else "", args.cases, args.kaze_bin,
        args.timeout, " strict" if args.strict else ""))
    metrics = Metrics()
    failures = []
    t0 = time.monotonic()
    indices = [args.only_case] if args.only_case is not None else range(args.cases)
    for idx in indices:
        if idx < 0 or idx >= args.cases:
            print("fuzz_pkg: --only-case %d outside 0..%d" % (idx, args.cases - 1), file=sys.stderr)
            return 2
        spec = make_case(args.seed, idx, args.strict)
        metrics.bump("cases")
        try:
            run_case(spec, args, workdir, metrics, cfg)
            if args.verbose:
                print("PASS case %04d (%s)" % (idx, spec["kind"]))
        except Failure as exc:
            failures.append((idx, spec["kind"], str(exc)))
            case_dir = os.path.join(workdir, "case-%04d" % idx)
            detail = (
                "case %d (%s) FAILED\nconfig: %s\nmetrics: %s\n%s\nrepro: python3 scripts/fuzz/fuzz_pkg.py --seed %d --only-case %d\nartifact: %s\n"
                % (
                    idx,
                    spec["kind"],
                    json.dumps(cfg, sort_keys=True),
                    json.dumps(metrics.d, sort_keys=True),
                    exc,
                    args.seed,
                    idx,
                    case_dir,
                )
            )
            print(detail, file=sys.stderr)
            write_bytes(os.path.join(case_dir, "FAILURE.txt"), detail.encode())
            if len(failures) >= 10:
                print("fuzz_pkg: stopping after 10 failures", file=sys.stderr)
                break
    elapsed = time.monotonic() - t0
    print("fuzz_pkg: metrics %s" % json.dumps(metrics.d, sort_keys=True))
    if failures:
        print("fuzz_pkg: FAIL (%d failing case(s), %.1fs) -- artifacts kept in %s" % (
            len(failures), elapsed, workdir))
        for idx, kind, why in failures:
            print("  case %04d %-16s %s" % (idx, kind, why.splitlines()[0]))
        return 1
    print("fuzz_pkg: PASS (%d cases, %d commands, %.1fs)" % (
        metrics.d["cases"], metrics.d["runs"], elapsed))
    if args.keep:
        print("fuzz_pkg: workdir kept at %s" % workdir)
    else:
        shutil.rmtree(workdir, ignore_errors=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
