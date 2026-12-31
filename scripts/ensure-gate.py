#!/usr/bin/env python3
"""ensure-gate.py -- a postcondition ratchet for record/list results (A-6).

The audit found 2,194 routines and 15 ensure clauses. Requiring a postcondition
on every existing routine at once would mean inventing 500 meaningless
contracts, so this gate ratchets instead: every routine that returns a record or
a list is recorded in scripts/ensure-baseline.txt on the day the gate landed.
A routine not in that baseline must declare an ensure clause. The baseline only
shrinks; gaining an ensure makes its entry stale, which `--check` reports until
the entry is removed.

    python3 scripts/ensure-gate.py --check
    KAZE_ENSURE_BASELINE_REASON="why" python3 scripts/ensure-gate.py --update-baseline

The baseline is a dated waiver, not a silent skip. It never rewrites itself
without the reason in the environment.
"""
import argparse
import datetime
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BASELINE = os.path.join(ROOT, "scripts", "ensure-baseline.txt")
DECL = re.compile(
    r"^(action|routine|func|fiber|filter|test)\s+(\w+)\s*\(.*\)\s*"
    r"(?:->\s*([^\n:]+?))?\s*:\s*$")
TOP = re.compile(
    r"^(action|routine|func|fiber|filter|test|record|when|every|use|needs|pub)\b")
CONTRACT = re.compile(r"^\s*ensure\b")


def source_files():
    for sub in ("compiler", "lib"):
        for name in sorted(os.listdir(os.path.join(ROOT, sub))):
            if not name.endswith(".kaze") or name == "kaze_self.kaze":
                continue
            yield os.path.join(ROOT, sub, name)


def routines():
    """Yield (key, path, name, return_type, has_ensure) for record/list results."""
    for path in source_files():
        rel = os.path.relpath(path, ROOT).replace(os.sep, "/")
        lines = open(path, encoding="utf-8", errors="replace").read().splitlines()
        i = 0
        while i < len(lines):
            m = DECL.match(lines[i])
            if not m:
                i += 1
                continue
            ret = (m.group(3) or "").strip()
            if not (ret == "list" or (ret[:1].isupper() and not ret.startswith("List"))):
                i += 1
                continue
            body = []
            j = i + 1
            while j < len(lines):
                if TOP.match(lines[j]) and not lines[j][:1].isspace():
                    break
                body.append(lines[j])
                j += 1
            has = any(CONTRACT.match(line) for line in body)
            yield "%s::%s" % (rel, m.group(2)), rel, m.group(2), ret, has
            i = j


def current():
    missing, ok = set(), 0
    total = 0
    for key, _rel, _name, _ret, has in routines():
        total += 1
        if has:
            ok += 1
        else:
            missing.add(key)
    return total, ok, missing


def read_baseline():
    if not os.path.isfile(BASELINE):
        return set()
    out = set()
    for line in open(BASELINE, encoding="utf-8"):
        line = line.strip()
        if not line or line.startswith("#"):
            continue
        path = line.split("::", 1)[0]
        # Archived Plan 35 units are no longer in compiler/; ignore those
        # dated keys so --check reports the live tree only.
        if path.startswith("archive/") or not os.path.isfile(os.path.join(ROOT, path)):
            continue
        out.add(line)
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--check", action="store_true")
    ap.add_argument("--update-baseline", action="store_true")
    args = ap.parse_args()
    total, ok, missing = current()

    if args.update_baseline:
        reason = os.environ.get("KAZE_ENSURE_BASELINE_REASON", "").strip()
        if not reason:
            print("ensure-gate: set KAZE_ENSURE_BASELINE_REASON to record why the "
                  "baseline is being written", file=sys.stderr)
            return 2
        with open(BASELINE, "w", encoding="utf-8") as fh:
            fh.write("# ensure-baseline.txt -- routines returning a record or list\n")
            fh.write("# without an ensure clause, frozen on %s.\n" %
                     datetime.date.today().isoformat())
            fh.write("# Reason: %s\n" % reason)
            fh.write("# Format: <path>::<routine>. Remove an entry when the routine gains an ensure.\n")
            for key in sorted(missing):
                fh.write(key + "\n")
        print("ensure-gate: baseline written (%d entries); %d of %d routines carry an ensure" %
              (len(missing), ok, total))
        return 0

    baseline = read_baseline()
    new = missing - baseline
    stale = baseline - missing
    for key in sorted(new):
        print("ensure-gate: NEW %s returns a record/list with no ensure clause" % key,
              file=sys.stderr)
    for key in sorted(stale):
        print("ensure-gate: STALE %s now has an ensure; remove it from the baseline" % key,
              file=sys.stderr)
    print("ensure-gate: %d routines return a record/list, %d carry an ensure, "
          "%d in the dated baseline, %d new, %d stale" %
          (total, ok, len(baseline), len(new), len(stale)))
    return 0 if not new and not stale else 1


if __name__ == "__main__":
    sys.exit(main())
