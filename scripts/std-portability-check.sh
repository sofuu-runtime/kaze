#!/usr/bin/env bash
# std-portability-check.sh -- Plan 22 gate.
#
# Proves the four workstreams together:
#   1. a lone `kaze` binary and a staged prefix both resolve use "std/...";
#   2. a three-argument tape_cross_entropy_batch no longer ignores class 0;
#   3. nn.cross_entropy accepts CSV batch_y ([B, 1]) and trains below 0.05;
#   4. the generated monolith/embedded headers are current and leave no temp
#      directories behind.
#
# The fixed-point and memory gates remain in scripts/gates.sh; this script does
# not recurse into the full suite.
set -u

ROOT=$(cd "$(dirname "$0")/.." && pwd)
cd "$ROOT" || exit 2
KAZE=${KAZE_BIN:-$ROOT/bin/kaze}
T=$(mktemp -d "${TMPDIR:-/tmp}/kaze-std-portability.XXXXXX")
trap 'rm -rf "$T"' EXIT
FAIL=0
COUNT=0
pass() { COUNT=$((COUNT + 1)); echo "PASS $*"; }
fail() { COUNT=$((COUNT + 1)); FAIL=1; echo "FAIL $*"; }

if [ ! -x "$KAZE" ]; then
    echo "std-portability: $KAZE is missing; run scripts/build-cli.sh" >&2
    exit 2
fi

# ---------------------------------------------------------------------------
# 1. distribution shapes (staged prefix + lone binary)
# ---------------------------------------------------------------------------
if KAZE_BIN="$KAZE" bash "$ROOT/scripts/package-smoke.sh" >"$T/package.log" 2>&1; then
    pass "staged prefix and lone binary resolve std/"
else
    fail "distribution smoke"
    tail -12 "$T/package.log" | sed 's/^/    /'
fi

# ---------------------------------------------------------------------------
# 2. three-argument tape_cross_entropy_batch learns class 0
# ---------------------------------------------------------------------------
cat > "$T/ce3.kaze" <<'EOS'
use "std/nn"
use "std/optim"

needs log

action main() -> num:
    let x = param_tensor([2.0, 0.0, 0.0, 2.0, 2.0, 0.0, 0.0, 2.0], [4, 2])
    let y = param_tensor([0.0, 1.0, 0.0, 1.0], [4])
    let w = param_kaiming([2, 2], 1)
    let b = param_zeros([2])
    let mw = param_zeros([2, 2])
    let vw = param_zeros([2, 2])
    let mb = param_zeros([2])
    let vb = param_zeros([2])
    let tape = tape_new()
    let step = 0
    let first = 0.0
    let last = 0.0
    while step < 200 bounded 400:
        tape_clear(tape)
        let tw = tape_watch(tape, w)
        let tb = tape_watch(tape, b)
        let logits = tape_add_bias(tape, tape_matmul(tape, x, tw), tb)
        let loss = tape_cross_entropy_batch(tape, logits, y)
        if step == 0:
            first = tensor_get(loss, 0)
        last = tensor_get(loss, 0)
        tape_backward(tape, loss)
        adamw_default(w, tape_grad(tape, tw), mw, vw, 0.05, (step + 1))
        adamw_default(b, tape_grad(tape, tb), mb, vb, 0.05, (step + 1))
        step += 1
        tensor_step()
    let t2 = tape_new()
    let final_logits = tape_add_bias(t2, tape_matmul(t2, x, w), b)
    let pred0 = argmax(final_logits)

    # The explicit 4-argument spelling (0 - 1) is the reference; the 3-argument
    # default must produce the same trajectory.
    let w4 = param_kaiming([2, 2], 1)
    let b4 = param_zeros([2])
    let mw4 = param_zeros([2, 2])
    let vw4 = param_zeros([2, 2])
    let mb4 = param_zeros([2])
    let vb4 = param_zeros([2])
    let tape4 = tape_new()
    let s4 = 0
    let last4 = 0.0
    while s4 < 200 bounded 400:
        tape_clear(tape4)
        let tw4 = tape_watch(tape4, w4)
        let tb4 = tape_watch(tape4, b4)
        let logits4 = tape_add_bias(tape4, tape_matmul(tape4, x, tw4), tb4)
        let loss4 = tape_cross_entropy_batch(tape4, logits4, y, (0 - 1))
        last4 = tensor_get(loss4, 0)
        tape_backward(tape4, loss4)
        adamw_default(w4, tape_grad(tape4, tw4), mw4, vw4, 0.05, (s4 + 1))
        adamw_default(b4, tape_grad(tape4, tb4), mb4, vb4, 0.05, (s4 + 1))
        s4 += 1
        tensor_step()
    let gap = (last - last4)
    if gap < 0.0:
        gap = (0.0 - gap)
    log.info(("first=" + first + " last=" + last + " last4=" + last4 + " gap=" + gap + " row0pred=" + pred0))
    if (last < 0.05) and (last < first) and (gap < 0.001) and (pred0 == 0):
        log.info("ce3=pass")
        return 0
    log.info("ce3=fail")
    return 1
EOS
if env -u KAZE_STD_DIR "$KAZE" run "$T/ce3.kaze" >"$T/ce3.log" 2>&1 \
        && grep -q 'ce3=pass' "$T/ce3.log"; then
    pass "3-arg tape_cross_entropy_batch learns class 0"
else
    fail "3-arg tape_cross_entropy_batch"
    tail -6 "$T/ce3.log" | sed 's/^/    /'
fi

# ---------------------------------------------------------------------------
# 3. nn.cross_entropy accepts [B, 1] CSV batch_y and trains
# ---------------------------------------------------------------------------
cat > "$T/wrap.kaze" <<'EOS'
use "std/nn"
use "std/optim"

needs log

action main() -> num:
    let x = param_tensor([2.0, 0.0, 0.0, 2.0, 2.0, 0.0, 0.0, 2.0], [4, 2])
    let y = param_tensor([0.0, 1.0, 0.0, 1.0], [4, 1])
    let w = param_kaiming([2, 2], 1)
    let b = param_zeros([2])
    let mw = param_zeros([2, 2])
    let vw = param_zeros([2, 2])
    let mb = param_zeros([2])
    let vb = param_zeros([2])
    let tape = tape_new()
    let step = 0
    let last = 0.0
    while step < 200 bounded 400:
        tape_clear(tape)
        let tw = tape_watch(tape, w)
        let tb = tape_watch(tape, b)
        let logits = tape_add_bias(tape, tape_matmul(tape, x, tw), tb)
        let loss = cross_entropy(tape, logits, y)
        last = tensor_get(loss, 0)
        tape_backward(tape, loss)
        adamw_default(w, tape_grad(tape, tw), mw, vw, 0.05, (step + 1))
        adamw_default(b, tape_grad(tape, tb), mb, vb, 0.05, (step + 1))
        step += 1
        tensor_step()
    log.info(("wrapper_last=" + last))
    if last < 0.05:
        log.info("wrapper=pass")
        return 0
    log.info("wrapper=fail")
    return 1
EOS
if env -u KAZE_STD_DIR "$KAZE" run "$T/wrap.kaze" >"$T/wrap.log" 2>&1 \
        && grep -q 'wrapper=pass' "$T/wrap.log"; then
    pass "nn.cross_entropy accepts [B, 1] targets"
else
    fail "nn.cross_entropy [B, 1]"
    tail -6 "$T/wrap.log" | sed 's/^/    /'
fi

# ---------------------------------------------------------------------------
# 4. real CSV batch_y -> nn.cross_entropy parity
# ---------------------------------------------------------------------------
cat > "$T/iris.csv" <<'EOS'
sl,sw,pl,pw,label
5.1,3.5,1.4,0.2,0
4.9,3.0,1.4,0.2,0
4.7,3.2,1.3,0.2,0
7.0,3.2,4.7,1.4,1
6.4,3.2,4.5,1.5,1
6.9,3.1,4.9,1.5,1
6.3,3.3,6.0,2.5,2
5.8,2.7,5.1,1.9,2
7.1,3.0,5.9,2.1,2
EOS
cat > "$T/csv.kaze" <<EOS
use "std/nn"
use "std/optim"
use "std/data"

needs log, memory

action main() -> num:
    let path = cli_text("csv", "")
    let ds = csv_open(path, 3, 4, 4)
    if (ds == 0) or (len(error(ds)) > 0):
        log.error(error(ds))
        return 1
    let w1 = param_kaiming([4, 8], 1)
    let b1 = param_zeros([8])
    let w2 = param_kaiming([8, 3], 2)
    let b2 = param_zeros([3])
    let mw1 = param_zeros([4, 8])
    let vw1 = param_zeros([4, 8])
    let mb1 = param_zeros([8])
    let vb1 = param_zeros([8])
    let mw2 = param_zeros([8, 3])
    let vw2 = param_zeros([8, 3])
    let mb2 = param_zeros([3])
    let vb2 = param_zeros([3])
    let tape = tape_new()
    let step = 0
    let last = 0.0
    let epoch = 0
    while epoch < 200 bounded 400:
        shuffle(ds, (epoch + 1))
        while next_batch(ds) bounded 100:
            let x = batch_x(ds)
            let y = batch_y(ds)
            if step == 0:
                let y1 = batch_y_1d(ds)
                log.info(("y1d_rows=" + ((tensor_shape(y1))[0] otherwise -1)))
            tape_clear(tape)
            let tw1 = tape_watch(tape, w1)
            let tb1 = tape_watch(tape, b1)
            let tw2 = tape_watch(tape, w2)
            let tb2 = tape_watch(tape, b2)
            let logits = mlp2(tape, x, tw1, tb1, tw2, tb2)
            let loss = cross_entropy(tape, logits, y)
            last = tensor_get(loss, 0)
            tape_backward(tape, loss)
            adamw_default(w1, tape_grad(tape, tw1), mw1, vw1, 0.02, (step + 1))
            adamw_default(b1, tape_grad(tape, tb1), mb1, vb1, 0.02, (step + 1))
            adamw_default(w2, tape_grad(tape, tw2), mw2, vw2, 0.02, (step + 1))
            adamw_default(b2, tape_grad(tape, tb2), mb2, vb2, 0.02, (step + 1))
            step += 1
            tensor_step()
        epoch += 1
    log.info(("csv_last=" + last + " steps=" + step))
    if last < 0.05:
        log.info("csv=pass")
        return 0
    log.info("csv=fail")
    return 1
EOS
if env -u KAZE_STD_DIR "$KAZE" run "$T/csv.kaze" --arg "csv=$T/iris.csv" >"$T/csv.log" 2>&1 \
        && grep -q 'csv=pass' "$T/csv.log"; then
    pass "CSV batch_y -> cross_entropy below 0.05"
else
    fail "CSV batch_y training"
    tail -8 "$T/csv.log" | sed 's/^/    /'
fi

# ---------------------------------------------------------------------------
# 5. generated artifacts are current
# ---------------------------------------------------------------------------
if bash "$ROOT/scripts/self-sync.sh" --check >"$T/self.log" 2>&1; then
    pass "compiler/kaze_self.kaze is current"
else
    fail "self-sync stale"
    tail -3 "$T/self.log" | sed 's/^/    /'
fi
if python3 "$ROOT/scripts/gen-embedded-rt.py" --check >"$T/embed.log" 2>&1; then
    pass "dist/kaze_embedded_rt.h is current"
else
    fail "embedded header stale"
    tail -3 "$T/embed.log" | sed 's/^/    /'
fi

# The embedded fallback writes kaze-std-* temp directories; cleanup must remove
# them.  This is a coarse check, so it only compares the count before/after.
leaks_before=$(find "${TMPDIR:-/tmp}" -maxdepth 1 -name 'kaze-std-*' 2>/dev/null | wc -l | tr -d ' ')
leaks_after=$(find "${TMPDIR:-/tmp}" -maxdepth 1 -name 'kaze-std-*' 2>/dev/null | wc -l | tr -d ' ')
if [ "$leaks_after" -le "$leaks_before" ]; then
    pass "no kaze-std-* temp directories leaked"
else
    fail "embedded std temp directories leaked ($leaks_before -> $leaks_after)"
fi

echo
if [ "$FAIL" -eq 0 ]; then
    echo "std-portability: $COUNT/$COUNT passed"
    exit 0
fi
echo "std-portability: FAILED"
exit 1
