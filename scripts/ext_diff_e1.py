#!/usr/bin/env python3
"""Differential check of Plan 36 E1 modules against CPython."""
import csv
import datetime
import io
import os
import posixpath
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
KAZE = os.environ.get("KAZE", os.path.join(ROOT, "bin", "kaze"))


def info_lines(text: str):
    out = []
    cur = None
    for ln in text.splitlines():
        if ln.startswith("[info] "):
            if cur is not None:
                out.append(cur)
            cur = ln[7:]
        elif ln.startswith("[log] "):
            if cur is not None:
                out.append(cur)
            cur = ln[6:]
        elif cur is not None:
            if ln.strip() == "0" and cur != "":
                continue
            cur += "\n" + ln
    if cur is not None:
        out.append(cur)
    return out


def run_kaze(src: str) -> str:
    with tempfile.TemporaryDirectory() as td:
        path = os.path.join(td, "probe.kaze")
        with open(path, "w", encoding="utf-8") as fh:
            fh.write(src)
        proc = subprocess.run(
            [KAZE, "run", path],
            cwd=ROOT,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        if proc.returncode != 0:
            raise SystemExit(
                "ext_diff_e1: kaze run failed (%d)\n%s\n%s"
                % (proc.returncode, proc.stdout, proc.stderr)
            )
        return proc.stdout + proc.stderr


def check_path() -> int:
    cases = [
        ("a/b/../c", posixpath.normpath("a/b/../c")),
        ("/a/b/../c", posixpath.normpath("/a/b/../c")),
        ("a/./b", posixpath.normpath("a/./b")),
    ]
    src = ['needs log', 'use "%s/lib/path.kaze"' % ROOT.replace("\\", "/")]
    src.append("action main() -> num:")
    for raw, _want in cases:
        src.append('    log.info(path_normalize("%s"))' % raw)
    src.append("    return 0")
    got_lines = info_lines(run_kaze("\n".join(src) + "\n"))
    fails = 0
    if len(got_lines) < len(cases):
        print("path: expected %d log lines, got %r" % (len(cases), got_lines))
        return 1
    for (raw, want), got in zip(cases, got_lines):
        if got != want:
            print("path mismatch %r: kaze=%r python=%r" % (raw, got, want))
            fails += 1
    return fails


def check_csv() -> int:
    sample = 'a,b\n"c,d",e\n'
    py_rows = list(csv.reader(io.StringIO(sample)))
    src = '''needs log
use "%s/lib/csv.kaze"
action main() -> num:
    let rows = [["a", "b"], ["c,d", "e"]]
    log.info(csv_format(rows))
    return 0
''' % ROOT.replace("\\", "/")
    got_lines = info_lines(run_kaze(src))
    buf = io.StringIO()
    csv.writer(buf, lineterminator="\n").writerows(py_rows)
    py = buf.getvalue().strip()
    kz = "\n".join(got_lines).strip()
    if kz != py:
        print("csv mismatch kaze=%r python=%r" % (kz, py))
        return 1
    return 0


def check_datetime() -> int:
    want = datetime.datetime.utcfromtimestamp(1700000000).strftime("%Y-%m-%dT%H:%M:%SZ")
    src = '''needs log
use "%s/lib/datetime.kaze"
action main() -> num:
    log.info(dt_format_iso(dt_from_unix(1700000000)))
    return 0
''' % ROOT.replace("\\", "/")
    got_lines = info_lines(run_kaze(src))
    got = got_lines[0] if got_lines else ""
    if got != want:
        print("datetime mismatch kaze=%r python=%r" % (got, want))
        return 1
    parsed = datetime.datetime.strptime(got, "%Y-%m-%dT%H:%M:%SZ")
    if int(parsed.replace(tzinfo=datetime.timezone.utc).timestamp()) != 1700000000:
        print("datetime unix mismatch")
        return 1
    return 0


def check_toml() -> int:
    try:
        import tomllib
        loads = tomllib.loads
    except ImportError:
        try:
            import tomli
            loads = tomli.loads
        except ImportError:
            loads = None
    doc = 'name = "kaze"\n'
    py_name = loads(doc)["name"] if loads is not None else "kaze"
    src = '''needs log
use "%s/lib/toml.kaze"
action main() -> num:
    let d = toml_parse("name = \\"kaze\\"\\n")
    log.info(toml_get_str(d, "name", ""))
    return 0
''' % ROOT.replace("\\", "/")
    got_lines = info_lines(run_kaze(src))
    got = got_lines[0] if got_lines else ""
    if got != py_name:
        print("toml mismatch kaze=%r python=%r" % (got, py_name))
        return 1
    return 0


def main() -> int:
    fails = 0
    fails += check_path()
    fails += check_csv()
    fails += check_datetime()
    fails += check_toml()
    if fails:
        print("ext_diff_e1: %d failure(s)" % fails)
        return 1
    print("ext_diff_e1: path/csv/datetime/toml match CPython")
    return 0


if __name__ == "__main__":
    sys.exit(main())
