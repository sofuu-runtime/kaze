#!/usr/bin/env python3
'''lib-dep-gate.py -- every `use` in lib/, tests/ and examples/ resolves, and
every lib/*.kaze is imported by something or carries a dated waiver.

The gate resolves paths with the same rules as compiler/module.kaze:
`./x` and `../x` are relative to the importing file, `std/x` searches the
ancestors' lib/ directories and the standard install directories, and `@/x`
is relative to the nearest project root.

    python3 scripts/lib-dep-gate.py            # check
    python3 scripts/lib-dep-gate.py --list     # print the resolved import graph

A module that nothing imports is dead weight unless it is named in
scripts/lib-dep.waivers with the date and the reason. The waiver is data, not a
silent skip: a malformed or undated entry fails the gate.
'''
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
WAIVERS = os.path.join(ROOT, 'scripts', 'lib-dep.waivers')
USE = re.compile(r'^\s*use\s+"([^"]+)"')
DATE = re.compile(r'^\d{4}-\d{2}-\d{2}$')


def with_extension(name):
    if name.endswith('.kaze'):
        return name
    return name + '.kaze'


def normalize(path):
    return os.path.normpath(path)


def dirname(path):
    d = os.path.dirname(path)
    return d if d else '.'


def project_root(start):
    explicit = os.environ.get('KAZE_PROJECT_ROOT', '')
    if explicit:
        return normalize(explicit)
    d = start
    while True:
        if os.path.isfile(os.path.join(d, 'kaze.toml')):
            return d
        parent = os.path.dirname(d)
        if parent == d:
            return ''
        d = parent


def std_candidates(name, from_dir):
    out = []
    explicit = os.environ.get('KAZE_STD_DIR', '')
    if explicit:
        out.append(os.path.join(explicit, name))
    d = from_dir
    guard = 0
    while guard < 64:
        out.append(os.path.join(d, 'lib', name))
        out.append(os.path.join(d, 'kaze', 'lib', name))
        if d in ('.', '/', ''):
            break
        d = dirname(d)
        guard += 1
    out.append(os.path.join('lib', name))
    out.append(os.path.join('/usr/local/share/kaze/std', name))
    out.append(os.path.join('/usr/share/kaze/std', name))
    return out


def resolve(spec, from_dir):
    if not spec:
        return ''
    if spec.startswith('std/'):
        name = with_extension(spec[4:])
        for cand in std_candidates(name, from_dir):
            if os.path.isfile(cand):
                return normalize(cand)
        return ''
    if spec.startswith('@/'):
        root = project_root(from_dir)
        if not root:
            return ''
        return normalize(os.path.join(root, with_extension(spec[2:])))
    direct = normalize(os.path.join(from_dir, spec))
    if os.path.isfile(direct):
        return direct
    extended = normalize(os.path.join(from_dir, with_extension(spec)))
    if os.path.isfile(extended):
        return extended
    return ''


def source_files():
    for top in ('lib', 'tests', 'examples'):
        base = os.path.join(ROOT, top)
        if not os.path.isdir(base):
            continue
        for d, dirs, files in os.walk(base):
            dirs.sort()
            if top == 'tests' and d == base and 'neg' in dirs:
                dirs.remove('neg')
            for f in sorted(files):
                if f.endswith('.kaze'):
                    yield os.path.join(d, f)


def uses_of(path):
    with open(path, encoding='utf-8', errors='replace') as fh:
        for line in fh:
            m = USE.match(line)
            if m:
                yield m.group(1)


def waivers():
    entries = {}
    if not os.path.isfile(WAIVERS):
        return entries
    with open(WAIVERS, encoding='utf-8') as fh:
        for n, line in enumerate(fh, 1):
            line = line.strip()
            if not line or line.startswith('#'):
                continue
            parts = line.split(None, 2)
            if len(parts) < 3 or not DATE.match(parts[1]):
                fail('scripts/lib-dep.waivers:%d: expected "<module> YYYY-MM-DD <reason>"' % n)
                continue
            entries[parts[0]] = (parts[1], parts[2])
    return entries


def main(argv):
    failures = 0
    imports = {}
    imported = set()
    for path in source_files():
        rel = os.path.relpath(path, ROOT)
        from_dir = os.path.dirname(rel) or '.'
        for spec in uses_of(path):
            target = resolve(spec, from_dir)
            if not target:
                fail('%s: use "%s" does not resolve' % (rel, spec))
                failures += 1
                continue
            target_rel = os.path.relpath(os.path.abspath(target), ROOT)
            imports.setdefault(rel, []).append((spec, target_rel))
            imported.add(target_rel)

    if '--list' in argv:
        for src in sorted(imports):
            for spec, target in imports[src]:
                print('%s -> %s' % (src, target))
        return 0 if failures == 0 else 1

    waived = waivers()
    libs = sorted(os.path.relpath(p, ROOT) for p in source_files()
                  if os.path.relpath(p, ROOT).startswith('lib' + os.sep))
    for rel in libs:
        if rel in imported or rel in waived:
            continue
        fail('%s is not imported by lib/, tests/ or examples/ and has no dated waiver' % rel)
        failures += 1
    for name in waived:
        if name not in libs:
            fail('scripts/lib-dep.waivers names %s, which is not a lib module' % name)
            failures += 1

    if failures:
        print('lib-dep-gate: %d problem(s)' % failures, file=sys.stderr)
        return 1
    covered = len(set(libs) & (set(waived) | imported))
    print('lib-dep-gate: %d imports resolve; %d of %d modules are imported or waived'
          % (sum(len(v) for v in imports.values()), covered, len(libs)))
    return 0


def fail(msg):
    print('FAIL  ' + msg, file=sys.stderr)


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
