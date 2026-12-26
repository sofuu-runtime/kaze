#!/usr/bin/env python3
"""Shared failure repro-bundle helper for Plan 28 harnesses.

Every matrix cell, fuzzer, stress test, and gate that creates a temporary
directory can use this module to keep that directory when it fails and print a
copy-pasteable post-mortem: exact config vector, last metrics snapshot, stderr
tail, and a one-line repro command.  KAZE_KEEP_TMP_ON_FAIL controls retention:
unset or "1" keeps $TMP on failure (the default), "0" removes it.  Successful
runs remove their temporary directory unless KAZE_KEEP_TMP=1.

This module has no third-party dependencies and never sleeps.
"""

from __future__ import annotations

import json
import os
import platform
import resource
import shutil
import socket
import subprocess
import sys
import tempfile
import time
from typing import Any, Dict, Iterable, List, Optional


def keep_tmp_on_fail() -> bool:
    value = os.environ.get("KAZE_KEEP_TMP_ON_FAIL", "1").strip().lower()
    return value not in ("0", "false", "no", "off")


def keep_tmp_always() -> bool:
    value = os.environ.get("KAZE_KEEP_TMP", "0").strip().lower()
    return value in ("1", "true", "yes", "on")


def make_workdir(prefix: str = "kaze-work-") -> str:
    base = os.environ.get("KAZE_TMPDIR") or None
    if base:
        os.makedirs(base, exist_ok=True)
    return tempfile.mkdtemp(prefix=prefix, dir=base)


def git_sha(root: Optional[str] = None) -> str:
    root = root or os.getcwd()
    try:
        out = subprocess.run(
            ["git", "-C", root, "rev-parse", "HEAD"],
            capture_output=True, text=True, timeout=5, check=False,
        )
        sha = out.stdout.strip()
        if sha:
            dirty = subprocess.run(
                ["git", "-C", root, "status", "--porcelain"],
                capture_output=True, text=True, timeout=5, check=False,
            ).stdout.strip()
            return sha + ("+dirty" if dirty else "")
    except (OSError, subprocess.SubprocessError):
        pass
    return "unknown"


def first_line(text: str) -> str:
    for line in text.splitlines():
        if line.strip():
            return line.strip()
    return ""


def cc_version(cc: Optional[str] = None) -> str:
    cc = cc or os.environ.get("CC", "cc")
    try:
        out = subprocess.run(
            [cc, "--version"], capture_output=True, text=True, timeout=5, check=False
        )
        return first_line(out.stdout) or first_line(out.stderr) or cc
    except (OSError, subprocess.SubprocessError):
        return cc


def rlimits() -> Dict[str, Any]:
    limits: Dict[str, Any] = {}
    for name in ("RLIMIT_NOFILE", "RLIMIT_AS", "RLIMIT_STACK", "RLIMIT_NPROC", "RLIMIT_CPU"):
        if not hasattr(resource, name):
            continue
        try:
            soft, hard = resource.getrlimit(getattr(resource, name))
            limits[name.lower()] = {
                "soft": "unlimited" if soft == resource.RLIM_INFINITY else soft,
                "hard": "unlimited" if hard == resource.RLIM_INFINITY else hard,
            }
        except (OSError, ValueError):
            pass
    return limits


def env_snapshot(extra: Optional[Dict[str, str]] = None) -> Dict[str, str]:
    keys = (
        "CC", "CFLAGS", "CXX", "KAZE_BIN", "KAZE_GPU", "KAZE_GPU_CPU_FALLBACKS",
        "KAZE_WORKERS", "KAZE_PARALLEL_WORKERS", "KAZE_ARENA_BYTES",
        "KAZE_ARENA_MAX_BYTES", "KAZE_ERR_FORMAT", "KAZE_TRAP_TRACE",
        "KAZE_MODEL_ARENA", "KAZE_BP_FORCE_SWAR", "KAZE_CRC32C_FORCE_SOFT",
        "KAZE_SWARM_ID", "KAZE_SWARM_PORT", "KAZE_SWARM_GROUP",
        "KAZE_SWARM_MODE", "KAZE_SWARM_PEER", "LC_ALL", "LANG", "TZ",
    )
    snap = {k: os.environ[k] for k in keys if k in os.environ}
    if extra:
        snap.update({str(k): str(v) for k, v in extra.items()})
    return snap


def build_config_vector(
    *,
    root: Optional[str] = None,
    cc: Optional[str] = None,
    flags: Optional[Iterable[str]] = None,
    target: Optional[str] = None,
    seed: Optional[Any] = None,
    env: Optional[Dict[str, str]] = None,
    extra: Optional[Dict[str, Any]] = None,
) -> Dict[str, Any]:
    vector: Dict[str, Any] = {
        "cc": cc or os.environ.get("CC", "cc"),
        "cc_version": cc_version(cc),
        "flags": list(flags or []),
        "target": target or (platform.system().lower() + "-" + platform.machine()),
        "os": platform.system().lower(),
        "arch": platform.machine(),
        "git_sha": git_sha(root),
        "env": env_snapshot(env),
        "ulimit": rlimits(),
    }
    if seed is not None:
        vector["seed"] = seed
    if extra:
        vector.update(extra)
    return vector


def free_udp_port() -> int:
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        sock.bind(("127.0.0.1", 0))
        return int(sock.getsockname()[1])
    finally:
        sock.close()


def write_jsonl(path: str, record: Dict[str, Any]) -> None:
    """Append one compact JSON line, atomically enough for a single writer."""
    directory = os.path.dirname(os.path.abspath(path))
    if directory:
        os.makedirs(directory, exist_ok=True)
    with open(path, "a", encoding="utf-8") as fh:
        fh.write(json.dumps(record, sort_keys=False, separators=(",", ":")) + "\n")
        fh.flush()


def tail_text(text: str, lines: int = 40, max_bytes: int = 8192) -> str:
    if not text:
        return ""
    picked = text.splitlines()[-lines:]
    out = "\n".join(picked)
    if len(out.encode("utf-8", "replace")) > max_bytes:
        out = out.encode("utf-8", "replace")[-max_bytes:].decode("utf-8", "replace")
    return out


def failure_bundle(
    *,
    tmp: Optional[str],
    config: Optional[Dict[str, Any]] = None,
    metrics: Optional[Dict[str, Any]] = None,
    stderr_text: str = "",
    repro: str = "",
    reason: str = "",
    root: Optional[str] = None,
    stream: Any = None,
) -> Dict[str, Any]:
    """Print and return the structured failure repro bundle."""
    stream = stream or sys.stderr
    bundle = {
        "reason": reason,
        "tmp": tmp,
        "kept": bool(tmp and os.path.exists(tmp)),
        "config": config if config is not None else build_config_vector(root=root),
        "metrics": metrics or {},
        "stderr_tail": tail_text(stderr_text),
        "repro": repro,
    }
    print("--- failure repro bundle ---", file=stream)
    print("reason: %s" % (reason or "failed"), file=stream)
    print("tmp: %s" % (tmp or "(none)"), file=stream)
    print("config: %s" % json.dumps(bundle["config"], sort_keys=True), file=stream)
    print("metrics: %s" % json.dumps(bundle["metrics"], sort_keys=True), file=stream)
    if bundle["stderr_tail"]:
        print("stderr tail:", file=stream)
        for line in bundle["stderr_tail"].splitlines():
            print("  " + line, file=stream)
    if repro:
        print("repro: %s" % repro, file=stream)
    print("--- end failure repro bundle ---", file=stream)
    return bundle


def cleanup_workdir(
    tmp: Optional[str],
    *,
    failed: bool,
    config: Optional[Dict[str, Any]] = None,
    metrics: Optional[Dict[str, Any]] = None,
    stderr_text: str = "",
    repro: str = "",
    reason: str = "",
    log_path: Optional[str] = None,
    stream: Any = None,
) -> bool:
    """Remove tmp on success; on failure keep it and print the repro bundle.

    Returns True when the directory was kept.
    """
    if not tmp:
        return False
    if failed:
        if keep_tmp_on_fail():
            failure_bundle(
                tmp=tmp, config=config, metrics=metrics,
                stderr_text=stderr_text, repro=repro, reason=reason, stream=stream,
            )
            return True
        shutil.rmtree(tmp, ignore_errors=True)
        return False
    if keep_tmp_always():
        return True
    shutil.rmtree(tmp, ignore_errors=True)
    return False


def _read_optional(path: Optional[str]) -> str:
    if not path:
        return ""
    try:
        with open(path, "r", encoding="utf-8", errors="replace") as fh:
            return fh.read()
    except OSError:
        return ""


def _parse_json_arg(text: Optional[str], path: Optional[str]) -> Optional[Dict[str, Any]]:
    if path:
        raw = _read_optional(path)
        if raw.strip():
            try:
                parsed = json.loads(raw)
                return parsed if isinstance(parsed, dict) else {"value": parsed}
            except json.JSONDecodeError:
                return {"raw": raw}
    if text:
        try:
            parsed = json.loads(text)
            return parsed if isinstance(parsed, dict) else {"value": parsed}
        except json.JSONDecodeError:
            return {"raw": text}
    return None


def _main(argv: List[str]) -> int:
    import argparse

    parser = argparse.ArgumentParser(description="emit a Plan 28 failure repro bundle")
    parser.add_argument("--tmp", default=None)
    parser.add_argument("--config", default=None, help="config vector as JSON")
    parser.add_argument("--config-file", default=None)
    parser.add_argument("--metrics", default=None, help="metrics snapshot as JSON")
    parser.add_argument("--metrics-file", default=None)
    parser.add_argument("--stderr-file", default=None)
    parser.add_argument("--repro", default="")
    parser.add_argument("--reason", default="")
    parser.add_argument("--root", default=None)
    parser.add_argument("--json", action="store_true", help="print the bundle as one JSON object")
    parser.add_argument("--cleanup", action="store_true", help="remove --tmp after printing when fail-keep is off")
    args = parser.parse_args(argv)

    stderr_text = _read_optional(args.stderr_file)
    config = _parse_json_arg(args.config, args.config_file)
    if config is None:
        config = build_config_vector(root=args.root)
    metrics = _parse_json_arg(args.metrics, args.metrics_file) or {}
    if args.json:
        bundle = {
            "reason": args.reason,
            "tmp": args.tmp,
            "kept": bool(args.tmp and os.path.exists(args.tmp)),
            "config": config,
            "metrics": metrics,
            "stderr_tail": tail_text(stderr_text),
            "repro": args.repro,
        }
        print(json.dumps(bundle, sort_keys=True))
    else:
        failure_bundle(
            tmp=args.tmp, config=config, metrics=metrics, stderr_text=stderr_text,
            repro=args.repro, reason=args.reason, root=args.root,
        )
    if args.cleanup and args.tmp and not keep_tmp_on_fail():
        shutil.rmtree(args.tmp, ignore_errors=True)
    return 0


if __name__ == "__main__":
    sys.exit(_main(sys.argv[1:]))
