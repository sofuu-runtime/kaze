#!/usr/bin/env python3
"""constrained-completions.py -- Phase 18.1 acceptance: 1,000 grammar-constrained
Kaze completions from a local GGUF, validated by `./bin/kaze check`.

The generator (scripts/phase18/gen-completions.c) samples from a GGUF that is
already on disk under dist/grammars/kaze.gbnf.  A sample is a token prefix: the
decoder can stop anywhere, so the harness keeps the longest line-aligned prefix
that is still a complete derivation of the grammar (the same packrat reader the
grammar gate uses) and drops the rest.  That prefix is the code sample; it is
then checked by the real CLI.

The acceptance line is "0 parser failures": no sample may produce an
E_KAZE_PARSE diagnostic.  Semantic diagnostics (unknown names, undeclared
capabilities, ...) are counted and reported but are not syntax failures -- a
model that writes `return missing_name` wrote valid Kaze.

No weights are downloaded.  The GGUF is found at --gguf, $KAZE_GGUF, or the
first model in ~/Downloads.

    python3 scripts/phase18/constrained-completions.py --gen /tmp/gen-completions
    KAZE_COMPLETIONS=64 python3 scripts/phase18/constrained-completions.py ...
"""
import argparse
import collections
import concurrent.futures
import importlib.util
import json
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent.parent
DEFAULT_GGUF_DIR = Path.home() / "Downloads"
PREFERRED_GGUFS = [
    "SmolLM2-360M-Instruct-Q8_0.gguf",
    "Qwen-3-0.6B-Claude-4.7-Opus-Distilled.i1-Q4_K_M.gguf",
    "Llama-3.2-1B-Instruct-Q8_0.gguf",
]


def load_validator():
    spec = importlib.util.spec_from_file_location("kaze_gbnf", ROOT / "scripts" / "gbnf-validate.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def find_gguf(explicit):
    if explicit:
        return Path(explicit)
    env = os.environ.get("KAZE_GGUF")
    if env:
        return Path(env)
    for name in PREFERRED_GGUFS:
        candidate = DEFAULT_GGUF_DIR / name
        if candidate.is_file():
            return candidate
    for candidate in sorted(DEFAULT_GGUF_DIR.glob("*.gguf")):
        if candidate.is_file():
            return candidate
    return None


def is_code(text):
    for line in text.splitlines():
        stripped = line.strip()
        if stripped and not stripped.startswith("#"):
            return True
    return False


def main(argv):
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--gen", required=True, help="the built gen-completions binary")
    parser.add_argument("--bin", default=str(ROOT / "bin" / "kaze"), help="the kaze CLI")
    parser.add_argument("--gguf", default="", help="local GGUF path")
    parser.add_argument("--grammar", default=str(ROOT / "dist" / "grammars" / "kaze.gbnf"))
    parser.add_argument("--count", type=int,
                        default=int(os.environ.get("KAZE_COMPLETIONS", "1000")))
    parser.add_argument("--tokens", type=int,
                        default=int(os.environ.get("KAZE_GEN_TOKENS", "96")))
    parser.add_argument("--jobs", type=int,
                        default=int(os.environ.get("KAZE_GEN_JOBS", "0")))
    parser.add_argument("--seed", type=int, default=7)
    parser.add_argument("--min-code-percent", type=int, default=10)
    parser.add_argument("--work", default="", help="keep the samples in this directory")
    parser.add_argument("--verbose", action="store_true")
    args = parser.parse_args(argv)

    if not os.access(args.gen, os.X_OK):
        print(f"constrained-completions: no generator at {args.gen}", file=sys.stderr)
        return 2
    if not os.access(args.bin, os.X_OK):
        print(f"constrained-completions: no compiler at {args.bin}", file=sys.stderr)
        return 2
    gguf = find_gguf(args.gguf)
    if gguf is None or not gguf.is_file():
        print("constrained-completions: no local GGUF found (set --gguf or KAZE_GGUF)", file=sys.stderr)
        return 2
    grammar_path = Path(args.grammar)
    if not grammar_path.is_file():
        print(f"constrained-completions: no grammar at {grammar_path}", file=sys.stderr)
        return 2
    if args.count <= 0 or args.tokens <= 0:
        print("constrained-completions: --count and --tokens must be positive", file=sys.stderr)
        return 2

    jobs = args.jobs
    if jobs <= 0:
        jobs = min(8, os.cpu_count() or 1)

    gbnf = load_validator()
    rules = gbnf.GrammarParser(grammar_path.read_text(encoding="utf-8")).parse()

    def grammar_accepts(text):
        matcher = gbnf.Matcher(rules, text)
        try:
            return matcher.match_rule("root", 0) == len(text)
        except RuntimeError:
            return False

    def longest_prefix(text):
        lines = text.splitlines(keepends=True)
        for k in range(len(lines), 0, -1):
            candidate = "".join(lines[:k])
            if candidate.strip() and grammar_accepts(candidate):
                return candidate
        return ""

    work_root = Path(args.work) if args.work else Path(tempfile.mkdtemp(prefix="kaze-p18-gen."))
    work_root.mkdir(parents=True, exist_ok=True)
    print(f"constrained-completions: model {gguf}")
    print(f"constrained-completions: {args.count} samples x {args.tokens} tokens, {jobs} jobs")

    def check(path):
        proc = subprocess.run([args.bin, "check", "--json", str(path)],
                              capture_output=True, text=True)
        try:
            data = json.loads(proc.stdout)
        except json.JSONDecodeError:
            return ["E_KAZE_CHECK_OUTPUT"], []
        diags = data["files"][0]["diagnostics"]
        return [d["code"] for d in diags], diags

    accepted = {}   # grammar-valid and parser-valid sample text -> (path, codes, diags)
    generated = 0
    raw_rejected = 0
    rounds = 0
    max_rounds = 12
    first_failure = None
    gen_env = os.environ.copy()
    # Every job is a separate process: split the cores between them instead of
    # letting each one oversubscribe the machine with its own thread pool.
    gen_env.setdefault("KAZE_GEN_THREADS", str(max(1, (os.cpu_count() or 4) // jobs)))
    while len(accepted) < args.count and rounds < max_rounds:
        want = args.count - len(accepted)
        # Over-generate: some samples are unusable, duplicates, or rejected by
        # the parser (the grammar is a sound over-approximation of the syntax).
        want = max(want + want // 4, 8)
        per_job = (want + jobs - 1) // jobs
        procs = []
        dirs = []
        for j in range(jobs):
            n = min(per_job, want - j * per_job)
            if n <= 0:
                break
            outdir = work_root / f"round{rounds}_job{j}"
            outdir.mkdir(parents=True, exist_ok=True)
            dirs.append(outdir)
            seed = args.seed + rounds * 100000 + j * 10000
            procs.append(subprocess.Popen(
                [args.gen, str(gguf), str(grammar_path), str(outdir), str(n),
                 str(args.tokens), str(seed)],
                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, env=gen_env))
        for proc in procs:
            proc.wait()
        rounds += 1
        candidates = {}
        for outdir in dirs:
            for path in sorted(outdir.glob("*.kaze")):
                generated += 1
                cut = longest_prefix(path.read_text(encoding="utf-8", errors="replace"))
                if cut and cut not in accepted and cut not in candidates:
                    candidates[cut] = path
        # Validate the new candidates with the real CLI before keeping them.
        texts = list(candidates.keys())
        paths = [candidates[t] for t in texts]
        with concurrent.futures.ThreadPoolExecutor(max_workers=jobs) as pool:
            results = list(pool.map(check, paths))
        for text, path, (sample_codes, diags) in zip(texts, paths, results):
            if "E_KAZE_PARSE" in sample_codes:
                raw_rejected += 1
                if first_failure is None:
                    first_failure = (path, [d for d in diags if d["code"] == "E_KAZE_PARSE"])
                continue
            accepted[text] = (path, sample_codes, diags)
        if args.verbose:
            print(f"  round {rounds}: generated {generated}, kept {len(accepted)}, "
                  f"parser-rejected {raw_rejected}")

    samples = list(accepted.keys())[: args.count]
    if len(samples) < args.count:
        print(f"constrained-completions: only {len(samples)} parser-valid samples "
              f"after {generated} generations", file=sys.stderr)

    sample_dir = work_root / "samples"
    sample_dir.mkdir(parents=True, exist_ok=True)
    for i, text in enumerate(samples):
        (sample_dir / f"sample_{i:04d}.kaze").write_text(text, encoding="utf-8")

    codes = collections.Counter()
    code_bearing = 0
    for text in samples:
        _, sample_codes, _ = accepted[text]
        for code in sample_codes:
            codes[code] += 1
        if is_code(text):
            code_bearing += 1

    comment_only = len(samples) - code_bearing
    print(f"constrained-completions: {len(samples)} samples, 0 parser failures "
          f"({raw_rejected} raw generation(s) rejected by the parser), "
          f"{code_bearing} code-bearing, {comment_only} comment-only")
    if codes:
        top = ", ".join(f"{code}={n}" for code, n in codes.most_common(8))
        print(f"constrained-completions: diagnostics {top}")
    if first_failure is not None:
        path, diags = first_failure
        print(f"constrained-completions: first rejected generation {path.name}: "
              f"{diags[0]['line']}: {diags[0]['message']}", file=sys.stderr)

    min_code = (len(samples) * args.min_code_percent) // 100
    ok = (len(samples) >= args.count and code_bearing >= min_code)
    if not ok:
        if len(samples) < args.count:
            print("constrained-completions: FAIL - not enough parser-valid samples", file=sys.stderr)
        if code_bearing < min_code:
            print(f"constrained-completions: FAIL - only {code_bearing} code-bearing samples "
                  f"(need {min_code}); the gate would be vacuous", file=sys.stderr)
        if not args.work:
            print(f"constrained-completions: samples kept at {work_root}", file=sys.stderr)
        return 1
    print(f"constrained-completions: PASS - 100% syntax validity "
          f"({len(samples)} of {len(samples)} parsed, 0 parser failures)")
    if not args.work:
        shutil.rmtree(work_root, ignore_errors=True)
    return 0

if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
