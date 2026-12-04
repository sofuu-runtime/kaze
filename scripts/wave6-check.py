#!/usr/bin/env python3
"""wave6-check.py -- the Plan 21 Wave 6 acceptance gate.

The forty-two findings in rows 120-161 are mostly dead-code removals, one-value
tables and harness honesty. A source-shape probe is the right instrument for a
dead routine: the fix is that the routine is gone, not that some call still
works. Where a fix has an observable edge (a diagnostic line, an incremental
LSP edit, a frame builder, a unit literal), the probe runs the compiler.

    python3 scripts/wave6-check.py
    KAZE_BIN=/path/to/bin/kaze python3 scripts/wave6-check.py

Every probe runs against the tree it is in, so the same file is red on a
pre-Wave-6 worktree. Proven: on a clean `bb189bc` worktree with its own
bin/kaze this gate reported 5 passed and 42 failed; on the Wave 6 tree it
reports 47 of 47. The A-8 probe is verification-only and passes on both, as
the tracked tree was already clean; every row with a code fix has at least one
probe that fails on bb189bc.
"""
import json
import os
import re
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BIN = os.environ.get("KAZE_BIN", os.path.join(ROOT, "bin", "kaze"))
BOOT = os.environ.get("KAZE_BOOT", os.path.join(ROOT, "bin", "kaze-bootstrap"))
TMP = tempfile.mkdtemp(prefix="kaze-wave6.")
FAILED = 0
PASSED = 0


def expect(name, ok, detail=""):
    global FAILED, PASSED
    if ok:
        PASSED += 1
        print("PASS  %-32s %s" % (name, detail[:90] if detail else "ok"))
    else:
        FAILED += 1
        print("FAIL  %-32s %s" % (name, detail[:180]))


def run(args, cwd=None, timeout=180, stdin=None, binary=False):
    return subprocess.run(args, cwd=cwd, input=stdin, capture_output=True,
                          text=not binary, timeout=timeout)


def read(rel):
    with open(os.path.join(ROOT, rel), encoding="utf-8", errors="replace") as f:
        return f.read()


def write(name, text):
    name = re.sub(r"[^A-Za-z0-9_.-]", "_", name)
    path = os.path.join(TMP, name)
    with open(path, "w") as f:
        f.write(text)
    return path


def block(src, start_pat, end_pat=r"\naction "):
    """The text from start_pat up to the next top-level action."""
    m = re.search(start_pat, src)
    if not m:
        return ""
    rest = src[m.start():]
    e = re.search(end_pat, rest[1:])
    return rest if not e else rest[:e.start() + 1]


def check_source(name, source, want_rc, needles=(), not_needles=()):
    path = write(name + ".kaze", source)
    r = run([BIN, "check", path])
    out = r.stdout + r.stderr
    ok = r.returncode == want_rc and all(n in out for n in needles) and \
        not any(n in out for n in not_needles)
    expect(name, ok, out.strip().replace("\n", " | "))
    return out


# ---------------------------------------------------------------- A-8 ---
def hygiene():
    bad = []
    tracked = run(["git", "ls-files"], cwd=ROOT).stdout.splitlines()
    binary_suffix = (".png", ".jpg", ".jpeg", ".gif", ".pdf", ".ico")
    product_suffix = (".o", ".a", ".so", ".dylib", ".exe", ".pyc", ".class", ".wasm")
    secret = re.compile(r"AKIA[0-9A-Z]{16}|-----BEGIN (?:RSA |EC |OPENSSH )?PRIVATE KEY-----|sk-[A-Za-z0-9]{32,}")
    for rel in tracked:
        low = rel.lower()
        base = os.path.basename(low)
        if (low.endswith(product_suffix) or base in (".ds_store", "thumbs.db") or
                "/__pycache__/" in low or "/node_modules/" in low or "/.kaze-cache/" in low):
            bad.append(rel + " (build product)")
            continue
        if low.endswith(binary_suffix):
            continue
        data = open(os.path.join(ROOT, rel), "rb").read()
        if b"\r\n" in data:
            bad.append(rel + " (CRLF)")
        text = data.decode("utf-8", "replace")
        if secret.search(text):
            bad.append(rel + " (secret)")
    expect("A-8 tracked tree hygiene", not bad, "; ".join(bad[:4]) or
           "%d tracked files" % len(tracked))


hygiene()


# ---------------------------------------------------------------- BE1 ---
codegen = read("compiler/codegen.kaze")
fallback = block(codegen, r"action emit_c_fallback\(")
expect("BE1-F-17 fallback has no fake ensure",
       "ensure len(result)" not in fallback and "result_text" not in fallback,
       "no undefined ensure")

binop = block(codegen, r"action emit_bin_op\(")
expr = block(codegen, r"action emit_c_expr\(")
stmt = block(codegen, r"action emit_c_stmt_inner\(")
expect("BE1-F-18 unknown forms are diagnostics",
       "kz_unavailable" in binop and "binary operator" in binop and
       "kz_unavailable" in expr and "expression kind" in expr and
       "kz_unavailable" in stmt and "statement kind" in stmt,
       "operator/expression/statement tails")

ir = read("compiler/ir.kaze")
ir_stmt = block(ir, r"action ir_c_stmt\(")
expect("BE1-F-19 dead load branch deleted",
       '"load"' not in ir_stmt and "ins_type_of_load" not in ir,
       "no load branch or helper")

shl = write("shl.kaze", "action main() -> num:\n    return 1 << 63\n")
r = run([BIN, "emit-ir-c", shl])
expect("BE1-F-20 shl goes through uint64",
       r.returncode == 0 and "(int64_t)((uint64_t)" in r.stdout and "<< (" in r.stdout,
       [ln.strip() for ln in r.stdout.splitlines() if "<<" in ln][:1])


# ---------------------------------------------------------------- BE2 ---
qbe = read("compiler/qbe_codegen.kaze")
expect("BE2-F-16 dead whole-IR QBE emitter gone",
       "action emit_qbe(" not in qbe and "qbe_main_wrapper" not in qbe and
       "action qbe_collect_msgs(" not in qbe and "action qbe_collect_strs(" not in qbe,
       "phase emitter remains the only one")
hello = os.path.join(ROOT, "examples", "hello.kaze")
if os.path.exists(hello):
    r = run([BIN, "emit-qbe", hello])
    expect("BE2-F-16 emit-qbe still works",
           r.returncode == 0 and len(r.stdout.strip()) > 0, r.stderr.strip()[:80])

machine = read("compiler/machine.kaze")
human = block(machine, r"action emit_stmt_human\(")
ctx = block(machine, r"action emit_human_ctx\(")
expect("BE2-F-17 unknown human statements are refused",
       "E_KAZE_MACHINE_UNSUPPORTED: unreadable statement" in human and
       "E_KAZE_MACHINE_UNSUPPORTED: statement kind" in human and
       "E_KAZE_MACHINE_UNSUPPORTED" in ctx, "marker text is returned")
expect("BE2-F-18 m2_join deleted", "m2_join" not in machine, "no unreferenced join")
expect("BE2-F-19 fmt_dump_text deleted", "fmt_dump_text" not in machine, "no debug dumper")

fmt = read("scripts/fmt-check.sh")
expect("BE2-F-20 bench.kaze deleted",
       not os.path.exists(os.path.join(ROOT, "compiler", "bench.kaze")) and
       "bench" not in fmt.split("for p in", 1)[-1].split(";", 1)[0],
       "no file, no fmt list entry")

lexer_test = os.path.join(ROOT, "tests", "compiler", "lexer_test.kaze")
r = run([BIN, "test", "lexer"], timeout=300)
expect("BE2-F-21 lexer test asserts and runs",
       os.path.exists(lexer_test) and 'test "' in read("tests/compiler/lexer_test.kaze") and
       "1 passed, 0 failed" in r.stdout, r.stdout.strip().splitlines()[-1] if r.stdout.strip() else r.stderr[:80])


# ---------------------------------------------------------------- DRV ---
write("dep.kaze", "pub action ok() -> num:\n    return 1\n")
root_mod = write("root.kaze",
                 'use { no_such_routine } from "./dep.kaze"\n'
                 "action main() -> num:\n    return no_such_routine()\n")
r = run([BIN, "module-manifest", root_mod])
expect("DRV-F-11 manifest validates the graph",
       r.stdout.startswith("E\t") and "E_KAZE_UNKNOWN_NAME" in r.stdout,
       r.stdout.strip().splitlines()[0] if r.stdout.strip() else r.stderr[:80])

embed_src = os.path.join(ROOT, "compiler", "kaze_self.kaze")
embed_api = os.path.join(ROOT, "compiler", "embed_api_c.c")
if os.path.exists(BOOT) and os.path.exists(embed_src):
    r = run([BOOT, "emit-lib-c", embed_src, embed_api], cwd=TMP, timeout=300)
    r2 = run([BOOT, "emit-lib-c", embed_src], cwd=TMP, timeout=300)
    expect("DRV-F-12 emit-lib-c finds its API from any cwd",
           r.returncode == 0 and r2.returncode == 0 and
           "KAZE_EMBEDDED" in r.stdout and "KAZE_EMBEDDED" in r2.stdout and
           not r.stdout.lstrip().startswith("#error") and
           not r2.stdout.lstrip().startswith("#error"),
           "explicit and default paths")
else:
    expect("DRV-F-12 emit-lib-c finds its API from any cwd", False,
           "missing %s" % BOOT)


def lsp_session(messages):
    parts = []
    for m in messages:
        body = json.dumps(m, separators=(",", ":")).encode()
        parts.append(b"Content-Length: " + str(len(body)).encode() + b"\r\n\r\n" + body)
    return b"".join(parts)


def lsp_replies(payload, name):
    path = write(name + ".jsonrpc", "")
    with open(path, "wb") as f:
        f.write(payload)
    r = run([BOOT, "lsp", path], timeout=300, binary=True)
    # The reply's line ending follows the session; normalise before framing.
    out = r.stdout.replace(b"\r\n", b"\n")
    replies = []
    i = 0
    while i < len(out):
        if out[i:i + 15].lower() != b"content-length:":
            i += 1
            continue
        j = out.find(b"\n\n", i)
        if j < 0:
            break
        n = int(out[i + 15:j].strip())
        try:
            replies.append(json.loads(out[j + 2:j + 2 + n]))
        except ValueError:
            pass
        i = j + 2 + n
    return replies


if os.path.exists(BOOT):
    doc = "action alpha() -> num:\n    return 1\n"
    payload = lsp_session([
        {"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": {}},
        {"jsonrpc": "2.0", "method": "textDocument/didOpen", "params": {
            "textDocument": {"uri": "doc://w6.kaze", "languageId": "kaze",
                             "version": 1, "text": doc}}},
        {"jsonrpc": "2.0", "method": "textDocument/didChange", "params": {
            "textDocument": {"uri": "doc://w6.kaze", "version": 2},
            "contentChanges": [{"range": {"start": {"line": 0, "character": 0},
                                          "end": {"line": 0, "character": 0}},
                                "text": "# note\n"}]}},
        {"jsonrpc": "2.0", "id": 2, "method": "textDocument/hover", "params": {
            "textDocument": {"uri": "doc://w6.kaze"},
            "position": {"line": 1, "character": 8}}},
        {"jsonrpc": "2.0", "id": 3, "method": "shutdown", "params": None},
        {"jsonrpc": "2.0", "method": "exit", "params": None},
    ])
    replies = lsp_replies(payload, "range")
    hover = next((m for m in replies if m.get("id") == 2), {})
    text = json.dumps(hover)
    expect("DRV-F-13 range edit applies to stored text",
           "Declared at line 2" in text, text[:100])

    bad = lsp_session([
        {"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": {}},
        {"jsonrpc": "2.0", "method": "textDocument/didOpen", "params": {
            "textDocument": {"uri": "doc://w6b.kaze", "languageId": "kaze",
                             "version": 1, "text": doc}}},
        {"jsonrpc": "2.0", "method": "textDocument/didChange", "params": {
            "textDocument": {"uri": "doc://w6b.kaze", "version": 2},
            "contentChanges": [{"range": {"start": {"line": 1, "character": 0},
                                          "end": {"line": 0, "character": 0}},
                                "text": "x"}]}},
        {"jsonrpc": "2.0", "id": 2, "method": "shutdown", "params": None},
        {"jsonrpc": "2.0", "method": "exit", "params": None},
    ])
    replies = lsp_replies(bad, "badrange")
    err = [m for m in replies if m.get("error", {}).get("code") == -32602]
    expect("DRV-F-13 reversed range is refused",
           len(err) == 1 and err[0].get("id") is None, json.dumps(err[:1])[:100])
else:
    expect("DRV-F-13 range edit applies to stored text", False, "missing %s" % BOOT)
    expect("DRV-F-13 reversed range is refused", False, "missing %s" % BOOT)

host = read("dist/kaze-host.c")
expect("DRV-F-13 host temp survives publishes",
       "unlink(src_path)" not in host and "unlink(lsp_src_path)" in host,
       "the compiler child can open the path after every edit")


# ---------------------------------------------------------------- FE ---
lexer = read("compiler/lexer.kaze")
expect("FE-F-14 lexer has no phantom column",
       "let col = 1" not in lexer and "col += " not in lexer and
       "line and column" not in lexer, "the byte offset is the position")
expect("FE-F-15 bracket no-op arm deleted",
       "spaces += 0" not in lexer and
       "if (bracket_depth == 0) and (i < len)" in lexer,
       "the condition guards the indent work")

ast = read("compiler/ast.kaze")
units = block(ast, r"action unit_abbrev\(")
expect("FE-F-16 unit table has no duplicate or composite",
       "kg/m3" not in units and units.count('w == "A"') == 1,
       'A once, no kg/m3')
check_source("FE-F-16 kg/m3 is not a unit",
             "action main() -> num:\n    return 1 kg/m3\n", 1,
             needles=("E_KAZE_UNKNOWN_NAME",), not_needles=("check: ok",))
check_source("FE-F-16 A is a unit",
             "action main() -> num:\n    return 1 A\n", 0,
             needles=("check: ok",))

checker = read("compiler/checker.kaze")
expect("FE-F-17 one callable-item predicate",
       checker.count("is_callable_item") >= 5 and
       'action is_callable_item(' in checker, "definition and four call sites")

out = check_source("FE-F-18 diagnostics carry their line",
                   "# 1\n# 2\n# 3\nneeds log, bogus_cap\n\n"
                   "action main() -> num:\n"
                   '    let m = model_open("/tmp/x.gguf")\n'
                   "    return 1\n", 1,
                   needles=("E_KAZE_CAP_UNKNOWN at line 4",
                            "E_CAP_UNDECLARED at line 7"))


# ---------------------------------------------------------------- LIB1 ---
mav = read("lib/mavlink.kaze")
probe = write("mavprobe.kaze",
              'use "%s/lib/mavlink.kaze"\n'
              "action main() -> num:\n"
              "    let f = mavlink2_frame(30, [1, 2, 3, 4], 7, 1, 200)\n"
              "    if len(f) == 0:\n        return 1\n"
              "    let p = mavlink2_parse(f)\n"
              "    if (p).ok != true:\n        return 2\n"
              "    if len(mavlink2_frame(999, [1], 0, 1, 1)) != 0:\n        return 3\n"
              "    return 0\n" % ROOT)
r = run([BIN, "run", probe], timeout=300)
lines = [ln for ln in r.stdout.strip().splitlines() if ln.strip()]
expect("LIB1-F-11 builder takes the CRC from the table",
       "action mavlink2_frame(msgid, payload, seq, sysid, compid)" in mav and
       r.returncode == 0 and lines and lines[-1].strip() == "0",
       (lines[-1] if lines else r.stderr.strip())[:100])

proto = read("lib/protobuf.kaze")
read_tags = block(proto, r"action read_tags\(")
expect("LIB1-F-12 read_tags has no dead guard",
       "guard" not in read_tags, "the bounded loop is the only ceiling")

http = read("lib/http.kaze")
# The four `bounded 1048576` clauses are static iteration ceilings, not the
# data cap; the data cap must be the one http_max_bytes() literal.
http_body = http.replace("bounded 1048576", "")
expect("LIB1-F-13 http has one named ceiling",
       "action http_max_bytes()" in http and http_body.count("1048576") == 1 and
       http.count("bounded 1048576") == 4,
       "%d data literal, %d static bounds" % (http_body.count("1048576"), http.count("bounded 1048576")))

regex = read("lib/regex.kaze")
expect("LIB1-F-15 search cost is documented",
       "Search cost:" in regex and "O(n * m)" in regex, "header names the factor")

textlib = read("lib/text.kaze")
expect("LIB1-F-16 text tests have real bodies",
       "guard true" not in textlib, "no tautology")


# ---------------------------------------------------------------- LIB2 ---
bsp = read("lib/bsp_stm32h7.kaze")
expect("LIB2-F-10 DMA comment matches the value",
       "|MINC" not in bsp and "EN|DIR(memory->peripheral)" in bsp,
       "no unprogrammed MINC claim")

tlib = read("lib/time.kaze")
expect("LIB2-F-11 duration is unit-neutral",
       "action time_duration(start, end)" in tlib and
       "time_duration_ms" not in read("tests/stdlib/time_test.kaze"),
       "end minus start, no implied unit")

spi = read("lib/spi.kaze")
expect("LIB2-F-12 burst waits is a byte count",
       "byte count" in spi and "waits: len(bytes)" in spi,
       "the record matches what is stored")

dma = read("lib/dma.kaze")
expect("LIB2-F-7 unused DMA CR fields deleted",
       "dma_cr_circ" not in dma and "dma_cr_pinc" not in dma and
       "dma_cr_minc" not in dma, "no duplicate-valued accessors")

can = read("lib/can.kaze")
ide = block(can, r"action can_bit_ide\(")
expect("LIB2-F-8 CAN bits are bit numbers",
       "return 2" in ide and "action can_bit_mask(n)" in can and
       "can_bit(tir, can_bit_ide())" in can, "one derived mask")

uart = read("lib/uart.kaze")
txe = block(uart, r"action uart_isr_txe\(")
expect("LIB2-F-9 UART ISR bits are named",
       "return 7" in txe and "uart_isr_txe()" in block(uart, r"action uart_wait_txe\("),
       "accessor and call site agree")


# ---------------------------------------------------------------- RT ---
cli = read("dist/kaze_cli.c")
expect("RT-F-24 dead checked emitter deleted",
       "compiler_emit_c_checked" not in cli and "exists and returns the C plus" not in cli,
       "no dead path presented as real")

llama = read("dist/kaze_llama.c")
dump = block(llama, r"static void dump_f32\(")
expect("RT-F-25 dump checks path truncation",
       "written" in dump and "sizeof path" in dump, "skips a truncated path")

quant = read("dist/kaze_quant.c")
q6 = block(quant, r"static float q6_k_dot\(")
expect("RT-F-26 q6 dot has no 256-float temporary",
       "float y[256]" not in q6 and "acc += y * x[" in q6,
       "decode and reduction are fused")


# ---------------------------------------------------------------- TST ---
mem = read("scripts/mem-guard.sh")
expect("TST-F-15 mem-guard has sub-second time",
       "date +%s%N" in mem and "1048576" in mem and "1000000))" not in mem,
       "nanoseconds and one MiB")

r = run(["bash", "scripts/gates.sh", "--list"], cwd=ROOT)
names = r.stdout.splitlines()
expect("TST-F-16 gates --list keeps full names",
       "bootstrap + fixed point" in names and
       "audit wave 5 compiler" in names, "%d names" % len(names))

selftest = read("scripts/self-test.sh")
expect("TST-F-17 known-gap counter deleted",
       "known_gap" not in selftest and "warned" not in selftest,
       "no always-zero field")

expect("TST-F-18 self-test asserts exit status",
       "status=$?" in selftest and '-ne "$want"' in selftest and
       "exits 0 (the CLI has no exit-code plumbing)" not in selftest,
       "diagnostics fail, clean input passes")

board_map = os.path.join(ROOT, "lib", "board_map.kaze")
suites = [p for p in os.listdir(os.path.join(ROOT, "tests", "hw"))
          if p.endswith("_test.kaze")]
with_map = [p for p in suites
            if "board_map.kaze" in read(os.path.join("tests", "hw", p))]
local_maps = [p for p in suites
              if re.search(r"^action (sim_ctl|tim2|spi1|i2c1|can1|usart1|dma1|ram_base)\(\) -> num:",
                           read(os.path.join("tests", "hw", p)), re.M)]
expect("TST-F-19 board map lives in one module",
       os.path.exists(board_map) and len(with_map) == 16 and not local_maps,
       "%d suites import it" % len(with_map))

regs = read("tests/hw/regs_test.kaze")
expect("TST-F-20 control-block comment is 0x34",
       "0xE00F0034" in regs and "0xE00F0038" not in regs,
       "the comment names the register the code reads")

qemu = read("scripts/hw-run-qemu.sh")
expect("TST-F-21 QEMU runner promises no argv",
       "-- <program args>" not in qemu and "$# -gt 0" in qemu,
       "usage and behaviour agree")

r = run(["node", "editors/vscode/test/lsp.test.js"], cwd=ROOT)
lspjs = read("editors/vscode/lsp.js")
expect("TST-F-22 decoder joins a frame once",
       r.returncode == 0 and "Buffer.concat([buffer, chunk])" not in lspjs and
       "body.push" in lspjs, "chunks are collected, joined per frame")

board = read("tests/hw/board_test.kaze")
r = run(["bash", "scripts/hw-test.sh", "board"], cwd=ROOT, timeout=600)
expect("TST-F-23 self-reported check count is verified",
       "OK board: 15 checks" in board and
       "reports %s checks, source has %s" in read("scripts/hw-test.sh") and
       "PASS  board" in r.stdout and "15 checks" in r.stdout,
       (r.stdout.strip().splitlines()[-1] if r.stdout.strip() else r.stderr[:80]))

print()
print("wave6-check: %d of %d probes passed" % (PASSED, PASSED + FAILED))
sys.exit(1 if FAILED else 0)
