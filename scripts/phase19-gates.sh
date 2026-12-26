#!/usr/bin/env bash
# phase19-gates.sh -- Phase 19 gates: swarm mesh, SITL fleet, silicon targets, TTA.
#
#   bash scripts/phase19-gates.sh
#   bash scripts/phase19-gates.sh --list
#
# Gates:
#   1. swarm mesh authentication: a signed peer frame is accepted, a tampered
#      frame and a node with no configured public key are rejected with
#      E_KAZE_SWARM_AUTH, junk is dropped
#   2. bounded rendezvous: swarm.wait_for_peers with no peers fails closed with
#      E_KAZE_SWARM_QUORUM_LOST (exit 70)
#   3. 4-drone formation survey over SITL (seeds 7, 11): coordinated rigid-body
#      ring translation, separation floor kept, all four land safe
#   4. partition: surviving node loses quorum and commands emergency RTL
#   5. fault injection: motor-cutout and packet-loss across 4/4 seeds each;
#      every vehicle failsafe-RTLs and lands safe
#   6. TTA: a synthetic over-budget routine fails compilation deterministically
#      with E_KAZE_DEADLINE_OVERRUN; a within-budget routine passes; the
#      verifier emits Z3 obligations that are unsat (within) / sat (over)
#   7. silicon targets: STM32H7 Pixhawk and RP2040 images build static
#      (-DKAZE_NO_HEAP), with valid vectors, UF2 block checksums and flash
#      recipes (dry-run)
#   8. physical bench gate: SKIP when no target silicon is attached (never a
#      fabricated pass)
#
# No SWD probe, logic analyzer or silicon board is present on this machine, so
# the bench gate reports SKIP and the roadmap records it as unverified on metal.
set -u
cd "$(dirname "$0")/.." || exit 2
ROOT=$(pwd)
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
KAZE=${KAZE_BIN:-$ROOT/bin/kaze}
PASS=0
FAIL=0
SKIP=0
VERBOSE=${PHASE19_VERBOSE:-0}

if [ "${1:-}" = '--list' ]; then
  sed -n 's/^gate_begin "\([^"]*\)".*/\1/p' "$0"
  exit 0
fi

gate_begin() {
  GATE_NAME=$1
  GATE_OUT=$TMP/gate.out
  : > "$GATE_OUT"
}
gate_end() {
  if [ "$1" -eq 0 ]; then
    PASS=$((PASS + 1))
    printf '%-46s PASS  %s\n' "$GATE_NAME" "$(tail -1 "$GATE_OUT" | cut -c1-70)"
  elif [ "$1" -eq 77 ]; then
    SKIP=$((SKIP + 1))
    printf '%-46s SKIP  %s\n' "$GATE_NAME" "$(tail -1 "$GATE_OUT" | cut -c1-70)"
  else
    FAIL=$((FAIL + 1))
    printf '%-46s FAIL\n' "$GATE_NAME"
    sed 's/^/    /' "$GATE_OUT" | tail -14
  fi
}

# ---- 1. swarm authentication ---------------------------------------------------
gate_begin "swarm mesh rejects unauthenticated frames"
python3 scripts/phase19_auth.py >"$GATE_OUT" 2>&1
if ! grep -q '^phase19-auth: PASS' "$GATE_OUT"; then gate_end 1
else tail -1 "$GATE_OUT" > "$TMP/last"; gate_end 0; fi

# ---- 2. rendezvous timeout / quorum lost ----------------------------------------
gate_begin "wait_for_peers timeout raises QUORUM_LOST"
"$KAZE" emit-c scripts/selftest/phase19/swarm_quorum_probe.kaze > "$TMP/qprobe.c" 2>"$GATE_OUT" || gate_end 1
if [ ! -s "$TMP/qprobe.c" ]; then echo "emit-c produced nothing" >>"$GATE_OUT"; gate_end 1; fi
cc -std=c99 -O2 -I dist -DKAZE_SWARM_LINK "$TMP/qprobe.c" dist/kaze_rt.c -lm -o "$TMP/qprobe.bin" >>"$GATE_OUT" 2>&1 || gate_end 1
pk=$(python3 - <<'PY'
import hashlib
from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey
seed = hashlib.sha256(b"kaze-swarm-7-node-1").digest()
print(Ed25519PrivateKey.from_private_bytes(seed).public_key().public_bytes_raw().hex())
PY
)
port=$(python3 - <<'PY'
import socket
s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); s.bind(("127.0.0.1", 0)); print(s.getsockname()[1]); s.close()
PY
)
KAZE_SWARM_ID=1 KAZE_SWARM_PORT="$port" KAZE_SWARM_KEY_1="$pk" \
  "$TMP/qprobe.bin" >"$TMP/qprobe.out" 2>&1
rc=$?
cat "$TMP/qprobe.out" >>"$GATE_OUT"
if [ "$rc" -eq 70 ] && grep -q 'E_KAZE_SWARM_QUORUM_LOST' "$TMP/qprobe.out" && grep -q 'only 0 authenticated peer' "$TMP/qprobe.out"; then
  echo "exit 70, E_KAZE_SWARM_QUORUM_LOST after 300 ms bounded wait" >>"$GATE_OUT"
  gate_end 0
else
  echo "expected exit 70 and E_KAZE_SWARM_QUORUM_LOST, got rc=$rc" >>"$GATE_OUT"
  gate_end 1
fi

# ---- 3. formation survey over SITL ----------------------------------------------
for seed in 7 11; do
  gate_begin "formation survey seed $seed (4 drones)"
  python3 scripts/sitl/swarm_sim.py --mode formation --seed "$seed" --speed 60 --timeout 180 > "$TMP/form_$seed.json" 2>"$GATE_OUT"
  rc=$?
  line=$(python3 - "$TMP/form_$seed.json" >"$TMP/verdict" 2>&1 <<'PY'
import json, sys
try:
    d = json.load(open(sys.argv[1]))
except Exception as e:
    print("no JSON summary: %r" % (e,)); sys.exit(1)
mins = d.get("separation_min_m")
ok = (d.get("all_exit") == [0, 0, 0, 0]
      and d.get("landed_safe_nodes") == 4
      and d.get("rtl_fired_nodes") == 4
      and d.get("separation_warnings") == 0
      and mins is not None and mins >= 12.0
      and d.get("violations") == [])
print("exit=%s landed_safe=%s rtl=%s sep_min_m=%s warnings=%s violations=%s" % (
    d.get("all_exit"), d.get("landed_safe_nodes"), d.get("rtl_fired_nodes"),
    mins, d.get("separation_warnings"), d.get("violations")))
sys.exit(0 if ok else 1)
PY
)
  vrc=$?
  cat "$TMP/verdict" >>"$GATE_OUT"
  if [ "$rc" -eq 0 ] && [ "$vrc" -eq 0 ]; then gate_end 0; else gate_end 1; fi
done

# ---- 4. partition: quorum loss and emergency RTL ---------------------------------
gate_begin "partition loses quorum, emergency RTL"
python3 scripts/sitl/swarm_sim.py --mode partition --seed 7 --speed 60 --timeout 180 > "$TMP/partition.json" 2>"$GATE_OUT"
rc=$?
pverdict=$(python3 - "$TMP/partition.json" >"$TMP/verdict" 2>&1 <<'PY'
import json, sys
try:
    d = json.load(open(sys.argv[1]))
except Exception as e:
    print("no JSON summary: %r" % (e,)); sys.exit(1)
survivor = d["results"][0]
survivor_out = " ".join(survivor.get("stdout") or [])
ok = (d.get("quorum_lost_nodes") == [1]
      and d.get("rtl_fired_nodes") == 1
      and d.get("landed_safe_nodes") == 1
      and survivor.get("exit") == 0
      and "QUORUM LOST" in survivor_out
      and "emergency return to launch" in survivor_out
      and d.get("violations") == [])
print("quorum_lost=%s rtl=%s landed_safe=%s survivor_exit=%s" % (
    d.get("quorum_lost_nodes"), d.get("rtl_fired_nodes"), d.get("landed_safe_nodes"),
    survivor.get("exit")))
sys.exit(0 if ok else 1)
PY
)
vrc=$?
cat "$TMP/verdict" >>"$GATE_OUT"
if [ "$rc" -eq 0 ] && [ "$vrc" -eq 0 ]; then gate_end 0; else gate_end 1; fi

# ---- 5. fault injection: 4/4 seeds for motor-cutout and packet-loss --------------
for fault in motor-cutout packet-loss; do
  seed_ok=0
  seed_total=0
  details=""
  for seed in 3 5 7 11; do
    seed_total=$((seed_total + 1))
    node=$(( (seed % 4) + 1 ))
    out="$TMP/fault_${fault}_${seed}.json"
    python3 scripts/sitl/swarm_sim.py --mode fault --fault "$fault" --fault-node "$node" \
      --fault-at 12 --seed "$seed" --speed 60 --timeout 240 --legs 2 --hold-rounds 6 \
      > "$out" 2>"$TMP/fault.err"
    rc=$?
    verdict=$(python3 - "$out" "$node" "$fault" 2>&1 <<'PY'
import json, sys
path, node, fault = sys.argv[1], int(sys.argv[2]), sys.argv[3]
try:
    d = json.load(open(path))
except Exception as e:
    print("no JSON"); sys.exit(1)
faulted = next((r for r in d["results"] if r["node"] == node), {})
rep = faulted.get("report") or {}
expected_reason = "link-loss" if fault == "packet-loss" else fault
def landing(r):
    return (r.get("report") or {}).get("landing_error_m")
safe = [r for r in d["results"]
        if (r.get("report") or {}).get("disarmed_at_s") is not None
        and landing(r) is not None and landing(r) <= 0.5]
ok = (d.get("landed_safe_nodes") == 4
      and d.get("rtl_fired_nodes") == 4
      and d.get("separation_warnings") == 0
      and d.get("violations") == []
      and str(rep.get("rtl_source", "")).startswith("failsafe:" + expected_reason)
      and expected_reason in (rep.get("failsafe_reasons") or [])
      and rep.get("landing_error_m") is not None and rep.get("landing_error_m") <= 0.5
      and len(safe) == 4)
print("n%d rtl=%s reasons=%s landing=%.2f exits=%s" % (
    node, rep.get("rtl_source"), rep.get("failsafe_reasons"),
    rep.get("landing_error_m") if rep.get("landing_error_m") is not None else -1,
    d.get("all_exit")))
sys.exit(0 if ok else 1)
PY
)
    vrc=$?
    if [ "$rc" -eq 0 ] && [ "$vrc" -eq 0 ]; then
      seed_ok=$((seed_ok + 1))
      details="$details seed$seed:$verdict;"
    else
      details="$details seed$seed:FAIL($verdict)"
    fi
  done
  gate_begin "fault $fault RTL 4/4 seeds"
  echo "$details" >>"$GATE_OUT"
  if [ "$seed_ok" -eq "$seed_total" ] && [ "$seed_total" -eq 4 ]; then
    echo "4/4 seeds: failsafe RTL, all 4 landed safe, separation safe, no violations" >>"$GATE_OUT"
    gate_end 0
  else
    gate_end 1
  fi
done

# ---- 6. TTA contracts + verifier obligations ------------------------------------
gate_begin "TTA over-budget rejected E_KAZE_DEADLINE_OVERRUN"
"$KAZE" check scripts/selftest/phase19/tta_over_budget.kaze > "$TMP/over1.out" 2>&1
rc1=$?
"$KAZE" check scripts/selftest/phase19/tta_over_budget.kaze > "$TMP/over2.out" 2>&1
rc2=$?
cat "$TMP/over1.out" >>"$GATE_OUT"
ok=1
[ "$rc1" -ne 0 ] || ok=0
[ "$rc2" -eq "$rc1" ] || ok=0
cmp -s "$TMP/over1.out" "$TMP/over2.out" || ok=0
grep -q 'E_KAZE_DEADLINE_OVERRUN' "$TMP/over1.out" || ok=0
grep -q "over its @wcet ceiling of 20 cycles" "$TMP/over1.out" || ok=0
grep -q "over its @deadline budget of 480 cycles" "$TMP/over1.out" || ok=0
grep -q "needs up to 1292 cycles" "$TMP/over1.out" || ok=0
if [ "$ok" -eq 1 ]; then
  echo "deterministic: identical output on both runs, exit $rc1" >>"$GATE_OUT"
  gate_end 0
else
  echo "determinism/contract check failed (rc1=$rc1 rc2=$rc2)" >>"$GATE_OUT"
  gate_end 1
fi

gate_begin "TTA within-budget compiles and certifies"
"$KAZE" check scripts/selftest/phase19/tta_within_budget.kaze > "$TMP/within.out" 2>&1
rc=$?
cat "$TMP/within.out" >>"$GATE_OUT"
VERIFY="$TMP/kaze-verify"
bash scripts/phase16/build-kaze-verify.sh "$VERIFY" >/dev/null 2>>"$GATE_OUT" || gate_end 1
if [ "$rc" -ne 0 ]; then gate_end 1; fi
"$VERIFY" --arg source=scripts/selftest/phase19/tta_within_budget.kaze --arg mode=json > "$TMP/within.json" 2>>"$GATE_OUT" || gate_end 1
"$VERIFY" --arg source=scripts/selftest/phase19/tta_within_budget.kaze --arg mode=smt2 > "$TMP/within.smt2" 2>>"$GATE_OUT" || gate_end 1
"$VERIFY" --arg source=scripts/selftest/phase19/tta_over_budget.kaze --arg mode=json > "$TMP/over.json" 2>>"$GATE_OUT" || gate_end 1
"$VERIFY" --arg source=scripts/selftest/phase19/tta_over_budget.kaze --arg mode=smt2 > "$TMP/over.smt2" 2>>"$GATE_OUT" || gate_end 1
python3 scripts/phase16/z3_bridge.py "$TMP/within.smt2" > "$TMP/within.z3" 2>&1
zok=$?
python3 scripts/phase16/z3_bridge.py "$TMP/over.smt2" > "$TMP/over.z3" 2>&1
zbad=$?
python3 - "$TMP" "$zok" "$zbad" >>"$GATE_OUT" 2>&1 <<'PY'
import json, sys
tmp, zok, zbad = sys.argv[1], int(sys.argv[2]), int(sys.argv[3])
w = json.load(open(tmp + "/within.json"))
o = json.load(open(tmp + "/over.json"))
ok = (w.get("certified") == w.get("routines") and w.get("unproven") == 0
      and o.get("unproven", 0) >= 1
      and zok == 0 and zbad != 0)
print("within certified=%s/%s unproven=%s z3=PASS; over certified=%s/%s unproven=%s z3=FAIL(unsound required obligation sat)" % (
    w.get("certified"), w.get("routines"), w.get("unproven"),
    o.get("certified"), o.get("routines"), o.get("unproven")))
sys.exit(0 if ok else 1)
PY
if [ $? -eq 0 ]; then gate_end 0; else cat "$TMP/over.z3" >>"$GATE_OUT"; gate_end 1; fi

# ---- 7. silicon target images ----------------------------------------------------
gate_begin "STM32H7 Pixhawk image (elf/bin/uf2, static)"
bash targets/stm32h7_pixhawk/build.sh "$TMP/stm32" >"$GATE_OUT" 2>&1
rc=$?
if [ "$rc" -eq 0 ]; then
  python3 - "$TMP/stm32" >>"$GATE_OUT" 2>&1 <<'PY'
import struct, subprocess, sys
d = sys.argv[1]
elf = d + "/firmware.elf"; binp = d + "/firmware.bin"; uf2 = d + "/firmware.uf2"
data = open(elf, "rb").read()
assert data[:4] == b"\x7fELF"
sp, rv = struct.unpack("<II", open(binp, "rb").read()[:8])
assert 0x24000000 <= sp <= 0x24080000, "initial SP %08x not in AXI SRAM" % sp
assert (rv & 1) == 1 and 0x08000140 <= (rv & ~1) < 0x08001000, "reset vector %08x" % rv
import shutil
nm_bin = shutil.which("llvm-nm")
if not nm_bin:
    try:
        prefix = subprocess.run(["brew", "--prefix", "llvm"], capture_output=True, text=True).stdout.strip()
        if prefix:
            nm_bin = prefix + "/bin/llvm-nm"
    except FileNotFoundError:
        pass
assert nm_bin, "llvm-nm not found on PATH or via Homebrew llvm"
nm = subprocess.run([nm_bin, elf], capture_output=True, text=True).stdout
assert " kaze_static_arena" in nm, "static arena symbol missing"
assert " g_pfnVectors" in nm and " Reset_Handler" in nm
assert " malloc" not in nm, "heap symbol present in -DKAZE_NO_HEAP image"
sys.path.insert(0, "targets")
import uf2 as U
blob = open(uf2, "rb").read()
assert U.verify(blob, 0x08000000, 0x6db66082), "UF2 block verification failed"
assert len(blob) // 512 * 256 >= len(open(binp, "rb").read())
print("elf=%d bin=%d uf2=%d bytes sp=0x%08x reset=0x%08x static_arena=yes uf2_blocks_verified=%d" % (
    len(data), len(open(binp, "rb").read()), len(blob), sp, rv, len(blob) // 512))
PY
  rc=$?
fi
if [ "$rc" -eq 0 ]; then
  bash targets/stm32h7_pixhawk/flash-stm32h7.sh --dry-run "$TMP/stm32/firmware.elf" >"$TMP/flash_stm32.txt" 2>&1
  if grep -q '^openocd: openocd .*program .*firmware.elf verify reset exit' "$TMP/flash_stm32.txt" && \
     grep -q '^dfu-util: dfu-util -a 0 -s 0x08000000:leave -D' "$TMP/flash_stm32.txt"; then
    tail -1 "$GATE_OUT" > "$TMP/keep"
    { cat "$TMP/keep"; echo "recipes: openocd program/verify/reset + dfu-util raw 0x08000000 (dry-run)"; } > "$GATE_OUT"
    gate_end 0
  else
    echo "flash recipe dry-run missing expected commands" >>"$GATE_OUT"
    gate_end 1
  fi
else
  gate_end 1
fi

gate_begin "RP2040 image (elf/bin/uf2, static)"
bash targets/rp2040/build.sh "$TMP/rp" >"$GATE_OUT" 2>&1
rc=$?
if [ "$rc" -eq 0 ]; then
  python3 - "$TMP/rp" >>"$GATE_OUT" 2>&1 <<'PY'
import binascii, struct, subprocess, sys
d = sys.argv[1]
elf = d + "/firmware.elf"; binp = d + "/firmware.bin"; uf2 = d + "/firmware.uf2"
data = open(elf, "rb").read()
assert data[:4] == b"\x7fELF"
b = open(binp, "rb").read()
# .boot2: 252 bytes padded + CRC32 (bit-reversed convention of the boot ROM).
boot2 = b[:256]
def bitrev(x, w):
    return int(("{:0%db}" % w).format(x)[::-1], 2)
crc = bitrev(binascii.crc32(bytes(bitrev(x, 8) for x in boot2[:252])) ^ 0xFFFFFFFF, 32)
# pad_checksum uses seed 0: crc32(bits, seed ^ 0xffffffff) ^ 0xffffffff
crc_seed = bitrev((binascii.crc32(bytes(bitrev(x, 8) for x in boot2[:252]), 0xFFFFFFFF) ^ 0xFFFFFFFF) & 0xFFFFFFFF, 32)
assert struct.unpack("<I", boot2[252:])[0] == crc_seed, "boot2 CRC mismatch"
sp, rv = struct.unpack("<II", b[256:264])
assert 0x20000000 <= sp <= 0x20042000, "initial SP %08x not in SRAM" % sp
assert (rv & 1) == 1 and 0x10000100 <= (rv & ~1) < 0x1001ff00, "reset vector %08x" % rv
import shutil
nm_bin = shutil.which("llvm-nm")
if not nm_bin:
    try:
        prefix = subprocess.run(["brew", "--prefix", "llvm"], capture_output=True, text=True).stdout.strip()
        if prefix:
            nm_bin = prefix + "/bin/llvm-nm"
    except FileNotFoundError:
        pass
assert nm_bin, "llvm-nm not found on PATH or via Homebrew llvm"
nm = subprocess.run([nm_bin, elf], capture_output=True, text=True).stdout
assert " kaze_static_arena" in nm
assert "_boot2_image" in nm and " g_pfnVectors" in nm and " Reset_Handler" in nm
assert " malloc" not in nm, "heap symbol present in -DKAZE_NO_HEAP image"
sys.path.insert(0, "targets")
import uf2 as U
blob = open(uf2, "rb").read()
assert U.verify(blob, 0x10000000, 0xe48bff56), "UF2 block verification failed"
print("elf=%d bin=%d uf2=%d bytes boot2_crc=0x%08x sp=0x%08x reset=0x%08x static_arena=yes uf2_blocks_verified=%d" % (
    len(data), len(b), len(blob), crc, sp, rv, len(blob) // 512))
PY
  rc=$?
fi
if [ "$rc" -eq 0 ]; then
  bash targets/rp2040/flash-rp2040.sh --dry-run "$TMP/rp/firmware.uf2" >"$TMP/flash_rp.txt" 2>&1
  if grep -q '^uf2: cp .*firmware.uf2 /Volumes/RPI-RP2/firmware.uf2' "$TMP/flash_rp.txt" && \
     grep -q '^openocd: openocd .*program .*firmware.elf verify reset exit' "$TMP/flash_rp.txt"; then
    tail -1 "$GATE_OUT" > "$TMP/keep"
    { cat "$TMP/keep"; echo "recipes: BOOTSEL UF2 copy + openocd SWD program/verify/reset (dry-run)"; } > "$GATE_OUT"
    gate_end 0
  else
    echo "flash recipe dry-run missing expected commands" >>"$GATE_OUT"
    gate_end 1
  fi
else
  gate_end 1
fi

# ---- 8. physical bench gate ------------------------------------------------------
gate_begin "physical bench (silicon attached)"
bash scripts/phase19-bench.sh >"$GATE_OUT" 2>&1
rc=$?
if grep -q '^SKIP physical bench' "$GATE_OUT"; then
  gate_end 77
elif [ "$rc" -eq 0 ] && grep -q 'phase19-bench:' "$GATE_OUT"; then
  gate_end 0
else
  gate_end 1
fi

echo
if [ "$FAIL" -eq 0 ]; then
  if [ "$SKIP" -gt 0 ]; then
    echo "phase19: $PASS gates passed, $SKIP skipped (physical bench: no target silicon attached)"
  else
    echo "phase19: $PASS gates passed"
  fi
  exit 0
fi
echo "phase19: $PASS gates passed, $FAIL failed, $SKIP skipped"
exit 1
