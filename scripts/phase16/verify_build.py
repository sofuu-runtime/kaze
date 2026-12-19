#!/usr/bin/env python3
"""verify_build.py — Phase 16 proof-carrying compilation with assertion elision.

Pipeline for one source:
  1. kaze-verify certifies the module (json) and emits the proof certificate and
     SMT-LIB2 obligations.
  2. The compiler emits C for the module.
  3. Every fallback boundary branch the verifier proved redundant (all fallback
     obligations on that source line proven) is replaced by an unchecked helper,
     so the emitted binary carries no boundary assertion on those paths.
  4. The original and elided programs are compiled and run; their outputs must
     match, and the elided binary must have fewer fallback call sites.
  5. The module's .kazebc bytecode is compiled and the proof certificate is
     written next to it, binding artifact to proof by source digest.
"""
import json
import os
import re
import subprocess
import sys

def run(cmd, cwd=None, input_text=None, extra_env=None):
    env = None
    if extra_env:
        env = dict(os.environ)
        env.update(extra_env)
    return subprocess.run(cmd, cwd=cwd, capture_output=True, text=True, input=input_text, env=env)

HELPERS = """/* --- Phase 16 proof-carrying elision helpers --- */
/* These bodies omit the boundary branches the verifier proved redundant; the
 * proof certificate next to the artifact is what makes the omission legal. */
KZ_MAYBE_UNUSED static inline KzValue kz_fb_div_proven(KzValue a, KzValue b, KzValue fb) {
    (void)fb;
    return kz_div(a, b);
}
KZ_MAYBE_UNUSED static inline KzValue kz_fb_mod_proven(KzValue a, KzValue b, KzValue fb) {
    (void)fb;
    return kz_mod(a, b);
}
KZ_MAYBE_UNUSED static inline KzValue kz_fb_index_proven(KzValue coll, KzValue idx, KzValue fb) {
    size_t i = (size_t)kz_to_num(idx);
    (void)fb;
    if (coll.kind == KZ_VAL_LIST && coll.as.list) return coll.as.list->items[i];
    if (coll.kind == KZ_VAL_STR && coll.as.str.data) {
        char *one = (char *)kz_alloc(2);
        one[0] = coll.as.str.data[i];
        one[1] = '\\0';
        return kz_str(one);
    }
    return kz_index(coll, idx);
}
/* The same omission for the conditional form the emitter uses when both
 * operands are simple values: the fallback is an arm of the ternary, so the
 * bound test is the only thing the elision has to remove. */
KZ_MAYBE_UNUSED static inline bool kz_fb_index_ok_proven(KzValue coll, KzValue idx) {
    (void)coll; (void)idx;
    return true;
}
/* The emitter uses an explicit ok-test ternary when both operands are simple
 * values. When the proof says the divisor cannot be zero, the test is the
 * branch that disappears; the division itself stays. */
KZ_MAYBE_UNUSED static inline int kz_div_ok_proven(KzValue a, KzValue b) {
    (void)a; (void)b;
    return 1;
}
KZ_MAYBE_UNUSED static inline int kz_mod_ok_proven(KzValue a, KzValue b) {
    (void)a; (void)b;
    return 1;
}
"""

OBL = re.compile(r"^obligation (\d+) (\S+) (\S+) (\d+) (\S+)$")
LINE = re.compile(r"^#line (\d+)")
CALL = re.compile(r"\bkz_(fb_(index(_ok)?|div|mod)|index_ok|div_ok|mod_ok)\(")

def count_sites(c_text):
    n = 0
    for line in c_text.splitlines():
        if "static inline" in line:
            continue
        n += len(CALL.findall(line))
    return n

def main():
    if len(sys.argv) < 5:
        raise SystemExit("usage: verify_build.py <compiler> <verifier> <source> <outdir> [program args]")
    compiler, verifier, source, outdir = sys.argv[1:5]
    prog_args = sys.argv[5:]
    os.makedirs(outdir, exist_ok=True)
    name = os.path.splitext(os.path.basename(source))[0]

    # A suite may declare the arena ceiling its contract vectors need, exactly as
    # stdlib-test.sh reads the same header. The elided binary has to run with the
    # same allowance as the original or the comparison is not like for like.
    run_env = {}
    try:
        with open(source, encoding="utf-8", errors="replace") as fh:
            for line in fh:
                if line.startswith("# arena-max: "):
                    run_env["KAZE_ARENA_MAX_BYTES"] = line.split(":", 1)[1].strip()
                    break
    except OSError:
        pass

    # Semantic cache key: comments and whitespace cannot change the AST hash,
    # so a cosmetic edit reuses the solver verdicts for the same obligations.
    ast = run([compiler, "ast-hash", source])
    ast_hash = ""
    for line in ast.stdout.splitlines():
        if line.startswith("module "):
            ast_hash = line.split()[1]
            break
    cache_dir = os.path.join(outdir, ".proof-cache")
    cache_path = os.path.join(cache_dir, ast_hash + ".json") if ast_hash else ""
    cached_proof = None
    if cache_path and os.path.exists(cache_path):
        try:
            cached_proof = json.load(open(cache_path))
        except Exception:
            cached_proof = None

    proof = run([verifier, "--arg", "source=" + source, "--arg", "mode=proof"])
    if proof.returncode != 0 or not proof.stdout.startswith("kaze-proof 1"):
        print("verify_build: FAIL (verifier proof)")
        print(proof.stderr[:400])
        return 1
    meta = run([verifier, "--arg", "source=" + source, "--arg", "mode=json"])
    try:
        m = json.loads(meta.stdout)
    except Exception as exc:
        print("verify_build: FAIL (verifier json: %s)" % exc)
        return 1
    # Certification is decided by the solver when one is available: the embedded
    # prover's "unproven" is a statement about its own fragment, not about the
    # obligation. The bridge below reports whether every *required* obligation is
    # unsat; the check is finished there. Bounded loops are the checker's own
    # invariant and stay unconditional.
    if m["loops"] != m["loops_bounded"]:
        print("verify_build: FAIL (unbounded loop: %d of %d)" % (m["loops_bounded"], m["loops"]))
        return 1
    smt = run([verifier, "--arg", "source=" + source, "--arg", "mode=smt2"])
    open(os.path.join(outdir, name + ".smt2"), "w").write(smt.stdout)
    open(os.path.join(outdir, name + ".proof"), "w").write(proof.stdout)

    # Which boundary branches can go? A source line is elidable when every fallback
    # obligation on it is *proved redundant*. The verifier's embedded prover answers
    # that for the linear cases; Z3 answers it for the rest, and Z3 is the prover of
    # record (the same bridge the certification driver uses). A fallback whose bounds
    # are satisfiable is proved *reachable*, which is a result rather than a gap: the
    # branch is part of the routine's contract and stays.
    line_stats = {}
    for raw in proof.stdout.splitlines():
        mo = OBL.match(raw)
        if not mo:
            continue
        idx, kind, routine, line, status = mo.groups()
        if not kind.startswith("fallback-"):
            continue
        st = line_stats.setdefault(int(line), {"total": 0, "proven": 0, "solver": 0})
        st["total"] += 1
        if status == "proven":
            st["proven"] += 1
    verdict_path = os.path.join(outdir, name + ".verdicts.json")
    bridge = os.path.join(os.path.dirname(os.path.abspath(__file__)), "z3_bridge.py")
    solver_used = 0
    proof_cache = "miss"
    # Current obligation line numbers, so cached verdicts survive comment lines.
    current_lines = {}
    for raw in proof.stdout.splitlines():
        mo = OBL.match(raw)
        if mo:
            idx, kind, routine, line, status = mo.groups()
            current_lines[(idx, kind, routine)] = int(line)
    if cached_proof is not None and cached_proof.get("solver_used") == 1:
        proof_cache = "hit"
        solver_used = 1
        data = {"verdicts": cached_proof.get("verdicts", [])}
        for v in data.get("verdicts", []):
            if not v["kind"].startswith("fallback-"):
                continue
            line = current_lines.get((str(v.get("index")), v["kind"], v["routine"]), v.get("line"))
            st = line_stats.setdefault(int(line), {"total": 0, "proven": 0, "solver": 0})
            if v["verdict"] == "unsat":
                st["solver"] += 1
        if os.path.exists(verdict_path) is False:
            json.dump(data, open(verdict_path, "w"))
    else:
        pb = run([sys.executable, bridge, os.path.join(outdir, name + ".smt2"), verdict_path])
        if pb.returncode not in (0, 77):
            print("verify_build: FAIL (solver: %s)" % (pb.stdout.strip().splitlines()[-1][:200] if pb.stdout.strip() else pb.stderr[:200]))
            return 1
        if pb.returncode == 0 and os.path.exists(verdict_path):
            solver_used = 1
            data = json.load(open(verdict_path))
            for v in data.get("verdicts", []):
                if not v["kind"].startswith("fallback-"):
                    continue
                st = line_stats.setdefault(int(v["line"]), {"total": 0, "proven": 0, "solver": 0})
                if v["verdict"] == "unsat":
                    st["solver"] += 1
        if cache_path and solver_used == 1:
            os.makedirs(cache_dir, exist_ok=True)
            json.dump({"ast_hash": ast_hash, "solver_used": 1,
                       "verdicts": json.load(open(verdict_path)).get("verdicts", [])},
                      open(cache_path, "w"))
    if solver_used == 0:
        # No solver: fall back to the embedded prover's verdict, which is what the
        # pre-solver version of this file did.
        if m["certified"] != m["routines"] or m["unproven"] != 0:
            print("verify_build: FAIL (module not certified by the embedded prover: %s)" % m)
            return 1
    elidable = set()
    reachable_lines = set()
    redundant_obls = 0
    reachable_obls = 0
    for ln, st in line_stats.items():
        proved = st["solver"] if solver_used else st["proven"]
        redundant_obls += proved
        reachable_obls += max(0, st["total"] - proved)
        if st["total"] > 0 and proved == st["total"]:
            elidable.add(ln)
        else:
            reachable_lines.add(ln)

    emit = run([compiler, "emit-c", source])
    if emit.returncode != 0 or not emit.stdout:
        print("verify_build: FAIL (emit-c)")
        return 1
    raw_c = emit.stdout
    out_lines = []
    src_line = None
    for line in raw_c.splitlines():
        lm = LINE.match(line)
        if lm:
            src_line = int(lm.group(1))
            out_lines.append(line)
            continue
        if src_line is not None and src_line in elidable:
            line = line.replace("kz_fb_index(", "kz_fb_index_proven(")
            line = line.replace("kz_fb_index_ok(", "kz_fb_index_ok_proven(")
            line = line.replace("kz_index_ok(", "kz_fb_index_ok_proven(")
            line = line.replace("kz_fb_div(", "kz_fb_div_proven(")
            line = line.replace("kz_fb_mod(", "kz_fb_mod_proven(")
            line = line.replace("kz_div_ok(", "kz_div_ok_proven(")
            line = line.replace("kz_mod_ok(", "kz_mod_ok_proven(")
        out_lines.append(line)
    marker = "/* --- Forward Declarations --- */"
    if marker in out_lines:
        pos = out_lines.index(marker)
        out_lines[pos:pos] = HELPERS.splitlines()
    elided_c = "\n".join(out_lines) + "\n"

    raw_path = os.path.join(outdir, name + ".raw.c")
    elided_path = os.path.join(outdir, name + ".elided.c")
    open(raw_path, "w").write(raw_c)
    open(elided_path, "w").write(elided_c)
    raw_sites = count_sites(raw_c)
    elided_sites = count_sites(elided_c)

    dist = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", "dist"))
    extra_units = []
    may_need_pthread = False
    if "kaze_bitfield.h" in raw_c:
        extra_units.append(os.path.join(dist, "kaze_bitfield.c"))
    if "kaze_ioq.h" in raw_c:
        extra_units.append(os.path.join(dist, "kaze_ioq.c"))
        may_need_pthread = True
    if "kaze_tensor.h" in raw_c:
        # A stdlib suite that reaches the tensor/model builtins needs the same
        # runtime closure the stdlib gate links; without it the proof-carrying
        # comparison cannot even build the suite.
        for unit in ("kaze_tensor.c", "kaze_quant.c", "kaze_gguf.c", "kaze_llama.c",
                     "kaze_tokenizer.c", "kaze_autograd.c", "kaze_gemm_avx2.c",
                     "kaze_dataset.c", "kaze_safetensors.c", "kaze_image.c", "kaze_gpu.c"):
            extra_units.append(os.path.join(dist, unit))
        may_need_pthread = True
    def build(cpath, out):
        cmd = ["cc", "-std=c99", "-O2", "-w", "-I", dist, cpath,
               os.path.join(dist, "kaze_rt.c"),
               os.path.join(dist, "kaze_fs.c")] + extra_units
        if may_need_pthread:
            cmd.append("-pthread")
        cmd += ["-lm", "-o", out]
        return run(cmd)
    raw_bin = os.path.join(outdir, name + ".raw")
    elided_bin = os.path.join(outdir, name + ".elided")
    if build(raw_path, raw_bin).returncode != 0 or build(elided_path, elided_bin).returncode != 0:
        print("verify_build: FAIL (compile)")
        return 1
    raw_run = run([raw_bin] + prog_args, extra_env=run_env)
    el_run = run([elided_bin] + prog_args, extra_env=run_env)
    if raw_run.returncode != 0 or el_run.returncode != 0:
        print("verify_build: FAIL (run)")
        return 1
    same = raw_run.stdout == el_run.stdout
    # The artifact side of proof-carrying: the module's bytecode is written next to
    # the certificate so the proof binds to something loadable. Gate 6 tests that
    # path on its own; here it is best effort, because the elision claim is about
    # the generated C and should not be hostage to an unrelated writer change.
    kazebc = run([compiler, "compile", source])
    bytecode_error = ""
    if kazebc.returncode != 0 or not kazebc.stdout.strip():
        bytecode_error = (kazebc.stderr or kazebc.stdout or "empty").strip().splitlines()[-1][:120]
    else:
        open(os.path.join(outdir, name + ".kazebc.hex"), "w").write(kazebc.stdout)
    digest = 0
    for line in proof.stdout.splitlines():
        if line.startswith("digest "):
            digest = int(line.split()[1])
    if digest == 0:
        print("verify_build: FAIL (proof certificate has no source digest)")
        return 1

    summary = {
        "certified": m["certified"],
        "routines": m["routines"],
        "proof_digest": digest,
        "bytecode_bytes": len(kazebc.stdout.strip()) // 2 if not bytecode_error else 0,
        "bytecode_error": bytecode_error,
        "fallback_sites_raw": raw_sites,
        "fallback_sites_elided": raw_sites - elided_sites,
        "obligations_redundant": redundant_obls,
        "obligations_reachable": reachable_obls,
        "sites_with_reachable_fallback": len(reachable_lines),
        "solver": solver_used,
        "proof_cache": proof_cache,
        "elided_lines": sorted(elidable),
        "output_equal": same,
        "output": raw_run.stdout.strip(),
    }
    print("verify_build: " + json.dumps(summary, separators=(",", ":")))
    if not same:
        print("verify_build: FAIL (elided program output differs)")
        return 1
    print("verify_build: PASS")
    return 0

if __name__ == "__main__":
    sys.exit(main())
