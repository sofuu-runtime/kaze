#!/usr/bin/env bash
# module-comment-check.sh -- a module diagnostic must not escape its C comment
# (DRV-F-5).
#
# mz_error_c writes each diagnostic as `/* ... */`. A `use` spec is user text,
# so a spec containing `*/` used to close the comment and turn the rest of the
# diagnostic into C. The gate compiles a probe whose import path carries an
# injection payload and requires every generated comment to keep both
# delimiters, with no raw `*/` before the end of the line.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BIN=${KAZE_BIN:-$ROOT/bin/kaze}
[ -x "$BIN" ] || { echo "module-comment-check: no binary at $BIN" >&2; exit 2; }

tmp=$(mktemp -d "${TMPDIR:-/tmp}/kaze-comment.XXXXXX")
trap 'rm -rf "$tmp"' EXIT
cat > "$tmp/inject.kaze" <<'K'
use "missing*/int kaze_comment_escape = 1;/*.kaze"
action main() -> num:
    return 0
K

# emit-c-unit returns the #error translation unit even on a diagnostic; the
# plain emit-c door intentionally writes nothing when the exit status is 1.
out=$("$BIN" emit-c-unit "$tmp/inject.kaze" deadbeef 2>&1) && rc=0 || rc=$?
if [ "$rc" -eq 0 ]; then
    echo "module-comment-check: emit-c-unit accepted a program with a missing import" >&2
    exit 1
fi
if ! printf '%s' "$out" | grep -q 'Kaze module diagnostics'; then
    echo "module-comment-check: no diagnostic translation unit was produced" >&2
    printf '%s\n' "$out" | head -3 | sed 's/^/    /' >&2
    exit 1
fi
if printf '%s' "$out" | grep -q '\*/int kaze_comment_escape'; then
    echo "module-comment-check: the payload closed the diagnostic comment" >&2
    exit 1
fi
if ! printf '%s' "$out" | grep -q 'missing\* /int kaze_comment_escape = 1;/ \*.kaze'; then
    echo "module-comment-check: the payload was not escaped as documented" >&2
    printf '%s\n' "$out" | head -3 | sed 's/^/    /' >&2
    exit 1
fi
# Each diagnostic line must have exactly one closing delimiter, at its end.
if printf '%s\n' "$out" | grep -E '^/\* ' | grep -vqE ' \*/$'; then
    echo "module-comment-check: a diagnostic line does not end at its own delimiter" >&2
    exit 1
fi
echo "module-comment-check: comment delimiters in a module diagnostic are escaped"
