# DiskCopy 4.2 Image Format

DiskCopy 4.2 is a disk image format created by Apple for duplicating
and distributing 3.5" floppy disks on the Macintosh. The format stores
a complete block-level copy of a floppy disk along with optional tag
data and checksums for integrity verification.

All multi-byte integers are stored in big-endian (Motorola) byte order.

This format's successor is Apple's second-generation NDIF container, introduced
with Disk Copy 6.0 ([ndif.md](ndif.md) §1.1); the single-file wrappers used to
move a DiskCopy image between machines are
[applesingle-appledouble.md](applesingle-appledouble.md), and the floppy media
the image copies are described in [iwm-floppy.md](../hardware/iwm-floppy.md)
§4 (GCR) and [swim.md](../hardware/swim.md) §§14–15 (GCR and MFM).

## 1. Supported Disk Sizes

| Format  | Blocks | Data Bytes | Tag Bytes | Encoding     |
|---------|--------|------------|-----------|--------------|
| 400K    |    800 |    409,600 |     9,600 | GCR CLV ssdd |
| 800K    |  1,600 |    819,200 |    19,200 | GCR CLV dsdd |
| 720K    |  1,440 |    737,280 |         0 | MFM CAV dsdd |
| 1440K   |  2,880 |  1,474,560 |         0 | MFM CAV dshd |

GCR-encoded disks (400K and 800K) carry 12 bytes of tag data per sector.
MFM-encoded disks (720K and 1440K) have no tag data.

## 2. File Layout

A DiskCopy 4.2 file consists of three contiguous regions with no padding
or alignment gaps between them:

```
Offset   Length         Contents
──────   ──────         ────────
0        84 bytes       Header
84       dataSize       User data (block contents)
84+dataSize  tagSize    Tag data (if present)
```

Total file size is always exactly `84 + dataSize + tagSize`.

## 3. Header (84 bytes)

| Offset | Size    | Name         | Description                                                                                      |
|--------|---------|--------------|--------------------------------------------------------------------------------------------------|
| +0     | 64      | diskName     | Pascal string: first byte is the character count (0–63), followed by the name, zero-padded to 64 bytes total. |
| +64    | 4       | dataSize     | Number of bytes of user data (512 bytes per block × number of blocks).                           |
| +68    | 4       | tagSize      | Number of bytes of tag data (12 bytes per sector × number of sectors), or zero if none.          |
| +72    | 4       | dataChecksum | Checksum computed over the entire user data region.                                              |
| +76    | 4       | tagChecksum  | Checksum computed over the tag data region (see note below). Zero if tagSize is zero.            |
| +80    | 1       | diskFormat   | Disk format code: 0 = 400K, 1 = 800K, 2 = 720K, 3 = 1440K.                                     |
| +81    | 1       | formatByte   | Low-level format identifier (see below).                                                         |
| +82    | 2       | magic        | Format signature. Must be `0x0100`. If this value is different, the file is not DiskCopy 4.2.    |

### 3.1 diskName

The name field is a classic Pascal string occupying a fixed 64-byte area.
Byte 0 holds the length (0–63). Bytes 1 through length hold the disk name in
the original Macintosh character encoding. Remaining bytes through offset 63
are zero.

### 3.2 formatByte

This byte echoes the low-level format tag written to the disk media (the
format byte of each GCR sector's address field):

| Value  | Meaning                                                                  |
|--------|--------------------------------------------------------------------------|
| `0x02` | 400K (single-sided) Macintosh GCR disk, as the Mac formats one           |
| `0x12` | 400K Macintosh GCR disk, as DiskCopy writes the header                   |
| `0x22` | 800K Macintosh GCR disk (also used by DiskCopy for non-800K Apple II disks) |
| `0x24` | 800K Apple II GCR disk                                                   |

DiskCopy is inconsistent about this field for Apple II images. It sometimes
writes `0x22` for disks that are logically Apple II format.

Both 400K values occur on real Macintosh media, and the Mac's floppy driver
accepts either (`0x02` and `0x12` both mean a 400K disk; `0x22` 800K, `0x24`
ProDOS). The header byte and the media byte of one disk can therefore
differ: DiskCopy writes `0x12` in the header of a 400K disk whose sectors
may carry `0x02`.

### 3.3 magic (private field)

The two-byte field at offset +82 must contain `0x0100` (big-endian). This
serves as the format version signature. Files with a different value here
are either corrupt or use a different (incompatible) format revision.

## 4. User Data

Starting at file offset 84, this region contains the raw 512-byte blocks of
the disk in sequential order from block 0 through the last block. The total
size equals the `dataSize` field in the header.

For a bootable Macintosh disk, block 0 begins with the boot block signature
bytes `0x4C 0x4B` ("LK"), and the HFS Master Directory Block at block 2
begins with `0x42 0x44` ("BD" — the HFS MDB signature `0x4244`).

## 5. Tag Data

Immediately following the user data, this region contains 12 bytes of tag
(scavenger) data per sector, in sequential sector order. Tag data is a
feature of the Sony GCR floppy controller used in the original Macintosh and
is only present for 400K and 800K disk images. For 720K and 1440K MFM disks,
the `tagSize` header field is zero and this region is absent.

Even when tag bytes are all zeroes (as is typical for Apple II disks and many
Macintosh disks), the tag data region is still present in 400K and 800K
images and its size is still reflected in `tagSize`.

Each 12-byte tag entry contains filesystem metadata that the Macintosh file
system originally used for scavenging (recovery). The structure of a tag
entry is:

| Offset | Size | Field           |
|--------|------|-----------------|
| +0     | 4    | File number     |
| +4     | 2    | Flags/attributes|
| +6     | 2    | Logical block   |
| +8     | 4    | Timestamp       |

Modern tools generally ignore this data but preserve it for round-trip
fidelity.

## 6. Checksum Algorithm

DiskCopy uses a simple 32-bit checksum computed over the data interpreted as
a sequence of big-endian 16-bit words. The algorithm is:

1. Initialize a 32-bit accumulator to zero.
2. For each consecutive 16-bit word in the data (big-endian byte order):
   a. Add the word to the accumulator (unsigned 32-bit addition, discarding
      overflow beyond bit 31).
   b. Rotate the entire 32-bit accumulator right by one bit, wrapping bit 0
      into bit 31.
3. The final accumulator value is the checksum.

In pseudocode:

```
checksum = 0
for i = 0 to length-1 step 2:
    word = (data[i] << 8) | data[i+1]
    checksum = (checksum + word) mod 2^32
    bit0 = checksum & 1
    checksum = (checksum >> 1) | (bit0 << 31)
return checksum
```

The data checksum (`dataChecksum`) is computed over the entire user data
region — all `dataSize` bytes, starting from file offset 84.

### 6.1 Tag Checksum Quirk

The FTN specification states that the tag checksum covers "all the tag data."
However, DiskCopy actually **skips the first block's tag** (12 bytes on a
floppy) when computing the tag checksum. The checksum is calculated over
bytes 12 through `tagSize - 1` of the tag data region, not from byte 0. This
is an undocumented implementation detail confirmed by verifying checksums
against images produced by DiskCopy itself. A ProFile image
([below](#7-profile-hard-disk-images)) skips its first block's 20-byte tag the
same way: the tag checksum of a real ProFile image matches only with a
20-byte skip.

If `tagSize` is zero, `tagChecksum` is zero.

## 7. ProFile Hard-Disk Images

Lisa hard disks (ProFile, Widget) are also kept in this container, though
DiskCopy itself never wrote them: it is the format LisaEm stores a ProFile <!-- lint-allow: LisaEm -->
in, and Granny Smith reads it for compatibility with those images. A ProFile block is 532 bytes: a 20-byte
tag and 512 bytes of data. The image splits each block the same way a
floppy image does — the 512 data bytes into the user-data region, the tag
into the tag region — with **20** tag bytes per block instead of 12:

```
Offset             Size            Content
0                  84              Header
84                 blocks × 512    User data, logical block order
84 + blocks × 512  blocks × 20     Tags, logical block order
```

The blocks are stored in the Lisa OS's **logical** order, not the drive's.
The OS ProFile driver lays logical blocks onto the drive with a 5:1
interleave inside each group of 16: logical block `16g + n` lives at drive
block `16g + (5n mod 16)`. Reading the image as a drive therefore takes
drive block `16g + k` from logical block `16g + (13k mod 16)` (13 is the
inverse of 5 mod 16). The mapping was confirmed by comparing two pairs of
images of the same installed disks, one pair in each order: 3,076 and
5,160 distinct blocks matched with no contradiction.

| Drive block (mod 16) | 0 | 1  | 2  | 3 | 4 | 5 | 6  | 7  | 8 | 9 | 10 | 11 | 12 | 13 | 14 | 15 |
|----------------------|---|----|----|---|---|---|----|----|---|---|----|----|----|----|----|----|
| Logical block        | 0 | 13 | 10 | 7 | 4 | 1 | 14 | 11 | 8 | 5 | 2  | 15 | 12 | 9  | 6  | 3  |

The header fields carry no reliable marker of this variant. `dataSize` is
the disk's size (19,456 blocks for a 10 MB ProFile, 81,920 for a 40 MB
one), outside the four floppy sizes; `diskName` and `formatByte` are
whatever the writing tool chose, and so is `diskFormat` (a real ProFile
image carries `0x5D`, outside 0–3). What identifies the variant is the
geometry: `tagSize` is exactly `dataSize / 512 × 20` and the block count is
a whole number of 16-block interleave groups. No floppy image matches, since
floppy tags are 12 bytes or absent.

## 8. Identifying a DiskCopy 4.2 File

A file can be identified as DiskCopy 4.2 by checking:

1. The 2-byte magic field at offset +82 equals `0x0100`.
2. The `dataSize` field at offset +64 is one of the four expected values
   (409600, 819200, 737280, or 1474560) — or, for a ProFile image, a
   multiple of 16 × 512 with `tagSize` equal to `dataSize / 512 × 20`.
3. `tagSize` is 0 or one tag per block: `dataSize / 512 × 12` (× 20 for a
   ProFile image).
4. The name's length byte (offset 0) is at most 63.
5. Total file size equals `84 + dataSize + tagSize`.

For a floppy-sized image the `diskFormat` byte at offset +80 is also in the
range 0–3, but it is no test: a ProFile image carries an arbitrary value
there. Granny Smith applies checks 1–4, and accepts a file longer than
`84 + dataSize + tagSize` (some tools pad; it logs the excess) — every
DiskCopy image in its test corpus is exactly that size.

Optionally, verify the `dataChecksum` against a freshly computed checksum of
the user data region.

## 9. Resource Fork

On a Macintosh HFS filesystem, DiskCopy files have type `dImg` and creator
`dCpy`. The resource fork typically contains `vers` resources listing version
information and checksums, visible through the Finder's "Get Info" dialog.
The resource fork is not required to read or use the image; all essential data
is in the data fork.

When transferred to an Apple II via the GS/OS HFS FST, the file receives
ProDOS file type `$E0` and auxiliary type `$0005`. The binary format of the
data fork is identical regardless of the host platform.

## 10. Open questions

- Why DiskCopy skips the first block's tag in the tag checksum (§6.1) is not documented; the rule is established only from images DiskCopy produced.

## References

- Apple II File Type Note $E0/$0005, "DiskCopy disk image" — Matt Deatherage,
  Dave Lyons & Steve Christensen, May 1992
- Inside Macintosh: Devices (Sony Driver chapter, tag byte format)
