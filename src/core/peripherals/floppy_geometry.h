// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// floppy_geometry.h
// The Sony/SuperDrive media geometry, as one public answer.
//
// Four different rules for "what disk is this" used to live across the
// subsystem: image_t::type in floppy_gcr.c and floppy.c, `disk_size(img) >
// 1000000` in three places in floppy_swim.c, an exact-size switch in
// swim3_xfer.c, and a format-bitmask derivation in iop_swim.c.  They disagreed
// -- only the third handled 720K -- and adding a geometry meant editing five
// places.
//
// This header is PUBLIC on purpose.  lisa_fdc.c already reached into
// floppy_internal.h for the zone helpers in violation of that header's own
// rule, which was third-consumer evidence that the geometry belongs in an API
// rather than behind the controller's private types.

#ifndef FLOPPY_GEOMETRY_H
#define FLOPPY_GEOMETRY_H

#include "gcr.h"
#include "image.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Sony GCR zones: five speed groups of sixteen tracks, shrinking towards the
// spindle.  These describe the DRIVE, not the medium, so they take a track
// number and nothing else.
#define FLOPPY_NUM_TRACKS   80
#define FLOPPY_NUM_SIDES    2
#define FLOPPY_ZONE_TRACKS  16
#define FLOPPY_SECTOR_BYTES 512

// Sectors on a GCR track: 12 on the outermost zone, one fewer per zone inward.
int floppy_zone_sectors_per_track(int track);
// Spindle speed for a GCR track, in RPM.
int floppy_zone_rpm(int track);
// Byte offset of a (track, side) in a GCR image laid out by zone.
size_t floppy_zone_image_offset(int track, int side, int num_sides);

// The FORMAT a medium carries: what was last written on it.  Distinct from the
// medium's physical class (DD or HD, the `hd` field below), which is a property
// of the disk itself and cannot change.
//
// These are two different facts and the model used to derive both from the
// image's byte size, which can only ever tell you the first.  An 800K image and
// a 720K image are not two kinds of media: they are ONE kind -- double density
// -- carrying two different formats, and a DD disk moves between them every
// time it is reformatted.  Conflating them is why the ISM's framing check (see
// floppy_swim.c) could not be applied: it compares the chip's framing against
// the medium's encoding, and only `format` answers that.
typedef enum {
    FLOPPY_FMT_GCR_400K, // DD, single-sided Apple GCR
    FLOPPY_FMT_GCR_800K, // DD, double-sided Apple GCR
    FLOPPY_FMT_MFM_720K, // DD, IBM MFM
    FLOPPY_FMT_MFM_1440K, // HD, IBM MFM
} floppy_format_t;

// True when the format is one the ISM frames as MFM rather than GCR.
static inline bool floppy_format_is_mfm(floppy_format_t f) {
    return f == FLOPPY_FMT_MFM_720K || f == FLOPPY_FMT_MFM_1440K;
}

// What the medium in the drive is.
typedef struct floppy_media {
    image_t *img; // the medium itself; NULL when the drive is empty
    bool valid; // false = empty drive, or a size this driver cannot present
    floppy_format_t format; // what is written on it NOW
    bool mfm; // == floppy_format_is_mfm(format), for brevity at call sites
    bool hd; // physical class: high-density media.  NOT a format.
    int sides; // 1 for a 400K disk, 2 otherwise
    int mfm_spt; // sectors per track on MFM media; 0 for GCR (zoned)
    uint8_t fmt_byte; // the sector header's format byte
} floppy_media_t;

// Fills *out from the image alone -- the medium's class, and the format its
// size implies.  That implied format is only a starting guess: it is what a
// disk image made elsewhere most likely carries.  Use floppy_media_current()
// wherever the medium may have been reformatted since it was inserted.
bool floppy_media_from_image(image_t *img, floppy_media_t *out);

// Fills in everything that follows from a format (sides, spt, format byte).
void floppy_media_apply_format(floppy_media_t *m, floppy_format_t format);

// The format the medium in `drive` is CURRENTLY carrying: the one a drive
// last laid down on it (image_laid_format, kept with the medium across
// ejects, re-inserts and checkpoints), else the format its size implies.
// Every controller reads the medium through this.
struct floppy;
bool floppy_media_current(struct floppy *floppy, unsigned drive, floppy_media_t *out);

// Records on `drive`'s medium that it now carries `format`.  Called by the
// paths that lay a format down.
void floppy_media_set_format(struct floppy *floppy, unsigned drive, floppy_format_t format);

// The bytes a medium laid down in `format` holds.
uint64_t floppy_format_bytes(floppy_format_t format);

// Can the medium `img` be laid down in `format`?  Only in a format of its own
// class -- an HD disk takes 1440K, a DD disk 400K, 800K or 720K -- and only
// in one the image can hold: the image is the medium, and its size is fixed.
bool floppy_media_can_carry(image_t *img, floppy_format_t format);

// Sectors per track for this medium: uniform on MFM, zoned on GCR.
int floppy_media_spt(const floppy_media_t *m, int track);

// Byte offset of one sector in the image.
size_t floppy_media_sector_offset(const floppy_media_t *m, int track, int side, int sector);

// One sector's 512 user bytes, read from or written to the image.  False
// for a sector the track does not have (`sector` is 0-based), a head the
// medium has no surface under, a sector past the image's end, or a write
// to a read-only image.  Tags are not touched: a controller that carries
// them adds disk_read_tag / disk_write_tag itself.
//
// A sector the medium's bit-level capture could not read (image_moof.h)
// fails to read, as it does on the original disk, until something writes
// it: floppy_media_block_unreadable.
bool floppy_media_read_sector(const floppy_media_t *m, int track, int side, int sector, uint8_t *data);
bool floppy_media_write_sector(const floppy_media_t *m, int track, int side, int sector, uint8_t *data);

// True when sector `block` (image order) of `img` is one its capture could
// not read -- no data field that decodes, or a failing data checksum -- and
// nothing has written it since: a real drive fails a read of it.  False for
// an image with no capture.  For the controllers that read the image a
// sector at a time (SWIM3, New Age, the IIfx's IOP SWIM).
bool floppy_media_block_unreadable(image_t *img, uint64_t block);

// The disk bytes of GCR (track, side) as the head sees them, one revolution
// that loops, malloc'd into *out (*len bytes): the captured track while the
// image's sectors still hold what the capture decodes them to, with any
// changed sector's data field re-encoded into it; otherwise laid down from
// the sectors as a Mac formats them, a sector the capture could not read
// laid down unreadable.  See "Tracks" in floppy_gcr.c for the whole rule.
// 0, or a negative errno (-EINVAL for an MFM or invalid medium).
int floppy_media_track(const floppy_media_t *m, int track, int side, uint8_t **out, size_t *len);

// === Rotation ===============================================================
//
// The controller models that time the medium (SWIM3, New Age) present it
// sector by sector, and two of their drivers' behaviours observe rotation:
// per-sector timeouts, and walks over the headers that pass the head.  The
// head therefore sees one sector "slot" per revolution / sectors-per-track,
// with slot boundaries fixed in emulated time.  These used to be written
// out in each controller.

// The spindle speed is a property of the drive, the SuperDrive, whatever
// controller drives it: 1.44 MB at 300 rpm, and 720 KB at 600 rpm, which the
// µPD72070 specification states (§1.3.2) and the arithmetic agrees with --
// the controllers keep a 500 kbit/s data rate for both MFM densities, and a
// 720 KB track holds half the bits of a 1.44 MB one.  GCR runs at the zone's
// speed.
#define FLOPPY_MFM_HD_RPM 300 // 1.44 MB
#define FLOPPY_MFM_DD_RPM 600 // 720 KB

// One revolution of track `track`, in ns.
double floppy_media_rev_ns(const floppy_media_t *m, int track);

// The next header to pass the head after `now_ns`: its slot index around
// the track, and in *delay_ns how long until it arrives.  A slot that lands
// exactly on a header boundary (a controller event aimed at it) does not
// name the header just delivered a second time: the division can come out a
// hair under the integer, so it is nudged by a thousandth of a slot before
// flooring.
int floppy_media_next_header(const floppy_media_t *m, int track, double rev_ns, double now_ns, double *delay_ns);

// The 6-and-2 GCR codec itself (codeword tables, the sector nibblizer and
// its checksum chain, the address field) is storage's gcr.h, shared with
// the MOOF reader and writer.

// === Index / tachometer =====================================================
//
// Sense register $B carries a different signal depending on how the drive is
// being driven, and each controller had its own model of it: the IWM's FG
// tachometer, the ISM's low-frequency INDEX, and SWIM3's again.  Three answers
// for one register, with three different "no motion" polarities.  One function,
// with the mode as a parameter and each mode's numbers preserved.
typedef enum {
    FLOPPY_INDEX_GCR_TACH, // FG tachometer: 60 pulses/rev, square, zoned RPM
    FLOPPY_INDEX_ISM, // ISM INDEX: short ~2 ms HIGH spike at 300 RPM
    FLOPPY_INDEX_SWIM3_MFM, // SWIM3 MFM: one short mark per revolution
} floppy_index_mode_t;

// `rev_ns` is the revolution period; `pulses_per_rev` applies to the ISM mode
// (1 for HD media, 2 otherwise -- see the caller).
//
// NOTE the polarity difference between modes is preserved, not unified: the
// IWM tach reads 1 when the motor is off and SWIM3's reads 0, and no
// documentation consulted settles which is right for a stopped spindle.  It
// remains an open question.
int floppy_index_signal(floppy_index_mode_t mode, double now_ns, double rev_ns, int pulses_per_rev);

// === MFM sector layout ======================================================
//
// One description of the IBM System-34 sector the SuperDrive lays down, for
// every controller.  It was written twice: once in floppy_swim.c filling a byte
// buffer with a parallel mark array, once in swim3_xfer.c emitting (clock,
// data) pairs into a DMA stream.  Identical field order and values; they
// differed only in output SINK -- and, unexplained, in gap-3 length and whether
// CRC bytes were emitted at all.
//
// Those two remain parameters rather than being unified to one value: gap 3 is
// format-dependent and nothing in the SWIM or SWIM3 specs pins the numbers
// these two chose, so preserving each caller's behaviour is the honest option
// until a source settles it.  It remains an open question.

// The MFM ID/data-field CRC (CRC-16/XMODEM, codec_crc16_xmodem) starts from
// this value, reset on each mark byte: the SWIM ISM's checker and this
// layout's emitter both.
#define FLOPPY_MFM_CRC_INIT 0xFFFFu

// Emits one byte of the layout.  `is_mark` marks the $A1/$C2 bytes written
// with a missing clock transition.
typedef void (*floppy_mfm_emit_fn)(void *ctx, uint8_t byte, bool is_mark);

// Lays down one complete MFM sector: sync, address mark, C/H/S/N, CRC, gap 2,
// sync, data mark, 512 data bytes, CRC, gap 3.  `sector` is 1-based, as it
// appears in the header.  `emit_crc` false omits both CRC fields.
void floppy_mfm_emit_sector(floppy_mfm_emit_fn emit, void *ctx, int track, int side, int sector, const uint8_t *data,
                            int gap3_len, bool emit_crc);

#endif // FLOPPY_GEOMETRY_H
