#!/usr/bin/env bash
# memory-governor.sh -- how many parallel workers this host can actually run.
#
# Cores are the usual cap. The other cap is physical RAM divided by a per-worker
# estimate: a Kaze worker holds its own arena, and compiler-heavy ones reach
# hundreds of megabytes, so a 4-core/8 GB laptop and a 4-core/64 GB server do not
# have the same safe worker count. The smaller wins, and an explicit
# KAZE_PARALLEL_WORKERS always overrides both -- the operator gets the last word.
#
#   . scripts/memory-governor.sh
#   n=$(kaze_parallel_workers)          # default 256 MB per worker
#   n=$(kaze_parallel_workers 512)      # a heavier workload
#
# Prints one integer.

kaze_physical_mb() {
    local mb
    mb=$(sysctl -n hw.memsize 2>/dev/null | awk '{print int($1/1048576)}')
    if [ -z "$mb" ]; then
        mb=$(awk '/MemTotal/{print int($2/1024)}' /proc/meminfo 2>/dev/null)
    fi
    if [ -z "$mb" ]; then
        mb=${KAZE_ASSUME_RAM_MB:-8192}
    fi
    echo "$mb"
}

kaze_cpu_count() {
    local n
    n=$(sysctl -n hw.ncpu 2>/dev/null || getconf _NPROCESSORS_ONLN 2>/dev/null)
    if [ -z "$n" ]; then n=4; fi
    echo "$n"
}

kaze_parallel_workers() {
    local per_worker_mb=${1:-${KAZE_WORKER_MB:-256}}
    if [ "${KAZE_PARALLEL_WORKERS:-}" != "" ]; then
        echo "$KAZE_PARALLEL_WORKERS"
        return 0
    fi
    local cores by_mem n
    cores=$(kaze_cpu_count)
    by_mem=$(( $(kaze_physical_mb) / per_worker_mb ))
    if [ "$by_mem" -lt 1 ]; then by_mem=1; fi
    n=$cores
    if [ "$by_mem" -lt "$n" ]; then n=$by_mem; fi
    echo "$n"
}

if [ "${BASH_SOURCE[0]}" = "$0" ]; then
    echo "cores=$(kaze_cpu_count) ram_mb=$(kaze_physical_mb) workers=$(kaze_parallel_workers ${1:-})"
fi
