#!/usr/bin/env bash
# build.sh -- cross-compile targets/rp2040/firmware.kaze into an RP2040 image:
# firmware.elf, firmware.bin, firmware.uf2 and the generated C.
#
#   bash targets/rp2040/build.sh [outdir]
#
# Layout: 256-byte stage2 boot block (boot2_generic.S, padded and CRC32-signed
# by targets/rp2040/pad_checksum.py) at flash offset 0, vector table at
# 0x10000100, static -DKAZE_NO_HEAP build. bsp_rp2040_init() wraps the Phase 14
# clock tree (12 MHz XOSC -> PLL_SYS -> 125 MHz CLK_SYS) and peripherals.
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../.." && pwd)
OUT=${1:-$ROOT/bin/firmware/rp2040}
KAZE=${KAZE_BIN:-$ROOT/bin/kaze}
INC=$(zig cc -print-file-name=include 2>/dev/null)
CC=(zig cc -target thumb-freestanding-eabi -mcpu=cortex_m0plus)
CFLAGS=(-Os -ffreestanding -nostdinc -isystem "$ROOT/dist/baremetal-include" -isystem "$INC" -I "$ROOT/dist"
        -DKAZE_NO_HEAP -DKAZE_NO_SIGNALS -DKAZE_USE_DOUBLE -w)
mkdir -p "$OUT"
"$KAZE" check "$HERE/firmware.kaze" > "$OUT/check.out" 2>&1
if grep -q 'E_KAZE' "$OUT/check.out"; then cat "$OUT/check.out" >&2; exit 1; fi
"$KAZE" emit-c "$HERE/firmware.kaze" > "$OUT/firmware.c"
OBJCOPY=$(command -v llvm-objcopy 2>/dev/null || true)
if [ -z "$OBJCOPY" ] && command -v brew >/dev/null 2>&1; then
  LLVM_PREFIX=$(brew --prefix llvm 2>/dev/null || true)
  [ -n "$LLVM_PREFIX" ] && [ -x "$LLVM_PREFIX/bin/llvm-objcopy" ] && OBJCOPY="$LLVM_PREFIX/bin/llvm-objcopy"
fi
[ -n "$OBJCOPY" ] || { echo "rp2040: llvm-objcopy not found on PATH or via Homebrew llvm" >&2; exit 1; }
# Stage2 boot block: assemble, extract .boot2, pad + CRC32 into .S, assemble.
"${CC[@]}" -c "$HERE/boot2_generic.S" -o "$OUT/boot2.o"
"$OBJCOPY" -O binary -j .boot2 "$OUT/boot2.o" "$OUT/boot2.bin"
python3 "$HERE/pad_checksum.py" "$OUT/boot2.bin" "$OUT/boot2_padded.S"
"${CC[@]}" -c "$OUT/boot2_padded.S" -o "$OUT/boot2_padded.o"
"${CC[@]}" "${CFLAGS[@]}" -c "$ROOT/dist/kaze_rt.c" -o "$OUT/kaze_rt.o"
"${CC[@]}" "${CFLAGS[@]}" -c "$ROOT/dist/kaze_baremetal.c" -Dexit=kaze_bm_exit_impl -o "$OUT/kaze_baremetal.o"
"${CC[@]}" "${CFLAGS[@]}" -c "$HERE/board.c" -o "$OUT/board.o"
"${CC[@]}" "${CFLAGS[@]}" -c "$OUT/firmware.c" -o "$OUT/firmware.o"
"${CC[@]}" -c "$HERE/startup_rp2040.S" -o "$OUT/startup.o"
"${CC[@]}" -nostartfiles -Wl,-T,"$HERE/linker.ld" -Wl,--entry=Reset_Handler -Wl,--gc-sections \
  "$OUT/boot2_padded.o" "$OUT/startup.o" "$OUT/firmware.o" "$OUT/kaze_rt.o" "$OUT/kaze_baremetal.o" "$OUT/board.o" \
  -o "$OUT/firmware.elf"
"$OBJCOPY" -O binary "$OUT/firmware.elf" "$OUT/firmware.bin"
python3 "$ROOT/targets/uf2.py" "$OUT/firmware.bin" "$OUT/firmware.uf2" 0x10000000 0xe48bff56 --verify
echo "rp2040: $(wc -c < "$OUT/firmware.elf" | tr -d ' ') byte elf, $(wc -c < "$OUT/firmware.bin" | tr -d ' ') byte bin, $(wc -c < "$OUT/firmware.uf2" | tr -d ' ') byte uf2"
