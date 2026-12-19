#!/usr/bin/env bash
# phase19-bench.sh -- physical bench gate for Phase 19.
#
# The roadmap asks for a logic-analyzer measurement on real silicon: PWM jitter
# <= 200 ns and IMU SPI bursts <= 125 us over 1,000,000 continuous cycles.
# That measurement cannot be produced without a target board attached, and a
# simulator number is not a bench number. So:
#
#   * no target silicon detected -> print SKIP and exit 0 (recorded as a skip,
#     never as a pass);
#   * target present -> run the attached-bench harness ($KAZE_BENCH_RUNNER) if
#     configured, and require its MEASURE lines to meet the limits. A board
#     alone is not a measurement: without a runner the gate fails.
#
# Detection: KAZE_BENCH_TARGET=1 forces the attached path; otherwise a mounted
# RP2040 UF2 volume or a USB debug probe (ST-Link / CMSIS-DAP / Pico) is looked
# for. Override with KAZE_BENCH_PROBE=0 to force the skip path.
set -u
if [ "${KAZE_BENCH_PROBE:-1}" = "0" ]; then
  echo "SKIP physical bench (no target silicon attached)"
  exit 0
fi
attached=0
if [ "${KAZE_BENCH_TARGET:-0}" = "1" ]; then
  attached=1
fi
if [ -d /Volumes/RPI-RP2 ]; then attached=1; fi
if [ "$(uname -s)" = "Darwin" ] && command -v system_profiler >/dev/null 2>&1; then
  if system_profiler SPUSBDataType 2>/dev/null | grep -qiE 'ST-Link|STLink|CMSIS-DAP|Raspberry Pi Pico|RP2040'; then
    attached=1
  fi
fi
if [ "$attached" -ne 1 ]; then
  echo "SKIP physical bench (no target silicon attached)"
  exit 0
fi
if [ -z "${KAZE_BENCH_RUNNER:-}" ] || [ ! -x "${KAZE_BENCH_RUNNER}" ]; then
  echo "FAIL physical bench: target silicon detected but no KAZE_BENCH_RUNNER harness is configured" >&2
  exit 1
fi
out=$("$KAZE_BENCH_RUNNER" 2>&1) || { printf '%s\n' "$out"; echo "FAIL physical bench: runner exited non-zero" >&2; exit 1; }
printf '%s\n' "$out"
jitter=$(printf '%s\n' "$out" | sed -n 's/^MEASURE .*jitter_ns=\([0-9][0-9.]*\).*/\1/p' | head -1)
spi=$(printf '%s\n' "$out" | sed -n 's/^MEASURE .*worst_cycles=\([0-9][0-9.]*\).*/\1/p' | head -1)
cycles=$(printf '%s\n' "$out" | sed -n 's/^MEASURE .*cycles=\([0-9][0-9.]*\).*/\1/p' | head -1)
if [ -z "$jitter" ] || [ -z "$spi" ]; then
  echo "FAIL physical bench: runner produced no jitter/SPI MEASURE lines" >&2
  exit 1
fi
ok=$(awk -v j="$jitter" -v s="$spi" 'BEGIN { print (j <= 200.0 && s <= 60000.0) ? 1 : 0 }')
if [ "$ok" != "1" ]; then
  echo "FAIL physical bench: jitter ${jitter} ns (limit 200) or SPI ${spi} cycles (limit 60000)" >&2
  exit 1
fi
if [ -n "$cycles" ] && [ "$cycles" -lt 1000000 ]; then
  echo "FAIL physical bench: only ${cycles} cycles measured (need 1000000)" >&2
  exit 1
fi
echo "phase19-bench: PWM jitter ${jitter} ns, IMU SPI ${spi} cycles on attached silicon"
