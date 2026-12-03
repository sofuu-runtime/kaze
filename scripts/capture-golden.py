#!/usr/bin/env python3
'''Capture the reference engine's verdict for every corpus file as golden data.

Phase 10 wants the Rust implementation retired. The obstacle is that the Rust engine is
the oracle: 414 tests and every differential harness compare against it. Frozen
verdicts turn that oracle from code into data, so a Rust-free harness can keep checking
the self-hosted compiler against what the reference decided.

    ./scripts/corpus-gen.sh
    ./scripts/capture-golden.py <path-to-reference-binary>

Reads scripts/selftest/corpus.txt -- the same generated list golden-check.sh reads,
so the two cannot disagree about which programs exist. Writes
scripts/selftest/golden/<name>.txt with one line per file:
    ok                      the reference accepts it
    E_KAZE_X,E_KAZE_Y       the diagnostic codes the reference reports
'''
import os, re, subprocess, sys

if len(sys.argv) < 2:
    print('usage: capture-golden.py <reference-binary>', file=sys.stderr)
    sys.exit(2)
ref = sys.argv[1]
root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
out_dir = os.path.join(root, 'scripts', 'selftest', 'golden')
corpus = os.path.join(root, 'scripts', 'selftest', 'corpus.txt')
os.makedirs(out_dir, exist_ok=True)

if not os.path.exists(corpus):
    print('capture-golden: missing %s; run scripts/corpus-gen.sh' % corpus, file=sys.stderr)
    sys.exit(2)

CODE = re.compile(r'(E_[A-Z_]+)')
with open(corpus) as fh:
    files = [line.strip() for line in fh if line.strip()]

captured = 0
names = set()
for rel in files:
    path = os.path.join(root, rel)
    if not os.path.isfile(path):
        print('capture-golden: corpus entry missing: %s' % rel, file=sys.stderr)
        sys.exit(1)
    name = os.path.basename(path)[:-5]
    if name in names:
        print('capture-golden: duplicate basename %s' % name, file=sys.stderr)
        sys.exit(1)
    names.add(name)
    r = subprocess.run([ref, 'check', path], capture_output=True, text=True)
    text = (r.stdout or '') + (r.stderr or '')
    codes = []
    for c in CODE.findall(text):
        if c not in codes:
            codes.append(c)
    if codes:
        verdict = ','.join(codes)
    elif r.returncode == 0 and 'check: ok' in text:
        verdict = 'ok'
    else:
        verdict = 'crash(rc=%d)' % r.returncode
    with open(os.path.join(out_dir, name + '.txt'), 'w') as fh:
        fh.write(verdict + '\n')
    captured += 1

print('capture-golden: %d verdicts written to scripts/selftest/golden/' % captured)
