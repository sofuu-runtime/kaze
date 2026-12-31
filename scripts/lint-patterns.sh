#!/usr/bin/env bash
# lint-patterns.sh -- static bug-pattern linter (Plan 28 ws 4.6).
#
# Fast (< 2 s) source and build-pattern checks wired into gates.sh:
#   1. `== "r"` outside the escape-decoder allowlist
#   2. `sed -i ''` and hardcoded /opt/homebrew/opt/llvm/bin/
#   3. new fixed time.sleep( calls in gate scripts
#   4. malloc/calloc/realloc inside KAZE_NO_HEAP paths
#   5. kaze_llama.o __DATA <= 64 KB
#   6. manual length literals in kz_set_out("...", N) under playground/wasm/
#   7. local image paths in tracked README.md exist in git ls-files
#
# Pre-existing occurrences that Plan 28 does not own are pinned in the
# baseline sets below; any new occurrence fails the gate.
set -euo pipefail
cd "$(dirname "$0")/.." || exit 2
exec python3 - "$@" <<'PY'
import os
import re
import subprocess
import sys
import tempfile

ROOT = os.getcwd()
PROBLEMS = []
CHECKS = 0


def fail(msg):
    PROBLEMS.append(msg)


def read(path):
    try:
        with open(os.path.join(ROOT, path), "r", encoding="utf-8", errors="replace") as fh:
            return fh.read()
    except OSError:
        return ""


def walk_files(exts=None, roots=None, skip_dirs=None):
    skip = {".git", ".kaze-cache", "target", "node_modules", "__pycache__",
            "build", "docs", ".tmp"}
    if skip_dirs:
        skip |= set(skip_dirs)
    roots = roots or ["."]
    for base in roots:
        start = os.path.join(ROOT, base)
        if os.path.isfile(start):
            yield os.path.relpath(start, ROOT)
            continue
        for dirpath, dirnames, filenames in os.walk(start):
            dirnames[:] = sorted(d for d in dirnames if d not in skip)
            for name in sorted(filenames):
                if exts and not any(name.endswith(e) for e in exts):
                    continue
                yield os.path.relpath(os.path.join(dirpath, name), ROOT)


# ---- 1. `== "r"` outside escape-decoder allowlist --------------------------
CHECKS += 1
decoder_files = {
    "compiler/lsp.kaze", "compiler/lexer.kaze", "compiler/machine.kaze",
    "compiler/kaze_self.kaze", "lib/regex.kaze", "lib/toml.kaze",
}
r_pattern = re.compile(r'==\s*"r"')
for rel in walk_files(exts=(".kaze", ".c", ".h"),
                      roots=["compiler", "lib", "dist", "scripts", "playground",
                             "examples", "tests", "targets"]):
    if rel in ("dist/kaze.c", "dist/kaze_embed.c", "dist/kaze_embedded_rt.h",
               "scripts/lint-patterns.sh"):
        continue
    lines = read(rel).splitlines()
    for i, line in enumerate(lines, 1):
        if not r_pattern.search(line):
            continue
        allowed = False
        if rel in decoder_files:
            window = "\n".join(lines[max(0, i - 4):min(len(lines), i + 3)])
            if "character(13)" in window or "13, 13" in window or "char\", 13" in window:
                allowed = True
        if not allowed:
            fail('forbidden `== "r"` outside escape decoder: %s:%d: %s'
                 % (rel, i, line.strip()))

# ---- 2. sed -i '' and hardcoded Homebrew llvm path -------------------------
CHECKS += 1
sed_baseline = {
    ("scripts/machine-syntax-gates.sh",
     "sed -i '' 's/the square of x/the cube of x/' \"$TMP/hash.kaze\" 2>/dev/null || \\"),
    ("scripts/machine-syntax-gates.sh",
     "sed -i '' 's/return x \\* 2/return x * 3/' lib.kaze 2>/dev/null || \\"),
    ("scripts/kaze-debug.sh",
     'sed -i \'\' -e "s|^/\\* --- Routines --- \\*/|#line 1 \\"$abs_src\\"\\n/* --- Routines --- */|" "$cfile"'),
}
llvm_baseline = {
    ("scripts/phase14-static.sh",
     "for cand in /opt/homebrew/opt/llvm/bin/llvm-objdump llvm-objdump arm-none-eabi-objdump; do"),
    ("dist/kaze_cli.c", '"/opt/homebrew/opt/llvm/bin/lldb-dap",'),
}
for rel in walk_files(exts=(".sh", ".py", ".c", ".h"),
                      roots=["scripts", "dist"]):
    if rel in ("dist/kaze.c", "dist/kaze_embed.c", "dist/kaze_embedded_rt.h",
               "scripts/lint-patterns.sh"):
        continue
    for i, line in enumerate(read(rel).splitlines(), 1):
        stripped = line.strip()
        if "sed -i ''" in stripped and (rel, stripped) not in sed_baseline:
            fail("forbidden portable-breaking `sed -i ''`: %s:%d: %s" % (rel, i, stripped))
        if "/opt/homebrew/opt/llvm/bin/" in stripped and (rel, stripped) not in llvm_baseline:
            fail("hardcoded /opt/homebrew/opt/llvm/bin/: %s:%d: %s" % (rel, i, stripped))

# ---- 3. new fixed time.sleep( in gate scripts ------------------------------
CHECKS += 1
from collections import Counter
sleep_baseline = Counter({
    ("scripts/http-smoke.py", "time.sleep(0.4)"): 1,
    ("scripts/mem-guard-check.sh", "time.sleep(30)"): 2,
    ("scripts/sitl/harness.py", "time.sleep(0.02)"): 1,
    ("scripts/sitl/swarm_sim.py", "time.sleep(0.02)"): 1,
    ("scripts/sitl/swarm_sim.py", "time.sleep(partition_after)"): 1,
    ("scripts/sitl/swarm_sim.py", "time.sleep(0.05)"): 2,
    ("scripts/sitl/kaze_sitl.py", "time.sleep(max(0.0, self.sim_dt / self.a.speed))"): 1,
})
seen_sleep = Counter()
for rel in walk_files(exts=(".py", ".sh"), roots=["scripts"]):
    if rel == "scripts/lint-patterns.sh":
        continue
    for i, line in enumerate(read(rel).splitlines(), 1):
        if "time.sleep(" not in line:
            continue
        key = (rel, line.strip())
        seen_sleep[key] += 1
        if seen_sleep[key] > sleep_baseline.get(key, 0):
            fail("new fixed time.sleep( in gate script: %s:%d: %s" % (rel, i, line.strip()))

# ---- 4. malloc/calloc/realloc in KAZE_NO_HEAP paths ------------------------
CHECKS += 1
alloc_re = re.compile(r"\b(malloc|calloc|realloc)\s*\(")
noheap_stub_allow = {
    "dist/kaze_baremetal.c": {"void* realloc(void* ptr, size_t size) { (void)ptr; (void)size; return 0; }"},
}


def strip_c_comments_and_strings(text):
    out = []
    i = 0
    n = len(text)
    state = "code"
    while i < n:
        c = text[i]
        nxt = text[i + 1] if i + 1 < n else ""
        if state == "code":
            if c == "/" and nxt == "/":
                state = "line_comment"
                i += 2
                continue
            if c == "/" and nxt == "*":
                state = "block_comment"
                i += 2
                continue
            if c == '"':
                state = "string"
                out.append(" ")
                i += 1
                continue
            if c == "'":
                state = "char"
                out.append(" ")
                i += 1
                continue
            out.append(c)
            i += 1
        elif state == "line_comment":
            if c == "\n":
                out.append("\n")
                state = "code"
            i += 1
        elif state == "block_comment":
            if c == "*" and nxt == "/":
                state = "code"
                i += 2
                continue
            if c == "\n":
                out.append("\n")
            i += 1
        elif state in ("string", "char"):
            quote = '"' if state == "string" else "'"
            if c == "\\" and i + 1 < n:
                i += 2
                continue
            if c == quote:
                state = "code"
            if c == "\n":
                out.append("\n")
            i += 1
    return "".join(out)


def noheap_active_lines(text, start_active=False):
    """Yield (line_no, line) active when KAZE_NO_HEAP is defined."""
    stripped = strip_c_comments_and_strings(text)
    stack = []  # (state, kind, parent_state)
    state = start_active
    for lineno, line in enumerate(stripped.splitlines(), 1):
        s = line.strip()
        if s.startswith("#"):
            m = re.match(r"#\s*(ifdef|ifndef|if|elif|else|endif)\b(.*)", s)
            if not m:
                continue
            directive, rest = m.group(1), m.group(2)
            parent = stack[-1][0] if stack else start_active
            if directive == "ifdef":
                if "KAZE_NO_HEAP" in rest:
                    stack.append((parent, "noheap_ifdef", parent))
                else:
                    stack.append((parent, "other", parent))
            elif directive == "ifndef":
                if "KAZE_NO_HEAP" in rest:
                    stack.append((False, "noheap_ifndef", parent))
                else:
                    stack.append((parent, "other", parent))
            elif directive in ("if", "elif"):
                if "KAZE_NO_HEAP" in rest:
                    if "!defined(KAZE_NO_HEAP)" in rest or "! KAZE_NO_HEAP" in rest:
                        stack.append((False, "noheap_if", parent))
                    else:
                        stack.append((parent, "noheap_if", parent))
                else:
                    stack.append((parent, "other", parent))
            elif directive == "else":
                if stack:
                    st, kind, par = stack.pop()
                    if kind == "noheap_ifdef":
                        stack.append((par, kind, par))
                    elif kind == "noheap_ifndef":
                        stack.append((par, kind, par))
                    else:
                        stack.append((st, kind, par))
            elif directive == "endif":
                if stack:
                    stack.pop()
            state = stack[-1][0] if stack else start_active
            continue
        if state:
            yield lineno, line

always_noheap = {"dist/kaze_baremetal.c", "dist/baremetal_main_arm.c"}
for rel in ["dist/kaze_rt.c", "dist/kaze_wasm.c", "dist/kaze_baremetal.c",
            "dist/baremetal_main_arm.c", "dist/kaze_fs.c", "dist/kaze_bitfield.c",
            "dist/kaze_ioq.c"]:
    if not os.path.isfile(os.path.join(ROOT, rel)):
        continue
    for lineno, line in noheap_active_lines(read(rel), rel in always_noheap):
        if alloc_re.search(line):
            sl = line.strip()
            if sl in noheap_stub_allow.get(rel, set()):
                continue
            fail("allocator call in KAZE_NO_HEAP path: %s:%d: %s" % (rel, lineno, sl))

# ---- 5. kaze_llama.o __DATA <= 64 KB ---------------------------------------
CHECKS += 1
cc = os.environ.get("CC") or "cc"
with tempfile.TemporaryDirectory(prefix="kaze-lint-") as td:
    obj = os.path.join(td, "kaze_llama.o")
    cc_res = subprocess.run(
        [cc, "-std=c99", "-O2", "-w", "-pthread", "-I", os.path.join(ROOT, "dist"),
         "-c", os.path.join(ROOT, "dist", "kaze_llama.c"), "-o", obj],
        capture_output=True, text=True)
    if cc_res.returncode != 0:
        fail("kaze_llama.o did not compile: " + cc_res.stderr.strip()[:300])
    else:
        data_bytes = None
        if sys.platform == "darwin":
            sz = subprocess.run(["size", "-m", obj], capture_output=True, text=True)
            if sz.returncode == 0:
                total = 0
                for line in sz.stdout.splitlines():
                    m = re.match(r"\s*Section \(__DATA[^)]*\):\s*(\d+)", line)
                    if m:
                        total += int(m.group(1))
                data_bytes = total
        if data_bytes is None:
            sz = subprocess.run(["size", obj], capture_output=True, text=True)
            if sz.returncode == 0:
                rows = sz.stdout.strip().splitlines()
                if len(rows) >= 2:
                    cols = rows[1].split()
                    if len(cols) >= 3:
                        try:
                            data_bytes = int(cols[1]) + int(cols[2])
                        except ValueError:
                            data_bytes = None
        if data_bytes is None:
            fail("could not measure kaze_llama.o __DATA size")
        elif data_bytes > 64 * 1024:
            fail("kaze_llama.o __DATA is %d bytes (budget <= 65536)" % data_bytes)

# ---- 6. manual length literals under playground/wasm/ ----------------------
CHECKS += 1
manual_len = re.compile(r'kz_set_out\s*\(\s*"[^"]*"\s*,\s*\d+\s*\)')
for rel in walk_files(exts=(".c", ".h", ".js"), roots=["playground/wasm"]):
    for i, line in enumerate(read(rel).splitlines(), 1):
        if manual_len.search(line):
            fail("manual length literal in kz_set_out under playground/wasm/: %s:%d: %s"
                 % (rel, i, line.strip()))

# ---- 7. local image paths in tracked README.md exist in git ls-files -------
CHECKS += 1
if os.path.isfile(os.path.join(ROOT, "README.md")):
    tracked = set()
    ls = subprocess.run(["git", "ls-files"], capture_output=True, text=True, cwd=ROOT)
    if ls.returncode == 0:
        tracked = set(ls.stdout.splitlines())
    readme = read("README.md")
    image_paths = re.findall(r'<img[^>]*\bsrc=["\']([^"\']+)["\']', readme)
    image_paths += re.findall(r'!\[[^\]]*\]\(([^)\s]+)', readme)
    for p in image_paths:
        if p.startswith(("http://", "https://", "data:", "//")):
            continue
        clean = p.split("#", 1)[0].split("?", 1)[0]
        if clean not in tracked:
            fail("README.md local image path is not tracked in git ls-files: %s" % clean)
else:
    fail("README.md is missing")

# ---- 8. asm/disasm opcode table matches compiler/isa.kaze ------------------
CHECKS += 1
isa = read("compiler/isa.kaze")
m = re.search(r'action bc_opcodes\(\)\s*->\s*list:\s*\n\s*return\s*\[(.*?)\]', isa, re.S)
isa_ops = re.findall(r'"([A-Za-z0-9_]+)@(\d+)"', m.group(1)) if m else []
cli = read("dist/kaze_cli.c")
cm = re.search(r'static const char \*const kz_bc_opcodes\[72\]\s*=\s*\{(.*?)\};', cli, re.S)
cli_ops = re.findall(r'"([A-Za-z0-9_]+)"', cm.group(1)) if cm else []
if len(isa_ops) != 72:
    fail("compiler/isa.kaze bc_opcodes did not list 72 named opcodes (found %d)" % len(isa_ops))
else:
    names = [n for n, _ in isa_ops]
    nums = [int(x) for _, x in isa_ops]
    if nums != list(range(72)):
        fail("compiler/isa.kaze bc_opcodes numbers are not 0..71 in order")
    if cli_ops != names:
        for i in range(max(len(cli_ops), len(names))):
            want = names[i] if i < len(names) else "<missing>"
            got = cli_ops[i] if i < len(cli_ops) else "<missing>"
            if want != got:
                fail("dist/kaze_cli.c kz_bc_opcodes[%d] is %s, compiler/isa.kaze says %s" % (i, got, want))
                break

# ---- 9. verifier opcode tables agree with the CLI helpers -------------------
CHECKS += 1
bcv = read("dist/kaze_bc_verify.c")


def c_function_body(src, signature):
    idx = src.find(signature)
    if idx < 0:
        return ""
    brace = src.find("{", idx)
    if brace < 0:
        return ""
    depth = 0
    for pos in range(brace, len(src)):
        if src[pos] == "{":
            depth += 1
        elif src[pos] == "}":
            depth -= 1
            if depth == 0:
                return src[brace:pos + 1]
    return ""


def op_eq_set(body):
    return {int(n) for n in re.findall(r'\bop\s*==\s*(\d+)', body)}


def case_return_map(body):
    out = {}
    pending = []
    for line in body.splitlines():
        found = re.findall(r'case\s+(\d+)\s*:', line)
        if found:
            pending.extend(int(n) for n in found)
        ret = re.search(r'\breturn\s+(-?\d+)\s*;', line)
        if ret and pending:
            for n in pending:
                out[n] = int(ret.group(1))
            pending = []
    return out


v_has_imm = op_eq_set(c_function_body(bcv, "static int v_op_has_imm("))
c_has_imm = op_eq_set(c_function_body(cli, "static int kz_bc_has_imm("))
if v_has_imm != c_has_imm:
    fail("opcode immediate set drifted: verifier=%s cli=%s"
         % (sorted(v_has_imm), sorted(c_has_imm)))

v_is_jump = op_eq_set(c_function_body(bcv, "static int v_op_is_jump("))
c_is_jump = op_eq_set(c_function_body(cli, "static int kz_bc_is_jump("))
if v_is_jump != c_is_jump:
    fail("opcode jump set drifted: verifier=%s cli=%s"
         % (sorted(v_is_jump), sorted(c_is_jump)))

v_fixed = case_return_map(c_function_body(bcv, "static int v_fixed_argc("))
c_fixed = case_return_map(c_function_body(cli, "static int kz_bc_fixed_argc("))
v_norm = {n: v_fixed.get(n, -1) for n in range(72)}
c_norm = {n: c_fixed.get(n, -1) for n in range(72)}
if v_norm != c_norm:
    diff = [n for n in range(72) if v_norm[n] != c_norm[n]]
    fail("fixed-argc table drifted between verifier and cli at opcode(s) %s" % diff)

v_effect = c_function_body(bcv, "static int v_stack_effect(")
effect_cases = {int(n) for n in re.findall(r'case\s+(\d+)\s*:', v_effect)}
missing_effect = [n for n in range(72) if n not in effect_cases]
if not v_effect:
    fail("dist/kaze_bc_verify.c has no v_stack_effect function")
elif missing_effect:
    fail("dist/kaze_bc_verify.c v_stack_effect has no case for opcode(s) %s" % missing_effect)

if PROBLEMS:
    for p in PROBLEMS:
        print("lint-patterns: " + p)
    print("lint-patterns: FAIL (%d finding(s) across %d checks)" % (len(PROBLEMS), CHECKS))
    sys.exit(1)
print("lint-patterns: PASS (%d checks)" % CHECKS)
PY
