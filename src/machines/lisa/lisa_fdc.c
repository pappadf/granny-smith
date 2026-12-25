// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// lisa_fdc.c
// Apple Lisa intelligent floppy controller. See lisa_fdc.h and docs/reference/machines/lisa/lisa.md §13.
//
// Behavioural model: the 6504A coprocessor is represented by its 1 KB shared
// RAM plus a synchronous command engine.  When the 68000 writes the command-
// issue register (byte 0), the engine reads the command block, services it with
// disk_read_data / disk_write_data against the image_t, fills the data buffer,
// sets the status byte, and raises FDIR.  No GCR cell modelling — the
// controller returns logical 512-byte sectors (docs/reference/machines/lisa/lisa.md §13).

#include "lisa_fdc.h"

#include "checkpoint.h"
#include "cpu.h" // cpu_get_pc — guest PC for the floppy command trace
#include "floppy_geometry.h" // Sony zone geometry (public API, not the controller internals)
#include "image.h"
#include "log.h"
#include "media_ejected.h"
#include "system.h" // system_cpu — current CPU for the floppy command trace

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

LOG_CLASS(lisa_fdc, .role = "floppy_controller");

#define FDC_RAM_BYTES 1024 // controller RAM addressable by the 68000 (odd bytes)

// Command-block byte indices within the shared RAM (docs/reference/machines/lisa/lisa.md §13.2; offsets
// in the source are address-space, halved here to RAM byte indices).
#define FDC_CMDREG   0 // command-issue register
#define FDC_RWTS     1 // RWTS sub-command (CMD)
#define FDC_DRIVE    2 // drive ($00 = drive 0, the upper; $80 = drive 80, the lower)
#define FDC_SIDE     3 // side
#define FDC_SECTOR   4 // sector
#define FDC_TRACK    5 // track
#define FDC_SPEED    6 // motor speed
#define FDC_CONFIRM  7 // format confirm
#define FDC_STATUS   8 // error status (0 = OK)
#define FDC_DISKTYPE 10 // disk geometry/type the controller reports for the media in the drive
#define FDC_DISKIN                                                                                                     \
    32 // $00FCC041: NON-ZERO = disk in drive.  LisaOS's Sony driver
       // (SOURCE-SONYASM `ISDISKIN`/`DISKIN .EQU $41`) polls this byte at
       // drive init; a zero here makes FS_Mount abort with nodiskpres (614).
#define FDC_DRVCONN  36 // DrvConn: $FF when a drive is physically fitted
#define FDC_IMSK     44 // interrupt mask ($00C059): bit 3 gates IST bits 0-3, bit 7 bits 4-7
#define IMSK_DRIVE80 0x80 // drive 80 (the Sony) enabled
#define FDC_DRVSTAT  47 // drive status byte ($00C05F: present/eject/complete)

// ERRSTAT codes.  The controller numbers them in DECIMAL (write-protect is
// 20 = $14, read error 23 = $17); keep them named so the radix cannot drift.
#define FDC_ERR_CMD      1 // invalid GoByte or RWTS command
#define FDC_ERR_SIDE     3 // invalid side
#define FDC_ERR_SECTOR   4 // invalid sector
#define FDC_ERR_TRACK    5 // invalid track
#define FDC_ERR_NODISK   7 // invalid drive, or no clamped disk in it
#define FDC_ERR_DISABLED 8 // drive not enabled in IMsk
#define FDC_ERR_PENDING  9 // an RWTS issued with an interrupt still pending
#define FDC_ERR_FORMAT   10 // invalid format parameter or confirmation
#define FDC_ERR_PROT     20 // write-protect error
#define FDC_ERR_READ     23 // read error
#define FDC_ERR_WRITE    24 // write error
#define FDC_DRIVE_SONY   0x80 // the only drive the Sony-era firmware accepts
#define FDC_FMT_CONFIRM  0xFF // FORMAT / FORMAT TRACK need this in the confirm byte

// FDC_DISKTYPE encoding the boot loader's block->(track,sector) converter reads
// ($21028 in MacWorks PREBOOT: reads byte 10, then picks the disk's total block
// count from it).  0 = Twiggy/FileWare (1702 blocks, the original Lisa default);
// non-zero with bit0=1 = Sony 400 KB single-sided (800 blocks); bit0=0 = Sony
// 800 KB double-sided (1600 blocks).  Without this the converter defaults to the
// 1702-block Twiggy geometry and computes out-of-range (track, sector) pairs.
#define DISKTYPE_SONY_400K 0x01 // odd  -> bit0=1 -> 800 blocks
#define DISKTYPE_SONY_800K 0x02 // even -> bit0=0 -> 1600 blocks
#define FDC_HDR            500 // 12-byte sector tag/header (DSKBUFF)
#define FDC_DATA           512 // 512-byte data sector (DSKDATA)

// How a Lisa diskette is labelled in a DiskCopy 4.2 file (every archived
// Lisa .dc42 carries these): the name Lisa disks get, and the 400K format
// byte, $02 where a Mac 400K disk has $12.
#define LISA_DC42_NAME        "-not a Macintosh disk-"
#define LISA_DC42_FORMAT_400K 0x02

// Command-issue values (docs/reference/machines/lisa/lisa.md §13.1).
#define CMD_NULL     0x80 // null / handshake command
#define CMD_EXEC     0x81 // execute the RWTS command
#define CMD_SEEK     0x83 // seek
#define CMD_JSR      0x84 // JSR to a host-downloaded routine in controller RAM ($00C003)
#define CMD_CLRSTAT  0x85 // clear interrupt status
#define CMD_SETMASK  0x86 // set interrupt mask
#define CMD_CLRMASK  0x87 // clear interrupt mask
#define CMD_COLDWAIT 0x88 // wait in ROM, then restart
#define CMD_LOOP     0x89 // loop in ROM

// RWTS sub-commands (docs/reference/machines/lisa/fdc.md §4.2).
#define RWTS_READ     0x00
#define RWTS_WRITE    0x01
#define RWTS_UNCLAMP  0x02
#define RWTS_FORMAT   0x03 // whole disk
#define RWTS_VERIFY   0x04
#define RWTS_FMTTRACK 0x05 // one track
#define RWTS_VERTRACK 0x06
#define RWTS_READNOCK 0x07 // read, checksum ignored
#define RWTS_WRITENCK 0x08 // write, checksum supplied
#define RWTS_CLAMP    0x09 // a null operation on the Sony
#define RWTS_MAX      RWTS_CLAMP

// Which parameters each RWTS command validates, in the controller's test
// order (drive, side, sector, track, confirmation, write protection,
// format/verify track-and-side-zero precondition).
#define VAL_DRIVE   0x01
#define VAL_SIDE    0x02
#define VAL_SECTOR  0x04
#define VAL_TRACK   0x08
#define VAL_CONFIRM 0x20
#define VAL_WPROT   0x40
#define VAL_FMTVFY  0x80
static const uint8_t rwts_tests[RWTS_MAX + 1] = {
    [RWTS_READ] = VAL_DRIVE | VAL_SIDE | VAL_SECTOR | VAL_TRACK,
    [RWTS_WRITE] = VAL_DRIVE | VAL_SIDE | VAL_SECTOR | VAL_TRACK | VAL_WPROT,
    [RWTS_UNCLAMP] = VAL_DRIVE,
    [RWTS_FORMAT] = VAL_DRIVE | VAL_SIDE | VAL_TRACK | VAL_CONFIRM | VAL_WPROT | VAL_FMTVFY,
    [RWTS_VERIFY] = VAL_DRIVE | VAL_SIDE | VAL_TRACK | VAL_FMTVFY,
    [RWTS_FMTTRACK] = VAL_DRIVE | VAL_SIDE | VAL_TRACK | VAL_FMTVFY | VAL_WPROT,
    [RWTS_VERTRACK] = VAL_DRIVE | VAL_SIDE | VAL_TRACK,
    [RWTS_READNOCK] = VAL_DRIVE | VAL_SIDE | VAL_SECTOR | VAL_TRACK,
    [RWTS_WRITENCK] = VAL_DRIVE | VAL_SIDE | VAL_SECTOR | VAL_TRACK | VAL_WPROT,
    [RWTS_CLAMP] = 0,
};

// Drive-status / interrupt-event bits ($00C05F).  These are LATCHED events, not
// live state: the controller raises FDIR and sets the matching bit, the host's
// interrupt/drain handler reads them, and CLRSTAT ($85) clears them.  (The disk
// stays physically attached via fdc->image regardless — reads don't depend on
// these bits.)  MacWorks' startup drains events until ($C05F & $77) == 0, so a
// persistently-set "present" bit here would loop forever (docs/reference/machines/lisa/lisa.md §13.3).
#define DRVSTAT_OR1       0x08 // OR of bits 0-2 (drive 0, the upper drive)
#define DRVSTAT_DISKIN2   0x10 // drive 80 (the lower; the Lisa 2's Sony) disk-inserted
#define DRVSTAT_COMPLETE2 0x40 // drive 80 RWTS complete
#define DRVSTAT_OR2       0x80 // OR of bits 4-6 (drive-80 summary)

struct lisa_fdc {
    struct scheduler *sched;
    sched_event_t ev_complete; // its event types (scheduler handles)
    bool fdir; // current FDIR (VIA1 PB4) state
    line_t fdir_line; // FDIR out (lisa_fdc_fdir): a computed line, `fdir`, its receiver told on every set

    image_t *image; // attached floppy (NULL if none)
    int num_sides; // 1 (400 KB) or 2 (800 KB)

    uint8_t ram[FDC_RAM_BYTES];
};

// Guest PC for the floppy command/access trace (LOG level 1, category
// "floppy").  Only evaluated when the trace is enabled (the LOG macro guards
// its arguments), so this costs nothing in normal operation.  Marked unused so
// builds whose LOG macro drops its variadic arguments (the unit-test harness)
// don't warn — it is genuinely referenced wherever LOG expands its arguments.
__attribute__((unused)) static uint32_t fdc_guest_pc(void) {
    cpu_t *cpu = system_cpu();
    return cpu ? cpu_get_pc(cpu) : 0;
}

// Set FDIR (VIA1 PB4) and notify the machine.
static void fdc_set_fdir(lisa_fdc_t *fdc, bool asserted) {
    fdc->fdir = asserted;
    line_notify(&fdc->fdir_line);
}

static bool fdir_level(void *drv) {
    return ((lisa_fdc_t *)drv)->fdir;
}

// Recompute FDIR from the latched events and the interrupt mask, as the
// 6504's UpdInt does: first each nibble's OR bit is rebuilt from its event
// bits (bit 3 from bits 0-2, bit 7 from bits 4-6), then FDIR = (IST AND
// IMsk) != 0, where IMsk bit 3 gates the drive-0 nibble and bit 7 the
// drive-80 nibble (fdc.md section 3.4).  A drive whose interrupt is disabled
// keeps its events latched but does not interrupt; re-enabling it ($86)
// raises FDIR for what is still pending.  This is the only writer of FDIR.
static void fdc_update_int(lisa_fdc_t *fdc) {
    uint8_t ist = fdc->ram[FDC_DRVSTAT] & 0x77;
    if (ist & 0x07)
        ist |= DRVSTAT_OR1;
    if (ist & 0x70)
        ist |= DRVSTAT_OR2;
    fdc->ram[FDC_DRVSTAT] = ist;
    uint8_t imsk = fdc->ram[FDC_IMSK];
    uint8_t gate = (uint8_t)(((imsk & 0x08) ? 0x0F : 0) | ((imsk & 0x80) ? 0xF0 : 0));
    fdc_set_fdir(fdc, (ist & gate) != 0);
}

// Deferred RWTS completion.  Real floppy reads take milliseconds; the OS Sony
// driver (SOURCE-SONYASM) issues an interrupt-generating command and *blocks*
// (WAIT_INT) waiting for the completion interrupt.  Signalling completion
// synchronously (in the same instruction as the command-register write) raced
// that block: the IPL-1 interrupt fired before the driver had blocked, so the
// wakeup was lost and the reader process hung forever (the 4th-boot hang).  We
// therefore latch the data immediately but raise COMPLETE + FDIR on a scheduler
// event a sector-read time later.  (The boot ROM polls PB4, so it is unaffected
// by the added latency.)
#define FDC_COMPLETE_CYCLES 24000 // ~4.7 ms — a Sony 400K sector-read latency

static void fdc_complete(void *source, uint64_t data) {
    (void)data;
    lisa_fdc_t *fdc = (lisa_fdc_t *)source;
    // Every RWTS ends by setting bit 6 of the interrupt-source byte ($C05F),
    // the drive-80 completion, whatever its result (a refused or failed
    // command too); fdc_update_int adds the summary bit 7.  The OS Sony
    // driver's DISK_INT reads bit 6 as int_stat.bot_done and only unblocks
    // the waiting reader when it is set.  MacWorks drains ($C05F & $77),
    // which includes bit 6.
    fdc->ram[FDC_DRVSTAT] |= DRVSTAT_COMPLETE2;
    fdc_update_int(fdc); // raise FDIR / IPL1 now that the driver has blocked (if enabled)
}

// Report the Sony disk geometry the boot loader's block->(track,sector)
// converter reads (controller byte 10).
static void fdc_update_disktype(lisa_fdc_t *fdc) {
    fdc->ram[FDC_DISKTYPE] = fdc->image ? (fdc->num_sides == 1 ? DISKTYPE_SONY_400K : DISKTYPE_SONY_800K) : 0;
    // "disk in drive": LisaOS's ISDISKIN polls for NON-ZERO, while Xenix's boot
    // loader compares the byte against $FF ("CMPI #$FF") to decide a drive is
    // loaded — so report the full-byte present flag $FF, which satisfies both.
    fdc->ram[FDC_DISKIN] = fdc->image ? 0xFF : 0x00;
}

// Map (track, side, sector) to a byte offset in the image (Sony 5-zone layout).
static size_t fdc_block_offset(const lisa_fdc_t *fdc, int track, int side, int sector) {
    return floppy_zone_image_offset(track, side, fdc->num_sides) + (size_t)sector * 512u;
}

// Validate the RWTS command block as the controller does before it runs
// anything: the tests `tests` selects, in the controller's order.  Returns 0
// or the ERRSTAT code of the first test that fails.
static uint8_t fdc_validate(const lisa_fdc_t *fdc, uint8_t tests) {
    int side = fdc->ram[FDC_SIDE];
    int sector = fdc->ram[FDC_SECTOR];
    int track = fdc->ram[FDC_TRACK];
    if (tests & VAL_DRIVE) {
        if (fdc->ram[FDC_DRIVE] != FDC_DRIVE_SONY || !fdc->image)
            return FDC_ERR_NODISK; // the drive must be $80 and hold a clamped disk
        if (!(fdc->ram[FDC_IMSK] & IMSK_DRIVE80))
            return FDC_ERR_DISABLED;
    }
    if ((tests & VAL_SIDE) && side != 0 && !(side == 1 && fdc->num_sides == 2))
        return FDC_ERR_SIDE;
    // The sector limit is the track class's (12 down to 8 sectors); a track
    // past 79 has no class and is reported by the track test that follows.
    if ((tests & VAL_SECTOR) && track <= 79 && sector >= floppy_zone_sectors_per_track(track))
        return FDC_ERR_SECTOR;
    if ((tests & VAL_TRACK) && track > 79)
        return FDC_ERR_TRACK;
    if ((tests & VAL_CONFIRM) && fdc->ram[FDC_CONFIRM] != FDC_FMT_CONFIRM)
        return FDC_ERR_FORMAT;
    if ((tests & VAL_WPROT) && !image_is_writable(fdc->image))
        return FDC_ERR_PROT;
    if ((tests & VAL_FMTVFY) && (track != 0 || side != 0))
        return FDC_ERR_FORMAT;
    return 0;
}

// Format `track` (both sides of a double-sided disk): every sector's data and
// 12-byte tag become zeros.
static bool fdc_format_track(lisa_fdc_t *fdc, int track) {
    static uint8_t zeros[512]; // never written: disk_write_data takes a non-const buffer
    int spt = floppy_zone_sectors_per_track(track);
    for (int side = 0; side < fdc->num_sides; side++)
        for (int sector = 0; sector < spt; sector++) {
            size_t offset = fdc_block_offset(fdc, track, side, sector);
            if (disk_write_data(fdc->image, offset, zeros, 512) != 512)
                return false;
            disk_write_tag(fdc->image, offset / 512, zeros, 12);
        }
    return true;
}

// Execute the RWTS command currently in the command block.  Its completion
// (bit 6 and FDIR) follows on the scheduler event whatever the result.
static void fdc_execute_rwts(lisa_fdc_t *fdc) {
    uint8_t rwts = fdc->ram[FDC_RWTS];
    int side = fdc->ram[FDC_SIDE] & 1;
    int sector = fdc->ram[FDC_SECTOR];
    int track = fdc->ram[FDC_TRACK];
    // An RWTS issued while an interrupt is still pending is refused.
    if (fdc->fdir) {
        fdc->ram[FDC_STATUS] = FDC_ERR_PENDING;
        return;
    }
    if (rwts > RWTS_MAX) {
        fdc->ram[FDC_STATUS] = FDC_ERR_CMD;
        return;
    }
    uint8_t err = fdc_validate(fdc, rwts_tests[rwts]);
    if (err) {
        // An empty drive reports FDC_ERR_NODISK, which the boot ROM maps to
        // its "insert a diskette" prompt.
        fdc->ram[FDC_STATUS] = err;
        LOG(err == FDC_ERR_NODISK ? 3 : 1, "fdc rwts=%02x drv=%02x trk=%d sec=%d side=%d refused: error %u", rwts,
            fdc->ram[FDC_DRIVE], track, sector, fdc->ram[FDC_SIDE], err);
        return;
    }

    size_t offset = fdc_block_offset(fdc, track, side, sector);
    switch (rwts) {
    case RWTS_READ:
    case RWTS_READNOCK: {
        // Serve the sector's DiskCopy tag as the 12-byte header the boot ROM
        // validates (FILEID at offset 4 must be $AAAA for the boot block).
        memset(&fdc->ram[FDC_HDR], 0, 12);
        disk_read_tag(fdc->image, (size_t)offset / 512, &fdc->ram[FDC_HDR], 12);
        size_t got = disk_read_data(fdc->image, offset, &fdc->ram[FDC_DATA], 512);
        fdc->ram[FDC_STATUS] = (got == 512) ? 0x00 : FDC_ERR_READ;
        LOG(3, "fdc read trk=%d side=%d sec=%d off=%zu -> status=%02x", track, side, sector, offset,
            fdc->ram[FDC_STATUS]);
        break;
    }
    case RWTS_WRITE:
    case RWTS_WRITENCK: {
        size_t put = disk_write_data(fdc->image, offset, &fdc->ram[FDC_DATA], 512);
        // The Sony controller writes the data sector AND its tag (pagelabel)
        // together; persist the 12-byte tag the OS staged in DSKBUFF so later
        // reads see the FS's updated pagelabels.
        disk_write_tag(fdc->image, (size_t)offset / 512, &fdc->ram[FDC_HDR], 12);
        fdc->ram[FDC_STATUS] = (put == 512) ? 0x00 : FDC_ERR_WRITE;
        break;
    }
    case RWTS_UNCLAMP:
        // Unclamp releases/ejects the disk (the Lisa drive is software-eject).
        // The drive goes empty until the host inserts new media; that is how the
        // Mac ROM's "no system, blink ?-disk" loop drains a non-system disk so a
        // system disk can be inserted in its place.
        lisa_fdc_eject(fdc);
        LOG(2, "fdc unclamp -> eject (drive now empty)");
        break;
    case RWTS_FORMAT:
    case RWTS_FMTTRACK: {
        // FORMAT runs over the whole disk, FORMAT TRACK over the one track
        // (validation holds both to track 0, side 0); the medium loses its
        // old data and tags.
        int last = rwts == RWTS_FORMAT ? 79 : track;
        bool ok = true;
        for (int t = track; ok && t <= last; t++)
            ok = fdc_format_track(fdc, t);
        fdc->ram[FDC_STATUS] = ok ? 0x00 : FDC_ERR_WRITE;
        LOG(2, "fdc format trk=%d..%d -> status=%02x", track, last, fdc->ram[FDC_STATUS]);
        break;
    }
    default:
        // VERIFY / VERIFY TRACK read without transferring (an image always
        // verifies); CLAMP is a null operation on the Sony.
        LOG(3, "fdc rwts=%02x (verify/clamp) trk=%d", rwts, track);
        break;
    }
}

// Service a command-issue register write (byte 0).
static void fdc_command(lisa_fdc_t *fdc, uint8_t cmd) {
    // The 6504A reports a fresh completion code (DISKERR, byte 8) for each
    // command it runs.  Only a media-access command (EXEC/RWTS) can fail with a
    // disk error; every control command — CLRSTAT, ENBLDRV, SEEK, COLDWAIT, … —
    // completes with status OK.  Start each command at OK so a prior read's error
    // never leaks forward: the boot ROM probes an empty drive with EXEC (leaving
    // $07 "no disk"), then the OS Sony driver runs INITDISK (CLRSTAT+ENBLDRV) and
    // reads DISKERR to confirm the drive came up.  Without this reset it saw the
    // stale $07, concluded init failed, and looped INITDISK / raised the spurious
    // "disk not in standard format" alert even though it never read any media.
    fdc->ram[FDC_STATUS] = 0;
    switch (cmd) {
    case CMD_EXEC:
        fdc_execute_rwts(fdc); // latch the sector data into the buffer now
        fdc->ram[FDC_CMDREG] = 0; // command taken
        // Signal COMPLETE + FDIR on a scheduler event, not synchronously, so
        // the OS driver's WAIT_INT block is in place before the interrupt fires.
        remove_event(fdc->sched, fdc->ev_complete); // coalesce any prior pending
        scheduler_new_cpu_event(fdc->sched, fdc->ev_complete, 0, FDC_COMPLETE_CYCLES, 0);
        break;
    case CMD_SEEK:
        // A non-interrupting command: it moves the head and touches neither
        // the interrupt status nor FDIR.
        fdc->ram[FDC_CMDREG] = 0;
        break;
    case CMD_JSR:
        // $84: the coprocessor JSRs to a routine the host downloaded into the
        // shared RAM at $00C003.  We can't run 6504A code, so we emulate its
        // observable effect: MacWorks uses byte 6 as a busy flag (sets it $FF,
        // issues $84, polls it to 0) and reads the status byte afterwards.
        fdc->ram[6] = 0; // clear the busy/completion flag the host polls
        fdc->ram[FDC_STATUS] = 0; // report OK
        fdc->ram[FDC_CMDREG] = 0;
        LOG(3, "fdc $84 JSR-to-controller-RAM (acknowledged)");
        break;
    case CMD_CLRSTAT:
        // Clear the events whose bits are set in the mask byte (LOS clears
        // exactly what it read; the boot ROM clears with $FF), then recompute
        // FDIR: an event that latched after the host's read stays pending.
        fdc->ram[FDC_DRVSTAT] &= (uint8_t)~fdc->ram[FDC_RWTS];
        fdc->ram[FDC_CMDREG] = 0;
        fdc_update_int(fdc);
        break;
    case CMD_SETMASK: // enable drive interrupts: IMsk |= mask
        fdc->ram[FDC_IMSK] |= fdc->ram[FDC_RWTS];
        fdc->ram[FDC_CMDREG] = 0;
        fdc_update_int(fdc);
        break;
    case CMD_CLRMASK: // disable drive interrupts: IMsk &= ~mask.  The OS's
        // SONYINT does this (mask $88) for an interrupt that arrives before the
        // Sony driver is configured -- e.g. a diskette present at power-on --
        // and returns; if FDIR stayed up the handler would run forever.
        fdc->ram[FDC_IMSK] &= (uint8_t)~fdc->ram[FDC_RWTS];
        fdc->ram[FDC_CMDREG] = 0;
        fdc_update_int(fdc);
        break;
    case CMD_LOOP:
        fdc->ram[FDC_CMDREG] = 0; // accepted, no interrupt
        break;
    case CMD_COLDWAIT:
        // Park, wait for the restart handshake, then restart: the restart
        // clears the controller's variables, the interrupt status and mask
        // among them.  No interrupt is raised.
        fdc->ram[FDC_CMDREG] = 0;
        fdc->ram[FDC_DRVSTAT] = 0;
        fdc->ram[FDC_IMSK] = 0;
        fdc_update_int(fdc);
        break;
    case CMD_NULL:
        fdc->ram[FDC_CMDREG] = 0; // the null/handshake command: taken, OK
        break;
    default:
        fdc->ram[FDC_STATUS] = FDC_ERR_CMD; // $82 or past $89: not a command
        fdc->ram[FDC_CMDREG] = 0;
        break;
    }
    // Floppy command trace (enable: `log.set class=lisa_fdc level=3`).  One line per
    // command issued, with the resulting status, whether media is present, and
    // the guest PC — so a ROM-vs-OS floppy access can be told apart on a real
    // boot.  $81=EXEC(RWTS) $83=SEEK $84=JSR $85=CLRSTAT $86=ENBLDRV $87=DISDRV
    // $88=WAIT-IN-ROM $89=LOOP.
    LOG(3, "fdc cmd=$%02x rwts=$%02x trk=%d sec=%d drv=$%02x img=%d status=$%02x pc=$%06x", cmd, fdc->ram[FDC_RWTS],
        fdc->ram[FDC_TRACK], fdc->ram[FDC_SECTOR], fdc->ram[FDC_DRIVE], fdc->image != NULL, fdc->ram[FDC_STATUS],
        fdc_guest_pc());
}

// === Shared-RAM access ======================================================

// The 6504's 1 KB buffer RAM is shared with the 68000 on the ODD bus bytes of
// $00FCC000-$00FCC7FF (even bytes float — the 6504 is an 8-bit part on the odd
// half of the 16-bit bus).  The iface is mapped from base $00FCC000, so the
// offset parity equals the physical parity: an ODD offset is a RAM byte
// (off>>1); an EVEN offset floats.  Multi-byte (word/long) accesses compose
// big-endian from the constituent bytes — the LisaOS Sony driver pokes the
// command block one odd byte at a time, but Xenix's boot loader reads/writes
// the block with word/long ops at the even base (MOVE.L $00FCC000 to issue a
// command and poll byte 0), so the controller must honour both.
static uint8_t fdc_read_byte(lisa_fdc_t *fdc, uint32_t off) {
    if (off & 1) {
        uint32_t idx = off >> 1;
        uint8_t v = idx < FDC_RAM_BYTES ? fdc->ram[idx] : 0xFF;
        // Trace the disk-presence reads (enable: `log.set class=lisa_fdc level=4`): the OS
        // Sony driver polls DISKIN ($41) for "media present" and reads DRVSTAT
        // ($5F) as the interrupt source.  Seeing whether/when these are read,
        // and their value, tells us how the OS decides a disk is in the drive.
        if (idx == FDC_DISKIN || idx == FDC_DRVSTAT)
            LOG(4, "fdc read %s val=$%02x img=%d pc=$%06x", idx == FDC_DISKIN ? "DISKIN" : "DRVSTAT", v,
                fdc->image != NULL, fdc_guest_pc());
        return v;
    }
    return 0xFF; // even byte: no shared RAM on this half of the bus
}

uint8_t lisa_fdc_read8(lisa_fdc_t *fdc, uint32_t offset) {
    return fdc_read_byte(fdc, offset);
}
uint16_t lisa_fdc_read16(lisa_fdc_t *fdc, uint32_t offset) {
    return (uint16_t)((fdc_read_byte(fdc, offset) << 8) | fdc_read_byte(fdc, offset + 1));
}
uint32_t lisa_fdc_read32(lisa_fdc_t *fdc, uint32_t offset) {
    uint32_t v = 0;
    for (unsigned i = 0; i < 4; i++)
        v = (v << 8) | fdc_read_byte(fdc, offset + i);
    return v;
}

// Apply a `size`-byte big-endian write to the shared RAM (odd bytes only), then
// issue a command if byte 0 (the command-issue register, $00FCC001) was set
// non-zero.  The command is issued only AFTER the whole block is in place, so a
// single long write carrying both the command and its parameters services the
// parameters first.
static void fdc_write_bytes(lisa_fdc_t *fdc, uint32_t off, uint32_t value, unsigned size) {
    bool cmd_written = false;
    uint8_t cmd_val = 0;
    for (unsigned i = 0; i < size; i++) {
        uint32_t a = off + i;
        uint8_t b = (uint8_t)(value >> (8 * (size - 1 - i)));
        if (!(a & 1))
            continue; // even byte: 6504 RAM is on the odd bus bytes only
        uint32_t idx = a >> 1;
        if (idx >= FDC_RAM_BYTES)
            continue;
        fdc->ram[idx] = b;
        if (idx == FDC_CMDREG) {
            cmd_written = true;
            cmd_val = b;
        }
    }
    // The 6504's idle loop takes a GoByte only when its bit 7 is set; any
    // other value is not a command and stays in place.
    if (cmd_written && (cmd_val & 0x80))
        fdc_command(fdc, cmd_val);
}

void lisa_fdc_write8(lisa_fdc_t *fdc, uint32_t offset, uint8_t value) {
    fdc_write_bytes(fdc, offset, value, 1);
}
void lisa_fdc_write16(lisa_fdc_t *fdc, uint32_t offset, uint16_t value) {
    fdc_write_bytes(fdc, offset, value, 2);
}
void lisa_fdc_write32(lisa_fdc_t *fdc, uint32_t offset, uint32_t value) {
    fdc_write_bytes(fdc, offset, value, 4);
}

// === Media ==================================================================

// Put `image` in the drive (or empty it) without the insertion event: set the
// geometry and the disk-in bytes.  Shared by a user insertion and a
// checkpoint restore, where the disk was already in the drive.  A diskette
// ejected with writes and inserted again comes back with them as every
// drive's does: the eject records it in the machine's ejected list and the
// open of the same file continues its delta (media_ejected.h) -- which is
// what the OS overmount protocol needs (it stamps the boot diskette as it
// unmounts it and checks the stamp when it goes back in, LisaOS
// SOURCE-FSINIT2 rbd / boot_remount).
static void fdc_attach(lisa_fdc_t *fdc, image_t *image) {
    fdc->image = image;
    // A Lisa diskette exported as DiskCopy 4.2 is labelled the way Lisa
    // disks are (a DiskCopy source keeps its own label).
    image_set_diskcopy_identity(image, LISA_DC42_NAME, disk_size(image) <= 400 * 1024 ? LISA_DC42_FORMAT_400K : 0);
    fdc->num_sides = (image && disk_size(image) > 500000) ? 2 : 1; // 400 KB = 1 side
    fdc_update_disktype(fdc);
}

void lisa_fdc_insert(lisa_fdc_t *fdc, image_t *image) {
    fdc_attach(fdc, image);
    if (image) {
        // Disk insertion raises FDIR (IPL 1) so the OS Sony driver's DISK_INT runs,
        // reads $C05F, sees the disk-inserted event, and sets disk_present:=gooddisk
        // (LisaOS SOURCE-SONY DISK_INT; see docs/notes/2026-06-23-lisa-disk-insertion-los.md §2.2).
        // The Lisa 2's Sony is drive 80: its disk-in event is DISKIN2 (bit 4)
        // plus the drive-80 summary (bit 7) = $90 (the $C05F per-drive nibble
        // layout — docs/notes/2026-06-23-lisa-disk-insertion-los.md §1.1).  The
        // controller latches it only while the drive is enabled (IMsk bit 7);
        // a disabled drive just reports the disk clamped (FDC_DISKIN), which
        // is how the OS finds a diskette present at power-on.
        if (fdc->ram[FDC_IMSK] & IMSK_DRIVE80) {
            fdc->ram[FDC_DRVSTAT] |= DRVSTAT_DISKIN2;
            fdc_update_int(fdc);
        }
    }
}
void lisa_fdc_eject(lisa_fdc_t *fdc) {
    image_t *disk = fdc->image;
    fdc->image = NULL;
    // Closed now, as every drive's ejected disk is; one with writes is listed
    // as ejected, so inserting the same file again continues where it left
    // off (the boot diskette's overmount stamp survives).
    ejected_release(system_running(), disk);
    fdc_update_disktype(fdc);
    fdc->ram[FDC_DRVSTAT] = 0; // no media → no pending drive events
    fdc_update_int(fdc);
}
bool lisa_fdc_disk_present(const lisa_fdc_t *fdc) {
    return fdc && fdc->image != NULL;
}

image_t *lisa_fdc_image(const lisa_fdc_t *fdc) {
    return fdc ? fdc->image : NULL;
}

// === Parameter memory (battery-backed NVRAM) ================================
//
// The Lisa's parameter memory (boot volume + device-configuration table + UI
// settings, 64 bytes = 32 words) lives at $FCC181 in the controller's shared
// RAM and is battery/standby-backed on real hardware (docs/reference/machines/lisa/lisa.md §13.4).  Our
// fdc->ram is volatile, so the OS's installed configuration (e.g. a ProFile
// added to the device table at clean shutdown) is lost across launches.  These
// save/load the 64-byte PM region to a host file, modelling the battery backup
// so an installed system can be booted from a persisted image.
#define FDC_PM_IDX 192 // $FCC181 → ram index (offset $180 >> 1)
#define FDC_PM_LEN 64 // 32 words

bool lisa_fdc_pram_save(const lisa_fdc_t *fdc, const char *path) {
    if (!fdc || !path || !*path)
        return false;
    FILE *f = fopen(path, "wb");
    if (!f)
        return false;
    size_t put = fwrite(&fdc->ram[FDC_PM_IDX], 1, FDC_PM_LEN, f);
    fclose(f);
    return put == FDC_PM_LEN;
}

// === Parameter memory (PRAM) ===============================================
//
// The Lisa's 64 bytes of battery-backed parameter memory live inside this
// controller's RAM at FDC_PM_IDX.  Layout and checksum are documented in
// docs/reference/machines/lisa/pram.md, reverse-engineered from LisaOS and
// boot-ROM source and verified byte-for-byte against two captured images.
//
// This store is synthesised HERE, in code, by the device model that owns it:
// the initialiser writes the signature, the partition headers, the checksums
// and the defaults, so a cold build is a factory-fresh chip.  Until 2026-09-21
// it was synthesised by tests/integration/suite-lisa/seed_pram.py -- 90 lines
// of Python OUTSIDE the emulator that reimplemented the ROM's own checksum --
// and delivered through a path-taking pram_load, which made it the only
// file-backed non-volatile store in the tree.

// VFYCHKSM / prom_cksum ($FE00BC), pram.md §5: a 16-bit add-then-
// rotate-left-1 sum over all 32 big-endian words.  PRAM is valid iff the sum
// over the whole 64 bytes comes out zero, so the stored word (word 31) is the
// two's-complement negate of the sum over words 0..30.
//
// Note ROL is a plain rotate (bit15 -> bit0), NOT rotate-through-carry.
static uint16_t lisa_pram_checksum(const uint8_t *pm) {
    uint16_t acc = 0;
    for (int w = 0; w < 31; w++) {
        acc = (uint16_t)(acc + (uint16_t)((pm[w * 2] << 8) | pm[w * 2 + 1]));
        acc = (uint16_t)((acc << 1) | (acc >> 15));
    }
    return (uint16_t)(-acc);
}

// Pack one DevConfig entry (pram.md §3), returning its length.
//
//   byte 0: slot<<4 | chan<<1 | IDsize
//   byte 1: dev<<3  | nExtWords<<1 | idHi
//   byte 2 [+3]: the driver id, 9-bit or 17-bit
//   then nExtWords big-endian extension words
//
// Slot codes are the internal cd_* constants directly (cd_scc = 9,
// cd_paraport = 10); emptychan = 7, emptydev = 31.  The driver id is matched
// against the installed system's SYSTEM.CDD by FIND_PM_IDS -- it is not
// hard-coded in the OS, which is why these values are LOS-3.1-specific.
static int lisa_pram_pack_dev(uint8_t *out, uint8_t slot, uint8_t chan, uint8_t dev, uint32_t driver_id,
                              const uint16_t *ext, int n_ext) {
    int idsize = (driver_id > 0x1FF) ? 1 : 0;
    int id_hi = (int)((driver_id >> (idsize ? 16 : 8)) & 1u);
    int n = 0;
    out[n++] = (uint8_t)((slot << 4) | (chan << 1) | idsize);
    out[n++] = (uint8_t)((dev << 3) | (n_ext << 1) | id_hi);
    if (idsize) {
        out[n++] = (uint8_t)((driver_id >> 8) & 0xFF);
        out[n++] = (uint8_t)(driver_id & 0xFF);
    } else {
        out[n++] = (uint8_t)(driver_id & 0xFF);
    }
    for (int i = 0; i < n_ext; i++) {
        out[n++] = (uint8_t)((ext[i] >> 8) & 0xFF);
        out[n++] = (uint8_t)(ext[i] & 0xFF);
    }
    return n;
}

// Write a factory-fresh parameter memory: the defaults a new machine ships
// with, a valid checksum, and an EMPTY device-configuration table.
//
// Empty is deliberate and is the faithful part.  A machine straight off the
// line has no configured devices; the OS's INIT_CONFIG then restores the
// device table from the boot volume's own on-disk MDDF snapshot, which is what
// real hardware does.  Seeding a populated table is emulating a machine that
// has already had an OS installed -- and seed_pram.py's own docstring records
// the cost of doing that: it can MASK a broken disk image, which is precisely
// why the script grew a --coldboot mode to turn the seeding back off.
void lisa_fdc_pram_init(lisa_fdc_t *fdc, uint8_t boot_vol, bool valid, bool installed) {
    if (!fdc)
        return;
    uint8_t *pm = &fdc->ram[FDC_PM_IDX];
    memset(pm, 0, FDC_PM_LEN);

    pm[0] = 0x00;
    pm[1] = 0x04; // Version = cd_pm_version (4)
    pm[2] = 0x9F;
    pm[3] = 0x80; // TimeStamp -- any value; the on-disk snapshot must match it
    pm[4] = (uint8_t)((boot_vol & 0x0F) << 4); // BootVol, NormCont = 0
    pm[5] = (15 << 4) | 1; // DimCont = 15, BeepVol = 1
    pm[6] = 0xC3; // MouseOn | ExtendMem, DoubleClick = 3
    pm[7] = 0x34; // FadeDelay = 3, BeginRepeat = 4
    pm[8] = 0x10; // SubRepeat = 1
    pm[9] = 0x00; // CDcount = 0 -- no configured devices on a fresh machine
    for (int i = 10; i < 60; i++)
        pm[i] = 0xFF; // $FF filler doubles as the end-of-list sentinel

    // `installed` reproduces the device-configuration table the LOS 3.1
    // installer leaves at a clean shutdown, with the ProFile (cd_paraport)
    // as the boot device.  It is NOT factory-fresh -- a new machine has no
    // configured devices -- but it is needed by one case the empty table
    // cannot serve: a volume that has been installed onto but has not yet
    // shut down cleanly, so its on-disk MDDF snapshot is not usable and the
    // OS has nothing to restore from.  Without it that boot stops at
    // error 10738, which is the ProFile-not-found failure.
    //
    // The driver ids come from that system's SYSTEM.CDD and are matched by
    // FIND_PM_IDS, so they are specific to LOS 3.1 rather than to the
    // hardware.  Packing follows pram.md §3.
    if (installed) {
        static const uint16_t scc_ext[1] = {0xC020};
        int n = 0;
        n += lisa_pram_pack_dev(&pm[10 + n], 9, 1, 31, 32, NULL, 0); // SCC channel
        n += lisa_pram_pack_dev(&pm[10 + n], 1, 7, 31, 34, NULL, 0); // slot device
        n += lisa_pram_pack_dev(&pm[10 + n], 1, 0, 31, 35, NULL, 0); // slot device
        n += lisa_pram_pack_dev(&pm[10 + n], 9, 0, 31, 32, scc_ext, 1); // SCC + ext word
        n += lisa_pram_pack_dev(&pm[10 + n], 10, 7, 31, 35, NULL, 0); // cd_paraport: the ProFile
        pm[9] = 5; // CDcount
    }
    pm[60] = 0x00;
    pm[61] = 0x4C; // MemLoss

    uint16_t sum = lisa_pram_checksum(pm);
    // `valid` false stores the bitwise complement instead, which is guaranteed
    // not to verify.  That is not a corruption hack -- it is the honest model
    // of a machine whose battery has just been replaced: PRAM has never been
    // written, VERIFY_CKSUM fails, pm_good comes out false, and the OS's
    // INIT_CONFIG rebuilds the device configuration from the boot volume's own
    // MDDF snapshot.  For the Lisa that cold start is the one that WORKS,
    // because a valid-but-empty table is a table the OS will believe.
    //
    // It is also the more honest test posture: a boot that depends on the disk
    // image carrying a good clean-shutdown snapshot fails loudly on a bad
    // image, where a pre-seeded hardware entry would have masked it.
    if (!valid)
        sum = (uint16_t)(sum ^ 0xFFFF);
    pm[62] = (uint8_t)(sum >> 8);
    pm[63] = (uint8_t)(sum & 0xFF);
}

bool lisa_fdc_pram_load(lisa_fdc_t *fdc, const char *path) {
    if (!fdc || !path || !*path)
        return false;
    FILE *f = fopen(path, "rb");
    if (!f)
        return false;
    size_t got = fread(&fdc->ram[FDC_PM_IDX], 1, FDC_PM_LEN, f);
    fclose(f);
    return got == FDC_PM_LEN;
}

// === Lifecycle =============================================================

lisa_fdc_t *lisa_fdc_init(struct scheduler *scheduler) {
    lisa_fdc_t *fdc = (lisa_fdc_t *)calloc(1, sizeof(*fdc));
    if (!fdc)
        return NULL;
    fdc->sched = scheduler;
    if (scheduler)
        fdc->ev_complete = scheduler_new_event_type(scheduler, fdc, "complete", &fdc_complete);
    fdc->fdir_line = (line_t){.compute = fdir_level, .drv = fdc}; // unconnected until the board connects it
    fdc->num_sides = 1;
    // Power-up parameter-memory default.  The COPS clock/PM region is battery-backed
    // on real hardware; with no persisted PRAM the boot ROM still needs a boot-device
    // selection.  A factory-fresh parameter memory with BootVol = 1 (built-in
    // Sony floppy, pram.md §4) and a COMPUTED checksum, so the ROM
    // auto-boots the floppy.  This used to be three hand-poked bytes with a
    // precomputed checksum word, which only stayed correct because nothing
    // else in the region was ever set.
    lisa_fdc_pram_init(fdc, 1, true, false); // BootVol = 1 (Sony floppy), valid, factory-fresh
    // The controller's restart clears its variables, so both drives'
    // interrupts start disabled (IMsk 0); the boot ROM and the OS driver
    // enable the drive ($86) before use.  The Sony is fitted.
    fdc->ram[FDC_IMSK] = 0;
    fdc->ram[FDC_DRVCONN] = 0xFF;
    return fdc;
}

line_t *lisa_fdc_fdir(lisa_fdc_t *fdc) {
    return &fdc->fdir_line;
}

// A restore's diskette (the drive's image node hands it over before the
// blocks load): held, and reattached once the FDC's block is read.
void lisa_fdc_hold(lisa_fdc_t *fdc, image_t *disk) {
    if (fdc)
        fdc->image = disk;
}

// Load a saved FDC over one as built: exactly what lisa_fdc_checkpoint
// wrote, in the same order.  The diskette that was in the drive is the one
// the restore handed it (lisa_fdc_hold), reattached once the rest of the
// state is read.
void lisa_fdc_load(lisa_fdc_t *fdc, checkpoint_t *cp) {
    image_t *disk = fdc->image;
    int32_t sides = 1;
    system_read_checkpoint_data(cp, &sides, sizeof(sides));
    fdc->num_sides = (int)sides;
    system_read_checkpoint_data(cp, fdc->ram, FDC_RAM_BYTES);
    // FDIR as the controller drove it, restored without calling the board
    uint8_t fdir = 0;
    system_read_checkpoint_data(cp, &fdir, sizeof fdir);
    fdc->fdir = fdir != 0;
    // Reattach, not insert: the disk was already in the drive, and the
    // restored RAM holds the true event, mask and disk-type state, so nothing
    // is latched or rewritten here (#325).
    fdc->image = disk;
    if (disk) // the export's label, a property of the image (fdc_attach)
        image_set_diskcopy_identity(disk, LISA_DC42_NAME, disk_size(disk) <= 400 * 1024 ? LISA_DC42_FORMAT_400K : 0);
}

// Set the disk-controller ROM id byte at $FCC031 (= ram[24]).  The boot ROM's
// SETTYPE reads it to detect the machine: bit7 clear ⇒ Lisa 1 (twin Twiggy
// drives), bit7 set ⇒ Lisa 2 with bit6 (FASTMR)=fast timers / bit5 (SLOTMR)=
// slow timers.  A calloc-zeroed byte mis-identifies us as a Lisa 1 (two-floppy
// STARTUP menu); the machine sets the value matching the board it models.
void lisa_fdc_set_diskrom(lisa_fdc_t *fdc, uint8_t id) {
    if (fdc)
        fdc->ram[24] = id;
}

void lisa_fdc_delete(lisa_fdc_t *fdc) {
    if (!fdc)
        return;
    scheduler_forget_source(fdc->sched, fdc);
    free(fdc);
}

// The FDC's block (lisa_fdc_load reads it).  The diskette is not in it: it
// is the drive's image node's block, and the description's.
void lisa_fdc_checkpoint(lisa_fdc_t *fdc, checkpoint_t *cp) {
    int32_t sides = fdc ? (int32_t)fdc->num_sides : 1;
    system_write_checkpoint_data(cp, &sides, sizeof(sides));
    // Controller RAM carries the battery-backed parameter memory (PRAM: boot
    // device selection at byte 196, checksum at 254-255), which is guest-written
    // and is NOT re-derived by the next command sequence the way the command
    // scratch is.  Saving the whole region is what makes a restored Lisa boot
    // the same volume the saved one was booting.
    uint8_t empty[FDC_RAM_BYTES];
    memset(empty, 0, sizeof(empty));
    system_write_checkpoint_data(cp, fdc ? fdc->ram : empty, FDC_RAM_BYTES);
    uint8_t fdir = fdc && fdc->fdir ? 1u : 0u;
    system_write_checkpoint_data(cp, &fdir, sizeof fdir);
}
