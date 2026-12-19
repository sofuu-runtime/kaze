#!/usr/bin/env python3
"""uf2.py -- pack a flat firmware image into UF2 blocks.

The format is the one every UF2 bootloader (RP2040 boot ROM, picotool, generic
drag-and-drop flash tools) accepts:

  * 512-byte blocks, each carrying up to 256 payload bytes;
  * magic start 0x0A324655, magic end 0x0AB16F30, familyID at word 7;
  * block number / total blocks / payload size / target address in little endian.

    python3 targets/uf2.py <image.bin> <out.uf2> <target-addr> <family-id> [--verify]
"""
import struct
import sys

MAGIC0 = 0x0A324655
MAGIC1 = 0x9E5D5157
MAGIC_END = 0x0AB16F30
FLAG_FAMILY_ID = 0x00002000


def pack(data: bytes, base: int, family_id: int, payload: int = 256) -> bytes:
    out = bytearray()
    chunks = [data[i:i + payload] for i in range(0, len(data), payload)] or [b""]
    total = len(chunks)
    for idx, chunk in enumerate(chunks):
        padded = chunk + b"\x00" * (payload - len(chunk))
        header = struct.pack(
            "<IIIIIIII",
            MAGIC0,
            MAGIC1,
            FLAG_FAMILY_ID,
            base + idx * payload,
            payload,
            idx,
            total,
            family_id,
        )
        out += header + padded
        # 32-byte header + 476-byte payload field + 4-byte end magic = 512.
        out += b"\x00" * (476 - payload)
        out += struct.pack("<I", MAGIC_END)
    return bytes(out)


def verify(blob: bytes, base: int, family_id: int) -> bool:
    if len(blob) == 0 or len(blob) % 512 != 0:
        return False
    blocks = len(blob) // 512
    for i in range(blocks):
        blk = blob[i * 512:(i + 1) * 512]
        m0, m1, flags, addr, size, num, total, fam = struct.unpack("<IIIIIIII", blk[:32])
        end = struct.unpack("<I", blk[508:])[0]
        if any(blk[32 + size:508]):
            return False
        if (m0, m1, end) != (MAGIC0, MAGIC1, MAGIC_END):
            return False
        if not (flags & FLAG_FAMILY_ID) or fam != family_id:
            return False
        if size == 0 or size > 256 or num != i or total != blocks:
            return False
        if addr != base + i * 256:
            return False
    return True


def main(argv: list[str]) -> int:
    if len(argv) < 5:
        print(__doc__, file=sys.stderr)
        return 2
    src, dst = argv[1], argv[2]
    base = int(argv[3], 0)
    family = int(argv[4], 0)
    data = open(src, "rb").read()
    blob = pack(data, base, family)
    open(dst, "wb").write(blob)
    if "--verify" in argv:
        if not verify(blob, base, family):
            print("uf2: self-verification failed", file=sys.stderr)
            return 1
        readback = open(dst, "rb").read()
        if readback != blob:
            print("uf2: written file does not match the packed blocks", file=sys.stderr)
            return 1
    print("uf2: %s -> %s (%d payload bytes, %d blocks, family 0x%08x)" %
          (src, dst, len(data), len(blob) // 512, family))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
