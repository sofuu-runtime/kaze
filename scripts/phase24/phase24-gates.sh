#!/usr/bin/env bash
# phase24-gates.sh -- Plan 24 binary I/O, bitplanes and the async block queue.
#
#   bash scripts/phase24/phase24-gates.sh
#
# Gates
#   1. std/bin, std/bit and std/ioq builtins require `needs: memory`
#   2. the three stdlib suites run on the C99 backend
#   3. the same suites are clean under ASan/UBSan
#   4. native NEON/POPCNT == forced C99 SWAR, exact 0 diff, ASan/UBSan clean
#   5. the async queue stress is ASan/UBSan clean and TSan clean where available
#   6. the embedded runtime carries bitfield/ioq and the three modules
#   7. a lone `kaze` binary with no dist/ or checkout resolves all three
set -u
cd "$(dirname "$0")/../.." || exit 2
ROOT=$(pwd)
CC=${CC:-cc}
WORK=$(mktemp -d "${TMPDIR:-/tmp}/kaze-phase24.XXXXXX") || exit 2
trap 'rm -rf "$WORK"' EXIT
PASS=0
FAIL=0

run() {
    name=$1
    shift
    printf '%-44s ' "$name"
    if out=$("$@" 2>&1); then
        printf 'PASS  %s\n' "$(printf '%s' "$out" | tail -1 | cut -c1-72)"
        PASS=$((PASS + 1))
    else
        printf 'FAIL\n'
        printf '%s\n' "$out" | tail -8 | sed 's/^/    /'
        FAIL=$((FAIL + 1))
    fi
}

asan_opts=detect_leaks=0
case $(uname -s) in
    Linux) asan_opts=detect_leaks=1 ;;
esac

# ---- 1. capability ---------------------------------------------------------
cap_ok=1
cat >"$WORK/cap_bin.kaze" <<'EOF'
needs log
action main() -> num:
    let b = bin_buffer_new(8)
    return 0
EOF
cat >"$WORK/cap_bit.kaze" <<'EOF'
needs log
action main() -> num:
    let b = bitplane_new(2, 8)
    return 0
EOF
cat >"$WORK/cap_ioq.kaze" <<'EOF'
needs log
action main() -> num:
    let q = ioq_queue_open(0, 1, 1)
    return 0
EOF
for f in cap_bin cap_bit cap_ioq; do
    if "$ROOT/bin/kaze" check "$WORK/$f.kaze" >"$WORK/$f.out" 2>&1 ||
       ! grep -q 'E_CAP_UNDECLARED' "$WORK/$f.out"; then
        cap_ok=0
    fi
done
run 'std/bin, std/bit, std/ioq need memory' test "$cap_ok" -eq 1

# A wrong arity must be a deterministic compile error, not a C type error.
cat >"$WORK/arity.kaze" <<'EOF'
needs log, memory
action main() -> num:
    let b = bin_buffer_new(8, 9)
    return 0
EOF
if "$ROOT/bin/kaze" check "$WORK/arity.kaze" >"$WORK/arity.out" 2>&1 ||
   ! grep -q 'E_KAZE_ARITY' "$WORK/arity.out"; then
    run 'binary builtins enforce fixed arity' false
else
    run 'binary builtins enforce fixed arity' true
fi

# ---- 2. stdlib suites ------------------------------------------------------
run 'bin suite (c99)' bash -c "cd '$WORK' && '$ROOT/bin/kaze' run '$ROOT/tests/stdlib/bin_test.kaze'"
run 'bit suite (c99)' bash -c "cd '$WORK' && '$ROOT/bin/kaze' run '$ROOT/tests/stdlib/bit_test.kaze'"
run 'ioq suite (c99)' bash -c "cd '$WORK' && '$ROOT/bin/kaze' run '$ROOT/tests/stdlib/ioq_test.kaze'"

# ---- 3. sanitized Kaze programs -------------------------------------------
for suite in bin bit ioq; do
    run "$suite suite (ASan/UBSan)" bash -c \
        "cd '$WORK' && ASAN_OPTIONS='$asan_opts' '$ROOT/bin/kaze' run --asan '$ROOT/tests/stdlib/${suite}_test.kaze'"
done

# ---- 4. bitfield parity ----------------------------------------------------
if "$CC" -std=c99 -O2 -I "$ROOT/dist" "$ROOT/scripts/phase24/test_bitfield.c" \
        "$ROOT/dist/kaze_bitfield.c" -o "$WORK/bitfield.native" 2>"$WORK/bitfield.cc.err" &&
   "$CC" -std=c99 -O2 -DKAZE_BP_FORCE_SWAR -I "$ROOT/dist" \
        "$ROOT/scripts/phase24/test_bitfield.c" "$ROOT/dist/kaze_bitfield.c" \
        -o "$WORK/bitfield.swar" 2>>"$WORK/bitfield.cc.err" &&
   "$WORK/bitfield.native" >"$WORK/bitfield.native.out" 2>&1 &&
   "$WORK/bitfield.swar" >"$WORK/bitfield.swar.out" 2>&1 &&
   grep -q 'failures=0' "$WORK/bitfield.native.out" &&
   grep -q 'failures=0' "$WORK/bitfield.swar.out" &&
   diff -q "$WORK/bitfield.native.out" "$WORK/bitfield.swar.out" >/dev/null; then
    printf '%-44s PASS  %s\n' 'NEON/POPCNT == SWAR (0 diff)' "$(tail -1 "$WORK/bitfield.native.out")"
    PASS=$((PASS + 1))
else
    printf '%-44s FAIL\n' 'NEON/POPCNT == SWAR (0 diff)'
    tail -6 "$WORK/bitfield.cc.err" "$WORK/bitfield.native.out" "$WORK/bitfield.swar.out" 2>/dev/null | sed 's/^/    /'
    FAIL=$((FAIL + 1))
fi

if "$CC" -std=c99 -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer \
        -I "$ROOT/dist" "$ROOT/scripts/phase24/test_bitfield.c" \
        "$ROOT/dist/kaze_bitfield.c" -o "$WORK/bitfield.asan" 2>"$WORK/bitfield.asan.err" &&
   (cd "$WORK" && ASAN_OPTIONS="$asan_opts" ./bitfield.asan >"$WORK/bitfield.asan.out" 2>&1) &&
   grep -q 'failures=0' "$WORK/bitfield.asan.out"; then
    printf '%-44s PASS  %s\n' 'bitfield ASan/UBSan' "$(tail -1 "$WORK/bitfield.asan.out")"
    PASS=$((PASS + 1))
else
    printf '%-44s FAIL\n' 'bitfield ASan/UBSan'
    tail -6 "$WORK/bitfield.asan.err" "$WORK/bitfield.asan.out" 2>/dev/null | sed 's/^/    /'
    FAIL=$((FAIL + 1))
fi

# The hardware CRC32C path and the portable table path must produce the same
# block checksums; the queue harness mixes both into its digest.
if "$CC" -std=c99 -O2 -pthread -DKAZE_FS_NO_ARENA -I "$ROOT/dist" \
        "$ROOT/scripts/phase24/test_ioq.c" "$ROOT/dist/kaze_ioq.c" \
        "$ROOT/dist/kaze_fs.c" -o "$WORK/ioq.native" 2>"$WORK/ioq.native.cc" &&
   "$CC" -std=c99 -O2 -pthread -DKAZE_FS_NO_ARENA -DKAZE_CRC32C_FORCE_SOFT \
        -I "$ROOT/dist" "$ROOT/scripts/phase24/test_ioq.c" \
        "$ROOT/dist/kaze_ioq.c" "$ROOT/dist/kaze_fs.c" \
        -o "$WORK/ioq.soft" 2>>"$WORK/ioq.native.cc" &&
   "$WORK/ioq.native" >"$WORK/ioq.native.out" 2>&1 &&
   "$WORK/ioq.soft" >"$WORK/ioq.soft.out" 2>&1 &&
   grep -q 'failures=0' "$WORK/ioq.native.out" &&
   grep -q 'failures=0' "$WORK/ioq.soft.out" &&
   diff -q "$WORK/ioq.native.out" "$WORK/ioq.soft.out" >/dev/null; then
    printf '%-44s PASS  %s\n' 'CRC32C hardware == C99 fallback' "$(tail -1 "$WORK/ioq.native.out")"
    PASS=$((PASS + 1))
else
    printf '%-44s FAIL\n' 'CRC32C hardware == C99 fallback'
    tail -6 "$WORK/ioq.native.cc" "$WORK/ioq.native.out" "$WORK/ioq.soft.out" 2>/dev/null | sed 's/^/    /'
    FAIL=$((FAIL + 1))
fi

# ---- 5. async queue under sanitizers --------------------------------------
if "$CC" -std=c99 -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer \
        -pthread -DKAZE_FS_NO_ARENA -I "$ROOT/dist" \
        "$ROOT/scripts/phase24/test_ioq.c" "$ROOT/dist/kaze_ioq.c" \
        "$ROOT/dist/kaze_fs.c" -o "$WORK/ioq.asan" 2>"$WORK/ioq.asan.err" &&
   (cd "$WORK" && ASAN_OPTIONS="$asan_opts" ./ioq.asan >"$WORK/ioq.asan.out" 2>&1) &&
   grep -q 'failures=0' "$WORK/ioq.asan.out"; then
    printf '%-44s PASS  %s\n' 'async queue ASan/UBSan' "$(tail -1 "$WORK/ioq.asan.out")"
    PASS=$((PASS + 1))
else
    printf '%-44s FAIL\n' 'async queue ASan/UBSan'
    tail -6 "$WORK/ioq.asan.err" "$WORK/ioq.asan.out" 2>/dev/null | sed 's/^/    /'
    FAIL=$((FAIL + 1))
fi

tsan_probe="$WORK/tsan_probe.c"
cat >"$tsan_probe" <<'EOF'
#include <pthread.h>
static void *worker(void *p) { (void)p; return 0; }
int main(void) { pthread_t t; if (pthread_create(&t, 0, worker, 0) != 0) return 1; pthread_join(t, 0); return 0; }
EOF
tsan_ok=0
if "$CC" -std=c99 -O1 -g -fsanitize=thread -pthread "$tsan_probe" -o "$WORK/tsan_probe" 2>/dev/null &&
   "$WORK/tsan_probe" >/dev/null 2>&1; then
    tsan_ok=1
fi
if [ "$tsan_ok" -eq 1 ]; then
    if "$CC" -std=c99 -O1 -g -fsanitize=thread -pthread -DKAZE_FS_NO_ARENA \
            -I "$ROOT/dist" "$ROOT/scripts/phase24/test_ioq.c" \
            "$ROOT/dist/kaze_ioq.c" "$ROOT/dist/kaze_fs.c" \
            -o "$WORK/ioq.tsan" 2>"$WORK/ioq.tsan.err" &&
       (cd "$WORK" && TSAN_OPTIONS=halt_on_error=1 ./ioq.tsan >"$WORK/ioq.tsan.out" 2>&1) &&
       grep -q 'failures=0' "$WORK/ioq.tsan.out"; then
        printf '%-44s PASS  %s\n' 'async queue TSan' "$(tail -1 "$WORK/ioq.tsan.out")"
        PASS=$((PASS + 1))
    else
        printf '%-44s FAIL\n' 'async queue TSan'
        tail -8 "$WORK/ioq.tsan.err" "$WORK/ioq.tsan.out" 2>/dev/null | sed 's/^/    /'
        FAIL=$((FAIL + 1))
    fi
else
    printf '%-44s SKIP  (thread sanitizer unavailable on this host)\n' 'async queue TSan'
fi

# ---- 6. packaging ----------------------------------------------------------
if grep -q 'kaze_bitfield.c' "$ROOT/dist/kaze_embedded_rt.h" &&
   grep -q 'kaze_ioq.c' "$ROOT/dist/kaze_embedded_rt.h" &&
   grep -q 'bit.kaze' "$ROOT/dist/kaze_embedded_rt.h" &&
   grep -q 'ioq.kaze' "$ROOT/dist/kaze_embedded_rt.h" &&
   grep -q 'bin.kaze' "$ROOT/dist/kaze_embedded_rt.h"; then
    run 'embedded runtime carries all three units' true
else
    run 'embedded runtime carries all three units' false
fi

# ---- 7. lone binary --------------------------------------------------------
iso="$WORK/lone"
mkdir -p "$iso"
cp "$ROOT/bin/kaze" "$iso/kaze"
cat >"$iso/lone24.kaze" <<'EOF'
use "std/bin"
use "std/bit"
use "std/ioq"

needs log, memory

action main() -> num:
    let path = "lone24.bin"
    let b = bin_buf_new(8)
    if bin_buf_set(b, 0, 42) == false:
        return 1
    if bin_write_all(path, b) == false:
        return 2
    let fd = bin_open(path, 0)
    if fd < 0:
        return 3
    let q = ioq_open(fd, 2, 4)
    let slot = bin_buf_new(8)
    let tag = ioq_submit(q, 0, 8, slot)
    if tag < 0:
        return 4
    let ok = ioq_wait(q, tag)
    let got = bin_buf_get(slot, 0)
    ioq_close(q)
    bin_buf_free(slot)
    bin_close(fd)
    let bp = bit_new(1, 64)
    if bit_set(bp, 0, 7, 1) == false:
        return 5
    let pc = bit_popcount(bp, 0)
    bit_free(bp)
    bin_buf_free(b)
    if (ok == true) and (got == 42) and (pc == 1):
        log.info("lone24=pass")
        return 0
    log.info(("lone24=fail ok=" + ok + " got=" + got + " pc=" + pc))
    return 6
EOF
if (cd "$iso" && env -i PATH=/usr/bin:/bin HOME="$iso" TMPDIR="$iso" \
        ./kaze run lone24.kaze >"$WORK/lone.out" 2>&1) &&
   grep -q 'lone24=pass' "$WORK/lone.out"; then
    printf '%-44s PASS  %s\n' 'lone binary (no dist, no checkout)' "$(grep lone24 "$WORK/lone.out" | tail -1)"
    PASS=$((PASS + 1))
else
    printf '%-44s FAIL\n' 'lone binary (no dist, no checkout)'
    tail -8 "$WORK/lone.out" | sed 's/^/    /'
    FAIL=$((FAIL + 1))
fi

echo
echo "phase24: $PASS passed, $FAIL failed"
[ "$FAIL" -eq 0 ]
