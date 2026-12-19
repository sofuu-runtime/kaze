#!/usr/bin/env bash
# build.sh -- cross-compile targets/stm32h7_pixhawk/firmware.kaze into an
# STM32H7 image: firmware.elf, firmware.bin, firmware.uf2 and the generated C.
#
#   bash targets/stm32h7_pixhawk/build.sh [outdir]
#
# The build is static (-DKAZE_NO_HEAP): the arena is the 16 KiB buffer in
# dist/kaze_baremetal.c. bsp_stm32h7_init() wraps the Phase 14 clock plan
# (HSE 25 MHz -> PLL1 -> 480 MHz SYSCLK) and peripherals.
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../.." && pwd)
OUT=${1:-$ROOT/bin/firmware/stm32h7_pixhawk}
KAZE=${KAZE_BIN:-$ROOT/bin/kaze}
INC=$(zig cc -print-file-name=include 2>/dev/null)
CC=(zig cc -target thumb-freestanding-eabi -mcpu=cortex_m7)
CFLAGS=(-Os -ffreestanding -nostdinc -isystem "$ROOT/dist/baremetal-include" -isystem "$INC" -I "$ROOT/dist"
        -DKAZE_NO_HEAP -DKAZE_NO_SIGNALS -DKAZE_USE_DOUBLE -w)
mkdir -p "$OUT"
"$KAZE" check "$HERE/firmware.kaze" > "$OUT/check.out" 2>&1
if grep -q 'E_KAZE' "$OUT/check.out"; then cat "$OUT/check.out" >&2; exit 1; fi
"$KAZE" emit-c "$HERE/firmware.kaze" > "$OUT/firmware.c"
"${CC[@]}" "${CFLAGS[@]}" -c "$ROOT/dist/kaze_rt.c" -o "$OUT/kaze_rt.o"
"${CC[@]}" "${CFLAGS[@]}" -c "$ROOT/dist/kaze_baremetal.c" -Dexit=kaze_bm_exit_impl -o "$OUT/kaze_baremetal.o"
"${CC[@]}" "${CFLAGS[@]}" -c "$HERE/board.c" -o "$OUT/board.o"
"${CC[@]}" "${CFLAGS[@]}" -c "$OUT/firmware.c" -o "$OUT/firmware.o"
"${CC[@]}" -c "$HERE/startup_stm32h7.s" -o "$OUT/startup.o"
"${CC[@]}" -nostartfiles -Wl,-T,"$HERE/linker.ld" -Wl,--entry=Reset_Handler -Wl,--gc-sections \
  "$OUT/startup.o" "$OUT/firmware.o" "$OUT/kaze_rt.o" "$OUT/kaze_baremetal.o" "$OUT/board.o" \
  -o "$OUT/firmware.elf"
OBJCOPY=$(command -v llvm-objcopy 2>/dev/null || true)
if [ -z "$OBJCOPY" ] && command -v brew >/dev/null 2>&1; then
  LLVM_PREFIX=$(brew --prefix llvm 2>/dev/null || true)
  [ -n "$LLVM_PREFIX" ] && [ -x "$LLVM_PREFIX/bin/llvm-objcopy" ] && OBJCOPY="$LLVM_PREFIX/bin/llvm-objcopy"
fi
[ -n "$OBJCOPY" ] || { echo "stm32h7_pixhawk: llvm-objcopy not found on PATH or via Homebrew llvm" >&2; exit 1; }
"$OBJCOPY" -O binary "$OUT/firmware.elf" "$OUT/firmware.bin"
python3 "$ROOT/targets/uf2.py" "$OUT/firmware.bin" "$OUT/firmware.uf2" 0x08000000 0x6db66082 --verify
echo "stm32h7_pixhawk: $(wc -c < "$OUT/firmware.elf" | tr -d ' ') byte elf, $(wc -c < "$OUT/firmware.bin" | tr -d ' ') byte bin, $(wc -c < "$OUT/firmware.uf2" | tr -d ' ') byte uf2"
