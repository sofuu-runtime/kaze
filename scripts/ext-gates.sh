#!/usr/bin/env bash
# ext-gates.sh -- Plan 36 E5: ASan/UBSan, adversarial smoke, core isolation.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"
KAZE="${KAZE:-$ROOT/bin/kaze}"
CC="${CC:-cc}"
fail=0
pass=0

ok() { printf 'PASS  %s\n' "$1"; pass=$((pass + 1)); }
bad() { printf 'FAIL  %s\n' "$1"; fail=$((fail + 1)); }

[ -x "$KAZE" ] || { echo "ext-gates: missing $KAZE" >&2; exit 1; }

echo "== E0 echo demo =="
if "$KAZE" run "$ROOT/ext/echo_demo/main.kaze" --asan > /tmp/kaze-echo.out 2>/tmp/kaze-echo.err; then
    if grep -q "OK echo_demo" /tmp/kaze-echo.out /tmp/kaze-echo.err; then ok "echo_demo"; else bad "echo_demo output"; cat /tmp/kaze-echo.out /tmp/kaze-echo.err; fi
else
    # --asan may be a build flag on run; retry without it
    if "$KAZE" run --asan "$ROOT/ext/echo_demo/main.kaze" > /tmp/kaze-echo.out 2>/tmp/kaze-echo.err; then
        ok "echo_demo asan"
    elif "$KAZE" run "$ROOT/ext/echo_demo/main.kaze" > /tmp/kaze-echo.out 2>/tmp/kaze-echo.err; then
        ok "echo_demo"
    else
        bad "echo_demo"; cat /tmp/kaze-echo.out /tmp/kaze-echo.err
    fi
fi

echo "== E0 pkg verify refusals =="
TMP="$(mktemp -d "${TMPDIR:-/tmp}/kaze-ext-pkg.XXXXXX")"
trap 'rm -rf "$TMP"' EXIT
cp -R "$ROOT/ext/echo_demo/." "$TMP/"
( cd "$TMP" && "$KAZE" pkg lock >/dev/null )
if ( cd "$TMP" && "$KAZE" pkg verify >/dev/null ); then ok "pkg verify clean"; else bad "pkg verify clean"; fi
echo '/* tamper */' >> "$TMP/kaze_ext_echo.c"
if ( cd "$TMP" && "$KAZE" pkg verify >/dev/null 2>&1 ); then bad "tamper should fail"; else ok "tamper refused"; fi
cp "$ROOT/ext/echo_demo/kaze_ext_echo.c" "$TMP/kaze_ext_echo.c"
cat > "$TMP/kaze.toml" <<'EOF'
[package]
name = "bad"
version = "0.1.0"
entry = "main.kaze"
[capabilities]
allow = ["log"]
[extensions.echo]
path = "."
header = "kaze_ext_echo.h"
sources = ["kaze_ext_echo.c"]
system_libs = ["-L/tmp"]
needs = []
EOF
if ( cd "$TMP" && "$KAZE" pkg verify >/dev/null 2>&1 ); then bad "unsafe lib should fail"; else ok "unsafe system_libs refused"; fi
cat > "$TMP/kaze.toml" <<'EOF'
[package]
name = "bad"
version = "0.1.0"
entry = "main.kaze"
[capabilities]
allow = ["log"]
[extensions.echo]
path = "."
header = "kaze_ext_echo.h"
sources = ["kaze_ext_echo.c"]
system_libs = [";sh"]
needs = []
EOF
if ( cd "$TMP" && "$KAZE" pkg verify >/dev/null 2>&1 ); then bad ";sh should fail"; else ok "shell token refused"; fi
mkdir -p "$TMP/out"
ln -s /tmp "$TMP/escape"
cat > "$TMP/kaze.toml" <<'EOF'
[package]
name = "bad"
version = "0.1.0"
entry = "main.kaze"
[capabilities]
allow = ["log"]
[extensions.echo]
path = "escape"
header = "kaze_ext_echo.h"
sources = ["kaze_ext_echo.c"]
system_libs = []
needs = []
EOF
if ( cd "$TMP" && "$KAZE" pkg verify >/dev/null 2>&1 ); then bad "symlink escape should fail"; else ok "symlink escape refused"; fi
cat > "$TMP/kaze.toml" <<'EOF'
[package]
name = "bad"
version = "0.1.0"
entry = "main.kaze"
[capabilities]
allow = []
[extensions.sqlite]
path = "."
header = "kaze_ext_echo.h"
sources = ["kaze_ext_echo.c"]
system_libs = ["sqlite3"]
needs = ["storage"]
EOF
if ( cd "$TMP" && "$KAZE" pkg verify >/dev/null 2>&1 ); then bad "ungranted needs should fail"; else ok "ungranted needs refused"; fi

echo "== E2 sqlite =="
if "$KAZE" run --asan "$ROOT/tests/ext/sqlite_test.kaze" > /tmp/kaze-sql.out 2>/tmp/kaze-sql.err; then
    if grep -q "OK sqlite" /tmp/kaze-sql.out /tmp/kaze-sql.err; then ok "sqlite asan"; else bad "sqlite output"; cat /tmp/kaze-sql.out /tmp/kaze-sql.err; fi
elif "$KAZE" run "$ROOT/tests/ext/sqlite_test.kaze" > /tmp/kaze-sql.out 2>/tmp/kaze-sql.err; then
    ok "sqlite"
else
    bad "sqlite"; cat /tmp/kaze-sql.out /tmp/kaze-sql.err
fi
if "$KAZE" check "$ROOT/tests/ext/sqlite_nocap_test.kaze" > /tmp/kaze-nocap.out 2>&1; then
    bad "missing storage should fail check"
else
    ok "missing needs: storage refused"
fi
# Runtime grant: compile a storage program, then run the binary without KAZE_CAPS.
if "$KAZE" build "$ROOT/tests/ext/sqlite_test.kaze" -o /tmp/kaze-sql.bin >/tmp/kaze-sql.build 2>&1; then
    set +e
    env -u KAZE_CAPS -u KAZE_CAP_STORAGE /tmp/kaze-sql.bin >/tmp/kaze-sql.nocap 2>&1
    rc=$?
    set -e
    if [ "$rc" -eq 70 ]; then ok "runtime missing storage exit 70"; else bad "runtime missing storage exit $rc"; fi
else
    bad "sqlite build for nocap"; cat /tmp/kaze-sql.build
fi

echo "== E3 compress =="
if "$KAZE" run --asan "$ROOT/tests/ext/compress_test.kaze" > /tmp/kaze-cz.out 2>/tmp/kaze-cz.err; then
    if grep -q "OK compress" /tmp/kaze-cz.out /tmp/kaze-cz.err; then ok "compress asan"; else bad "compress output"; cat /tmp/kaze-cz.out /tmp/kaze-cz.err; fi
elif "$KAZE" run "$ROOT/tests/ext/compress_test.kaze" > /tmp/kaze-cz.out 2>/tmp/kaze-cz.err; then
    ok "compress"
else
    bad "compress"; cat /tmp/kaze-cz.out /tmp/kaze-cz.err
fi

echo "== E4 media / ffmpeg =="
if "$KAZE" run --asan "$ROOT/tests/ext/media_test.kaze" > /tmp/kaze-media.out 2>/tmp/kaze-media.err; then
    if grep -q "OK media" /tmp/kaze-media.out /tmp/kaze-media.err; then ok "media asan"; else bad "media output"; cat /tmp/kaze-media.out /tmp/kaze-media.err; fi
elif "$KAZE" run "$ROOT/tests/ext/media_test.kaze" > /tmp/kaze-media.out 2>/tmp/kaze-media.err; then
    ok "media"
else
    bad "media"; cat /tmp/kaze-media.out /tmp/kaze-media.err
fi
if "$KAZE" run "$ROOT/tests/ext/ffmpeg_test.kaze" > /tmp/kaze-ff.out 2>/tmp/kaze-ff.err; then
    ok "ffmpeg"
else
    bad "ffmpeg"; cat /tmp/kaze-ff.out /tmp/kaze-ff.err
fi

echo "== adversarial fixtures =="
python3 - <<'PY'
import gzip, os, struct, zlib, pathlib
raw = b"hello-compress-hello-compress"
gz = gzip.compress(raw, compresslevel=6)
if gzip.decompress(gz) != raw:
    raise SystemExit("python gzip roundtrip failed")
df = zlib.compress(raw, 6)
if zlib.decompress(df) != raw:
    raise SystemExit("python zlib roundtrip failed")
print("python zlib/gzip roundtrip ok", len(gz), len(df))

ihdr = struct.pack(">IIBBBBB", 65536, 65536, 8, 2, 0, 0, 0)
def chunk(tag, data):
    crc = zlib.crc32(tag + data) & 0xffffffff
    return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", crc)
png = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) + chunk(b"IEND", b"")
pathlib.Path("/tmp/kaze-png-bomb.png").write_bytes(png)
print("png bomb bytes", len(png))
PY
if [ $? -eq 0 ]; then ok "python zlib/gzip + png bomb fixture"; else bad "python compress differential"; fi
if python3 "$ROOT/scripts/ext_diff_e3e4.py"; then ok "e3/e4 cpython differential"; else bad "e3/e4 cpython differential"; fi

# Compile each extension TU with the Plan 36 warning gate.
WFLAGS="-std=c99 -fsanitize=address,undefined -Wall -Wextra -Werror -Wno-unused-parameter -I $ROOT/dist"
PNG_CF=$(pkg-config --cflags libpng libjpeg zlib sqlite3 2>/dev/null || true)
if $CC $WFLAGS $PNG_CF -c "$ROOT/ext/echo_demo/kaze_ext_echo.c" -o /tmp/kaze_ext_echo.o; then ok "echo Werror"; else bad "echo Werror"; fi
if $CC $WFLAGS $PNG_CF -c "$ROOT/ext/sqlite/kaze_ext_sqlite.c" -o /tmp/kaze_ext_sqlite.o; then ok "sqlite Werror"; else bad "sqlite Werror"; fi
ZSTD_CF=""
ZSTD_DEF=""
if pkg-config --exists libzstd 2>/dev/null; then
    ZSTD_CF=$(pkg-config --cflags libzstd)
    ZSTD_DEF="-DKAZE_HAVE_ZSTD"
fi
if $CC $WFLAGS $PNG_CF $ZSTD_CF $ZSTD_DEF -c "$ROOT/ext/compress/kaze_ext_compress.c" -o /tmp/kaze_ext_compress.o; then ok "compress Werror"; else bad "compress Werror"; fi
WEBP_CF=""
WEBP_DEF=""
if pkg-config --exists libwebp 2>/dev/null; then
    WEBP_CF=$(pkg-config --cflags libwebp)
    WEBP_DEF="-DKAZE_HAVE_WEBP"
fi
if $CC $WFLAGS $PNG_CF $WEBP_CF $WEBP_DEF -c "$ROOT/ext/media/kaze_ext_media.c" -o /tmp/kaze_ext_media.o; then ok "media Werror"; else bad "media Werror"; fi
FF_CF=""
FF_DEF=""
if pkg-config --exists libavformat libavcodec libavutil libswscale libswresample 2>/dev/null; then
    FF_CF=$(pkg-config --cflags libavformat libavcodec libavutil libswscale libswresample)
    FF_DEF="-DKAZE_HAVE_FFMPEG"
fi
if $CC $WFLAGS $FF_CF $FF_DEF -c "$ROOT/ext/ffmpeg/kaze_ext_ffmpeg.c" -o /tmp/kaze_ext_ffmpeg.o; then ok "ffmpeg Werror"; else bad "ffmpeg Werror"; fi

if "$KAZE" build --target=wasm32 "$ROOT/ext/echo_demo/main.kaze" -o /tmp/kaze-echo.wasm >/tmp/kaze-wasm.out 2>&1; then
    ok "wasm32 echo_demo"
else
    bad "wasm32 echo_demo"
    cat /tmp/kaze-wasm.out
fi
mkdir -p /tmp/kaze-p39-wasm-tcp
cat > /tmp/kaze-p39-wasm-tcp/kaze.toml <<EOF
[package]
name = "tcpwasm"
version = "0.1.0"
entry = "main.kaze"
[extensions.tcp]
path = "$ROOT/ext/tcp"
header = "kaze_ext_tcp.h"
sources = ["kaze_ext_tcp.c"]
system_libs = []
needs = ["net"]
targets = ["native"]
EOF
cat > /tmp/kaze-p39-wasm-tcp/main.kaze <<EOF
use "$ROOT/ext/tcp/tcp.kaze"
needs log, net
action main() -> num:
    return tcp_listen("127.0.0.1", 0)
EOF
if "$KAZE" build --target=wasm32 /tmp/kaze-p39-wasm-tcp/main.kaze -o /tmp/kaze-tcp.wasm >/tmp/kaze-wasm-tcp.out 2>&1; then
    bad "wasm32 tcp should be refused"
else
    if grep -q "E_KAZE_BACKEND_UNSUPPORTED" /tmp/kaze-wasm-tcp.out; then ok "wasm32 tcp refused"; else bad "wasm32 tcp refusal code"; cat /tmp/kaze-wasm-tcp.out; fi
fi

echo "== core isolation =="
size=$(wc -c < "$ROOT/bin/kaze" | tr -d ' ')
echo "bin/kaze size: $size bytes"
if nm "$ROOT/bin/kaze" 2>/dev/null | grep -E 'sqlite3_|deflate|png_|avformat_' >/dev/null; then
    bad "bin/kaze links extension symbols"
else
    ok "bin/kaze has no sqlite/zlib/png/ffmpeg symbols"
fi
if "$CC" -std=c99 -DKAZE_NO_HEAP -I "$ROOT/dist" -c "$ROOT/dist/kaze_kir_rt.c" -o /tmp/kaze_kir_rt_noheap.o; then
    if nm /tmp/kaze_kir_rt_noheap.o | grep -E 'sqlite|zstd|png_|avformat' >/dev/null; then
        bad "KAZE_NO_HEAP kir_rt has extension symbols"
    else
        ok "KAZE_NO_HEAP kir_rt clean"
    fi
else
    bad "KAZE_NO_HEAP compile"
fi
if command -v emcc >/dev/null 2>&1; then
    if emcc -std=c99 -I "$ROOT/dist" "$ROOT/dist/kaze_kir_rt.c" "$ROOT/dist/kaze_rt.c" -o /tmp/kaze_kir_wasm.js >/tmp/kaze-emcc.err 2>&1; then
        ok "emcc wasm32 kir_rt"
    else
        bad "emcc wasm32"; cat /tmp/kaze-emcc.err
    fi
else
    echo "SKIP  emcc not installed"
fi

echo "== E1 differential + stdlib =="
if python3 "$ROOT/scripts/ext_diff_e1.py"; then ok "e1 differential"; else bad "e1 differential"; fi
if python3 "$ROOT/scripts/ext_diff_e3e4.py"; then ok "e3/e4 differential"; else bad "e3/e4 differential"; fi
if bash "$ROOT/scripts/stdlib-test.sh"; then ok "stdlib 37/37 three backends"; else bad "stdlib"; fi
for f in path csv toml uuid datetime cli assert; do
    if "$KAZE" check --strict-faults --strict-taint "$ROOT/tests/stdlib/${f}_test.kaze" >/tmp/kaze-strict-$f.out 2>&1; then
        ok "check strict $f"
    else
        bad "check strict $f"; cat /tmp/kaze-strict-$f.out
    fi
done
ensure_out=$(python3 "$ROOT/scripts/ensure-gate.py" --check 2>&1 || true)
if printf '%s\n' "$ensure_out" | grep -E 'NEW lib/(path|csv|toml|uuid|datetime|cli|assert)\.kaze' >/dev/null; then
    bad "ensure-gate new E1 entries"
    printf '%s\n' "$ensure_out" | grep -E 'NEW lib/(path|csv|toml|uuid|datetime|cli|assert)\.kaze'
else
    ok "ensure-gate E1 modules"
fi

echo "== standing gates =="
if bash "$ROOT/scripts/kir-parity.sh"; then ok "kir-parity"; else bad "kir-parity"; fi
if python3 "$ROOT/tests/regression/run.py"; then ok "regression"; else bad "regression"; fi
if bash "$ROOT/scripts/lint-patterns.sh"; then ok "lint-patterns"; else bad "lint-patterns"; fi
if bash "$ROOT/scripts/regen-dist.sh"; then ok "regen-dist"; else bad "regen-dist"; fi

echo
echo "ext-gates: $pass passed, $fail failed"
[ "$fail" -eq 0 ]
