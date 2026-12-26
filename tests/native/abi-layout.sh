#!/usr/bin/env bash
# Compile-time ABI layout checks for the native backend's runtime interop and
# the shared kaze_rt_abi_v1 runtime contract (Plan 35 U0).
set -eu
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
CC=${CC:-cc}
TMP=$(mktemp -d "${TMPDIR:-/tmp}/kaze-abi.XXXXXX")
trap 'rm -rf "$TMP"' EXIT
SRC="$ROOT/tests/native/abi_layout.c"
CFLAGS="-std=c99 -O2 -Wall -Wextra -Werror -pedantic -I$ROOT/dist"
"$CC" $CFLAGS "$SRC" -o "$TMP/abi_host"
"$TMP/abi_host"
host_arch=$("$TMP/abi_host" >/dev/null 2>&1; uname -m)
x86=skipped
case $(uname -s) in
  Darwin)
    if "$CC" $CFLAGS -arch x86_64 -c "$SRC" -o "$TMP/abi_x86_64.o" 2>"$TMP/x86.err"; then
      x86=compile-clean
    else
      x86="failed"
      cat "$TMP/x86.err" >&2
    fi
    ;;
esac

# The shared runtime ABI header is checked for the other shapes Plan 35 names:
# wasm32 and thumb, each with 4-byte and 8-byte kaze_float_t. zig is the cross
# compiler the bare-metal and playground builds use.
printf '#include "kaze_rt_abi.h"\nint kaze_abi_probe(void) { return KAZE_RT_ABI_V1; }\n' > "$TMP/abi_probe.c"
wasm=skipped
thumb=skipped
if command -v zig >/dev/null 2>&1; then
  INC=$(zig cc -print-file-name=include 2>/dev/null)
  wasm=compile-clean
  thumb=compile-clean
  for d in "" "-DKAZE_USE_DOUBLE"; do
    if ! zig cc -target wasm32-freestanding -Os -ffreestanding -nostdinc \
        -isystem "$ROOT/dist/baremetal-include" -isystem "$INC" -I "$ROOT/dist" \
        -DKAZE_NO_HEAP -DKAZE_NO_SIGNALS $d -c "$TMP/abi_probe.c" -o "$TMP/abi_wasm.o" 2>"$TMP/wasm.err"; then
      wasm="failed"
      cat "$TMP/wasm.err" >&2
    fi
    if ! zig cc -target thumb-freestanding-eabi -mcpu=cortex_m0plus -Os -ffreestanding -nostdinc \
        -isystem "$ROOT/dist/baremetal-include" -isystem "$INC" -I "$ROOT/dist" \
        -DKAZE_NO_HEAP -DKAZE_NO_SIGNALS $d -c "$TMP/abi_probe.c" -o "$TMP/abi_thumb.o" 2>"$TMP/thumb.err"; then
      thumb="failed"
      cat "$TMP/thumb.err" >&2
    fi
  done
fi

echo "abi-layout: host($host_arch) assertions passed; x86_64 $x86; wasm32 $wasm; thumb $thumb"
[ "$x86" != failed ] && [ "$wasm" != failed ] && [ "$thumb" != failed ]
