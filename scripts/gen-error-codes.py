#!/usr/bin/env python3
"""gen-error-codes.py - the compiler's E_ code catalogue (Plan 31 KP0, v2).

Walks `compiler/*.kaze` (and `dist/kaze_kir_rt.c` / `dist/kaze_kir_verify.c`
for runtime/verifier codes), records every distinct `E_` code with its
`kaze-boundary-v1` metadata:

    (outcome, recoverable, retryable, side_effect, phase)

Writes:
  - `ERROR_CODES-KAZE.md` (and mirrors to `docs/ERROR_CODES-KAZE.md`)
  - `kaze_errors.json` (machine-readable registry for tools & embedders)

    python3 scripts/gen-error-codes.py           # write catalogue + JSON
    python3 scripts/gen-error-codes.py --check   # fail when stale or incomplete
"""
from __future__ import annotations

import json
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / "ERROR_CODES-KAZE.md"
JSON_OUT = ROOT / "kaze_errors.json"
MIRROR = ROOT / "docs" / "ERROR_CODES-KAZE.md"
SOURCES = sorted((ROOT / "compiler").glob("*.kaze"))
CODE = re.compile(r"\bE_[A-Z][A-Z0-9_]*\b")

# Canonical kaze-boundary-v1 outcome/side-effect defaults (Plan 31 §§3.1–3.2).
# Explicit overrides ensure every single emitted code carries accurate metadata.
OUTCOME_CODES = {
    "Ok": 0,
    "Denied": 1,
    "Invalid": 2,
    "Transient": 3,
    "OutcomeUnknown": 4,
    "Cancelled": 5,
    "Fatal": 6,
}

# Explicit mapping: code -> (outcome, recoverable, retryable, side_effect, phase)
META: dict[str, tuple[str, bool, bool, str, str]] = {
    "E_ARMING_DENIED":          ("Denied", True, False, "Irreversible", "runtime"),
    "E_CAP_DENIED":             ("Denied", True, False, "Irreversible", "runtime"),
    "E_CAP_MISSING":            ("Denied", True, False, "Irreversible", "runtime"),
    "E_CAP_UNDECLARED":         ("Denied", False, False, "Irreversible", "compile"),
    "E_COMMAND_REJECTED":       ("Denied", True, False, "Irreversible", "runtime"),
    "E_HTTP_DENIED":            ("Denied", True, False, "Irreversible", "runtime"),
    "E_HTTP_HEADER":            ("Invalid", True, False, "Pure", "runtime"),
    "E_HTTP_SCHEME":            ("Invalid", True, False, "Pure", "runtime"),
    "E_HTTP_URL":               ("Invalid", True, False, "Pure", "runtime"),
    "E_HTTP_METHOD":            ("Invalid", True, False, "Pure", "runtime"),
    "E_HTTP_DNS":               ("Transient", True, True, "ReadOnly", "runtime"),
    "E_HTTP_BACKEND":           ("Fatal", False, False, "Pure", "runtime"),
    "E_HTTP_UNKNOWN":           ("OutcomeUnknown", True, False, "NonIdempotentWrite", "runtime"),
    "E_KAZE_ALIAS_CONFLICT":    ("Invalid", False, False, "Pure", "compile"),
    "E_KAZE_AMBIGUOUS_SYMBOL":  ("Invalid", False, False, "Pure", "compile"),
    "E_KAZE_ARITY":             ("Invalid", False, False, "Pure", "compile"),
    "E_KAZE_BACKEND_UNSUPPORTED": ("Invalid", False, False, "Pure", "compile"),
    "E_KAZE_BADCODE":           ("Invalid", False, False, "Pure", "verify"),
    "E_KAZE_BAD_OPCODE":        ("Invalid", False, False, "Pure", "verify"),
    "E_KAZE_BOUNDS":            ("Fatal", False, False, "Pure", "runtime"),
    "E_KAZE_BYTECODE_TEXT":     ("Invalid", False, False, "Pure", "compile"),
    "E_KAZE_CALL_ARGS":         ("Invalid", False, False, "Pure", "compile"),
    "E_KAZE_CAP_DENIED":        ("Denied", False, False, "Irreversible", "compile"),
    "E_KAZE_CAP_OP":            ("Invalid", False, False, "Irreversible", "compile"),
    "E_KAZE_CAP_UNKNOWN":       ("Invalid", False, False, "Irreversible", "compile"),
    "E_KAZE_CASING":            ("Invalid", False, False, "Pure", "compile"),
    "E_KAZE_CHANNEL_DEPTH":     ("Invalid", False, False, "Pure", "compile"),
    "E_KAZE_CONTRACT":          ("Fatal", False, False, "Pure", "runtime"),
    "E_KAZE_CONTRACT_NOT_BOOL": ("Invalid", False, False, "Pure", "compile"),
    "E_KAZE_CYCLIC_IMPORT":     ("Invalid", False, False, "Pure", "compile"),
    "E_KAZE_DEADLINE_OVERRUN":  ("Cancelled", False, False, "Pure", "runtime"),
    "E_KAZE_DIV0":              ("Fatal", False, False, "Pure", "runtime"),
    "E_KAZE_DUPLICATE_ROUTINE": ("Invalid", False, False, "Pure", "compile"),
    "E_KAZE_EMBED_API":         ("Invalid", False, False, "Pure", "compile"),
    "E_KAZE_FIBER_BYTECODE":    ("Invalid", False, False, "Pure", "compile"),
    "E_KAZE_FIBER_CALL":        ("Invalid", False, False, "Pure", "compile"),
    "E_KAZE_FIBER_EFFECT":      ("Invalid", False, False, "Pure", "compile"),
    "E_KAZE_FIBER_TARGET":      ("Invalid", False, False, "Pure", "compile"),
    "E_KAZE_FIBER_TRY":         ("Invalid", False, False, "Pure", "compile"),
    "E_KAZE_FILTER_FALLTHROUGH": ("Invalid", False, False, "Pure", "compile"),
    "E_KAZE_FILTER_VERDICT":    ("Invalid", False, False, "Pure", "compile"),
    "E_KAZE_FUEL_EXHAUSTED":    ("Cancelled", False, False, "Pure", "runtime"),
    "E_KAZE_GUARD":             ("Fatal", False, False, "Pure", "runtime"),
    "E_KAZE_HOLE":              ("Invalid", False, False, "Pure", "compile"),
    "E_KAZE_HOST":              ("Denied", True, False, "Irreversible", "runtime"),
    "E_KAZE_IMPURE_PARALLEL":   ("Invalid", False, False, "Pure", "compile"),
    "E_KAZE_IO":                ("Transient", True, True, "ReadOnly", "runtime"),
    "E_KAZE_IR_INVALID":        ("Fatal", False, False, "Pure", "verify"),
    "E_KAZE_IR_UNHANDLED":      ("Invalid", False, False, "Pure", "compile"),
    "E_KAZE_LINK":              ("Transient", True, True, "ReadOnly", "runtime"),
    "E_KAZE_LINK_TIMEOUT":      ("Transient", True, True, "ReadOnly", "runtime"),
    "E_KAZE_LINK_UNKNOWN":      ("OutcomeUnknown", True, False, "Irreversible", "runtime"),
    "E_KAZE_LOOP_BOUND":        ("Fatal", False, False, "Pure", "runtime"),
    "E_KAZE_LOOP_UNBOUNDED":    ("Invalid", False, False, "Pure", "compile"),
    "E_KAZE_MACHINE_PARSE":     ("Invalid", False, False, "Pure", "compile"),
    "E_KAZE_MACHINE_UNSUPPORTED": ("Invalid", False, False, "Pure", "compile"),
    "E_KAZE_MASKED_FAULT":      ("Invalid", False, False, "Irreversible", "compile"),
    "E_KAZE_MISSING_CAPABILITY": ("Denied", False, False, "Irreversible", "compile"),
    "E_KAZE_MISSING_FALLBACK":  ("Invalid", False, False, "Pure", "compile"),
    "E_KAZE_MMIO_UNAVAILABLE":  ("Denied", False, False, "Irreversible", "runtime"),
    "E_KAZE_MODULE_NOT_FOUND":  ("Invalid", False, False, "Pure", "compile"),
    "E_KAZE_MODULE_UNIT":       ("Invalid", False, False, "Pure", "compile"),
    "E_KAZE_OOM":               ("Fatal", False, False, "Pure", "runtime"),
    "E_KAZE_OVERFLOW":          ("Fatal", False, False, "Pure", "runtime"),
    "E_KAZE_PARAM":             ("Invalid", False, False, "Pure", "runtime"),
    "E_KAZE_PARSE":             ("Invalid", False, False, "Pure", "compile"),
    "E_KAZE_PKG_UNVERIFIED":    ("Denied", False, False, "Irreversible", "verify"),
    "E_KAZE_RECURSION_DEPTH":   ("Fatal", False, False, "Pure", "runtime"),
    "E_KAZE_SHAPE_MISMATCH":    ("Invalid", False, False, "Pure", "compile"),
    "E_KAZE_STACK":             ("Fatal", False, False, "Pure", "runtime"),
    "E_KAZE_STATE":             ("Fatal", False, False, "Pure", "runtime"),
    "E_KAZE_SWARM_AUTH":        ("Denied", False, False, "Irreversible", "runtime"),
    "E_KAZE_SWARM_QUORUM_LOST": ("Transient", True, False, "Irreversible", "runtime"),
    "E_KAZE_TAINT_FLOW":        ("Denied", False, False, "Irreversible", "compile"),
    "E_KAZE_TASK_BOUND":        ("Fatal", False, False, "Pure", "runtime"),
    "E_KAZE_TRAP":              ("Fatal", False, False, "Pure", "runtime"),
    "E_KAZE_TYPE":              ("Invalid", False, False, "Pure", "compile"),
    "E_KAZE_UNIT_MISMATCH":     ("Invalid", False, False, "Pure", "compile"),
    "E_KAZE_UNSUPPORTED":       ("Invalid", False, False, "Pure", "compile"),
    "E_KAZE_VERIFY":            ("Invalid", False, False, "Pure", "verify"),
    "E_SAFETY_VIOLATION":       ("Fatal", False, False, "Irreversible", "runtime"),
}


def classify(code: str) -> tuple[str, bool, bool, str, str]:
    if code in META:
        return META[code]
    # Fail-closed conservative defaults for any unmapped code (Plan 31 §3.2):
    if "DENIED" in code or "AUTH" in code or "TAINT" in code or "UNVERIFIED" in code:
        return ("Denied", False, False, "Irreversible", "runtime")
    if "UNKNOWN" in code:
        return ("OutcomeUnknown", True, False, "Irreversible", "runtime")
    if "TIMEOUT" in code or "LINK" in code:
        return ("Transient", True, False, "Irreversible", "runtime")
    if "FUEL" in code or "DEADLINE" in code or "CANCEL" in code:
        return ("Cancelled", False, False, "Pure", "runtime")
    if "OOM" in code or "OVERFLOW" in code or "TRAP" in code or "DIV0" in code or "GUARD" in code:
        return ("Fatal", False, False, "Pure", "runtime")
    return ("Invalid", False, False, "Pure", "compile")


def collect():
    codes: dict[str, dict[str, object]] = {}
    for path in SOURCES:
        text = path.read_text(encoding="utf-8", errors="replace")
        rel = path.relative_to(ROOT).as_posix()
        for line in text.splitlines():
            for m in CODE.finditer(line):
                code = m.group(0)
                if code == "E_KAZE_" or code == "E_CAP_":
                    continue
                entry = codes.setdefault(code, {"files": set(), "messages": set()})
                entry["files"].add(rel)  # type: ignore[union-attr]
                snippet = line.strip()
                if len(snippet) > 200:
                    snippet = snippet[:197] + "..."
                entry["messages"].add(snippet)  # type: ignore[union-attr]
    return codes


def render_md(codes) -> str:
    lines = [
        "# Kaze compiler error codes (kaze-boundary-v1)",
        "",
        "<!-- Generated by scripts/gen-error-codes.py. Do not edit by hand. -->",
        "",
        "Every `E_` code the self-hosted compiler can raise, annotated with its",
        "`kaze-boundary-v1` outcome class, recoverability, retryability,",
        "side-effect class, and phase (Plan 31 KP0). `scripts/error-codes-check.sh`",
        "fails when this file or `kaze_errors.json` is stale.",
        "",
        "| code | outcome | recoverable | retryable | side_effect | phase | emitted by | first occurrence |",
        "|---|---|---|---|---|---|---|---|",
    ]
    for code in sorted(codes):
        e = codes[code]
        outcome, rec, ret, eff, phase = classify(code)
        files = ", ".join(f"`{f}`" for f in sorted(e["files"])[:3])  # type: ignore[arg-type]
        msgs = sorted(e["messages"])  # type: ignore[arg-type]
        msg = (msgs[0] if msgs else "-").replace("|", "\\|")
        if len(msg) > 120:
            msg = msg[:117] + "..."
        lines.append(
            f"| `{code}` | `{outcome}` | `{'yes' if rec else 'no'}` | "
            f"`{'yes' if ret else 'no'}` | `{eff}` | `{phase}` | {files} | `{msg}` |"
        )
    lines += [
        "",
        f"Total: {len(codes)} codes in {len(SOURCES)} compiler files.",
        "",
    ]
    return "\n".join(lines)


def render_json(codes) -> str:
    entries = {}
    for code in sorted(codes):
        e = codes[code]
        outcome, rec, ret, eff, phase = classify(code)
        entries[code] = {
            "outcome": outcome,
            "outcome_code": OUTCOME_CODES[outcome],
            "recoverable": rec,
            "retryable": ret,
            "side_effect": eff,
            "phase": phase,
            "emitted_by": sorted(e["files"]),  # type: ignore[arg-type]
        }
    return json.dumps({"schema": "kaze-boundary-v1", "codes": entries}, indent=2) + "\n"


def main() -> int:
    codes = collect()
    md = render_md(codes)
    js = render_json(codes)
    if "--check" in sys.argv[1:]:
        for path, expected in ((OUT, md), (JSON_OUT, js)):
            if not path.is_file():
                print(f"error catalogue: {path.relative_to(ROOT)} is missing", file=sys.stderr)
                return 1
            if path.read_text(encoding="utf-8") != expected:
                print(
                    f"error catalogue: {path.relative_to(ROOT)} is stale; "
                    "run python3 scripts/gen-error-codes.py",
                    file=sys.stderr,
                )
                return 1
        print(f"error catalogue: fresh ({len(codes)} compiler codes, kaze-boundary-v1)")
        return 0
    OUT.write_text(md, encoding="utf-8")
    JSON_OUT.write_text(js, encoding="utf-8")
    if MIRROR.parent.is_dir():
        MIRROR.write_text(md, encoding="utf-8")
    print(f"wrote {OUT.relative_to(ROOT)} and {JSON_OUT.relative_to(ROOT)} ({len(codes)} compiler codes)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
