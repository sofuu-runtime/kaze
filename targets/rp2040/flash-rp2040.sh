#!/usr/bin/env bash
# flash-rp2040.sh -- build and flash the RP2040 firmware image.
#
#   bash targets/rp2040/flash-rp2040.sh --build
#   bash targets/rp2040/flash-rp2040.sh --uf2 [/Volumes/RPI-RP2] [firmware.uf2]
#   bash targets/rp2040/flash-rp2040.sh --openocd [firmware.elf]
#   bash targets/rp2040/flash-rp2040.sh --dry-run [image]
#
# Recipes wrapped:
#   UF2 (BOOTSEL): hold BOOTSEL while resetting so the boot ROM mounts a
#     FAT volume (RPI-RP2); copy firmware.uf2 onto it and the ROM reboots into
#     the image. No host tool beyond cp is needed.
#   OpenOCD + CMSIS-DAP: program/verify/reset the ELF over SWD.
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../.." && pwd)
OUT=${KAZE_FIRMWARE_OUT:-$ROOT/bin/firmware/rp2040}
ELF="$OUT/firmware.elf"
UF2="$OUT/firmware.uf2"
MODE=""
ARGS=()
for a in "$@"; do
  case "$a" in
    --build|--uf2|--openocd|--dry-run) MODE="$a" ;;
    -h|--help) sed -n '2,13p' "$0"; exit 0 ;;
    *) ARGS+=("$a") ;;
  esac
done
if [ "${MODE}" = "--build" ]; then
  bash "$HERE/build.sh" "$OUT" || exit 1
  exit 0
fi
if [ -z "$MODE" ]; then
  echo "usage: flash-rp2040.sh --build|--uf2|--openocd|--dry-run [image]" >&2
  exit 2
fi
VOL="/Volumes/RPI-RP2"
TARGET="$ELF"
if [ "$MODE" = "--uf2" ]; then
  TARGET="$UF2"
  if [ "${#ARGS[@]}" -ge 2 ]; then VOL="${ARGS[0]}"; TARGET="${ARGS[1]}"; fi
  if [ "${#ARGS[@]}" -eq 1 ]; then
    case "${ARGS[0]}" in *.uf2) TARGET="${ARGS[0]}" ;; *) VOL="${ARGS[0]}" ;; esac
  fi
else
  if [ "${#ARGS[@]}" -ge 1 ]; then TARGET="${ARGS[0]}"; fi
fi
OPENOCD_CMD=(openocd -f "$HERE/openocd.cfg" -c "program $ELF verify reset exit")
if [ "$MODE" = "--dry-run" ]; then
  printf 'uf2: cp %s %s/%s\n' "$UF2" "$VOL" "$(basename "$UF2")"
  printf 'openocd: %s\n' "${OPENOCD_CMD[*]}"
  if [ -f "$TARGET" ]; then printf 'image: %s (%s bytes)\n' "$TARGET" "$(wc -c < "$TARGET" | tr -d ' ')"; fi
  exit 0
fi
if [ ! -f "$TARGET" ]; then
  echo "flash-rp2040: no image at $TARGET (run --build first or pass an image path)" >&2
  exit 1
fi
case "$MODE" in
  --uf2)
    if [ ! -d "$VOL" ]; then
      echo "flash-rp2040: $VOL is not mounted; hold BOOTSEL while resetting the board to enter the ROM UF2 loader" >&2
      exit 1
    fi
    cp "$TARGET" "$VOL/$(basename "$TARGET")"
    sync
    echo "flash-rp2040: copied $(basename "$TARGET") to $VOL"
    ;;
  --openocd)
    command -v openocd >/dev/null 2>&1 || { echo "flash-rp2040: openocd not found on PATH; install OpenOCD (brew install openocd) and attach a Debug Probe" >&2; exit 1; }
    "${OPENOCD_CMD[@]}"
    ;;
esac
