#!/usr/bin/env python3
"""gen_fixtures.py -- regenerate the tiny wasm32 fixtures for `kaze run-wasm`.

Every fixture is a hand-encoded WebAssembly 1.0 binary with no external
dependency. Run from anywhere; files are written next to this script.
"""
import pathlib

OUT = pathlib.Path(__file__).resolve().parent


def leb(n: int) -> bytes:
    b = bytearray()
    while True:
        x = n & 0x7F
        n >>= 7
        if n:
            b.append(x | 0x80)
        else:
            b.append(x)
            break
    return bytes(b)


def section(sid: int, body: bytes) -> bytes:
    return bytes([sid]) + leb(len(body)) + body


def name(s: str) -> bytes:
    bb = s.encode("utf-8")
    return leb(len(bb)) + bb


TYPES_VOID = b"\x01\x60\x00\x00"  # one type: () -> ()
FUNCS_ONE = b"\x01\x00"          # one function of type 0
EXPORT_START = b"\x01" + name("_start") + b"\x00\x00"


def module(code_body: bytes, extra: bytes = b"") -> bytes:
    code = b"\x01" + leb(len(code_body)) + code_body
    return (b"\x00asm\x01\x00\x00\x00" + section(1, TYPES_VOID) + extra +
            section(3, FUNCS_ONE) + section(7, EXPORT_START) + section(10, code))


def main() -> None:
    # hello.wasm: pure compute, no imports, immediately returns.
    (OUT / "hello.wasm").write_bytes(module(b"\x00\x0b"))

    # compute.wasm: sum 1..10 in a local (unobservable but exercises fuel).
    # local decl: 2 x i32 (local 0 = i, local 1 = acc)
    body = bytearray(b"\x01\x02\x7f")
    body += b"\x41\x0a\x21\x00"          # i32.const 10; local.set 0
    body += b"\x03\x40"                  # loop
    body += b"\x20\x00\x41\x01\x6a\x21\x01"  # acc += i + 1
    body += b"\x20\x00\x41\x01\x6b\x22\x00"  # i = i - 1 (tee)
    body += b"\x0d\x00"                  # br_if 0 (loop while i != 0)
    body += b"\x0b"                      # end loop
    body += b"\x0b"                      # end func
    (OUT / "compute.wasm").write_bytes(module(bytes(body)))

    # loop.wasm: infinite loop (fuel exhaustion).
    (OUT / "loop.wasm").write_bytes(module(b"\x00\x03\x40\x0c\x00\x0b\x0b"))

    # import_foo.wasm: imports env.foo (unknown host import must be refused).
    imp_foo = b"\x01" + name("env") + name("foo") + b"\x00\x00"
    (OUT / "import_foo.wasm").write_bytes(module(b"\x00\x0b", section(2, imp_foo)))

    # import_wasi.wasm: imports wasi_snapshot_preview1.fd_write (WASI is off).
    imp_wasi = b"\x01" + name("wasi_snapshot_preview1") + name("fd_write") + b"\x00\x00"
    (OUT / "import_wasi.wasm").write_bytes(module(b"\x00\x0b", section(2, imp_wasi)))

    # mem8mb.wasm: declares 128 pages (8 MiB) of linear memory up front.
    mem = section(5, b"\x01\x00\x80\x01")
    raw = b"\x00asm\x01\x00\x00\x00" + section(1, TYPES_VOID) + section(3, FUNCS_ONE) + mem + \
        section(7, EXPORT_START) + section(10, b"\x01\x02\x00\x0b")
    (OUT / "mem8mb.wasm").write_bytes(raw)

    # not_wasm.wasm: plain text, for the magic-header diagnostic.
    (OUT / "not_wasm.wasm").write_bytes(b"this is not a wasm module\n")

    for p in sorted(OUT.glob("*.wasm")):
        print("%s %d bytes" % (p.name, p.stat().st_size))


if __name__ == "__main__":
    main()
