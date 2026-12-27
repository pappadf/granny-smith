// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// floppy_internal.h
// Internal shared types, constants, and structs of the floppy subsystem: the
// drive set (floppy.c, floppy_gcr.c) and the IWM/SWIM beside it (iwm.c).
// This header is NOT part of the public API; include it only from those.
//
// The Sony zone geometry that machine files legitimately need lives in the
// public floppy_geometry.h instead -- lisa_fdc.c used to include THIS header
// for it, in violation of the rule above.

#ifndef FLOPPY_INTERNAL_H
#define FLOPPY_INTERNAL_H

#include "checkpoint.h"
#include "floppy.h" // FLOPPY_NUM_DRIVES, FLOPPY_TYPE_*
#include "floppy_geometry.h" // zone helpers + floppy_media_t (public API)
#include "image.h"
#include "image_class.h"
#include "memory.h"
#include "scheduler.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// ============================================================================
// Drive and Track Geometry
// ============================================================================

#define NUM_DRIVES FLOPPY_NUM_DRIVES // see floppy.h
#define NUM_TRACKS FLOPPY_NUM_TRACKS // see floppy_geometry.h
#define NUM_SIDES  FLOPPY_NUM_SIDES // see floppy_geometry.h

// No track buffer is longer than this: a drive's are ~6,200-9,400 bytes,
// and a capture's revolution frames to at most one byte per eight of its
// cells (the MOOF reader converts no flux track past 8 Mi cells).  The bound
// a restored head position is checked against before its track is built.
#define FLOPPY_TRACK_BYTES_MAX (2 * 1024 * 1024)

// Time in nanoseconds for motor spin-up (400 ms)
#define MOTOR_SPINUP_TIME_NS (400ULL * 1000000ULL)

// Step settle: /STEP reads 0 for this long after a step.  10 µs, not the
// drive's 12 ms step and 30 ms settle -- see
// docs/internals/core/peripherals/floppy.md.
#define STEP_SETTLE_TIME_NS (10ULL * 1000ULL)

// Motor speed settle time after stepping across a speed-zone boundary.
// /READY deasserts until the motor reaches the new target RPM.
#define SPEED_SETTLE_TIME_NS (5ULL * 1000000ULL)

// ============================================================================
// IWM State Control Line Bits
// ============================================================================

#define IWM_LINE_CA0    0x01
#define IWM_LINE_CA1    0x02
#define IWM_LINE_CA2    0x04
#define IWM_LINE_LSTRB  0x08
#define IWM_LINE_ENABLE 0x10
#define IWM_LINE_SELECT 0x20
#define IWM_LINE_Q6     0x40
#define IWM_LINE_Q7     0x80

// Helper macros to access IWM lines by name
#define IWM_CA0(f)    (((f)->iwm_lines & IWM_LINE_CA0) != 0)
#define IWM_CA1(f)    (((f)->iwm_lines & IWM_LINE_CA1) != 0)
#define IWM_CA2(f)    (((f)->iwm_lines & IWM_LINE_CA2) != 0)
#define IWM_LSTRB(f)  (((f)->iwm_lines & IWM_LINE_LSTRB) != 0)
#define IWM_ENABLE(f) (((f)->iwm_lines & IWM_LINE_ENABLE) != 0)
#define IWM_SELECT(f) (((f)->iwm_lines & IWM_LINE_SELECT) != 0)
#define IWM_Q6(f)     (((f)->iwm_lines & IWM_LINE_Q6) != 0)
#define IWM_Q7(f)     (((f)->iwm_lines & IWM_LINE_Q7) != 0)

// The drive a drive-enable line reaches: `line` 0 is /ENBL1, 1 is /ENBL2.
// Normally drive 0 and drive 1, but a board's drive-select line may steer
// /ENBL1 to the other drive and /ENBL2 to no drive at all
// (floppy_drive_sel_in): FLOPPY_NO_DRIVE, which every caller treats as a
// drive select the machine does not cable.
#define FLOPPY_NO_DRIVE NUM_DRIVES
static inline int floppy_enbl_drive(const struct floppy *f, int line);

// Current drive index (0 or 1, or FLOPPY_NO_DRIVE)
#define DRIVE_INDEX(f) floppy_enbl_drive((f)->fd, IWM_SELECT(f) ? 1 : 0)
// The drive the ISM mode register's DRIVE1/DRIVE2 enables select (DRIVE2
// selects drive 1; DRIVE1, or neither, drive 0)
#define ISM_DRIVE_INDEX(f) floppy_enbl_drive((f)->fd, ((f)->ism_mode & ISM_MODE_DRIVE2) ? 1 : 0)

// ============================================================================
// IWM Mode Register Bits
// ============================================================================

#define IWM_MODE_LATCH   0x01
#define IWM_MODE_ASYNC   0x02
#define IWM_MODE_NOTIMER 0x04
#define IWM_MODE_FAST    0x08
#define IWM_MODE_8MHZ    0x10
#define IWM_MODE_TEST    0x20

// ============================================================================
// IWM Status/Handshake Register Bits
// ============================================================================

#define IWM_STATUS_MODE   0x1F
#define IWM_STATUS_ENABLE 0x20
#define IWM_STATUS_SENSE  0x80

#define IWM_HDSHK_RES      0x3F
#define IWM_HDSHK_WRITE    0x40
#define IWM_HDSHK_WB_EMTPY 0x80

// ============================================================================
// ISM (SWIM-specific) Constants
// ============================================================================

// ISM mode register bits
#define ISM_MODE_CLEAR_FIFO 0x01
#define ISM_MODE_DRIVE1     0x02
#define ISM_MODE_DRIVE2     0x04
#define ISM_MODE_ACTION     0x08
#define ISM_MODE_WRITE      0x10
#define ISM_MODE_HDSEL      0x20
#define ISM_MODE_ISM_IWM    0x40
#define ISM_MODE_MOTOR_ON   0x80

// ISM setup register bits
#define ISM_SETUP_HDSEL_EN   0x01
#define ISM_SETUP_SEL35      0x02
#define ISM_SETUP_GCR        0x04
#define ISM_SETUP_FCLK_DIV2  0x08
#define ISM_SETUP_ENABLE_ECM 0x10
#define ISM_SETUP_IBM_DRIVE  0x20
#define ISM_SETUP_TRANS_DIS  0x40
#define ISM_SETUP_MOTOR_TMO  0x80

// ISM error register bits
// UNDERRUN is defined by the ISM ASIC spec in BOTH directions: write mode --
// the FIFO emptied and the processor has not written another byte; read mode --
// the FIFO holds two bytes and the processor is not reading them fast enough.
// NEITHER direction is raised, and the reasons differ:
//   read  -- the condition is now detectable (the paced engine can find the
//            FIFO full), but on the chip a full FIFO means the byte is LOST,
//            and this engine merely skips the delivery.  Raising the bit is
//            therefore stricter than the model's own behaviour, and it fires on
//            every normal transfer because the emulated CPU's poll loop takes
//            more than one 16 us slot.  Verified: doing so breaks
//            se30-format-hd, se30-mactest and iicx-mactest.
//   write -- writes are drained at the register rather than paced (see
//            ism_write_shifter_take), so a shifter that does not run on a clock
//            can never find the FIFO empty.
// Both want more fidelity than this model has.  The two ISM_ERR_OVERRUN
// assignments, by contrast, are both correct per the same spec.
#define ISM_ERR_UNDERRUN     0x01
#define ISM_ERR_MARK_IN_DATA 0x02
#define ISM_ERR_OVERRUN      0x04

// ISM handshake register bits
#define ISM_HDSHK_MARK_BYTE 0x01
#define ISM_HDSHK_CRC_NZ    0x02
#define ISM_HDSHK_RDDATA    0x04
#define ISM_HDSHK_SENSE     0x08
#define ISM_HDSHK_MOTOR_ON  0x10
#define ISM_HDSHK_ERROR     0x20
#define ISM_HDSHK_DAT2BYTE  0x40
#define ISM_HDSHK_DAT1BYTE  0x80

// ISM FIFO capacity
#define ISM_FIFO_SIZE 2

// IWM->ISM mode switch: expected bit-6 pattern in 4 consecutive mode writes
extern const uint8_t ISM_SWITCH_PATTERN[4];

// MFM sector buffer size
#define MFM_SECTOR_BUF_SIZE 768

// Offset of the first data byte in the MFM sector buffer
#define MFM_DATA_START_OFFSET 60

// ============================================================================
// Shared Types
// ============================================================================

// Represents a single disk track with GCR-encoded data
typedef struct floppy_track {
    size_t size; // encoded track size
    bool modified; // true if track has been written to
    bool weak; // a captured track with weak runs, redrawn at every index
               // (iwm_track_index); false once the guest writes into it.
               // Plain data: a restore rebuilds draw `draw` from it.
    uint32_t draw; // the weak track's draw: the drive's revolution when it was made
    uint8_t *data; // the encoded GCR bytes, or NULL until the track is touched.
                   // Never saved: the drive's block carries each track's plain
                   // fields one by one, and a residue's bytes
} floppy_track_t;

// Represents a physical floppy drive with head position and motor state.
// Its object (<floppy>.drive[N]) saves it as its own block: the plain data
// before `tracks`, then each track's fields (floppy.c).
typedef struct floppy_drive {
    bool dirtn; // step direction: 0=inward (higher tracks), 1=outward
    bool mfm_mode; // a SuperDrive's GCR/MFM mode latch (forgotten at motor-off)
    bool motoron; // motor signal (active low: true=off, false=on)
    bool motor_spinning_up; // true during motor spin-up period
    bool speed_settling; // true while motor adjusts RPM after zone change
    int step_settle_count; // >0 while step is settling; cleared by scheduler event
    int track; // current head position (0-79)
    int offset; // byte offset within current track
    int data_side; // latched head side for data I/O
    int write_hdr_start; // offset of the D5 AA 96 of the sector being written,
                         // or -1 when no header has passed under the head since
                         // the last completed sector (GCR write-through)
    uint32_t revolution; // index passes under a guest read of a weak track:
                         // the draw counter behind weak bits (iwm_track_index)
    floppy_track_t tracks[NUM_SIDES][NUM_TRACKS]; // GCR encoded track data
} floppy_drive_t;
CHECKPOINT_PREFIX(floppy_drive_t, tracks);

// ============================================================================
// Unified Floppy Controller Struct
// ============================================================================

// Per-drive back-link used as instance_data on each drive entry object
// so accessors recover (floppy, slot) cheaply.
typedef struct {
    struct floppy *floppy;
    int slot;
} floppy_drive_link_t;

// The drive set: the drives one controller cables (machine.floppy and its
// drive[N]), with their media.  Every controller drives it -- the IWM and the
// SWIM through their own register file (iwm_t, beside it), the SWIM III, the
// New Age and the IIfx's SWIM IOP from their own models -- through the Sony
// drive protocol (sony_drive_sense, sony_drive_strobe) and the mechanics
// calls (floppy_mech_*).
typedef struct floppy floppy_t;
typedef struct iwm iwm_t;
struct floppy {
    // === Plain data: the drive set's block (its prefix, up to `drives`) ===

    // The controller that drives them (FLOPPY_TYPE_*): a construction
    // parameter, checked against a restored block
    floppy_type_t type;
    // The head-select line at the drives (VIA1 PA5 on the 68K boards; the
    // address's SEL bit of a Sony register)
    bool sel;

    // === Not the drive set's block ===

    // The drive state machines: each is its drive object's block
    floppy_drive_t drives[NUM_DRIVES];

    image_t *disk[NUM_DRIVES]; // disk image pointers
    struct scheduler *scheduler; // scheduler for timed events
    // The IWM or SWIM register file driving the drives, its own allocation
    // (NULL for the SWIM III and the New Age, whose models are their own)
    iwm_t *iwm;
    // Does the controller time the drive mechanics -- the motor spin-up and
    // the step and speed settles the drive reports on /READY and /STEP?  The
    // IWM and the SWIM do, and their drivers poll for them; the SWIM III and
    // the New Age leave the timing to their own models or the driver.
    bool timed;
    // A SuperDrive (the SWIM's, the SWIM III's, the New Age's): it answers
    // the SuperDrive sense registers and takes the MFM mode commands; the
    // IWM's 400K/800K drive does not.
    bool superdrive;
    sched_event_t ev_motor_spinup, ev_step_settle, ev_speed_settle; // its event types (scheduler handles)

    // Object-tree binding — lifetime tied to floppy_init / floppy_delete.
    struct object *object; // top-level floppy node
    struct object *controller_object; // floppy.controller node (the register file)
    struct object *drives_object; // floppy.drive collection child
    struct object *drive_objects[NUM_DRIVES]; // per-drive entry objects
    image_node_t image_nodes[NUM_DRIVES]; // each drive as a bay: this floppy and the drive (image_class.h)
    // Per-drive back-link used as instance_data for each drive entry.
    floppy_drive_link_t drive_links[NUM_DRIVES];
    // How many of the controller's NUM_DRIVES the machine has cabled
    // (its profile's floppy_slots).  The chip always has two drive selects;
    // a one-drive Mac simply has nothing on the second, and neither the host
    // nor the object model may put a disk there.  Set from the profile at
    // every build, so not checkpointed.
    int n_drives;
    // The spindle speed the board's disk-speed PWM commands, in rpm, for a
    // drive with no speed control of its own (the 128K's and 512K's
    // single-sided 400K drive); 0 = the drive regulates itself by track zone.
    // Re-sent by the board every VBL, so not checkpointed.
    double pwm_rpm;
    // The board's drive-select line (floppy_drive_sel_in), NULL when the
    // board does not steer the enables.  A connection, and the level is the
    // board's state, so nothing here is checkpointed.
    const line_t *drive_sel;
};

// The drive set's block: its plain data, before the drives
CHECKPOINT_PREFIX(floppy_t, drives);

// The IWM, or a SWIM -- an IWM with the ISM beside it: the register file that
// drives a drive set on the 68K Macintoshes (FLOPPY_TYPE_IWM and
// FLOPPY_TYPE_SWIM), its own allocation beside the drive set (iwm.c).
struct iwm {
    // === Plain data: the chip's block (its prefix, up to `fd`) ===

    // IWM controller state (shared drive interface)
    uint8_t iwm_lines; // packed IWM state lines (CA0-Q7)
    uint8_t mode; // IWM mode register

    // SWIM mode tracking
    bool in_ism_mode; // true = ISM mode active
    uint8_t mode_switch_count; // 0-4: position in IWM->ISM 4-write sequence
    uint8_t iwm_write_latch; // SWIM echoes last data bus byte on read
    bool iwm_latch_valid; // true after write, cleared after read

    // ISM registers
    uint8_t ism_mode; // mode/status register
    uint8_t ism_setup; // setup register
    uint8_t ism_error; // error register (read-clears)
    uint8_t ism_phase; // phase register (reset: 0xF0)
    uint8_t ism_param[16]; // parameter RAM (16 bytes)
    uint8_t ism_param_idx; // parameter RAM pointer
    uint8_t ism_iwm_config; // IWM configuration register

    // ISM FIFO
    uint8_t ism_fifo[ISM_FIFO_SIZE]; // 2-byte FIFO
    uint8_t ism_fifo_count; // bytes currently in FIFO (0-2)
    bool ism_fifo_mark[ISM_FIFO_SIZE]; // mark flag per FIFO byte

    // ISM CRC state
    uint16_t ism_crc; // running CRC-CCITT-16
    bool ism_service_armed; // an ISM transfer service slot is pending

    // MFM sector-level emulation state
    uint8_t mfm_sector_buf[MFM_SECTOR_BUF_SIZE]; // pre-built sector data
    uint16_t mfm_buf_pos; // current read position
    uint16_t mfm_buf_len; // valid bytes in sector buffer
    uint8_t mfm_cur_sector; // current sector number (1-based)
    uint8_t mfm_cur_track; // current track for MFM read
    uint8_t mfm_cur_side; // current side for MFM read
    bool mfm_sector_mark[MFM_SECTOR_BUF_SIZE]; // per-byte mark flags

    // ISM write capture state (persists sector writes to disk image)
    uint8_t ism_write_buf[512]; // captured sector data payload
    uint16_t ism_write_pos; // bytes captured so far (0-512)
    uint8_t ism_write_state; // 0=scanning for an address mark, 1=capturing data, 2=capturing an ID field
    uint8_t ism_write_a1_count; // consecutive $A1 mark bytes seen
    uint8_t ism_write_id[4]; // C/H/R/N of the ID field written ahead of the next data field
    uint8_t ism_write_id_pos; // ID field bytes captured so far (0-4)
    bool ism_write_id_valid; // ism_write_id is complete and addresses the next data field

    // The drive whose enable the motor-off timer holds low after Motor-On
    // cleared (-1: none); its expiry is the drive set's pending event
    int8_t timer_drive;

    // === Not the chip's block ===

    struct floppy *fd; // the drives it drives
    bool swim; // the ISM is there: a SWIM, not a plain IWM
    // The drive whose /ENBL the chip holds low (-1: none), as last seen by
    // floppy_enbl_update.  Derived from the registers above, so it is not in
    // the checkpoint: a load recomputes it.
    int enbl_drive;
    sched_event_t ev_ism_service; // the ISM's transfer slot (an event of the drive set's node)
    sched_event_t ev_motor_timer; // the motor-off timer's expiry (likewise)
};
CHECKPOINT_PREFIX(iwm_t, fd);

// See DRIVE_INDEX above.
static inline int floppy_enbl_drive(const struct floppy *f, int line) {
    if (!f->drive_sel)
        return line & 1;
    return (line & 1) ? FLOPPY_NO_DRIVE : line_get(f->drive_sel) ? 1 : 0;
}

// The one "no drive" test for a drive select (DRIVE_INDEX, ISM_DRIVE_INDEX):
// the drive `drv` names, or NULL when it reaches no drive -- FLOPPY_NO_DRIVE,
// or a position past the drives the machine cables (n_drives).  Every path
// that acts on the selected drive goes through this or floppy_cabled_disk,
// so none can index drives[FLOPPY_NO_DRIVE].
static inline floppy_drive_t *floppy_cabled_drive(struct floppy *f, int drv) {
    return (drv >= 0 && drv < f->n_drives) ? &f->drives[drv] : NULL;
}

// The medium in the drive `drv` names: NULL with no disk, or no drive.
static inline image_t *floppy_cabled_disk(const struct floppy *f, int drv) {
    return (drv >= 0 && drv < f->n_drives) ? f->disk[drv] : NULL;
}

// ============================================================================
// Shared Utility Functions (parameterized, no struct dependency)
// ============================================================================

// Returns the approximate GCR-encoded length for a track
size_t iwm_track_length(int track);

// Returns the rotational speed (RPM) for a given track
int iwm_track_rpm(int track);

// Returns the number of sectors for a given track (varies by zone)
int iwm_sectors_per_track(int track);

// Calculates the byte offset into a disk image for a given track and side
size_t iwm_disk_image_offset(int track, int side, int num_sides);

// Determines the number of sides based on disk image type
int iwm_image_num_sides(image_t *img);

// Calculates TACH signal state (60 pulses per revolution)
int iwm_tach_signal(struct scheduler *scheduler, floppy_drive_t *drive, double pwm_rpm, const char **reason);

// Returns a pointer to GCR data for the given drive/image/side, encoding on demand
uint8_t *iwm_track_data(floppy_drive_t *drive, image_t *img, int sel, struct scheduler *scheduler);
// The head has just passed the index of the track iwm_track_data last
// handed out for (drive, sel) during a guest read (the read position
// wrapped to 0).  A weak track (a captured one with weak runs, unwritten)
// takes its next draw: the drive's revolution counter advances and the
// buffer is rebuilt with fresh noise in its weak runs, so each revolution
// reads differently, reproducibly.  Returns the track's buffer, which may
// be new and of another length (floppy_track_len); any other track's is
// returned unchanged.
uint8_t *iwm_track_index(floppy_drive_t *drive, image_t *img, int sel);
// The same track as an inspection sees it, caching nothing: the cached
// track, the track a captured disk would build (in a scratch buffer), or an
// all-sync ($FF) track where none is built yet.  Its length in *len.
const uint8_t *iwm_track_data_peek(const floppy_drive_t *drive, image_t *img, int sel, size_t *len);

// The length of a drive's (side, track) buffer: the track's own once built
// (a captured track is as long as the capture's revolution), else the
// zone's.  Keyed on the buffer being there: `size` is checkpointed plain
// data and may be stale without it.
size_t floppy_track_len(const floppy_drive_t *drive, int side, int track);

// Writes any modified GCR tracks back to the underlying disk image
void iwm_flush_modified_tracks(floppy_drive_t *drive, image_t *img, int drive_index);

// Called after each byte the guest writes into a GCR track buffer.  When the
// byte completes a decodable sector, writes that sector through to the image.
// See the comment at the definition (floppy_gcr.c) for why this exists.
void iwm_write_through(floppy_drive_t *drive, image_t *img, int drive_index, int side);

// The GCR codec (codeword tables, sector nibblizer, address field) is gcr.h.

// ============================================================================
// The drive set (floppy.c); the Sony drive protocol itself is in floppy.h
// ============================================================================

// Motor spin-up done (the drive set's event)
void floppy_motor_spinup_callback(void *source, uint64_t data);

// A drive whose /ENBL went high presets its control latches (motor off,
// /DIRTN 0): the drive spec's rule, for the chip that drives /ENBL.
void floppy_drive_preset_latches(floppy_t *fd, int drv);

// ============================================================================
// The IWM and the SWIM (iwm.c)
// ============================================================================

// The chip as built (floppy_init, for a drive set of FLOPPY_TYPE_IWM or
// FLOPPY_TYPE_SWIM): its registers at power-on, its event types registered
// on the drive set's node.  NULL out of memory.
iwm_t *iwm_init(floppy_t *fd, bool swim);
void iwm_delete(iwm_t *iwm);
// Bus /RESET: the IWM's state bits and mode register, the SWIM's ISM
// register file, and both enables high (the drives preset their latches).
void iwm_reset(iwm_t *iwm);
// The chip's block, saved and loaded with the drive set's; a load checks
// what later code indexes with (false: refuse the restore).
void iwm_save(iwm_t *iwm, checkpoint_t *checkpoint);
bool iwm_load(iwm_t *iwm, checkpoint_t *checkpoint);
bool iwm_restored_state_valid(const iwm_t *iwm);

// The register file by its four select pins
uint8_t iwm_reg_read(iwm_t *iwm, unsigned reg, bool peek);
void iwm_reg_write(iwm_t *iwm, unsigned reg, uint8_t value);

// The head-select line moved (floppy_set_sel_signal): a SWIM latches the
// selected drive's data side from it while the drive is not enabled.
void iwm_sel_changed(iwm_t *iwm, bool was);

// Re-derives which drive the chip enables (/ENBL low) after a change to the
// IWM state bits, the ISM mode register or the IWM/ISM switch, and presets
// the control latches of a drive that lost its enable.
void floppy_enbl_update(iwm_t *iwm);

#endif // FLOPPY_INTERNAL_H
