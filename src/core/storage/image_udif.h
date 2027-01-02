// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// image_udif.h
// Parser for the UDIF (Universal Disk Image Format) block map — the `.dmg`
// container Disk Copy 6.5 and later, and every modern `hdiutil`, produce.
//
// A UDIF image is a single-fork file: payload chunks first, then an XML
// property list, then a fixed 512-byte 'koly' trailer at EOF that points at
// both.  The plist's `resource-fork` → `blkx` array holds one Base64-encoded
// 'mish' block table per partition, each mapping sector runs of the decoded
// image to (possibly compressed) byte ranges of the data fork.
//
// This module is pure in-memory: the caller reads the trailer and the plist
// slice off the host file and supplies the data-fork bytes per chunk, exactly
// as image_ndif.c is driven.  All fields are big-endian, including on the
// PowerPC-era images this mostly exists to read.
//
// On-disk layout verified against a real Toast-mastered 1996 CD image
// (UDZO, version 4) — its 'koly' CRC-32 and every per-table 'mish' CRC-32
// reproduce exactly — and cross-checked with Jonathan Levin's "Demystifying
// the DMG File Format", dmg2img and libdmg-hfsplus.
//
// NB: this is UDIF's 40-byte 'mish' chunk entry with 32-bit type codes — NOT
// the classic Disk Copy 6.x NDIF 'bcem' map in image_ndif.h.  Encrypted
// ('encrcdsa') and multi-segment (`.dmgpart`) images are rejected, not
// misread.

#ifndef GS_IMAGE_UDIF_H
#define GS_IMAGE_UDIF_H

#include "source.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Every UDIF image ends with exactly this many trailer bytes.
#define UDIF_TRAILER_SIZE 512
#define UDIF_SECTOR_SIZE  512u

// Chunk entry types (mish `EntryType`).  The high-bit codes are compressors.
#define UDIF_CHUNK_ZERO    0x00000000u // zero-fill; no data-fork bytes
#define UDIF_CHUNK_RAW     0x00000001u // uncompressed copy
#define UDIF_CHUNK_IGNORE  0x00000002u // unallocated; reads as zeros
#define UDIF_CHUNK_ADC     0x80000004u // Apple Data Compression (UDCO)
#define UDIF_CHUNK_ZLIB    0x80000005u // zlib / DEFLATE (UDZO)
#define UDIF_CHUNK_BZ2     0x80000006u // bzip2 (UDBZ)
#define UDIF_CHUNK_LZFSE   0x80000007u // LZFSE (ULFO)
#define UDIF_CHUNK_LZMA    0x80000008u // LZMA in an xz container (ULMO)
#define UDIF_CHUNK_COMMENT 0x7FFFFFFEu // "+beg"/"+end" marker; no blocks
#define UDIF_CHUNK_END     0xFFFFFFFFu // terminator

// Checksum type code used by both the trailer and each block table.
#define UDIF_CHECKSUM_NONE  0u
#define UDIF_CHECKSUM_CRC32 2u

// The 'koly' trailer, reduced to the fields a reader needs.
typedef struct {
    uint64_t data_fork_offset; // where the chunk payload starts (usually 0)
    uint64_t data_fork_length; // its length in bytes
    uint64_t xml_offset; // property-list offset
    uint64_t xml_length; // property-list length
    uint64_t sectors; // decoded image size, in 512-byte sectors
    uint32_t segment_count; // >1 means a multi-part image (rejected)
    uint32_t checksum_type; // UDIF_CHECKSUM_* over the *compressed* data fork
    uint32_t checksum; // the CRC-32 itself, when checksum_type is CRC32
} udif_trailer_t;

// One decoded chunk entry.  `sector` is relative to the owning table's
// `base_sector` — the single easiest thing to get wrong in this format.
typedef struct {
    uint32_t type; // UDIF_CHUNK_*
    uint64_t sector; // start sector within the table
    uint64_t count; // number of sectors this chunk covers
    uint64_t offset; // byte offset of stored data in the data fork
    uint64_t length; // stored byte length (0 for zero-fill / ignored)
} udif_chunk_t;

// One 'mish' block table — one partition of the decoded image.
typedef struct {
    char name[64]; // plist entry name, e.g. "Apple_HFS : 3"
    uint64_t base_sector; // absolute start sector of this table
    uint64_t sectors; // sectors it covers
    uint32_t checksum_type; // UDIF_CHECKSUM_* over this table's decoded bytes
    uint32_t checksum; // the CRC-32 itself
    size_t n_chunks; // usable chunks (terminator dropped)
    udif_chunk_t *chunks; // n_chunks entries
} udif_table_t;

// The whole block map.  Free with udif_map_free().
typedef struct {
    uint64_t sectors; // highest base_sector + sectors across all tables
    size_t n_tables;
    udif_table_t *tables;
} udif_map_t;

// True if `trailer` (the last UDIF_TRAILER_SIZE bytes of a host file) is a
// 'koly' trailer this reader understands — used for format detection.
bool udif_detect(const uint8_t *trailer, size_t len);

// Parse the 'koly' trailer.  Returns 0 and fills *out, or a negative errno:
// -EINVAL for a bad or unsupported trailer, -ENOTSUP for a multi-segment image,
// -EFBIG for an image of more than 2^32 sectors (more than storage can open).
int udif_parse_trailer(const uint8_t *trailer, size_t len, udif_trailer_t *out);

// Parse the `blkx` block tables out of the XML property list.  Returns 0 and
// sets *out (caller frees via udif_map_free), or a negative errno.
int udif_parse_blkx(const uint8_t *xml, size_t xml_len, udif_map_t **out);

void udif_map_free(udif_map_t *m);

// The character data of the element after `<key>key</key>` in the plist
// slice [xml, xml + len), with &lt; &gt; &amp; unescaped, into `dst`
// (truncated to `cap` - 1 bytes and NUL-terminated).  True when the key is
// in the slice.  The one key lookup for the block map's table names and the
// gs-* keys udif_writer.h adds.
bool udif_plist_value(const char *xml, size_t len, const char *key, char *dst, size_t cap);

// Where chunk `c` of table `tb` sits: its first decoded sector on the disk
// (*out_sector) and its stored bytes' absolute offset in the file
// (*in_off = DataForkOffset + the chunk's offset).  -EINVAL when it does
// not fit: its sectors past the image's end, or (a chunk with stored bytes)
// its bytes outside the data fork.  The one placement rule for every reader
// of the block map (the in-place opener, verify).  Checked wrap-safe.
int udif_chunk_place(const udif_trailer_t *tr, const udif_table_t *tb, const udif_chunk_t *c, uint64_t *out_sector,
                     uint64_t *in_off);

// A walk of a UDIF map's chunks, each placed by udif_chunk_place: the one
// table x chunk loop under the in-place opener, udif_verify and udif_info,
// so every reader checks a chunk's bounds the same way.
typedef struct {
    const udif_trailer_t *tr;
    const udif_map_t *map;
    size_t t, t_end, i; // the table walked and where the walk stops; the next chunk in it
    // The current chunk (after udif_iter_next answered 1 or -EINVAL)
    const udif_table_t *table;
    const udif_chunk_t *chunk;
    uint64_t out_sector, in_off; // its placement (valid when it is placed)
} udif_iter_t;

// Start a walk of every table's chunks (`table` UDIF_ALL_TABLES), or of one
// table's.
#define UDIF_ALL_TABLES SIZE_MAX
void udif_iter_init(udif_iter_t *it, const udif_trailer_t *tr, const udif_map_t *map, size_t table);

// The next chunk: 1 with it->chunk placed, 0 at the end, or -EINVAL for a
// chunk that lies outside the image or the data fork (it->chunk is that
// chunk; the walk can go on past it).
int udif_iter_next(udif_iter_t *it);

// The codec (codec.h) a compressed chunk type is coded with -- ADC, zlib,
// bzip2, LZFSE or xz -- or a negative errno for a type that is not a compressed chunk.
int udif_chunk_codec(uint32_t type);

// Decode one chunk: `src`/`src_len` are the stored data-fork bytes, `dst`/
// `dst_len` the output (must be >= chunk->count * 512).  Handles ZERO,
// IGNORE, RAW and every compressed type (udif_chunk_codec).  0 on success;
// -ENOTSUP for a stream using a codec feature not implemented (a randomised
// bzip2 block, an xz filter other than LZMA2), -ENOMEM, -EIO for a stream
// that does not decode or decodes to other than count * 512 bytes (corrupt
// data: codec_errno), or -EINVAL for bad arguments or an unknown chunk type.
int udif_decode_chunk(const udif_chunk_t *chunk, const uint8_t *src, size_t src_len, uint8_t *dst, size_t dst_len);

// A table's decoded bytes are checked against udif_table_t::checksum with
// codec_crc32 (codec.h), the polynomial UDIF uses; chunks of type
// UDIF_CHUNK_IGNORE are excluded from that running total.

// === On-disk layout ==========================================================
//
// The 'koly' trailer and 'mish' block table, every field offset once, for
// the reader (image_udif.c) and the writer (udif_writer.c).  All fields are
// big-endian.

// 'koly' trailer field offsets.  The 128-byte checksum blob at 0x58 is why
// XMLOffset lands at 0xD8 and not, as a naive count of the struct members
// suggests, earlier.
#define KOLY_OFF_SIGNATURE     0x00
#define KOLY_OFF_VERSION       0x04
#define KOLY_OFF_HEADER_SIZE   0x08
#define KOLY_OFF_FLAGS         0x0C
#define KOLY_OFF_RUNNING       0x10
#define KOLY_OFF_DATA_OFFSET   0x18
#define KOLY_OFF_DATA_LENGTH   0x20
#define KOLY_OFF_RSRC_OFFSET   0x28
#define KOLY_OFF_RSRC_LENGTH   0x30
#define KOLY_OFF_SEGMENT_NUM   0x38
#define KOLY_OFF_SEGMENT_COUNT 0x3C
#define KOLY_OFF_SEGMENT_ID    0x40 // 16-byte UUID
#define KOLY_OFF_CHECKSUM_TYPE 0x50 // data-fork checksum
#define KOLY_OFF_CHECKSUM_BITS 0x54
#define KOLY_OFF_CHECKSUM      0x58
#define KOLY_OFF_XML_OFFSET    0xD8
#define KOLY_OFF_XML_LENGTH    0xE0
#define KOLY_OFF_MASTER_TYPE   0x160 // master checksum over the block tables'
#define KOLY_OFF_MASTER_BITS   0x164
#define KOLY_OFF_MASTER        0x168
#define KOLY_OFF_VARIANT       0x1E8
#define KOLY_OFF_SECTORS       0x1EC

// The trailer is exactly 512 bytes, so a mistyped offset is a read past its
// end — catch that at compile time instead of at decode time.
_Static_assert(KOLY_OFF_XML_LENGTH + 8 <= UDIF_TRAILER_SIZE, "koly offset outside the trailer");
_Static_assert(KOLY_OFF_SECTORS + 8 <= UDIF_TRAILER_SIZE, "koly offset outside the trailer");

// 'mish' block-table field offsets.
#define MISH_OFF_SIGNATURE     0x00
#define MISH_OFF_VERSION       0x04
#define MISH_OFF_SECTOR        0x08
#define MISH_OFF_SECTOR_COUNT  0x10
#define MISH_OFF_DATA_OFFSET   0x18
#define MISH_OFF_BUFFERS       0x20 // sectors of decode buffer a reader needs
#define MISH_OFF_DESCRIPTOR    0x24 // the blkx resource ID
#define MISH_OFF_CHECKSUM_TYPE 0x40
#define MISH_OFF_CHECKSUM_BITS 0x44
#define MISH_OFF_CHECKSUM      0x48
#define MISH_OFF_CHUNK_COUNT   0xC8
#define MISH_HEADER_SIZE       0xCC // chunk entries start here
#define MISH_ENTRY_SIZE        40

// Field offsets within one 40-byte chunk entry.
#define MISH_ENTRY_OFF_TYPE   0x00
#define MISH_ENTRY_OFF_SECTOR 0x08
#define MISH_ENTRY_OFF_COUNT  0x10
#define MISH_ENTRY_OFF_OFFSET 0x18
#define MISH_ENTRY_OFF_LENGTH 0x20

// Only version 4 trailers and version 1 block tables were ever written.
#define KOLY_VERSION 4
#define MISH_VERSION 1

#define KOLY_SIGNATURE_STR "koly"
#define MISH_SIGNATURE     0x6D697368u // 'mish'

// === The decoded image as a source (image_chunkmap.h) ======================

// The decoded image of a UDIF file (trailer, XML block map and payload all in
// `data`).  NULL with *err when it is not UDIF or cannot be read.
source_t *udif_source_open(source_t *data, int *err);

// Like udif_source_open, with an explicit bound on a decoded chunk (0: the
// in-place bound below for a foreign image, none for one this emulator
// wrote).  A converter that streams every chunk once passes a large bound.
source_t *udif_source_open_bounded(source_t *data, size_t max_chunk, int *err);

// The bound on a decoded chunk a foreign UDIF is opened in place with:
// every read of a chunk the cache does not hold decodes it whole, so a 64 MB
// chunk would cost 64 MB per miss.  Larger-chunked images are refused (-EFBIG); importing one
// re-chunks it.  Default UDIF_INPLACE_MAX_CHUNK_DEFAULT; files.udif_max_chunk_kb.
#define UDIF_INPLACE_MAX_CHUNK_DEFAULT (4u * 1024u * 1024u)
size_t udif_inplace_max_chunk(void);
void udif_set_inplace_max_chunk(size_t bytes);

// Read a UDIF file's trailer, property list and block map: the one load
// sequence under udif_source_open, udif_verify and udif_info.  Returns 0 with
// *tr and *map set (free with udif_map_free) and, when `xml` is not NULL, the
// property list in *xml (NUL-terminated, *xml_len bytes before the NUL; the
// caller frees it).  On failure a negative errno, nothing to free, and *why
// (if not NULL) a sentence naming the step that failed -- left NULL when
// `data` simply has no UDIF trailer (UDIF_NO_TRAILER says that).  A read
// failure is -EIO, an allocation failure -ENOMEM.
#define UDIF_NO_TRAILER "not a UDIF image (no usable 'koly' trailer)"
int udif_load(source_t *data, udif_trailer_t *tr, char **xml, size_t *xml_len, udif_map_t **map, const char **why);

// True when a UDIF property list carries the gs-profile key: an image this
// emulator wrote (udif_writer.h).
bool udif_xml_is_gs_profile(const char *xml, size_t len);

// How much of a file's end is searched for the trailer.
#define UDIF_TAIL_SCAN (64u * 1024u)

// The 'koly' trailer in `tail`, the last `len` bytes of a file of `size`
// bytes: at its end, or before bytes something added after it.  NULL when the
// file is no UDIF.
const uint8_t *udif_find_trailer(const uint8_t *tail, size_t len, uint64_t size);

// The format registry's row (format_registry.h).
struct format;
extern const struct format udif_format;

#endif // GS_IMAGE_UDIF_H
