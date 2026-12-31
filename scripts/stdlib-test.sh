#!/usr/bin/env bash
# stdlib-test.sh -- run every standard-library test.
#
# A test is a Kaze program under tests/stdlib/ named *_test.kaze. It imports the library
# with `use`, so it is flattened first (the compiler reads one file and has no loader),
# then checked and run. A test passes when it exits 0 and prints no FAIL line; it prints
# `OK <name>: <n> checks` when every assertion held.
#
# ASan=1 additionally rebuilds the emitted C with -fsanitize=address and runs it again,
# which is how the Phase 11 leak gate is measured.
set -u
cd "$(dirname "$0")/.." || exit 2
ROOT=$(pwd)
KAZE="${KAZE_BIN:-$ROOT/bin/kaze}"
HOST="${KAZE_HOST:-$ROOT/bin/kaze}"
CC=${CC:-cc}
ASAN=${ASAN:-0}

if [ ! -x "$KAZE" ]; then echo "stdlib-test: no compiler at $KAZE" >&2; exit 2; fi

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
printf '{"deny":[]}\n' > "$tmp/policy.json"

pass=0; fail=0; checks=0
STDLIB_DIR=${KAZE_STDLIB_DIR:-$ROOT/tests/stdlib}
for src in "$STDLIB_DIR"/*_test.kaze; do
    [ -f "$src" ] || continue
    name=$(basename "$src" _test.kaze)
    abs_src="$src"
    # A suite can declare the arena ceiling its own vectors need. Correctness
    # suites use this when a finite computation legitimately churns more than the
    # runtime's unattended default; the Plan 17 memory gate still owns footprint.
    arena_max=$(sed -n 's/^# arena-max: //p' "$abs_src" | head -1)
    # 'kaze check' exits 0 on valid multi-file imports via module.kaze.
    "$KAZE" check "$abs_src" > "$tmp/$name.check" 2>&1
    if grep -qE 'E_KAZE' "$tmp/$name.check"; then
        echo "FAIL  $name (check)"; grep -E 'E_KAZE' "$tmp/$name.check" | head -3 | sed 's/^/    /'; fail=$((fail + 1)); continue
    fi
    if [ -n "${arena_max:-}" ]; then
        out=$( cd "$tmp" && KAZE_ARENA_MAX_BYTES="$arena_max" "$HOST" run "$abs_src" 2>&1 )
    else
        out=$( cd "$tmp" && "$HOST" run "$abs_src" 2>&1 )
    fi
    rc=$?
    # Suite names carry digits (sha256, ed25519), so the character class has to as well.
    n=$(printf '%s' "$out" | sed -n 's/.*OK [a-z0-9_]*: \([0-9]*\) checks.*/\1/p' | head -1)
    if [ "$rc" -eq 0 ] && [ "${n:-0}" -gt 0 ] && ! printf '%s' "$out" | grep -q 'FAIL'; then
        printf 'PASS  %-22s %s checks\n' "$name" "${n:-?}"
        pass=$((pass + 1)); checks=$((checks + ${n:-0}))
    else
        printf 'FAIL  %-22s exit %d\n' "$name" "$rc"
        printf '%s' "$out" | grep 'FAIL' | head -4 | sed 's/^/    /'
        fail=$((fail + 1))
    fi
    # Plan 39: every suite must pass on C99, native QBE, and KAZEBC2.
    # Honour the same arena ceiling the C99 path uses; native Ed25519 churns
    # past the 4 GiB unattended default.
    if [ -n "${arena_max:-}" ]; then
        native_out=$( cd "$tmp" && KAZE_ARENA_MAX_BYTES="$arena_max" "$HOST" run --backend=native "$abs_src" 2>&1 )
    else
        native_out=$( cd "$tmp" && "$HOST" run --backend=native "$abs_src" 2>&1 )
    fi
    native_rc=$?
    native_n=$(printf '%s' "$native_out" | sed -n 's/.*OK [a-z0-9_]*: \([0-9]*\) checks.*/\1/p' | head -1)
    if [ "$native_rc" -eq 0 ] && [ "${native_n:-0}" -gt 0 ] && ! printf '%s' "$native_out" | grep -q 'FAIL'; then
        printf '      %-22s native: ok\n' "$name"
    else
        printf 'FAIL  %-22s native exit %d\n' "$name" "$native_rc"
        printf '%s\n' "$native_out" | tail -4 | sed 's/^/    /'
        fail=$((fail + 1))
    fi
    if "$HOST" emit-kir-bc "$abs_src" -o "$tmp/$name.kazebc2" > "$tmp/$name.bc.emit" 2>&1; then
        if [ -n "${arena_max:-}" ]; then
            bc_out=$( cd "$tmp" && KAZE_ARENA_MAX_BYTES="$arena_max" "$HOST" run-kir-bc "$tmp/$name.kazebc2" 2>&1 )
        else
            bc_out=$( cd "$tmp" && "$HOST" run-kir-bc "$tmp/$name.kazebc2" 2>&1 )
        fi
        bc_rc=$?
        bc_n=$(printf '%s' "$bc_out" | sed -n 's/.*OK [a-z0-9_]*: \([0-9]*\) checks.*/\1/p' | head -1)
        if [ "$bc_rc" -eq 0 ] && [ "${bc_n:-0}" -gt 0 ] && ! printf '%s' "$bc_out" | grep -q 'FAIL'; then
            printf '      %-22s bc: ok\n' "$name"
        else
            printf 'FAIL  %-22s bc exit %d\n' "$name" "$bc_rc"
            printf '%s\n' "$bc_out" | tail -4 | sed 's/^/    /'
            fail=$((fail + 1))
        fi
    else
        printf 'FAIL  %-22s emit-kir-bc\n' "$name"
        head -3 "$tmp/$name.bc.emit" | sed 's/^/    /'
        fail=$((fail + 1))
    fi
    if [ "$ASAN" = "1" ]; then
        if "$KAZE" emit-c "$abs_src" > "$tmp/$name.c" 2>/dev/null; then
            asan_srcs="dist/kaze_rt.c dist/kaze_fs.c"
            asan_libs="-lm"
            if grep -q 'kaze_bitfield.h' "$tmp/$name.c"; then
                asan_srcs="$asan_srcs dist/kaze_bitfield.c"
            fi
            if grep -q 'kaze_ioq.h' "$tmp/$name.c"; then
                asan_srcs="$asan_srcs dist/kaze_ioq.c"
                asan_libs="$asan_libs -pthread"
            fi
            if grep -q 'kaze_tensor.h' "$tmp/$name.c"; then
                asan_srcs="$asan_srcs dist/kaze_tensor.c dist/kaze_quant.c dist/kaze_gguf.c dist/kaze_llama.c dist/kaze_tokenizer.c dist/kaze_autograd.c dist/kaze_gemm_avx2.c dist/kaze_dataset.c dist/kaze_safetensors.c dist/kaze_image.c dist/kaze_gpu.c"
                asan_libs="$asan_libs -pthread"
            fi
            if "$CC" -std=c99 -g -fsanitize=address,undefined -fno-omit-frame-pointer \
                -I dist "$tmp/$name.c" $asan_srcs $asan_libs -o "$tmp/$name.asan" 2>"$tmp/$name.asan.cc"; then
            # LeakSanitizer does not exist on Darwin; there ASan still checks overflows and
            # UBSan still checks undefined behaviour, and the arena has its own accounting.
            leakopt="detect_leaks=1"
            case $(uname -s) in Darwin) leakopt="detect_leaks=0" ;; esac
            if [ -n "${arena_max:-}" ]; then
                asan_env="KAZE_ARENA_MAX_BYTES=$arena_max"
            else
                asan_env=""
            fi
            if ( cd "$tmp" && env $asan_env ASAN_OPTIONS="$leakopt" ./"$name.asan" --ticks 4 > "$tmp/$name.asan.out" 2>&1 ); then
                printf '      %-22s asan: clean\n' "$name"
            else
                printf 'FAIL  %-22s asan reported a problem\n' "$name"
                grep -E 'ERROR|SUMMARY|runtime error' "$tmp/$name.asan.out" | head -3 | sed 's/^/    /'
                fail=$((fail + 1))
            fi
            else
                printf 'FAIL  %-22s asan build failed\n' "$name"
                head -3 "$tmp/$name.asan.cc" | sed 's/^/    /'
                fail=$((fail + 1))
            fi
        else
            printf 'FAIL  %-22s emit-c failed\n' "$name"
            fail=$((fail + 1))
        fi
    fi
done

echo
echo "stdlib-test: $pass passed, $fail failed, $checks assertions (ASan=$ASAN)"
[ "$fail" -eq 0 ]