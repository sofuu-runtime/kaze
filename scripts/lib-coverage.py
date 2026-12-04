#!/usr/bin/env python3
"""lib-coverage.py -- every library module must be imported by a checked test.

A-4 found 23 of 45 modules with no suite. Most of them are hardware drivers whose
suite lives under tests/hw and is run by the board simulator, so a gate that only
looked at tests/stdlib kept reporting them as untested. This gate looks at every
test under tests/, maps each lib/*.kaze module to the tests that import it, and
runs `kaze check` on one representative importer per module. It never writes to
tests/: the corpus is an input.

    python3 scripts/lib-coverage.py
    KAZE_BIN=/path/to/kaze python3 scripts/lib-coverage.py

Exit 0 when every module is covered and checks, 1 otherwise.
"""
import glob
import os
import re
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
KAZE = os.environ.get("KAZE_BIN", os.path.join(ROOT, "bin", "kaze"))


def module_imports(path):
    """Return the library module names a test imports."""
    try:
        text = open(path, encoding="utf-8", errors="replace").read()
    except OSError as exc:
        print("lib-coverage: cannot read %s: %s" % (path, exc), file=sys.stderr)
        return set()
    # use "./../../lib/x.kaze", use "lib/x.kaze", use "std/x.kaze"
    return set(re.findall(r'use\s+"[^"]*?(?:lib|std)/([A-Za-z0-9_]+)\.kaze"', text))


def main():
    modules = sorted(os.path.basename(p)[:-5] for p in glob.glob(os.path.join(ROOT, "lib", "*.kaze")))
    tests = sorted(glob.glob(os.path.join(ROOT, "tests", "**", "*.kaze"), recursive=True))
    if not modules:
        print("lib-coverage: no lib/*.kaze modules found", file=sys.stderr)
        return 2
    if not tests:
        print("lib-coverage: no tests/**/*.kaze files found", file=sys.stderr)
        return 2

    cover = {m: [] for m in modules}
    for test in tests:
        for name in module_imports(test):
            if name in cover:
                cover[name].append(test)

    uncovered = [m for m in modules if not cover[m]]
    for m in uncovered:
        print("lib-coverage: UNCOVERED lib/%s.kaze has no test import" % m, file=sys.stderr)

    checked = 0
    failures = 0
    if uncovered:
        failures += len(uncovered)
    elif not os.access(KAZE, os.X_OK):
        print("lib-coverage: no compiler at %s; coverage mapped but not checked" % KAZE, file=sys.stderr)
        return 2
    else:
        for m in modules:
            probe = cover[m][0]
            proc = subprocess.run([KAZE, "check", probe], cwd=ROOT,
                                  capture_output=True, text=True)
            checked += 1
            if proc.returncode != 0 or "E_KAZE" in proc.stdout + proc.stderr:
                print("lib-coverage: FAIL lib/%s.kaze via %s" %
                      (m, os.path.relpath(probe, ROOT)), file=sys.stderr)
                tail = (proc.stdout + proc.stderr).strip().splitlines()[-3:]
                for line in tail:
                    print("    " + line, file=sys.stderr)
                failures += 1

    print("lib-coverage: %d modules, %d covered, %d checked, %d failures" %
          (len(modules), len(modules) - len(uncovered), checked, failures))
    return 0 if failures == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
