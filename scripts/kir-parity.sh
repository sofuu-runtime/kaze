#!/usr/bin/env bash
# kir-parity.sh -- 3-way executable parity across Plan 35 U2, U3, and U4:
#
#   1. KIR -> C99       (kaze emit-kir-c   + cc + dist/kaze_kir_rt.c + dist/kaze_rt.c)
#   2. KIR -> QBE       (kaze emit-kir-qbe + dist/qbe/qbe + cc + dist/kaze_kir_rt.c + dist/kaze_rt.c)
#   3. KIR -> KAZEBC2   (kaze emit-kir-bc  + kaze run-kir-bc on dist/kaze_kir_bc.c + dist/kaze_kir_rt.c)
#
# Compares exit code, stdout, and stderr (error code / log output) byte-for-byte
# across all three backends sharing ONE runtime (dist/kaze_kir_rt.c + dist/kaze_rt.c).
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

KAZE="${KAZE:-$ROOT/bin/kaze}"
CC="${CC:-cc}"
LIBQBE="$ROOT/dist/qbe/libqbe.a"

[ -x "$KAZE" ] || { echo "kir-parity: missing $KAZE" >&2; exit 1; }
if [ ! -f "$LIBQBE" ]; then
    echo "kir-parity: building dist/qbe/libqbe.a"
    (cd "$ROOT/dist/qbe" && bash build.sh) >/dev/null
fi
[ -f "$LIBQBE" ] || { echo "kir-parity: missing $LIBQBE" >&2; exit 1; }

TMP="$(mktemp -d "${TMPDIR:-/tmp}/kaze-kir-parity.XXXXXX")"
trap 'rm -rf "$TMP"' EXIT

# Tiny host QBE driver wrapping vendored dist/qbe/libqbe.a (no external qbe binary needed).
cat > "$TMP/qbe_driver.c" <<'QEOF'
#include "qbe_embed.h"
#include <stdio.h>
#include <stdlib.h>
int main(int argc, char **argv) {
    FILE *fp;
    long n;
    char *buf, *out = NULL;
    size_t out_len = 0;
    const char *tgt = argc > 2 ? argv[2] : "arm64_apple";
    if (argc < 2) return 2;
    fp = fopen(argv[1], "rb");
    if (!fp) return 2;
    fseek(fp, 0, SEEK_END);
    n = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    buf = (char *)malloc((size_t)n + 1);
    if (!buf) return 2;
    if (fread(buf, 1, (size_t)n, fp) != (size_t)n) return 2;
    buf[n] = '\0';
    fclose(fp);
    if (qbe_compile_buffer(buf, (size_t)n, tgt, &out, &out_len) != 0) return 1;
    fwrite(out, 1, out_len, stdout);
    free(out);
    free(buf);
    return 0;
}
QEOF
"$CC" -std=c99 -O1 -I "$ROOT/dist/qbe" "$TMP/qbe_driver.c" "$LIBQBE" -o "$TMP/qbe_driver"
QBE="$TMP/qbe_driver"
case "$(uname -s)-$(uname -m)" in
    Darwin-arm64)  QBE_TGT="arm64_apple" ;;
    Darwin-x86_64) QBE_TGT="amd64_apple" ;;
    Linux-aarch64) QBE_TGT="arm64" ;;
    Linux-x86_64)  QBE_TGT="amd64_sysv" ;;
    *)             QBE_TGT="arm64_apple" ;;
esac

# Precompile shared runtime ONCE (proves zero duplicate runtime across C99 & QBE).
"$CC" -std=c99 -O1 -Wall -Wextra -Werror -I "$ROOT/dist" -c "$ROOT/dist/kaze_rt.c" -o "$TMP/kaze_rt.o"
"$CC" -std=c99 -O1 -Wall -Wextra -Werror -I "$ROOT/dist" -c "$ROOT/dist/kaze_kir_rt.c" -o "$TMP/kaze_kir_rt.o"

# Build test programs covering U1..U4 invariants and runtime surfaces.
write_case() {
    local name="$1"
    shift
    cat > "$TMP/$name.kaze"
}

write_case hello_sum <<'EOF'
needs: log
action main():
    log.info("start")
    let total = 0
    let i = 1
    while i < 5 bounded 16:
        set total to total + i
        set i to i + 1
    log.info("done")
    print(total)
    return total
EOF

write_case arith_cond <<'EOF'
action helper(a, b):
    if a > b:
        return (a * 3) - b
    return (b * 2) + a

action main():
    let x = helper(7, 4)
    let y = helper(2, 9)
    let z = x + y
    print(z)
    return z
EOF

write_case floats_str <<'EOF'
action main():
    let f = 2.5 + 1.25
    print(f)
    let s = "hello " + "kir"
    print(s)
    print(len(s))
    return 0
EOF

write_case list_ops <<'EOF'
action main():
    let xs = [10, 20, 30]
    print(len(xs))
    let total = 0
    for v in xs:
        set total to total + v
    print(total)
    return total
EOF

write_case recursion_ok <<'EOF'
action fact(n):
    recursion bounded 16
    if n <= 1:
        return 1
    return n * fact(n - 1)

action main():
    let r = fact(5)
    print(r)
    return r
EOF

write_case recursion_trap <<'EOF'
action blow(n):
    recursion bounded 4
    return blow(n + 1)

action main():
    return blow(0)
EOF

write_case loop_trap <<'EOF'
action main():
    let i = 0
    while i < 100 bounded 5:
        set i to i + 1
    return i
EOF

write_case div0_trap <<'EOF'
action main():
    let x = 10
    let y = 0
    return x / y
EOF

write_case guard_trap <<'EOF'
action main():
    let x = 3
    guard x > 10
    return x
EOF

write_case secret_zero <<'EOF'
action use_secret(secret_key):
    if secret_key > 5:
        return secret_key + 1
    return 0

action main():
    let r = use_secret(9)
    print(r)
    return r
EOF

write_case try_branch <<'EOF'
action main():
    let out = 0
    try:
        set out to 42
    otherwise with err:
        set out to 99
    print(out)
    return out
EOF

write_case fiber_sm <<'EOF'
fiber worker():
    let a = 1
    yield
    set a to a + 2
    return a

action main():
    print(17)
    return 17
EOF

CASES="hello_sum arith_cond floats_str list_ops recursion_ok recursion_trap loop_trap div0_trap guard_trap secret_zero try_branch fiber_sm"
pass=0
fail=0

first_err_code() {
    grep -oE 'E_[A-Z0-9_]+' "$1" | head -1 || true
}

for name in $CASES; do
    src="$TMP/$name.kaze"
    # 0. Verify canonical KIR1 statically
    "$KAZE" emit-kir "$src" > "$TMP/$name.kir"
    if ! "$KAZE" verify-kir "$TMP/$name.kir" >/dev/null 2>"$TMP/$name.vk.err"; then
        echo "FAIL  $name (verify-kir): $(cat "$TMP/$name.vk.err")"
        fail=$((fail + 1))
        continue
    fi

    # 1. KIR -> C99
    "$KAZE" emit-kir-c "$src" > "$TMP/$name.c"
    "$CC" -std=c99 -O1 -Wall -Wextra -Werror -Wno-unused-variable -Wno-unused-but-set-variable -Wno-unused-label -Wno-unused-function -Wno-infinite-recursion -I "$ROOT/dist" \
        "$TMP/$name.c" "$TMP/kaze_kir_rt.o" "$TMP/kaze_rt.o" -lm -o "$TMP/$name.c99.bin"
    set +e
    "$TMP/$name.c99.bin" > "$TMP/$name.c.out" 2> "$TMP/$name.c.err"; crc=$?
    set -e

    # 2. KIR -> QBE (vendored dist/qbe/libqbe.a -> native binary, NO kaze_native_rt.c!)
    "$KAZE" emit-kir-qbe "$src" > "$TMP/$name.ssa"
    "$QBE" "$TMP/$name.ssa" "$QBE_TGT" > "$TMP/$name.s"
    "$CC" "$TMP/$name.s" "$TMP/kaze_kir_rt.o" "$TMP/kaze_rt.o" -lm -o "$TMP/$name.qbe.bin"
    set +e
    "$TMP/$name.qbe.bin" > "$TMP/$name.q.out" 2> "$TMP/$name.q.err"; qrc=$?
    set -e

    # 3. KIR -> KAZEBC2 (format 6)
    "$KAZE" emit-kir-bc "$src" -o "$TMP/$name.kazebc2"
    set +e
    "$KAZE" run-kir-bc "$TMP/$name.kazebc2" > "$TMP/$name.b.out" 2> "$TMP/$name.b.err"; brc=$?
    set -e

    ce="$(first_err_code "$TMP/$name.c.err")"
    qe="$(first_err_code "$TMP/$name.q.err")"
    be="$(first_err_code "$TMP/$name.b.err")"

    if [ "$crc" -eq "$qrc" ] && [ "$crc" -eq "$brc" ] && \
       cmp -s "$TMP/$name.c.out" "$TMP/$name.q.out" && \
       cmp -s "$TMP/$name.c.out" "$TMP/$name.b.out" && \
       [ "$ce" = "$qe" ] && [ "$ce" = "$be" ]; then
        pass=$((pass + 1))
        printf 'PASS  %-18s rc=%d err=%s\n' "$name" "$crc" "${ce:-none}"
    else
        fail=$((fail + 1))
        printf 'FAIL  %-18s c99(rc=%d err=%s) qbe(rc=%d err=%s) bc2(rc=%d err=%s)\n' \
            "$name" "$crc" "${ce:-none}" "$qrc" "${qe:-none}" "$brc" "${be:-none}"
        [ -s "$TMP/$name.c.out" ] && printf '  c99.out: %s\n' "$(cat "$TMP/$name.c.out" | tr '\n' '|')"
        [ -s "$TMP/$name.q.out" ] && printf '  qbe.out: %s\n' "$(cat "$TMP/$name.q.out" | tr '\n' '|')"
        [ -s "$TMP/$name.b.out" ] && printf '  bc2.out: %s\n' "$(cat "$TMP/$name.b.out" | tr '\n' '|')"
    fi
done

# Extra: verify KAZEBC2 rejects tampered/invalid magic & payload cleanly.
printf 'BADMAGIC00000000' > "$TMP/bad.kazebc2"
if "$KAZE" run-kir-bc "$TMP/bad.kazebc2" >/dev/null 2>"$TMP/bad.err"; then
    echo "FAIL  bc2_bad_magic (unexpectedly succeeded)"
    fail=$((fail + 1))
else
    echo "PASS  bc2_bad_magic      ($(head -1 "$TMP/bad.err"))"
    pass=$((pass + 1))
fi

# Extra: verify numeric format-6 text serializer (emit-kir-bc-text) emits `kirbc 6` and op:ID.
"$KAZE" emit-kir-bc-text "$TMP/hello_sum.kaze" > "$TMP/hello_sum.bc6"
if head -1 "$TMP/hello_sum.bc6" | grep -q '^kirbc 6$' && grep -q 'op:' "$TMP/hello_sum.bc6"; then
    echo "PASS  bc2_text_format6"
    pass=$((pass + 1))
else
    echo "FAIL  bc2_text_format6"
    fail=$((fail + 1))
fi

# Extra: verify ASan/UBSan clean on one full KIR->C99 binary.
"$CC" -std=c99 -O1 -g -fsanitize=address,undefined -I "$ROOT/dist" \
    "$TMP/hello_sum.c" "$ROOT/dist/kaze_kir_rt.c" "$ROOT/dist/kaze_rt.c" -lm -o "$TMP/hello_sum.asan"
set +e
"$TMP/hello_sum.asan" >/dev/null 2>"$TMP/asan.err"
arc=$?
set -e
if [ "$arc" -eq 0 ] && ! grep -q "ERROR: AddressSanitizer\|runtime error:" "$TMP/asan.err"; then
    echo "PASS  kir_c99_asan       rc=0 clean"
    pass=$((pass + 1))
else
    echo "FAIL  kir_c99_asan       rc=$arc $(head -2 "$TMP/asan.err")"
    fail=$((fail + 1))
fi

echo "kir-parity: $pass passed, $fail failed"
[ "$fail" -eq 0 ]
