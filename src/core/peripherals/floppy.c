// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// floppy.c
// The drive set: the Sony drives a floppy controller cables, their media,
// the drive mechanics (motor, head, settles), the Sony drive protocol every
// controller speaks (sony_drive_sense, sony_drive_strobe), insert and eject,
// checkpoints and the object model (machine.floppy, drive[N]).  The IWM and
// the SWIM are iwm.c; the SWIM III, the New Age and the SWIM IOP their own
// models.

#include "floppy.h"
#include "description.h"
#include "floppy_internal.h"
#include "log.h"
#include "memory_iface_sized.h"
#include "event/event.h"

static void floppy_notify_present(floppy_t *floppy, int drive, bool present);
#include "checkpoint.h"
#include "gs_assert.h"
#include "memory.h"
#include "object.h"
#include "object_order.h"
#include "shell.h"
#include "system.h"
#include "system_internal.h"
#include "value.h"

// Forward declarations — class descriptors are at the bottom of the file but
// floppy_init / floppy_delete reference them.
const class_desc_t *floppy_class_for(int type);
static const class_desc_t floppy_drive_class;
static const class_desc_t floppy_drives_collection_class;
static const class_desc_t floppy_controller_class;

#include <assert.h>
#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "image.h"
#include "image_moof.h"
#include "media.h"

// One shared gate for the whole subsystem -- drive mechanics AND every
// controller -- so `log.set role=floppy_controller level=4` turns on the
// register trace, stepping, motor, /TKO, /TACH, GCR encode/flush, eject and
// the SWIM3's DBDMA ring alike.  Each record is of its controller's class
// (LOG_OBJ).  Levels: 2 state changes, 3 per operation, 4+ per register or
// byte.
LOG_SHARED(floppy, .role = "floppy_controller", .classes = {"iwm", "swim", "swim3", "new_age"});

// ============================================================================
// Shared IWM Core Functions (used by both IWM and SWIM code paths)
// ============================================================================

// Callback invoked when step settle period completes
static void floppy_step_settle_callback(void *source, uint64_t data) {
    floppy_t *floppy = (floppy_t *)source;
    int drive_index = (int)data;

    if (drive_index < 0 || drive_index >= NUM_DRIVES) {
        LOG_OBJ(floppy->object, 0, "Drive %d: Invalid drive in step settle callback", drive_index);
        return;
    }

    // /STEP now returns 1 (settled)
    floppy->drives[drive_index].step_settle_count = 0;
    LOG_OBJ(floppy->object, 5, "Drive %d: Step settle complete", drive_index);
}

// Callback invoked when motor speed settle period completes after a zone change
static void floppy_speed_settle_callback(void *source, uint64_t data) {
    floppy_t *floppy = (floppy_t *)source;
    int drive_index = (int)data;

    if (drive_index < 0 || drive_index >= NUM_DRIVES)
        return;

    floppy->drives[drive_index].speed_settling = false;
    LOG_OBJ(floppy->object, 5, "Drive %d: Speed settle complete", drive_index);
}

// One read-head bit, for either side.
//
// On real hardware SENSE reflects raw flux as the disk spins continuously, so
// the byte and bit position come from emulated time.  GCR flux timing:
// ~16.3 us/byte at 489.6 kbit/s, ~2 us/cell.
//
// Everything is computed in uint64: the side-0 copy of this was fixed for
// `(int)` truncation once emulated time passes ~2.1 s, and the side-1 copy --
// the same four lines, pasted -- was not.  After ~35 s `now_ns / 2040.0`
// exceeds INT_MAX and casting the out-of-range double is undefined behaviour,
// so the side-1 sense line returned a constant and any software polling RDDATA1
// for a double-sided read stalled.  Extracted so there is one copy to fix.
//
// An inspection (`peek`) sees the track through iwm_track_data_peek, so it
// encodes and caches nothing.
static int floppy_rddata_bit(floppy_t *floppy, floppy_drive_t *drive, int drv, int side, bool peek) {
    enum { GCR_NS_PER_BYTE = 16340, GCR_NS_PER_BIT = 2040 };
    uint64_t now_ns = (uint64_t)scheduler_time_ns(floppy->scheduler);
    unsigned bit_idx = (unsigned)((now_ns / GCR_NS_PER_BIT) & 7);

    size_t trk_len = 0;
    const uint8_t *data = peek ? iwm_track_data_peek(drive, floppy->disk[drv], side, &trk_len)
                               : iwm_track_data(drive, floppy->disk[drv], side, floppy->scheduler);
    if (!data) {
        // MFM media: no GCR track data, so simulate time-varying flux.
        return (bit_idx < 4) ? 1 : 0;
    }
    if (!peek)
        trk_len = floppy_track_len(drive, side, drive->track); // the track's own length
    size_t byte_pos = (size_t)((now_ns / GCR_NS_PER_BYTE) % trk_len);
    return (data[byte_pos] >> bit_idx) & 1;
}

// Moves a drive's head, for every controller.
//
// `model_settle` says whether the CONTROLLER models the post-seek settle and
// the zone-crossing speed change.  The IWM and SWIM do: the drive deasserts
// /READY while the head settles and while the motor re-reaches the new zone's
// RPM, and their drivers poll it.  SWIM3 does NOT, and that is hardware, not a
// gap -- the SWIM3 ERS is explicit: "Depending on the number of tracks moved
// and motor speed zones crossed a timeout is required before accessing the
// drive after stepping.  This is left to the software."  The chip paces the
// step pulses (80 us apart) and raises step_done; the settle is the driver's
// business.
static void floppy_drive_seek(floppy_t *floppy, unsigned drv, bool outward, int count, bool model_settle) {
    if (!floppy || drv >= NUM_DRIVES || count <= 0)
        return;
    floppy_drive_t *drive = &floppy->drives[drv];
    int old_rpm = iwm_track_rpm(drive->track);

    // The head stops against the mechanical stops rather than running off the
    // platter -- recalibrate is exactly "step outward 80 and look".
    int track = drive->track + (outward ? -count : count);
    if (track < 0)
        track = 0;
    if (track > NUM_TRACKS - 1)
        track = NUM_TRACKS - 1;

    drive->dirtn = outward;
    drive->track = track;
    drive->offset = 0;
    drive->write_hdr_start = -1; // a seek abandons any sector mid-write

    if (!model_settle) {
        LOG_OBJ(floppy->object, 4, "Drive %u: seek %s %d -> track %d", drv, outward ? "out" : "in", count, track);
        return;
    }

    drive->step_settle_count = 1;
    remove_event_by_data(floppy->scheduler, floppy->ev_step_settle, (uint64_t)drv);
    scheduler_new_cpu_event(floppy->scheduler, floppy->ev_step_settle, (uint64_t)drv, 0, STEP_SETTLE_TIME_NS);

    // Zone-crossing step: the motor must change RPM, so /READY deasserts.
    if (old_rpm != iwm_track_rpm(drive->track)) {
        drive->speed_settling = true;
        remove_event_by_data(floppy->scheduler, floppy->ev_speed_settle, (uint64_t)drv);
        scheduler_new_cpu_event(floppy->scheduler, floppy->ev_speed_settle, (uint64_t)drv, 0, SPEED_SETTLE_TIME_NS);
        LOG_OBJ(floppy->object, 2, "Drive %u: Step track %d ZONE CHANGE (%d->%d RPM), speed_settling=1", drv,
                drive->track, old_rpm, iwm_track_rpm(drive->track));
    }
    LOG_OBJ(floppy->object, 3, "Drive %u: Step to track %d (%s)", drv, drive->track, outward ? "outward" : "inward");
}

// Sets a drive's motor, for every controller.
//
// `model_spinup` says whether the CONTROLLER models the spin-up period during
// which the drive deasserts /READY.  The IWM and SWIM do, and their drivers
// poll it.  SWIM3 does not -- nothing on that path consults motor_spinning_up
// (swim3.c reads the motor LATCH through floppy_drive_motor_on), so modelling
// it there would model nothing observable.  Stated rather than left to be
// inferred from two separate entry points.
static void floppy_drive_motor(floppy_t *floppy, unsigned drv, bool on, bool model_spinup) {
    if (!floppy || drv >= NUM_DRIVES)
        return;
    floppy_drive_t *drive = &floppy->drives[drv];
    bool was_off = drive->motoron;
    drive->motoron = !on; // the signal is active low: false = running

    if (!model_spinup) {
        if (was_off == on) // i.e. the latch actually changed
            LOG_OBJ(floppy->object, 2, "Drive %u: motor %s", drv, on ? "on" : "off");
        return;
    }

    sched_event_t spinup = floppy->ev_motor_spinup;

    if (was_off && on) {
        drive->motor_spinning_up = true;
        // By data, not by type alone: remove_event drops EVERY event of the
        // type whatever its data, so on a two-drive machine spinning
        // up drive 1 cancelled drive 0's pending spin-up and left it
        // motor_spinning_up forever -- /READY stuck at 1 for the rest of the
        // run.
        remove_event_by_data(floppy->scheduler, spinup, (uint64_t)drv);
        scheduler_new_cpu_event(floppy->scheduler, spinup, (uint64_t)drv, 0, MOTOR_SPINUP_TIME_NS);
        LOG_OBJ(floppy->object, 2, "Drive %u: Motor ON (spinning up)", drv);
    } else if (!was_off && !on) {
        drive->motor_spinning_up = false;
        remove_event_by_data(floppy->scheduler, spinup, (uint64_t)drv);
        LOG_OBJ(floppy->object, 2, "Drive %u: Motor OFF", drv);
    } else {
        LOG_OBJ(floppy->object, 4, "Drive %u: Motor %s (no change)", drv, drive->motoron ? "off" : "on");
    }
}

// Latches the head side used for data I/O, for every controller.
static void floppy_drive_latch_side(floppy_t *floppy, unsigned drv, int side) {
    if (!floppy || drv >= NUM_DRIVES)
        return;
    floppy->drives[drv].data_side = side ? 1 : 0;
}

// A drive whose /ENBL is high: "the control latches in the drive are preset
// to their inactive states" (Apple 3.5" drive spec 3.2.14) -- /MOTORON = 1
// (motor off; the spin-up a later MotorOn starts is the drive's 400 ms
// again), /DIRTN = 0, /STEP = 1, EJECT = 0.  /STEP and EJECT are not
// latches in this model (a step and an eject run when commanded).
void floppy_drive_preset_latches(floppy_t *floppy, int drv) {
    if (drv < 0 || drv >= NUM_DRIVES)
        return;
    floppy_drive_t *drive = &floppy->drives[drv];
    if (!drive->motoron)
        LOG_OBJ(floppy->object, 2, "Drive %d: /ENBL high, latches preset (motor off)", drv);
    drive->motoron = true;
    drive->motor_spinning_up = false;
    drive->dirtn = false;
    if (floppy->scheduler && floppy->ev_motor_spinup)
        remove_event_by_data(floppy->scheduler, floppy->ev_motor_spinup, (uint64_t)drv);
}

// === The Sony drive protocol ================================================
//
// One table for every controller: the IWM and the SWIM reach it through
// their state lines (iwm.c), the SWIM III through its phase register
// (swim3.c).  The addresses a family answers its own way are the
// controller's, before it asks (floppy_internal.h).

int sony_drive_sense(floppy_t *floppy, int drv, unsigned addr, bool peek) {
    floppy_drive_t *drive = floppy_cabled_drive(floppy, drv);
    if (!drive)
        return 1; // no drive: every sense line floats high, /DRVIN included
    image_t *disk = floppy->disk[drv];
    int ret = 0;
    const char *desc = "unknown";
    switch (addr & 0xFu) {
    case SONY_DIRTN: // active low: 0 when stepping inward
        desc = "/DIRTN";
        ret = drive->dirtn;
        break;
    case SONY_STEP: // 0 while a step settles (the scheduler clears it)
        desc = "/STEP";
        ret = (drive->step_settle_count > 0) ? 0 : 1;
        break;
    case SONY_MOTORON: // active low: 0 when the motor is on
        desc = "/MOTORON";
        ret = drive->motoron;
        break;
    case SONY_EJECT: // the emulated drive has no eject button held
        desc = "EJECT";
        ret = 0;
        break;
    case SONY_RDDATA0:
    case SONY_RDDATA1:
        desc = (addr & 0x8u) ? "RDDATA side1" : "RDDATA side0";
        ret = floppy_rddata_bit(floppy, drive, drv, (addr & 0x8u) ? 1 : 0, peek);
        break;
    case SONY_SUPERDRIVE: // reserved on the 800K drive
        desc = "SuperDrive";
        ret = floppy->superdrive ? 1 : 0;
        break;
    case SONY_SIDES: // every drive modelled is double-sided
        desc = "SIDES";
        ret = 1;
        break;
    case SONY_DRVIN: // active low: the drive is connected
        desc = "/DRVIN";
        ret = 0;
        break;
    case SONY_CSTIN:
        // Active low: a disk in place.  No insertion delay is modelled; if
        // one is ever wanted it needs a writer and a scheduler event, not a
        // read-side counter a debugger's read would move.
        desc = "/CSTIN";
        ret = disk == NULL;
        break;
    case SONY_WRTPRT: // active low: 0 when write-protected (or no disk)
        desc = "/WRTPRT";
        ret = disk ? image_is_writable(disk) : 0;
        break;
    case SONY_TK0: // active low: 0 with the head on track 0
        desc = "/TK0";
        ret = drive->track != 0;
        break;
    case SONY_TACH: {
        const char *tach_reason = NULL;
        desc = "/TACH";
        ret = iwm_tach_signal(floppy->scheduler, drive, floppy->pwm_rpm, &tach_reason);
        break;
    }
    case SONY_MFMMODE: // a SuperDrive's mode latch; nothing on the 800K drive
        desc = "MFM mode";
        ret = floppy->superdrive && drive->mfm_mode;
        break;
    case SONY_READY:
        // Active low: 0 once the drive can read -- a disk in place, the motor
        // on and up to speed, the head settled in its zone's speed.
        desc = "/READY";
        ret = (disk && !drive->motoron && !drive->motor_spinning_up && !drive->speed_settling) ? 0 : 1;
        break;
    case SONY_NEWINTF: // a SuperDrive reports 0 for HD media
    default:
        desc = "NEWINTF";
        ret = (floppy->superdrive && disk && image_layout(disk) == IMAGE_LAYOUT_MFM1440) ? 0 : 1;
        break;
    }
    LOG_OBJ(floppy->object, 6, "Drive %d: Reading %s = %d", drv, desc, ret);
    LOG_OBJ(floppy->object, 8, "  detail: addr=0x%X dirtn=%d motoron=%d track=%d", addr, drive->dirtn ? 1 : 0,
            drive->motoron ? 1 : 0, drive->track);
    return ret;
}

void sony_drive_strobe(floppy_t *floppy, int drv, unsigned addr) {
    floppy_drive_t *drive = floppy_cabled_drive(floppy, drv);
    if (!drive)
        return; // a select that reaches no drive commands nothing
    switch (addr & 0xFu) {
    case SONY_DIRTN: // step direction inward
    case SONY_RDDATA0: // ... outward
        drive->dirtn = (addr & 0x4u) != 0;
        LOG_OBJ(floppy->object, 4, "Drive %d: Direction = %s", drv, drive->dirtn ? "outward" : "inward");
        break;
    case SONY_STEP:
        floppy_drive_seek(floppy, (unsigned)drv, drive->dirtn, 1, floppy->timed);
        break;
    case SONY_MOTORON: // motor on
        floppy_drive_motor(floppy, (unsigned)drv, true, floppy->timed);
        break;
    case SONY_SIDES: // motor off: a SuperDrive forgets its GCR/MFM mode
        floppy_drive_motor(floppy, (unsigned)drv, false, floppy->timed);
        drive->mfm_mode = false;
        break;
    case SONY_DRVIN: // eject
        LOG_OBJ(floppy->object, 2, "Drive %d: Eject requested", drv);
        if (floppy_drive_eject(floppy, (unsigned)drv))
            LOG_OBJ(floppy->object, 2, "Drive %d: Ejected", drv);
        break;
    case SONY_WRTPRT: // MFM mode (SuperDrive)
    case SONY_MFMMODE: // GCR mode
        if (floppy->superdrive)
            drive->mfm_mode = (addr & 0xFu) == SONY_WRTPRT;
        break;
    default: // eject off, disk-in-place resets: latch resets, inert here
        break;
    }
}

// The motor spin-up is done: /READY may go low (the IWM and the SWIM time it)
void floppy_motor_spinup_callback(void *source, uint64_t data) {
    floppy_t *floppy = (floppy_t *)source;
    int drive_index = (int)data;

    if (drive_index < 0 || drive_index >= NUM_DRIVES) {
        LOG_OBJ(floppy->object, 0, "Drive %d: Invalid drive in spin-up callback", drive_index);
        return;
    }

    floppy->drives[drive_index].motor_spinning_up = false;
    LOG_OBJ(floppy->object, 2, "Drive %d: Motor spin-up complete, now ready", drive_index);
}

// ============================================================================
// Public API
// ============================================================================

// The drive-select input the board connects (floppy.h)
const line_t **floppy_drive_sel_in(floppy_t *floppy) {
    return &floppy->drive_sel;
}

// The spindle speed the board's disk-speed PWM commands (0 = self-regulating)
void floppy_set_pwm_rpm(floppy_t *floppy, double rpm) {
    if (floppy)
        floppy->pwm_rpm = rpm;
}

// Sets the VIA-driven SEL signal for head selection
void floppy_set_sel_signal(floppy_t *floppy, bool sel) {
    if (!floppy) {
        LOG_OBJ(NULL, 4, "SEL signal -> %s (deferred, no floppy)", sel ? "high" : "low");
        return;
    }
    bool was = floppy->sel;
    floppy->sel = sel;
    if (floppy->iwm)
        iwm_sel_changed(floppy->iwm, was);
}

// Inserts a disk image into the specified drive
// A drive's disk came or went: the page clears or sets its badge on this
// (it used to poll the drives every tick), and refreshes what it shows at
// `path`, the controller's node, wherever the model puts it.
static void floppy_notify_present(floppy_t *floppy, int drive, bool present) {
    char path[OBJ_PATH_MAX];
    object_compute_path(floppy ? floppy->object : NULL, path, sizeof path);
    event_emitf(GS_EVENT_NOTIFY, "{\"event\":\"floppy\",\"drive\":%d,\"present\":%s,\"path\":\"%s\"}", drive,
                present ? "true" : "false", path);
}

int floppy_insert(floppy_t *floppy, int drive, image_t *disk) {
    // Reachable from user input (fd insert, machine.floppy.drive[N].insert),
    // so the bound is a real check rather than a GS_ASSERT: the assert was
    // signed (a negative index passed it), compiles out under GS_FAST, and
    // even when enabled gs_assert_fail returns and execution continues into
    // the subscript.  Matches floppy_drive_eject below.
    if (!floppy || drive < 0 || drive >= floppy->n_drives)
        return -EINVAL;

    if (floppy->disk[drive] != NULL) {
        LOG_OBJ(floppy->object, 1, "Drive %d: Insert failed - disk already present", drive);
        return -EEXIST;
    }

    // Defence in depth: the shell validates sizes too, but the core API must
    // not accept a medium no drive can present (the image layer classifies
    // floppy images by size: 400K, 800K, 720K and 1440K).
    floppy_media_t media;
    if (disk && !floppy_media_from_image(disk, &media)) {
        LOG_OBJ(floppy->object, 1, "Drive %d: Insert refused - '%s' is not a floppy-sized image", drive,
                image_get_filename(disk) ? image_get_filename(disk) : "<unnamed>");
        return -EINVAL;
    }

    floppy->disk[drive] = disk;
    // The disk is the drive's `image` child, as its description entry says
    if (disk)
        image_mounted(floppy->drive_objects[drive], disk);
    floppy_notify_present(floppy, drive, true);

    // The drive being loaded, not whichever the IWM SELECT line happens to
    // point at: this used to leave a stale offset on the freshly loaded drive
    // and clobber the other drive's in-progress read position.
    floppy->drives[drive].offset = 0;
    const char *name = disk ? image_get_filename(disk) : NULL;
    LOG_OBJ(floppy->object, 2, "Drive %d: Inserted disk '%s' (writable=%d)", drive, name ? name : "<unnamed>",
            disk ? image_is_writable(disk) : 0);

    return 0;
}

// Returns whether a disk is currently inserted in the specified drive
bool floppy_is_inserted(floppy_t *floppy, int drive) {
    if (!floppy || drive < 0 || drive >= NUM_DRIVES)
        return false;
    return floppy->disk[drive] != NULL;
}

// === Read-only views for the object model ===================================

int floppy_get_type(const floppy_t *floppy) {
    return floppy ? floppy->type : 0;
}
bool floppy_get_sel(const floppy_t *floppy) {
    return floppy ? floppy->sel : false;
}
int floppy_drive_track(const floppy_t *floppy, unsigned drive) {
    if (!floppy || drive >= NUM_DRIVES)
        return 0;
    return floppy->drives[drive].track;
}
int floppy_drive_side(const floppy_t *floppy, unsigned drive) {
    if (!floppy || drive >= NUM_DRIVES)
        return 0;
    return floppy->drives[drive].data_side;
}
// The format the medium in this drive carries as one was laid down on it, or
// FLOPPY_FORMAT_NONE when none has been (the image-implied format stands then).  The medium
// keeps it (image_laid_format), so it goes where the disk goes.
int floppy_drive_format(const floppy_t *floppy, unsigned drive) {
    if (!floppy || drive >= NUM_DRIVES)
        return FLOPPY_FORMAT_NONE;
    return image_laid_format(floppy->disk[drive]);
}

void floppy_media_set_format(floppy_t *floppy, unsigned drive, floppy_format_t format) {
    if (!floppy || drive >= NUM_DRIVES || !floppy->disk[drive])
        return;
    if (image_laid_format(floppy->disk[drive]) == (int)format)
        return;
    LOG_OBJ(floppy->object, 2, "Drive %u: medium now carries format %d", drive, (int)format);
    image_set_laid_format(floppy->disk[drive], (int)format);
    // The GCR cache holds nibbles of the OLD format.
    floppy_drive_drop_tracks(floppy, drive);
}

bool floppy_drive_motor_on(const floppy_t *floppy, unsigned drive) {
    if (!floppy || drive >= NUM_DRIVES)
        return false;
    // motoron is active-low: false = motor running.
    return !floppy->drives[drive].motoron;
}

bool floppy_drive_mfm_mode(const floppy_t *floppy, unsigned drive) {
    return floppy && drive < NUM_DRIVES && floppy->drives[drive].mfm_mode;
}
void floppy_drive_set_mfm_mode(floppy_t *floppy, unsigned drive, bool mfm) {
    if (floppy && drive < NUM_DRIVES)
        floppy->drives[drive].mfm_mode = mfm;
}
bool floppy_drive_dirtn(const floppy_t *floppy, unsigned drive) {
    return floppy && drive < NUM_DRIVES && floppy->drives[drive].dirtn;
}

image_t *floppy_drive_image(const floppy_t *floppy, unsigned drive) {
    if (!floppy || drive >= NUM_DRIVES)
        return NULL;
    return floppy->disk[drive];
}

// A restore's medium for a drive (image_node_ops_t.hold): its block holds the
// rest.
static void floppy_node_hold(void *dev, unsigned slot, image_t *img) {
    floppy_t *floppy = dev;
    if (slot < NUM_DRIVES)
        floppy->disk[slot] = img;
}

static const image_node_ops_t floppy_image_ops = {.hold = floppy_node_hold};

// Frees and clears a drive's cached GCR track buffers.  iwm_track_data
// malloc()s a buffer per (side, track) on first touch; zeroing the array
// without freeing first leaks every one of them -- up to ~1.2 MB for a
// fully-read double-sided 800K disk, on a fixed-size wasm heap.
void floppy_drive_drop_tracks(floppy_t *floppy, unsigned drive) {
    if (!floppy || drive >= NUM_DRIVES)
        return;
    floppy_drive_t *d = &floppy->drives[drive];
    for (int s = 0; s < NUM_SIDES; s++) {
        for (int t = 0; t < NUM_TRACKS; t++) {
            free(d->tracks[s][t].data);
            d->tracks[s][t].data = NULL;
            d->tracks[s][t].size = 0;
            d->tracks[s][t].modified = false;
            d->tracks[s][t].weak = false;
            d->tracks[s][t].draw = 0;
        }
    }
}

bool floppy_drive_eject(floppy_t *floppy, unsigned drive) {
    if (!floppy || drive >= NUM_DRIVES || !floppy->disk[drive])
        return false;
    // Every eject comes here: the IWM/SWIM CA0/1/2=1 command, the SWIM3,
    // the New Age, the IIfx SWIM IOP and the host's eject().  Flush modified
    // tracks first while the image is still valid, drop the cached GCR
    // buffers, then null the slot.
    image_t *disk = floppy->disk[drive];
    iwm_flush_modified_tracks(&floppy->drives[drive], disk, (int)drive);
    floppy_drive_drop_tracks(floppy, drive);
    floppy->disk[drive] = NULL;
    // The drive owns the image_t; it is closed now, so the ejected file is
    // free at once (copy, rename, delete, replace) the way a real disk is out
    // of the drive.  One with writes is listed as ejected, and inserting it
    // again continues its delta (media.h).
    ejected_release(system_running(), disk);
    floppy_notify_present(floppy, (int)drive, false);
    return true;
}

// === Controller-driven drive controls ======================================

void floppy_mech_step(floppy_t *floppy, unsigned drive, bool outward, int count) {
    // SWIM3 and New Age pace the step pulses themselves and the settle is the
    // controller's (or the driver's) business -- see floppy_drive_seek.
    floppy_drive_seek(floppy, drive, outward, count, false);
}

void floppy_mech_set_motor(floppy_t *floppy, unsigned drive, bool on) {
    floppy_drive_motor(floppy, drive, on, false);
}

void floppy_mech_set_side(floppy_t *floppy, unsigned drive, int side) {
    floppy_drive_latch_side(floppy, drive, side);
}

// ============================================================================
// Lifecycle (Init / Delete / Checkpoint)
// ============================================================================

// The fingerprint of a disk's bit-level capture (image_capture_crc), 0 for
// an empty drive or a disk without one.
static uint32_t floppy_capture_fingerprint(image_t *img) {
    return image_capture_crc(image_capture(img));
}

// The longest track buffer `img` can give track `t`, which bounds a
// restored residue: the zone's length, or the capture's longest track,
// grown by the 2% a spliced sector may add (floppy_media_track).  When the
// capture the residue was built from is not the image's (`other_capture`: a
// consolidated restore after the file went or changed), its tracks' lengths
// are not known; a revolution in 2 us cells is within a few percent of its
// zone's length, so twice the zone's bounds any capture's.
static size_t floppy_residue_max(image_t *img, int t, bool other_capture) {
    size_t max = iwm_track_length(t);
    size_t cap = image_capture_max_track_bytes(image_capture(img));
    if (cap > max)
        max = cap;
    if (other_capture && max < 2 * iwm_track_length(t))
        max = 2 * iwm_track_length(t);
    return max + max / 50 + 16;
}

// Checks checkpoint-supplied state that later code indexes with.  A
// checkpoint is an untrusted file: the container validates per-block SIZES,
// not contents, so a correctly-sized block with edited fields passes every
// existing check.  A block that fails is rejected (the restore fails, naming
// the field), never tidied: a load does not normalise what it read.  `type`
// is a construction parameter inside the block: a block saved by another
// controller is rejected too.
static bool floppy_restored_state_valid(const floppy_t *floppy, floppy_type_t built_type) {
    if (floppy->type != built_type) {
        LOG_OBJ(floppy->object, 0, "Floppy restore: the block is a type %d controller's, this one is type %d",
                (int)floppy->type, (int)built_type);
        return false;
    }
    return true;
}

// The same for a drive's block: its head state.
static bool floppy_drive_restored_state_valid(const floppy_t *floppy, const floppy_drive_t *drv, int d) {
    // Signed on purpose: iwm_track_data's GS_ASSERT checks only the upper
    // bound, and an out-of-range index into tracks[] yields a
    // floppy_track_t-shaped view of adjacent memory whose `data` is then read
    // AND written.  Both read paths index before they wrap; the upper bound
    // of `offset` is the track's own length, known only once its buffer is
    // there, so iwm_track_data brings both positions inside the buffer
    // whenever it hands one out.
    if (drv->track < 0 || drv->track >= NUM_TRACKS || drv->offset < 0 || drv->offset > FLOPPY_TRACK_BYTES_MAX ||
        (drv->data_side != 0 && drv->data_side != 1) || drv->write_hdr_start < -1 ||
        drv->write_hdr_start > FLOPPY_TRACK_BYTES_MAX) {
        LOG_OBJ(floppy->object, 0,
                "Floppy restore: drive %d head state (track %d offset %d side %d header %d) is not valid", d,
                drv->track, drv->offset, (int)drv->data_side, drv->write_hdr_start);
        return false;
    }
    return true;
}

int floppy_drive_count(const floppy_t *floppy) {
    return floppy ? floppy->n_drives : 0;
}

// Initializes a floppy controller of the given type (the board maps its window)
floppy_t *floppy_init(struct object *node, floppy_type_t type, struct scheduler *scheduler, int n_drives) {
    floppy_t *floppy = malloc(sizeof(floppy_t));
    if (!floppy) {
        LOG_OBJ(NULL, 0, "Floppy: Allocation failed");
        return NULL;
    }

    memset(floppy, 0, sizeof(floppy_t));
    floppy->n_drives = n_drives < 0 ? 0 : n_drives > NUM_DRIVES ? NUM_DRIVES : n_drives;
    for (int d = 0; d < NUM_DRIVES; d++) {
        floppy->drives[d].write_hdr_start = -1;
        // Power-on: the controller's /RESET holds every /ENBL high, so each
        // drive comes up with its latches preset -- motor off (/MOTORON is
        // active low), DIRTN 0.  A boot's first MotorOn spins the motor up.
        floppy->drives[d].motoron = true;
    }
    floppy->type = type;
    floppy->scheduler = scheduler;
    // The IWM and the SWIM time the drive mechanics and their drivers poll
    // for them; a SuperDrive is on every controller but the IWM
    floppy->timed = type == FLOPPY_TYPE_IWM || type == FLOPPY_TYPE_SWIM;
    floppy->superdrive = type != FLOPPY_TYPE_IWM;

    if (type == FLOPPY_TYPE_SWIM3 || type == FLOPPY_TYPE_NEW_AGE) {
        // SWIM3 has no memory-mapped register file of its own: the board
        // decodes it (AMIC island on the PDM, Grand Central on the TNT) and
        // the controller model drives this drive state directly.  No
        // motor_spinup event type is registered: nothing on the SWIM3 path
        // consults motor_spinning_up -- swim3.c reads the motor LATCH through
        // floppy_drive_motor_on -- so the type used to be registered and never
        // armed.  New Age (the PSC island on the AV) is the same shape: its
        // own model times the /Ready handshake (core/peripherals/new_age.c).
    } else {
        // The IWM or the SWIM: the chip that drives these drives is beside them
        floppy->ev_motor_spinup =
            scheduler_new_event_type(scheduler, floppy, "motor_spinup", &floppy_motor_spinup_callback);
        floppy->iwm = iwm_init(floppy, type == FLOPPY_TYPE_SWIM);
        if (!floppy->iwm) {
            LOG_OBJ(NULL, 0, "Floppy: Allocation failed");
            free(floppy);
            return NULL;
        }
    }
    floppy->ev_step_settle = scheduler_new_event_type(scheduler, floppy, "step_settle", &floppy_step_settle_callback);
    floppy->ev_speed_settle =
        scheduler_new_event_type(scheduler, floppy, "speed_settle", &floppy_speed_settle_callback);

    // Object-tree binding — instance_data is the floppy itself; the
    // drives collection child and per-drive entries follow.
    floppy->object = object_claim(node, floppy_class_for(floppy->type), floppy, "floppy", machine_object());
    // Logged once the controller has its object, so the record carries its
    // own class (iwm, swim, swim3), not the shared gate's first
    static const char *const type_name[] = {"IWM", "SWIM", "SWIM3", "New Age"};
    LOG_OBJ(floppy->object, 2, "Floppy: Controller created (type=%s)", type_name[type >= 0 && type <= 3 ? type : 0]);
    if (floppy->object) {
        object_set_label(floppy->object, "Floppy");
        object_set_order(floppy->object, OBJ_ORDER_FLOPPY);
        floppy->controller_object = object_new(&floppy_controller_class, floppy, "controller");
        if (floppy->controller_object) {
            object_set_category(floppy->controller_object, M_CAT_ADVANCED);
            object_set_label(floppy->controller_object, "Controller");
            object_attach(floppy->object, floppy->controller_object);
        }
        floppy->drives_object = object_new(&floppy_drives_collection_class, floppy, "drive");
        if (floppy->drives_object) {
            object_set_label(floppy->drives_object, "Drives");
            object_attach(floppy->object, floppy->drives_object);
        }
        for (int i = 0; i < NUM_DRIVES; i++) {
            floppy->drive_links[i].floppy = floppy;
            floppy->drive_links[i].slot = i;
            floppy->drive_objects[i] = object_new(&floppy_drive_class, &floppy->drive_links[i], NULL);
            // Callback-backed children: drive[i] under the collection
            object_set_logical_parent(floppy->drive_objects[i], floppy->drives_object, NULL, i, NULL);
            // Each drive is a bay: its disk is its `image` child
            // (image_class.h), there while it holds one.
            floppy->image_nodes[i] = (image_node_t){.ops = &floppy_image_ops, .dev = floppy, .slot = (unsigned)i};
            image_bay_register(floppy->drive_objects[i], &floppy->image_nodes[i]);
        }
    }

    return floppy;
}

// The drive set's block: its plain data (floppy_t's prefix), then the IWM's
// or SWIM's registers where the chip is one (iwm_save); neither holds a
// pointer.  Its drives are blocks of their own (floppy_drive_save).
static void floppy_save(floppy_t *floppy, checkpoint_t *checkpoint) {
    checkpoint_save_prefix(checkpoint, floppy, floppy_t);
    if (floppy->iwm)
        iwm_save(floppy->iwm, checkpoint);
}

// Load a saved drive set (and its chip) over one as built.
static void floppy_load(floppy_t *floppy, checkpoint_t *checkpoint) {
    floppy_type_t built_type = floppy->type;
    checkpoint_load_prefix(checkpoint, floppy, floppy_t);
    if (!floppy_restored_state_valid(floppy, built_type)) {
        checkpoint_set_error(checkpoint);
        return;
    }
    if (floppy->iwm && !iwm_load(floppy->iwm, checkpoint))
        checkpoint_set_error(checkpoint);
}

// A drive's block: its plain data (floppy_drive_t's prefix), which disk's
// capture its medium was, and each track's own fields -- the weak draw, and
// the residue a guest wrote that has not reached the image -- one by one, so
// no host pointer is in it.
static void floppy_drive_save(floppy_t *floppy, int d, checkpoint_t *checkpoint) {
    floppy_drive_t *drive = &floppy->drives[d];
    checkpoint_save_prefix(checkpoint, drive, floppy_drive_t);
    // Which capture the disk was, so a restore knows it reopened it (the
    // disk itself is its image node's block, or its base)
    uint32_t crc = floppy_capture_fingerprint(floppy->disk[d]);
    system_write_checkpoint_data(checkpoint, &crc, sizeof crc, "floppy_capture");
    for (int s = 0; s < NUM_SIDES; s++) {
        for (int t = 0; t < NUM_TRACKS; t++) {
            floppy_track_t *trk = &drive->tracks[s][t];
            // A weak track's draw is redrawn from these on its first touch
            uint8_t weak = trk->weak ? 1 : 0;
            system_write_checkpoint_data(checkpoint, &weak, 1);
            system_write_checkpoint_data(checkpoint, &trk->draw, sizeof trk->draw);
            // Only the RESIDUE is saved: nibbles the guest wrote that have
            // not reached the image.  A clean cached track is derived data
            // -- iwm_track_data re-encodes it from the image on the next
            // touch, which is exactly the post-restore state.  Sectors that
            // completed are already in the image, because the GCR path
            // writes them through (iwm_write_through).
            uint8_t has_data = (trk->data != NULL && trk->modified);
            system_write_checkpoint_data(checkpoint, &has_data, 1);
            if (has_data) {
                // Its length explicitly: a track's length is its own.
                uint32_t size = (uint32_t)trk->size;
                system_write_checkpoint_data(checkpoint, &size, sizeof size, "floppy_residue");
                system_write_checkpoint_data(checkpoint, trk->data, trk->size);
            }
        }
    }
}

// Load a saved drive over one as built.
static void floppy_drive_load(floppy_t *floppy, int d, checkpoint_t *checkpoint) {
    floppy_drive_t *drive = &floppy->drives[d];
    floppy_drive_drop_tracks(floppy, (unsigned)d);
    checkpoint_load_prefix(checkpoint, drive, floppy_drive_t);
    if (!floppy_drive_restored_state_valid(floppy, drive, d))
        checkpoint_set_error(checkpoint);

    // A drive that held a disk has it again (the restore handed it to the
    // drive, image_node_ops_t.hold): the frontend is told it is back
    if (floppy->disk[d])
        floppy_notify_present(floppy, d, true);

    // A quick checkpoint's disk is its base plus the saved delta, so a
    // capture behind it must be the one it was taken with: the captured
    // tracks are what the drive served, and the sector view under the
    // delta is that capture's.  A consolidated checkpoint carries every
    // block and its restore rebuilds the disk without its base when the
    // file is gone, so the disk comes back whatever happened to the file:
    // with the capture gone (a disk with no base has none) its tracks are
    // laid down from the restored sectors, and onto another capture they
    // are that capture's, by the same rule (floppy_media_track) -- either
    // way not the tracks the drive served, which is logged.  The residues
    // stay: each is a whole track buffer as the drive held it, not a change
    // to the capture, and holds guest writes the image does not have yet
    // (a sector the driver rewrote reaches the image at the eject's flush).
    bool consolidated = checkpoint_get_kind(checkpoint) == CHECKPOINT_KIND_CONSOLIDATED;
    bool capture_changed = false;
    uint32_t saved = 0;
    system_read_checkpoint_data(checkpoint, &saved, sizeof saved, "floppy_capture");
    uint32_t now = floppy_capture_fingerprint(floppy->disk[d]);
    if (saved != now) {
        capture_changed = true;
        LOG_OBJ(floppy->object, 0,
                "Drive %d: the disk's bit-level capture is not the one the checkpoint was saved with "
                "(CRC %08X, now %08X); %s",
                d, saved, now, consolidated ? "its tracks come from the restored sectors" : "refusing the restore");
        if (!consolidated)
            checkpoint_set_error(checkpoint);
    }

    // Each track: its weak draw, and its residue.  A residue's length is
    // bounded before anything is allocated -- by the longest track this disk
    // can have (floppy_residue_max) -- and every access is then bounded by it
    // (floppy_track_len).  Once the stream is known bad there is nothing to
    // stay aligned with, so stop reading.
    for (int s = 0; s < NUM_SIDES && !checkpoint_has_error(checkpoint); s++) {
        for (int t = 0; t < NUM_TRACKS && !checkpoint_has_error(checkpoint); t++) {
            floppy_track_t *trk = &drive->tracks[s][t];
            uint8_t weak = 0, has_data = 0;
            system_read_checkpoint_data(checkpoint, &weak, 1);
            system_read_checkpoint_data(checkpoint, &trk->draw, sizeof trk->draw);
            system_read_checkpoint_data(checkpoint, &has_data, 1);
            trk->weak = weak != 0;
            if (!has_data)
                continue; // a weak entry's first touch redraws the saved draw
            trk->weak = false; // a residue holds guest writes: frozen
            uint32_t size = 0;
            system_read_checkpoint_data(checkpoint, &size, sizeof size, "floppy_residue");
            size_t max = floppy_residue_max(floppy->disk[d], t, capture_changed);
            if (size == 0 || size > max) {
                LOG_OBJ(floppy->object, 0, "Drive %d: restored track %d side %d size %u, at most %zu", d, t, s, size,
                        max);
                checkpoint_set_error(checkpoint);
                break;
            }
            trk->data = malloc(size);
            if (!trk->data) {
                checkpoint_set_error(checkpoint);
                break;
            }
            trk->size = size;
            trk->modified = true;
            system_read_checkpoint_data(checkpoint, trk->data, trk->size);
        }
    }
}

// Bus /RESET: the floppy controller is on every Macintosh board's reset net.
// Guide to the Macintosh Family Hardware 2e, the 68000 PDS signal table:
// "/RESET ... MC68000, VIA, SWIM, SCC, SCSI, BBU."
//
// What resets:
//
//   - The IWM's state bits and mode register.  CA0-CA2, LSTRB, ENABLE,
//     SELECT, Q6 and Q7 are the IWM's own state register, latched from the
//     CPU's address lines, not VIA outputs; IWM spec rev 19: "All eight
//     state bits are reset to 0 by /RESET low", and the same for the mode
//     register.
//   - The drives' control latches.  /RESET "places all IWM outputs in their
//     inactive state", so /ENBL1 and /ENBL2 go high, and with /ENBL high
//     "the control latches in the drive are preset to their inactive
//     states" (Apple 3.5" drive spec 3.2.14): motor off, /DIRTN = 0.  The
//     drive has no reset pin of its own; /ENBL is how the reset reaches it.
//   - On a SWIM, the ISM register file and the IWM/ISM mode latch.
//
// What does not:
//
//   - The MEDIA.  A reset line is not an eject: the disk images, their
//     decoded tracks, the modified flags and each drive's current format all
//     survive, and so does the head position -- nothing moves the head.
//   - SEL, which VIA1 PA5 drives: resetting the VIA clears it.
//   - The drive mechanics in flight: a step or speed settle is the physical
//     drive's business, so those events keep running.
void floppy_reset(floppy_t *floppy) {
    if (!floppy)
        return;

    // The chip's registers, and /ENBL1 and /ENBL2 high: both drives preset
    // their latches (iwm_reset).  The SWIM III and the New Age reset in
    // their own models.
    if (floppy->iwm)
        iwm_reset(floppy->iwm);

    LOG_OBJ(floppy->object, 2, "floppy_reset: controller registers and drive latches cleared (media, head, SEL kept)");
}

void floppy_delete(floppy_t *floppy) {
    if (!floppy)
        return;
    // Drop everything the scheduler still holds for this object before any
    // of it is torn down, so no queued event can fire into freed memory.
    scheduler_forget_source(floppy->scheduler, floppy);
    LOG_OBJ(floppy->object, 2, "Floppy: Deleting controller");

    // Tear down per-drive entry objects (never attached), then the
    // drives collection, then the top-level node.
    for (int i = 0; i < NUM_DRIVES; i++) {
        // Medium nodes (children of the entries) first, then the entries.
        // Neither is attached, so cascade does not reach them.
        image_bay_unregister(floppy->drive_objects[i]);
        if (floppy->drive_objects[i]) {
            object_delete(floppy->drive_objects[i]);
            floppy->drive_objects[i] = NULL;
        }
    }
    object_destroy(&floppy->drives_object);
    object_destroy(&floppy->controller_object);
    object_destroy(&floppy->object);
    iwm_delete(floppy->iwm);

    // Flush and free track data for both drives
    for (int d = 0; d < NUM_DRIVES; d++) {
        iwm_flush_modified_tracks(&floppy->drives[d], floppy->disk[d], d);
        floppy_drive_drop_tracks(floppy, (unsigned)d);
    }
    free(floppy);
}

// === Object-model class descriptors =========================================
//
// `floppy` is the unified IWM/SWIM controller. Both Plus (IWM-only)
// and SE/30 (SWIM dual-mode) attach a floppy_t at machine init, so
// the object is always present when the floppy object is non-NULL.
//
// Drive layout: `floppy.drives[0]` is the internal drive,
// `floppy.drives[1]` is external. Indexed children are dense (always
// exactly 2 slots) — index sparseness only matters for collections
// that grow (breakpoints, scsi.devices); the floppy drive count is a
// hardware constant.
//
// instance_data on the floppy / drives nodes is the floppy_t* itself;
// per-drive entry objects carry a pointer to floppy->drive_links[i].

static floppy_t *floppy_self_from(struct object *self) {
    return (floppy_t *)object_data(self);
}

static const char *const FLOPPY_TYPE_NAMES[] = {"iwm", "swim", "swim3", "new_age"};

static DEF_GETTER(floppy_attr_type) {
    floppy_t *floppy = floppy_self_from(self);
    int t = floppy ? floppy_get_type(floppy) : 0;
    if (t < 0 || t > 3)
        t = 0;
    return val_enum(t, FLOPPY_TYPE_NAMES, 4);
}

static DEF_GETTER(floppy_attr_sel) {
    return val_bool(floppy_get_sel(floppy_self_from(self)));
}

static const member_t floppy_members[] = {
    {.kind = MK_ATTR,
     .name = "type",
     .doc = "Controller type: iwm (Plus), swim (SE/30-class), swim3 (PowerMac) or new_age (AV Quadras)",
     .attr = {.type = VK_ENUM, .get = floppy_attr_type, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "sel",
     .doc = "VIA-driven head-select signal",
     .attr = {.type = VK_BOOL, .get = floppy_attr_sel, .set = NULL} },
};

// The floppy controller's lifecycle: its block, saved and loaded over it as built.
static void floppy_class_life_save(void *self, checkpoint_t *cp) {
    floppy_save((floppy_t *)self, cp);
}
static void floppy_class_life_load(void *self, checkpoint_t *cp) {
    floppy_load((floppy_t *)self, cp);
}
// The board's /RESET net reaches it (object_life_t.reset)
static void floppy_class_life_reset(void *self) {
    floppy_reset((floppy_t *)self);
}
// The block checked before a restore tears the running machine down
// (object_life_t.check): the same test floppy_load applies, on a copy, so a
// file it would refuse is refused while the running machine is still there.
static bool floppy_class_life_check(const void *params, checkpoint_t *cp, const char *path, check_facts_t *facts) {
    (void)path;
    (void)facts;
    const floppy_params_t *p = params;
    floppy_t *saved = calloc(1, sizeof *saved);
    if (!saved)
        return false;
    checkpoint_load_prefix(cp, saved, floppy_t);
    bool ok = !checkpoint_has_error(cp) && floppy_restored_state_valid(saved, p->type);
    if (ok && (p->type == FLOPPY_TYPE_IWM || p->type == FLOPPY_TYPE_SWIM)) {
        iwm_t *chip = calloc(1, sizeof *chip);
        ok = chip != NULL;
        if (ok) {
            checkpoint_load_prefix(cp, chip, iwm_t);
            ok = !checkpoint_has_error(cp) && iwm_restored_state_valid(chip);
        }
        free(chip);
    }
    free(saved);
    return ok;
}
static const object_life_t floppy_class_life = {.save = floppy_class_life_save,
                                                .load = floppy_class_life_load,
                                                .reset = floppy_class_life_reset,
                                                .check = floppy_class_life_check};

// One class per controller chip, over the same members: the IWM, the SWIM,
// and (until their families carry their own controller cells) the drives
// the SWIM III and New Age boards hang off their I/O chips.
// Built by the engine (machine_build.h): the controller and its drives.
static void *floppy_build_construct(struct object *self, const void *params, struct config *cfg) {
    const floppy_params_t *p = params;
    return floppy_init(self, p->type, cfg->scheduler, p->n_drives);
}
static void floppy_build_destroy(void *state, struct config *cfg) {
    (void)cfg;
    floppy_delete(state);
}
// What the controller's construct makes: its controller view and its drives
static void floppy_build_made(const void *params, struct object_emit *e) {
    (void)params;
    object_emit_child(e, "controller", &floppy_controller_class, NULL);
    for (int i = 0; i < NUM_DRIVES; i++)
        object_emit_entry(e, "drive", i, &floppy_drive_class, NULL);
}
// A floppy controller's entry
static const param_field_t floppy_fields[] = {
    PARAM_FIELD(floppy_params_t, type, PARAM_INT, "type"),
    PARAM_FIELD(floppy_params_t, n_drives, PARAM_INT, "n_drives"),
};
static const object_build_ops_t floppy_build = {.fields = floppy_fields,
                                                .n_fields = sizeof floppy_fields / sizeof floppy_fields[0],
                                                .construct = floppy_build_construct,
                                                .destroy = floppy_build_destroy,
                                                .made = floppy_build_made};

// The controller's drives as core asks them (floppy_role_ops_t).
static int floppy_role_insert(void *self, int drive, image_t *disk) {
    return floppy_insert(self, drive, disk);
}
static bool floppy_role_present(void *self, int drive) {
    return floppy_is_inserted(self, drive);
}
static const floppy_role_ops_t floppy_role_ops = {.insert = floppy_role_insert, .present = floppy_role_present};

// The drives' timers, per controller type (each saved): the SWIM's ISM
// service, the IWM's or ISM's motor-off timer, the motor spin-up where the
// controller times it, the head's step and the speed change.
static const event_decl_t floppy_iwm_events[] = {
    {"motor_off_timer", true },
    {"motor_spinup",    true },
    {"speed_settle",    true },
    {"step_settle",     true },
    {NULL,              false}
};
static const event_decl_t floppy_swim_events[] = {
    {"ism_service",     true },
    {"motor_off_timer", true },
    {"motor_spinup",    true },
    {"speed_settle",    true },
    {"step_settle",     true },
    {NULL,              false}
};
static const event_decl_t floppy_drive_events[] = {
    {"speed_settle", true },
    {"step_settle",  true },
    {NULL,           false}
};
#define FLOPPY_CLASS(var, class_name, class_events, class_doc)                                                         \
    static const class_desc_t var = {                                                                                  \
        .events = class_events,                                                                                        \
        .life = &floppy_class_life,                                                                                    \
        .build = &floppy_build,                                                                                        \
        .params_size = sizeof(floppy_params_t),                                                                        \
        .name = class_name,                                                                                            \
        .role = "floppy_controller",                                                                                   \
        .role_ops = &floppy_role_ops,                                                                                  \
        .members = floppy_members,                                                                                     \
        .n_members = sizeof(floppy_members) / sizeof(floppy_members[0]),                                               \
        .doc = class_doc,                                                                                              \
    }
FLOPPY_CLASS(floppy_iwm_class, "iwm", floppy_iwm_events, "The IWM floppy controller and its drives");
FLOPPY_CLASS(floppy_swim_class, "swim", floppy_swim_events,
             "The SWIM floppy controller (IWM and ISM modes) and its drives");
FLOPPY_CLASS(floppy_swim3_class, "swim3", floppy_drive_events, "The SWIM III floppy controller cell and its drive");
FLOPPY_CLASS(floppy_new_age_class, "new_age", floppy_drive_events, "The New Age floppy controller and its drive");

// The class of a controller of `type`.
floppy_t *floppy_from_object(struct object *o) {
    const class_desc_t *c = o ? object_class(o) : NULL;
    bool ours =
        c == &floppy_iwm_class || c == &floppy_swim_class || c == &floppy_swim3_class || c == &floppy_new_age_class;
    return ours ? (floppy_t *)object_data(o) : NULL;
}

const class_desc_t *floppy_class_for(int type) {
    switch (type) {
    case FLOPPY_TYPE_IWM:
        return &floppy_iwm_class;
    case FLOPPY_TYPE_SWIM:
        return &floppy_swim_class;
    case FLOPPY_TYPE_SWIM3:
        return &floppy_swim3_class;
    default:
        return &floppy_new_age_class;
    }
}

// --- Controller node: the live register file, per variant -------------------
//
// Without this the object model exposed nothing variant-specific at all, so a
// floppy problem could only be inspected by raising a class's log level and reading
// a trace -- while AGENTS.md positions the object tree as THE debugging surface
// and the headless shell as the primary tool.  The register files are plain
// data and trivially exposable.
//
// Members read as zero on a variant that has no such register; `type` on the
// parent says which variant is in front of you.

// The IWM or SWIM behind the controller node, or NULL (a SWIM III, a New Age)
static const iwm_t *floppy_ctrl_chip(struct object *self) {
    const floppy_t *f = (const floppy_t *)object_data(self);
    return f ? f->iwm : NULL;
}

static DEF_GETTER(floppy_ctrl_attr_ism_mode) {
    const iwm_t *f = floppy_ctrl_chip(self);
    return val_int(f ? f->ism_mode : 0);
}
static DEF_GETTER(floppy_ctrl_attr_ism_setup) {
    const iwm_t *f = floppy_ctrl_chip(self);
    return val_int(f ? f->ism_setup : 0);
}
static DEF_GETTER(floppy_ctrl_attr_ism_error) {
    const iwm_t *f = floppy_ctrl_chip(self);
    return val_int(f ? f->ism_error : 0);
}
static DEF_GETTER(floppy_ctrl_attr_ism_phase) {
    const iwm_t *f = floppy_ctrl_chip(self);
    return val_int(f ? f->ism_phase : 0);
}
static DEF_GETTER(floppy_ctrl_attr_in_ism) {
    const iwm_t *f = floppy_ctrl_chip(self);
    return val_bool(f && f->in_ism_mode);
}
static DEF_GETTER(floppy_ctrl_attr_fifo_count) {
    const iwm_t *f = floppy_ctrl_chip(self);
    return val_int(f ? f->ism_fifo_count : 0);
}
static DEF_GETTER(floppy_ctrl_attr_iwm_lines) {
    const iwm_t *f = floppy_ctrl_chip(self);
    return val_int(f ? f->iwm_lines : 0);
}
static DEF_GETTER(floppy_ctrl_attr_iwm_mode) {
    const iwm_t *f = floppy_ctrl_chip(self);
    return val_int(f ? f->mode : 0);
}

static const member_t floppy_controller_members[] = {
    {.kind = MK_ATTR,
     .name = "iwm_lines",
     .doc = "IWM state lines: CA0-CA2, LSTRB, ENABLE, SELECT, Q6, Q7 (IWM and SWIM)",
     .attr = {.type = VK_INT, .get = floppy_ctrl_attr_iwm_lines, .set = NULL} },
    {.kind = MK_ATTR,
     .name = "iwm_mode",
     .doc = "IWM mode register (IWM and SWIM)",
     .attr = {.type = VK_INT, .get = floppy_ctrl_attr_iwm_mode, .set = NULL}  },
    {.kind = MK_ATTR,
     .name = "in_ism_mode",
     .doc = "SWIM: true once the 4-write entry sequence has switched the chip to ISM",
     .attr = {.type = VK_BOOL, .get = floppy_ctrl_attr_in_ism, .set = NULL}   },
    {.kind = MK_ATTR,
     .name = "ism_mode",
     .doc = "SWIM: ISM mode/status register",
     .attr = {.type = VK_INT, .get = floppy_ctrl_attr_ism_mode, .set = NULL}  },
    {.kind = MK_ATTR,
     .name = "ism_setup",
     .doc = "SWIM: ISM setup register (bit 2 = GCR framing)",
     .attr = {.type = VK_INT, .get = floppy_ctrl_attr_ism_setup, .set = NULL} },
    {.kind = MK_ATTR,
     .name = "ism_error",
     .doc = "SWIM: ISM error register (read-clears on the guest side; reading it here does not)",
     .attr = {.type = VK_INT, .get = floppy_ctrl_attr_ism_error, .set = NULL} },
    {.kind = MK_ATTR,
     .name = "ism_phase",
     .doc = "SWIM: ISM phase register (drive control lines and their directions)",
     .attr = {.type = VK_INT, .get = floppy_ctrl_attr_ism_phase, .set = NULL} },
    {.kind = MK_ATTR,
     .name = "ism_fifo_count",
     .doc = "SWIM: bytes currently in the 2-byte ISM FIFO",
     .attr = {.type = VK_INT, .get = floppy_ctrl_attr_fifo_count, .set = NULL}},
};

static const class_desc_t floppy_controller_class = {
    .name = "floppy_controller",
    .members = floppy_controller_members,
    .n_members = sizeof(floppy_controller_members) / sizeof(floppy_controller_members[0]),
};

// --- Per-drive entry class -------------------------------------------------

static floppy_t *floppy_drive_floppy(struct object *self, unsigned *slot_out) {
    floppy_drive_link_t *link = (floppy_drive_link_t *)object_data(self);
    if (!link) {
        *slot_out = 0;
        return NULL;
    }
    *slot_out = (unsigned)link->slot;
    return link->floppy;
}

static DEF_GETTER(floppy_drive_attr_unit) {
    unsigned slot = 0;
    (void)floppy_drive_floppy(self, &slot);
    return val_int((int)slot);
}

// The drive's name as the configuration has it ("Internal floppy drive"): a
// floppy drive is its own bay, so its label and its position are the same.
static DEF_GETTER(floppy_drive_attr_label) {
    char path[OBJ_PATH_MAX], label[64], position[112];
    object_compute_path(self, path, sizeof path);
    machine_bay_label(path, label, sizeof label, position, sizeof position);
    return val_str(label);
}
static DEF_GETTER(floppy_drive_attr_position) {
    char path[OBJ_PATH_MAX], label[64], position[112];
    object_compute_path(self, path, sizeof path);
    machine_bay_label(path, label, sizeof label, position, sizeof position);
    return val_str(position);
}

// What the bay takes.
static DEF_GETTER(floppy_drive_attr_type) {
    (void)self;
    (void)m;
    return val_str("floppy");
}

static DEF_GETTER(floppy_drive_attr_present) {
    unsigned slot = 0;
    floppy_t *floppy = floppy_drive_floppy(self, &slot);
    return val_bool(floppy && floppy_is_inserted(floppy, (int)slot));
}

static DEF_GETTER(floppy_drive_attr_track) {
    unsigned slot = 0;
    floppy_t *floppy = floppy_drive_floppy(self, &slot);
    return val_int(floppy_drive_track(floppy, slot));
}

static DEF_GETTER(floppy_drive_attr_side) {
    unsigned slot = 0;
    floppy_t *floppy = floppy_drive_floppy(self, &slot);
    return val_int(floppy_drive_side(floppy, slot));
}

static DEF_GETTER(floppy_drive_attr_motor_on) {
    unsigned slot = 0;
    floppy_t *floppy = floppy_drive_floppy(self, &slot);
    return val_bool(floppy_drive_motor_on(floppy, slot));
}

// `image` child lookup — the image node, present only when a disk is inserted.
static struct object *floppy_drive_image_lookup(struct object *self, const char *name) {
    (void)name;
    unsigned slot = 0;
    floppy_t *floppy = floppy_drive_floppy(self, &slot);
    if (!floppy || !floppy_is_inserted(floppy, (int)slot))
        return NULL;
    if (slot >= NUM_DRIVES)
        return NULL;
    return image_object_in(self);
}

// The format of the disk in the drive (its image's layout): gcr400, gcr800,
// mfm720 or mfm1440; "" with no disk in.
static DEF_GETTER(floppy_drive_attr_format) {
    unsigned slot = 0;
    floppy_t *floppy = floppy_drive_floppy(self, &slot);
    image_t *img = floppy ? floppy_drive_image(floppy, slot) : NULL;
    if (!img)
        return val_str("");
    switch (image_layout(img)) {
    case IMAGE_LAYOUT_GCR400:
        return val_str("gcr400");
    case IMAGE_LAYOUT_GCR800:
        return val_str("gcr800");
    case IMAGE_LAYOUT_MFM720:
        return val_str("mfm720");
    case IMAGE_LAYOUT_MFM1440:
        return val_str("mfm1440");
    default:
        break;
    }
    return val_str("");
}

static DEF_METHOD(floppy_drive_method_eject) {
    unsigned slot = 0;
    floppy_t *floppy = floppy_drive_floppy(self, &slot);
    if (!floppy)
        return val_err("floppy not available");
    if (!floppy_drive_eject(floppy, slot))
        return val_err("drive %u: no disk inserted", slot);
    return val_none();
}

// `floppy.drives[N].insert(path, [writable])` — mount an image into this
// specific drive. Calls system_fd_insert directly so persistence / VFS
// resolution / drive-occupancy bookkeeping all stay in one place.  With no
// `writable` the disk mounts writable unless it records its own write
// protection (a MOOF capture's INFO flag); an explicit value overrides that.
static DEF_METHOD(floppy_drive_method_insert) {
    unsigned slot = 0;
    if (!floppy_drive_floppy(self, &slot))
        return val_err("floppy.drives.N.insert: floppy controller not available");
    int writable = (argc >= 2 && argv[1].kind == VK_BOOL) ? (argv[1].b ? 1 : 0) : FD_WRITABLE_DEFAULT;
    return val_bool(system_fd_insert(argv[0].s, (int)slot, writable) == 0);
}

// `track_data(track, side)` -- the disk bytes of a GCR track as the head
// sees them, one revolution: the drive's buffer when it holds one (what the
// guest wrote into it included), else what the drive would build from the
// disk now (floppy_media_track), which is not kept.  For tests and
// inspection; reads the image when it builds.
static DEF_METHOD(floppy_drive_method_track_data) {
    unsigned slot = 0;
    floppy_t *floppy = floppy_drive_floppy(self, &slot);
    image_t *img = floppy ? floppy_drive_image(floppy, slot) : NULL;
    if (!img)
        return val_err("track_data: drive %u is empty", slot);
    int64_t track = argv[0].i, side = argc > 1 && argv[1].kind != VK_NONE ? argv[1].i : 0;
    if (track < 0 || track >= NUM_TRACKS || side < 0 || side >= NUM_SIDES)
        return val_err("track_data: no track %lld side %lld (tracks 0-79, sides 0-1)", (long long)track,
                       (long long)side);
    const floppy_track_t *t = &floppy->drives[slot].tracks[side][track];
    if (t->data)
        return val_bytes(t->data, t->size);
    floppy_media_t media;
    uint8_t *buf = NULL;
    size_t len = 0;
    if (!floppy_media_from_image(img, &media) || floppy_media_track(&media, (int)track, (int)side, &buf, &len) != 0)
        return val_err("track_data: no GCR track on this disk (an MFM disk is read sector by sector)");
    value_t v = val_bytes(buf, len);
    free(buf);
    return v;
}

static const arg_decl_t floppy_drive_track_data_args[] = {
    {.name = "track", .kind = VK_INT, .doc = "Track, 0-79"},
    {.name = "side", .kind = VK_INT, .validation_flags = OBJ_ARG_OPTIONAL, .doc = "Side, 0 or 1", .default_doc = "0"},
};

static const arg_decl_t floppy_drive_insert_args[] = {
    {.name = "path",
     .kind = VK_STRING,
     .presentation_flags = VFLAG_PATH,
     .doc = "Host path or storage URI of the image to mount"},
    {.name = "writable",
     .kind = VK_BOOL,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .doc = "Mount writable; false = write-protected",
     .default_doc = "writable, unless the disk records its own write protection (a MOOF capture's)"},
};

static const member_t floppy_drive_members[] = {
    {.kind = MK_ATTR,
     .name = "unit",
     .doc = "Drive number on the controller (0 = internal, 1 = second internal or external)",
     .attr = {.type = VK_INT, .get = floppy_drive_attr_unit, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "label",
     .doc = "The drive's name, as the configuration has it (\"Internal floppy drive\")",
     .attr = {.type = VK_STRING, .get = floppy_drive_attr_label, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "position",
     .doc = "Where the drive is: its name (a floppy drive is a bay of its own)",
     .attr = {.type = VK_STRING, .get = floppy_drive_attr_position, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "type",
     .doc = "What the bay takes: \"floppy\"",
     .attr = {.type = VK_STRING, .get = floppy_drive_attr_type, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "present",
     .doc = "True when a disk image is inserted in this drive",
     .attr = {.type = VK_BOOL, .get = floppy_drive_attr_present, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "track",
     .doc = "Track the head is currently over (0 = outermost)",
     .attr = {.type = VK_INT, .get = floppy_drive_attr_track, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "side",
     .doc = "Selected disk side, 0 or 1; always 0 on a single-sided 400K disk",
     .attr = {.type = VK_INT, .get = floppy_drive_attr_side, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "motor_on",
     .doc = "True while the spindle is spinning — the guest keeps it off between accesses",
     .attr = {.type = VK_BOOL, .get = floppy_drive_attr_motor_on, .set = NULL}},
    {.kind = MK_METHOD,
     .name = "eject",
     .doc = "Remove the inserted disk",
     .method = {.args = NULL, .nargs = 0, .result = VK_NONE, .fn = floppy_drive_method_eject}},
    {.kind = MK_ATTR,
     .name = "format",
     .doc = "The format the disk carries now: gcr400, gcr800, mfm720 or mfm1440 (\"\" with no disk in)",
     .attr = {.type = VK_STRING, .get = floppy_drive_attr_format, .set = NULL}},
    {.kind = MK_CHILD,
     .name = "image",
     .doc = "The disk image in this drive (present only when inserted)",
     .label = "Image",
     .child = {.cls = &image_class, .lookup = floppy_drive_image_lookup}},
    {.kind = MK_METHOD,
     .name = "track_data",
     .doc = "The disk bytes of a GCR track as the head sees them, one revolution (the drive's buffer, or what it "
            "would build from the disk now)", .method =
         {.args = floppy_drive_track_data_args, .nargs = 2, .result = VK_BYTES, .fn = floppy_drive_method_track_data}},
    {.kind = MK_METHOD,
     .name = "insert",
     .doc = "Mount a disk image into this drive",
     .method = {.args = floppy_drive_insert_args, .nargs = 2, .result = VK_BOOL, .fn = floppy_drive_method_insert}},
};

// A drive's lifecycle: its own block (floppy_drive_save)
static void floppy_drive_life_save(void *self, checkpoint_t *cp) {
    floppy_drive_link_t *link = self;
    floppy_drive_save(link->floppy, link->slot, cp);
}
static void floppy_drive_life_load(void *self, checkpoint_t *cp) {
    floppy_drive_link_t *link = self;
    floppy_drive_load(link->floppy, link->slot, cp);
}
static const object_life_t floppy_drive_life = {.save = floppy_drive_life_save, .load = floppy_drive_life_load};

static const class_desc_t floppy_drive_class = {
    .life = &floppy_drive_life,
    .name = "floppy_drive",
    .role = "floppy_drive",
    .members = floppy_drive_members,
    .n_members = sizeof(floppy_drive_members) / sizeof(floppy_drive_members[0]),
};

// --- Drives collection: indexed children -----------------------------------

static struct object *floppy_drives_get(struct object *self, int index) {
    floppy_t *floppy = (floppy_t *)object_data(self);
    if (!floppy || index < 0 || index >= floppy->n_drives)
        return NULL; // a drive the machine does not have
    return floppy->drive_objects[index];
}

static const collection_desc_t floppy_drives_collection_entries = {
    .entry = &floppy_drive_class, .by_index = {.get = floppy_drives_get, .slots = NUM_DRIVES}
};

static const member_t floppy_drives_collection_members[] = {
    OBJ_ENTRIES(&floppy_drives_collection_entries, NULL),
};
static const class_desc_t floppy_drives_collection_class = {
    .name = "floppy_drives",
    .doc = "Floppy drives, by index",
    .members = floppy_drives_collection_members,
    .n_members = 1,
};

// The node in the machine's tree (see the header).
struct object *floppy_object(floppy_t *self) {
    return self ? self->object : NULL;
}
