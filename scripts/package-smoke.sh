#!/usr/bin/env bash
# package-smoke.sh -- prove the two distribution shapes in Plan 22 work.
#
#   1. A staged install (DESTDIR + PREFIX) resolves share/kaze/std/.
#   2. A lone bin/kaze copied into an empty directory still resolves
#      use "std/..." from the stdlib embedded in the executable.
#
# Both run from a temp project outside the checkout, with KAZE_STD_DIR unset
# and HOME pointed at a scratch directory, so neither can borrow the repo's
# lib/ or ~/.local.  The marker module below is only present in the staged
# tree: it proves the staged run did not fall back to the embedded copy.
set -u

ROOT=$(cd "$(dirname "$0")/.." && pwd)
KAZE=${KAZE_BIN:-$ROOT/bin/kaze}
if [ ! -x "$KAZE" ]; then
    echo "package-smoke: $KAZE is missing; run scripts/build-cli.sh" >&2
    exit 2
fi

T=$(mktemp -d "${TMPDIR:-/tmp}/kaze-package.XXXXXX")
trap 'rm -rf "$T"' EXIT
FAIL=0
pass() { echo "PASS $*"; }
fail() { echo "FAIL $*"; FAIL=1; }

mkdir -p "$T/project" "$T/home" "$T/lone"
cat > "$T/project/std_import.kaze" <<'EOS'
use "std/nn"
use "std/optim"
use "std/data"
use "std/ml"
use "std/json"

action main():
    return 42
EOS
cat > "$T/project/staged_only.kaze" <<'EOS'
use "std/marker"
use "std/nn"

action main():
    return marker()
EOS

run_isolated() {
    local bin=$1
    shift
    ( cd "$T/project" && env -u KAZE_STD_DIR HOME="$T/home" "$bin" "$@" )
}

# ---------------------------------------------------------------------------
# 1. staged install prefix
# ---------------------------------------------------------------------------
if ! DESTDIR="$T/root" PREFIX=/opt/kaze bash "$ROOT/scripts/install.sh" --no-build >"$T/install.log" 2>&1; then
    fail "staged install"
    tail -5 "$T/install.log" | sed 's/^/    /'
else
    STAGED="$T/root/opt/kaze/bin/kaze"
    STD="$T/root/opt/kaze/share/kaze/std"
    if [ ! -x "$STAGED" ] || [ ! -f "$STD/nn.kaze" ]; then
        fail "staged install layout"
    else
        pass "staged install layout"
    fi
    # A marker that exists only in the staged stdlib: if this compiles, the
    # staged binary read the staged share/kaze/std, not its embedded copy.
    printf 'action marker() -> num:\n    return 7\n' > "$STD/marker.kaze"
    if run_isolated "$STAGED" check std_import.kaze >"$T/staged_check.log" 2>&1; then
        pass "staged check std/nn + std/optim + std/data + std/json"
    else
        fail "staged check"
        tail -5 "$T/staged_check.log" | sed 's/^/    /'
    fi
    if run_isolated "$STAGED" check staged_only.kaze >"$T/marker.log" 2>&1; then
        pass "staged share/kaze/std is authoritative (marker module)"
    else
        fail "staged marker (embedded fallback was used?)"
        tail -5 "$T/marker.log" | sed 's/^/    /'
    fi
    if run_isolated "$STAGED" run std_import.kaze >"$T/staged_run.log" 2>&1; then
        pass "staged run"
    else
        fail "staged run"
        tail -5 "$T/staged_run.log" | sed 's/^/    /'
    fi
fi

# ---------------------------------------------------------------------------
# 2. lone binary: no share/, no lib/, no repo
# ---------------------------------------------------------------------------
cp "$KAZE" "$T/lone/kaze"
chmod 755 "$T/lone/kaze"
LONE="$T/lone/kaze"
if run_isolated "$LONE" check std_import.kaze >"$T/lone_check.log" 2>&1; then
    pass "lone binary check (embedded std)"
else
    fail "lone binary check"
    tail -5 "$T/lone_check.log" | sed 's/^/    /'
fi
if run_isolated "$LONE" run std_import.kaze 2>&1 | grep -q '^42$'; then
    pass "lone binary run"
else
    fail "lone binary run"
fi
if run_isolated "$LONE" build std_import.kaze -o "$T/project/lone_bin" >"$T/lone_build.log" 2>&1; then
    pass "lone binary build"
else
    fail "lone binary build"
    tail -5 "$T/lone_build.log" | sed 's/^/    /'
fi
# The lone binary must not see the staged marker.
if run_isolated "$LONE" check staged_only.kaze >/dev/null 2>&1; then
    fail "lone binary unexpectedly saw staged std/marker"
else
    pass "lone binary is independent of the staged tree"
fi

if [ "$FAIL" -ne 0 ]; then
    echo "package-smoke: FAILED" >&2
    exit 1
fi
echo "package-smoke: OK (staged prefix + lone binary)"
