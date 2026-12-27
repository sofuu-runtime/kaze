#!/usr/bin/env bash
# build-ffi.sh -- build and test the in-process C99 host bridges.
#
#   bash scripts/build-ffi.sh
#
#   dist/ffi/kaze_py.c    CPython C-API extension (module `kaze_py`)
#   dist/ffi/kaze_node.c  Node-API C99 addon (`kaze_node`)
#
# Both link the same pure C99 engine (compiler + resumable VM + arena) and
# forward host capability grants. The bridge sources are compiled with the
# project's strict flags; the generated engine sources are compiled with the
# same warnings-off policy as scripts/build-cli.sh.
#
# A bridge is skipped, not failed, when its development headers or runtime
# are absent. The tests are tests/ffi/test_kaze_py.py and
# tests/ffi/test_kaze_node.js; both cover the bidirectional capability
# contract (Kaze -> host allow/deny, host -> Kaze grant envelope, async pause
# and resume, fuel exhaustion).
set -u
cd "$(dirname "$0")/.." || exit 2
ROOT=$(pwd)
CC=${CC:-cc}
WORK=$(mktemp -d "${TMPDIR:-/tmp}/kaze-ffi.XXXXXX")
trap 'rm -rf "$WORK"' EXIT
PASS=0
FAIL=0
SKIP=0

say() { printf '%s\n' "$*"; }

pass() { PASS=$((PASS + 1)); say "PASS  $*"; }
fail() { FAIL=$((FAIL + 1)); say "FAIL  $*"; }
skip() { SKIP=$((SKIP + 1)); say "SKIP  $*"; }

ENGINE_SRCS="$ROOT/dist/kaze_embed.c $ROOT/dist/kaze_vm.c $ROOT/dist/kaze_bc_verify.c $ROOT/dist/kaze_rt.c"

# -- CPython extension ------------------------------------------------------
if command -v python3 >/dev/null 2>&1 &&
   python3-config --includes >/dev/null 2>&1 &&
   python3 -c 'import sysconfig, os, sys; p = sysconfig.get_paths()["include"]; sys.exit(0 if os.path.exists(os.path.join(p, "Python.h")) else 1)' 2>/dev/null; then
    PY_INC=$(python3-config --includes)
    PY_SUFFIX=$(python3-config --extension-suffix)
    # shellcheck disable=SC2086
    if "$CC" -std=c99 -O2 -Wall -Wextra -Werror -pedantic -I "$ROOT/dist" $PY_INC \
            -c "$ROOT/dist/ffi/kaze_py.c" -o "$WORK/kaze_py.o" >"$WORK/py_build.log" 2>&1; then
        if "$CC" -std=c99 -O2 -w -I "$ROOT/dist" $PY_INC -bundle -undefined dynamic_lookup \
                "$WORK/kaze_py.o" $ENGINE_SRCS -lm -o "$WORK/kaze_py$PY_SUFFIX" >>"$WORK/py_build.log" 2>&1 ||
           "$CC" -std=c99 -O2 -w -I "$ROOT/dist" $PY_INC -shared \
                "$WORK/kaze_py.o" $ENGINE_SRCS -lm -o "$WORK/kaze_py$PY_SUFFIX" >>"$WORK/py_build.log" 2>&1; then
            if PYTHONPATH="$WORK" python3 "$ROOT/tests/ffi/test_kaze_py.py" >"$WORK/py_test.log" 2>&1; then
                pass "CPython bridge kaze_py: $(grep -c '^ok' "$WORK/py_test.log") checks, bidirectional capability enforcement"
            else
                fail "CPython bridge kaze_py: tests failed"
                tail -25 "$WORK/py_test.log" | sed 's/^/      /'
            fi
        else
            fail "CPython bridge kaze_py: link failed"
            tail -10 "$WORK/py_build.log" | sed 's/^/      /'
        fi
    else
        fail "CPython bridge kaze_py: strict compile failed"
        tail -10 "$WORK/py_build.log" | sed 's/^/      /'
    fi
else
    skip "CPython bridge kaze_py: Python.h or python3-config not available"
fi

# -- Node-API addon ---------------------------------------------------------
NODE_BIN=""
if command -v node >/dev/null 2>&1; then
    NODE_BIN=$(command -v node)
fi
NODE_INC=""
if [ -n "$NODE_BIN" ]; then
    NODE_PREFIX=$(cd "$(dirname "$NODE_BIN")/.." && pwd)
    for cand in "$NODE_PREFIX/include/node" /opt/homebrew/include/node /usr/local/include/node /usr/include/node; do
        if [ -f "$cand/node_api.h" ]; then NODE_INC=$cand; break; fi
    done
fi
if [ -n "$NODE_BIN" ] && [ -n "$NODE_INC" ]; then
    if "$CC" -std=c99 -O2 -Wall -Wextra -Werror -pedantic -I "$ROOT/dist" -I "$NODE_INC" \
            -c "$ROOT/dist/ffi/kaze_node.c" -o "$WORK/kaze_node.o" >"$WORK/node_build.log" 2>&1; then
        if "$CC" -std=c99 -O2 -w -I "$ROOT/dist" -I "$NODE_INC" -bundle -undefined dynamic_lookup \
                "$WORK/kaze_node.o" $ENGINE_SRCS -lm -o "$WORK/kaze_node.node" >>"$WORK/node_build.log" 2>&1 ||
           "$CC" -std=c99 -O2 -w -I "$ROOT/dist" -I "$NODE_INC" -shared \
                "$WORK/kaze_node.o" $ENGINE_SRCS -lm -o "$WORK/kaze_node.node" >>"$WORK/node_build.log" 2>&1; then
            if KAZE_NODE_ADDON="$WORK/kaze_node.node" "$NODE_BIN" "$ROOT/tests/ffi/test_kaze_node.js" >"$WORK/node_test.log" 2>&1; then
                pass "Node-API bridge kaze_node: $(grep -c '^ok' "$WORK/node_test.log") checks, bidirectional capability enforcement"
            else
                fail "Node-API bridge kaze_node: tests failed"
                tail -25 "$WORK/node_test.log" | sed 's/^/      /'
            fi
        else
            fail "Node-API bridge kaze_node: link failed"
            tail -10 "$WORK/node_build.log" | sed 's/^/      /'
        fi
    else
        fail "Node-API bridge kaze_node: strict compile failed"
        tail -10 "$WORK/node_build.log" | sed 's/^/      /'
    fi
else
    skip "Node-API bridge kaze_node: node or node_api.h not available"
fi

say ""
say "build-ffi: $PASS passed, $SKIP skipped, $FAIL failed"
[ "$FAIL" -eq 0 ]
