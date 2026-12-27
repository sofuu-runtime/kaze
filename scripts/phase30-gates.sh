#!/usr/bin/env bash
# phase30-gates.sh -- Plan 30: Verified Direct Bytecode Addon gates.
#
#   1. static verifier unit tests (all rules, positive + negative), plain, ASan/UBSan
#      and -DKAZE_NO_HEAP compile check
#   2. every module compiled from examples/ and tests/ (excluding tests/neg), every
#      checked-in .kazebc, and compiler/kaze_self.kaze passes kz_vm_verify
#   3. kaze verify-bc / --json / --strict-caps CLI contract and malformed fixtures
#      rejected before opcode 0 with zero side effects
#   4. kaze asm / disasm / run-bc round-trip and VM execution
#   5. Ed25519 KAZESIG1 sign-bc / run-bc --require-sig fail-closed tests
#   6. fuzz_bc_verify.py 50,000 mutated modules under ASan/UBSan
#   7. regression cases verified_bytecode_addon + run_wasm_sandbox
#   8. optional sandboxed wasm32 runner (kaze run-wasm, gated on wasmtime)
#   9. C libFuzzer target (kz_vm_verify) under ASan/UBSan, when a clang with
#      libFuzzer is installed (reported SKIP, never PASS, otherwise)
set -u
cd "$(dirname "$0")/.." || exit 2
ROOT=$(pwd)
CC=${CC:-cc}
KAZE=${KAZE_BIN:-$ROOT/bin/kaze}
TMP=$(mktemp -d "${TMPDIR:-/tmp}/kaze-phase30.XXXXXX") || exit 2
trap 'rm -rf "$TMP"' EXIT
PASS=0
FAIL=0
SKIP=0
if [ "$(uname -s)" = "Darwin" ]; then ASAN_LEAK="detect_leaks=0"; else ASAN_LEAK="detect_leaks=1"; fi

gate_begin() { GATE_NAME=$1; GATE_OUT=$TMP/gate.out; : > "$GATE_OUT"; }
gate_end() {
    if [ "$1" -eq 0 ]; then
        PASS=$((PASS + 1))
        printf '%-46s PASS  %s\n' "$GATE_NAME" "$(tail -1 "$GATE_OUT")"
    elif [ "$1" -eq 77 ]; then
        SKIP=$((SKIP + 1))
        printf '%-46s SKIP  %s\n' "$GATE_NAME" "$(tail -1 "$GATE_OUT")"
    else
        FAIL=$((FAIL + 1))
        printf '%-46s FAIL\n' "$GATE_NAME"
        sed 's/^/    /' "$GATE_OUT" | tail -14
    fi
}

# ── 1. verifier unit tests ────────────────────────────────────────────────
gate_begin "verifier unit tests (plain + ASan/UBSan)"
rc=0
"$CC" -std=c99 -O1 -Wall -Wextra -Wno-unused-parameter -I "$ROOT/dist" \
    "$ROOT/tests/native/bc_verify_test.c" "$ROOT/dist/kaze_bc_verify.c" \
    "$ROOT/dist/kaze_vm.c" "$ROOT/dist/kaze_rt.c" -lm -o "$TMP/bc_verify_test" >"$GATE_OUT" 2>&1 || rc=1
if [ "$rc" -eq 0 ]; then
    "$TMP/bc_verify_test" >"$TMP/unit.log" 2>&1 || rc=1
    tail -1 "$TMP/unit.log" >>"$GATE_OUT"
fi
if [ "$rc" -eq 0 ]; then
    "$CC" -std=c99 -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer \
        -I "$ROOT/dist" "$ROOT/tests/native/bc_verify_test.c" \
        "$ROOT/dist/kaze_bc_verify.c" "$ROOT/dist/kaze_vm.c" \
        "$ROOT/dist/kaze_rt.c" -lm \
        -o "$TMP/bc_verify_test_asan" >>"$GATE_OUT" 2>&1 || rc=1
fi
if [ "$rc" -eq 0 ]; then
    ASAN_OPTIONS="$ASAN_LEAK" UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 \
        "$TMP/bc_verify_test_asan" >"$TMP/unit_asan.log" 2>&1 || rc=1
    tail -1 "$TMP/unit_asan.log" >>"$GATE_OUT"
fi
if [ "$rc" -eq 0 ]; then
    "$CC" -std=c99 -O1 -Wall -Wextra -Werror -pedantic -DKAZE_NO_HEAP \
        -I "$ROOT/dist" -c "$ROOT/dist/kaze_bc_verify.c" \
        -o "$TMP/bc_verify_noheap.o" >>"$GATE_OUT" 2>&1 || rc=1
    echo "bc_verify_test: -DKAZE_NO_HEAP compile check ok" >>"$GATE_OUT"
fi
gate_end $rc

# ── 2. every compiled .kazebc passes the verifier ──────────────────────────
gate_begin "every compiled .kazebc passes kz_vm_verify"
total=0; valid=0; skipped=0; bad=0
while IFS= read -r f; do
    out=$("$KAZE" compile "$f" 2>/dev/null)
    case "$out" in
        ""|*[!0-9a-fA-F[:space:]]*) skipped=$((skipped + 1)); continue ;;
    esac
    printf '%s' "$out" > "$TMP/one.hex"
    total=$((total + 1))
    if "$KAZE" verify-bc "$TMP/one.hex" >/dev/null 2>&1; then
        valid=$((valid + 1))
    else
        bad=$((bad + 1))
        echo "rejected: $f" >>"$GATE_OUT"
    fi
done < <(find "$ROOT/examples" "$ROOT/tests" -name '*.kaze' -not -path "$ROOT/tests/neg/*" | sort)
raw_total=0; raw_valid=0; raw_bad=0
for f in "$ROOT"/examples/*.kazebc "$ROOT"/examples/*/*.kazebc "$ROOT"/scripts/selftest/bytecode/*.kazebc; do
    [ -f "$f" ] || continue
    raw_total=$((raw_total + 1))
    if "$KAZE" verify-bc "$f" >/dev/null 2>&1; then
        raw_valid=$((raw_valid + 1))
    else
        raw_bad=$((raw_bad + 1))
        echo "rejected checked-in module: $f" >>"$GATE_OUT"
    fi
done
mono_rc=0
if "$KAZE" compile "$ROOT/compiler/kaze_self.kaze" > "$TMP/monolith.hex" 2>/dev/null &&
   "$KAZE" verify-bc "$TMP/monolith.hex" >/dev/null 2>&1; then
    mono_note="monolith verified ($(wc -c < "$TMP/monolith.hex" | tr -d ' ') hex bytes)"
else
    mono_note="monolith rejected"
    mono_rc=1
fi
echo "corpus: $valid of $total compiled modules verified ($skipped not compiled by the front end); $raw_valid of $raw_total checked-in .kazebc verified; $mono_note" >>"$GATE_OUT"
rc=$mono_rc
if [ "$bad" -ne 0 ] || [ "$total" -eq 0 ] || [ "$raw_bad" -ne 0 ] || [ "$raw_total" -eq 0 ]; then rc=1; fi
gate_end $rc

# ── 3. CLI verify-bc contract ────────────────────────────────────────────
gate_begin "verify-bc CLI contract and JSON diagnostics"
rc=0
printf 'action main() -> num:\n    return 2 + 3\n' > "$TMP/hello.kaze"
"$KAZE" compile "$TMP/hello.kaze" > "$TMP/hello.hex" 2>/dev/null || rc=1
if [ "$rc" -eq 0 ]; then
    "$KAZE" verify-bc "$TMP/hello.hex" >>"$GATE_OUT" 2>&1 || rc=1
    "$KAZE" verify-bc --json "$TMP/hello.hex" >>"$GATE_OUT" 2>&1 || rc=1
    cp "$TMP/hello.hex" "$TMP/bad.hex"
    printf '00' >> "$TMP/bad.hex"
    "$KAZE" verify-bc --json "$TMP/bad.hex" > "$TMP/bad.json" 2>&1
    brc=$?
    if [ "$brc" -eq 0 ] || ! grep -q '"ok":false' "$TMP/bad.json" || \
       ! grep -q '"code":"E_KAZE_BADCODE"' "$TMP/bad.json" || \
       ! grep -q '"opcode":null' "$TMP/bad.json"; then
        echo "bad --json diagnostic: $(cat "$TMP/bad.json")" >>"$GATE_OUT"
        rc=1
    fi
    printf 'format 1\nneeds: log\n\naction main():\n    Const 1\n    CallCap log.info 1\n    Pop\n    RetUnit\n' > "$TMP/log.kazeasm"
    "$KAZE" asm "$TMP/log.kazeasm" -o "$TMP/log.kazebc" >>"$GATE_OUT" 2>&1 || rc=1
    if [ "$rc" -eq 0 ]; then
        "$KAZE" verify-bc --json "$TMP/log.kazebc" > "$TMP/log.json" 2>&1 || rc=1
        if [ "$rc" -eq 0 ] && ! grep -q '"needs":\["log"\]' "$TMP/log.json"; then
            echo "verify-bc --json did not report the needs list: $(cat "$TMP/log.json")" >>"$GATE_OUT"
            rc=1
        fi
        if "$KAZE" verify-bc --strict-caps --json "$TMP/log.kazebc" > "$TMP/deny.json" 2>&1; then
            echo "strict-caps accepted an ungranted module" >>"$GATE_OUT"
            rc=1
        elif ! grep -q 'E_KAZE_CAP_DENIED' "$TMP/deny.json"; then
            echo "strict-caps denial lacked E_KAZE_CAP_DENIED: $(cat "$TMP/deny.json")" >>"$GATE_OUT"
            rc=1
        fi
        "$KAZE" verify-bc --cap log --strict-caps "$TMP/log.kazebc" >>"$GATE_OUT" 2>&1 || rc=1
    fi
    echo "verify-bc text/json/strict-caps ok" >>"$GATE_OUT"
fi
gate_end $rc

# ── 3b. malformed modules fail before opcode 0 (zero side effects) ────────
gate_begin "malformed modules fail before opcode 0"
rc=0
python3 - "$TMP/malformed" >"$GATE_OUT" 2>&1 <<'PY' || rc=1
import pathlib, sys
out = pathlib.Path(sys.argv[1]); out.mkdir(parents=True, exist_ok=True)
def u32(n): return int(n).to_bytes(4, "little")
def txt(t):
    b = t.encode()
    return u32(len(b)) + b
def mod(code, magic=b"KAZEBC1\x00", trailer=b"", cut=0):
    m = magic + (5).to_bytes(2, "little") + txt("")
    m += u32(1) + txt("log")                    # needs: log
    m += u32(1) + b"\x01" + txt("side effect")  # const 0
    m += u32(1) + txt("log") + txt("info") + b"\x01"  # cap 0, argc 1
    m += u32(1)
    m += b"\x00" + b"\x00" * 8 + u32(0) + b"\x00" + b"\x00\x00"  # item header
    m += txt("main") + txt("") + u32(0)
    m += u32(len(code)) + b"".join(u32(w) for w in code)
    m += trailer
    return m[:-cut] if cut else m
prefix = [0, 0, 22 | (1 << 8), 0, 6]  # Const 0; CallCap log.info 1; Pop
cases = {
    "bad_const": mod(prefix + [0, 99]),
    "bad_opcode": mod(prefix + [72]),
    "bad_jump": mod(prefix + [20, 1000]),
    "trailing": mod(prefix + [25], trailer=b"\x00"),
    "bad_magic": mod(prefix + [25], magic=b"XAZEBC1\x00"),
    "truncated": mod(prefix + [25], cut=2),
    "underflow": mod(prefix + [24]),
    "falloff": mod(prefix),
}
for name, data in cases.items():
    (out / (name + ".kazebc")).write_bytes(data)
print("%d malformed fixtures" % len(cases))
PY
if [ "$rc" -eq 0 ]; then
    for f in "$TMP"/malformed/*.kazebc; do
        "$KAZE" run-bc --cap log "$f" > "$TMP/run.out" 2> "$TMP/run.err"
        rrc=$?
        if [ "$rrc" -eq 0 ] || [ -s "$TMP/run.out" ] || ! grep -q 'E_KAZE_BADCODE' "$TMP/run.err"; then
            echo "malformed $(basename "$f") was not rejected before execution: rc=$rrc out=$(cat "$TMP/run.out") err=$(cat "$TMP/run.err")" >>"$GATE_OUT"
            rc=1
        fi
    done
fi
if [ "$rc" -eq 0 ]; then
    echo "all malformed fixtures rejected before opcode 0 with empty stdout" >>"$GATE_OUT"
fi
gate_end $rc

# ── 4. asm / disasm / run-bc round trip ──────────────────────────────────
gate_begin "asm/disasm/run-bc round trip"
rc=0
if [ ! -f "$TMP/hello.hex" ]; then rc=1; fi
if [ "$rc" -eq 0 ]; then
    "$KAZE" disasm "$TMP/hello.hex" > "$TMP/hello.kazeasm" 2>>"$GATE_OUT" || rc=1
fi
if [ "$rc" -eq 0 ]; then
    "$KAZE" asm "$TMP/hello.kazeasm" -o "$TMP/hello.kazebc" >>"$GATE_OUT" 2>&1 || rc=1
    "$KAZE" verify-bc "$TMP/hello.kazebc" >>"$GATE_OUT" 2>&1 || rc=1
    out=$("$KAZE" run-bc "$TMP/hello.kazebc" 2>>"$GATE_OUT")
    if [ "$out" != "5" ]; then echo "run-bc printed '$out', expected 5" >>"$GATE_OUT"; rc=1; fi
fi
if [ "$rc" -eq 0 ]; then
    "$KAZE" compile "$ROOT/tests/native/cases/guard_trap.kaze" > "$TMP/guard.hex" 2>/dev/null || rc=1
fi
if [ "$rc" -eq 0 ]; then
    "$KAZE" disasm "$TMP/guard.hex" > "$TMP/guard.kazeasm" || rc=1
    "$KAZE" asm "$TMP/guard.kazeasm" -o "$TMP/guard.kazebc" >>"$GATE_OUT" 2>&1 || rc=1
    "$KAZE" run-bc "$TMP/guard.kazebc" > "$TMP/guard.out" 2> "$TMP/guard.err"
    grc=$?
    if [ "$grc" -ne 70 ] || ! grep -q 'E_KAZE_GUARD' "$TMP/guard.err"; then
        echo "guard round trip: rc=$grc err=$(cat "$TMP/guard.err")" >>"$GATE_OUT"
        rc=1
    fi
fi
if [ "$rc" -eq 0 ]; then
    printf 'format 1\naction main():\n    BogusOp\n' > "$TMP/bad.kazeasm"
    "$KAZE" asm "$TMP/bad.kazeasm" -o "$TMP/never.kazebc" --json > "$TMP/asm_bad.json" 2>&1
    if [ -f "$TMP/never.kazebc" ] || ! grep -q 'E_KAZE_BADCODE' "$TMP/asm_bad.json"; then
        echo "bad asm did not fail cleanly: $(cat "$TMP/asm_bad.json")" >>"$GATE_OUT"
        rc=1
    else
        echo "hello 5, guard trap 70 (E_KAZE_GUARD), bad asm refused without output" >>"$GATE_OUT"
    fi
fi
gate_end $rc

# ── 5. KAZESIG1 signature envelope ───────────────────────────────────────
gate_begin "KAZESIG1 sign-bc/run-bc fail-closed"
rc=0
seed="19eb2e20e649f1885c50be66bd6b84278f4cf1da37a719bfe21bcd11128d2c1a"
pub="b631f75195a339fd90599c0ca1c0185e5753358820b2f31260e99b8755a137df"
if [ -f "$TMP/hello.kazebc" ]; then
    "$KAZE" sign-bc "$TMP/hello.kazebc" --key "$seed" -o "$TMP/hello.sig" >>"$GATE_OUT" 2>&1 || rc=1
else
    rc=1
fi
if [ "$rc" -eq 0 ]; then
    out=$("$KAZE" run-bc "$TMP/hello.sig" --require-sig "$pub" 2>>"$GATE_OUT")
    if [ "$out" != "5" ]; then echo "signed run-bc printed '$out'" >>"$GATE_OUT"; rc=1; fi
    python3 - "$TMP/hello.sig" "$TMP/hello_tamp.sig" <<'PY'
import sys
b = bytearray(open(sys.argv[1], 'rb').read())
b[-1] ^= 1
open(sys.argv[2], 'wb').write(b)
PY
    "$KAZE" run-bc "$TMP/hello_tamp.sig" --require-sig "$pub" >/dev/null 2>&1
    trc=$?
    if [ "$trc" -eq 0 ]; then echo "tampered envelope was accepted" >>"$GATE_OUT"; rc=1; fi
    "$KAZE" run-bc "$TMP/hello.sig" --require-sig "0000000000000000000000000000000000000000000000000000000000000000" >/dev/null 2>&1
    wrc=$?
    if [ "$wrc" -eq 0 ]; then echo "wrong public key was accepted" >>"$GATE_OUT"; rc=1; fi
    head -c 60 "$TMP/hello.sig" > "$TMP/hello_trunc.sig"
    "$KAZE" run-bc "$TMP/hello_trunc.sig" --require-sig "$pub" >/dev/null 2>&1
    crc=$?
    if [ "$crc" -eq 0 ]; then echo "truncated envelope was accepted" >>"$GATE_OUT"; rc=1; fi
    cp "$TMP/hello.kazebc" "$TMP/hello_badinner.kazebc"
    printf '00' >> "$TMP/hello_badinner.kazebc"
    "$KAZE" sign-bc "$TMP/hello_badinner.kazebc" --key "$seed" -o "$TMP/hello_badinner.sig" >>"$GATE_OUT" 2>&1 || rc=1
    "$KAZE" run-bc "$TMP/hello_badinner.sig" --require-sig "$pub" --json-err > /dev/null 2> "$TMP/badinner.json"
    irc=$?
    if [ "$irc" -eq 0 ] || ! grep -q 'trailing' "$TMP/badinner.json"; then
        echo "signed invalid inner bytecode: rc=$irc $(cat "$TMP/badinner.json")" >>"$GATE_OUT"; rc=1
    fi
    if [ "$rc" -eq 0 ]; then
        echo "signed 5, tampered/wrong-key/truncated/invalid-inner refused" >>"$GATE_OUT"
    fi
fi
gate_end $rc

# ── 6. fuzzer: 50k mutated modules under ASan+UBSan ───────────────────────
gate_begin "fuzz_bc_verify: 50000 cases under ASan/UBSan"
python3 "$ROOT/scripts/fuzz/fuzz_bc_verify.py" --cases 50000 --asan --seed 1 \
    --kaze-bin "$KAZE" > "$TMP/fuzz.log" 2>&1
frc=$?
tail -1 "$TMP/fuzz.log" >>"$GATE_OUT"
if [ "$frc" -ne 0 ]; then
    tail -8 "$TMP/fuzz.log" >>"$GATE_OUT"
fi
gate_end $frc

# ── 7. regression cases ──────────────────────────────────────────────────
gate_begin "regression: verified_bytecode_addon + run_wasm_sandbox"
python3 "$ROOT/tests/regression/run.py" verified_bytecode_addon run_wasm_sandbox > "$TMP/reg.log" 2>&1
rrc=$?
tail -1 "$TMP/reg.log" >>"$GATE_OUT"
if [ "$rrc" -ne 0 ]; then tail -8 "$TMP/reg.log" >>"$GATE_OUT"; fi
gate_end $rrc

# ── 8. optional sandboxed wasm32 runner (plan 30.4) ───────────────────────
gate_begin "run-wasm sandbox (gated on wasmtime)"
W="$ROOT/tests/native/wasm"
rc=0
if command -v wasmtime >/dev/null 2>&1; then
    "$KAZE" run-wasm "$W/hello.wasm" >>"$GATE_OUT" 2>&1 || { echo "hello.wasm failed" >>"$GATE_OUT"; rc=1; }
    "$KAZE" run-wasm "$W/compute.wasm" --fuel 10000 >>"$GATE_OUT" 2>&1 || { echo "compute.wasm failed" >>"$GATE_OUT"; rc=1; }
    "$KAZE" run-wasm "$W/loop.wasm" --fuel 1000 > "$TMP/wasm_loop.out" 2>&1
    if [ $? -eq 0 ] || ! grep -q 'fuel' "$TMP/wasm_loop.out"; then
        echo "fuel cap not enforced: $(tail -2 "$TMP/wasm_loop.out")" >>"$GATE_OUT"; rc=1
    fi
    "$KAZE" run-wasm "$W/mem8mb.wasm" --max-mem-mb 1 > "$TMP/wasm_mem.out" 2>&1
    if [ $? -eq 0 ] || ! grep -q 'memory' "$TMP/wasm_mem.out"; then
        echo "memory cap not enforced: $(tail -2 "$TMP/wasm_mem.out")" >>"$GATE_OUT"; rc=1
    fi
    for f in import_foo import_wasi; do
        "$KAZE" run-wasm "$W/$f.wasm" > "$TMP/wasm_$f.out" 2>&1
        if [ $? -eq 0 ] || ! grep -q 'unknown import' "$TMP/wasm_$f.out"; then
            echo "$f was not refused: $(tail -2 "$TMP/wasm_$f.out")" >>"$GATE_OUT"; rc=1
        fi
    done
    wasm_note="pure compute ok; fuel/memory/import caps enforced"
else
    wasm_note="wasmtime not installed; engine-dependent checks skipped"
fi
"$KAZE" run-wasm "$W/not_wasm.wasm" > "$TMP/wasm_bad.out" 2>&1
if [ $? -ne 1 ] || ! grep -q 'E_KAZE_BADCODE' "$TMP/wasm_bad.out"; then
    echo "non-wasm input not rejected: $(cat "$TMP/wasm_bad.out")" >>"$GATE_OUT"; rc=1
fi
KAZE_WASMTIME="$TMP/no-such-wasmtime" "$KAZE" run-wasm "$W/hello.wasm" > "$TMP/wasm_missing.out" 2>&1
if [ $? -ne 127 ] || ! grep -q 'E_KAZE_HOST' "$TMP/wasm_missing.out"; then
    echo "missing engine diagnostic wrong: $(cat "$TMP/wasm_missing.out")" >>"$GATE_OUT"; rc=1
fi
echo "$wasm_note; non-wasm refused; missing engine diagnosed" >>"$GATE_OUT"
gate_end $rc

# ── 9. C libFuzzer target (plan 30.1) ─────────────────────────────────────
gate_begin "libFuzzer bc_verify target (ASan/UBSan)"
mkdir -p "$TMP/corpus"
cp "$ROOT"/examples/*.kazebc "$TMP/corpus/" 2>/dev/null || true
cp "$ROOT"/scripts/selftest/bytecode/*.kazebc "$TMP/corpus/" 2>/dev/null || true
FUZZ_CC=""
FUZZ_ERR="$TMP/fuzz_build.log"
: > "$FUZZ_ERR"
LLVM_PREFIX=$(brew --prefix llvm 2>/dev/null || true)
LLVM22_PREFIX=$(brew --prefix llvm@22 2>/dev/null || true)
LLVM23_PREFIX=$(brew --prefix llvm@23 2>/dev/null || true)
for cand in ${KAZE_FUZZ_CC:-} "${LLVM_PREFIX:-/nonexistent}/bin/clang" \
    "${LLVM23_PREFIX:-/nonexistent}/bin/clang" "${LLVM22_PREFIX:-/nonexistent}/bin/clang" \
    clang; do
    [ -n "$cand" ] || continue
    command -v "$cand" >/dev/null 2>&1 || continue
    if "$cand" -std=c99 -O1 -g -fsanitize=fuzzer,address,undefined \
        -fno-omit-frame-pointer -I "$ROOT/dist" \
        "$ROOT/tests/native/bc_verify_fuzz.c" "$ROOT/dist/kaze_bc_verify.c" \
        "$ROOT/dist/kaze_rt.c" -lm -o "$TMP/bc_verify_fuzz" >"$FUZZ_ERR" 2>&1; then
        FUZZ_CC="$cand"
        break
    fi
done
if [ -z "$FUZZ_CC" ]; then
    echo "no clang with libFuzzer available (tried KAZE_FUZZ_CC, Homebrew llvm, clang)" >>"$GATE_OUT"
    gate_end 77
else
    if ASAN_OPTIONS="$ASAN_LEAK" UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 \
        "$TMP/bc_verify_fuzz" -runs=20000 -max_len=4096 "$TMP/corpus" \
        > "$TMP/libfuzzer.log" 2>&1; then
        echo "$FUZZ_CC: $(grep -E '^Done [0-9]+ runs' "$TMP/libfuzzer.log" | tail -1)" >>"$GATE_OUT"
        gate_end 0
    else
        tail -20 "$TMP/libfuzzer.log" >>"$GATE_OUT"
        gate_end 1
    fi
fi

echo
echo "phase30: $PASS passed, $FAIL failed, $SKIP skipped"
if [ "$FAIL" -ne 0 ]; then
    exit 1
fi
exit 0
