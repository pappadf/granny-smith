#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) pappadf
"""transplant-part.py HOST DONOR PART OUT -- HOST with PART taken from DONOR.

OUT is HOST rewritten part by part, with the part named PART replaced by the
same part of DONOR (another checkpoint of the same build).  The file stays
well-formed -- the header, the index and every record's framing -- so a
restore that refuses it does so because the block does not fit the machine
HOST's description builds, which only the class's own check can tell."""

import os
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "..", "scripts", "lib"))
from gscheckpoint import BUILD_ID_LEN, _image, read_index, read_sections  # noqa: E402


def main():
    if len(sys.argv) != 5:
        sys.exit("usage: transplant-part.py HOST DONOR PART OUT")
    host, donor, part, out = sys.argv[1:]
    with open(host, "rb") as f:
        a = f.read()
    with open(donor, "rb") as f:
        b = f.read()
    desc, files = read_sections(a, host)
    theirs = {n: b[o : o + s] for n, o, s in read_index(b, donor)}
    if part not in theirs:
        sys.exit("%s: no part %s" % (donor, part))
    parts = [(n, theirs[part] if n == part else a[o : o + s]) for n, o, s in read_index(a, host)]
    img = bytearray(_image(parts, desc, list(files.items())))
    img[8 : 8 + BUILD_ID_LEN] = a[8 : 8 + BUILD_ID_LEN]  # the build that wrote HOST
    with open(out, "wb") as f:
        f.write(img)


if __name__ == "__main__":
    main()
