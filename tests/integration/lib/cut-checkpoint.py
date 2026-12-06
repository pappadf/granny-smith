#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) pappadf
"""cut-checkpoint.py FILE [BYTES] -- cut a checkpoint's last part short.

The last part written with at least BYTES (default 8) in it is made BYTES
shorter in the file's index, so its last block runs past the part's end (an
object whose block is empty -- a bay with nothing in it -- is passed over).  The header
and the index stay well-formed -- a file merely truncated loses its index,
its tail, and is refused at open -- so the damage is found by the restore's
framing check, which walks every record of every part before anything is
touched."""

import os
import struct
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "..", "scripts", "lib"))
from gscheckpoint import BUILD_ID_LEN, HEADER_FMT, INDEX_FMT, INDEX_LEN, read_index  # noqa: E402


def main():
    if len(sys.argv) not in (2, 3):
        sys.exit("usage: cut-checkpoint.py FILE [BYTES]")
    path, by = sys.argv[1], int(sys.argv[2]) if len(sys.argv) == 3 else 8
    with open(path, "rb") as f:
        d = bytearray(f.read())
    parts = [p for p in read_index(bytes(d), path) if p[2] >= by]
    if not parts:
        sys.exit("%s: no part to cut" % path)
    last = parts[-1]
    ioff, count = struct.unpack_from(HEADER_FMT, d, 8 + BUILD_ID_LEN)[5:7]
    for i in range(count):
        at = ioff + i * INDEX_LEN
        name, off, size, flags = struct.unpack_from(INDEX_FMT, d, at)
        if off == last[1] and size == last[2] and size >= by:
            struct.pack_into(INDEX_FMT, d, at, name, off, size - by, flags)
            with open(path, "wb") as f:
                f.write(d)
            return
    sys.exit("%s: no part to cut" % path)


if __name__ == "__main__":
    main()
