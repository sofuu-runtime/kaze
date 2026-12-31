#!/usr/bin/env python3
"""Differential check of Plan 36 E3/E4 against CPython gzip/zlib/wave."""
import gzip
import io
import os
import subprocess
import sys
import tempfile
import wave
import zlib

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
KAZE = os.environ.get("KAZE", os.path.join(ROOT, "bin", "kaze"))


def info_lines(text: str):
    out = []
    cur = None
    for ln in text.splitlines():
        if ln.startswith("[info] "):
            if cur is not None:
                out.append(cur)
            cur = ln[7:]
        elif ln.startswith("[log] "):
            if cur is not None:
                out.append(cur)
            cur = ln[6:]
        elif cur is not None:
            if ln.strip() == "0" and cur != "":
                continue
            cur += "\n" + ln
    if cur is not None:
        out.append(cur)
    return out


def run_kaze(src: str) -> str:
    with tempfile.TemporaryDirectory() as td:
        path = os.path.join(td, "probe.kaze")
        with open(path, "w", encoding="utf-8") as fh:
            fh.write(src)
        proc = subprocess.run(
            [KAZE, "run", path],
            cwd=ROOT,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        if proc.returncode != 0:
            raise SystemExit(
                "ext_diff_e3e4: kaze run failed (%d)\n%s\n%s"
                % (proc.returncode, proc.stdout, proc.stderr)
            )
        return proc.stdout + proc.stderr


def parse_bytes(line: str):
    line = line.strip()
    if line == "":
        return b""
    return bytes(int(x) for x in line.split(",") if x != "")


def kaze_list(data: bytes) -> str:
    return "[" + ", ".join(str(b) for b in data) + "]"


HEX_HELPERS = r'''
action hex_bytes(bs: list) -> text:
    let out = ""
    let i = 0
    while i < len(bs) bounded 100000:
        if i > 0:
            out += ","
        out += ((bs)[i] otherwise 0)
        i += 1
    return out
'''


def check_compress() -> int:
    raw = b"hello-compress-hello-compress"
    py_gz = gzip.compress(raw, compresslevel=6)
    py_df = zlib.compress(raw, 6)
    src = '''needs log
use "%s/ext/compress/compress.kaze"
%s
action main() -> num:
    let raw = %s
    let gz = gzip_compress(raw, 6)
    log.info(hex_bytes(gz))
    let back = gzip_decompress(%s, 1024)
    log.info(hex_bytes(back))
    let df = deflate_compress(raw, 6)
    log.info(hex_bytes(df))
    let back2 = deflate_decompress(%s, 1024)
    log.info(hex_bytes(back2))
    return 0
''' % (
        ROOT.replace("\\", "/"),
        HEX_HELPERS,
        kaze_list(raw),
        kaze_list(py_gz),
        kaze_list(py_df),
    )
    lines = info_lines(run_kaze(src))
    if len(lines) < 4:
        print("compress: expected 4 log lines, got %r" % lines)
        return 1
    fails = 0
    kaze_gz = parse_bytes(lines[0])
    kaze_gz_back = parse_bytes(lines[1])
    kaze_df_back = parse_bytes(lines[3])
    try:
        if gzip.decompress(kaze_gz) != raw:
            print("compress: CPython gzip.decompress rejected Kaze gzip frame")
            fails += 1
    except Exception as exc:
        print("compress: CPython gzip.decompress failed: %s" % exc)
        fails += 1
    if kaze_gz_back != raw:
        print("compress: Kaze gzip_decompress mismatch vs CPython gzip.compress")
        fails += 1
    if kaze_df_back != raw:
        print("compress: Kaze deflate_decompress mismatch vs CPython zlib.compress")
        fails += 1
    try:
        if zlib.decompress(parse_bytes(lines[2])) != raw:
            print("compress: CPython zlib.decompress rejected Kaze deflate frame")
            fails += 1
    except Exception as exc:
        print("compress: CPython zlib.decompress failed: %s" % exc)
        fails += 1
    return fails


def check_media() -> int:
    pcm = bytes([0, 0, 10, 0, 20, 0, 30, 0])
    src = '''needs log, media
use "%s/ext/media/media.kaze"
%s
action main() -> num:
    let pcm = %s
    let wav = media_wav_encode(1, 8000, 16, pcm)
    log.info(hex_bytes(wav))
    let img_pix = [10, 20, 30, 40, 50, 60, 70, 80, 90, 100, 110, 120]
    let png = media_png_encode(2, 2, 3, img_pix)
    let img = media_png_decode(png)
    log.info((img).width)
    log.info((img).height)
    log.info((img).channels)
    return 0
''' % (ROOT.replace("\\", "/"), HEX_HELPERS, kaze_list(pcm))
    lines = info_lines(run_kaze(src))
    if len(lines) < 4:
        print("media: expected 4 log lines, got %r" % lines)
        return 1
    fails = 0
    wav_bytes = parse_bytes(lines[0])
    try:
        with wave.open(io.BytesIO(wav_bytes), "rb") as wf:
            if wf.getnchannels() != 1 or wf.getframerate() != 8000 or wf.getsampwidth() != 2:
                print("media: Python wave metadata mismatch")
                fails += 1
            if wf.readframes(wf.getnframes()) != pcm:
                print("media: Python wave PCM mismatch")
                fails += 1
    except Exception as exc:
        print("media: Python wave failed: %s" % exc)
        fails += 1
    if lines[1] != "2" or lines[2] != "2" or lines[3] not in ("3", "4"):
        print("media: PNG dimensions mismatch %r" % lines[1:])
        fails += 1
    return fails


def main() -> int:
    fails = 0
    fails += check_compress()
    fails += check_media()
    if fails:
        print("ext_diff_e3e4: %d failure(s)" % fails)
        return 1
    print("ext_diff_e3e4: gzip/deflate/wav/png match CPython")
    return 0


if __name__ == "__main__":
    sys.exit(main())
