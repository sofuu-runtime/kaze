#!/usr/bin/env python3
"""In-process MQTT 3.1.1 peer for Plan 39 live tests.

Speaks CONNECT/CONNACK, QoS 0 PUBLISH, PINGREQ/PINGRESP, and DISCONNECT.
Binds 127.0.0.1 on an ephemeral port and prints the port on stdout.
Nothing is downloaded.
"""
from __future__ import annotations

import argparse
import socket
import sys


def read_exact(conn: socket.socket, n: int) -> bytes:
    buf = bytearray()
    while len(buf) < n:
        chunk = conn.recv(n - len(buf))
        if not chunk:
            raise ConnectionError("short read")
        buf.extend(chunk)
    return bytes(buf)


def read_remaining(conn: socket.socket) -> int:
    value = 0
    mul = 1
    for _ in range(4):
        b = read_exact(conn, 1)[0]
        value += (b & 0x7F) * mul
        if (b & 0x80) == 0:
            return value
        mul *= 128
    raise ValueError("remaining length overflow")


def handle(conn: socket.socket) -> None:
    conn.settimeout(5.0)
    hdr = read_exact(conn, 1)[0]
    if hdr != 0x10:
        raise ValueError("expected CONNECT")
    rem = read_remaining(conn)
    read_exact(conn, rem)
    conn.sendall(bytes([0x20, 0x02, 0x00, 0x00]))
    while True:
        try:
            hdr = read_exact(conn, 1)[0]
        except (ConnectionError, socket.timeout, OSError):
            return
        rem = read_remaining(conn)
        payload = read_exact(conn, rem) if rem else b""
        kind = hdr & 0xF0
        if kind == 0x30:
            continue
        if hdr == 0xC0 and rem == 0:
            conn.sendall(bytes([0xD0, 0x00]))
            continue
        if hdr == 0xE0:
            return
        # Unknown packets are ignored so a live suite stays fail-closed on
        # protocol errors at the client, not at this peer.
        _ = payload


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--host", default="127.0.0.1")
    ap.add_argument("--port", type=int, default=0)
    ap.add_argument("--port-file", default="")
    args = ap.parse_args()
    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind((args.host, args.port))
    srv.listen(8)
    port = srv.getsockname()[1]
    sys.stdout.write("%d\n" % port)
    sys.stdout.flush()
    if args.port_file:
        with open(args.port_file, "w", encoding="utf-8") as fh:
            fh.write("%d\n" % port)
            fh.flush()
    try:
        while True:
            conn, _addr = srv.accept()
            try:
                handle(conn)
            except Exception:
                pass
            finally:
                conn.close()
    except KeyboardInterrupt:
        return 0
    finally:
        srv.close()


if __name__ == "__main__":
    raise SystemExit(main())
