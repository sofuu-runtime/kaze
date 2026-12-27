#!/usr/bin/env bash
# backend-diff.sh -- prove --backend=native, --backend=c99 and the bytecode VM agree.
#
# For every fixture under tests/native/cases this script builds the program
# twice: once through the QBE native host, once through the authoritative C99
# emitter and a C compiler.  stdout, stderr and the exit status must match
# byte-for-byte, including the E_KAZE_* trap text.  It also runs the fixture in
# the bytecode VM (tests/native/vm_runner.c over dist/kaze_vm.c after
# `kaze compile`) and compares exit status, stdout and the stderr error code;
# constructs the VM does not implement must be refused upfront by
# `kaze check --backend=bytecode`.  It also runs the ABI layout assertions and
# measures the 1k-LOC cold path.
#
#   bash scripts/backend-diff.sh                 # cases + ABI + latency
#   bash scripts/backend-diff.sh --full          # also 72 strict + 22 stdlib programs
#   bash scripts/backend-diff.sh --no-latency    # skip the timing probe
#   bash scripts/backend-diff.sh --only div      # substring filter
#   bash scripts/backend-diff.sh --list          # case names
#
# Environment: KAZE_BIN, KAZE_NATIVE_BIN, KAZE_NATIVE_TARGET, CC.
set -u
ROOT=$(cd "$(dirname "$0")/.." && pwd)
KAZE=${KAZE_BIN:-$ROOT/bin/kaze}
NATIVE=${KAZE_NATIVE_BIN:-$ROOT/bin/kaze-native}
CC=${CC:-cc}
ONLY=''
LATENCY=1
FULL=0
want_list=0
want_only=0
for arg in "$@"; do
    case "$arg" in
        --list) want_list=1 ;;
        --full) FULL=1 ;;
        --no-latency) LATENCY=0 ;;
        --only) want_only=1 ;;
        --only=*) ONLY=${arg#--only=} ;;
    esac
done
if [ "$want_only" -eq 1 ]; then
    while [ "$#" -gt 0 ]; do
        if [ "$1" = '--only' ] && [ "$#" -ge 2 ]; then ONLY=$2; fi
        shift
    done
fi
if [ "$want_list" -eq 1 ]; then
    for f in "$ROOT"/tests/native/cases/*.kaze; do basename "$f" .kaze; done
    exit 0
fi

die() { echo "backend-diff: $*" >&2; exit 2; }
[ -x "$KAZE" ] || die "missing compiler $KAZE (build it first)"
if [ ! -x "$NATIVE" ]; then
    bash "$ROOT/scripts/build-native.sh" >/dev/null || die "could not build kaze-native"
fi

# The oracle below is `emit-c` plus a direct C compile: it deliberately skips
# the checker so the fixtures can exercise runtime semantics (IEEE division,
# undeclared log) that the checker rejects.  The native host must use the same
# post-check program, so tell it not to re-run the checker.
export KAZE_NATIVE_NO_CHECK=1

TMP=$(mktemp -d "${TMPDIR:-/tmp}/kaze-backend-diff.XXXXXX") || die "mktemp"
trap 'rm -rf "$TMP"' EXIT

VM_RUNNER="$TMP/vm_runner"
if ! "$CC" -std=c99 -O1 -w -I "$ROOT/dist" "$ROOT/tests/native/vm_runner.c" \
        "$ROOT/dist/kaze_vm.c" "$ROOT/dist/kaze_bc_verify.c" "$ROOT/dist/kaze_rt.c" -lm -o "$VM_RUNNER" 2>"$TMP/vm_runner.err"; then
    die "could not build the VM runner: $(head -3 "$TMP/vm_runner.err")"
fi

err_code() {
    grep -oE 'E_[A-Z0-9_]+' "$1" 2>/dev/null | head -1
}

cases=0; passed=0; failed=0; unsupported=0
vm_cases=0; vm_passed=0; vm_refused=0; vm_na=0; vm_failed=0
for src in "$ROOT"/tests/native/cases/*.kaze; do
    name=$(basename "$src" .kaze)
    case "$name" in
        *"$ONLY"*) ;;
        *) continue ;;
    esac
    cases=$((cases + 1))
    nout="$TMP/$name.n.out"; nerr="$TMP/$name.n.err"
    cout="$TMP/$name.c.out"; cerr="$TMP/$name.c.err"
    # One optional line of program arguments, whitespace separated.  This is
    # how parameterized main cases carry `--arg d=4`; values with spaces are
    # not supported by this harness.
    case_args=()
    if [ -f "${src%.kaze}.args" ]; then
        while IFS= read -r line; do
            [ -n "$line" ] || continue
            read -r -a words <<< "$line"
            case_args+=("${words[@]}")
        done < "${src%.kaze}.args"
    fi
    "$NATIVE" run "$src" ${case_args[@]+"${case_args[@]}"} >"$nout" 2>"$nerr"
    nrc=$?
    if grep -q 'E_KAZE_BACKEND_UNSUPPORTED' "$nerr" 2>/dev/null; then
        unsupported=$((unsupported + 1))
        printf 'UNSUPPORTED %-22s %s\n' "$name" "$(head -1 "$nerr")"
        continue
    fi
    if ! "$KAZE" emit-c "$src" >"$TMP/$name.c" 2>"$TMP/$name.emit.err"; then
        failed=$((failed + 1))
        printf 'FAIL        %-22s emit-c failed\n' "$name"
        continue
    fi
    if ! "$CC" -std=c99 -O1 -w -I "$ROOT/dist" "$TMP/$name.c" \
            "$ROOT/dist/kaze_rt.c" "$ROOT/dist/kaze_fs.c" -lm -o "$TMP/$name.c99" 2>"$TMP/$name.cc.err"; then
        failed=$((failed + 1))
        printf 'FAIL        %-22s C99 build failed\n' "$name"
        continue
    fi
    "$TMP/$name.c99" ${case_args[@]+"${case_args[@]}"} >"$cout" 2>"$cerr"
    crc=$?
    # A case may carry a golden stdout in <name>.out. Without one the two
    # backends are only compared with each other, which cannot catch a defect
    # they share (for-each over text iterated nothing in both emitters).
    golden_ok=1
    if [ -f "${src%.kaze}.out" ] && ! cmp -s "$cout" "${src%.kaze}.out"; then
        golden_ok=0
    fi
    # ── VM leg: compare bytecode execution with the C99 oracle ────────────
    # Exit status, stdout and the stderr error code must agree. A construct the
    # VM does not implement must be refused upfront by
    # `kaze check --backend=bytecode`; a fixture whose behavior depends on the
    # checker being bypassed cannot be compiled to bytecode through the front
    # end and is reported explicitly as N/A, never silently skipped.
    vm_status="match"
    vm_note=""
    "$KAZE" check --backend=bytecode "$src" >"$TMP/$name.vmcheck.out" 2>&1
    if grep -q 'E_KAZE_BACKEND_UNSUPPORTED' "$TMP/$name.vmcheck.out"; then
        vm_status="refused"
        vm_refused=$((vm_refused + 1))
        vm_note="kaze check --backend=bytecode names E_KAZE_BACKEND_UNSUPPORTED"
    elif [ -f "${src%.kaze}.vm-na" ]; then
        vm_status="na"
        vm_na=$((vm_na + 1))
        vm_note=$(head -1 "${src%.kaze}.vm-na")
    elif ! "$KAZE" compile "$src" >"$TMP/$name.hex" 2>"$TMP/$name.vm.emit.err"; then
        "$KAZE" check "$src" >"$TMP/$name.vm.chk.out" 2>&1
        chk_rc=$?
        if [ "$chk_rc" -ne 0 ] && grep -qE 'E_[A-Z0-9_]+' "$TMP/$name.vm.chk.out"; then
            vm_status="na"
            vm_na=$((vm_na + 1))
            vm_note="kaze compile refused (kaze check names $(err_code "$TMP/$name.vm.chk.out")); the fixture exercises runtime semantics the checker rejects"
        else
            vm_status="mismatch"
            vm_failed=$((vm_failed + 1))
            vm_note="kaze compile refused although kaze check passed"
        fi
    else
        vm_cases=$((vm_cases + 1))
        "$VM_RUNNER" "$TMP/$name.hex" ${case_args[@]+"${case_args[@]}"} >"$TMP/$name.vm.out" 2>"$TMP/$name.vm.err"
        vrc=$?
        ccode=$(err_code "$cerr")
        vcode=$(err_code "$TMP/$name.vm.err")
        if [ "$vrc" -eq "$crc" ] && cmp -s "$cout" "$TMP/$name.vm.out" && [ "$ccode" = "$vcode" ]; then
            vm_passed=$((vm_passed + 1))
        else
            vm_status="mismatch"
            vm_failed=$((vm_failed + 1))
            vm_note="vm rc=$vrc c99 rc=$crc vm_out=[$(head -1 "$TMP/$name.vm.out")] c99_out=[$(head -1 "$cout")] vm_err=[$(head -1 "$TMP/$name.vm.err")] c99_err=[$(head -1 "$cerr")]"
        fi
    fi
    case_ok=1
    if [ "$golden_ok" -ne 1 ] || [ "$nrc" -ne "$crc" ] || ! cmp -s "$nout" "$cout" || ! cmp -s "$nerr" "$cerr" || [ "$vm_status" = "mismatch" ]; then
        case_ok=0
    fi
    if [ "$case_ok" -eq 1 ]; then
        passed=$((passed + 1))
        printf 'PASS        %-22s rc=%d\n' "$name" "$nrc"
    else
        failed=$((failed + 1))
        printf 'FAIL        %-22s native rc=%d c99 rc=%d\n' "$name" "$nrc" "$crc"
        if [ "$golden_ok" -eq 0 ]; then
            printf '    stdout differs from %s\n' "$(basename "${src%.kaze}.out")"
            diff -u "${src%.kaze}.out" "$cout" | sed 's/^/    /' | head -12
        fi
        diff -u "$cout" "$nout" | sed 's/^/    /' | head -12
        diff -u "$cerr" "$nerr" | sed 's/^/    /' | head -12
    fi
    if [ "$vm_status" = "refused" ]; then
        printf 'VM REFUSED  %-22s %s\n' "$name" "$vm_note"
    elif [ "$vm_status" = "na" ]; then
        printf 'VM N/A      %-22s %s\n' "$name" "$vm_note"
    elif [ "$vm_status" = "mismatch" ]; then
        printf 'VM MISMATCH %-22s %s\n' "$name" "$vm_note"
    fi
done

full_cases=0; full_passed=0; full_refused=0; full_failed=0
if [ "$FULL" -eq 1 ] && [ "$ONLY" = '' ]; then
    # Whole programs, run through the unified front end exactly as a user
    # would. The fixture loop above deliberately disables the checker for
    # runtime-semantics cases; these suites must include it, so drop it here.
    unset KAZE_NATIVE_NO_CHECK
    ftmp="$TMP/full"
    mkdir -p "$ftmp"

    # A backend gap is no longer a skip: the compiler must refuse the pair
    # upfront in `kaze check`, and this harness proves that refusal instead of
    # waiving the divergence. A native run that says UNSUPPORTED without the
    # matching check-time diagnostic is a failure.
    waivers="$ROOT/scripts/backend-diff.waivers"
    if [ -f "$waivers" ] && awk '$1 !~ /^#/ && NF > 0 { found = 1 } END { exit !found }' "$waivers"; then
        die "backend-diff.waivers still has entries; unsupported backends must be refused in kaze check"
    fi
    refused() {
        "$KAZE" check --backend=native "$1" >"$TMP/refused.out" 2>&1
        grep -q 'E_KAZE_BACKEND_UNSUPPORTED' "$TMP/refused.out"
    }

    for src in "$ROOT"/tests/fixtures/strict/*.kaze; do
        [ -f "$src" ] || continue
        name=$(basename "$src" .kaze)
        full_cases=$((full_cases + 1))
        expect=$(sed -n 's/^# expect: *//p' "$src" | head -1 | awk '{print $1}')
        [ -n "$expect" ] || expect='<missing>'
        # The verdict is the contract for a strict fixture. Comparing the two
        # backends only with each other was not enough: eighteen fixtures that
        # were really emitted C failed identically in both and counted as
        # passes until this check compared them with their own header.
        "$KAZE" check "$src" >"$ftmp/$name.check.out" 2>&1
        chk=$?
        runnable=0
        if [ "$chk" -eq 0 ] && grep -q '^check: ok' "$ftmp/$name.check.out"; then
            # The header may promise a run-time trap rather than a diagnostic
            # (`recursion_depth_exceeded` is accepted by the checker and stops
            # only when the VM counts the frames). Either way the program runs.
            runnable=1
        elif [ "$chk" -eq 1 ] && [ "$expect" != "ok" ] && [ "$expect" != "<missing>" ] && grep -q -- "$expect" "$ftmp/$name.check.out"; then
            # A refused program is a front-end case: refusing it with its named
            # code is the whole test, and there is nothing to execute.
            full_passed=$((full_passed + 1))
            continue
        fi
        if [ "$runnable" -ne 1 ]; then
            full_failed=$((full_failed + 1))
            printf 'FULL FAIL   %-22s verdict is not %s\n' "$name" "$expect"
            sed -n '1,4p' "$ftmp/$name.check.out" | sed 's/^/    /'
            continue
        fi
        # A positive control is also a runnable program: both emitters must
        # agree on what it prints and how it exits. Arguments live next to the
        # source in <name>.args, the same convention as tests/native/cases.
        case_args=()
        if [ -f "${src%.kaze}.args" ]; then
            while IFS= read -r line; do
                [ -n "$line" ] || continue
                read -r -a words <<< "$line"
                case_args+=("${words[@]}")
            done < "${src%.kaze}.args"
        fi
        "$KAZE" run --backend=native "$src" ${case_args[@]+"${case_args[@]}"} >"$ftmp/$name.n.out" 2>"$ftmp/$name.n.err"; nrc=$?
        "$KAZE" run "$src" ${case_args[@]+"${case_args[@]}"} >"$ftmp/$name.c.out" 2>"$ftmp/$name.c.err"; crc=$?
        if grep -q 'E_KAZE_BACKEND_UNSUPPORTED' "$ftmp/$name.n.err" 2>/dev/null; then
            if refused "$src"; then
                full_refused=$((full_refused + 1))
                printf 'FULL REFUSED %-22s kaze check --backend=native names E_KAZE_BACKEND_UNSUPPORTED\n' "$name"
                continue
            fi
            full_failed=$((full_failed + 1))
            printf 'FULL FAIL   %-22s native does not implement it and kaze check does not refuse it\n' "$name"
            continue
        fi
        if [ "$nrc" -eq "$crc" ] && cmp -s "$ftmp/$name.n.out" "$ftmp/$name.c.out" && cmp -s "$ftmp/$name.n.err" "$ftmp/$name.c.err"; then
            if [ "$expect" != "ok" ] && [ "$expect" != "<missing>" ] && ! grep -q -- "$expect" "$ftmp/$name.c.err"; then
                full_failed=$((full_failed + 1))
                printf 'FULL FAIL   %-22s ran without stopping at %s\n' "$name" "$expect"
                sed -n '1,4p' "$ftmp/$name.c.err" | sed 's/^/    /'
                continue
            fi
            full_passed=$((full_passed + 1))
        else
            full_failed=$((full_failed + 1))
            printf 'FULL FAIL   %-22s native rc=%d c99 rc=%d\n' "$name" "$nrc" "$crc"
            diff -u "$ftmp/$name.c.out" "$ftmp/$name.n.out" | sed 's/^/    /' | head -8
            diff -u "$ftmp/$name.c.err" "$ftmp/$name.n.err" | sed 's/^/    /' | head -8
        fi
    done
    for src in "$ROOT"/tests/stdlib/*_test.kaze; do
        [ -f "$src" ] || continue
        name=$(basename "$src" _test.kaze)
        full_cases=$((full_cases + 1))
        "$NATIVE" run "$src" --ticks 4 >"$ftmp/$name.n.out" 2>"$ftmp/$name.n.err"; nrc=$?
        "$KAZE" run "$src" --ticks 4 >"$ftmp/$name.c.out" 2>"$ftmp/$name.c.err"; crc=$?
        if grep -q 'E_KAZE_BACKEND_UNSUPPORTED' "$ftmp/$name.n.err" 2>/dev/null && refused "$src"; then
            full_refused=$((full_refused + 1))
            printf 'FULL REFUSED %-22s kaze check --backend=native names E_KAZE_BACKEND_UNSUPPORTED\n' "$name"
            continue
        fi
        if [ "$nrc" -eq "$crc" ] && cmp -s "$ftmp/$name.n.out" "$ftmp/$name.c.out" && cmp -s "$ftmp/$name.n.err" "$ftmp/$name.c.err"; then
            full_passed=$((full_passed + 1))
        else
            full_failed=$((full_failed + 1))
            printf 'FULL FAIL   %-22s native rc=%d c99 rc=%d\n' "$name" "$nrc" "$crc"
            diff -u "$ftmp/$name.c.out" "$ftmp/$name.n.out" | sed 's/^/    /' | head -8
            diff -u "$ftmp/$name.c.err" "$ftmp/$name.n.err" | sed 's/^/    /' | head -8
        fi
    done
    # Universal-parallelism semantic programs. The native backend runs the
    # ordered loop sequentially; stdout and exit status must still match.
    for name in test_map test_filter test_pfor; do
        src="$ROOT/tests/parallel/$name.kaze"
        [ -f "$src" ] || continue
        full_cases=$((full_cases + 1))
        "$NATIVE" run "$src" >"$ftmp/$name.n.out" 2>"$ftmp/$name.n.err"; nrc=$?
        "$KAZE" run "$src" >"$ftmp/$name.c.out" 2>"$ftmp/$name.c.err"; crc=$?
        if [ "$nrc" -eq "$crc" ] && cmp -s "$ftmp/$name.n.out" "$ftmp/$name.c.out" && cmp -s "$ftmp/$name.n.err" "$ftmp/$name.c.err"; then
            full_passed=$((full_passed + 1))
        else
            full_failed=$((full_failed + 1))
            printf 'FULL FAIL   %-22s native rc=%d c99 rc=%d\n' "$name" "$nrc" "$crc"
            diff -u "$ftmp/$name.c.out" "$ftmp/$name.n.out" | sed 's/^/    /' | head -8
        fi
    done
    printf 'FULL        %d of %d match, %d refused upfront with E_KAZE_BACKEND_UNSUPPORTED\n' "$full_passed" "$full_cases" "$full_refused"
fi

abi=1
if [ "$ONLY" = '' ]; then
    abi=0
    if abi_out=$(bash "$ROOT/tests/native/abi-layout.sh" 2>&1); then
        abi=1
        printf 'ABI         %s\n' "$abi_out"
    else
        printf 'ABI         FAIL\n'
        printf '%s\n' "$abi_out" | sed 's/^/    /'
    fi
fi

latency_line='latency skipped'
latency_ok=1
if [ "$LATENCY" -eq 1 ] && [ "$ONLY" = '' ]; then
    gen="$TMP/latency-1k.kaze"
    {
        i=0
        while [ "$i" -lt 330 ]; do
            printf 'action helper%s(x: num) -> num:\n    return x + %s\n\n' "$i" "$((i % 7))"
            i=$((i + 1))
        done
        printf 'action main() -> num:\n    return helper329(1)\n'
    } >"$gen"
    if command -v python3 >/dev/null 2>&1; then
        measured=$(python3 - "$NATIVE" "$gen" "$TMP" <<'PY'
import subprocess, sys, time
native, gen, tmp = sys.argv[1:4]
def best(cmd):
    out = 1e9
    for _ in range(5):
        t = time.perf_counter()
        p = subprocess.run(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
        if p.returncode != 0:
            return 0.0
        out = min(out, (time.perf_counter() - t) * 1000.0)
    return out
front = best([native, "asm", gen, "-o", tmp + "/lat.s"])
full = best([native, "build", gen, "-o", tmp + "/lat.bin"])
print(f"{front:.1f} {full:.1f}")
PY
)
        front=$(printf '%s' "$measured" | cut -d' ' -f1)
        full=$(printf '%s' "$measured" | cut -d' ' -f2)
        front=${front:-0}; full=${full:-0}
        # The front end + vendored QBE is the part the backend owns and the
        # plan's <50 ms budget. The system as/ld pass is reported separately.
        if awk -v f="$front" 'BEGIN { exit !(f > 0 && f < 50) }'; then
            latency_ok=1
        else
            latency_ok=0
        fi
        latency_line="front-end+QBE ${front} ms, full as+ld ${full} ms"
    else
        latency_line='python3 missing; timing not measured'
    fi
fi

abi_label='ABI assertions'
if [ "$ONLY" != '' ]; then abi_label='ABI skipped'; fi
full_label=''
if [ "$FULL" -eq 1 ]; then full_label="; full $full_passed/$full_cases"; fi
vm_label="vm $vm_passed/$vm_cases compare, $vm_refused refused upfront, $vm_na N/A"
if [ "$failed" -eq 0 ] && [ "$full_failed" -eq 0 ] && [ "$vm_failed" -eq 0 ] && [ "$abi" -eq 1 ] && [ "$latency_ok" -eq 1 ] && [ "$unsupported" -eq 0 ]; then
    echo "backend-diff: OK $passed of $cases cases$full_label; $vm_label; $abi_label; $latency_line"
    exit 0
fi
if [ "$cases" -eq 0 ]; then
    echo "backend-diff: no cases matched" >&2
    exit 1
fi
echo "backend-diff: FAIL $passed of $cases cases$full_label, $unsupported unsupported, $full_failed full failures, $vm_failed VM mismatches; $abi_label; $latency_line"
exit 1
