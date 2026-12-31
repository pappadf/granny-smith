#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) pappadf
"""gscheckpoint.py -- read a checkpoint through its index and compare guest state.

The one Python reader of the checkpoint format (the authoritative reader is
src/core/checkpoint.c).  Two tools use it: scripts/cmp-checkpoints.py, the
predecoded cores' differential oracle (two runs of one build), and
scripts/bench/ckptdiff.py (two builds).

The file is a header (signature, build id, kind, the offset and size of each
section), the description and files sections, the blocks, and an index of
parts: name, offset, size.  A part is the block of one object of the
machine, named by the object's path (checkpoint_blocks.h); blocks are found
through the index, never by position.  Every record in a part is size u64,
tag u32, encoding u8 and a payload, so a part is walked without knowing its
writer.
The description (what the machine is: a JSON tree of each object's
parameters, nested as the objects are) and the files (a ROM's bytes, by
content id) are compared by the callers as the parts are: decode_bytes
returns them as the pseudo-parts "(description)" and "(files)", with the
media's entries (each bay's "image" entry and the root's "ejected" list,
host bookkeeping) and the root's "clock" (the host's time when the machine
was booted, which no two runs share; the guest's clock is the RTC's block),
with the RTC entry's "seconds" that the clock gives it, split off as
"(media)".

Masked by diff_block, because they are not guest state:
  * 8-byte words that hold a host pointer in both files (a device's saved
    plain-data prefix stops at its first pointer, but a few blocks still
    carry one -- the floppy's drives save their tracks field by field,
    others do not -- and ASLR plus a different heap history make them differ between any two
    processes);
  * the 68040's MMUSR, which mirrors the last table walk (fast-path state);
  * optionally, the GSDisk driver's build stamp, which differs between two
    builds only.
The storage layer's parts (backing-file paths and delta ids) are skipped
whole by the callers: is_storage_block().

Self-test: python3 scripts/lib/gscheckpoint.py selftest
"""

import collections
import json
import re
import struct
import sys
import zlib

MAGIC = b"GSCHKPT4"
BUILD_ID_LEN = 20
# magic, build id, kind u8, flags u8 + 2 reserved, five u64 (description offset and
# size, files offset and size, index offset), index count u32, 4 reserved.
HEADER_FMT = "<B3xQQQQQII"
HEADER_LEN = 8 + BUILD_ID_LEN + struct.calcsize(HEADER_FMT)
# name (64, NUL-padded), offset u64, size u64, flags u32, 4 reserved.
INDEX_FMT = "<64sQQI4x"
INDEX_LEN = struct.calcsize(INDEX_FMT)

ENC_RAW, ENC_RLE = 0, 1


class CheckpointFormatError(ValueError):
    """The file is not a checkpoint this reader can walk."""


# One block: the part it belongs to, its ordinal in that part, its tag,
# "data", and the decoded payload.
Block = collections.namedtuple("Block", "part ordinal tag kind data")


def tag_hash(name):
    # checkpoint.c cp_tag_hash: FNV-1a over the block's name, 0 reserved.
    h = 2166136261
    for ch in name.encode():
        h = ((h ^ ch) * 16777619) & 0xFFFFFFFF
    return h or 1


# The media (host-side records of the disks, not guest state): the
# description's image entries and ejected list, each writable attached
# image's storage (the
# block of its bay's image object), and the files a consolidated checkpoint
# carries disks in (a read-only disk's "medium.<id>", an ejected one's
# "ejected.<i>").
MEDIA_PART = "(media)"


def is_storage_part(part, kind="data"):
    return (part == MEDIA_PART or part.endswith(".image")
            or (part == "(files)" and kind.startswith(("file:ejected.", "file:medium."))))

# The GSDisk driver's build stamp (__DATE__ __TIME__), as it appears in RAM.
BUILD_STAMP_RE = re.compile(rb"GSDisk build [A-Z][a-z]{2} [ \d]\d \d{4} \d\d:\d\d:\d\d")


def rle_decode(comp):
    # Runs of: mode u8 (1 = repeat one byte, else literal), count u32, payload.
    out = bytearray()
    ip = 0
    while ip < len(comp):
        m = comp[ip]
        c = struct.unpack_from("<I", comp, ip + 1)[0]
        ip += 5
        if m == 1:
            out += bytes([comp[ip]]) * c
            ip += 1
        else:
            out += comp[ip : ip + c]
            ip += c
    return bytes(out)


def read_sections(d, name="checkpoint"):
    """(description bytes, {file id: bytes}) of the checkpoint in `d`."""
    read_index(d, name)  # validates the header
    kind, doff, dsz, foff, fsz, ioff, count, _crc = struct.unpack_from(HEADER_FMT, d, 8 + BUILD_ID_LEN)
    files = {}
    i = foff
    try:
        while i < foff + fsz:
            il = struct.unpack_from("<I", d, i)[0]
            fid = d[i + 4 : i + 4 + il].decode()
            size = struct.unpack_from("<Q", d, i + 4 + il)[0]
            j = i + 4 + il + 8
            if j + size > foff + fsz:
                raise CheckpointFormatError("%s: file %s runs past the files section" % (name, fid))
            files[fid] = bytes(d[j : j + size])
            i = j + size
    except (struct.error, UnicodeDecodeError) as e:
        raise CheckpointFormatError("%s: corrupt files section (%s)" % (name, e))
    return bytes(d[doff : doff + dsz]), files


def read_index(d, name="checkpoint"):
    """[(part name, offset, size)] from the index of the checkpoint in `d`,
    in file order."""
    if d[:8] != MAGIC:
        raise CheckpointFormatError("%s: not a checkpoint this reader walks (%r)" % (name, d[:8]))
    if len(d) < HEADER_LEN:
        raise CheckpointFormatError("%s: too short for a header" % name)
    kind, doff, dsz, foff, fsz, ioff, count, _crc = struct.unpack_from(HEADER_FMT, d, 8 + BUILD_ID_LEN)
    if ioff + count * INDEX_LEN != len(d) or foff + fsz > ioff or doff + dsz > foff or doff < HEADER_LEN:
        raise CheckpointFormatError("%s: sections out of order or outside the file" % name)
    parts = []
    for i in range(count):
        pname, off, size, flags = struct.unpack_from(INDEX_FMT, d, ioff + i * INDEX_LEN)
        pname = pname.rstrip(b"\0").decode()
        if flags or off < foff + fsz or off + size > ioff:
            raise CheckpointFormatError("%s: corrupt index entry %d (%s)" % (name, i, pname))
        parts.append((pname, off, size))
    return sorted(parts, key=lambda p: p[1])


def split_description(desc, name="checkpoint"):
    """(machine, media) as canonical JSON bytes: the description without, and
    with only, its host-side facts -- each entry of class "image" (by path),
    the root's "ejected" list and its boot-time "clock" (and the RTC entry's
    "seconds", which is that clock)."""
    try:
        root = json.loads(desc.decode())
    except (UnicodeDecodeError, ValueError) as e:
        raise CheckpointFormatError("%s: corrupt description (%s)" % (name, e))
    if not isinstance(root, dict):
        raise CheckpointFormatError("%s: corrupt description" % name)
    params = root.get("params", {})
    media = {"images": {}, "ejected": params.pop("ejected", []), "clock": params.pop("clock", None)}

    def strip(node, path):
        kids = node.get("children", {})
        for k in list(kids):
            if kids[k].get("class") == "image":
                media["images"][path + "." + k] = kids.pop(k).get("params", {})
                continue
            if kids[k].get("class") == "rtc":
                kids[k].get("params", {}).pop("seconds", None)
            strip(kids[k], path + "." + k)

    strip(root, "machine")

    def canon(v):
        return json.dumps(v, sort_keys=True, separators=(",", ":")).encode()

    return canon(root), canon(media)


def decode_bytes(d, name="checkpoint"):
    """[Block] for every block of the checkpoint held in `d`: the description,
    each file, then part by part in file order."""
    desc, files = read_sections(d, name)
    machine, media = split_description(desc, name)
    out = [Block("(description)", 0, 0, "data", machine), Block(MEDIA_PART, 0, 0, "data", media)]
    for n, fid in enumerate(sorted(files)):
        out.append(Block("(files)", n, 0, "file:" + fid, files[fid]))
    for pname, off, size in read_index(d, name):
        i, end, n = off, off + size, 0
        try:
            while i < end:
                bsize, tag, enc = struct.unpack_from("<QIB", d, i)
                j = i + 13
                if enc == ENC_RAW:
                    data = bytes(d[j : j + bsize])
                    j += bsize
                elif enc == ENC_RLE:
                    cs = struct.unpack_from("<Q", d, j)[0]
                    j += 8
                    data = rle_decode(d[j : j + cs])
                    j += cs
                else:
                    raise CheckpointFormatError("%s: part %s block %d has encoding %d" % (name, pname, n, enc))
                if j > end or len(data) != bsize:
                    raise CheckpointFormatError("%s: part %s block %d runs past the part" % (name, pname, n))
                out.append(Block(pname, n, tag, "data", data))
                i = j
                n += 1
        except (struct.error, IndexError) as e:
            raise CheckpointFormatError("%s: part %s truncated or corrupt at %#x (%s)" % (name, pname, i, e))
    return out


def decode_blocks(path):
    """[Block] for every block of the checkpoint at `path`."""
    with open(path, "rb") as f:
        return decode_bytes(f.read(), path)


def block_name(b):
    # How a block is named in a report: its part and its ordinal there.
    return "%s#%d" % (b.part or "(unnamed)", b.ordinal)


def is_storage_block(b):
    # Host-side backing-file bookkeeping (instance paths, delta ids): not
    # guest state.  The guest-visible disk content is driven by the very
    # RAM/register timeline the callers compare.
    return is_storage_part(b.part, b.kind)


def looks_like_host_pointer(v):
    # User-space heap/stack addresses on 64-bit hosts (0x5xxx_xxxx_xxxx and
    # 0x7fxx_xxxx_xxxx are the common ranges); guest values never get there.
    return (1 << 40) <= v < (1 << 48)


def diff_block(part, da, db, mask_build_stamp=False):
    """Offsets where two same-identity, same-size blocks differ, masked."""
    # The 68040 MMU register file (the cpu part's second block, its prefix
    # up to the bus backlink: 40 bytes, 36 on wasm32): MMUSR at +0x1c
    # mirrors the LAST table walk (mmu040.c publishes it on every walk, not
    # only on PTEST), and which accesses walk depends on the fast-path fill
    # state, which the code-page marks change.  The guest only reads it from
    # a bus-error handler, where both executors walked the same faulting
    # address, so the word is not part of the timeline.
    mmusr = range(0x1C, 0x20) if (part == "cpu" and len(da) in (36, 40)) else range(0)
    stamps = [m.span() for m in BUILD_STAMP_RE.finditer(da)] if mask_build_stamp else []
    bad = []
    n = len(da)
    k = 0
    while k < n:
        if k in mmusr:
            k += 1
            continue
        if da[k] != db[k]:
            if any(lo <= k < hi for lo, hi in stamps):
                k += 1
                continue
            # Host pointers: 8-byte-aligned words pointer-shaped in both files.
            w = k & ~7
            if w + 8 <= n:
                va = struct.unpack_from("<Q", da, w)[0]
                vb = struct.unpack_from("<Q", db, w)[0]
                if looks_like_host_pointer(va) and looks_like_host_pointer(vb):
                    k = w + 8
                    continue
            bad.append(k)
        k += 1
    return bad


# --- self-test ---------------------------------------------------------------


def _data_block(tag, payload, rle=False):
    # Encode one data block the way checkpoint.c writes it.
    head = struct.pack("<QI", len(payload), tag)
    if not rle:
        return head + bytes([ENC_RAW]) + payload
    # One repeat run per byte value change: enough to exercise the decoder.
    runs = bytearray()
    k = 0
    while k < len(payload):
        e = k
        while e < len(payload) and payload[e] == payload[k]:
            e += 1
        runs += struct.pack("<BI", 1, e - k) + payload[k : k + 1]
        k = e
    return head + bytes([ENC_RLE]) + struct.pack("<Q", len(runs)) + bytes(runs)


def _image(parts, desc=b"", files=()):
    # parts: [(name, bytes)] -> a whole checkpoint, parts in that order,
    # after the description and the files [(id, bytes)].
    sect = bytearray()
    for fid, data in files:
        sect += struct.pack("<I", len(fid)) + fid.encode() + struct.pack("<Q", len(data)) + data
    blocks_off = HEADER_LEN + len(desc) + len(sect)
    body = bytearray()
    index = bytearray()
    for pname, data in parts:
        index += struct.pack(INDEX_FMT, pname.encode(), blocks_off + len(body), len(data), 0)
        body += data
    ioff = blocks_off + len(body)
    rest = bytes(desc + sect + body + index)
    head = MAGIC + b"\0" * BUILD_ID_LEN + struct.pack(
        HEADER_FMT, 1, HEADER_LEN, len(desc), HEADER_LEN + len(desc), len(sect), ioff, len(parts), zlib.crc32(rest))
    return head + rest


def selftest():
    ptr_a = struct.pack("<Q", 0x5555_1234_5678)
    ptr_b = struct.pack("<Q", 0x7FFF_8765_4321)
    cpu_a = b"\x11" * 0x1C + b"\xAA" * 4 + b"\x22" * 8
    cpu_b = b"\x11" * 0x1C + b"\xBB" * 4 + b"\x22" * 8
    ram_a = b"\0" * 64 + b"GSDisk build Nov 19 2026 10:00:00" + b"\0" * 7
    ram_b = b"\0" * 64 + b"GSDisk build Nov 20 2026 11:22:33" + b"\0" * 7

    def image(cpu, ptr, ram, guest):
        return _image([
            ("memory", _data_block(tag_hash("ram"), ram, rle=True)),
            ("cpu", _data_block(tag_hash("cpu"), b"\0" * 4) + _data_block(tag_hash("cpu"), cpu)),
            ("via1", _data_block(tag_hash("via"), ptr + guest)),
            ("machine.floppy.drive[0].image", _data_block(0, b"/tmp/a")),
        ], desc=json.dumps({"class": "machine", "params": {"model": "plus", "ejected": [{"source": "x"}]},
                            "children": {"floppy": {"children": {"drive[0]": {"children": {
                                "image": {"class": "image", "params": {"source": "/tmp/a"}}}}}}}}).encode(),
           files=[("rom-4-0", b"ROM!")])

    a = decode_bytes(image(cpu_a, ptr_a, ram_a, b"\1\2"), "a")
    b = decode_bytes(image(cpu_b, ptr_b, ram_b, b"\1\3"), "b")
    assert [x.kind for x in a] == ["data", "data", "file:rom-4-0", "data", "data", "data", "data", "data"], a
    assert a[0].part == "(description)" and b"plus" in a[0].data and b"/tmp/a" not in a[0].data
    assert a[2].data == b"ROM!"
    assert a[1].part == "(media)" and b"/tmp/a" in a[1].data and b'"x"' in a[1].data and is_storage_block(a[1])
    a, b = a[2:], b[2:]
    assert a[1].data == ram_a, "RLE decode"
    assert block_name(a[3]) == "cpu#1"
    assert is_storage_block(a[5]) and not is_storage_block(a[1])
    assert diff_block(a[3].part, a[3].data, b[3].data) == [], "MMUSR masked"
    assert diff_block(a[4].part, a[4].data, b[4].data) == [9], "host pointer masked, guest byte kept"
    assert diff_block(a[1].part, a[1].data, b[1].data) != [], "stamp kept by default"
    assert diff_block(a[1].part, a[1].data, b[1].data, mask_build_stamp=True) == []
    for bad, why in ((b"GSCHKPT2" + b"\0" * 100, "old format"),
                     (image(cpu_a, ptr_a, ram_a, b"\1\2")[:-3], "truncated index")):
        try:
            decode_bytes(bad, why)
            raise AssertionError(why + " accepted")
        except CheckpointFormatError:
            pass
    print("gscheckpoint selftest: ok")


if __name__ == "__main__":
    if sys.argv[1:] == ["selftest"]:
        selftest()
    else:
        sys.exit("usage: gscheckpoint.py selftest")
