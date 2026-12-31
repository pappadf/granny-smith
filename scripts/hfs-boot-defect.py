#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) pappadf
"""Derive a damaged image from one that boots: what the recovery layer
(src/core/vfs/image_recover.c) and the volume wrapper have to make
bootable again.

Usage: hfs-boot-defect.py [--layout keep|bare|toast] [--damage A,B,...] <in> <out>

--layout keep    the image as it is (default)
--layout bare    its first HFS volume alone
--layout toast   that volume as Toast 3.5.7 lays out a disc rebuilt from
                 files: a Driver Descriptor Map of 512-byte blocks naming no
                 driver, a two-entry map, the volume at block 38 (which is
                 not on a 2048-byte boundary)

--damage, applied in this order whatever the order given:
  lk        the boot blocks' "LK" signature is zero, the rest intact
  boot      the boot blocks are all zero
  unbless   the volume names no System Folder (drFndrInfo[0] = 0)
  mdbsig    the volume header's "BD" signature is zero
  mdb       the volume header is all zero (its alternate is intact)
  driver    the driver partitions' contents are zero
  ddm       block 0 is zero
  map       the partition map is zero
  junk      an unknown 128-byte header is in front
  raw       every 2048-byte block is a raw 2352-byte Mode 1 sector
  tail      100 bytes are cut off the end
  half      the second half is cut off

Used by tests/integration/boot-defects."""

import argparse
import struct

BLK = 512
DAMAGE = ("lk", "boot", "unbless", "mdbsig", "mdb", "driver", "ddm", "map", "junk", "raw", "tail", "half")


def partitions(d) -> list[tuple[int, int, bytes]]:
    """(byte offset, byte length, type) of each entry of the partition map."""
    out = []
    if d[BLK : BLK + 2] != b"PM":
        return out
    for i in range(1, struct.unpack_from(">I", d, BLK + 4)[0] + 1):
        e = d[BLK * i : BLK * (i + 1)]
        if e[:2] == b"PM":
            start, blocks = struct.unpack_from(">II", e, 8)
            out.append((start * BLK, blocks * BLK, bytes(e[48:80]).split(b"\0")[0]))
    return out


def hfs_extent(d) -> tuple[int, int]:
    """Byte offset and length of the image's first HFS volume."""
    if d[BLK : BLK + 2] != b"PM":
        return 0, len(d)
    off, size = next((o, s) for o, s, t in partitions(d) if t == b"Apple_HFS")
    return off, min(size, len(d) - off)


def entry(n: int, start: int, blocks: int, name: bytes, kind: bytes) -> bytes:
    """One partition map entry."""
    e = struct.pack(">2sHIII32s32sIII", b"PM", 0, n, start, blocks, name, kind, 0, blocks, 0x13)
    return e.ljust(BLK, b"\0")


def raw_sectors(d) -> bytes:
    """Each 2048-byte block in its Mode 1 frame (the error-correction bytes left zero)."""
    d += bytes(-len(d) % 2048)
    sync = b"\0" + b"\xff" * 10 + b"\0"
    out = bytearray()
    for lba in range(len(d) // 2048):
        m, s, f = (lba + 150) // 4500, (lba + 150) // 75 % 60, (lba + 150) % 75
        bcd = bytes((v // 10 << 4) | v % 10 for v in (m, s, f))
        out += sync + bcd + b"\x01" + d[lba * 2048 : (lba + 1) * 2048] + bytes(288)
    return bytes(out)


def main() -> None:
    p = argparse.ArgumentParser()
    p.add_argument("--layout", choices=("keep", "bare", "toast"), default="keep")
    p.add_argument("--damage", default="")
    p.add_argument("src")
    p.add_argument("dst")
    a = p.parse_args()
    wanted = {x for x in a.damage.split(",") if x}
    if wanted - set(DAMAGE):
        p.error(f"unknown damage: {', '.join(sorted(wanted - set(DAMAGE)))}")
    with open(a.src, "rb") as f:
        d = bytearray(f.read())
    vol, size = hfs_extent(d)
    if a.layout != "keep":
        d = d[vol : vol + size]
        vol = 0
    if a.layout == "toast":
        ddm = struct.pack(">2sHIHHIH", b"ER", BLK, 38 + size // BLK, 0, 0, 0, 0).ljust(BLK, b"\0")
        front = ddm + entry(2, 1, 2, b"MRKS", b"Apple_partition_map")
        front += entry(2, 38, size // BLK, b"Toast 3.5.7 Partition", b"Apple_HFS")
        vol = 38 * BLK
        d = bytearray(front.ljust(vol, b"\0")) + d
    if "lk" in wanted:
        d[vol : vol + 2] = bytes(2)
    if "boot" in wanted:
        d[vol : vol + 1024] = bytes(1024)
    if "unbless" in wanted:
        d[vol + 1024 + 92 : vol + 1024 + 96] = bytes(4)
    if "mdbsig" in wanted:
        d[vol + 1024 : vol + 1026] = bytes(2)
    if "mdb" in wanted:
        d[vol + 1024 : vol + 1536] = bytes(BLK)
    if "driver" in wanted:
        for off, n, kind in partitions(d):
            if kind.startswith(b"Apple_Driver"):
                d[off : off + n] = bytes(n)
    if "ddm" in wanted:
        d[0:BLK] = bytes(BLK)
    if "map" in wanted:
        d[BLK : BLK * 64 if vol >= BLK * 64 else vol] = bytes(min(vol, BLK * 64) - BLK)
    if "junk" in wanted:
        d = bytearray(b"An unknown header".ljust(128, b"\x01")) + d
    if "raw" in wanted:
        d = raw_sectors(d)
    if "half" in wanted:
        d = d[: len(d) // 2 // BLK * BLK]
    if "tail" in wanted:
        d = d[:-100]
    with open(a.dst, "wb") as out:
        out.write(d)


if __name__ == "__main__":
    main()
