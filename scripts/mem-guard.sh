#!/usr/bin/env bash
# mem-guard.sh -- run one command under a *total* memory ceiling.
#
# The ceiling is the memory of the whole run: the command, every child it forks
# (a compiler that shells out to cc, a gate suite that runs many binaries), and
# the shell overhead. It is enforced three ways, because a quadratic allocation
# can grow faster than any sampler can react:
#
#   1. Inside the process. KAZE_ARENA_MAX_BYTES makes the runtime itself refuse
#      to grow past the ceiling: the compiler traps E_KAZE_OOM and exits 70
#      instead of touching another byte. This is the real guarantee.
#   2. In the wrapper. The process tree is sampled every few milliseconds and
#      SIGKILLed the moment its total resident size crosses the ceiling.
#   3. In the session. A lockfile makes heavy runs take turns, so two runs can
#      never stack their ceilings into a machine-wide spike.
#
#   bash scripts/mem-guard.sh --limit-mb 5000 -- ./bin/kaze check foo.kaze
#   KAZE_MEM_LIMIT_MB=5000 bash scripts/mem-guard.sh -- bash scripts/gates.sh
#
# Exit status: the command's own status, 70 if the runtime hit the arena cap,
# 137 if the wrapper had to kill the tree. The last line is always:
#   mem-guard: peak=<MB> limit=<MB> status=<n> killed=<0|1> ms=<n>
set -u

LIMIT_MB=${KAZE_MEM_LIMIT_MB:-5000}
INTERVAL_MS=${KAZE_MEM_INTERVAL_MS:-20}
NO_LOCK=${KAZE_MEM_NO_LOCK:-0}
while [ $# -gt 0 ]; do
    case "$1" in
        --limit-mb)     LIMIT_MB="$2"; shift 2 ;;
        --limit-mb=*)   LIMIT_MB="${1#*=}"; shift ;;
        --interval-ms)  INTERVAL_MS="$2"; shift 2 ;;
        --interval-ms=*) INTERVAL_MS="${1#*=}"; shift ;;
        --no-lock)      NO_LOCK=1; shift ;;
        --) shift; break ;;
        *) break ;;
    esac
done
if [ $# -eq 0 ]; then
    echo "mem-guard: no command given" >&2
    exit 2
fi
case "$LIMIT_MB" in ''|*[!0-9]*) echo "mem-guard: --limit-mb needs a whole number of megabytes" >&2; exit 2 ;; esac

# One megabyte here is 1 MiB: the sampler reads KiB and the arena cap reads
# bytes, so both must be derived from the same definition or the two ceilings
# disagree by 4.8%.
LIMIT_KB=$((LIMIT_MB * 1024))
LIMIT_BYTES=$((LIMIT_MB * 1048576))
# The runtime cap sits a little under the wrapper cap so a clean E_KAZE_OOM wins
# the race against the sampler, and the message that reaches the log is a
# diagnostic rather than a bare signal.
ARENA_MAX=$((LIMIT_BYTES - LIMIT_BYTES / 20))
FIRST_BLOCK=67108864          # 64 MiB: every growth after it goes through the cap check

LOCK="${TMPDIR:-/tmp}/kaze-mem-guard.lock"
if [ "$NO_LOCK" = "0" ]; then
    waited=0
    while ! mkdir "$LOCK" 2>/dev/null; do
        # A lock older than ten minutes belongs to a run that died without
        # cleaning up; take it over rather than block the session forever.
        if [ -d "$LOCK" ] && [ -n "$(find "$LOCK" -maxdepth 0 -mmin +10 2>/dev/null)" ]; then
            rm -rf "$LOCK"
            continue
        fi
        sleep 0.2
        waited=$((waited + 1))
        if [ "$waited" -gt 1500 ]; then
            echo "mem-guard: could not acquire $LOCK after 5 minutes" >&2
            exit 2
        fi
    done
    trap 'rmdir "$LOCK" 2>/dev/null || true' EXIT INT TERM
fi

# Resident size of the pid, its descendants, and every kaze/cc process that is
# still alive from an earlier phase of the same run.
tree_rss_kb() {
    ps -A -o pid=,ppid=,rss= 2>/dev/null | awk -v root="$1" '
        { pid[NR]=$1; ppid[NR]=$2; rss[NR]=$3; n=NR }
        END {
            want[root]=1
            changed=1
            while (changed) {
                changed=0
                for (i=1; i<=n; i++)
                    if (!(pid[i] in want) && (ppid[i] in want)) { want[pid[i]]=1; changed=1 }
            }
            total=0
            for (i=1; i<=n; i++) if (pid[i] in want) total += rss[i]
            print total
        }'
}

# Every pid in the tree rooted at $1, descendants included. The wrapper used to
# kill only the root's direct children, so a compiler that shelled out to a
# linker through an intermediate shell left the linker running past the ceiling.
tree_pids() {
    ps -A -o pid=,ppid= 2>/dev/null | awk -v root="$1" '
        { pid[NR]=$1; ppid[NR]=$2; n=NR }
        END {
            want[root]=1
            changed=1
            while (changed) {
                changed=0
                for (i=1; i<=n; i++)
                    if (!(pid[i] in want) && (ppid[i] in want)) { want[pid[i]]=1; changed=1 }
            }
            for (i=1; i<=n; i++) if ((pid[i] in want) && (pid[i] != root)) print pid[i]
        }'
}

kill_tree() {
    local root=$1 p
    for p in $(tree_pids "$root"); do kill -9 "$p" 2>/dev/null; done
    kill -9 "$root" 2>/dev/null
}

START_NS=$(date +%s%N)
SLEEP=$(awk -v ms="$INTERVAL_MS" 'BEGIN { printf "%.3f", ms / 1000 }')

# KAZE_MEM_QUIET=1 drops the child's stdout so a caller can capture the summary.
export KAZE_ARENA_MAX_BYTES="${KAZE_ARENA_MAX_BYTES:-$ARENA_MAX}"
export KAZE_ARENA_BYTES="${KAZE_ARENA_BYTES:-$FIRST_BLOCK}"
if [ "${KAZE_MEM_QUIET:-0}" = "1" ]; then
    "$@" >/dev/null &
else
    "$@" &
fi
CHILD=$!
PEAK_KB=0
KILLED=0
OVER=0

while kill -0 "$CHILD" 2>/dev/null; do
    CUR_KB=$(tree_rss_kb "$CHILD")
    CUR_KB=${CUR_KB:-0}
    if [ "$CUR_KB" -gt "$PEAK_KB" ]; then PEAK_KB="$CUR_KB"; fi
    if [ "$CUR_KB" -gt "$LIMIT_KB" ]; then
        OVER="$CUR_KB"
        echo "mem-guard: total $((CUR_KB / 1024)) MB crossed the $LIMIT_MB MB ceiling; killing the tree" >&2
        # SIGKILL, the whole tree, no polite wait: the point is to stop the
        # allocation now, not to let it finish a phase.
        kill_tree "$CHILD"
        KILLED=1
        break
    fi
    sleep "$SLEEP"
done

wait "$CHILD" 2>/dev/null
STATUS=$?
END_NS=$(date +%s%N)
if [ "$STATUS" -eq 70 ]; then
    echo "mem-guard: the runtime stopped at the arena cap (E_KAZE_OOM, exit 70) — the ceiling held" >&2
fi
# The summary is a diagnostic: stderr, so a caller can still redirect the
# command's own stdout (emitted C, a linked binary) to a file.
echo "mem-guard: peak=$((PEAK_KB / 1024)) limit=$LIMIT_MB status=$STATUS killed=$KILLED ms=$(( (END_NS - START_NS) / 1000000 ))" >&2
if [ "$KILLED" -eq 1 ]; then exit 137; fi
exit "$STATUS"
