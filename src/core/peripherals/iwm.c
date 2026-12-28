// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// iwm.c
// The IWM and the SWIM (an IWM with the ISM beside it): the register file
// that drives a drive set on the 68K Macintoshes.  The IWM's state lines,
// mode register and data path; the SWIM's ISM mode (MFM), FIFO, CRC, the
// IWM->ISM switch and its transfer slot.  The drives are the drive set's
// (floppy.c); this chip reaches them through the Sony drive protocol.

#include "floppy_internal.h"

#include "codec.h"
#include "gs_assert.h"
#include "log.h"
#include "memory.h"
#include "memory_iface_sized.h"
#include "system.h"

#include <assert.h>
#include <math.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "image.h"

// The floppy subsystem's one shared log gate (floppy.c)
LOG_USE_SHARED(floppy);

// IWM->ISM mode switch pattern
const uint8_t ISM_SWITCH_PATTERN[4] = {1, 0, 1, 1};

// Forward declarations
static void swim_ism_reset(iwm_t *iwm);
static void swim_ism_enter(iwm_t *iwm);
static bool swim_mode_write_hook(iwm_t *iwm, uint8_t byte);
static void swim_service_arm(iwm_t *iwm);
static void swim_service_stop(iwm_t *iwm);

// ============================================================================
// The IWM: drive select, enables and state lines
// ============================================================================

// The ISM phase register's low nibble and the IWM state lines CA0-CA2 and
// LSTRB are the same four lines, bit for bit: the phase the lines carry, and
// the lines with the phase's four put in.
static inline uint8_t iwm_phase_lines(uint8_t lines) {
    return lines & (IWM_LINE_CA0 | IWM_LINE_CA1 | IWM_LINE_CA2 | IWM_LINE_LSTRB);
}
static inline uint8_t iwm_lines_with_phase(uint8_t lines, uint8_t phase) {
    return (uint8_t)((lines & ~(IWM_LINE_CA0 | IWM_LINE_CA1 | IWM_LINE_CA2 | IWM_LINE_LSTRB)) | (phase & 0x0F));
}

// The drive the IWM SELECT line selects, or NULL when it reaches no drive
static floppy_drive_t *selected_drive(iwm_t *iwm) {
    return floppy_cabled_drive(iwm->fd, DRIVE_INDEX(iwm));
}

// What floppy_enabled_drive returns when no drive is enabled.
#define FLOPPY_DRIVE_NONE (-1)

// The drive whose /ENBL the IWM or the ISM holds low, or -1.  IWM: the
// Motor-On state bit enables the drive Drive-Sel picks.  ISM: the mode
// register's MotorOn with its Drive1/Drive2 bits.  A board that steers
// ENBL1 between two internal drives (the SE's drive-select line) is sampled
// here, so a select change there reaches the latches at the controller's
// next access.
static int floppy_enabled_drive(const iwm_t *iwm) {
    if (iwm->swim && iwm->in_ism_mode) {
        if (!(iwm->ism_mode & ISM_MODE_MOTOR_ON) || !(iwm->ism_mode & (ISM_MODE_DRIVE1 | ISM_MODE_DRIVE2)))
            return FLOPPY_DRIVE_NONE;
        return ISM_DRIVE_INDEX(iwm);
    }
    return IWM_ENABLE(iwm) ? DRIVE_INDEX(iwm) : FLOPPY_DRIVE_NONE;
}

// The motor-off timer: when Motor-On clears with the timer enabled, the chip
// holds the drive's enable low for a while longer -- the IWM 2^23 FCLK
// periods (mode bit 2 = 0; about 1.2 s at 7 MHz, 1.05 s at 8 MHz, mode bit
// 4), the ISM about half a second (Setup bit 7) -- and only then lets it go,
// presetting the drive's latches.  Every ROM measured disables the IWM timer
// ($1F, $57).
static double iwm_motor_timer_ns(const iwm_t *iwm) {
    if (iwm->swim && iwm->in_ism_mode)
        return 0.5e9;
    double fclk = (iwm->mode & IWM_MODE_8MHZ) ? 8.0e6 : 7.0e6;
    return (double)(1u << 23) / fclk * 1e9;
}

// Is the timer enabled for an enable that drops now?
static bool iwm_motor_timer_enabled(const iwm_t *iwm) {
    return (iwm->swim && iwm->in_ism_mode) ? (iwm->ism_setup & ISM_SETUP_MOTOR_TMO) != 0
                                           : !(iwm->mode & IWM_MODE_NOTIMER);
}

// Stops the timer, letting its drive go (`release`: preset its latches)
static void iwm_motor_timer_stop(iwm_t *iwm, bool release) {
    int d = iwm->timer_drive;
    if (d < 0)
        return;
    iwm->timer_drive = -1;
    if (iwm->fd->scheduler)
        remove_event(iwm->fd->scheduler, iwm->ev_motor_timer);
    if (release)
        floppy_drive_preset_latches(iwm->fd, d);
}

// The timer ran out: the enable goes high and the drive presets its latches
static void iwm_motor_timer_expired(void *source, uint64_t data) {
    iwm_t *iwm = ((floppy_t *)source)->iwm;
    if (!iwm || iwm->timer_drive != (int)data)
        return;
    LOG_OBJ(iwm->fd->object, 3, "Drive %d: motor-off timer expired, enable released", iwm->timer_drive);
    iwm->timer_drive = -1;
    floppy_drive_preset_latches(iwm->fd, (int)data);
}

// Does the chip hold drive `drv`'s enable low: Motor-On's (the IWM's ENABLE
// state bit in `lines`), or the motor-off timer's after it cleared?
static bool iwm_drive_enabled(const iwm_t *iwm, uint8_t lines, int drv) {
    return (lines & IWM_LINE_ENABLE) || (drv >= 0 && iwm->timer_drive == drv);
}

void floppy_enbl_update(iwm_t *iwm) {
    int was = iwm->enbl_drive, now = floppy_enabled_drive(iwm);
    iwm->enbl_drive = now;
    // The drive the timer holds is enabled again: the timer stops.  Another
    // drive enabled moves the enable there, so the held one goes at once.
    if (iwm->timer_drive >= 0 && now >= 0)
        iwm_motor_timer_stop(iwm, now != iwm->timer_drive);
    if (was < 0 || was == now)
        return;
    if (now < 0 && iwm_motor_timer_enabled(iwm)) {
        iwm->timer_drive = was;
        if (iwm->fd->scheduler) {
            remove_event(iwm->fd->scheduler, iwm->ev_motor_timer);
            scheduler_new_cpu_event(iwm->fd->scheduler, iwm->ev_motor_timer, (uint64_t)was, 0,
                                    (uint64_t)iwm_motor_timer_ns(iwm));
        }
        LOG_OBJ(iwm->fd->object, 3, "Drive %d: enable held by the motor-off timer", was);
        return;
    }
    floppy_drive_preset_latches(iwm->fd, was);
}

// Does the ISM, not the IWM, select and enable the drives?  Only a SWIM in
// ISM mode (its mode register's ISM/IWM bit set).
static bool floppy_ism_selects(const iwm_t *iwm) {
    return iwm->swim && (iwm->ism_mode & ISM_MODE_ISM_IWM);
}

// The sense line the CA lines in `lines` address, with the head-select line,
// for drive `drv`: the drive answers (sony_drive_sense), but in IWM mode a
// drive whose /ENBL is high leaves RD in its high-impedance state, which
// reads 1 (drive spec 3.2.14), and the SWIM answers two addresses its own
// way.  The ISM handshake path keeps its own drive-enable rule.  An
// inspection (`peek`) builds no GCR track cache to answer RDDATA.
int floppy_disk_status_at(iwm_t *iwm, int drv, uint8_t lines, bool peek) {
    floppy_t *fd = iwm->fd;
    if (!floppy_cabled_drive(fd, drv))
        return 1;
    if (!floppy_ism_selects(iwm) && !iwm_drive_enabled(iwm, lines, drv))
        return 1;
    unsigned addr = ((lines & IWM_LINE_CA0) ? 0x1u : 0) | ((lines & IWM_LINE_CA1) ? 0x2u : 0) |
                    ((lines & IWM_LINE_CA2) ? 0x4u : 0) | (fd->sel ? 0x8u : 0);
    if (iwm->swim && addr == SONY_TACH && iwm->in_ism_mode && (iwm->ism_mode & ISM_MODE_MOTOR_ON)) {
        // In ISM mode register 0111 switches from the high-frequency FG
        // tach signal (60 pulses/rev) to a low-frequency INDEX signal, whose
        // pulse count depends on the disk:
        //   800K (GCR):  2 pulses/rev → 100ms cycle → MEASURE_SPEED ≈ 78,300 ticks
        //   1.4MB (HD):  1 pulse/rev  → 200ms cycle → HD_MEASURE_SPEED ≈ 157,000 ticks
        // The INDEX pulse is a short HIGH spike (~2ms) from the inductive
        // sensor detecting the hub mark, followed by a long LOW phase.  The
        // asymmetric duty cycle is critical: MacTest's MEASURE_SPEED function
        // uses VIA T2 overflow counting during the LOW phase.
        double now_ns = scheduler_time_ns(fd->scheduler);
        double ns_per_rev = (60.0 / 300) * 1e9; // 200ms at 300 RPM
        // 1440K only: the deviation from swim.md's "2 pulses per revolution
        // unconditionally" is justified by MacTest for HD media
        // specifically, so 720K MFM stays on the 2/rev path.
        image_t *img = fd->disk[drv];
        bool is_hd = (img && image_layout(img) == IMAGE_LAYOUT_MFM1440);
        int ret = floppy_index_signal(FLOPPY_INDEX_ISM, now_ns, ns_per_rev, is_hd ? 1 : 2);
        LOG_OBJ(fd->object, 6, "Drive %d: Reading %s = %d", drv, is_hd ? "INDEX(HD)" : "INDEX(800K)", ret);
        return ret;
    }
    if (iwm->swim && addr == SONY_MFMMODE) {
        // /DRVEXIST: MacTest's CHECK_DRIVE_STATUS reads it twice, once with
        // the SWIM in ISM mode (expects 1 = drive exists) and once in IWM
        // compatibility mode (expects 0).
        int ret = iwm->in_ism_mode ? 1 : 0;
        LOG_OBJ(fd->object, 6, "Drive %d: Reading /DRVEXIST = %d", drv, ret);
        return ret;
    }
    return sony_drive_sense(fd, drv, addr, peek);
}

// The sense line the current IWM state lines address
int floppy_disk_status(iwm_t *iwm, int drv) {
    return floppy_disk_status_at(iwm, drv, iwm->iwm_lines, false);
}

// An LSTRB rising edge: the command the CA lines address goes to the drive
// the chip selects.  In ISM (SWIM MFM) mode the selected drive comes from the
// ISM mode register's DRIVE1/DRIVE2 enable bits, the same selector the ISM
// read/sense path uses; only in IWM mode does the IWM SELECT line pick it.
// Using SELECT in ISM mode once sent the commands to the wrong drive:
// recalibrate-to-track-0 never completed → endless seek → ioErr → the
// external-floppy Finder bomb.
void floppy_disk_control(iwm_t *iwm) {
    int drv = floppy_ism_selects(iwm) ? ISM_DRIVE_INDEX(iwm) : DRIVE_INDEX(iwm);
    // A select that reaches no drive commands nothing
    if (!floppy_cabled_drive(iwm->fd, drv))
        return;
    // Commands only when SEL is low
    if (iwm->fd->sel)
        return;
    // In IWM mode the drive takes commands only while its /ENBL is low: "For
    // any communication with the drive, the /ENBL line must be low" (drive
    // spec 3.2.14 and the interface description).  The ISM drives its enables
    // from its own mode register.
    if (!floppy_ism_selects(iwm) && !iwm_drive_enabled(iwm, iwm->iwm_lines, drv)) {
        LOG_OBJ(iwm->fd->object, 4, "Drive %d: command ignored, /ENBL inactive", drv);
        return;
    }
    unsigned addr = (IWM_CA0(iwm) ? 0x1u : 0) | (IWM_CA1(iwm) ? 0x2u : 0) | (IWM_CA2(iwm) ? 0x4u : 0);
    sony_drive_strobe(iwm->fd, drv, addr);
}
// The IWM state lines an access at `offset` leaves (even=clear, odd=set)
static uint8_t iwm_lines_after(uint8_t lines, int offset) {
    // Map offset pair to bit mask: offset/2 gives line index (0-7)
    static const uint8_t line_masks[] = {IWM_LINE_CA0,    IWM_LINE_CA1,    IWM_LINE_CA2, IWM_LINE_LSTRB,
                                         IWM_LINE_ENABLE, IWM_LINE_SELECT, IWM_LINE_Q6,  IWM_LINE_Q7};
    uint8_t mask = line_masks[offset >> 1];
    return (offset & 1) ? (uint8_t)(lines | mask) : (uint8_t)(lines & ~mask);
}

// Updates IWM state lines based on address offset (even=clear, odd=set)
void floppy_update_iwm_lines(iwm_t *iwm, int offset) {
    uint8_t prev = iwm->iwm_lines;
    iwm->iwm_lines = iwm_lines_after(prev, offset);

    LOG_OBJ(iwm->fd->object, 7, "IWM line: offset=%d prev=0x%02X now=0x%02X", offset, prev, iwm->iwm_lines);
    floppy_enbl_update(iwm);

    // Fire disk control only on LSTRB rising edge (0→1 transition).
    // On real IWM hardware, commands are latched on the LSTRB strobe,
    // not when CA lines change while LSTRB is already high.  This
    // prevents status reads (which set CA lines) from re-triggering
    // the command that happens to share the same CA pattern.
    bool lstrb_rose = IWM_LSTRB(iwm) && !(prev & IWM_LINE_LSTRB);
    if (lstrb_rose)
        floppy_disk_control(iwm);
}

// A guest read has carried the head past the end of the track buffer: back
// to the index, where a weak track takes its next draw (iwm_track_index)
// and may come back another length (*trk_len).  The buffer to read on from.
static const uint8_t *iwm_read_index(iwm_t *iwm, floppy_drive_t *drive, image_t *disk, size_t *trk_len) {
    drive->offset = 0;
    const uint8_t *data = iwm_track_index(drive, disk, iwm->fd->sel);
    *trk_len = floppy_track_len(drive, iwm->fd->sel, drive->track);
    return data;
}

// A read of the IWM register at `offset`: the guest's, or an inspection's
// (`peek`).  Every IWM access moves one of the state lines, and a guest read
// stores that (an LSTRB rising edge also runs floppy_disk_control).  A peek
// leaves iwm_lines exactly as it is: it reports the register the access would
// select, from the lines it would leave, but runs no drive command, advances
// no read position, clears no SWIM echo latch and encodes no GCR track (see
// iwm_track_data_peek).
static uint8_t iwm_mode_read(iwm_t *iwm, uint32_t offset, bool peek) {
    GS_ASSERT(offset < 16);
    uint8_t lines;
    if (peek)
        lines = iwm_lines_after(iwm->iwm_lines, (int)offset);
    else {
        floppy_update_iwm_lines(iwm, (int)offset);
        lines = iwm->iwm_lines;
    }
    bool q6 = (lines & IWM_LINE_Q6) != 0, q7 = (lines & IWM_LINE_Q7) != 0;
    bool enable = (lines & IWM_LINE_ENABLE) != 0;

    int drv = floppy_enbl_drive(iwm->fd, (lines & IWM_LINE_SELECT) ? 1 : 0);

    // Mode register is WRITE ONLY.  Guest-reachable -- any code can set Q6 and
    // Q7 and then read -- so it logs rather than asserting; GS_ASSERT pauses
    // the scheduler and continues, which turns a wrong guest instruction into
    // an emulator hang.
    if (q6 && q7 && !peek)
        LOG_OBJ(iwm->fd->object, 1, "IWM: read of the write-only mode register (Q6=Q7=1)");

    // Read status register: Q6=1, Q7=0
    if (q6 && !q7) {
        uint8_t status = iwm->mode & IWM_STATUS_MODE;
        // Bit 5: a drive is enabled -- Motor-On, or the timer still holding it
        if (enable || iwm->timer_drive >= 0)
            status |= IWM_STATUS_ENABLE;
        if (floppy_disk_status_at(iwm, drv, lines, peek))
            status |= IWM_STATUS_SENSE;
        LOG_OBJ(iwm->fd->object, 8, "  status=0x%02X (enable=%d mode=0x%02X)", status, enable ? 1 : 0,
                iwm->mode & IWM_STATUS_MODE);
        return status;
    }

    // Read handshake register: Q6=0, Q7=1
    if (!q6 && q7) {
        uint8_t hdshk = IWM_HDSHK_RES | IWM_HDSHK_WRITE | IWM_HDSHK_WB_EMTPY;
        LOG_OBJ(iwm->fd->object, 6, "Drive %d: Reading handshake = 0x%02X", drv, hdshk);
        return hdshk;
    }

    // Read data register: Q6=0, Q7=0
    if (!q6 && !q7) {
        if (!(iwm->mode & IWM_MODE_ASYNC)) {
            LOG_OBJ(iwm->fd->object, 6, "Drive %d: Sync read mode not implemented = 0x00", drv);
            return 0;
        }

        if (!enable) {
            // The SWIM echoes the last byte the CPU put on the data bus; the
            // plain IWM floats high.  One of the three real differences
            // between the two register files.
            if (iwm->swim) {
                uint8_t val = iwm->iwm_latch_valid ? iwm->iwm_write_latch : 0xFF;
                if (!peek)
                    iwm->iwm_latch_valid = false;
                LOG_OBJ(iwm->fd->object, 6, "Drive %d: Reading data (disabled) echo = 0x%02X", drv, val);
                return val;
            }
            LOG_OBJ(iwm->fd->object, 6, "Drive %d: Reading data (disabled) = 0xFF", drv);
            return 0xFF;
        }

        image_t *disk = floppy_cabled_disk(iwm->fd, drv);
        if (!disk) {
            LOG_OBJ(iwm->fd->object, 6, "Drive %d: Reading data (no disk) = 0x00", drv);
            return 0x00;
        }

        floppy_drive_t *drive = &iwm->fd->drives[drv];
        size_t trk_len = 0;
        const uint8_t *data = peek ? iwm_track_data_peek(drive, disk, iwm->fd->sel, &trk_len)
                                   : iwm_track_data(drive, disk, iwm->fd->sel, iwm->fd->scheduler);
        if (!data) {
            // MFM media in the drive, or an allocation failure.  The SWIM
            // returns 0x00 so the ROM's GCR sync detection fails and it falls
            // through to the ISM path; the plain IWM floats high.  Whether
            // these should differ at all is an open question -- preserved
            // per-variant rather than guessed.
            uint8_t no_data = (iwm->swim) ? 0x00 : 0xFF;
            LOG_OBJ(iwm->fd->object, 5, "Drive %d: No GCR track data (MFM disk or alloc failure)", drv);
            return no_data;
        }

        // The track's own length: a captured track's is its revolution's.
        if (!peek)
            trk_len = floppy_track_len(drive, iwm->fd->sel, drive->track);

        // A peek reads from where the head is without moving it.
        if (peek) {
            int pos = (drive->offset >= 0 && (size_t)drive->offset < trk_len) ? drive->offset : 0;
            for (size_t i = 0; i < trk_len; i++) {
                uint8_t byte = data[pos++];
                if (pos >= (int)trk_len)
                    pos = 0;
                if (!(iwm->mode & IWM_MODE_LATCH) || (byte & 0x80))
                    return byte;
            }
            return 0x00;
        }

        // IWM latch mode: only bytes with MSB=1 are latched (valid GCR bytes)
        if (iwm->mode & IWM_MODE_LATCH) {
            for (size_t i = 0; i < trk_len; i++) {
                uint8_t byte = data[drive->offset++];
                if (drive->offset >= (int)trk_len)
                    data = iwm_read_index(iwm, drive, disk, &trk_len);
                if (byte & 0x80) {
                    LOG_OBJ(iwm->fd->object, 8, "Drive %d: Reading data track=%d side=%d offset=%d = 0x%02X", drv,
                            drive->track, iwm->fd->sel, drive->offset, byte);
                    return byte;
                }
                LOG_OBJ(iwm->fd->object, 9, "Drive %d: Skipping MSB=0 byte 0x%02X at offset %d", drv, byte,
                        drive->offset - 1);
            }
            LOG_OBJ(iwm->fd->object, 6, "Drive %d: No valid GCR byte found on track", drv);
            return 0x00;
        }

        // Non-latch mode: return raw bytes
        uint8_t ret = data[drive->offset++];
        if (drive->offset >= (int)trk_len)
            iwm_read_index(iwm, drive, disk, &trk_len);
        LOG_OBJ(iwm->fd->object, 8, "Drive %d: Reading data track=%d side=%d offset=%d = 0x%02X", drv, drive->track,
                iwm->fd->sel, drive->offset, ret);
        return ret;
    }

    // Every Q6/Q7 combination is handled above; this is unreachable.  Open bus
    // rather than an assert, for the same reason as the cases above.
    if (!peek)
        LOG_OBJ(iwm->fd->object, 1, "IWM: unhandled register read (lines=0x%02X)", lines);
    return 0xFF;
}

// Writes a byte to the IWM register at the specified offset
static void iwm_mode_write(iwm_t *iwm, uint32_t offset, uint8_t byte) {
    floppy_update_iwm_lines(iwm, offset);

    // The SWIM latches every data-bus byte for the echo above.
    if (iwm->swim) {
        iwm->iwm_write_latch = byte;
        iwm->iwm_latch_valid = true;
    }

    if (!IWM_Q6(iwm) || !IWM_Q7(iwm))
        return;

    int drv = DRIVE_INDEX(iwm);

    if (IWM_ENABLE(iwm)) {
        floppy_drive_t *drive = selected_drive(iwm);
        if (!drive)
            return; // the selected line reaches no drive
        // Write data to disk

        uint8_t *data = iwm_track_data(drive, iwm->fd->disk[drv], iwm->fd->sel, iwm->fd->scheduler);
        if (!data) {
            LOG_OBJ(iwm->fd->object, 5, "Drive %d: Write failed - no track data", drv);
            return;
        }

        // Bound before the store and wrap with >=, matching the read path.
        // This used to store unchecked and then wrap with `==`, so any path
        // leaving offset > trk_len turned the write into an unbounded walk off
        // the end of the heap track buffer -- the equality could never fire
        // again.  offset is checkpointed plain data, so a corrupt checkpoint
        // could supply one directly too; a load refuses an out-of-range
        // one.
        size_t trk_len_w = floppy_track_len(drive, iwm->fd->sel, drive->track);
        if (drive->offset < 0 || (size_t)drive->offset >= trk_len_w)
            drive->offset = 0;
        // A write-protected disk takes nothing: the drive does not write,
        // though the IWM shifts the byte out and the disk turns under the
        // head.  Storing it here put raw nibbles into the cache (and the
        // checkpoint's residue) of a disk the guest cannot write.
        if (!image_is_writable(iwm->fd->disk[drv])) {
            LOG_OBJ(iwm->fd->object, 5, "Drive %d: write to a write-protected disk dropped (track=%d offset=%d)", drv,
                    drive->track, drive->offset);
            if ((size_t)++drive->offset >= trk_len_w)
                drive->offset = 0;
            return;
        }
        data[drive->offset++] = byte;
        LOG_OBJ(iwm->fd->object, 8, "Drive %d: Writing data track=%d side=%d offset=%d = 0x%02X", drv, drive->track,
                iwm->fd->sel, drive->offset - 1, byte);

        floppy_track_t *trk = &drive->tracks[iwm->fd->sel][drive->track];
        trk->weak = false; // written into: its last draw stays, with the guest's bytes
        if (!trk->modified) {
            trk->modified = true;
            LOG_OBJ(iwm->fd->object, 3, "Drive %d: Track %d side %d marked dirty", drv, drive->track, iwm->fd->sel);
        }

        // Per-sector write-through: the byte just written may have completed
        // a sector (see iwm_write_through).
        iwm_write_through(drive, iwm->fd->disk[drv], drv, iwm->fd->sel ? 1 : 0);

        // The tracked sector start survives the wrap: a sector may run
        // across the index, and the write-through reads it as a loop.
        if ((size_t)drive->offset >= trk_len_w)
            drive->offset = 0;
    } else {
        // Write mode register.  On the SWIM this is also where the IWM->ISM
        // entry sequence is watched for.
        if (iwm->swim && swim_mode_write_hook(iwm, byte))
            return;
        iwm->mode = byte;
        LOG_OBJ(iwm->fd->object, 4, "IWM: Mode register = 0x%02X", byte);
    }
}

// ============================================================================
// ISM FIFO Operations
// ============================================================================

// Pushes a byte into the ISM FIFO; returns true if overflow
static bool ism_fifo_push(iwm_t *iwm, uint8_t byte, bool is_mark) {
    if (iwm->ism_fifo_count >= ISM_FIFO_SIZE)
        return true; // overflow
    iwm->ism_fifo[iwm->ism_fifo_count] = byte;
    iwm->ism_fifo_mark[iwm->ism_fifo_count] = is_mark;
    iwm->ism_fifo_count++;
    return false;
}

// Pops a byte from the ISM FIFO; returns 0xFF and sets overflow error on underrun.
// CRC is updated with the popped byte. Mark bytes reset CRC to match real SWIM
// hardware which preloads CRC with 0xFFFF on each mark byte detection.
static uint8_t ism_fifo_pop(iwm_t *iwm, bool *is_mark_out) {
    if (iwm->ism_fifo_count == 0) {
        // Underrun: set error if not already set.  The guard is the chip's
        // rule, not an oversight: "Once one error bit is set, no other bits
        // can be set until the register is cleared" (SWIM Chip User's Ref.
        // rev 1.5, ERROR register).  Every other error site follows it too.
        if (!iwm->ism_error)
            iwm->ism_error |= ISM_ERR_OVERRUN;
        if (is_mark_out)
            *is_mark_out = false;
        return 0xFF;
    }
    uint8_t byte = iwm->ism_fifo[0];
    bool is_mark = iwm->ism_fifo_mark[0];
    // SWIM resets CRC to FFFF on each mark byte, then accumulates it
    if (is_mark)
        iwm->ism_crc = FLOPPY_MFM_CRC_INIT;
    // Update CRC with the byte being read by the ROM
    iwm->ism_crc = codec_crc16_xmodem_byte(iwm->ism_crc, byte);
    // Shift FIFO down: position 1 moves to position 0
    iwm->ism_fifo[0] = iwm->ism_fifo[1];
    iwm->ism_fifo_mark[0] = iwm->ism_fifo_mark[1];
    iwm->ism_fifo_count--;
    if (is_mark_out)
        *is_mark_out = is_mark;
    return byte;
}

// ============================================================================
// MFM Sector-Level Emulation
// ============================================================================

// The medium in `drv` as the ISM's MFM path lays it out: the format it
// carries, or -- a medium whose current format is GCR reaching the MFM path
// is a disk being formatted -- the MFM format of its class, which is what the
// guest is about to write.  The geometry (sectors per track, the block of a
// sector) comes from the one layout, floppy_media_t.
static void ism_mfm_media(iwm_t *iwm, int drv, floppy_media_t *m) {
    if (!floppy_media_current(iwm->fd, (unsigned)drv, m)) {
        memset(m, 0, sizeof *m);
        m->valid = true;
        floppy_media_apply_format(m, FLOPPY_FMT_MFM_720K);
        return;
    }
    if (!m->mfm)
        floppy_media_apply_format(m, m->hd ? FLOPPY_FMT_MFM_1440K : FLOPPY_FMT_MFM_720K);
}

// MFM sectors per track for the medium (ism_mfm_media)
static int ism_mfm_spt(iwm_t *iwm, int drv) {
    floppy_media_t m;
    ism_mfm_media(iwm, drv, &m);
    return m.mfm_spt;
}

// Builds an MFM sector in the sector buffer for the current track/side/sector
// Is the chip framing the encoding this disk actually carries?
//
// ISM ASIC spec, Setup register $5: bit 2 sets GCR mode, and bit 6 ("the read
// and write Trans-Space logic bypassed") "must be set whenever the GCR mode is
// set".  The predicate compares that framing against the format currently
// WRITTEN on the medium (floppy_media_current), not the medium's physical
// class: floppy_media_t::mfm once meant only "a disk of this capacity is
// conventionally MFM", and over that the check refused 2,621 sector builds in
// se30-mactest, which drives the ISM with 800K GCR media while framing MFM.
// SWIM3 builds its format-detection walk on the same predicate.
//
// mfm_build_sector applies it on the read path only (see there).  Any change
// to it needs se30-mactest, se30-format-hd, se30-cdrom, iicx-mactest and
// iici-aux3-8bpp -- the EXTENDED tier: none of them is a matrix row, which is
// how the matrix once stayed green while this gate was wrong.
//
// GCR framing never matches: the ISM's GCR stream is not modelled, so a GCR
// medium framed GCR has no fields under the head rather than MFM-shaped
// sectors read from the MFM block formula.
static bool ism_encoding_matches(iwm_t *iwm, int drv) {
    floppy_media_t m;
    if (!floppy_media_current(iwm->fd, (unsigned)drv, &m))
        return false;
    bool gcr_framing = (iwm->ism_setup & ISM_SETUP_GCR) != 0;
    return !gcr_framing && m.mfm;
}

// Sink for floppy_mfm_emit_sector: fills the ISM's byte buffer and its
// parallel mark array, stopping at the buffer's capacity.
typedef struct mfm_buf_sink {
    uint8_t *buf;
    bool *marks;
    int pos;
} mfm_buf_sink_t;

static void mfm_buf_emit(void *ctx, uint8_t byte, bool is_mark) {
    mfm_buf_sink_t *sink = ctx;
    if (sink->pos >= MFM_SECTOR_BUF_SIZE)
        return;
    sink->marks[sink->pos] = is_mark;
    sink->buf[sink->pos++] = byte;
}

// Empty the MFM read buffer.  The read position goes with the length: an
// empty buffer has no position, and floppy_restored_state_valid refuses a
// checkpoint whose position is past the length (E4-11: a write left 23/0,
// and every later checkpoint of the machine could not be restored).
static void mfm_buf_drop(iwm_t *iwm) {
    iwm->mfm_buf_len = 0;
    iwm->mfm_buf_pos = 0;
}

static void mfm_build_sector(iwm_t *iwm) {
    int drv = ISM_DRIVE_INDEX(iwm);
    image_t *img = floppy_cabled_disk(iwm->fd, drv);
    if (!img) {
        mfm_buf_drop(iwm);
        return;
    }

    floppy_drive_t *drive = &iwm->fd->drives[drv];
    int track = drive->track;
    // Use the latched side value (set when ACTION transitions 0→1)
    int side = iwm->mfm_cur_side;
    int sector = iwm->mfm_cur_sector; // 1-based

    // The chip must be framing what this medium actually carries.  READ path
    // only: a WRITE is how a format gets laid down, so gating writes on the
    // format already present would make the first format of a disk impossible
    // -- the medium could never change its encoding.
    //
    // Applying this at all only became possible once the medium's CURRENT
    // format was tracked separately from its physical class: the predicate
    // compares the chip's framing against what is WRITTEN on the disk, and the
    // image's byte size can only ever say what KIND of disk it is.
    if (!ism_encoding_matches(iwm, drv)) {
        mfm_buf_drop(iwm);
        LOG_OBJ(iwm->fd->object, 4,
                "ISM: framing (setup=0x%02X) does not match the medium's format; no fields under the head",
                iwm->ism_setup);
        return;
    }

    int sectors_per_track = ism_mfm_spt(iwm, drv);

    if (sector < 1 || sector > sectors_per_track) {
        mfm_buf_drop(iwm);
        return;
    }

    // The sector's place in the image: the one MFM layout
    floppy_media_t m;
    ism_mfm_media(iwm, drv, &m);
    size_t offset = floppy_media_sector_offset(&m, track, side, sector - 1);
    if (offset + 512 > disk_size(img)) {
        mfm_buf_drop(iwm);
        return;
    }

    // A sector the image cannot read is still laid down -- its header is
    // intact -- but with a data CRC that does not match its data, as an
    // unreadable sector on a damaged disk is: the ISM's CRC check fails the
    // guest's read of it, rather than the sector going missing.
    uint8_t sector_data[512];
    bool unreadable = disk_read_data(img, offset, sector_data, 512) != 512;
    if (unreadable) {
        memset(sector_data, 0, sizeof sector_data);
        LOG_OBJ(iwm->fd->object, 1, "SWIM ISM: T=%d S=%d Sec=%d unreadable in the image; bad data CRC", track, side,
                sector);
    }

    // Fill the sector buffer from the one MFM layout (floppy_geometry.h).
    // This used to be ~70 lines laying the fields down by hand, a second
    // description of the same format as swim3_xfer.c's.
    mfm_buf_sink_t sink = {iwm->mfm_sector_buf, iwm->mfm_sector_mark, 0};
    memset(sink.marks, 0, MFM_SECTOR_BUF_SIZE);
    int gap3 = (sectors_per_track == 18) ? 101 : 80;
    floppy_mfm_emit_sector(mfm_buf_emit, &sink, track, side, sector, sector_data, gap3, true);
    int pos = sink.pos;
    // The layout ends: data CRC (2 bytes), gap 3.
    if (unreadable && pos >= gap3 + 2)
        iwm->mfm_sector_buf[pos - gap3 - 1] ^= 0xFF;

    iwm->mfm_buf_len = (uint16_t)pos;
    iwm->mfm_buf_pos = 0;
    // mfm_cur_track is what ism_write_capture_flush later uses as the WRITE
    // target, so refreshing it here is what let a head step between ACTION and
    // the flush redirect a captured sector to the new track.
    // `side` is read from mfm_cur_side at the top of this function, so assigning
    // it back was a self-assignment that made the data flow unreadable.
    iwm->mfm_cur_track = (uint8_t)track;

    LOG_OBJ(iwm->fd->object, 3, "SWIM ISM: Built MFM sector T=%d S=%d Sec=%d (%d bytes)", track, side, sector, pos);
}

// Advances to the next MFM sector and builds its buffer
static void mfm_advance_sector(iwm_t *iwm) {
    int drv = ISM_DRIVE_INDEX(iwm);
    int sectors_per_track = ism_mfm_spt(iwm, drv);

    iwm->mfm_cur_sector++;
    if (iwm->mfm_cur_sector > sectors_per_track)
        iwm->mfm_cur_sector = 1;

    mfm_build_sector(iwm);
}

// Moves sector-buffer bytes into the FIFO while both have room and bytes
static void mfm_fill_from_buf(iwm_t *iwm) {
    while (iwm->ism_fifo_count < ISM_FIFO_SIZE && iwm->mfm_buf_pos < iwm->mfm_buf_len) {
        ism_fifo_push(iwm, iwm->mfm_sector_buf[iwm->mfm_buf_pos], iwm->mfm_sector_mark[iwm->mfm_buf_pos]);
        iwm->mfm_buf_pos++;
    }
}

// Fills the ISM FIFO from the MFM sector buffer during a read operation,
// going on into the next sector when this one is spent
static void mfm_fill_fifo(iwm_t *iwm) {
    mfm_fill_from_buf(iwm);
    if (iwm->mfm_buf_pos >= iwm->mfm_buf_len && iwm->mfm_buf_len > 0) {
        mfm_advance_sector(iwm);
        mfm_fill_from_buf(iwm);
    }
}

// Delivers exactly one byte from the sector buffer into the FIFO, advancing to
// the next sector when this one is spent.  The whole-buffer mfm_fill_fifo()
// above stays for the ACTION-set prime, where the FIFO is filled in one go
// before the engine starts.
static void mfm_deliver_byte(iwm_t *iwm) {
    if (iwm->mfm_buf_pos >= iwm->mfm_buf_len) {
        if (iwm->mfm_buf_len == 0)
            return;
        mfm_advance_sector(iwm);
        if (iwm->mfm_buf_pos >= iwm->mfm_buf_len)
            return;
    }
    uint8_t byte = iwm->mfm_sector_buf[iwm->mfm_buf_pos];
    bool mark = iwm->mfm_sector_mark[iwm->mfm_buf_pos];
    ism_fifo_push(iwm, byte, mark);
    iwm->mfm_buf_pos++;
}

// The write shifter takes each byte as it arrives.
//
// DELIBERATELY NOT PACED, unlike the read side.  This model has no flux-level
// engine, so the FIFO's only observable role on the write side is the
// handshake's free-space report, and taking the byte here keeps that report
// truthful WITHOUT the handshake register draining the FIFO as a side effect
// of being read -- the side effect the note above rHandshake describes.
//
// Pacing writes at the real 16 us/byte was tried and reverted: MacTest formats
// an 800K disk through ISM write mode, roughly a million bytes, which at the
// real rate is ~16 s of emulated time and overruns se30-mactest's and
// iicx-mactest's 250M-cycle budgets.  Write TIMING is not modelled here (no
// more than the rest of this path models flux), and making it so is a change
// to what those rows are allowed to take, which is their owners' call.
static void ism_write_shifter_take(iwm_t *iwm) {
    if (!iwm->in_ism_mode || !(iwm->ism_mode & ISM_MODE_ACTION))
        return;
    if (iwm->ism_fifo_count > 0)
        iwm->ism_fifo_count--;
}

// === ISM transfer engine ====================================================
//
// The ISM moves one byte per bit-cell time, on its own clock, and the FIFO is
// the buffer between that clock and the CPU.  Modelling it that way is what
// lets rHandshake be what the hardware is -- a STATUS register -- instead of
// the thing that pumps the transfer.
//
// MFM at 500 kbit/s is 16 us per byte (swim.md: "a new byte arrives every 16
// microseconds", and the 2-byte FIFO extends the allowable CPU latency to
// ~32 us before an overrun).
#define ISM_BYTE_NS 16000.0

// The ISM's transfer slot (the drive set's event, so its source is the drive set)
static void swim_service_callback(void *source, uint64_t data) {
    iwm_t *iwm = ((floppy_t *)source)->iwm;
    (void)data;
    iwm->ism_service_armed = false;
    // Both conditions: the chip can LEAVE ISM mode with ACTION still set in
    // ism_mode (wZeros clears bit 6 and the other bits keep their values), and
    // an engine that only checked ACTION then re-armed itself forever --
    // pumping mfm_build_sector, and with it a disk_read_data, every slot for
    // the rest of the run.
    if (!iwm->in_ism_mode || !(iwm->ism_mode & ISM_MODE_ACTION))
        return;

    if (iwm->ism_mode & ISM_MODE_WRITE) {
        // Nothing to do: the write side is drained at wData/wMark, not paced.
        // See the note there.
    } else {
        // The read head delivers ONE byte per slot.  Not mfm_fill_fifo(): that
        // tops the FIFO up to capacity, so the following slot would always find
        // it full.
        if (iwm->ism_fifo_count < ISM_FIFO_SIZE) {
            mfm_deliver_byte(iwm);
        }
        // The FIFO being full here IS the documented read underrun -- "the FIFO
        // has two bytes to be read, but the processor is not reading them fast
        // enough" (ISM ASIC spec, Error register $2) -- and the paced engine is
        // what made that state expressible at all.  ISM_ERR_UNDERRUN is still
        // NOT raised, and tried-and-reverted is why: the emulated CPU's
        // poll-and-read loop routinely takes more than one 16 us slot, so the
        // bit fires on every normal transfer and se30-format-hd, se30-mactest
        // and iicx-mactest all stop reaching their goldens.
        //
        // The deeper reason it is a false positive HERE: on the chip, a full
        // FIFO at the read head means the byte is LOST.  This engine just skips
        // the delivery, so nothing is lost and there is nothing to report.
        // Raising the bit would be stricter than the model's own behaviour.
        // Making it truthful means modelling the dropped byte -- at which point
        // reads genuinely fail, which is a fidelity step well beyond this
        // model.  See ISM_ERR_UNDERRUN in floppy_internal.h.
    }

    swim_service_arm(iwm);
}

// Arms the next service slot while ACTION is set; idempotent.
static void swim_service_arm(iwm_t *iwm) {
    if (!iwm->in_ism_mode || !(iwm->ism_mode & ISM_MODE_ACTION) || !iwm->fd->scheduler)
        return;
    if (iwm->ism_service_armed)
        return;
    iwm->ism_service_armed = true;
    scheduler_new_cpu_event(iwm->fd->scheduler, iwm->ev_ism_service, 0, 0, (uint64_t)ISM_BYTE_NS);
}

static void swim_service_stop(iwm_t *iwm) {
    if (!iwm->fd->scheduler)
        return;
    remove_event(iwm->fd->scheduler, iwm->ev_ism_service);
    iwm->ism_service_armed = false;
}

// Skips non-mark bytes at the start of the MFM sector buffer to simulate
// the SWIM hardware's automatic mark search after ACTION is set
static void mfm_skip_to_mark(iwm_t *iwm) {
    uint16_t start = iwm->mfm_buf_pos;
    while (iwm->mfm_buf_pos < iwm->mfm_buf_len) {
        if (iwm->mfm_sector_mark[iwm->mfm_buf_pos])
            break;
        iwm->mfm_buf_pos++;
    }
    LOG_OBJ(iwm->fd->object, 5, "ISM: mark search skipped %d bytes (pos %d -> %d, byte=0x%02X)",
            iwm->mfm_buf_pos - start, start, iwm->mfm_buf_pos,
            (iwm->mfm_buf_pos < iwm->mfm_buf_len) ? iwm->mfm_sector_buf[iwm->mfm_buf_pos] : 0);
}

// ============================================================================
// ISM Write Capture — persists sector data written via wData to disk image
// ============================================================================

// Resets the ISM write capture state machine
static void ism_write_capture_reset(iwm_t *iwm) {
    iwm->ism_write_state = 0;
    iwm->ism_write_pos = 0;
    iwm->ism_write_a1_count = 0;
    iwm->ism_write_id_pos = 0;
    iwm->ism_write_id_valid = false;
}

// Flushes captured sector data to the disk image
static void ism_write_capture_flush(iwm_t *iwm) {
    if (iwm->ism_write_pos != 512) {
        LOG_OBJ(iwm->fd->object, 1, "ISM write: incomplete sector (%d bytes), not flushing", iwm->ism_write_pos);
        return;
    }

    int drv = ISM_DRIVE_INDEX(iwm);
    image_t *img = floppy_cabled_disk(iwm->fd, drv);
    if (!img) {
        LOG_OBJ(iwm->fd->object, 1, "ISM write: no disk in drive %d", drv);
        return;
    }

    floppy_media_t m;
    if (!floppy_media_current(iwm->fd, (unsigned)drv, &m))
        return;

    int track = iwm->mfm_cur_track;
    int side = iwm->mfm_cur_side;
    int sector = iwm->mfm_cur_sector; // 1-based

    int sectors_per_track = ism_mfm_spt(iwm, drv);

    // An ID field written ahead of this data field in the same ACTION names the
    // sector, as on the disk: a later read finds this data behind that header.
    // A format, or any whole-track write, lays its sectors down in whatever
    // order and interleave the driver chose, so taking the position the last
    // read left behind put each field on the wrong block.  The latched
    // position stays the target only for a data field written with no ID
    // field before it -- rewriting one sector after reading its header.
    if (iwm->ism_write_id_valid) {
        const uint8_t *id = iwm->ism_write_id;
        // The medium can hold only what its geometry has: like the GCR path's
        // header check, a field naming anything else is dropped, never folded
        // onto some other block.
        if (id[0] >= NUM_TRACKS || id[1] >= m.sides || id[2] < 1 || id[2] > sectors_per_track) {
            LOG_OBJ(iwm->fd->object, 1,
                    "ISM write: ID field C=%d H=%d R=%d N=%d outside the medium; data field dropped", id[0], id[1],
                    id[2], id[3]);
            return;
        }
        if (id[0] != track || id[1] != side)
            LOG_OBJ(iwm->fd->object, 1, "ISM write: ID field C=%d H=%d written with the head at T=%d S=%d", id[0],
                    id[1], track, side);
        track = id[0];
        side = id[1];
        sector = id[2];
    }

    if (sector < 1 || sector > sectors_per_track) {
        LOG_OBJ(iwm->fd->object, 1, "ISM write: invalid sector %d (max %d)", sector, sectors_per_track);
        return;
    }
    // A write-protected disk takes no data field (the drive's sense says so;
    // a guest that writes anyway lays nothing down).
    if (!image_is_writable(img)) {
        LOG_OBJ(iwm->fd->object, 1, "ISM write: T=%d S=%d Sec=%d refused, the disk is write-protected", track, side,
                sector);
        return;
    }

    // The sector's place in the image: the one MFM layout
    floppy_media_t lay;
    ism_mfm_media(iwm, drv, &lay);
    size_t offset = floppy_media_sector_offset(&lay, track, side, sector - 1);
    if (offset + 512 > disk_size(img)) {
        LOG_OBJ(iwm->fd->object, 0, "ISM write: offset %zu + 512 > disk size %llu", offset,
                (unsigned long long)disk_size(img));
        return;
    }

    // Writing an MFM data field IS laying MFM down on this medium.  Until this
    // ran, the model only knew the medium's CLASS (from the image size) and
    // guessed its format; now it knows.  This is what lets the framing
    // predicate work at all -- MacTest formats a DD disk as MFM, which the
    // image's 800K size can never express.
    floppy_media_set_format(iwm->fd, (unsigned)drv, m.hd ? FLOPPY_FMT_MFM_1440K : FLOPPY_FMT_MFM_720K);

    size_t written = disk_write_data(img, offset, iwm->ism_write_buf, 512);
    LOG_OBJ(iwm->fd->object, 3, "ISM write: flushed T=%d S=%d Sec=%d (%zu bytes written)", track, side, sector,
            written);

    // The head has passed this sector: a following data field written in the
    // same ACTION with no ID field of its own belongs to the next one, in the
    // model's 1:1 rotation order (mfm_advance_sector).  Without this every
    // such field of the track landed on the same image block.
    iwm->mfm_cur_sector = (uint8_t)(sector >= sectors_per_track ? 1 : sector + 1);

    // Invalidate MFM read buffer so subsequent reads pick up the new data
    mfm_buf_drop(iwm);
}

// ============================================================================
// SWIM IWM-Mode Read/Write (with mode-switch detection and echo behavior)
// ============================================================================

// The SWIM's mode-register write hook (floppy_internal.h).  Watches bit 6 of
// four consecutive mode writes for the IWM->ISM entry sequence; returns true
// when the switch completed and the caller must NOT store the byte.
static bool swim_mode_write_hook(iwm_t *iwm, uint8_t byte) {
    uint8_t bit6 = (byte >> 6) & 1;

    if (bit6 == ISM_SWITCH_PATTERN[iwm->mode_switch_count]) {
        iwm->mode_switch_count++;
        LOG_OBJ(iwm->fd->object, 5, "SWIM: Mode switch sequence %d/4 (bit6=%d)", iwm->mode_switch_count, bit6);

        if (iwm->mode_switch_count == 4) {
            iwm->in_ism_mode = true;
            iwm->mode_switch_count = 0;
            swim_ism_enter(iwm);
            floppy_enbl_update(iwm);
            LOG_OBJ(iwm->fd->object, 2, "SWIM: Switched to ISM mode");
            return true;
        }
    } else {
        // Mismatch: reset the sequence, but this byte may start a new one.
        iwm->mode_switch_count = (bit6 == ISM_SWITCH_PATTERN[0]) ? 1 : 0;
    }
    return false;
}

// ============================================================================
// ISM Register Reset
// ============================================================================

// The switch from the IWM register set into the ISM's.  The SWIM reference
// resets Setup, Mode and Error, and the parameter RAM's counter, only on
// /RESET (swim_bus_reset); the only thing it says about switching
// register sets is that "the current levels of the phase lines are carried
// over".  So the ISM registers keep what the driver last programmed, the mode
// register's ISM bit is set, and the phase register takes the IWM's phase
// lines.  The model's own view of the track (the sector buffer and the write
// capture) is dropped, since the head may have moved in IWM mode.
static void swim_ism_enter(iwm_t *iwm) {
    iwm->ism_mode |= ISM_MODE_ISM_IWM;
    iwm->ism_phase = (uint8_t)((iwm->ism_phase & 0xF0) | iwm_phase_lines(iwm->iwm_lines));
    iwm->mfm_buf_len = 0;
    iwm->mfm_buf_pos = 0;
    ism_write_capture_reset(iwm);
    LOG_OBJ(iwm->fd->object, 2, "SWIM: ISM entered (phase=0x%02X, registers kept)", iwm->ism_phase);
}

// Bus /RESET for the SWIM half: the ISM register file back to power-on.
static void swim_bus_reset(iwm_t *iwm) {
    swim_ism_reset(iwm);
    iwm->in_ism_mode = false; // a reset leaves the chip in IWM mode
    iwm->mode_switch_count = 0;
    iwm->iwm_write_latch = 0;
    iwm->iwm_latch_valid = false;
}

static void swim_ism_reset(iwm_t *iwm) {
    iwm->ism_mode = ISM_MODE_ISM_IWM; // bit 6 set = ISM mode active
    iwm->ism_phase = 0xF0; // all phase outputs, all low
    iwm->ism_setup = 0x00;
    iwm->ism_error = 0x00;
    iwm->ism_param_idx = 0;
    iwm->ism_iwm_config = 0;
    memset(iwm->ism_param, 0, sizeof(iwm->ism_param));
    iwm->ism_fifo_count = 0;
    memset(iwm->ism_fifo, 0, sizeof(iwm->ism_fifo));
    memset(iwm->ism_fifo_mark, 0, sizeof(iwm->ism_fifo_mark));
    iwm->ism_crc = FLOPPY_MFM_CRC_INIT;
    mfm_buf_drop(iwm);
    iwm->mfm_cur_sector = 1;
    iwm->mfm_cur_side = 0;
    ism_write_capture_reset(iwm);

    // Carry over IWM phase line states to ISM phase register
    iwm->ism_phase = (uint8_t)(0xF0 | iwm_phase_lines(iwm->iwm_lines)); // all outputs enabled

    LOG_OBJ(iwm->fd->object, 2, "SWIM: ISM registers reset (phase=0x%02X)", iwm->ism_phase);
}

// ============================================================================
// ISM Mode Register Logic
// ============================================================================

// ISM drive control via phase register: decode CA lines and LSTRB
static void swim_ism_phase_control(iwm_t *iwm, uint8_t old_phase) {
    uint8_t new_phase = iwm->ism_phase;

    // Check if LSTRB transitioned high (bit 3 in phase value, bit 7 for output enable)
    bool old_lstrb = (old_phase & 0x08) && (old_phase & 0x80);
    bool new_lstrb = (new_phase & 0x08) && (new_phase & 0x80);

    // An LSTRB strobe only reaches a drive that is enabled (ENBL1/ENBL2 in the
    // ISM mode register).  With no drive enabled the phase lines are still
    // latched (for read-back), but no drive command executes.  This matters for
    // the ROM's SWIM self-test (Chk4SWIM/ISMModeTest): it disables the drives
    // ($BF -> wZeros, clearing ENBL1/ENBL2) and then runs a phase-register
    // read-back loop that writes $F2..$FF — and $FF is CA0/CA1/CA2=1 + LSTRB,
    // i.e. the EJECT command.  Without this gate that read-back spuriously
    // ejects a pre-inserted boot floppy (real hardware does not, because the
    // drives are disabled), parking the machine at the blinking-"?" disk.
    bool drive_enabled = (iwm->ism_mode & (ISM_MODE_DRIVE1 | ISM_MODE_DRIVE2)) != 0;

    if (new_lstrb && !old_lstrb && drive_enabled) {
        // LSTRB went high: execute drive command
        iwm->iwm_lines = iwm_lines_with_phase(iwm->iwm_lines, (uint8_t)(new_phase | 0x08));
        floppy_disk_control(iwm);
    }

    // Always sync CA lines to iwm_lines for disk_status reads
    iwm->iwm_lines = iwm_lines_with_phase(iwm->iwm_lines, new_phase);
}

// What a read-mode mfm_fill_fifo would leave in the FIFO, without filling it:
// returns the count and sets *head to the byte at the FIFO head ($FF when
// empty, as ism_fifo_pop's underrun returns).  When the current sector buffer
// is spent the refill builds the next sector, which reads the image; an
// inspection cannot see that sector, so it reports only what the FIFO and the
// current buffer hold.
static int ism_fifo_peek_fill(const iwm_t *iwm, uint8_t *head) {
    int count = iwm->ism_fifo_count;
    int pending = iwm->mfm_buf_len > iwm->mfm_buf_pos ? iwm->mfm_buf_len - iwm->mfm_buf_pos : 0;
    if (count == 0 && pending > 0)
        *head = iwm->mfm_sector_buf[iwm->mfm_buf_pos];
    else
        *head = count > 0 ? iwm->ism_fifo[0] : 0xFF;
    count += pending;
    return count < ISM_FIFO_SIZE ? count : ISM_FIFO_SIZE;
}

// Reads from the ISM register file: the guest's read, or an inspection's
// (`peek`), which reports the same value but pops no FIFO byte (rData, rMark),
// fills no FIFO from the sector buffer (rMark, rHandshake), drains none
// (rHandshake in write mode), clears no rError and advances no rParam index.
static uint8_t swim_ism_read(iwm_t *iwm, uint32_t offset, bool peek) {
    GS_ASSERT(offset >= 8 && offset <= 15);

    switch (offset) {
    case 8: { // rData: pop data byte from FIFO
        if (peek)
            return iwm->ism_fifo_count > 0 ? iwm->ism_fifo[0] : 0xFF;
        bool is_mark = false;
        uint8_t byte = ism_fifo_pop(iwm, &is_mark);
        if (is_mark && !iwm->ism_error)
            iwm->ism_error |= ISM_ERR_MARK_IN_DATA;
        LOG_OBJ(iwm->fd->object, 7, "ISM rData: 0x%02X (mark=%d, fifo=%d)", byte, is_mark, iwm->ism_fifo_count);
        if (iwm->ism_mode & ISM_MODE_ACTION)
            LOG_OBJ(iwm->fd->object, 6, "ISM rData: 0x%02X mark=%d crc=0x%04X err=0x%02X", byte, is_mark, iwm->ism_crc,
                    iwm->ism_error);
        return byte;
    }
    case 9: { // rMark: pop mark byte from FIFO (no error)
        if (peek) {
            uint8_t head = iwm->ism_fifo_count > 0 ? iwm->ism_fifo[0] : 0xFF;
            if ((iwm->ism_mode & ISM_MODE_ACTION) && !(iwm->ism_mode & ISM_MODE_WRITE))
                ism_fifo_peek_fill(iwm, &head);
            return head;
        }
        if ((iwm->ism_mode & ISM_MODE_ACTION) && !(iwm->ism_mode & ISM_MODE_WRITE))
            mfm_fill_fifo(iwm);

        bool is_mark = false;
        uint8_t byte = ism_fifo_pop(iwm, &is_mark);
        LOG_OBJ(iwm->fd->object, 7, "ISM rMark: 0x%02X (mark=%d, fifo=%d)", byte, is_mark, iwm->ism_fifo_count);
        if (iwm->ism_mode & ISM_MODE_ACTION)
            LOG_OBJ(iwm->fd->object, 6, "ISM rMark: 0x%02X mark=%d crc=0x%04X err=0x%02X", byte, is_mark, iwm->ism_crc,
                    iwm->ism_error);
        return byte;
    }
    case 10: { // rError: return error register, then clear
        uint8_t err = iwm->ism_error;
        if (peek)
            return err;
        iwm->ism_error = 0;
        LOG_OBJ(iwm->fd->object, 6, "ISM rError: 0x%02X (cleared)", err);
        return err;
    }
    case 11: { // rParam: read parameter RAM (auto-increment)
        uint8_t val = iwm->ism_param[iwm->ism_param_idx & 0x0F];
        if (peek)
            return val;
        iwm->ism_param_idx = (iwm->ism_param_idx + 1) & 0x0F;
        LOG_OBJ(iwm->fd->object, 7, "ISM rParam[%d]: 0x%02X", (iwm->ism_param_idx - 1) & 0x0F, val);
        return val;
    }
    case 12: // rPhase
        LOG_OBJ(iwm->fd->object, 7, "ISM rPhase: 0x%02X", iwm->ism_phase);
        return iwm->ism_phase;

    case 13: // rSetup
        LOG_OBJ(iwm->fd->object, 7, "ISM rSetup: 0x%02X", iwm->ism_setup);
        return iwm->ism_setup;

    case 14: // rStatus: return current mode register
        LOG_OBJ(iwm->fd->object, 7, "ISM rStatus: 0x%02X", iwm->ism_mode);
        return iwm->ism_mode;

    case 15: { // rHandshake: derive from current state
        // DRIVE2 selects drive 1; DRIVE1 (or neither) selects drive 0.
        int drv = ISM_DRIVE_INDEX(iwm);

        uint8_t hdshk = 0;

        // Bit 0: MarkByte — next FIFO byte is a mark
        if (iwm->ism_fifo_count > 0 && iwm->ism_fifo_mark[0])
            hdshk |= ISM_HDSHK_MARK_BYTE;

        // Bit 1: CRC non-zero — look ahead through FIFO
        {
            uint16_t crc = iwm->ism_crc;
            bool crc_ok = (crc == 0);
            for (int i = 0; i < iwm->ism_fifo_count && !crc_ok; i++) {
                if (iwm->ism_fifo_mark[i])
                    crc = FLOPPY_MFM_CRC_INIT;
                crc = codec_crc16_xmodem_byte(crc, iwm->ism_fifo[i]);
                if (crc == 0)
                    crc_ok = true;
            }
            if (!crc_ok)
                hdshk |= ISM_HDSHK_CRC_NZ;
        }

        // Bit 2: RDDATA (always 1)
        hdshk |= ISM_HDSHK_RDDATA;

        // Bit 3: SENSE (drive status via current phase lines)
        if (floppy_disk_status_at(iwm, drv, iwm->iwm_lines, peek))
            hdshk |= ISM_HDSHK_SENSE;

        // Bit 4: MotorOnState
        if (iwm->ism_mode & ISM_MODE_MOTOR_ON)
            hdshk |= ISM_HDSHK_MOTOR_ON;

        // Bit 5: ErrorFlag
        if (iwm->ism_error != 0)
            hdshk |= ISM_HDSHK_ERROR;

        // Bits 6-7: FIFO status.
        //
        // READING THIS REGISTER MOVES DATA: in write mode it drains the FIFO,
        // and in read mode it calls mfm_fill_fifo, which can advance the
        // sector and perform a disk_read_data.  That is wrong -- SWIM3, which
        // is scheduler-driven, keeps its register reads pure.
        //
        // TRIED AND REVERTED (2026-09-11).  Making it pure -- reporting
        // availability without performing the refill, and having wData/wMark
        // hand each byte to the shifter instead of the drain -- builds, passes
        // every unit test, and BREAKS THE MACHINE: se30-format-hd,
        // se30-mactest, se30-cdrom, iicx-mactest and iici-aux3-8bpp all stop
        // reaching their goldens, because the SE/30 ROM's transfer loop relies
        // on the handshake read to pump the transfer and rData's own refill is
        // not enough in the sequence the ROM actually uses.
        //
        // The scheduler-paced service slot at the data rate (16 us/byte at
        // 500 kbit/s) now exists (swim_service_callback), and with it the
        // pure register works on System 7 boots -- at the disk's rate, about
        // twice the instructions to a 7.0.1 floppy desktop.  It is still not
        // pure, because System 6.0.8's driver on a IIci then cannot mount a
        // 1.4 MB disk ("This disk is unreadable"): after an address mark it
        // polls rHandshake about 32 times for the next byte, about 10 us of
        // emulated time, shorter than the 16 us byte, because a SWIM register
        // access costs the boards' I/O islands 2 CPU cycles.  With the SWIM
        // row charging 12 cycles the same mount works on the pure register
        // (the SWIM's real access time on these boards is not established).
        // So the pure register waits for that access time; until then the
        // poll pumps the transfer.
        //
        // A peek (the debugger's) reports what the read would without moving
        // anything: see ism_fifo_peek_fill for the one thing it cannot see.
        if (iwm->ism_mode & ISM_MODE_WRITE) {
            // Drains the FIFO as a side effect of being READ.  This defect is
            // REAL -- a logpoint or the guest's poll count touching this
            // register changes emulated state, and throughput depends on poll
            // count rather than time.  It cannot be removed on its own: see
            // the note above rHandshake.
            int count = iwm->ism_fifo_count;
            if (iwm->ism_mode & ISM_MODE_ACTION) {
                count = 0;
                if (!peek)
                    iwm->ism_fifo_count = 0;
            }
            int space = ISM_FIFO_SIZE - count;
            if (space >= 1)
                hdshk |= ISM_HDSHK_DAT1BYTE;
            if (space >= 2)
                hdshk |= ISM_HDSHK_DAT2BYTE;
        } else {
            // A byte is available if the FIFO holds one, or the sector buffer
            // still has bytes the next rData would pull in.  Same answer the
            // old refill produced, without performing it.
            // Likewise: reading the status register is what pumps the read
            // transfer in this model.
            int avail = iwm->ism_fifo_count;
            if ((iwm->ism_mode & ISM_MODE_ACTION) && peek) {
                uint8_t head;
                avail = ism_fifo_peek_fill(iwm, &head);
            } else if (iwm->ism_mode & ISM_MODE_ACTION) {
                mfm_fill_fifo(iwm);
                avail = iwm->ism_fifo_count;
            }
            if (avail >= 1)
                hdshk |= ISM_HDSHK_DAT1BYTE;
            if (avail >= 2)
                hdshk |= ISM_HDSHK_DAT2BYTE;
        }

        if (peek)
            return hdshk;
        LOG_OBJ(iwm->fd->object, 7, "ISM rHandshake: 0x%02X (fifo=%d, err=0x%02X)", hdshk, iwm->ism_fifo_count,
                iwm->ism_error);
        if (iwm->ism_mode & ISM_MODE_ACTION)
            LOG_OBJ(iwm->fd->object, 6, "ISM rHdshk: 0x%02X mark=%d crc_nz=%d err=%d fifo=%d pos=%d/%d", hdshk,
                    !!(hdshk & ISM_HDSHK_MARK_BYTE), !!(hdshk & ISM_HDSHK_CRC_NZ), !!(hdshk & ISM_HDSHK_ERROR),
                    iwm->ism_fifo_count, iwm->mfm_buf_pos, iwm->mfm_buf_len);
        return hdshk;
    }
    default:
        LOG_OBJ(iwm->fd->object, 1, "ISM: Unknown read register %d", offset);
        return 0;
    }
}

// Latch head select into mfm_cur_side when ACTION rises: Setup bit 0 selects
// the source.
static void ism_latch_head(iwm_t *iwm) {
    if (iwm->ism_setup & ISM_SETUP_HDSEL_EN)
        iwm->mfm_cur_side = (iwm->ism_mode & ISM_MODE_HDSEL) ? 1 : 0;
    else
        iwm->mfm_cur_side = iwm->fd->sel ? 1 : 0;
}

// Helper: handles ACTION-set logic for both wZeros and wOnes
static void swim_handle_action_set(iwm_t *iwm, uint8_t old_mode) {
    // A write ACTION latches where the head is, exactly as a read one does:
    // ism_write_capture_flush targets mfm_cur_track/side.  Skipping this when
    // WRITE was already set let a driver that sets WRITE|ACTION in one store
    // flush to whatever track a previous read left behind (0 on a fresh boot).
    // The sector stays as the read path left it: the header just found.
    if ((iwm->ism_mode & ISM_MODE_ACTION) && (iwm->ism_mode & ISM_MODE_WRITE) && !(old_mode & ISM_MODE_ACTION)) {
        uint8_t buf_side = iwm->mfm_cur_side;
        uint8_t buf_track = iwm->mfm_cur_track;
        ism_latch_head(iwm);
        const floppy_drive_t *d = floppy_cabled_drive(iwm->fd, ISM_DRIVE_INDEX(iwm));
        iwm->mfm_cur_track = d ? (uint8_t)d->track : 0;
        // The read buffer describes the old position; drop it if that moved.
        if (iwm->mfm_cur_side != buf_side || iwm->mfm_cur_track != buf_track)
            mfm_buf_drop(iwm);
        LOG_OBJ(iwm->fd->object, 3, "ISM: ACTION set for write, track=%d side=%d sector=%d", iwm->mfm_cur_track,
                iwm->mfm_cur_side, iwm->mfm_cur_sector);
    }
    if ((iwm->ism_mode & ISM_MODE_ACTION) && !(iwm->ism_mode & ISM_MODE_WRITE)) {
        if (!(old_mode & ISM_MODE_ACTION)) {
            // Save buffer's track/side before latching new values
            uint8_t buf_side = iwm->mfm_cur_side;
            uint8_t buf_track = iwm->mfm_cur_track;
            ism_latch_head(iwm);
            LOG_OBJ(iwm->fd->object, 3, "ISM: ACTION set, side=%d (sel=%d setup=0x%02X)", iwm->mfm_cur_side,
                    iwm->fd->sel, iwm->ism_setup);
            const floppy_drive_t *d = floppy_cabled_drive(iwm->fd, ISM_DRIVE_INDEX(iwm));
            int cur_trk = d ? d->track : 0;
            // Invalidate buffer only when side or track changed
            if (iwm->mfm_buf_len > 0 && (iwm->mfm_cur_side != buf_side || cur_trk != buf_track)) {
                mfm_buf_drop(iwm);
            }
            // Simulate disk rotation
            if (iwm->mfm_buf_len > 0 && iwm->mfm_buf_pos >= MFM_DATA_START_OFFSET) {
                mfm_advance_sector(iwm);
            }
            // Build fresh sector if buffer is empty or exhausted
            if (iwm->mfm_buf_len == 0 || iwm->mfm_buf_pos >= iwm->mfm_buf_len) {
                mfm_build_sector(iwm);
            }
            // Skip sync/gap bytes to next mark (SWIM auto mark search)
            mfm_skip_to_mark(iwm);
            mfm_fill_fifo(iwm); // prime; the service slot takes it from here
            LOG_OBJ(iwm->fd->object, 5, "ISM: ACTION set for read (pos=%d/%d)", iwm->mfm_buf_pos, iwm->mfm_buf_len);
        }
    }
}

// Helper: handles FIFO clear toggle (bit 0: 1->0 transition)
static void swim_handle_fifo_clear(iwm_t *iwm, uint8_t old_mode) {
    if ((old_mode & ISM_MODE_CLEAR_FIFO) && !(iwm->ism_mode & ISM_MODE_CLEAR_FIFO)) {
        iwm->ism_fifo_count = 0;
        memset(iwm->ism_fifo, 0, sizeof(iwm->ism_fifo));
        memset(iwm->ism_fifo_mark, 0, sizeof(iwm->ism_fifo_mark));
        iwm->ism_crc = FLOPPY_MFM_CRC_INIT;
        iwm->ism_error = 0;
        LOG_OBJ(iwm->fd->object, 6, "ISM: FIFO cleared, CRC reset to 0x%04X", FLOPPY_MFM_CRC_INIT);
    }
}

// Writes to the ISM register file
static void swim_ism_write(iwm_t *iwm, uint32_t offset, uint8_t byte) {
    GS_ASSERT(offset <= 7);

    switch (offset) {
    case 0: // wData: push data byte into FIFO
        if (ism_fifo_push(iwm, byte, false)) {
            if (!iwm->ism_error)
                iwm->ism_error |= ISM_ERR_OVERRUN;
        }
        ism_write_shifter_take(iwm);
        iwm->ism_crc = codec_crc16_xmodem_byte(iwm->ism_crc, byte);
        // Capture sector data during WRITE+ACTION
        if ((iwm->ism_mode & (ISM_MODE_WRITE | ISM_MODE_ACTION)) == (ISM_MODE_WRITE | ISM_MODE_ACTION)) {
            if (iwm->ism_write_state == 0) {
                // Scanning: check for an ID ($FE) or data ($FB) address mark after $A1 marks
                if (iwm->ism_write_a1_count >= 3 && byte == 0xFB) {
                    iwm->ism_write_state = 1;
                    iwm->ism_write_pos = 0;
                    LOG_OBJ(iwm->fd->object, 4, "ISM write: data mark found, capturing sector data");
                } else if (iwm->ism_write_a1_count >= 3 && byte == 0xFE) {
                    // A new ID field supersedes any earlier one not yet used
                    iwm->ism_write_state = 2;
                    iwm->ism_write_id_pos = 0;
                    iwm->ism_write_id_valid = false;
                    LOG_OBJ(iwm->fd->object, 4, "ISM write: ID mark found, capturing ID field");
                }
                iwm->ism_write_a1_count = 0; // non-mark byte resets count
            } else if (iwm->ism_write_state == 2) {
                // Capturing the ID field: track, side, sector, size code
                iwm->ism_write_id[iwm->ism_write_id_pos++] = byte;
                if (iwm->ism_write_id_pos == sizeof iwm->ism_write_id) {
                    iwm->ism_write_id_valid = true;
                    iwm->ism_write_state = 0; // its CRC follows; scan for the data mark
                    LOG_OBJ(iwm->fd->object, 4, "ISM write: ID field C=%d H=%d R=%d N=%d", iwm->ism_write_id[0],
                            iwm->ism_write_id[1], iwm->ism_write_id[2], iwm->ism_write_id[3]);
                }
            } else if (iwm->ism_write_state == 1) {
                // Capturing: store data bytes
                if (iwm->ism_write_pos < 512) {
                    iwm->ism_write_buf[iwm->ism_write_pos++] = byte;
                    if (iwm->ism_write_pos == 512) {
                        ism_write_capture_flush(iwm);
                        ism_write_capture_reset(iwm);
                    }
                }
            }
        }
        LOG_OBJ(iwm->fd->object, 7, "ISM wData: 0x%02X (fifo=%d)", byte, iwm->ism_fifo_count);
        break;

    case 1: // wMark: push mark byte into FIFO
        if (ism_fifo_push(iwm, byte, true)) {
            if (!iwm->ism_error)
                iwm->ism_error |= ISM_ERR_OVERRUN;
        }
        ism_write_shifter_take(iwm);
        iwm->ism_crc = codec_crc16_xmodem_byte(iwm->ism_crc, byte);
        // Track $A1 mark bytes for write capture state machine
        if ((iwm->ism_mode & (ISM_MODE_WRITE | ISM_MODE_ACTION)) == (ISM_MODE_WRITE | ISM_MODE_ACTION)) {
            if (byte == 0xA1)
                iwm->ism_write_a1_count++;
            else
                iwm->ism_write_a1_count = 0;
        }
        LOG_OBJ(iwm->fd->object, 7, "ISM wMark: 0x%02X (fifo=%d)", byte, iwm->ism_fifo_count);
        break;

    case 2: // wCRC (ACTION=1) or wIWMConfig (ACTION=0)
        if (iwm->ism_mode & ISM_MODE_ACTION) {
            // ISM ASIC spec, $2 WRITE: "A write to this location will set a
            // STATUS IN THE FIFO which will cause the CRC bytes to be written
            // on the disk.  Since the status bit moves through the FIFO, the
            // CRC bytes will shift out after the last bit of data is written."
            //
            // It is a token, not two data bytes.  The old code pushed the two
            // bytes literally AND discarded both push return values -- unlike
            // every other push site, which checks and sets an error -- so with
            // a byte already in a two-entry FIFO the CRC low byte, or both,
            // vanished with no error flag and the field reached the disk with
            // no CRC.  Modelling it as a token makes the capacity question
            // disappear: the token rides with the entry rather than occupying
            // one.
            // The token rides the FIFO and the CRC bytes shift out after the
            // last data byte.  With no flux-level engine the token and an
            // immediate emission are indistinguishable, so what is modelled is
            // the observable part: the field closes here and the next one
            // starts a fresh CRC.
            LOG_OBJ(iwm->fd->object, 6, "ISM wCRC: CRC 0x%04X emitted, field closed", iwm->ism_crc);
            iwm->ism_crc = FLOPPY_MFM_CRC_INIT;
        } else {
            iwm->ism_iwm_config = byte;
            LOG_OBJ(iwm->fd->object, 6, "ISM wIWMConfig: 0x%02X", byte);
        }
        break;

    case 3: // wParam: write to parameter RAM (auto-increment)
        iwm->ism_param[iwm->ism_param_idx & 0x0F] = byte;
        LOG_OBJ(iwm->fd->object, 7, "ISM wParam[%d]: 0x%02X", iwm->ism_param_idx & 0x0F, byte);
        iwm->ism_param_idx = (iwm->ism_param_idx + 1) & 0x0F;
        break;

    case 4: { // wPhase: set phase register
        uint8_t old_phase = iwm->ism_phase;
        iwm->ism_phase = byte;
        swim_ism_phase_control(iwm, old_phase);
        LOG_OBJ(iwm->fd->object, 7, "ISM wPhase: 0x%02X (was 0x%02X)", byte, old_phase);
        break;
    }
    case 5: // wSetup
        iwm->ism_setup = byte;
        LOG_OBJ(iwm->fd->object, 6, "ISM wSetup: 0x%02X", byte);
        break;

    case 6: { // wZeros: clear specified bits in mode register
        uint8_t old_mode = iwm->ism_mode;
        iwm->ism_mode &= ~byte;
        // ISM ASIC spec, Parameter Data Register $3: "The increment counter
        // presets the addresses to zero any time that a write to the Write
        // Zeroes ($6) location occurs or a /Reset occurs."  wOnes ($7)
        // deliberately does NOT -- do not symmetrise these two cases.
        iwm->ism_param_idx = 0;
        LOG_OBJ(iwm->fd->object, 5, "ISM wZeros: 0x%02X (mode: 0x%02X -> 0x%02X) pos=%d/%d", byte, old_mode,
                iwm->ism_mode, iwm->mfm_buf_pos, iwm->mfm_buf_len);

        // Reset write capture when WRITE or ACTION is cleared
        if ((old_mode & (ISM_MODE_WRITE | ISM_MODE_ACTION)) &&
            ((old_mode ^ iwm->ism_mode) & (ISM_MODE_WRITE | ISM_MODE_ACTION)))
            ism_write_capture_reset(iwm);

        // Log when ACTION is cleared
        if ((old_mode & ISM_MODE_ACTION) && !(iwm->ism_mode & ISM_MODE_ACTION))
            LOG_OBJ(iwm->fd->object, 3, "ISM: ACTION cleared, buf consumed %d/%d sec=%d", iwm->mfm_buf_pos,
                    iwm->mfm_buf_len, iwm->mfm_cur_sector);

        // If bit 6 was cleared: switch back to IWM mode
        if ((old_mode & ISM_MODE_ISM_IWM) && !(iwm->ism_mode & ISM_MODE_ISM_IWM)) {
            iwm->in_ism_mode = false;
            swim_service_stop(iwm);
            iwm->mode_switch_count = 0;

            // Carry ISM phase lines back to IWM state
            iwm->iwm_lines = iwm_lines_with_phase(iwm->iwm_lines, iwm->ism_phase);

            LOG_OBJ(iwm->fd->object, 2, "SWIM: Switched back to IWM mode (iwm_lines=0x%02X)", iwm->iwm_lines);
        }

        floppy_enbl_update(iwm);
        swim_handle_fifo_clear(iwm, old_mode);
        swim_handle_action_set(iwm, old_mode);
        if (iwm->ism_mode & ISM_MODE_ACTION)
            swim_service_arm(iwm);
        else if (old_mode & ISM_MODE_ACTION)
            swim_service_stop(iwm);
        break;
    }
    case 7: { // wOnes: set specified bits in mode register
        uint8_t old_mode = iwm->ism_mode;
        iwm->ism_mode |= byte;
        LOG_OBJ(iwm->fd->object, 5, "ISM wOnes: 0x%02X (mode: 0x%02X -> 0x%02X) pos=%d/%d", byte, old_mode,
                iwm->ism_mode, iwm->mfm_buf_pos, iwm->mfm_buf_len);

        // Reset write capture when WRITE transitions on
        if (!(old_mode & ISM_MODE_WRITE) && (iwm->ism_mode & ISM_MODE_WRITE))
            ism_write_capture_reset(iwm);

        floppy_enbl_update(iwm);
        swim_handle_fifo_clear(iwm, old_mode);
        swim_handle_action_set(iwm, old_mode);
        if (iwm->ism_mode & ISM_MODE_ACTION)
            swim_service_arm(iwm);
        else if (old_mode & ISM_MODE_ACTION)
            swim_service_stop(iwm);
        break;
    }
    default:
        LOG_OBJ(iwm->fd->object, 1, "ISM: Unknown write register %d = 0x%02X", offset, byte);
        break;
    }
}

// ============================================================================
// Top-Level Register Access (dispatches IWM vs ISM)
// ============================================================================

// A read of the chip at register `reg` (its four select pins): the guest's,
// or an inspection's (`peek`), which changes no state line (iwm_mode_read)
// and none of the ISM state (swim_ism_read).  In ISM mode the four address
// lines select one of sixteen registers directly, A3 being the read/write
// line (SWIM Chip User's Reference): no IWM register, and no IWM state line,
// is reached from there.
uint8_t iwm_reg_read(iwm_t *iwm, unsigned reg, bool peek) {
    uint32_t offset = reg & 0x0Fu;
    if (iwm->swim && iwm->in_ism_mode) {
        if (offset < 8) {
            if (!peek)
                LOG_OBJ(iwm->fd->object, 7, "ISM: Read from write-only address %d", offset);
            return 0;
        }
        return swim_ism_read(iwm, offset, peek);
    }
    return iwm_mode_read(iwm, offset, peek);
}

// A write of the chip at register `reg`
void iwm_reg_write(iwm_t *iwm, unsigned reg, uint8_t byte) {
    uint32_t offset = reg & 0x0Fu;
    if (iwm->swim && iwm->in_ism_mode) {
        if (offset >= 8) {
            LOG_OBJ(iwm->fd->object, 7, "ISM: Write to read-only address %d = 0x%02X", offset, byte);
            return;
        }
        swim_ism_write(iwm, offset, byte);
        return;
    }
    iwm_mode_write(iwm, offset, byte);
}

// The register port the board decodes (reg_port.h): the drive set's node
// is the chip's, so the port's chip is the drive set
static uint8_t floppy_port_read(void *chip, unsigned reg, bool peek) {
    floppy_t *fd = chip;
    return fd->iwm ? iwm_reg_read(fd->iwm, reg, peek) : 0xFF;
}
static void floppy_port_write(void *chip, unsigned reg, uint8_t value) {
    floppy_t *fd = chip;
    if (fd->iwm)
        iwm_reg_write(fd->iwm, reg, value);
}
const reg_port8_t floppy_reg_port = {.read = floppy_port_read, .write = floppy_port_write};

// ============================================================================
// Life cycle
// ============================================================================

iwm_t *iwm_init(floppy_t *fd, bool swim) {
    iwm_t *iwm = calloc(1, sizeof *iwm);
    if (!iwm)
        return NULL;
    iwm->fd = fd;
    iwm->swim = swim;
    iwm->enbl_drive = -1;
    iwm->timer_drive = -1;
    if (fd->scheduler)
        iwm->ev_motor_timer = scheduler_new_event_type(fd->scheduler, fd, "motor_off_timer", &iwm_motor_timer_expired);
    if (swim) {
        // ISM initial state (the chip powers up in IWM mode)
        iwm->ism_phase = 0xF0;
        iwm->ism_crc = FLOPPY_MFM_CRC_INIT;
        iwm->mfm_cur_sector = 1;
        iwm->ism_service_armed = false;
        if (fd->scheduler)
            iwm->ev_ism_service = scheduler_new_event_type(fd->scheduler, fd, "ism_service", &swim_service_callback);
    }
    return iwm;
}

void iwm_delete(iwm_t *iwm) {
    free(iwm);
}

// Bus /RESET.  The IWM's state bits and mode register: CA0-CA2, LSTRB,
// ENABLE, SELECT, Q6 and Q7 are the IWM's own state register, latched from
// the CPU's address lines, not VIA outputs; IWM spec rev 19: "All eight state
// bits are reset to 0 by /RESET low", and the same for the mode register.
// /RESET "places all IWM outputs in their inactive state", so /ENBL1 and
// /ENBL2 go high, and the drives preset their latches.  On a SWIM, the ISM
// register file and the IWM/ISM mode latch with it.
void iwm_reset(iwm_t *iwm) {
    iwm->mode = 0;
    iwm->iwm_lines = 0;
    for (int d = 0; d < NUM_DRIVES; d++)
        floppy_drive_preset_latches(iwm->fd, d);
    iwm->enbl_drive = -1;
    iwm_motor_timer_stop(iwm, false); // the enables are high already: latches preset above
    if (iwm->swim) {
        // remove_event and NOT scheduler_forget_source: a live device that
        // arms this again, and the primitive drops event-TYPE registrations.
        swim_service_stop(iwm);
        swim_bus_reset(iwm);
    }
}

// The chip's block: its plain data (iwm_t's prefix), which holds no pointer
void iwm_save(iwm_t *iwm, checkpoint_t *checkpoint) {
    checkpoint_save_prefix(checkpoint, iwm, iwm_t);
}

bool iwm_restored_state_valid(const iwm_t *iwm) {
    // ism_write_pos and ism_param_idx need no check: every use of the first
    // is guarded by `< 512` before its store, and every use of the second
    // masks with & 0x0F.  Neither can index out of range.
    if (iwm->ism_fifo_count > ISM_FIFO_SIZE || iwm->mfm_buf_len > MFM_SECTOR_BUF_SIZE ||
        iwm->mfm_buf_pos > iwm->mfm_buf_len || iwm->timer_drive < -1 || iwm->timer_drive >= NUM_DRIVES) {
        LOG_OBJ(iwm->fd ? iwm->fd->object : NULL, 0, "Floppy restore: SWIM FIFO %u or sector buffer %u/%u is not valid",
                iwm->ism_fifo_count, iwm->mfm_buf_pos, iwm->mfm_buf_len);
        return false;
    }
    return true;
}

// Load a saved chip over one as built; the enabled drive is derived again
bool iwm_load(iwm_t *iwm, checkpoint_t *checkpoint) {
    checkpoint_load_prefix(checkpoint, iwm, iwm_t);
    iwm->enbl_drive = floppy_enabled_drive(iwm);
    return iwm_restored_state_valid(iwm);
}

// The head-select line moved: a SWIM latches the selected drive's data side
// from it while the drive is not enabled (not mid-transfer)
void iwm_sel_changed(iwm_t *iwm, bool was) {
    floppy_t *fd = iwm->fd;
    if (!iwm->swim) {
        LOG_OBJ(fd->object, 6, "SEL signal: %s -> %s", was ? "high" : "low", fd->sel ? "high" : "low");
        return;
    }
    if (fd->sel != was)
        LOG_OBJ(fd->object, 4, "SEL signal changed: %s -> %s (ISM=%d Setup=0x%02X Mode=0x%02X)", was ? "high" : "low",
                fd->sel ? "high" : "low", iwm->in_ism_mode, iwm->ism_setup, iwm->ism_mode);
    else
        LOG_OBJ(fd->object, 6, "SEL signal: %s (no change)", fd->sel ? "high" : "low");
    if (!IWM_ENABLE(iwm) && selected_drive(iwm))
        floppy_mech_set_side(fd, (unsigned)DRIVE_INDEX(iwm), fd->sel);
}
