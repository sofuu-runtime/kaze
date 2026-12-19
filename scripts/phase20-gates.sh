#!/usr/bin/env bash
# phase20-gates.sh -- Phase 20 gates: hermetic package manager, DAP debugger,
# and publishable npm/PyPI/Homebrew artifacts.
#
#   bash scripts/phase20-gates.sh
#   bash scripts/phase20-gates.sh --list
#
# Gates:
#   1. `kaze pkg init` scaffold has [package], [dependencies], [capabilities],
#      [target]; lock/verify succeed offline
#   2. three-package offline project (app -> kit -> leaf) locks, verifies and
#      builds to a working binary (47) with no network access
#   3. bit-flipping one byte of a locked dependency fails with
#      E_KAZE_PKG_CHECKSUM_MISMATCH (exit 1) and blocks `kaze build`
#   4. an undeclared transitive capability request fails with
#      E_KAZE_CAP_DENIED; an ambient network dependency fails with
#      E_KAZE_PKG_UNVERIFIED in lock, verify and add
#   5. automated DAP transcript against `kaze lsp --dap` (breakpoint, frames,
#      locals, evaluate, telemetry, step-over, step-in)
#   6. npm package: `npm pack` succeeds, tarball carries bin/kaze.js, the
#      launcher forwards to kaze (or fails closed 127 with no binary)
#   7. PyPI package: `python3 -m build` succeeds, wheel is non-empty and
#      installs a working `kaze` entry point
#   8. Homebrew: `brew audit --strict` passes on a temp tap (or SKIP when brew
#      is unavailable), and `sha256` matches the checksum manifest
#   9. release archives are deterministic and multi-arch checksum manifest is
#      well-formed with source + all four triples
set -u
cd "$(dirname "$0")/.." || exit 2
ROOT=$(pwd)
TMP=$(mktemp -d "${TMPDIR:-/tmp}/kaze-phase20.XXXXXX")
trap 'rm -rf "$TMP"' EXIT
KAZE=${KAZE_BIN:-$ROOT/bin/kaze}
export KAZE_STD_DIR=${KAZE_STD_DIR:-$ROOT/lib}
PASS=0
FAIL=0
SKIP=0

if [ "${1:-}" = '--list' ]; then
    sed -n 's/^gate_begin "\([^"]*\)".*/\1/p' "$0"
    exit 0
fi

gate_begin() {
    GATE_NAME=$1
    GATE_OUT=$TMP/gate.out
    : > "$GATE_OUT"
}
gate_end() {
    if [ "$1" -eq 0 ]; then
        PASS=$((PASS + 1))
        printf '%-50s PASS  %s\n' "$GATE_NAME" "$(tail -1 "$GATE_OUT" | cut -c1-70)"
    elif [ "$1" -eq 77 ]; then
        SKIP=$((SKIP + 1))
        printf '%-50s SKIP  %s\n' "$GATE_NAME" "$(tail -1 "$GATE_OUT" | cut -c1-70)"
    else
        FAIL=$((FAIL + 1))
        printf '%-50s FAIL\n' "$GATE_NAME"
        sed 's/^/    /' "$GATE_OUT" | tail -18
    fi
}

if [ ! -x "$KAZE" ]; then
    echo "phase20: $KAZE is missing; run scripts/build-cli.sh" >&2
    exit 2
fi

# ---------------------------------------------------------------------------
# 1. pkg init / lock / verify
# ---------------------------------------------------------------------------
gate_begin "kaze pkg init scaffold, lock and verify"
(
    cd "$TMP" || exit 1
    "$KAZE" pkg init fresh >init.out 2>&1 || { cat init.out; exit 1; }
    for section in '[package]' '[dependencies]' "[capabilities]" '[target]'; do
        grep -qF "$section" fresh/kaze.toml || { echo "missing section $section"; cat fresh/kaze.toml; exit 1; }
    done
    cd fresh || exit 1
    "$KAZE" pkg lock >lock.out 2>&1 || { cat lock.out; exit 1; }
    test -s kaze.lock || { echo "kaze.lock not written"; exit 1; }
    grep -q '^sha256 = "[0-9a-f]\{64\}"' kaze.lock || { echo "lock has no sha256 digest"; cat kaze.lock; exit 1; }
    "$KAZE" pkg verify >verify.out 2>&1 || { cat verify.out; exit 1; }
    grep -q '^kaze pkg verify: ok (1 module(s)' verify.out || { cat verify.out; exit 1; }
    echo "scaffold has all four sections; lock preimage verified (1 module)"
) >"$GATE_OUT" 2>&1
gate_end $?

# ---------------------------------------------------------------------------
# 2-4. multi-package offline build, tamper, capability audit
# ---------------------------------------------------------------------------
gate_begin "three-package offline build (app -> kit -> leaf)"
MULTI="$TMP/multi"
mkdir -p "$MULTI"
(
    cd "$MULTI" || exit 1
    "$KAZE" pkg init app >/dev/null 2>&1 || exit 1
    mkdir -p app/vendor/kit/src app/vendor/leaf/src
    cat > app/vendor/leaf/kaze.toml <<'EOF'
[package]
name = "leaf"
version = "0.1.0"
entry = "src/lib.kaze"

[capabilities]
allow = []
EOF
    cat > app/vendor/leaf/src/lib.kaze <<'EOF'
pub action leaf_val() -> num:
    return 7
EOF
    cat > app/vendor/kit/kaze.toml <<'EOF'
[package]
name = "kit"
version = "0.2.0"
entry = "src/lib.kaze"

[dependencies]
leaf = { path = "../leaf" }

[capabilities]
allow = []
EOF
    cat > app/vendor/kit/src/lib.kaze <<'EOF'
use "../../leaf/src/lib.kaze"
pub action kit_val() -> num:
    return 40 + leaf_val()
EOF
    cat > app/src/main.kaze <<'EOF'
use "../vendor/kit/src/lib.kaze"
action main() -> num:
    return kit_val()
EOF
    cd app || exit 1
    "$KAZE" pkg add kit vendor/kit >add.out 2>&1 || { cat add.out; exit 1; }
    grep -q '^kit = { path = "vendor/kit" }' kaze.toml || { echo "add did not edit [dependencies]"; cat kaze.toml; exit 1; }
    "$KAZE" pkg lock >lock.out 2>&1 || { cat lock.out; exit 1; }
    for mod in src/main.kaze vendor/kit/src/lib.kaze vendor/leaf/src/lib.kaze; do
        grep -qF "path = \"$mod\"" kaze.lock || { echo "lock missing $mod"; cat kaze.lock; exit 1; }
    done
    "$KAZE" pkg verify >verify.out 2>&1 || { cat verify.out; exit 1; }
    grep -q '3 module(s), 1 dependency(ies)' verify.out || { cat verify.out; exit 1; }
    "$KAZE" pkg build >build.out 2>&1 || { cat build.out; exit 1; }
    out=$(./app 2>&1) || { echo "built app exited nonzero"; exit 1; }
    [ "$out" = "47" ] || { echo "expected 47, got $out"; exit 1; }
    echo "app -> kit -> leaf locked (3 modules), verified and built offline; output 47"
) >"$GATE_OUT" 2>&1
gate_end $?

gate_begin "tampered dependency -> E_KAZE_PKG_CHECKSUM_MISMATCH"
(
    cd "$MULTI/app" || exit 1
    cp kaze.lock "$TMP/lock.good"
    # Flip one byte inside the locked transitive dependency's cached source.
    python3 - <<'PY'
p = "vendor/kit/src/lib.kaze"
b = bytearray(open(p, "rb").read())
i = len(b) // 2
b[i] ^= 0x01
open(p, "wb").write(bytes(b))
PY
    "$KAZE" pkg verify >tamper.out 2>&1
    rc=$?
    if [ "$rc" -ne 1 ]; then echo "verify rc=$rc (expected 1)"; cat tamper.out; exit 1; fi
    grep -q 'E_KAZE_PKG_CHECKSUM_MISMATCH' tamper.out || { echo "missing checksum diagnostic"; cat tamper.out; exit 1; }
    "$KAZE" pkg build >build.out 2>&1
    brc=$?
    if [ "$brc" -eq 0 ] || ! grep -q 'E_KAZE_PKG_CHECKSUM_MISMATCH' build.out; then
        echo "pkg build did not stop on tampered cache (rc=$brc)"; cat build.out; exit 1
    fi
    # Restore the byte; verify passes again and the locked digest is unchanged.
    python3 - <<'PY'
p = "vendor/kit/src/lib.kaze"
b = bytearray(open(p, "rb").read())
i = len(b) // 2
b[i] ^= 0x01
open(p, "wb").write(bytes(b))
PY
    cmp -s kaze.lock "$TMP/lock.good" || { echo "lock changed unexpectedly"; exit 1; }
    "$KAZE" pkg verify >restored.out 2>&1 || { cat restored.out; exit 1; }
    echo "one-bit flip detected (verify rc=1, build halted), clean source verifies again"
) >"$GATE_OUT" 2>&1
gate_end $?

gate_begin "transitive capability escalation -> E_KAZE_CAP_DENIED"
(
    cd "$MULTI/app" || exit 1
    cp vendor/kit/kaze.toml "$TMP/kit.toml.good"
    cp vendor/kit/src/lib.kaze "$TMP/kit.lib.kaze.good"
    cp kaze.toml "$TMP/app.toml.good"
    cp kaze.lock "$TMP/app.lock.good"

    # (a) dependency manifest asks for a capability the root never allowed
    cat > vendor/kit/kaze.toml <<'EOF'
[package]
name = "kit"
version = "0.2.0"
entry = "src/lib.kaze"

[dependencies]
leaf = { path = "../leaf" }

[capabilities]
allow = ["sensor"]
EOF
    "$KAZE" pkg verify >cap1.out 2>&1
    rc=$?
    cp "$TMP/kit.toml.good" vendor/kit/kaze.toml
    if [ "$rc" -ne 1 ] || ! grep -q 'E_KAZE_CAP_DENIED' cap1.out; then
        echo "dependency capability escalation not refused (rc=$rc)"; cat cap1.out; exit 1
    fi

    # (b) transitive module declares needs: lidar.scan while root allow is []
    python3 - <<'PY'
p = "vendor/kit/src/lib.kaze"
s = open(p).read()
open(p, "w").write("needs: lidar.scan\n" + s)
PY
    "$KAZE" pkg lock >cap2.out 2>&1
    rc=$?
    cp "$TMP/kit.lib.kaze.good" vendor/kit/src/lib.kaze
    if [ "$rc" -ne 1 ] || ! grep -q 'E_KAZE_CAP_DENIED' cap2.out || ! grep -q "capability 'sensor'" cap2.out; then
        echo "transitive module needs not refused (rc=$rc)"; cat cap2.out; exit 1
    fi

    # (c) ambiguous manifest state check: restoring then verifying passes
    "$KAZE" pkg verify >restored.out 2>&1 || { cat restored.out; exit 1; }
    echo "dependency allow subset and transitive needs: audited (E_KAZE_CAP_DENIED, rc=1)"
) >"$GATE_OUT" 2>&1
gate_end $?

gate_begin "ambient network dependency -> E_KAZE_PKG_UNVERIFIED"
(
    cd "$MULTI/app" || exit 1
    cp kaze.toml "$TMP/app.toml.good"
    "$KAZE" pkg add netkit https://example.com/netkit.tar.gz >netadd.out 2>&1
    rc=$?
    if [ "$rc" -ne 1 ] || ! grep -q 'E_KAZE_PKG_UNVERIFIED' netadd.out; then
        echo "pkg add accepted a URL dependency (rc=$rc)"; cat netadd.out; exit 1
    fi
    "$KAZE" pkg add --url https://example.com/x.git netkit >netadd2.out 2>&1
    rc=$?
    if [ "$rc" -ne 1 ] || ! grep -q 'E_KAZE_PKG_UNVERIFIED' netadd2.out; then
        echo "pkg add --url accepted a network dependency (rc=$rc)"; cat netadd2.out; exit 1
    fi
    cmp -s kaze.toml "$TMP/app.toml.good" || { echo "failed add modified kaze.toml"; exit 1; }
    python3 - <<'PY'
p = "kaze.toml"
s = open(p, "r", encoding="utf-8").read()
open(p, "w", encoding="utf-8").write(s.replace('path = "vendor/kit"', 'url = "https://example.com/kit.tgz"'))
PY
    "$KAZE" pkg verify >netverify.out 2>&1
    rc=$?
    cp "$TMP/app.toml.good" kaze.toml
    if [ "$rc" -ne 1 ] || ! grep -q 'E_KAZE_PKG_UNVERIFIED' netverify.out; then
        echo "verify accepted an ambient network dependency (rc=$rc)"; cat netverify.out; exit 1
    fi
    "$KAZE" pkg verify >restored.out 2>&1 || { cat restored.out; exit 1; }
    echo "URL/registry dependencies refused by add and verify (offline-only)"
) >"$GATE_OUT" 2>&1
gate_end $?

# ---------------------------------------------------------------------------
# 5. DAP transcript
# ---------------------------------------------------------------------------
gate_begin "DAP transcript (kaze lsp --dap)"
python3 "$ROOT/scripts/phase20/dap_transcript.py" --kaze-bin "$KAZE" >"$GATE_OUT" 2>&1
rc=$?
if [ "$rc" -eq 0 ] && grep -q '^dap-transcript: PASS' "$GATE_OUT"; then
    tail -1 "$GATE_OUT" > "$TMP/dap.summary"
    { grep '^PASS ' "$GATE_OUT" | head -3; cat "$TMP/dap.summary"; } >"$GATE_OUT"
    gate_end 0
else
    gate_end 1
fi

# ---------------------------------------------------------------------------
# 6. npm package
# ---------------------------------------------------------------------------
gate_begin "npm pack + offline launcher"
if ! command -v npm >/dev/null 2>&1; then
    echo "npm not installed" >"$GATE_OUT"
    gate_end 77
else
    (
        cp -R "$ROOT/dist/package-manifests/npm" "$TMP/npm"
        cd "$TMP/npm" || exit 1
        node --check bin/kaze.js || exit 1
        tgz=$(npm pack --silent 2>pack.err | tail -1) || { cat pack.err; exit 1; }
        test -f "$tgz" || { echo "npm pack produced no tarball"; exit 1; }
        tar -tzf "$tgz" >files.txt
        grep -q '^package/bin/kaze.js$' files.txt || { echo "tarball missing bin/kaze.js"; cat files.txt; exit 1; }
        mkdir unpack && tar -xzf "$tgz" -C unpack
        node --check unpack/package/bin/kaze.js || exit 1
        # Launcher with KAZE_BIN forwards version unchanged.
        KAZE_BIN="$KAZE" node unpack/package/bin/kaze.js version >ver.out 2>&1 || { cat ver.out; exit 1; }
        grep -q '^kaze 1.0' ver.out || { cat ver.out; exit 1; }
        # Launcher without any binary fails closed with 127 and says why.
        node_bin=$(command -v node)
        env -i KAZE_BIN=/nonexistent HOME="$TMP" "$node_bin" unpack/package/bin/kaze.js version >missing.out 2>&1
        rc=$?
        if [ "$rc" -ne 127 ] || ! grep -q 'native toolchain binary not found' missing.out; then
            echo "launcher did not fail closed (rc=$rc)"; cat missing.out; exit 1
        fi
        echo "npm pack $(printf '%s' "$tgz") ships bin/kaze.js; wrapper forwards and fails closed 127"
    ) >"$GATE_OUT" 2>&1
    gate_end $?
fi

# ---------------------------------------------------------------------------
# 7. PyPI package
# ---------------------------------------------------------------------------
gate_begin "python3 -m build + wheel entry point"
(
    cp -R "$ROOT/dist/package-manifests/pypi" "$TMP/pypi"
    cd "$TMP/pypi" || exit 1
    rm -rf dist build kaze_lang.egg-info
    python3 -m build >build.log 2>&1 || { tail -12 build.log; exit 1; }
    ls dist/kaze_lang-1.0.0.tar.gz >/dev/null 2>&1 || { echo "missing sdist"; exit 1; }
    whl=$(ls dist/kaze_lang-1.0.0-py3-none-any.whl 2>/dev/null || true)
    test -n "$whl" || { echo "missing wheel"; exit 1; }
    unzip -l "$whl" >wheel.txt
    for name in kaze_lang/__init__.py kaze_lang/cli.py kaze_lang/__main__.py 'kaze_lang-1.0.0.dist-info/entry_points.txt'; do
        grep -q "$name" wheel.txt || { echo "wheel missing $name"; cat wheel.txt; exit 1; }
    done
    # Install the wheel into an isolated venv and exercise the console script.
    python3 -m venv "$TMP/venv" >/dev/null 2>&1 || { echo "venv creation failed"; exit 1; }
    "$TMP/venv/bin/pip" install --no-index --quiet "$PWD/$whl" >pip.log 2>&1 || { tail -8 pip.log; exit 1; }
    KAZE_BIN="$KAZE" "$TMP/venv/bin/kaze" version >ver.out 2>&1 || { cat ver.out; exit 1; }
    grep -q '^kaze 1.0' ver.out || { cat ver.out; exit 1; }
    env -i PATH=/usr/bin:/bin HOME="$TMP" "$TMP/venv/bin/kaze" version >missing.out 2>&1
    rc=$?
    if [ "$rc" -ne 127 ] || ! grep -q 'native toolchain binary not found' missing.out; then
        echo "python wrapper did not fail closed (rc=$rc)"; cat missing.out; exit 1
    fi
    echo "sdist+wheel built; wheel installs kaze_lang and console script forwards / fails closed 127"
) >"$GATE_OUT" 2>&1
gate_end $?

# ---------------------------------------------------------------------------
# 8. Homebrew formula audit
# ---------------------------------------------------------------------------
gate_begin "brew audit --strict (temp tap)"
if ! command -v brew >/dev/null 2>&1; then
    echo "brew not installed" >"$GATE_OUT"
    gate_end 77
else
    (
        set -e
        formula="$ROOT/dist/package-manifests/homebrew/Formula/kaze.rb"
        test -f "$formula" || { echo "missing Formula/kaze.rb"; exit 1; }
        # The checked-in pin is 64 hex and agrees with the checksum manifest.
        grep -Eq '^[[:space:]]*sha256 "[0-9a-f]{64}"' "$formula" || { echo "formula sha256 missing"; exit 1; }
        pin=$(sed -n 's/^[[:space:]]*sha256 "\([0-9a-f]*\)".*/\1/p' "$formula" | head -1)
        manifest_pin=$(awk '$2=="kaze-1.0.0-src.tar.gz"{print $1}' "$ROOT/dist/package-manifests/checksums.txt")
        [ "$pin" = "$manifest_pin" ] || { echo "formula sha256 $pin != manifest $manifest_pin"; exit 1; }
        tap="$(brew --repository)/Library/Taps/sofuu/homebrew-kaze"
        rm -rf "$tap"
        mkdir -p "$tap/Formula"
        cp "$formula" "$tap/Formula/kaze.rb"
        (cd "$tap" && git init -q . && git add -A && git -c user.email=gate@kaze -c user.name=gate commit -qm init)
        xdg="$TMP/brew-xdg"
        mkdir -p "$xdg"
        XDG_CONFIG_HOME="$xdg" HOMEBREW_NO_AUTO_UPDATE=1 brew trust --formula sofuu/kaze/kaze >"$TMP/trust.log" 2>&1 || { cat "$TMP/trust.log"; rm -rf "$tap"; exit 1; }
        rc=0
        XDG_CONFIG_HOME="$xdg" HOMEBREW_NO_AUTO_UPDATE=1 python3 - "$tap" <<'PY' || rc=$?
import subprocess, sys
r = subprocess.run(["brew", "audit", "--strict", "--formula", "sofuu/kaze/kaze"],
                   capture_output=True, text=True, timeout=120)
sys.stdout.write(r.stdout[-2000:])
sys.stderr.write(r.stderr[-1000:])
sys.exit(r.returncode)
PY
        rm -rf "$tap"
        [ "$rc" -eq 0 ] || exit 1
        echo "brew audit --strict clean on temp tap; sha256 matches checksums.txt"
    ) >"$GATE_OUT" 2>&1
    gate_end $?
fi

# ---------------------------------------------------------------------------
# 9. release checksum manifest + deterministic source archive
# ---------------------------------------------------------------------------
gate_begin "release checksums (multi-arch manifest + determinism)"
(
    set -e
    manifest="$ROOT/dist/package-manifests/checksums.txt"
    test -s "$manifest" || { echo "missing checksums.txt"; exit 1; }
    for triple in aarch64-apple-darwin x86_64-apple-darwin aarch64-unknown-linux-gnu x86_64-unknown-linux-gnu; do
        grep -q "  kaze-1.0.0-$triple.tar.gz\$" "$manifest" || { echo "manifest missing $triple"; cat "$manifest"; exit 1; }
    done
    grep -q '  kaze-1.0.0-src.tar.gz$' "$manifest" || { echo "manifest missing source archive"; exit 1; }
    awk 'NF==2 && $1 ~ /^[0-9a-f]{64}$/ {ok++} END {exit !(ok>=5)}' "$manifest" || { echo "manifest digests malformed"; cat "$manifest"; exit 1; }
    # Deterministic source archive: two builds in temp yield identical digests.
    python3 "$ROOT/scripts/make-release-archive.py" --root "$ROOT" --version 1.0.0 \
        --out "$TMP/src-a.tar.gz" --prefix kaze-1.0.0
    python3 "$ROOT/scripts/make-release-archive.py" --root "$ROOT" --version 1.0.0 \
        --out "$TMP/src-b.tar.gz" --prefix kaze-1.0.0
    sha_a=$(shasum -a 256 "$TMP/src-a.tar.gz" | awk '{print $1}')
    sha_b=$(shasum -a 256 "$TMP/src-b.tar.gz" | awk '{print $1}')
    [ "$sha_a" = "$sha_b" ] || { echo "source archive not deterministic ($sha_a vs $sha_b)"; exit 1; }
    # Any produced release archives present on disk must match their manifest digest.
    checked=0
    while read -r sha name; do
        case "$name" in \#*|sha256|"") continue ;; esac
        f="$ROOT/dist/release/$name"
        if [ -f "$f" ]; then
            got=$(shasum -a 256 "$f" | awk '{print $1}')
            [ "$got" = "$sha" ] || { echo "digest mismatch for $name"; exit 1; }
            checked=$((checked + 1))
        fi
    done < "$manifest"
    echo "manifest lists source + 4 triples; deterministic digest $sha_a; $checked on-disk archive(s) match"
) >"$GATE_OUT" 2>&1
gate_end $?

echo
if [ "$FAIL" -eq 0 ]; then
    if [ "$SKIP" -gt 0 ]; then
        echo "phase20: $PASS gates passed, $SKIP skipped"
    else
        echo "phase20: $PASS gates passed"
    fi
    exit 0
fi
echo "phase20: $PASS gates passed, $FAIL failed, $SKIP skipped"
exit 1
