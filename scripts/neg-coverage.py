#!/usr/bin/env python3
"""neg-coverage.py -- Plan 28 negative diagnostic suite and coverage gate.

Parses every `E_*` diagnostic code from ERROR_CODES-KAZE.md and scans
compiler/*.kaze for emitted codes, then requires tests/neg/manifest.json to
cover exactly that set. Each fixture is executed against the real compiler,
runtime, VM, package manager, or a C probe that calls the compiler's actual
internal helper. A fixture passes only when:

  * the exact code is emitted,
  * static diagnostics report the exact file and line (validated through
    `kaze check --json`),
  * runtime/emitter diagnostics include the expected source line when they
    carry one,
  * the message is non-empty/actionable and contains the expected phrase, and
  * the observed exit status equals the manifest's expected status.

No fixture is skipped or fabricated. Cases where the compiler's real CLI or
emitter contract differs from the ideal static=1 / trap=70 split are marked in
manifest `notes` and assert both observed outputs honestly (for example
`emit-c-unit` returns 0 with a generated `#error` that `cc` rejects with 1,
`E_KAZE_PARAM` exits 2 by the emitter's own validation path, and
`E_KAZE_UNSUPPORTED` is a non-fatal `kz_unavailable` call that returns 0).

On failure the fixture's temporary directory is kept by default
(KAZE_KEEP_TMP_ON_FAIL=1) and a failure repro bundle is printed with config
vector, metrics snapshot, stderr tail, and a one-line repro command.
"""

from __future__ import annotations

import argparse
import json
import os
import pathlib
import re
import shlex
import shutil
import socket
import subprocess
import sys
import time
from typing import Any, Dict, Iterable, List, Optional, Sequence, Tuple

ROOT = pathlib.Path(__file__).resolve().parent.parent
NEG = ROOT / "tests" / "neg"
DOC = ROOT / "ERROR_CODES-KAZE.md"
DEFAULT_MANIFEST = NEG / "manifest.json"

sys.path.insert(0, str(ROOT / "scripts" / "stress"))
try:
    import repro_bundle as repro
except Exception as exc:  # pragma: no cover - defensive
    repro = None
    _REPRO_IMPORT_ERROR = exc

CODE_RE = re.compile(r"^\|\s*`([A-Z0-9_]+)`\s*\|")
EMITTED_RE = re.compile(r"\bE_(?:KAZE_|CAP_)[A-Z0-9_]+\b")
# Runtime trap codes emitted into generated C support code (`kz_raise_catchable`,
# `kz_recursion_trap`, nested-try guard, SITL link client). These execute inside
# a compiled program's runtime, not in `kaze check`/emitters, and the SITL/link
# traps are documented in dist/kaze_sitl_client.c rather than the 63-code
# ERROR_CODES-KAZE.md diagnostic catalogue. They are still real codes; this
# allowlist only keeps the source scan focused on compiler-emitted diagnostics
# while remaining strict about any new E_* code added elsewhere.
RUNTIME_TRAP_ALLOWLIST = {
    "E_KAZE_LINK",
    "E_KAZE_LINK_TIMEOUT",
    "E_KAZE_RECURSION_DEPTH",
    "E_KAZE_STACK",
    "E_KAZE_TRAP",
}
KINDS = {
    "check", "emit", "emit-c-run", "c-probe", "vm-probe",
    "pkg", "emit-c-unit", "embed-api",
}


def fail_early(message: str) -> None:
    print("neg-coverage: %s" % message, file=sys.stderr)
    raise SystemExit(1)


def parse_codes() -> Tuple[List[str], set]:
    if not DOC.is_file():
        fail_early("missing %s" % DOC)
    doc_codes: List[str] = []
    for line in DOC.read_text(encoding="utf-8").splitlines():
        m = CODE_RE.match(line)
        if m:
            doc_codes.append(m.group(1))
    if not doc_codes:
        fail_early("no error codes parsed from %s" % DOC)
    source_codes = set()
    for path in sorted((ROOT / "compiler").glob("*.kaze")):
        text = path.read_text(encoding="utf-8", errors="replace")
        source_codes.update(EMITTED_RE.findall(text))
    return doc_codes, source_codes - RUNTIME_TRAP_ALLOWLIST


def expected_file_path(entry: Dict[str, Any]) -> Optional[str]:
    value = entry.get("expect_file")
    if not value:
        return None
    return os.path.normpath(os.path.join("tests", "neg", str(value)))


def validate_manifest(
    manifest_path: pathlib.Path,
) -> Tuple[Dict[str, Any], List[Dict[str, Any]], List[str]]:
    errors: List[str] = []
    if not manifest_path.is_file():
        fail_early("missing manifest at %s" % manifest_path)
    try:
        data = json.loads(manifest_path.read_text(encoding="utf-8"))
    except json.JSONDecodeError as exc:
        fail_early("manifest is not valid JSON: %s" % exc)
    if not isinstance(data, dict) or not isinstance(data.get("cases"), list):
        fail_early("manifest must be an object with a cases list")

    doc_codes, source_codes = parse_codes()
    required = set(doc_codes) | set(source_codes)
    cases: List[Dict[str, Any]] = []
    seen: Dict[str, int] = {}
    for idx, entry in enumerate(data["cases"]):
        where = "cases[%d]" % idx
        if not isinstance(entry, dict):
            errors.append("%s: entry is not an object" % where)
            continue
        code = entry.get("code")
        if not isinstance(code, str) or not re.fullmatch(r"E_[A-Z0-9_]+", code):
            errors.append("%s: missing/invalid code" % where)
            continue
        where = "%s (%s)" % (where, code)
        if code in seen:
            errors.append("%s: duplicate code (first at cases[%d])" % (where, seen[code]))
        seen[code] = idx
        kind = entry.get("kind")
        if kind not in KINDS:
            errors.append("%s: unknown kind %r" % (where, kind))
        for key in ("expect_exit", "expect_line", "message_contains", "notes"):
            if key not in entry:
                errors.append("%s: missing field %s" % (where, key))
        if not isinstance(entry.get("expect_exit"), int):
            errors.append("%s: expect_exit must be an integer" % where)
        line = entry.get("expect_line")
        if line is not None and (not isinstance(line, int) or line < 1):
            errors.append("%s: expect_line must be a positive integer or null" % where)
        msgs = entry.get("message_contains")
        if (not isinstance(msgs, list) or not msgs
                or any(not isinstance(m, str) or not m.strip() for m in msgs)):
            errors.append("%s: message_contains must be a non-empty list of strings" % where)
        if not isinstance(entry.get("notes"), str) or not entry["notes"].strip():
            errors.append("%s: notes must explain the fixture/contract" % where)
        env = entry.get("env")
        if env is not None and (
                not isinstance(env, dict)
                or any(not isinstance(k, str) or not isinstance(v, str)
                       for k, v in env.items())):
            errors.append("%s: env must be an object of string values" % where)
        if entry.get("setup"):
            setup_path = NEG / str(entry["setup"])
            if not setup_path.is_file():
                errors.append("%s: setup script missing: %s" % (where, setup_path))
        else:
            if kind == "c-probe":
                probe = entry.get("probe")
                if not isinstance(probe, str) or not (NEG / probe).is_file():
                    errors.append("%s: probe source missing: %r" % (where, probe))
            elif kind == "vm-probe":
                fixture = entry.get("fixture")
                probe = entry.get("probe")
                if not isinstance(fixture, str) or not (NEG / fixture).is_file():
                    errors.append("%s: fixture missing: %r" % (where, fixture))
                if not isinstance(probe, str) or not (NEG / probe).is_file():
                    errors.append("%s: probe source missing: %r" % (where, probe))
            else:
                fixture = entry.get("fixture")
                if not isinstance(fixture, str) or not fixture:
                    errors.append("%s: fixture missing" % where)
                else:
                    fixture_path = NEG / fixture
                    if kind == "pkg":
                        if not fixture_path.is_dir():
                            errors.append("%s: pkg fixture dir missing: %s" % (where, fixture_path))
                    elif not fixture_path.is_file():
                        errors.append("%s: fixture missing: %s" % (where, fixture_path))
        if kind == "check":
            if entry.get("expect_exit") != 1:
                errors.append("%s: static check fixture must expect exit 1" % where)
            if not isinstance(entry.get("expect_line"), int):
                errors.append("%s: static check fixture must assert an integer line" % where)
            if not isinstance(entry.get("expect_file"), str) or not entry["expect_file"]:
                errors.append("%s: static check fixture must assert expect_file" % where)
        if kind == "emit":
            if entry.get("command") not in ("emit-qbe", "emit-ir-c", "to-human", "to-machine", "compile"):
                errors.append("%s: unsupported emit command %r" % (where, entry.get("command")))
        if kind == "pkg":
            cmd = entry.get("command")
            if not isinstance(cmd, list) or not cmd or any(not isinstance(x, str) for x in cmd):
                errors.append("%s: pkg command must be a non-empty string list" % where)
            if not isinstance(entry.get("expect_file"), str) or not entry["expect_file"]:
                errors.append("%s: pkg fixture must assert expect_file" % where)
        if kind == "c-probe":
            probe = entry.get("probe")
            if not isinstance(probe, str) or not (NEG / probe).is_file():
                errors.append("%s: c-probe needs probe source" % where)
            if not isinstance(entry.get("cc_flags"), list):
                errors.append("%s: c-probe needs cc_flags list" % where)
        if kind == "vm-probe":
            if not isinstance(entry.get("probe"), str) or not (NEG / entry["probe"]).is_file():
                errors.append("%s: vm-probe needs probe source" % where)
        if kind == "emit-c-unit":
            if not isinstance(entry.get("expect_cc_exit"), int):
                errors.append("%s: emit-c-unit must assert expect_cc_exit" % where)
        cases.append(entry)

    manifest_codes = set(seen)
    missing = sorted(required - manifest_codes)
    extra = sorted(manifest_codes - required)
    if missing:
        errors.append("manifest is missing fixture(s) for code(s): %s" % ", ".join(missing))
    if extra:
        errors.append("manifest has fixture(s) for code(s) not emitted by compiler: %s" % ", ".join(extra))
    if len(doc_codes) != len(set(doc_codes)):
        errors.append("ERROR_CODES-KAZE.md contains duplicate codes")
    return data, cases, errors


def line_present(text: str, n: int) -> bool:
    if re.search(r"(?:^|[^A-Za-z0-9_])(?:at\s+)?line\s+%d\b" % n, text):
        return True
    if re.search(r":%d(?::|\b)" % n, text):
        return True
    return False


def code_present(text: str, code: str) -> bool:
    return re.search(r"(?<![A-Za-z0-9_])%s(?![A-Za-z0-9_])" % re.escape(code), text) is not None


def check_messages(text: str, entry: Dict[str, Any]) -> List[str]:
    problems: List[str] = []
    code = entry["code"]
    if not code_present(text, code):
        problems.append("output does not contain code %s" % code)
    for phrase in entry.get("message_contains", []):
        if phrase not in text:
            problems.append("output missing message phrase %r" % phrase)
    if entry.get("expect_line") is not None and not line_present(text, int(entry["expect_line"])):
        problems.append("output does not carry expected line %s" % entry["expect_line"])
    return problems


def clean_env(extra: Optional[Dict[str, str]] = None) -> Dict[str, str]:
    env = {
        k: v for k, v in os.environ.items()
        if not k.startswith("KAZE_") and not k.startswith("AGENT_")
    }
    if extra:
        expanded: Dict[str, str] = {}
        port: Optional[int] = None
        for key, value in extra.items():
            text = str(value)
            if "{free_udp_port}" in text:
                if port is None:
                    port = repro.free_udp_port() if repro is not None else _free_udp_port()
                text = text.replace("{free_udp_port}", str(port))
            expanded[str(key)] = text
        env.update(expanded)
    return env


def _free_udp_port() -> int:
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        sock.bind(("127.0.0.1", 0))
        return int(sock.getsockname()[1])
    finally:
        sock.close()


def run_cmd(
    argv: Sequence[str],
    *,
    cwd: pathlib.Path,
    env: Optional[Dict[str, str]] = None,
    timeout: int = 120,
) -> subprocess.CompletedProcess:
    return subprocess.run(
        list(argv), cwd=str(cwd), env=env, capture_output=True, text=True,
        timeout=timeout, check=False,
    )


def combined(proc: subprocess.CompletedProcess) -> str:
    return (proc.stdout or "") + (proc.stderr or "")


def fixture_path(entry: Dict[str, Any], workdir: pathlib.Path) -> pathlib.Path:
    if entry.get("setup"):
        return workdir / str(entry["fixture"])
    return NEG / str(entry["fixture"])


def maybe_setup(entry: Dict[str, Any], workdir: pathlib.Path, kaze: pathlib.Path) -> Tuple[bool, str]:
    script = entry.get("setup")
    if not script:
        return True, ""
    env = os.environ.copy()
    env["KAZE_BIN"] = str(kaze)
    env["KAZE_ROOT"] = str(ROOT)
    proc = run_cmd(
        [sys.executable, str(NEG / script), str(workdir), str(ROOT)],
        cwd=ROOT, env=env, timeout=120,
    )
    if proc.returncode != 0:
        return False, "setup %s failed (rc=%d): %s" % (
            script, proc.returncode, combined(proc).strip()[:500])
    return True, ""


def case_context(entry: Dict[str, Any], kaze: pathlib.Path) -> Dict[str, Any]:
    if repro is None:
        return {
            "case": entry["code"], "kind": entry["kind"],
            "fixture": entry.get("fixture"), "git_sha": "unknown",
        }
    return repro.build_config_vector(
        root=str(ROOT),
        flags=entry.get("cc_flags", []),
        target="native",
        seed=None,
        env=entry.get("env"),
        extra={"case": entry["code"], "kind": entry["kind"],
               "fixture": entry.get("fixture"), "setup": entry.get("setup")},
    )


def run_case(
    entry: Dict[str, Any],
    *,
    kaze: pathlib.Path,
    bootstrap: pathlib.Path,
    cc: str,
    workdir: pathlib.Path,
) -> Tuple[bool, str, str, Dict[str, Any]]:
    """Return (ok, reason, stderr_text, metrics)."""
    kind = entry["kind"]
    code = entry["code"]
    started = time.monotonic()
    metrics: Dict[str, Any] = {"code": code, "kind": kind}
    stderr_text = ""
    repro_cmd = ""

    ok_setup, setup_err = maybe_setup(entry, workdir, kaze)
    if not ok_setup:
        return False, setup_err, setup_err, metrics

    try:
        if kind == "check":
            fixture = fixture_path(entry, workdir)
            if entry.get("setup"):
                cwd = workdir
                arg = str(fixture)
            else:
                cwd = ROOT
                arg = os.path.relpath(fixture, ROOT)
            extra_env = entry.get("env")
            env_prefix = ""
            if extra_env:
                env_prefix = " ".join(
                    "%s=%s" % (k, shlex.quote(str(v)))
                    for k, v in sorted(extra_env.items())) + " "
            repro_cmd = "cd %s && %s%s check --json %s" % (
                shlex.quote(str(cwd)), env_prefix,
                shlex.quote(str(kaze)), shlex.quote(arg))
            proc = run_cmd([str(kaze), "check", "--json", arg], cwd=cwd,
                            env=clean_env(extra_env))
            stderr_text = combined(proc)
            metrics["exit_code"] = proc.returncode
            metrics["expected_exit"] = entry["expect_exit"]
            if proc.returncode != entry["expect_exit"]:
                return False, "check exit %d, expected %d" % (
                    proc.returncode, entry["expect_exit"]), stderr_text, metrics
            try:
                payload = json.loads(proc.stdout)
            except json.JSONDecodeError as exc:
                return False, "check --json did not emit valid JSON: %s" % exc, stderr_text, metrics
            diagnostics: List[Dict[str, Any]] = []
            for file_entry in payload.get("files", []):
                if isinstance(file_entry, dict):
                    diagnostics.extend(file_entry.get("diagnostics", []))
            expected = expected_file_path(entry)
            tag_diags = [d for d in diagnostics
                         if isinstance(d, dict) and d.get("code") == code]
            if not tag_diags:
                return False, "no %s diagnostic in check --json output" % code, stderr_text, metrics
            matched = None
            for diag in tag_diags:
                actual_file = os.path.normpath(str(diag.get("file", "")))
                file_ok = (expected is None or actual_file == expected
                           or actual_file.endswith("/" + expected))
                if (diag.get("line") == entry["expect_line"]
                        and file_ok
                        and all(p in str(diag.get("message", "")) for p in entry["message_contains"])
                        and len(str(diag.get("message", "")).strip()) >= 8
                        and str(diag.get("message", "")).strip() != code):
                    if diag.get("severity", "error") == "error":
                        matched = diag
                        break
            if matched is None:
                return False, (
                    "no %s diagnostic matched file=%r line=%r message_contains=%r (got %r)"
                    % (code, entry.get("expect_file"), entry["expect_line"],
                       entry["message_contains"], tag_diags[:2])
                ), stderr_text, metrics
            if payload.get("ok") is True:
                return False, "check --json reported ok=true for an error fixture", stderr_text, metrics
            return True, "", stderr_text, metrics

        if kind == "emit":
            fixture = fixture_path(entry, workdir)
            arg = str(fixture) if entry.get("setup") else os.path.relpath(fixture, ROOT)
            command = entry["command"]
            repro_cmd = "cd %s && %s %s %s" % (
                shlex.quote(str(ROOT)), shlex.quote(str(kaze)), command, shlex.quote(arg))
            proc = run_cmd([str(kaze), command, arg], cwd=ROOT, env=clean_env())
            stderr_text = combined(proc)
            metrics["exit_code"] = proc.returncode
            metrics["expected_exit"] = entry["expect_exit"]
            if proc.returncode != entry["expect_exit"]:
                return False, "emit %s exit %d, expected %d" % (
                    command, proc.returncode, entry["expect_exit"]), stderr_text, metrics
            problems = check_messages(stderr_text, entry)
            if entry.get("expect_file") and entry["expect_file"] not in stderr_text:
                problems.append("output does not name expected file %s" % entry["expect_file"])
            if problems:
                return False, "; ".join(problems), stderr_text, metrics
            return True, "", stderr_text, metrics

        if kind == "emit-c-run":
            fixture = fixture_path(entry, workdir)
            arg = str(fixture) if entry.get("setup") else os.path.relpath(fixture, ROOT)
            emit_proc = run_cmd([str(kaze), "emit-c", arg], cwd=ROOT, env=clean_env())
            if emit_proc.returncode != 0:
                stderr_text = combined(emit_proc)
                return False, "emit-c failed (rc=%d)" % emit_proc.returncode, stderr_text, metrics
            c_path = workdir / "program.c"
            c_path.write_text(emit_proc.stdout, encoding="utf-8")
            cc_flags = list(entry.get("cc_flags", []))
            bin_path = workdir / "program"
            cc_argv = [cc, "-O0", "-std=c99", "-w", "-I", str(ROOT / "dist")]
            cc_argv += cc_flags
            cc_argv += [str(c_path), str(ROOT / "dist" / "kaze_rt.c"), "-lm", "-o", str(bin_path)]
            cc_proc = run_cmd(cc_argv, cwd=ROOT)
            if cc_proc.returncode != 0:
                stderr_text = combined(cc_proc)
                return False, "cc failed (rc=%d)" % cc_proc.returncode, stderr_text, metrics
            env = clean_env(entry.get("env"))
            run_args = list(entry.get("run_args", []))
            repro_cmd = "cd %s && %s emit-c %s > program.c && %s" % (
                shlex.quote(str(ROOT)), shlex.quote(str(kaze)), shlex.quote(arg),
                shlex.join(cc_argv))
            repro_cmd += " && " + " ".join(
                "%s=%s" % (k, shlex.quote(v)) for k, v in (entry.get("env") or {}).items()
            ) + " " + shlex.join([str(bin_path)] + run_args)
            try:
                run_proc = run_cmd([str(bin_path)] + run_args, cwd=workdir, env=env)
            except subprocess.TimeoutExpired:
                return False, "compiled program timed out", stderr_text, metrics
            stderr_text = combined(run_proc)
            metrics["exit_code"] = run_proc.returncode
            metrics["expected_exit"] = entry["expect_exit"]
            if run_proc.returncode != entry["expect_exit"]:
                return False, "run exit %d, expected %d" % (
                    run_proc.returncode, entry["expect_exit"]), stderr_text, metrics
            problems = check_messages(stderr_text, entry)
            if problems:
                return False, "; ".join(problems), stderr_text, metrics
            return True, "", stderr_text, metrics

        if kind == "c-probe":
            probe = NEG / entry["probe"]
            sources = [str(ROOT / s) for s in entry.get("sources", [])]
            bin_path = workdir / "probe"
            cc_argv = [cc] + list(entry.get("cc_flags", [])) + [str(probe)] + sources + [
                "-lm", "-o", str(bin_path)]
            cc_proc = run_cmd(cc_argv, cwd=ROOT)
            if cc_proc.returncode != 0:
                stderr_text = combined(cc_proc)
                return False, "probe compile failed (rc=%d)" % cc_proc.returncode, stderr_text, metrics
            repro_cmd = "cd %s && %s && %s" % (
                shlex.quote(str(ROOT)), shlex.join(cc_argv), shlex.quote(str(bin_path)))
            proc = run_cmd([str(bin_path)], cwd=ROOT, env=clean_env())
            stderr_text = combined(proc)
            metrics["exit_code"] = proc.returncode
            metrics["expected_exit"] = entry["expect_exit"]
            if proc.returncode != entry["expect_exit"]:
                return False, "probe exit %d, expected %d" % (
                    proc.returncode, entry["expect_exit"]), stderr_text, metrics
            problems = check_messages(stderr_text, entry)
            if problems:
                return False, "; ".join(problems), stderr_text, metrics
            return True, "", stderr_text, metrics

        if kind == "vm-probe":
            fixture = fixture_path(entry, workdir)
            arg = str(fixture) if entry.get("setup") else os.path.relpath(fixture, ROOT)
            compile_proc = run_cmd([str(kaze), "compile", arg], cwd=ROOT, env=clean_env())
            if compile_proc.returncode != 0:
                stderr_text = combined(compile_proc)
                return False, "compile failed (rc=%d)" % compile_proc.returncode, stderr_text, metrics
            hex_path = workdir / "bytecode.hex"
            hex_text = "".join(compile_proc.stdout.split())
            if not hex_text:
                return False, "compile produced no bytecode hex", combined(compile_proc), metrics
            hex_path.write_text(compile_proc.stdout, encoding="utf-8")
            probe = NEG / entry["probe"]
            sources = [str(ROOT / s) for s in entry.get("sources", [])]
            bin_path = workdir / "probe"
            cc_argv = [cc] + list(entry.get("cc_flags", [])) + [str(probe)] + sources + [
                "-lm", "-o", str(bin_path)]
            cc_proc = run_cmd(cc_argv, cwd=ROOT)
            if cc_proc.returncode != 0:
                stderr_text = combined(cc_proc)
                return False, "vm probe compile failed (rc=%d)" % cc_proc.returncode, stderr_text, metrics
            repro_cmd = "cd %s && %s && %s" % (
                shlex.quote(str(ROOT)), shlex.join(cc_argv), shlex.quote(str(bin_path)))
            proc = run_cmd([str(bin_path), str(hex_path)], cwd=workdir, env=clean_env())
            stderr_text = combined(proc)
            metrics["exit_code"] = proc.returncode
            metrics["expected_exit"] = entry["expect_exit"]
            if proc.returncode != entry["expect_exit"]:
                return False, "vm probe exit %d, expected %d" % (
                    proc.returncode, entry["expect_exit"]), stderr_text, metrics
            problems = check_messages(stderr_text, entry)
            if problems:
                return False, "; ".join(problems), stderr_text, metrics
            return True, "", stderr_text, metrics

        if kind == "pkg":
            src_dir = NEG / str(entry["fixture"])
            project = workdir / "project"
            shutil.copytree(src_dir, project)
            command = [str(kaze)] + list(entry["command"])
            proc = run_cmd(command, cwd=project, env=clean_env())
            stderr_text = combined(proc)
            metrics["exit_code"] = proc.returncode
            metrics["expected_exit"] = entry["expect_exit"]
            repro_cmd = "cd %s && %s" % (
                shlex.quote(str(project)),
                " ".join("%s=%s" % (k, shlex.quote(v)) for k, v in (entry.get("env") or {}).items()),
            ) + " " + shlex.join(command)
            if proc.returncode != entry["expect_exit"]:
                return False, "pkg exit %d, expected %d" % (
                    proc.returncode, entry["expect_exit"]), stderr_text, metrics
            problems = check_messages(stderr_text, entry)
            if entry.get("expect_file") and entry["expect_file"] not in stderr_text:
                problems.append("output does not name expected file %s" % entry["expect_file"])
            if problems:
                return False, "; ".join(problems), stderr_text, metrics
            return True, "", stderr_text, metrics

        if kind == "emit-c-unit":
            fixture = fixture_path(entry, workdir)
            arg = os.path.relpath(fixture, ROOT)
            proc = run_cmd([str(kaze), "emit-c-unit", arg], cwd=ROOT, env=clean_env())
            stderr_text = combined(proc)
            metrics["exit_code"] = proc.returncode
            metrics["expected_exit"] = entry["expect_exit"]
            repro_cmd = "cd %s && %s emit-c-unit %s > unit.c && %s -c unit.c -o unit.o" % (
                shlex.quote(str(ROOT)), shlex.quote(str(kaze)), shlex.quote(arg), shlex.quote(cc))
            if proc.returncode != entry["expect_exit"]:
                return False, "emit-c-unit CLI exit %d, expected %d" % (
                    proc.returncode, entry["expect_exit"]), stderr_text, metrics
            problems = check_messages(stderr_text, entry)
            if entry.get("expect_file") and entry["expect_file"] not in stderr_text:
                problems.append("output does not name expected file %s" % entry["expect_file"])
            if problems:
                return False, "; ".join(problems), stderr_text, metrics
            if "#error" not in proc.stdout:
                return False, "emit-c-unit output has no generated #error", stderr_text, metrics
            unit_c = workdir / "unit.c"
            unit_c.write_text(proc.stdout, encoding="utf-8")
            cc_proc = run_cmd([cc, "-c", str(unit_c), "-o", str(workdir / "unit.o")], cwd=workdir)
            metrics["cc_exit"] = cc_proc.returncode
            if cc_proc.returncode != entry["expect_cc_exit"]:
                return False, "generated C compile exit %d, expected %d" % (
                    cc_proc.returncode, entry["expect_cc_exit"]), combined(cc_proc), metrics
            if not (cc_proc.stderr or "").strip():
                return False, "generated C compile failed without a diagnostic", combined(cc_proc), metrics
            return True, "", stderr_text, metrics

        if kind == "embed-api":
            fixture = fixture_path(entry, workdir)
            bootstrap_path = bootstrap
            if not bootstrap_path.is_file():
                return False, "no bootstrap compiler at %s" % bootstrap_path, "", metrics
            repro_cmd = "(cd %s && %s emit-lib-c %s)" % (
                shlex.quote(str(workdir)), shlex.quote(str(bootstrap_path)),
                shlex.quote(str(fixture)))
            proc = run_cmd(
                [str(bootstrap_path), "emit-lib-c", str(fixture)],
                cwd=workdir, env=clean_env())
            stderr_text = combined(proc)
            metrics["exit_code"] = proc.returncode
            metrics["expected_exit"] = entry["expect_exit"]
            if proc.returncode != entry["expect_exit"]:
                return False, "emit-lib-c exit %d, expected %d" % (
                    proc.returncode, entry["expect_exit"]), stderr_text, metrics
            problems = check_messages(stderr_text, entry)
            if problems:
                return False, "; ".join(problems), stderr_text, metrics
            return True, "", stderr_text, metrics

        return False, "unimplemented kind %r" % kind, stderr_text, metrics
    except subprocess.TimeoutExpired as exc:
        return False, "timed out after %ss" % exc.timeout, stderr_text, metrics
    except Exception as exc:  # keep the failure bundle instead of dying mid-run
        return False, "runner exception: %s" % exc, stderr_text, metrics
    finally:
        metrics["duration_ms"] = round((time.monotonic() - started) * 1000.0, 3)
        if repro_cmd:
            metrics["repro"] = repro_cmd


def main(argv: Optional[Sequence[str]] = None) -> int:
    parser = argparse.ArgumentParser(description="Plan 28 negative diagnostic coverage")
    parser.add_argument("--manifest", default=str(DEFAULT_MANIFEST))
    parser.add_argument("--kaze", default=None, help="compiler binary (default: $KAZE_BIN or bin/kaze)")
    parser.add_argument("--bootstrap", default=None,
                        help="bootstrap compiler (default: $KAZE_BOOTSTRAP or bin/kaze-bootstrap)")
    parser.add_argument("--cc", default=None, help="C compiler (default: $CC or cc)")
    parser.add_argument("--code", action="append", default=[], help="run only this code (repeatable)")
    parser.add_argument("--list", action="store_true", help="list codes from the manifest")
    parser.add_argument("--validate-only", "--check", action="store_true",
                        help="validate manifest coverage/fields without executing fixtures")
    parser.add_argument("--json", action="store_true", help="emit a JSON summary line")
    parser.add_argument("--quiet", action="store_true", help="only print failures and the summary")
    args = parser.parse_args(argv)

    manifest_path = pathlib.Path(args.manifest).resolve()
    data, cases, errors = validate_manifest(manifest_path)
    doc_codes, _ = parse_codes()
    total_required = len(set(doc_codes))
    if errors:
        for err in errors:
            print("neg-coverage: %s" % err, file=sys.stderr)
        print("neg-coverage: FAIL manifest validation (%d error(s))" % len(errors), file=sys.stderr)
        return 1

    if args.list:
        for entry in cases:
            print("%s\t%s\t%s" % (entry["code"], entry["kind"], entry.get("fixture", "")))
        return 0

    if args.validate_only:
        print("neg-coverage: PASS manifest covers %d/%d codes" % (len(cases), total_required))
        return 0

    kaze = pathlib.Path(args.kaze or os.environ.get("KAZE_BIN") or (ROOT / "bin" / "kaze"))
    bootstrap = pathlib.Path(args.bootstrap or os.environ.get("KAZE_BOOTSTRAP")
                             or (ROOT / "bin" / "kaze-bootstrap"))
    cc = args.cc or os.environ.get("CC", "cc")
    if not kaze.is_file():
        print("neg-coverage: no compiler at %s (run scripts/build-cli.sh or set KAZE_BIN)" % kaze,
              file=sys.stderr)
        return 2

    selected = cases
    if args.code:
        wanted = set(args.code)
        unknown = wanted - {c["code"] for c in cases}
        if unknown:
            print("neg-coverage: unknown --code %s" % ", ".join(sorted(unknown)), file=sys.stderr)
            return 2
        selected = [c for c in cases if c["code"] in wanted]

    results: List[Dict[str, Any]] = []
    passed = 0
    failed = 0
    for entry in selected:
        workdir = pathlib.Path(
            repro.make_workdir("kaze-neg-%s-" % entry["code"].lower())
            if repro else __import__("tempfile").mkdtemp(prefix="kaze-neg-"))
        ok, reason, err_text, metrics = run_case(
            entry, kaze=kaze, bootstrap=bootstrap, cc=cc, workdir=workdir)
        if ok:
            passed += 1
            if not args.quiet:
                print("PASS  %s  (%s, %s)" % (entry["code"], entry["kind"], entry.get("fixture", entry.get("probe", ""))))
            if repro:
                repro.cleanup_workdir(str(workdir), failed=False)
            else:
                shutil.rmtree(workdir, ignore_errors=True)
        else:
            failed += 1
            print("FAIL  %s  (%s, %s)" % (entry["code"], entry["kind"], entry.get("fixture", entry.get("probe", ""))))
            print("      %s" % reason)
            if repro:
                repro.failure_bundle(
                    tmp=str(workdir),
                    config=case_context(entry, kaze),
                    metrics=metrics,
                    stderr_text=err_text,
                    repro=str(metrics.get("repro", "")),
                    reason="%s: %s" % (entry["code"], reason),
                )
                if not repro.keep_tmp_on_fail():
                    shutil.rmtree(workdir, ignore_errors=True)
            else:
                print("      (workdir kept: %s)" % workdir)
        results.append({
            "code": entry["code"],
            "kind": entry["kind"],
            "ok": ok,
            "reason": reason,
            "metrics": metrics,
        })

    coverage = "%d/%d" % (len(cases), total_required)
    status = "PASS" if failed == 0 else "FAIL"
    if len(selected) == len(cases):
        print("neg-coverage: %s %s codes covered and passed (%d/%d passed)" % (
            status, "%d/%d" % (len(cases), total_required) if failed == 0 else coverage,
            passed, len(cases)))
    else:
        print("neg-coverage: %s %d/%d selected passed (manifest coverage %s)" % (
            status, passed, len(selected), coverage))
    if args.json:
        print(json.dumps({
            "status": status, "total_codes": total_required,
            "manifest_codes": len(cases), "selected": len(selected),
            "passed": passed, "failed": failed, "results": results,
        }, sort_keys=True))
    return 0 if failed == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
