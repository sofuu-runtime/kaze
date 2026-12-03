#!/usr/bin/env python3
"""Unit literals mean the same number in both emitters.

`bc_unit_scale` and the C emitter used to disagree: the bytecode writer
normalised `2 km` to 2000 while the C path emitted 2. The angle table had its
own split (degrees were not folded, radians were multiplied by 180/pi, and a
second conversion ran in bc_trig_args). This gate checks three things against
one fixture:

  * `kaze check` accepts it;
  * the emitted C, compiled and run, agrees with the expected values written
    as plain-number expressions inside the program;
  * the bytecode constant pool contains each expected normalised value, so a
    table that only the VM reads cannot drift.

Usage:
    python3 scripts/unit-check.py
Environment:
    KAZE_BIN   compiler to test (default: build dist/kaze.c into a temp dir)
    CC         C compiler (default: cc)
"""
import math
import os
import shutil
import struct
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
FIXTURE = os.path.join(ROOT, "tests", "fixtures", "units.kaze")
CC = os.environ.get("CC", "cc")

# The independent table: unit spelling -> (scale, offset). It is deliberately
# not read from compiler/*.kaze.
SCALE = {
    "m": 1.0, "meters": 1.0,
    "km": 1000.0, "kilometers": 1000.0,
    "cm": 0.01, "centimeters": 0.01,
    "mm": 0.001, "millimeters": 0.001,
    "s": 1.0, "seconds": 1.0,
    "ms": 0.001, "milliseconds": 0.001,
    "h": 3600.0, "hours": 3600.0,
    "min": 60.0, "minutes": 60.0,
    "kg": 1.0, "kilograms": 1.0,
    "g": 0.001, "gram": 0.001, "grams": 0.001,
    "C": None, "Celsius": None, "celsius": None,
    "K": 1.0, "Kelvin": 1.0,
    "Pa": 1.0, "Pascal": 1.0,
    "mbar": 100.0, "millibars": 100.0,
    "hPa": 100.0, "hectopascals": 100.0,
    "A": 1.0, "ampere": 1.0,
    "m/s": 1.0, "m/s2": 1.0, "km/h": 1000.0 / 3600.0,
    "degrees": math.pi / 180.0, "degree": math.pi / 180.0, "deg": math.pi / 180.0,
    "radians": 1.0, "radian": 1.0, "rad": 1.0,
    "%": 1.0,
}
OFFSET = {"C": 273.15, "Celsius": 273.15, "celsius": 273.15}

# (raw literal, unit) pairs used by the fixture, and therefore the values its
# constant pool must contain. The plain-number expression in the fixture is
# the C-side expectation; this is the independent one.
WANT = [
    (7.0, "km"),
    (13.0, "cm"),
    (17.0, "mm"),
    (19.0, "m"),
    (29.0, "km/h"),
    (23.0, "h"),
    (31.0, "min"),
    (37.0, "ms"),
    (41.0, "g"),
    (43.0, "mbar"),
    (47.0, "hPa"),
    (53.0, "Celsius"),
    (59.0, "degrees"),
    (61.0, "radians"),
    (67.0, "%"),
    (71.0, "m/s"),
    (73.0, "m/s2"),
    (90.0, "degrees"),
]


def expected(raw, unit):
    if unit in OFFSET:
        return raw + OFFSET[unit]
    return raw * SCALE[unit]


def run(cmd, **kw):
    return subprocess.run(cmd, capture_output=True, text=True, **kw)


def build_compiler(tmp):
    if os.environ.get("KAZE_BIN"):
        path = os.environ["KAZE_BIN"]
        if not os.access(path, os.X_OK):
            sys.exit("unit-check: KAZE_BIN=%s is not executable" % path)
        return path
    path = os.path.join(tmp, "kaze")
    r = run([CC, "-O2", "-w", "-I", os.path.join(ROOT, "dist"),
             os.path.join(ROOT, "dist", "kaze.c"),
             os.path.join(ROOT, "dist", "kaze_rt.c"),
             "-lm", "-o", path])
    if r.returncode != 0:
        sys.stderr.write("unit-check: could not build the compiler from dist/\n")
        sys.stderr.write((r.stderr or "")[:800])
        sys.exit(2)
    return path


def text_field(buf, pos):
    n = struct.unpack_from("<I", buf, pos)[0]
    pos += 4
    return buf[pos:pos + n].decode("utf-8", "replace"), pos + n


def constants(module):
    if module[:8] != b"KAZEBC1\0":
        raise ValueError("not a KAZE module")
    pos = 8
    pos += 2  # format
    _, pos = text_field(module, pos)  # root origin
    needs = struct.unpack_from("<I", module, pos)[0]
    pos += 4
    for _ in range(needs):
        _, pos = text_field(module, pos)
    count = struct.unpack_from("<I", module, pos)[0]
    pos += 4
    out = []
    for _ in range(count):
        tag = module[pos]
        pos += 1
        if tag == 0:
            out.append(struct.unpack_from("<d", module, pos)[0])
            pos += 8
        elif tag == 1:
            _, pos = text_field(module, pos)
        elif tag == 2:
            pos += 1
        else:
            raise ValueError("unknown constant tag %d" % tag)
    return out


def close(a, b):
    return abs(a - b) <= 1e-9 * max(1.0, abs(a), abs(b))


def main():
    if not os.path.isfile(FIXTURE):
        sys.exit("unit-check: %s is missing" % FIXTURE)
    tmp = tempfile.mkdtemp(prefix="kaze-unit-")
    try:
        kaze = build_compiler(tmp)

        r = run([kaze, "check", FIXTURE])
        if r.returncode != 0 or "check: ok" not in r.stdout or "E_KAZE" in r.stdout:
            sys.stderr.write("unit-check: the fixture does not check\n")
            sys.stderr.write(r.stdout + r.stderr)
            return 1

        r = run([kaze, "emit-c", FIXTURE])
        if r.returncode != 0 or not r.stdout:
            sys.stderr.write("unit-check: emit-c refused the fixture\n")
            sys.stderr.write(r.stdout + r.stderr)
            return 1
        cpath = os.path.join(tmp, "units.c")
        binary = os.path.join(tmp, "units")
        open(cpath, "w").write(r.stdout)
        r = run([CC, "-std=c99", "-O1", "-w", "-I", os.path.join(ROOT, "dist"),
                 cpath, os.path.join(ROOT, "dist", "kaze_rt.c"),
                 "-lm", "-o", binary])
        if r.returncode != 0:
            sys.stderr.write("unit-check: the emitted C did not build\n")
            sys.stderr.write((r.stderr or "")[:1200])
            return 1
        r = run([binary])
        if r.stdout.strip() != "0":
            sys.stderr.write("unit-check: the C program returned %r (expected 0)\n"
                             % r.stdout.strip())
            sys.stderr.write(r.stderr[:800])
            return 1

        r = run([kaze, "compile", FIXTURE])
        if r.returncode != 0:
            sys.stderr.write("unit-check: compile refused the fixture\n")
            sys.stderr.write(r.stdout + r.stderr)
            return 1
        module = bytes.fromhex("".join(r.stdout.split()))
        pool = constants(module)

        missing = []
        for raw, unit in WANT:
            want = expected(raw, unit)
            if not any(close(v, want) for v in pool):
                missing.append("%g %s (= %r)" % (raw, unit, want))
        if missing:
            sys.stderr.write("unit-check: the constant pool is missing:\n")
            for m in missing:
                sys.stderr.write("  " + m + "\n")
            return 1

        print("unit-check: %d unit literals agree in C and bytecode" % len(WANT))
        return 0
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
