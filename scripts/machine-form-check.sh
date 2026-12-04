#!/usr/bin/env bash
# machine-form-check.sh -- BE2-F-4/F-5/F-6: the machine reader and the human
# emitter must agree on what is machine syntax, must diagnose malformed machine
# text, and must refuse to emit a placeholder for a node they cannot lower.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BIN=${KAZE_BIN:-$ROOT/bin/kaze}
[ -x "$BIN" ] || { echo "machine-form-check: no binary at $BIN" >&2; exit 2; }

WORK=$(mktemp -d "${TMPDIR:-/tmp}/kaze-machine.XXXXXX")
trap 'rm -rf "$WORK"' EXIT

fail=0
ok() { printf 'PASS  %s\n' "$1"; }
bad() { printf 'FAIL  %s\n' "$1"; fail=1; }

"$BIN" to-machine "$ROOT/examples/hello.kaze" >"$WORK/hello.machine"
"$BIN" to-human "$WORK/hello.machine" >"$WORK/hello.human"

# --- BE2-F-4: a CRLF blank line and a machine ';' comment are still machine.
{
  printf '\r\n'
  cat "$WORK/hello.machine"
} >"$WORK/crlf.kaze"
{
  printf '; a machine comment\n'
  cat "$WORK/hello.machine"
} >"$WORK/comment.kaze"

for name in crlf comment; do
  if out=$("$BIN" fmt "$WORK/$name.kaze" 2>&1); then
    if printf '%s\n' "$out" | cmp -s - "$WORK/hello.human"; then
      ok "$name-prefixed machine source formats as human syntax"
    else
      bad "$name-prefixed machine source was not formatted as machine syntax"
      printf '%s\n' "$out" | sed 's/^/    /' | head -8
    fi
  else
    bad "fmt rejected $name-prefixed machine source"
    printf '%s\n' "$out" | sed 's/^/    /' | head -8
  fi
done

# --- BE2-F-5: malformed machine text is a diagnostic, never an empty program.
{
  sed -n '1,3p' "$WORK/hello.machine"
} >"$WORK/truncated.kaze"
{
  cat "$WORK/hello.machine"
  printf ')\n'
} >"$WORK/unbalanced.kaze"
printf 'this is not machine syntax\n' >"$WORK/not_machine.kaze"

for name in truncated unbalanced; do
  cp "$WORK/$name.kaze" "$WORK/$name.before"
  if out=$("$BIN" fmt -w "$WORK/$name.kaze" 2>&1); then
    bad "fmt accepted malformed $name input"
  else
    case $out in
      *E_KAZE_MACHINE_PARSE*) ;;
      *) bad "fmt diagnosed $name without E_KAZE_MACHINE_PARSE"; printf '%s\n' "$out" | sed 's/^/    /';;
    esac
    if cmp -s "$WORK/$name.kaze" "$WORK/$name.before"; then
      ok "fmt -w leaves malformed $name input untouched"
    else
      bad "fmt -w rewrote malformed $name input"
    fi
  fi
done

# `to-human` is the door that always expects machine syntax, so human text is
# a machine parse error there.
if out=$("$BIN" to-human "$WORK/not_machine.kaze" 2>&1); then
  bad "to-human accepted non-machine input"
else
  case $out in
    *E_KAZE_MACHINE_PARSE*) ok "to-human rejects non-machine input" ;;
    *) bad "to-human rejected non-machine input without E_KAZE_MACHINE_PARSE"; printf '%s\n' "$out" | sed 's/^/    /' ;;
  esac
fi

# --- BE2-F-6: an expression the reader cannot lower is refused, not replaced
# with a comment and `guard false` text that cannot round-trip.
cat >"$WORK/unsupported.kaze" <<'EOF'
(kaze 2
(action main ()
(return (unknown))))
EOF
if out=$("$BIN" to-human "$WORK/unsupported.kaze" 2>&1); then
  bad "to-human accepted an unlowerable expression"
else
  case $out in
    *E_KAZE_MACHINE_UNSUPPORTED*) ok "to-human reports E_KAZE_MACHINE_UNSUPPORTED" ;;
    *) bad "to-human did not report E_KAZE_MACHINE_UNSUPPORTED"; printf '%s\n' "$out" | sed 's/^/    /' ;;
  esac
  case $out in
    *"guard false"*) bad "to-human still emitted placeholder text" ;;
  esac
fi

exit "$fail"
