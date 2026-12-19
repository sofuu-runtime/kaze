#!/usr/bin/env python3
"""Create a deterministic .tar.gz from a source tree for release artifacts.

Members are written in sorted order with a fixed mtime (SOURCE_DATE_EPOCH or
2026-01-01T00:00:00Z), uid/gid 0, and uname/gname "root". The gzip header
carries no timestamp or original filename, so identical inputs yield identical
SHA-256 digests on every host.
"""
import argparse
import gzip
import os
import sys
import tarfile

FIXED_MTIME = 1767225600  # 2026-01-01T00:00:00Z

SKIP_DIRS = {".git", "bin", "dist/release", "target", ".kaze-cache", "__pycache__"}


def include(rel):
    parts = rel.split("/")
    for i in range(1, len(parts) + 1):
        if "/".join(parts[:i]) in SKIP_DIRS or parts[:i][-1] in (".git", "__pycache__"):
            return False
    if rel.startswith("dist/package-manifests/pypi/dist/") or "kaze_lang.egg-info" in rel:
        return False
    return True


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--root", required=True)
    ap.add_argument("--version", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--prefix", required=True)
    args = ap.parse_args()

    root = os.path.abspath(args.root)
    files = []
    for dirpath, dirnames, filenames in os.walk(root):
        rel_dir = os.path.relpath(dirpath, root)
        if rel_dir == ".":
            rel_dir = ""
        dirnames[:] = sorted(
            d for d in dirnames if include((rel_dir + "/" + d).lstrip("/"))
        )
        for name in sorted(filenames):
            rel = (rel_dir + "/" + name).lstrip("/")
            if not include(rel):
                continue
            full = os.path.join(dirpath, name)
            if os.path.islink(full):
                continue
            files.append((rel, full))
    files.sort(key=lambda item: item[0])

    os.makedirs(os.path.dirname(os.path.abspath(args.out)), exist_ok=True)
    with open(args.out, "wb") as raw:
        with gzip.GzipFile(filename="", mode="wb", fileobj=raw, mtime=FIXED_MTIME, compresslevel=9) as gz:
            with tarfile.open(fileobj=gz, mode="w", format=tarfile.PAX_FORMAT) as tar:
                for rel, full in files:
                    st = os.stat(full)
                    info = tarfile.TarInfo(name=args.prefix + "/" + rel)
                    info.size = st.st_size
                    info.mtime = FIXED_MTIME
                    info.mode = 0o755 if (st.st_mode & 0o111) else 0o644
                    info.uid = 0
                    info.gid = 0
                    info.uname = "root"
                    info.gname = "root"
                    with open(full, "rb") as src:
                        tar.addfile(info, src)
    return 0


if __name__ == "__main__":
    sys.exit(main())
