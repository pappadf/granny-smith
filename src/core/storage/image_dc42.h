// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// image_dc42.h
// DiskCopy 4.2, the one container format the emulator reads and writes
// with a header of its own: a 0x54-byte header (name, section sizes,
// checksums, disk format), the data section, then a tag section of 12 bytes
// per sector (a GCR floppy) or none.  Opened through the format registry
// (dc42_format: the payload is a view past the header, and the image keeps
// the container for its tag section and identity), and written by an
// image's export (dc42_write).  The LisaEm ProFile variant -- a DiskCopy 4.2
// header with 20-byte tags in logical block order -- is here too: it is a
// DiskCopy file, and files.identify and conversion read it with no Lisa
// present.

#ifndef GS_IMAGE_DC42_H
#define GS_IMAGE_DC42_H

#include "source.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

// === DiskCopy 4.2 ===========================================================

#define DISKCOPY_HEADER_SIZE 0x54

// The data and tag section sizes of a DiskCopy 4.2 image whose 0x54-byte
// header is `hdr`, in a file of `file_size` bytes.  True when it is one.
bool dc42_parse_header(const uint8_t *hdr, size_t len, uint64_t file_size, uint32_t *data_size, uint32_t *tag_size);

// Header fields past the two section sizes: the two checksums, the disk
// format (0 = 400K GCR, 1 = 800K GCR, 2 = 720K MFM, 3 = 1440K MFM), the
// format byte ($12 Mac 400K, $22 Mac 800K and MFM, $02 Lisa 400K) and the
// $0100 "private" word the parser takes as the signature.
#define DC42_NAME_FIELD      64 // the name: a Pascal string padded to 64 bytes
#define DC42_NAME_MAX        63
#define DC42_OFF_DATA_SUM    0x48
#define DC42_OFF_TAG_SUM     0x4C
#define DC42_OFF_DISK_FORMAT 0x50
#define DC42_OFF_FORMAT_BYTE 0x51

// Fold `n` bytes (even) of big-endian words into a running DiskCopy 4.2
// checksum: add each word, rotate right by one.  Start from 0; the data
// sum covers the whole data section, the tag sum every tag but the first
// sector's (DiskCopy skips it, so a tool that recomputes it does too).
uint32_t dc42_checksum(uint32_t sum, const uint8_t *p, size_t n);

// Make the 64-byte name field from a C string: a Pascal string of at most
// DC42_NAME_MAX bytes (longer is cut), zero-padded.
void dc42_name_field(uint8_t field[DC42_NAME_FIELD], const char *name);

// Fill a DiskCopy 4.2 header.  `name_field` goes in as it is, padding and
// all, so a disk keeps the exact field its source file had.
void dc42_build_header(uint8_t hdr[DISKCOPY_HEADER_SIZE], const uint8_t name_field[DC42_NAME_FIELD], uint32_t data_size,
                       uint32_t tag_size, uint32_t data_sum, uint32_t tag_sum, uint8_t disk_format,
                       uint8_t format_byte);

// The format byte for a disk whose source names none, by its DiskCopy
// diskFormat (0 400K GCR, 1 800K GCR, 2 720K MFM, 3 1440K MFM).  The one
// table for both places the byte goes: `media` false gives the DiskCopy 4.2
// header's ($12 for 400K, as DiskCopy writes; $22 otherwise), `media` true
// the GCR address fields' ($02 for single-sided, as the Mac formats a 400K
// disk; $22 double-sided).  Both 400K values are valid in either place --
// the Mac's floppy driver takes $02 and $12 alike -- so a byte a source
// does carry is passed through unchanged.
uint8_t dc42_default_format_byte(uint8_t disk_format, bool media);

// === LisaEm ProFile images ===================================================
//
// Compatibility with LisaEm: this format exists only so that the Lisa hard
// disk images LisaEm writes (and the many archived ones made with it or its
// companion tools) attach as they are.  Nothing here follows LisaEm's
// emulation; the format is named after it because that is where the images
// come from and what users know them as.
//
// LisaEm keeps a ProFile as a DiskCopy 4.2 file whose tag section holds 20
// bytes per 512-byte block -- the ProFile's 532-byte block split into data
// and tag -- with the blocks in the Lisa OS's logical order.  The emulated
// ProFile serves blocks in the drive's order, which the OS driver's 5:1
// software interleave defines within each group of 16; the wrapper presents
// the file as that: 532-byte blocks, 20-byte tag first, in ProFile block
// order.  See docs/internals/machines/lisa/profile.md.

#define LISAEM_TAG_BYTES  20u // per block
#define LISAEM_INTERLEAVE 16u // blocks per interleave group

// The block count of a LisaEm ProFile image whose DiskCopy 4.2 header is
// `hdr`, in a file of `file_size` bytes, or 0 when it is not one: a valid
// DiskCopy 4.2 header with exactly LISAEM_TAG_BYTES of tag per data block
// and a whole number of interleave groups.  (Apple's DiskCopy writes 12-byte
// tags or none, so no floppy image matches.)
uint32_t lisaem_profile_blocks(const uint8_t *hdr, size_t len, uint64_t file_size);

// The LisaEm (logical) block that holds ProFile block `block`: the inverse
// of the OS driver's interleave, 5 x 13 = 65 = 1 (mod 16).
static inline uint32_t lisaem_logical_block(uint32_t block) {
    uint32_t group = block - block % LISAEM_INTERLEAVE;
    return group + (13u * (block % LISAEM_INTERLEAVE)) % LISAEM_INTERLEAVE;
}

// === An image's identity, and the export writer =============================

// A DiskCopy 4.2 sector's data bytes.
#define DC42_SECTOR 512u

// What an image opened from DiskCopy file `dc42` keeps of it for a DiskCopy
// export, so an unchanged disk exports back to the same bytes: the header's
// name field and format byte (into `name_field` and *format_byte), and
// where its tag section starts (*tags_at).  Returns the tag bytes per
// sector, 0 for none -- or for a header that does not parse, leaving the
// outputs untouched (best-effort).
uint32_t dc42_identity(source_t *dc42, uint8_t name_field[DC42_NAME_FIELD], uint8_t *format_byte, uint64_t *tags_at);

// What dc42_disk_format returns when the size matches no DiskCopy format.
#define DC42_FORMAT_NONE (-1)

// DiskCopy 4.2's disk-format code for a floppy of `data_bytes` (0 400K
// GCR, 1 800K GCR, 2 720K MFM, 3 1440K MFM), or DC42_FORMAT_NONE for any other size: a
// disk DiskCopy 4.2 cannot hold.
int dc42_disk_format(uint64_t data_bytes);

// The data section's producer for dc42_write: it calls `write_cb(sink, ...)`
// with the section in pieces of whole sectors, and returns 0 or its own
// failure, which dc42_write passes through.
typedef int (*dc42_data_fn)(void *ctx, void *sink, int (*write_cb)(void *sink, const void *data, size_t size));

// Write a DiskCopy 4.2 file to `f`: the header (`name_field` as it is,
// the two checksums computed), the data section `data` produces, then one
// tag of `tag_bytes` per sector -- `tag_count` from `tags`, zeros past them
// (none at all when `tags` is NULL).  0, the producer's failure, or a
// negative errno.
int dc42_write(FILE *f, const uint8_t name_field[DC42_NAME_FIELD], uint8_t disk_format, uint8_t format_byte,
               const uint8_t *tags, uint32_t tag_bytes, uint32_t tag_count, dc42_data_fn data, void *data_ctx);

// The format registry's rows (format_registry.h).
struct format;
extern const struct format dc42_format;
extern const struct format lisaem_format;

#endif // GS_IMAGE_DC42_H
