#!/usr/bin/env bash
# flash-stm32h7.sh -- build and flash the STM32H7 Pixhawk-class firmware image.
#
#   bash targets/stm32h7_pixhawk/flash-stm32h7.sh --build
#   bash targets/stm32h7_pixhawk/flash-stm32h7.sh --openocd [firmware.elf]
#   bash targets/stm32h7_pixhawk/flash-stm32h7.sh --dfu [firmware.bin]
#   bash targets/stm32h7_pixhawk/flash-stm32h7.sh --dry-run [firmware.elf]
#
# Recipes wrapped:
#   OpenOCD + ST-Link: program/verify/reset the ELF into internal flash.
#   DFU (ROM bootloader): dfu-util writes the raw binary at 0x08000000 and leaves.
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../.." && pwd)
OUT=${KAZE_FIRMWARE_OUT:-$ROOT/bin/firmware/stm32h7_pixhawk}
ELF="$OUT/firmware.elf"
BIN="$OUT/firmware.bin"
MODE=""
TARGET=""
for a in "$@"; do
  case "$a" in
    --build|--openocd|--dfu|--dry-run) MODE="$a" ;;
    -h|--help) sed -n '2,13p' "$0"; exit 0 ;;
    *) TARGET="$a" ;;
  esac
done
if [ "${MODE}" = "--build" ]; then
  bash "$HERE/build.sh" "$OUT" || exit 1
  exit 0
fi
if [ -z "$MODE" ]; then
  echo "usage: flash-stm32h7.sh --build|--openocd|--dfu|--dry-run [image]" >&2
  exit 2
fi
[ -n "$TARGET" ] || TARGET="$ELF"
if [ "$MODE" = "--dfu" ]; then
  [ -n "$TARGET" ] || TARGET="$BIN"
fi
OPENOCD_CMD=(openocd -f "$HERE/openocd.cfg" -c "program $TARGET verify reset exit")
DFU_CMD=(dfu-util -a 0 -s 0x08000000:leave -D "$BIN")
if [ "$MODE" = "--dry-run" ]; then
  printf 'openocd: %s\n' "${OPENOCD_CMD[*]}"
  printf 'dfu-util: %s\n' "${DFU_CMD[*]}"
  if [ -f "$TARGET" ]; then printf 'image: %s (%s bytes)\n' "$TARGET" "$(wc -c < "$TARGET" | tr -d ' ')"; fi
  exit 0
fi
if [ ! -f "$TARGET" ]; then
  echo "flash-stm32h7: no image at $TARGET (run --build first or pass an image path)" >&2
  exit 1
fi
case "$MODE" in
  --openocd)
    command -v openocd >/dev/null 2>&1 || { echo "flash-stm32h7: openocd not found on PATH; install OpenOCD (brew install openocd) and attach an ST-Link" >&2; exit 1; }
    "${OPENOCD_CMD[@]}"
    ;;
  --dfu)
    command -v dfu-util >/dev/null 2>&1 || { echo "flash-stm32h7: dfu-util not found on PATH; install dfu-util (brew install dfu-util) and hold BOOT0 for the ROM DFU loader" >&2; exit 1; }
    "${DFU_CMD[@]}"
    ;;
esac
