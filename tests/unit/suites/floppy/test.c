// SPDX-License-Identifier: MIT
// Copyright (c) pappadf
//
// Unit tests for the floppy subsystem's pure functions: the Apple GCR codec,
// the Sony zone geometry, and the address-to-register decode each board
// applies to the SWIM.
//
// Why these: the most testable parts of the subsystem had no coverage at all,
// and every duplication in it (the codeword table, the checksum chain and the
// zone geometry each existed twice) was cheap to make safe with a round-trip
// test and dangerous without one.  These tests exist to make the codec merge
// safe -- they pin the behaviour that must survive it -- and to catch the class
// of bug test_track_rpm describes.  The codec itself (storage/gcr.c: tables,
// sector nibblizer, address field) has its own suite, suites/gcr; here it is
// exercised through the IWM / SWIM track encoder and decoder.
//
// floppy_gcr.c is #included so the tests can reach its static track codec.
// Deterministic; no emulator, ROM, MMU or scheduler.

#include "fake_disk.h"
#include "gs_assert.h"
#include "image_internal.h"
#include "test_assert.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "floppy_gcr.c" // NOLINT -- statics under test

// encode_sector lays down a 5-byte self-sync field before the D5 AA 96 address
// mark; decode_sector wants to be handed the mark itself, which is how
// iwm_flush_modified_tracks calls it after scanning for one.
static uint8_t *find_address_mark(uint8_t *buf, const uint8_t *end) {
    for (uint8_t *p = buf; p + 3 <= end; p++)
        if (p[0] == 0xD5 && p[1] == 0xAA && p[2] == 0x96)
            return p;
    return NULL;
}

// ---------------------------------------------------------------------------
// Zone geometry
// ---------------------------------------------------------------------------

// The Sony 5-zone layout: 12 sectors on the outermost zone, one fewer per zone
// inward, over 16 tracks each.
TEST(test_sectors_per_track) {
    ASSERT_EQ_INT(iwm_sectors_per_track(0), 12);
    ASSERT_EQ_INT(iwm_sectors_per_track(15), 12);
    ASSERT_EQ_INT(iwm_sectors_per_track(16), 11);
    ASSERT_EQ_INT(iwm_sectors_per_track(31), 11);
    ASSERT_EQ_INT(iwm_sectors_per_track(32), 10);
    ASSERT_EQ_INT(iwm_sectors_per_track(48), 9);
    ASSERT_EQ_INT(iwm_sectors_per_track(64), 8);
    ASSERT_EQ_INT(iwm_sectors_per_track(79), 8);
}

// The zone RPM table. swim3_xfer.c's copy masked the zone index with & 7 over a
// five-entry array, which reads like a bounds guard while being wider than the
// array.  Every legal track must land in 0..4.
TEST(test_track_rpm) {
    static const int expect[5] = {394, 429, 472, 525, 590};
    for (int t = 0; t < NUM_TRACKS; t++) {
        int zone = t >> 4;
        ASSERT_TRUE(zone >= 0 && zone < 5);
        ASSERT_EQ_INT(iwm_track_rpm(t), expect[zone]);
    }
}

// A double-sided image lays both sides of a track down together, and the
// offset accumulates by zone because tracks shrink towards the spindle.
TEST(test_disk_image_offset) {
    ASSERT_EQ_INT((int)iwm_disk_image_offset(0, 0, 2), 0);
    ASSERT_EQ_INT((int)iwm_disk_image_offset(0, 1, 2), 12 * 512);
    ASSERT_EQ_INT((int)iwm_disk_image_offset(1, 0, 2), 2 * 12 * 512);
    // Single-sided: no side term, one track's worth per step.
    ASSERT_EQ_INT((int)iwm_disk_image_offset(1, 0, 1), 12 * 512);
    // The whole of an 800K disk is the sum of every zone, both sides.
    size_t total = iwm_disk_image_offset(NUM_TRACKS, 0, 2);
    ASSERT_EQ_INT((int)total, 800 * 1024);
    // ...and a 400K disk is exactly half of it.
    ASSERT_EQ_INT((int)iwm_disk_image_offset(NUM_TRACKS, 0, 1), 400 * 1024);
}

TEST(test_track_length_by_zone) {
    // Outer tracks are longer: the buffer must never shrink going outward.
    for (int t = 1; t < NUM_TRACKS; t++)
        ASSERT_TRUE(iwm_track_length(t) <= iwm_track_length(t - 1));
    // Every track must hold its sectors' encoded form with room for gaps.
    for (int t = 0; t < NUM_TRACKS; t++)
        ASSERT_TRUE(iwm_track_length(t) > (size_t)iwm_sectors_per_track(t) * 700u);
}

// ---------------------------------------------------------------------------
// The rotate-add-xor checksum chain
// ---------------------------------------------------------------------------

// encode_sector -> decode_sector over a full sector, for every zone and both
// sides.  This is the property the codec merge must preserve: whatever single
// implementation survives, this round trip has to keep holding.
TEST(test_sector_round_trip) {
    static uint8_t track_buf[16384];
    uint8_t data[512], tag[12];
    for (int i = 0; i < 512; i++)
        data[i] = (uint8_t)(i * 7 + 13);
    for (int i = 0; i < 12; i++)
        tag[i] = (uint8_t)(0xA0 + i);

    for (int track = 0; track < NUM_TRACKS; track += 8) {
        for (int side = 0; side < NUM_SIDES; side++) {
            int spt = iwm_sectors_per_track(track);
            for (int sector = 0; sector < spt; sector++) {
                memset(track_buf, 0xFF, sizeof track_buf);
                uint8_t *end = encode_sector(track_buf, tag, data, track, sector, side, 2, false);
                ASSERT_TRUE(end > track_buf);

                uint8_t *mark = find_address_mark(track_buf, end);
                ASSERT_TRUE(mark != NULL);
                uint8_t out[512], out_tag[12];
                int d_track = -1, d_side = -1, d_sector = -1;
                uint8_t *next = decode_sector(out_tag, out, mark, end, &d_track, &d_side, &d_sector);
                ASSERT_TRUE(next != NULL);
                ASSERT_EQ_INT(d_track, track);
                ASSERT_EQ_INT(d_side, side);
                ASSERT_EQ_INT(d_sector, sector);
                ASSERT_TRUE(memcmp(out, data, 512) == 0);
                // Tags round-trip too, on encode and on decode.
                ASSERT_TRUE(memcmp(out_tag, tag, 12) == 0);
            }
        }
    }
}

// All-zero and all-ones payloads are the checksum chain's edge cases: the
// carry feed between ca/cb/cc and the final pair-not-triplet step are where a
// transcription of this algorithm goes wrong.
TEST(test_sector_round_trip_edge_payloads) {
    static uint8_t track_buf[16384];
    uint8_t data[512], tag[12], out[512], out_tag[12];
    const uint8_t fills[] = {0x00, 0xFF, 0x80, 0x7F};

    for (unsigned f = 0; f < sizeof fills; f++) {
        memset(data, fills[f], sizeof data);
        memset(tag, fills[f], sizeof tag);
        memset(track_buf, 0xFF, sizeof track_buf);
        uint8_t *end = encode_sector(track_buf, tag, data, 3, 5, 1, 2, false);
        uint8_t *mark = find_address_mark(track_buf, end);
        ASSERT_TRUE(mark != NULL);

        int d_track = -1, d_side = -1, d_sector = -1;
        ASSERT_TRUE(decode_sector(out_tag, out, mark, end, &d_track, &d_side, &d_sector) != NULL);
        ASSERT_EQ_INT(d_track, 3);
        ASSERT_EQ_INT(d_sector, 5);
        ASSERT_EQ_INT(d_side, 1);
        ASSERT_TRUE(memcmp(out, data, 512) == 0);
    }
}

// A whole track encodes with 2:1 interleave and every sector must come back.
TEST(test_track_round_trip) {
    for (int track = 0; track < NUM_TRACKS; track += 16) {
        int spt = iwm_sectors_per_track(track);
        size_t len = iwm_track_length(track);
        uint8_t *buf = malloc(len);
        uint8_t *sectors = malloc((size_t)spt * 512);
        ASSERT_TRUE(buf != NULL && sectors != NULL);
        for (int i = 0; i < spt * 512; i++)
            sectors[i] = (uint8_t)(i ^ track);

        encode_track(buf, len, track, 0, sectors, NULL, 2, 0);

        // Every sector number must appear exactly once in the encoded track.
        int seen[16] = {0};
        uint8_t *p = buf;
        uint8_t *end = buf + len;
        while (p + 730 < end) {
            if (p[0] == 0xD5 && p[1] == 0xAA && p[2] == 0x96) {
                uint8_t out[512], out_tag[12];
                int d_track = -1, d_side = -1, d_sector = -1;
                uint8_t *next = decode_sector(out_tag, out, p, end, &d_track, &d_side, &d_sector);
                ASSERT_TRUE(next != NULL);
                ASSERT_EQ_INT(d_track, track);
                ASSERT_TRUE(d_sector >= 0 && d_sector < spt);
                seen[d_sector]++;
                ASSERT_TRUE(memcmp(out, sectors + (size_t)d_sector * 512, 512) == 0);
                p = (next > p) ? next : p + 1;
            } else {
                p++;
            }
        }
        for (int i = 0; i < spt; i++)
            ASSERT_EQ_INT(seen[i], 1);
        free(buf);
        free(sectors);
    }
}

// A sector the image could not read is laid down with its header intact and
// a data checksum that fails: the decoder (and so the guest's driver) rejects
// that sector, and only that one.
TEST(test_track_unreadable_sector_fails_its_checksum) {
    const int track = 20, bad_sector = 3;
    int spt = iwm_sectors_per_track(track);
    size_t len = iwm_track_length(track);
    uint8_t *buf = malloc(len);
    uint8_t *sectors = calloc((size_t)spt, 512);
    ASSERT_TRUE(buf != NULL && sectors != NULL);
    encode_track(buf, len, track, 0, sectors, NULL, 2, 1u << bad_sector);
    int good[16] = {0}, rejected = 0;
    uint8_t *end = buf + len;
    for (uint8_t *p = buf; p + 730 < end; p++) {
        if (p[0] != 0xD5 || p[1] != 0xAA || p[2] != 0x96)
            continue;
        uint8_t out[512], out_tag[12];
        int d_track = -1, d_side = -1, d_sector = -1;
        uint8_t *next = decode_sector(out_tag, out, p, end, &d_track, &d_side, &d_sector);
        if (!next) {
            rejected++;
            continue;
        }
        ASSERT_TRUE(d_sector >= 0 && d_sector < spt);
        good[d_sector]++;
        p = next - 1;
    }
    ASSERT_EQ_INT(rejected, 1);
    for (int i = 0; i < spt; i++)
        ASSERT_EQ_INT(good[i], i == bad_sector ? 0 : 1);
    free(buf);
    free(sectors);
}

// ---------------------------------------------------------------------------
// MFM sector layout
// ---------------------------------------------------------------------------

typedef struct {
    uint8_t buf[2048];
    bool marks[2048];
    int pos;
} mfm_capture_t;

static void mfm_capture(void *ctx, uint8_t byte, bool is_mark) {
    mfm_capture_t *c = ctx;
    if (c->pos >= (int)sizeof c->buf)
        return;
    c->marks[c->pos] = is_mark;
    c->buf[c->pos++] = byte;
}

// The IBM System-34 sector the SuperDrive lays down, written twice before with
// identical field order and values but different sinks.  This pins the field
// order so the one description cannot drift.
TEST(test_mfm_sector_layout) {
    uint8_t data[512];
    for (int i = 0; i < 512; i++)
        data[i] = (uint8_t)(i + 5);

    mfm_capture_t c;
    memset(&c, 0, sizeof c);
    floppy_mfm_emit_sector(mfm_capture, &c, 3, 1, 7, data, 80, true);

    int p = 0;
    for (int i = 0; i < 12; i++)
        ASSERT_EQ_INT(c.buf[p++], 0x00); // sync
    for (int i = 0; i < 3; i++) {
        ASSERT_EQ_INT(c.buf[p], 0xA1); // address mark, clock-suppressed
        ASSERT_TRUE(c.marks[p]);
        p++;
    }
    ASSERT_EQ_INT(c.buf[p], 0xFE);
    ASSERT_TRUE(!c.marks[p]);
    p++;
    ASSERT_EQ_INT(c.buf[p++], 3); // cylinder
    ASSERT_EQ_INT(c.buf[p++], 1); // head
    ASSERT_EQ_INT(c.buf[p++], 7); // sector, 1-based as it appears on disk
    ASSERT_EQ_INT(c.buf[p++], 0x02); // size code: 512-byte sectors
    p += 2; // header CRC
    for (int i = 0; i < 22; i++)
        ASSERT_EQ_INT(c.buf[p++], 0x4E); // gap 2
    for (int i = 0; i < 12; i++)
        ASSERT_EQ_INT(c.buf[p++], 0x00);
    for (int i = 0; i < 3; i++) {
        ASSERT_EQ_INT(c.buf[p], 0xA1);
        ASSERT_TRUE(c.marks[p]);
        p++;
    }
    ASSERT_EQ_INT(c.buf[p++], 0xFB); // data mark
    ASSERT_TRUE(memcmp(c.buf + p, data, 512) == 0);
    p += 512 + 2; // data + CRC
    for (int i = 0; i < 80; i++)
        ASSERT_EQ_INT(c.buf[p++], 0x4E); // gap 3
    ASSERT_EQ_INT(c.pos, p);

    // Gap 3 and the CRC fields are the two per-caller parameters: SWIM3's raw
    // capture uses 54 and emits no CRC.  Both must change the length by
    // exactly what they say and nothing else.
    mfm_capture_t d;
    memset(&d, 0, sizeof d);
    floppy_mfm_emit_sector(mfm_capture, &d, 3, 1, 7, data, 54, false);
    ASSERT_EQ_INT(d.pos, c.pos - (80 - 54) - 4);
}

// ---------------------------------------------------------------------------
// Per-sector write-through
// ---------------------------------------------------------------------------

// The GCR path writes each sector through as it completes, as the ISM path
// and SWIM3 do, rather than holding guest writes in the heap track buffer
// until EJECT.  The detector must fire exactly once, on the byte that completes the sector,
// and must refuse anything partial -- matching the ISM path, which will not
// flush a sector of fewer than 512 bytes.
TEST(test_write_through_detects_sector_boundary) {
    static uint8_t track[16384];
    uint8_t data[512], tag[12];
    for (int i = 0; i < 512; i++)
        data[i] = (uint8_t)(i ^ 0x3C);
    for (int i = 0; i < 12; i++)
        tag[i] = (uint8_t)(i + 1);

    memset(track, 0xFF, sizeof track);
    uint8_t *end = encode_sector(track, tag, data, 7, 2, 1, 2, false);
    size_t len = (size_t)(end - track);

    // Walk the encoded sector one byte at a time, as a guest writing through
    // the data register does, and count how often a complete sector is
    // decodable from the tracked header start.
    int completions = 0;
    size_t completion_at = 0;
    int hdr_start = -1;
    for (size_t pos = 1; pos <= len; pos++) {
        if (pos >= 3 && track[pos - 3] == 0xD5 && track[pos - 2] == 0xAA && track[pos - 1] == 0x96) {
            hdr_start = (int)pos - 3;
            continue;
        }
        if (pos < 2 || !(track[pos - 2] == 0xDE && track[pos - 1] == 0xAA) || hdr_start < 0)
            continue;
        uint8_t out[512], out_tag[12];
        int t = -1, sd = -1, sc = -1;
        if (decode_sector(out_tag, out, track + hdr_start, track + pos, &t, &sd, &sc)) {
            completions++;
            completion_at = pos;
            ASSERT_EQ_INT(t, 7);
            ASSERT_EQ_INT(sd, 1);
            ASSERT_EQ_INT(sc, 2);
            ASSERT_TRUE(memcmp(out, data, 512) == 0);
            ASSERT_TRUE(memcmp(out_tag, tag, 12) == 0);
            hdr_start = -1;
        }
    }

    // Exactly one completion, and not before the sector is fully written.  The
    // header field also ends in DE AA, so a detector that did not require a
    // decodable DATA field would fire early -- that is the case this pins.
    ASSERT_EQ_INT(completions, 1);
    ASSERT_TRUE(completion_at > 700);
}

// Write a whole GCR sector with header side `hdr_side` through the data
// register onto a 400K (single-sided) medium -- the real image layer over
// memory (fake_disk.h); returns the sectors written, and in *written the
// first of them (-1: none).
static int write_through_side(int hdr_side, int *written) {
    static floppy_drive_t drive;
    static uint8_t disk[400 * 1024];
    memset(&drive, 0, sizeof drive);
    drive.write_hdr_start = -1;
    image_t *img = fake_disk_open("400k", disk, sizeof disk, IMAGE_KIND_FLOPPY, true);
    ASSERT_TRUE(img != NULL);

    uint8_t data[512] = {0}, tag[12] = {0};
    floppy_track_t *t = &drive.tracks[0][0];
    t->size = iwm_track_length(0);
    t->data = malloc(t->size);
    ASSERT_TRUE(t->data != NULL);
    memset(t->data, 0xFF, t->size);
    uint8_t *end = encode_sector(t->data, tag, data, 0, 3, hdr_side, 1, false);
    int len = (int)(end - t->data);
    for (int pos = 1; pos <= len; pos++) {
        drive.offset = pos;
        iwm_write_through(&drive, img, 0, 0);
    }
    free(t->data);
    int writes = 0;
    *written = -1;
    for (int b = 0; b < 800; b++) {
        if (image_block_in_delta(img, (uint64_t)b)) {
            writes++;
            if (*written < 0)
                *written = b;
        }
    }
    fake_disk_close(img);
    return writes;
}

// A side-1 header has no home on single-sided media.  iwm_disk_image_offset
// ignores the side there, so accepting it overwrote side 0 of the same track.
TEST(test_write_through_rejects_side_beyond_medium) {
    int written;
    ASSERT_EQ_INT(write_through_side(0, &written), 1);
    ASSERT_EQ_INT(written, 3);
    ASSERT_EQ_INT(write_through_side(1, &written), 0);
}

// ---------------------------------------------------------------------------
// SWIM ISM write capture
// ---------------------------------------------------------------------------

extern image_t *stub_drive_image;

// ISM register indices (writes): data, mark, CRC, setup, mode 0s, mode 1s.
enum { W_DATA = 0, W_MARK = 1, W_CRC = 2, W_SETUP = 5, W_ZEROS = 6, W_ONES = 7 };

// A SWIM in ISM mode beside a drive set with a 1440K medium in drive 0 (the
// real image layer over a blank buffer, fake_disk.h), head on `track`, side
// 0, and the sector latch left at `cur_sector` as a previous read would leave
// it.  The medium is closed by swim_ism_done.
typedef struct swim_rig {
    floppy_t fd;
    iwm_t chip;
} swim_rig_t;
static image_t *swim_ism_rig(swim_rig_t *r, int track, int cur_sector) {
    static uint8_t disk[1440 * 1024];
    memset(r, 0, sizeof *r);
    image_t *img = fake_disk_open("1440k", disk, sizeof disk, IMAGE_KIND_FLOPPY, true);
    ASSERT_TRUE(img != NULL);
    stub_drive_image = img;
    r->fd.type = FLOPPY_TYPE_SWIM;
    r->fd.n_drives = 1; // one cabled drive: a select past n_drives reaches no drive
    r->fd.disk[0] = img;
    r->fd.drives[0].track = track;
    r->fd.iwm = &r->chip;
    r->chip.fd = &r->fd;
    r->chip.swim = true;
    r->chip.enbl_drive = -1;
    r->chip.timer_drive = -1;
    r->chip.in_ism_mode = true;
    r->chip.ism_mode = ISM_MODE_ISM_IWM;
    r->chip.mfm_cur_sector = (uint8_t)cur_sector;
    iwm_reg_write(&r->chip, W_SETUP, 0x00); // MFM framing
    return img;
}

// Close the rig's medium.
static void swim_ism_done(image_t *img) {
    stub_drive_image = NULL;
    fake_disk_close(img);
}

// Writes `n` copies of `byte` through the data register.
static void swim_put(swim_rig_t *f, uint8_t byte, int n) {
    for (int i = 0; i < n; i++)
        iwm_reg_write(&f->chip, W_DATA, byte);
}

// Writes an ID field naming C/H/R, as a format lays one down.
static void swim_put_id(swim_rig_t *f, int c, int h, int r) {
    swim_put(f, 0x00, 12);
    for (int i = 0; i < 3; i++)
        iwm_reg_write(&f->chip, W_MARK, 0xA1);
    const uint8_t id[5] = {0xFE, (uint8_t)c, (uint8_t)h, (uint8_t)r, 0x02};
    for (int i = 0; i < 5; i++)
        iwm_reg_write(&f->chip, W_DATA, id[i]);
    iwm_reg_write(&f->chip, W_CRC, 0);
    swim_put(f, 0x4E, 22);
}

// Writes a data field whose 512 bytes are derived from `seed`.
static void swim_put_data(swim_rig_t *f, int seed) {
    swim_put(f, 0x00, 12);
    for (int i = 0; i < 3; i++)
        iwm_reg_write(&f->chip, W_MARK, 0xA1);
    iwm_reg_write(&f->chip, W_DATA, 0xFB);
    for (int i = 0; i < 512; i++)
        iwm_reg_write(&f->chip, W_DATA, (uint8_t)(seed * 37 + i));
    iwm_reg_write(&f->chip, W_CRC, 0);
    swim_put(f, 0x4E, 40);
}

// True when image block (track, side 0, 1-based sector) holds seed's payload.
static bool swim_block_holds(image_t *img, int track, int sector, int seed) {
    uint8_t b[512];
    if (fake_disk_read(img, ((uint64_t)(track * 2) * 18 + (uint64_t)(sector - 1)) * 512, b, sizeof b) != 0)
        return false;
    for (int i = 0; i < 512; i++)
        if (b[i] != (uint8_t)(seed * 37 + i))
            return false;
    return true;
}

// A track written in one ACTION is addressed by the ID fields the guest writes
// in front of each data field, not by where the last read left the sector
// latch.  Taking the latch put sectors 3, 1, 2 (written after a seek, with the
// latch still at 1) on blocks 1, 2, 3: silent corruption that a uniform-fill
// format never shows.
TEST(test_swim_write_addressed_by_id_field) {
    static swim_rig_t f;
    const int order[3] = {3, 1, 2};

    image_t *img = swim_ism_rig(&f, 5, 1);
    iwm_reg_write(&f.chip, W_ONES, ISM_MODE_WRITE | ISM_MODE_ACTION);
    for (int i = 0; i < 3; i++) {
        swim_put_id(&f, 5, 0, order[i]);
        swim_put_data(&f, order[i]);
    }
    iwm_reg_write(&f.chip, W_ZEROS, ISM_MODE_WRITE | ISM_MODE_ACTION);
    ASSERT_EQ_INT((int)image_get_writes(img), 3);
    for (int s = 1; s <= 3; s++)
        ASSERT_TRUE(swim_block_holds(img, 5, s, s));
    swim_ism_done(img);

    // An ID field naming a sector the medium does not have drops its data
    // field rather than landing it on the latched block.
    img = swim_ism_rig(&f, 5, 4);
    iwm_reg_write(&f.chip, W_ONES, ISM_MODE_WRITE | ISM_MODE_ACTION);
    swim_put_id(&f, 5, 0, 19);
    swim_put_data(&f, 9);
    iwm_reg_write(&f.chip, W_ZEROS, ISM_MODE_WRITE | ISM_MODE_ACTION);
    ASSERT_EQ_INT((int)image_get_writes(img), 0);
    swim_ism_done(img);

    // With no ID field in the ACTION -- rewriting the sector whose header a
    // read just found -- the latched sector is still the target.
    img = swim_ism_rig(&f, 5, 7);
    iwm_reg_write(&f.chip, W_ONES, ISM_MODE_WRITE | ISM_MODE_ACTION);
    swim_put_data(&f, 7);
    iwm_reg_write(&f.chip, W_ZEROS, ISM_MODE_WRITE | ISM_MODE_ACTION);
    ASSERT_EQ_INT((int)image_get_writes(img), 1);
    ASSERT_TRUE(swim_block_holds(img, 5, 7, 7));
    swim_ism_done(img);
}

// A drive's /ENBL follows the ISM mode register's MotorOn and Drive bits, and
// a drive whose /ENBL goes high presets its latches (motor off; drive spec
// 3.2.14): the chip lets go of the drive when MotorOn clears (the ISM's
// motor-off timer disabled), when it leaves the ISM for the IWM register set
// with the IWM's ENABLE low, and takes it again on the way back in through
// the four mode-register writes.
extern int stub_preset_calls, stub_preset_last;
TEST(test_swim_enables_follow_the_mode_register) {
    static swim_rig_t f;

    image_t *img = swim_ism_rig(&f, 0, 1);
    stub_preset_calls = 0;
    iwm_reg_write(&f.chip, W_ONES, ISM_MODE_MOTOR_ON | ISM_MODE_DRIVE1);
    ASSERT_EQ_INT(f.chip.enbl_drive, 0);
    ASSERT_EQ_INT(stub_preset_calls, 0);
    iwm_reg_write(&f.chip, W_ZEROS, ISM_MODE_MOTOR_ON);
    ASSERT_EQ_INT(f.chip.enbl_drive, -1);
    ASSERT_EQ_INT(stub_preset_calls, 1);
    ASSERT_EQ_INT(stub_preset_last, 0);

    // Enabled again, then back to the IWM register set: the IWM's ENABLE
    // state bit is low, so the drive is let go of (the IWM's motor-off
    // timer disabled, as every ROM measured sets it: mode bit 2)
    f.chip.mode = IWM_MODE_NOTIMER;
    iwm_reg_write(&f.chip, W_ONES, ISM_MODE_MOTOR_ON | ISM_MODE_DRIVE1);
    ASSERT_EQ_INT(f.chip.enbl_drive, 0);
    iwm_reg_write(&f.chip, W_ZEROS, ISM_MODE_ISM_IWM);
    ASSERT_TRUE(!f.chip.in_ism_mode);
    ASSERT_EQ_INT(f.chip.enbl_drive, -1);
    ASSERT_EQ_INT(stub_preset_calls, 2);

    // And into the ISM again through four mode-register writes (Q6 and Q7
    // set, ENABLE low): its mode register still enables drive 0
    iwm_reg_read(&f.chip, 0x0D, false); // Q6 on
    static const uint8_t seq[4] = {0x40, 0x00, 0x40, 0x40};
    for (int i = 0; i < 4; i++)
        iwm_reg_write(&f.chip, 0x0F, seq[i]); // Q7 on: the mode register
    ASSERT_TRUE(f.chip.in_ism_mode);
    ASSERT_EQ_INT(f.chip.enbl_drive, 0);
    ASSERT_EQ_INT(stub_preset_calls, 2);

    swim_ism_done(img);
}

// With the motor-off timer enabled (ISM Setup bit 7; the IWM's mode bit 2
// clear) clearing MotorOn does not let the drive go: the timer holds its
// enable, and the drive keeps its latches.  Enabled again before the timer
// runs out, it never lost them; the timer stops.
TEST(test_swim_motor_off_timer_holds_the_enable) {
    static swim_rig_t f;

    image_t *img = swim_ism_rig(&f, 0, 1);
    stub_preset_calls = 0;
    iwm_reg_write(&f.chip, W_SETUP, ISM_SETUP_MOTOR_TMO);
    iwm_reg_write(&f.chip, W_ONES, ISM_MODE_MOTOR_ON | ISM_MODE_DRIVE1);
    iwm_reg_write(&f.chip, W_ZEROS, ISM_MODE_MOTOR_ON);
    ASSERT_EQ_INT(f.chip.enbl_drive, -1);
    ASSERT_EQ_INT(f.chip.timer_drive, 0); // held
    ASSERT_EQ_INT(stub_preset_calls, 0);
    iwm_reg_write(&f.chip, W_ONES, ISM_MODE_MOTOR_ON);
    ASSERT_EQ_INT(f.chip.enbl_drive, 0);
    ASSERT_EQ_INT(f.chip.timer_drive, -1); // stopped, latches kept
    ASSERT_EQ_INT(stub_preset_calls, 0);
    swim_ism_done(img);
}

// ---------------------------------------------------------------------------
// Address -> register decode
// ---------------------------------------------------------------------------

// The chip owns registers by index; whoever owns the window maps addresses on
// to it.  Four different strides are in use across the machines modelled here,
// and one of them was wrong: the IIfx/Q900 IOP bypass handed the SWIM an offset
// of 0..$1F, which the SE/30's `(addr >> 9) & 0x0F` collapsed on to index 0 for
// all sixteen registers.
TEST(test_register_strides) {
    // GLUE / MDU / MCU windows and the PDM: the chip's A0-A3 are on A9-A12.
    for (unsigned reg = 0; reg < 16; reg++) {
        unsigned addr = reg << 9;
        ASSERT_EQ_INT((int)((addr >> 9) & 0x0F), (int)reg);
    }
    // Grand Central puts them on $10 centres.
    for (unsigned reg = 0; reg < 16; reg++)
        ASSERT_EQ_INT((int)(((reg << 4) >> 4) & 0x0F), (int)reg);
    // The IIfx/Q900 PIC aperture: 2-byte centres from +$20 (PIC spec 7.1, the
    // chip's $10-$1F device map doubled by the board's addressing).
    for (unsigned reg = 0; reg < 16; reg++) {
        unsigned off = 0x20u + (reg << 1);
        ASSERT_TRUE(off >= 0x20u && off <= 0x3Fu);
        ASSERT_EQ_INT((int)(((off - 0x20u) >> 1) & 0x0Fu), (int)reg);
    }
    // The SE/30 stride applied to a bypass offset would yield index 0 for
    // every register.
    for (unsigned off = 0x20u; off <= 0x3Fu; off++)
        ASSERT_EQ_INT((int)((off >> 9) & 0x0F), 0);
}

// Everything decode_sector walks is whatever the guest wrote through the data
// register, so it must REFUSE malformed input rather than assert on it: under
// GS_FAST the asserts vanish and corrupt nibbles reached the user's image; in
// every other build gs_assert_fail prints, pauses the scheduler and then
// CONTINUES.  It must also never read past `end`.
TEST(test_decode_sector_rejects_corruption) {
    static uint8_t buf[16384];
    uint8_t data[512], tag[12], out[512], out_tag[12];
    memset(data, 0x5A, sizeof data);
    memset(tag, 0x11, sizeof tag);
    int t = -1, sd = -1, sc = -1;

    // A good sector, as the control.
    memset(buf, 0xFF, sizeof buf);
    uint8_t *end = encode_sector(buf, tag, data, 10, 4, 0, 2, false);
    uint8_t *mark = find_address_mark(buf, end);
    ASSERT_TRUE(mark != NULL);
    ASSERT_TRUE(decode_sector(out_tag, out, mark, end, &t, &sd, &sc) != NULL);

    // A corrupted header checksum must be refused.
    mark[7] ^= 0x01;
    ASSERT_TRUE(decode_sector(out_tag, out, mark, end, &t, &sd, &sc) == NULL);
    mark[7] ^= 0x01;

    // A byte that is not a legal codeword must be refused, not aliased.  $16
    // is exactly the case the old `& 0x7F` lookup folded onto $96.
    ASSERT_EQ_INT(gcr_decode6[0x16], GCR_BAD_CODEWORD);
    ASSERT_EQ_INT(gcr_decode6[0x00], GCR_BAD_CODEWORD);
    ASSERT_EQ_INT(gcr_decode6[0x95], GCR_BAD_CODEWORD);
    uint8_t save = mark[3];
    mark[3] = 0x16;
    ASSERT_TRUE(decode_sector(out_tag, out, mark, end, &t, &sd, &sc) == NULL);
    mark[3] = save;

    // Truncating the buffer must be refused at every length, never read past.
    for (const uint8_t *e = mark; e < end; e += 17)
        ASSERT_TRUE(decode_sector(out_tag, out, mark, e, &t, &sd, &sc) == NULL);

    // And a buffer of pure garbage must never decode.
    memset(buf, 0xD5, sizeof buf);
    ASSERT_TRUE(decode_sector(out_tag, out, buf, buf + sizeof buf, &t, &sd, &sc) == NULL);
}

// FNV-1a over `n` bytes: a compact fingerprint for the golden encodings.
static uint32_t fnv1a(const uint8_t *p, size_t n) {
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; i++)
        h = (h ^ p[i]) * 16777619u;
    return h;
}

// The bytes encode_sector lays down are on disk (and in checkpoints' track
// buffers): pinned byte for byte, with a good and a deliberately bad data
// checksum, on an outer double-sided and an inner single-sided track.
TEST(test_encode_sector_golden) {
    static uint8_t buf[1024];
    uint8_t data[512], tag[12];
    for (int i = 0; i < 512; i++)
        data[i] = (uint8_t)(i * 37 + 11);
    for (int i = 0; i < 12; i++)
        tag[i] = (uint8_t)(0x5C + i * 3);
    static const struct {
        int track, sector, side, sides;
        bool bad;
        uint32_t want;
    } cases[] = {
        {37, 3, 1, 2, false, 0x9C52AA3Eu},
        {37, 3, 1, 2, true,  0xF26E7F97u},
        {70, 7, 0, 1, false, 0xC186A1BAu},
        {79, 0, 1, 2, false, 0x97C06971u},
    };
    for (size_t c = 0; c < sizeof cases / sizeof cases[0]; c++) {
        memset(buf, 0, sizeof buf);
        uint8_t *end =
            encode_sector(buf, tag, data, cases[c].track, cases[c].sector, cases[c].side, cases[c].sides, cases[c].bad);
        // sync 5, marks 3, address 5, slip 3; sync 5, marks 3, sector 1, 703 values, slip 3
        ASSERT_EQ_INT((int)(end - buf), 731);
        uint32_t h = fnv1a(buf, (size_t)(end - buf));
        if (h != cases[c].want)
            printf("  case %zu: fnv 0x%08X\n", c, h);
        ASSERT_EQ_INT((int)h, (int)cases[c].want);
    }
}

// A data field whose nibbles are not all legal codewords is refused even
// when the corrupt byte happens to leave the checksum intact.  An illegal
// byte decodes as $FF; put one where the legal codeword $FF (six-bit $3F)
// stood under a high-bits nibble of %11, and the reassembled byte -- and so
// the checksum -- is what it was.  The MOOF reader always refused it; the
// IWM / SWIM path accepted it as data.
TEST(test_decode_sector_rejects_illegal_data_codeword) {
    static uint8_t buf[1024];
    uint8_t data[512], tag[12], out[512], out_tag[12];
    memset(tag, 0, sizeof tag);
    bool planted = false;
    for (uint32_t seed = 1; seed < 64 && !planted; seed++) {
        for (int i = 0; i < 512; i++)
            data[i] = (uint8_t)((i + 1) * seed * 2654435761u >> 24);
        memset(buf, 0, sizeof buf);
        uint8_t *end = encode_sector(buf, tag, data, 12, 2, 0, 2, false);
        uint8_t *mark = find_address_mark(buf, end);
        ASSERT_TRUE(mark != NULL);
        int t, sd, sc;
        ASSERT_TRUE(decode_sector(out_tag, out, mark, end, &t, &sd, &sc) != NULL);
        // The 699 data nibbles start after the data mark and sector byte.
        uint8_t *field = mark + 3 + 5 + 3 + 5 + 3 + 1; // marks, address, slip, sync, marks, sector
        ASSERT_TRUE(field[-4] == 0xD5 && field[-3] == 0xAA && field[-2] == 0xAD);
        // Groups of four: high bits, then the low six bits of three bytes.
        for (int g = 0; g < 174 && !planted; g++) {
            uint8_t *grp = field + g * 4;
            uint8_t hi = gcr_decode6[grp[0]];
            for (int k = 1; k <= 3 && !planted; k++) {
                uint8_t hi_bits = (uint8_t)((hi << (2 * k)) & 0xC0);
                if (grp[k] == 0xFF && hi_bits == 0xC0) {
                    grp[k] = 0x16; // no codeword; decodes as $FF all the same
                    planted = true;
                }
            }
        }
        if (planted)
            ASSERT_TRUE(decode_sector(out_tag, out, mark, end, &t, &sd, &sc) == NULL);
    }
    ASSERT_TRUE(planted);
}

// ---------------------------------------------------------------------------
// Media descriptor
// ---------------------------------------------------------------------------

// The four Macintosh floppy capacities, each pinning an encoding, a side count
// and a sector layout, 720K included (an MFM DD disk, not GCR and not a hard
// disk).
TEST(test_media_descriptor) {
    struct {
        uint64_t size;
        bool mfm, hd;
        int sides, mfm_spt;
    } cases[] = {
        {400 * 1024,  false, false, 1, 0 },
        {800 * 1024,  false, false, 2, 0 },
        {720 * 1024,  true,  false, 2, 9 },
        {1440 * 1024, true,  true,  2, 18},
    };
    for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        image_t img;
        memset(&img, 0, sizeof img);
        img.raw_size = cases[i].size;
        floppy_media_t m;
        ASSERT_TRUE(floppy_media_from_image(&img, &m));
        ASSERT_TRUE(m.valid);
        ASSERT_EQ_INT(m.mfm, cases[i].mfm);
        ASSERT_EQ_INT(m.hd, cases[i].hd);
        ASSERT_EQ_INT(m.sides, cases[i].sides);
        ASSERT_EQ_INT(m.mfm_spt, cases[i].mfm_spt);
        ASSERT_TRUE(m.img == &img);
        // The predicate callers should ask with, rather than == MFM1440.
        ASSERT_EQ_INT(image_layout_is_mfm(image_layout(&img)), cases[i].mfm);
        ASSERT_TRUE(image_layout(&img) != IMAGE_LAYOUT_NONE);
    }

    // An empty drive and a hard disk are both "not a floppy geometry".
    floppy_media_t m;
    ASSERT_TRUE(!floppy_media_from_image(NULL, &m));
    ASSERT_TRUE(!m.valid);
    image_t hd;
    memset(&hd, 0, sizeof hd);
    hd.raw_size = 20u * 1024 * 1024;
    ASSERT_TRUE(!floppy_media_from_image(&hd, &m));
    ASSERT_TRUE(image_layout(&hd) == IMAGE_LAYOUT_NONE);
}

// The medium's CLASS and its FORMAT are different facts.  An 800K image and a
// 720K image are one kind of media -- double density -- carrying two different
// formats, and a DD disk moves between them every time it is reformatted.  The
// file's byte size can only ever say the first, and a framing predicate on
// the media needs the second.
TEST(test_media_class_vs_format) {
    image_t img;
    memset(&img, 0, sizeof img);
    floppy_media_t m;

    // Every DD format shares one class.
    const uint64_t dd[] = {400 * 1024, 800 * 1024, 720 * 1024};
    for (unsigned i = 0; i < sizeof dd / sizeof dd[0]; i++) {
        img.raw_size = dd[i];
        ASSERT_TRUE(floppy_media_from_image(&img, &m));
        ASSERT_TRUE(!m.hd); // class: double density
    }
    img.raw_size = 1440 * 1024;
    ASSERT_TRUE(floppy_media_from_image(&img, &m));
    ASSERT_TRUE(m.hd);

    // The format that a size implies is only the starting guess.
    img.raw_size = 800 * 1024;
    ASSERT_TRUE(floppy_media_from_image(&img, &m));
    ASSERT_EQ_INT(m.format, FLOPPY_FMT_GCR_800K);
    ASSERT_TRUE(!m.mfm);

    // Reformatting that same DD medium as MFM changes the format, not the
    // class -- and everything derived from the format follows.
    floppy_media_apply_format(&m, FLOPPY_FMT_MFM_720K);
    ASSERT_EQ_INT(m.format, FLOPPY_FMT_MFM_720K);
    ASSERT_TRUE(m.mfm);
    ASSERT_TRUE(!m.hd); // still a DD disk
    ASSERT_EQ_INT(m.mfm_spt, 9);
    ASSERT_EQ_INT(m.sides, 2);
    ASSERT_EQ_INT(floppy_media_spt(&m, 0), 9);
    ASSERT_EQ_INT(floppy_media_spt(&m, 79), 9); // uniform, unlike GCR

    // floppy_format_is_mfm is the predicate the ISM framing check compares to.
    ASSERT_TRUE(!floppy_format_is_mfm(FLOPPY_FMT_GCR_400K));
    ASSERT_TRUE(!floppy_format_is_mfm(FLOPPY_FMT_GCR_800K));
    ASSERT_TRUE(floppy_format_is_mfm(FLOPPY_FMT_MFM_720K));
    ASSERT_TRUE(floppy_format_is_mfm(FLOPPY_FMT_MFM_1440K));
}

// MFM tracks are uniform; GCR tracks are zoned.  Both must agree with the
// zone helpers, since the engine reaches sectors through this one function.
TEST(test_media_sector_offset) {
    image_t img;
    memset(&img, 0, sizeof img);
    floppy_media_t m;

    img.raw_size = 1440 * 1024; // 1440K: 18 spt, uniform
    ASSERT_TRUE(floppy_media_from_image(&img, &m));
    ASSERT_EQ_INT(floppy_media_spt(&m, 0), 18);
    ASSERT_EQ_INT(floppy_media_spt(&m, 79), 18);
    ASSERT_EQ_INT((int)floppy_media_sector_offset(&m, 0, 0, 0), 0);
    ASSERT_EQ_INT((int)floppy_media_sector_offset(&m, 0, 1, 0), 18 * 512);
    ASSERT_EQ_INT((int)floppy_media_sector_offset(&m, 1, 0, 0), 2 * 18 * 512);

    img.raw_size = 720 * 1024; // 720K: 9 spt
    ASSERT_TRUE(floppy_media_from_image(&img, &m));
    ASSERT_EQ_INT(floppy_media_spt(&m, 40), 9);
    ASSERT_EQ_INT((int)floppy_media_sector_offset(&m, 1, 0, 0), 2 * 9 * 512);

    img.raw_size = 800 * 1024; // 800K GCR: zoned, and the offset accumulates
    ASSERT_TRUE(floppy_media_from_image(&img, &m));
    ASSERT_EQ_INT(floppy_media_spt(&m, 0), 12);
    ASSERT_EQ_INT(floppy_media_spt(&m, 79), 8);
    ASSERT_EQ_INT((int)floppy_media_sector_offset(&m, 0, 1, 0), 12 * 512);
    ASSERT_EQ_INT((int)floppy_media_sector_offset(&m, 0, 0, 3), 3 * 512);
}

// The shared rotation model (floppy_media_rev_ns / _next_header), which the
// SWIM3 and New Age transfer engines both time their media by.  The speed is
// the drive's: 1.44 MB at 300 rpm, 720 KB at 600, GCR at the zone's speed.
TEST(test_media_rotation) {
    image_t img;
    memset(&img, 0, sizeof img);
    floppy_media_t m;

    img.raw_size = 1440 * 1024;
    ASSERT_TRUE(floppy_media_from_image(&img, &m));
    ASSERT_EQ_INT((int)(floppy_media_rev_ns(&m, 0) / 1e3), 200000); // 300 rpm

    img.raw_size = 720 * 1024;
    ASSERT_TRUE(floppy_media_from_image(&img, &m));
    ASSERT_EQ_INT((int)(floppy_media_rev_ns(&m, 0) / 1e3), 100000); // 600 rpm

    img.raw_size = 800 * 1024; // GCR: the zone's speed
    ASSERT_TRUE(floppy_media_from_image(&img, &m));
    ASSERT_TRUE(floppy_media_rev_ns(&m, 0) == 60.0e9 / 394.0);
    ASSERT_TRUE(floppy_media_rev_ns(&m, 79) == 60.0e9 / 590.0);

    // Headers pass one slot apart, wrapping at the sector count.  A caller
    // standing exactly on a slot boundary -- an event aimed at a header --
    // is handed the NEXT header, not the one just delivered, even when the
    // division comes out a hair under the integer.
    img.raw_size = 1440 * 1024;
    ASSERT_TRUE(floppy_media_from_image(&img, &m));
    double rev = floppy_media_rev_ns(&m, 0);
    double slot = rev / 18.0;
    double delay = 0;
    ASSERT_EQ_INT(floppy_media_next_header(&m, 0, rev, 0.0, &delay), 1);
    ASSERT_TRUE(delay == slot);
    ASSERT_EQ_INT(floppy_media_next_header(&m, 0, rev, 5.0 * slot - 1e-6, &delay), 6);
    ASSERT_EQ_INT(floppy_media_next_header(&m, 0, rev, 17.5 * slot, &delay), 0); // wraps
    ASSERT_TRUE(delay > 0.49 * slot && delay < 0.51 * slot);
}

// The shared sector access refuses what the medium does not have before it
// touches the image.
TEST(test_media_sector_bounds) {
    image_t img;
    memset(&img, 0, sizeof img);
    floppy_media_t m;
    uint8_t buf[512];

    img.raw_size = 400 * 1024; // 400K: one side, 12 sectors on track 0
    ASSERT_TRUE(floppy_media_from_image(&img, &m));
    ASSERT_TRUE(!floppy_media_read_sector(&m, 0, 1, 0, buf)); // no side 1
    ASSERT_TRUE(!floppy_media_read_sector(&m, 0, 0, 12, buf)); // no sector 12
    ASSERT_TRUE(!floppy_media_read_sector(&m, 0, 0, -1, buf));
    ASSERT_TRUE(!floppy_media_write_sector(&m, 0, 0, 0, buf)); // read-only image
}

// Apple's driver asks whether a SWIM is in ISM mode by writing the phase
// register and reading it back: with no drive enabled the IWM registers read
// all ones there, and only the ISM's give the value back.
TEST(test_swim_iwm_mode_does_not_read_back_a_write) {
    static floppy_t fd;
    iwm_t *iwm = iwm_init(&fd, true);
    ASSERT_TRUE(iwm != NULL);
    iwm->mode = 0x17; // asynchronous, as the driver runs it
    iwm_reg_write(iwm, 4, 0xF5);
    ASSERT_EQ_INT(0xFF, iwm_reg_read(iwm, 12, false));

    iwm->in_ism_mode = true;
    iwm_reg_write(iwm, 4, 0xF5);
    ASSERT_EQ_INT(0xF5, iwm_reg_read(iwm, 12, false));
    iwm_delete(iwm);
}

int main(void) {
    RUN(test_sectors_per_track);
    RUN(test_track_rpm);
    RUN(test_disk_image_offset);
    RUN(test_track_length_by_zone);
    RUN(test_sector_round_trip);
    RUN(test_sector_round_trip_edge_payloads);
    RUN(test_track_round_trip);
    RUN(test_track_unreadable_sector_fails_its_checksum);
    RUN(test_decode_sector_rejects_corruption);
    RUN(test_encode_sector_golden);
    RUN(test_decode_sector_rejects_illegal_data_codeword);
    RUN(test_media_descriptor);
    RUN(test_media_class_vs_format);
    RUN(test_media_sector_offset);
    RUN(test_media_rotation);
    RUN(test_media_sector_bounds);
    RUN(test_mfm_sector_layout);
    RUN(test_write_through_detects_sector_boundary);
    RUN(test_write_through_rejects_side_beyond_medium);
    RUN(test_swim_write_addressed_by_id_field);
    RUN(test_register_strides);
    RUN(test_swim_enables_follow_the_mode_register);
    RUN(test_swim_motor_off_timer_holds_the_enable);
    RUN(test_swim_iwm_mode_does_not_read_back_a_write);
    printf("All floppy tests passed\n");
    return 0;
}
