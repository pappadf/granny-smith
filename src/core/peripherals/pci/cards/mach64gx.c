// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// mach64gx.c
// The Apple Accelerated PCI Graphics Card — ATI 88800GX ("mach64 GX"),
// Apple codename *Spinnaker*, PCI $1002:$4758, Open Firmware node
// `ATY,mach64`.  The display card the Power Macintosh 9500 shipped with,
// and the first pluggable card kind on the generic PCI core.
//
// This card is driven by its OWN firmware.  Its expansion ROM carries an
// IEEE 1275 FCode program that Open Firmware executes at probe time to
// build the card's device-tree node, plus a PowerPC ndrv published as
// `driver,AAPL,MacOS,PowerPC` that Mac OS loads to drive it.  The
// emulator interprets none of it: it answers registers, and the guest's
// own firmware does the rest.  That is what makes the device tree
// trustworthy — what it says about the card is what the card said about
// itself.
//
// Software shape:
//
//   * ONE BAR: BAR0, 16 MB, non-prefetchable memory, plus the
//     expansion-ROM BAR at config $30.  No I/O BAR — the card's own `reg`
//     property declares exactly config space and BAR0, and Apple's dump of
//     a real card in a real 9500 agrees.
//   * ...but PCI I/O space is load-bearing anyway.  The register file has
//     two faces: a sparse I/O map at ((sel << 10) | base) with base
//     $2EC/$1CC/$1C8, and a 1 KB memory alias at aperture + $7FFC00.
//     CONFIG_CNTL — the register that ENABLES the memory aperture — is the
//     one mach64 register with NO memory alias, so the card is unreachable
//     through memory until it has been reached through I/O.  It decodes
//     I/O at a STRAPPED address, not through a BAR
//     (pci_device_add_fixed_region).
//   * The RAMDAC is a discrete IBM RGB514, reached through DAC_REGS' four
//     byte cells crossed with DAC_CNTL's DAC_EXT_SEL supplying RS[2].
//   * Monitor sense is Apple's three-line + extended probe through
//     DAC_CNTL bits 29:24 — present on GX-2 and later silicon only, which
//     is why CONFIG_CHIP_ID must report revision 2.
//
// ENDIANNESS.  mach64 registers are little-endian.  This card is NOT a TNT
// device — it fits any PCI machine — so it must not reach for a family
// macro like TNT_LE32.  It applies its own swap at its own edge, here, and
// nowhere else.
//
// Register truth: ATI, *mach64 Register Reference Guide* (RRG-S00700-05,
// 1994), chapters 1-3 and the chapter 2 cross-reference; ATI, *mach64
// Accelerator Programmer's Guide* (PRG888GX0-01, 1994); IBM, *RGB514
// datasheet* §9-§10; Apple, "Power Macintosh 9500 Computer" Developer
// Note (1995) tables 2-1..2-3; Apple Technote 1062 (1996), which dumps
// this card's node from a real 9500 under Open Firmware; and the card's
// OWN ROM, detokenized with scripts/fcode/detok.py.  Nothing here is
// derived from another emulator, and the GPL/BSD driver corpus was used
// for orientation only — notably NOT for monitor sense, where the Linux
// driver reads Apple's sense lines through GP_IO, a register that does not
// exist on the 88800GX at all.

#include "card.h"
#include "card_registry.h"
#include "card_view.h"
#include "checkpoint.h"
#include "config_space.h"
#include "display.h"
#include "display_ramdac.h"
#include "log.h"
#include "memory.h"
#include "monitor_catalog.h"
#include "object.h"
#include "pci.h"
#include "prom.h"
#include "regfile.h"
#include "scheduler.h"
#include "system.h"
#include "system_internal.h"
#include "value.h"

#include "mach64_priv.h"
#include "ragepro.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

LOG_SHARED(mach64, .role = "display", .classes = {"mach64_gx", "ati_rage_pro"});

// The card's little-endian register domain.  The ONE sanctioned swap point
// in this file; see the endianness note above.
#define MACH64_LE32(x) __builtin_bswap32((uint32_t)(x))

// ============================================================
// Monitors
// ============================================================
//
// Apple's three-line + extended sense, as the 9500 developer note (tables
// 2-1 and 2-3) publishes it.  The primary code is the 3-bit code read with
// all three pins tri-stated (the row's sense_code); the extended code is the
// three 2-bit readbacks obtained by driving one pin low and reading the
// other two (the row's ext_sense, card_monitor_ext_sense).
//
// A monitor with no tie resistors does not need an extended code at all: its
// extended readbacks fall out of the primary strap, because the two pins
// still being read simply report their own strapped levels.  Deriving them
// that way for the 14" AppleColor (primary 6, pins 1,1,0) yields $2B —
// which is exactly the extended walk the repository already records for
// that same monitor on Control's completely unrelated sense circuit
// (control.c).  Two independent circuits agreeing on one monitor is a good
// sign the engine below is right.
//
// The multiple-scan entries are Apple's MSB1/2/3 extended codes.  A code
// outside Apple's list reads as an unknown display, which the Rage Pro
// driver under Mac OS X answers with 640x480 alone.  Enumeration itself
// does not depend on it: the card's FCode gives up only when
// primary == 7 AND extended == $3F together, i.e. when all three pins float
// high in every configuration, which is what "no cable attached" looks
// like -- the "none" monitor.

// The depths Apple documents per raster at 2 MB (9500 developer note table
// 2-1).  These reach the configuration dialog through catalog.profile.
static const int depths_8_16_24[] = {8, 16, 24, 0};
static const int depths_8_16[] = {8, 16, 0};

// The monitors the card drives (the GX in a socket, and the Rage Pro on the
// beige G3's logic board), by catalogue id.  The first is the default: the
// 14" AppleColor (catalogue 13in_rgb), whose primary code of 6 can never trip
// the FCode's "No monitor" bail.
const struct nubus_monitor mach64_monitors[] = {
    // 14" AppleColor / 12" monochrome — no tie resistors; extended = $2B.
    {.id = "13in_rgb", .monitor = "13in_rgb", .width = 640, .height = 480, .depths = depths_8_16_24, .sense_code = 6},
    // The multiple-scan displays answer the extended probe with Apple's
    // MSB1/2/3 codes $03/$0B/$23 (Displays.h kESCSixMSB1..3), assembled
    // "BC AC AB": drive A (pin 2) and read B,C into bits 5:4, and so on.
    // Driving C reads back A,B = 1,1 -- the primary strap, as it must.
    {.id = "multiscan_15",
     .monitor = "multiscan_15",
     .width = 832,
     .height = 624,
     .depths = depths_8_16_24,
     .sense_code = 6,
     .ext_sense = 0x03},
    {.id = "multiscan_17",
     .monitor = "multiscan_17",
     .width = 1024,
     .height = 768,
     .depths = depths_8_16,
     .sense_code = 6,
     .ext_sense = 0x0B},
    {.id = "multiscan_20",
     .monitor = "multiscan_20",
     .width = 1152,
     .height = 870,
     .depths = depths_8_16,
     .sense_code = 6,
     .ext_sense = 0x23},
    // 21" colour — a primary-only code, like the 14".
    {.id = "21in_rgb", .monitor = "21in_rgb", .width = 1152, .height = 870, .depths = depths_8_16, .sense_code = 0},
    {.id = NULL},
};

// ============================================================
// The register file — two faces, one file
// ============================================================

// I/O select -> dword offset (RRG ch. 2).  -1 = the select decodes nothing.
// $1A is CONFIG_CNTL, which has no memory alias and lives in its own slot;
// $1F is a documented second select for CRTC_H_TOTAL_DISP.
static const int16_t io_select_to_dword[0x40] = {
    [0x00] = DW_CRTC_H_TOTAL_DISP,
    [0x01] = DW_CRTC_H_SYNC_STRT_WID,
    [0x02] = DW_CRTC_V_TOTAL_DISP,
    [0x03] = DW_CRTC_V_SYNC_STRT_WID,
    [0x04] = DW_CRTC_VLINE_CRNT_VLINE,
    [0x05] = DW_CRTC_OFF_PITCH,
    [0x06] = DW_CRTC_INT_CNTL,
    [0x07] = DW_CRTC_GEN_CNTL,
    [0x08] = DW_OVR_CLR,
    [0x09] = DW_OVR_WID_LEFT_RIGHT,
    [0x0A] = DW_OVR_WID_TOP_BOTTOM,
    [0x0B] = DW_CUR_CLR0,
    [0x0C] = DW_CUR_CLR1,
    [0x0D] = DW_CUR_OFFSET,
    [0x0E] = DW_CUR_HORZ_VERT_POSN,
    [0x0F] = DW_CUR_HORZ_VERT_OFF,
    [0x10] = DW_SCRATCH_REG0,
    [0x11] = DW_SCRATCH_REG1,
    [0x12] = DW_CLOCK_CNTL,
    [0x13] = DW_BUS_CNTL,
    [0x14] = DW_MEM_CNTL,
    [0x15] = DW_MEM_VGA_WP_SEL,
    [0x16] = DW_MEM_VGA_RP_SEL,
    [0x17] = DW_DAC_REGS,
    [0x18] = DW_DAC_CNTL,
    [0x19] = DW_GEN_TEST_CNTL,
    [0x1A] = DW_CONFIG_CNTL,
    [0x1B] = DW_CONFIG_CHIP_ID,
    [0x1C] = DW_CONFIG_STAT0,
    [0x1D] = DW_CONFIG_STAT1,
    [0x1F] = DW_CRTC_H_TOTAL_DISP,
};

// What io_dword_for_select returns when the select is unassigned.
#define MACH64_DW_NONE (-1)

// Every entry above is a real assignment; the zero-filled remainder would
// otherwise read as "CRTC_H_TOTAL_DISP", so an unassigned select has to be
// told apart from select 0 explicitly.
static int io_dword_for_select(uint32_t sel) {
    if (sel >= 0x40)
        return MACH64_DW_NONE;
    if (sel == 0x00 || sel == 0x1F)
        return DW_CRTC_H_TOTAL_DISP;
    int dw = io_select_to_dword[sel];
    return dw ? dw : MACH64_DW_NONE;
}

// Forward declarations for the behaviour the register file dispatches into;
// each is defined in its own section below.
static uint8_t mach64_mon_id_state(const mach64_t *m);
static uint32_t mach64_current_vline(const mach64_t *m);
static void mach64_aperture_changed(mach64_t *m);
static uint32_t mach64_aperture_size(const mach64_t *m);
static void mach64_update(mach64_t *m);
static bool mach64_in_vblank(const mach64_t *m);
static void mach64_irq_sync(mach64_t *m);

// --- lane access -----------------------------------------------------------
//
// Almost every register is one 32-bit value whose byte lanes can be poked
// individually, which a read-modify-write models correctly.  DAC_REGS is
// NOT: its four byte lanes are four SEPARATE RAMDAC cells, several of them
// with read side effects (the palette data cell auto-advances).  Reading
// all four to write one would walk the palette pointer three extra times
// and corrupt the CLUT, so the byte and halfword paths route it lane-wise
// instead of through the dword.

// Every register read takes `peek`: false for the guest's read, true for an
// inspection (memory_interface_t.peek_*), which returns the same value and
// leaves the palette cursor, the GP_IO sense direction and the once-only
// aperture log where they are.
uint8_t mach64_reg_read_lane(mach64_t *m, int dw, uint32_t lane, bool peek) {
    if (dw == DW_DAC_REGS)
        return mach64_dac_read_lane(m, lane, peek);
    return le_lane8(mach64_reg_read(m, dw, peek), lane);
}

void mach64_reg_write_lane(mach64_t *m, int dw, uint32_t lane, uint8_t value) {
    if (dw == DW_DAC_REGS) {
        mach64_dac_write_lane(m, lane, value);
        return;
    }
    uint32_t v = mach64_reg_read(m, dw, false);
    le_lane8_set(&v, lane, value);
    mach64_reg_write(m, dw, v);
}

// --- reads -----------------------------------------------------------------

// Registers whose value is not simply what was last written.
uint32_t mach64_reg_read(mach64_t *m, int dw, bool peek) {
    uint32_t gpv;
    if (m->gp && gp_reg_read(m, dw, &gpv, peek))
        return gpv;
    switch (dw) {
    case DW_CONFIG_CHIP_ID:
        // Read-only, and exactly known.  Getting this wrong sends the
        // FCode down the GX-0/GX-1 path, where the monitor-ID pins do not
        // exist and it can never sense a display.
        return MACH64_CHIP_ID;

    case DW_CONFIG_STAT0:
        // Read-only configuration straps (RRG p. 3-10..3-13), GX-2 layout:
        // CFG_BUS_TYPE 2:0 = 0 (PCI), CFG_MEM_TYPE 5:3 = 5 (enhanced VRAM),
        // CFG_VGA_EN 23, CFG_CHIP_EN 25.  CFG_INIT_DAC_TYPE (11:9) has no
        // encoding for an IBM RGB514 — the strap's eight values are all
        // other vendors' parts — which is not a problem, because Apple's
        // FCode is board-specific and its DAC bring-up is unconditional
        // straight-line code that senses nothing.  A plausible value is
        // strapped and every read of the field is logged, so the first run
        // says whether anything actually cares.
        LOG_OBJ(m->dev->object, 5, "Mach64: CONFIG_STAT0 read (CFG_INIT_DAC_TYPE = %u)",
                (m->reg[DW_CONFIG_STAT0] >> 9) & 7u);
        return m->reg[DW_CONFIG_STAT0];

    case DW_DAC_CNTL: {
        // The monitor-ID pins read back live; everything else is the latch.
        uint32_t v = m->reg[DW_DAC_CNTL] & ~(7u << DAC_MON_ID_STATE_SH);
        return v | ((uint32_t)mach64_mon_id_state(m) << DAC_MON_ID_STATE_SH);
    }

    case DW_FIFO_STAT:
        // ATI's own wait loop is `while ((FIFO_STAT & $FFFF) > ($8000 >> n));`
        // so a low halfword of 0 means "all 16 entries free" and every wait
        // returns immediately (PRG, "The Command FIFO").
        return 0u;

    case DW_GUI_STAT:
        // ATI's own idle loop is `while ((GUI_STAT & 1) != 0);` — bit 0
        // clear is "engine idle", so no draw ever appears to be in flight.
        return 0u;

    case DW_CRTC_VLINE_CRNT_VLINE:
        return mach64_current_vline(m);

    case DW_CRTC_INT_CNTL:
        // Bit 0 is live; the enables and the pending latches are stored.
        return (m->reg[DW_CRTC_INT_CNTL] & ~CRTC_VBLANK) | (mach64_in_vblank(m) ? CRTC_VBLANK : 0);

    case DW_DAC_REGS:
        return mach64_dac_read(m, peek);

    default:
        return m->reg[dw];
    }
}

// --- writes ----------------------------------------------------------------

static void mach64_reg_store(mach64_t *m, int dw, uint32_t value);

// A register write, and the aperture's host pages resolved again when it
// changed what they are (mach64_aper_host_page: the aperture size, the register
// blocks it shows, the little-endian view's swap).
void mach64_reg_write(mach64_t *m, int dw, uint32_t value) {
    uint32_t cfg = m->reg[DW_CONFIG_CNTL], bus = m->reg[DW_BUS_CNTL], mem = m->reg[DW_MEM_CNTL];
    mach64_reg_store(m, dw, value);
    if (cfg != m->reg[DW_CONFIG_CNTL] || bus != m->reg[DW_BUS_CNTL] || mem != m->reg[DW_MEM_CNTL])
        pci_bar_host_changed(m->dev);
}

static void mach64_reg_store(mach64_t *m, int dw, uint32_t value) {
    if (m->gp && gp_reg_write(m, dw, value))
        return;
    switch (dw) {
    case DW_CONFIG_CHIP_ID:
    case DW_CONFIG_STAT0:
    case DW_CONFIG_STAT1:
        // Read-only straps.  The card's own init table DOES write
        // CONFIG_STAT0 (value 0 on a GX, 9 on a CT), so this is a normal
        // event, not a guest bug — accept it and discard it.
        LOG_OBJ(m->dev->object, 1, "Mach64: write to read-only register (dword $%02X) = $%08X — ignored", dw, value);
        return;

    case DW_CONFIG_CNTL: {
        uint32_t was = m->reg[DW_CONFIG_CNTL];
        m->reg[DW_CONFIG_CNTL] = value;
        if ((was ^ value) & (CFG_MEM_AP_SIZE | CFG_MEM_AP_LOC))
            mach64_aperture_changed(m);
        return;
    }

    case DW_DAC_CNTL: {
        m->reg[DW_DAC_CNTL] = value;
        uint8_t dir = (uint8_t)((value >> DAC_MON_ID_DIR_SH) & 7u);
        uint8_t out = (uint8_t)((value >> DAC_MON_ID_STATE_SH) & 7u);
        if (dir != m->mon_id_dir || out != m->mon_id_out) {
            m->mon_id_dir = dir;
            m->mon_id_out = out;
            mach64_sense_step(m);
        }
        return;
    }

    case DW_DAC_REGS:
        mach64_dac_write(m, value);
        return;

    case DW_CRTC_H_TOTAL_DISP:
    case DW_CRTC_V_TOTAL_DISP:
    case DW_CRTC_OFF_PITCH:
    case DW_CRTC_GEN_CNTL:
        LOG_OBJ(m->dev->object, 4, "Mach64: CRTC dword $%02X = $%08X", dw, value);
        m->reg[dw] = value;
        mach64_update(m);
        return;

    case DW_CRTC_INT_CNTL: {
        // Bits 2 and 4 are the pending latches: they read as status and a
        // written 1 ACKNOWLEDGES.  Everything else is a plain latch.  The
        // driver's ISR reads this register and writes the bit back, so
        // treating the write as a straight store would leave the interrupt
        // asserted and the handler would loop at interrupt speed.
        uint32_t prev = m->reg[DW_CRTC_INT_CNTL];
        uint32_t kept = prev & CRTC_INT_ACK_BITS & ~value; // 1 = acknowledge
        // Bit 0 is read-only (the live blank state), so never store it;
        // neither are bits 5 and 6.
        m->reg[DW_CRTC_INT_CNTL] = (value & ~(CRTC_INT_ACK_BITS | CRTC_VBLANK | CRTC_INT_RO_BITS)) | kept;
        mach64_irq_sync(m);
        return;
    }

    case DW_GEN_TEST_CNTL:
        m->reg[dw] = value;
        // GEN_GUI_EN = 0 resets the draw engine (the programmer's guide's
        // reset_engine() toggles it before every mode set): a host-data
        // operation still waiting for its HOST_DATA words is abandoned,
        // so they cannot be swallowed by the next one.
        if (!(value & GEN_GUI_EN) && m->host_op.active) {
            m->host_op.active = false;
            LOG_OBJ(m->dev->object, 2, "Mach64: GEN_GUI_EN cleared — draw engine reset, host-data operation abandoned");
        }
        return;

    case DW_MEM_CNTL:
        // MEM_SIZE (bits 2:0) must agree with the buffer we allocated, or
        // the driver offers depths the framebuffer cannot hold.  The card's
        // own init table writes 2 (= 2 MB) on a GX; a 4 MB card is the
        // expansion module.  Keep OUR size authoritative and say so.
        if ((value & 7u) != mach64_mem_size_code(m)) {
            LOG_OBJ(m->dev->object, 1, "Mach64: MEM_CNTL wrote MEM_SIZE=%u but this card has %u MB — keeping %u",
                    value & 7u, m->vram_size >> 20, mach64_mem_size_code(m));
        }
        m->reg[DW_MEM_CNTL] = (value & ~7u) | mach64_mem_size_code(m);
        return;

    default:
        if (dw >= DW_DRAW_ENGINE_FIRST && mach64_engine_write(m, dw, value))
            return;
        if (dw >= DW_DRAW_ENGINE_FIRST) {
            // An engine register with no behaviour of its own: pattern,
            // colour-compare, context.  Stored and read back.
            LOG_OBJ(m->dev->object, 5, "Mach64: draw-engine register dword $%02X = $%08X (store only)", dw, value);
        }
        m->reg[dw] = value;
        return;
    }
}

// ============================================================
// Monitor sense — Apple's three-line + extended probe
// ============================================================
//
// DAC_MON_ID_DIR (DAC_CNTL 29:27) selects which single pin is an OUTPUT;
// DAC_MON_ID_STATE (26:24) reads the pin levels back.  The card's own
// FCode, decoded from its ROM, runs exactly four steps — one with all pins
// tri-stated and three each driving one pin low — writing the whole field
// as byte 3 of DAC_CNTL at sparse-I/O $62EF, waiting 1 ms, and reading it
// back.  It then packs the three 2-bit results into a 6-bit extended code.
//
// The bail-out it guards is narrow and worth stating exactly, because it
// was the most-feared failure mode of this whole phase: the FCode prints
// "No monitor" and aborts only when the primary code is 7 AND the extended
// code is $3F — every pin floating high in every configuration, i.e. no
// cable attached.  Any real Apple sense code passes.

// What the three pins read back with `dir` selecting the driven pin.
uint8_t mach64_mon_id_state_dir(const mach64_t *m, uint8_t dir) {
    switch (dir) {
    case 0: // all three tri-stated: the primary code
    case 1: // one pin driven: the other two give a step of the extended code
    case 2:
    case 4:
        return card_monitor_sense_read(m->mon_primary, m->mon_ext, dir);
    default:
        // Two or three pins driven at once is reserved (RRG p. 3-31).  Real
        // silicon would report whatever the drivers won; say "all high" and
        // log, so a driver doing something we have not seen announces itself.
        LOG_OBJ(m->dev->object, 1, "Mach64: reserved DAC_MON_ID_DIR value %u — reporting all pins high", dir);
        return 7u;
    }
}

// What the three pins read back in the current direction configuration.
static uint8_t mach64_mon_id_state(const mach64_t *m) {
    return mach64_mon_id_state_dir(m, m->mon_id_dir);
}

// Record what the guest is reading, so the first run REPORTS the codes
// rather than leaving them to be guessed at.  Which raster each code
// selects is a driver decision we have not measured; this is the
// instrument that will settle it.
void mach64_sense_step(mach64_t *m) {
    uint8_t state = mach64_mon_id_state(m);
    if (m->mon_id_dir == 0) {
        // The card's FCode tri-states the pins BETWEEN every step, not just
        // at the start of a walk, so this is not the place to clear the
        // accumulated extended code — doing that left it reading $00 after
        // a complete and correct four-step probe.  Each direction below
        // owns its own two bits and simply overwrites them.
        m->sense_primary = state;
        m->sense_seen = true;
    } else {
        // Reassemble the same 6-bit code the card's FCode builds:
        // (pin1,pin0) << 4 | (pin2,pin0) << 2 | (pin2,pin1).
        switch (m->mon_id_dir) {
        case 4:
            m->sense_ext = (uint8_t)((m->sense_ext & 0x0Fu) | (m->mon_ext & 0x30u));
            break;
        case 2:
            m->sense_ext = (uint8_t)((m->sense_ext & 0x33u) | (m->mon_ext & 0x0Cu));
            break;
        case 1:
            m->sense_ext = (uint8_t)((m->sense_ext & 0x3Cu) | (m->mon_ext & 0x03u));
            break;
        default:
            break;
        }
    }
    LOG_OBJ(m->dev->object, 4, "Mach64: sense: dir=%u -> state=%u (monitor '%s': primary=%u extended=$%02X)",
            m->mon_id_dir, state, m->mon ? m->mon->id : MONITOR_NONE, m->sense_primary, m->sense_ext);
}

// ============================================================
// The aperture
// ============================================================

// MEM_CNTL's MEM_SIZE encoding for the buffer this card actually has.
uint32_t mach64_mem_size_code(const mach64_t *m) {
    if (m->gp) {
        // The 4-bit field of the DSP-era parts: n < 8 is (n+1) x 512 KB,
        // 8..11 is (n-3) MB, 12 and up (n-7) x 2 MB — so 2 MB = 3,
        // 4 MB = 7, 6 MB = 9, 8 MB = $B.
        uint32_t mb = m->vram_size >> 20;
        return mb <= 4u ? mb * 2u - 1u : mb + 3u;
    }
    return (m->vram_size >= MACH64_VRAM_4MB) ? MEM_SIZE_4M : MEM_SIZE_2M;
}

// How much of BAR0 the aperture currently covers, per CFG_MEM_AP_SIZE.
static uint32_t mach64_aperture_size(const mach64_t *m) {
    switch (m->reg[DW_CONFIG_CNTL] & CFG_MEM_AP_SIZE) {
    case 1:
        return MACH64_APER_4MB;
    case 2:
        return MACH64_APER_8MB;
    default:
        return 0; // aperture disabled
    }
}

// Where the 1 KB register alias sits inside the aperture.
static uint32_t mach64_mmio_offset(const mach64_t *m) {
    return (mach64_aperture_size(m) == MACH64_APER_4MB) ? MACH64_MMIO_OFF_4MB : MACH64_MMIO_OFF_8MB;
}

static void mach64_aperture_changed(mach64_t *m) {
    uint32_t size = mach64_aperture_size(m);
    // CFG_MEM_AP_LOC is an ABSOLUTE address in 4 MB units, and the card's
    // own FCode programs it as (BAR0_base >> 18) | 2 — i.e. the aperture
    // lands exactly on the assigned BAR0 base.  BAR0 is authoritative for
    // the PCI decode (that is what a BAR means), so LOC only selects which
    // sub-range of it maps VRAM.  If a guest ever programs a LOC that is
    // NOT the BAR0 base, that is a real inconsistency between our BAR
    // assignment and its arithmetic — say so loudly rather than silently
    // "fixing it up", which is the failure mode this rule exists for.
    uint32_t loc = ((m->reg[DW_CONFIG_CNTL] & CFG_MEM_AP_LOC) >> 4) * MACH64_APER_4MB;
    uint32_t bar0 = pci_cfg_bar_base(m->dev, MACH64_BAR_APER);
    if (size && bar0 && loc != bar0) {
        LOG_OBJ(m->dev->object, 0,
                "CFG_MEM_AP_LOC places the aperture at $%08X but BAR0 is assigned at $%08X — "
                "keeping the BAR-relative view; one of the two is wrong",
                loc, bar0);
    }
    LOG_OBJ(m->dev->object, 2, "Mach64: aperture %s: %u MB at BAR0 base $%08X, register alias at +$%06X",
            size ? "enabled" : "DISABLED", size >> 20, bar0, mach64_mmio_offset(m));
}

// ============================================================
// The sparse I/O face
// ============================================================
//
// The bus hands this handler the raw PCI I/O address (the region's base is
// 0), so the card does its own decode: the top six bits are the register
// select, the bottom two are the byte lane within a 32-bit register.  The
// congruence match — only addresses whose low ten bits equal the strapped
// base — is applied by the bus (pci_device_add_fixed_region), so anything
// arriving here is genuinely ours.
//
// Byte order is the card's own: the register value is little-endian, so
// lane j of an address carries value bits 8j+7:8j.

static uint8_t io_rd8(void *ctx, uint32_t addr, bool peek) {
    mach64_t *m = (mach64_t *)ctx;
    int dw = io_dword_for_select(addr >> 10);
    if (dw < 0) {
        LOG_OBJ(m->dev->object, 1, "Mach64: I/O read of unassigned select $%02X (address $%04X)", addr >> 10, addr);
        return 0xFFu;
    }
    return mach64_reg_read_lane(m, dw, addr & 3u, peek);
}

static void io_write8(void *ctx, uint32_t addr, uint8_t value) {
    mach64_t *m = (mach64_t *)ctx;
    int dw = io_dword_for_select(addr >> 10);
    if (dw < 0) {
        LOG_OBJ(m->dev->object, 1, "Mach64: I/O write of unassigned select $%02X (address $%04X) = $%02X", addr >> 10,
                addr, value);
        return;
    }
    // Lane-wise, so byte and halfword pokes of a 32-bit register work —
    // which the card's own firmware relies on — without disturbing the
    // other lanes of a register whose lanes are independent cells.
    mach64_reg_write_lane(m, dw, addr & 3u, value);
}

static uint16_t io_rd16(void *ctx, uint32_t addr, bool peek) {
    return (uint16_t)((io_rd8(ctx, addr, peek) << 8) | io_rd8(ctx, addr + 1, peek));
}

static void io_write16(void *ctx, uint32_t addr, uint16_t value) {
    io_write8(ctx, addr, (uint8_t)(value >> 8));
    io_write8(ctx, addr + 1, (uint8_t)value);
}

static uint32_t io_rd32(void *ctx, uint32_t addr, bool peek) {
    mach64_t *m = (mach64_t *)ctx;
    int dw = io_dword_for_select(addr >> 10);
    if (dw < 0) {
        LOG_OBJ(m->dev->object, 1, "Mach64: I/O read of unassigned select $%02X (address $%04X)", addr >> 10, addr);
        return 0xFFFFFFFFu;
    }
    return MACH64_LE32(mach64_reg_read(m, dw, peek));
}
MEMORY_READ_FACE(io)

static void io_write32(void *ctx, uint32_t addr, uint32_t value) {
    mach64_t *m = (mach64_t *)ctx;
    int dw = io_dword_for_select(addr >> 10);
    if (dw < 0) {
        LOG_OBJ(m->dev->object, 1, "Mach64: I/O write of unassigned select $%02X (address $%04X) = $%08X", addr >> 10,
                addr, value);
        return;
    }
    mach64_reg_write(m, dw, MACH64_LE32(value));
}

// ============================================================
// BAR0 — the aperture: framebuffer, register alias, and slack
// ============================================================
//
//   BAR0 + $000000 .. $7FFBFF   linear framebuffer (the 8 MB aperture)
//   BAR0 + $7FFC00 .. $7FFFFF   1 KB memory-mapped register alias
//   BAR0 + $800000 .. $FFFFFF   the same 8 MB aperture again
//
// The card asks for a 16 MB BAR because CFG_MEM_AP_LOC has 4 MB
// granularity while an 8 MB aperture needs 8 MB alignment, so 16 MB
// guarantees a legal placement wherever Open Firmware puts it.  What the
// upper half then does was the open question, and the first model assumed
// it was alignment SLACK decoding nothing — modelled that way deliberately,
// with a loud log on any access, so that a wrong guess would announce
// itself instead of silently rendering garbage.
//
// It announced itself on the first System 7.6 boot: the driver reads
// BAR0 + $800200 — the same 512-byte framebuffer offset CRTC_OFFSET points
// at, 8 MB higher.  With the upper half decoding nothing, its drawing went
// nowhere and the desktop came up as a uniform field of colour-index 0.
// The aperture REPEATS through the BAR, which is the same shape Control
// has (a 64 MB aperture repeating an 8 MB view, with the usable
// framebuffer in the +$800000 half).  So the upper 8 MB is modelled as
// what it evidently is: another view of the same memory.

// Where an aperture offset lands.  Returns -1 for the register alias and
// -2 for the undecoded slack; otherwise a VRAM offset.
#define MACH64_APER_REGS (-1)
#define MACH64_APER_NONE (-2)

static void aper_repeat_note(mach64_t *m, uint32_t offset, bool peek);

#define MACH64_APER_REGS1 (-3)

// The Rage Pro's BAR0: the little-endian aperture in the lower 8 MB with
// block 1 (when BUS_EXT_REG_EN) and block 0 (unless BUS_APER_REG_DIS) in
// its last 2 KB, and the big-endian aperture in the upper 8 MB (PRG p. 30).
//
// VRAM is held in the big-endian view — the order the display, the draw
// engine and a Mac driver using the upper aperture all see — so it is the
// LITTLE-endian view that swaps: within each pixel of MEM_PIX_WIDTH, byte
// k of the lower aperture is byte (w-1-k) of the upper one.  At 8 bpp,
// which is what Open Firmware's console uses, the two are the same.
//
// Past the installed VRAM each view decodes to nothing -- writes are lost
// and reads float high -- as the empty SO-DIMM socket of a 2 MB board
// does.  It must not alias: the driver Mac OS X loads sizes VRAM by
// writing the same 16 bytes at $FCE85 of each megabyte and reading them
// back, so an alias passes every step, the driver believes in 4 MB and
// offers 1024 x 768 in millions -- a 3 MB frame -- which blanks the
// screen.  (The GX does the same below, for its own driver's probe.)
static int64_t gp_aper_map(mach64_t *m, uint32_t offset) {
    if (offset < MACH64_APER_8MB) {
        if (offset >= MACH64_MMIO_OFF_8MB && !(m->reg[DW_BUS_CNTL] & BUS_APER_REG_DIS))
            return MACH64_APER_REGS;
        if (offset >= RAGEPRO_BLOCK1_OFF && offset < MACH64_MMIO_OFF_8MB && (m->reg[DW_BUS_CNTL] & BUS_EXT_REG_EN))
            return MACH64_APER_REGS1;
        offset ^= mach64_aper_swap(m);
    } else {
        offset -= MACH64_APER_8MB;
    }
    return offset < m->vram_size ? (int64_t)offset : MACH64_APER_NONE;
}

// The byte `a` bytes into VRAM for the second and later bytes of a
// multi-byte access that starts in it: past the end it wraps to the start.
// Not a mask -- the Rage Pro's 6 MB is not a power of two.
static inline uint32_t vram_wrap(const mach64_t *m, uint32_t a) {
    return a < m->vram_size ? a : a - m->vram_size;
}

// `peek`: an inspection's decode, which does not trip the once-only log.
static int64_t aper_map(mach64_t *m, uint32_t offset, bool peek) {
    if (m->gp)
        return gp_aper_map(m, offset);
    uint32_t size = mach64_aperture_size(m);
    if (size == 0) {
        // CFG_MEM_AP_SIZE = 0.  The manual places the registers "at the
        // base address of the aperture", which is ambiguous when there is
        // no aperture; the alias answers regardless, because that costs
        // nothing and a driver poking it would otherwise wedge.  Log it, so
        // we learn whether it ever matters.
        LOG_OBJ(m->dev->object, 1, "Mach64: aperture access at +$%06X with CFG_MEM_AP_SIZE = 0", offset);
        if ((offset & ~(MACH64_MMIO_BLOCK_LEN - 1u)) == MACH64_MMIO_OFF_8MB)
            return MACH64_APER_REGS;
        return MACH64_APER_NONE;
    }
    if (offset >= size) {
        aper_repeat_note(m, offset, peek);
        offset %= size; // the aperture repeats through the 16 MB BAR
    }
    if (offset >= mach64_mmio_offset(m))
        return MACH64_APER_REGS;
    // Past the installed VRAM the aperture decodes to nothing: writes are
    // lost and reads float high.  It must not alias.  The 7.6 driver sizes
    // VRAM by programming MEM_SIZE for 6 MB, writing $12345678 at
    // $5FF000 and reading it back, then 4 MB at $3FF000, then 2 MB.  With
    // an alias the 6 MB step passed on every card, so the driver kept its
    // draw-engine contexts at "the top of 6 MB" -- $1FFxxx on a 4 MB card,
    // inside the 3 MB frame of 1024 x 768 in millions, which overwrote
    // them with desktop pixels and every operation after that drew garbage.
    if (offset >= m->vram_size)
        return MACH64_APER_NONE;
    return (int64_t)offset;
}

// Say so, once, when the guest reaches past the first copy of the aperture
// — the observation that settled what the upper half of the BAR is.
static void aper_repeat_note(mach64_t *m, uint32_t offset, bool peek) {
    if (peek || m->aperture_warned)
        return;
    m->aperture_warned = true;
    LOG_OBJ(m->dev->object, 1,
            "access at BAR0 +$%06X is past the %u MB aperture; serving it as the aperture repeated "
            "through the 16 MB BAR (the driver puts its framebuffer in the upper half)",
            offset, mach64_aperture_size(m) >> 20);
}

// The aperture page at `offset` as host bytes (pci_bar_backing_host): the
// VRAM it decodes when the whole page is VRAM in the view's own byte order
// -- the GX's aperture and the Rage Pro's big-endian one; the Rage Pro's
// little-endian view only while it swaps nothing -- and no register block
// shows in it.
uint8_t *mach64_aper_host_page(void *ctx, uint32_t offset) {
    mach64_t *m = (mach64_t *)ctx;
    uint32_t regs; // where the register blocks start in this view
    if (m->gp) {
        if (offset >= MACH64_APER_8MB) {
            offset -= MACH64_APER_8MB;
            regs = MACH64_APER_8MB;
        } else {
            if (mach64_aper_swap(m))
                return NULL;
            regs = (m->reg[DW_BUS_CNTL] & BUS_EXT_REG_EN)      ? RAGEPRO_BLOCK1_OFF
                   : !(m->reg[DW_BUS_CNTL] & BUS_APER_REG_DIS) ? MACH64_MMIO_OFF_8MB
                                                               : MACH64_APER_8MB;
        }
    } else {
        uint32_t size = mach64_aperture_size(m);
        if (!size)
            return NULL;
        offset %= size;
        regs = mach64_mmio_offset(m);
    }
    if (offset + MEM_PAGE_SIZE > regs || offset + MEM_PAGE_SIZE > m->vram_size)
        return NULL;
    return m->vram + offset;
}

static uint8_t aper_rd8(void *ctx, uint32_t offset, bool peek) {
    mach64_t *m = (mach64_t *)ctx;
    int64_t at = aper_map(m, offset, peek);
    if (at == MACH64_APER_NONE)
        return 0xFFu;
    if (at == MACH64_APER_REGS)
        return mach64_reg_read_lane(m, (int)((offset & 0x3FFu) >> 2), offset & 3u, peek);
    if (at == MACH64_APER_REGS1)
        return le_lane8(m->reg1[(offset & 0x3FFu) >> 2], offset);
    return m->vram[at];
}

static void aper_write8(void *ctx, uint32_t offset, uint8_t value) {
    mach64_t *m = (mach64_t *)ctx;
    int64_t at = aper_map(m, offset, false);
    if (at == MACH64_APER_NONE)
        return;
    if (at == MACH64_APER_REGS) {
        mach64_reg_write_lane(m, (int)((offset & 0x3FFu) >> 2), offset & 3u, value);
        return;
    }
    if (at == MACH64_APER_REGS1) {
        le_lane8_set(&m->reg1[(offset & 0x3FFu) >> 2], offset, value);
        return;
    }
    m->vram[at] = value;
    display_host_written(&m->display, m->vram + at, 1);
}

static uint16_t aper_rd16(void *ctx, uint32_t offset, bool peek) {
    mach64_t *m = (mach64_t *)ctx;
    int64_t at = aper_map(m, offset, peek);
    // Inside VRAM the aperture is a plain byte array on a big-endian bus:
    // a guest halfword load reads two consecutive bytes, MSB first.  Only
    // the REGISTER alias is little-endian.
    // (The Rage Pro's little-endian half swaps within a pixel, so its
    // bytes are not consecutive in VRAM: it takes the byte path.)
    if (at >= 0 && !(m->gp && offset < MACH64_APER_8MB))
        return (uint16_t)(((uint16_t)m->vram[at] << 8) | m->vram[vram_wrap(m, at + 1)]);
    return (uint16_t)((aper_rd8(ctx, offset, peek) << 8) | aper_rd8(ctx, offset + 1, peek));
}

static void aper_write16(void *ctx, uint32_t offset, uint16_t value) {
    mach64_t *m = (mach64_t *)ctx;
    int64_t at = aper_map(m, offset, false);
    if (at >= 0 && !(m->gp && offset < MACH64_APER_8MB)) {
        m->vram[at] = (uint8_t)(value >> 8);
        m->vram[vram_wrap(m, at + 1)] = (uint8_t)value;
        display_host_written(&m->display, m->vram + at, 2);
        return;
    }
    aper_write8(ctx, offset, (uint8_t)(value >> 8));
    aper_write8(ctx, offset + 1, (uint8_t)value);
}

static uint32_t aper_rd32(void *ctx, uint32_t offset, bool peek) {
    mach64_t *m = (mach64_t *)ctx;
    int64_t at = aper_map(m, offset, peek);
    if (at == MACH64_APER_NONE)
        return 0xFFFFFFFFu;
    if (at == MACH64_APER_REGS)
        return MACH64_LE32(mach64_reg_read(m, (int)((offset & 0x3FFu) >> 2), peek));
    if (at == MACH64_APER_REGS1) {
        LOG_OBJ(m->dev->object, 5, "Rage Pro: block-1 dword $%02X read", (unsigned)((offset & 0x3FFu) >> 2));
        return MACH64_LE32(m->reg1[(offset & 0x3FFu) >> 2]);
    }
    if (m->gp && offset < MACH64_APER_8MB)
        return ((uint32_t)aper_rd8(ctx, offset, peek) << 24) | ((uint32_t)aper_rd8(ctx, offset + 1, peek) << 16) |
               ((uint32_t)aper_rd8(ctx, offset + 2, peek) << 8) | aper_rd8(ctx, offset + 3, peek);
    return ((uint32_t)m->vram[at] << 24) | ((uint32_t)m->vram[vram_wrap(m, at + 1)] << 16) |
           ((uint32_t)m->vram[vram_wrap(m, at + 2)] << 8) | m->vram[vram_wrap(m, at + 3)];
}
MEMORY_READ_FACE(aper)

static void aper_write32(void *ctx, uint32_t offset, uint32_t value) {
    mach64_t *m = (mach64_t *)ctx;
    int64_t at = aper_map(m, offset, false);
    if (at == MACH64_APER_NONE)
        return;
    if (at == MACH64_APER_REGS) {
        mach64_reg_write(m, (int)((offset & 0x3FFu) >> 2), MACH64_LE32(value));
        return;
    }
    if (at == MACH64_APER_REGS1) {
        m->reg1[(offset & 0x3FFu) >> 2] = MACH64_LE32(value);
        LOG_OBJ(m->dev->object, 5, "Rage Pro: block-1 dword $%02X = $%08X", (unsigned)((offset & 0x3FFu) >> 2),
                MACH64_LE32(value));
        return;
    }
    if (m->gp && offset < MACH64_APER_8MB) {
        for (uint32_t i = 0; i < 4; i++)
            aper_write8(ctx, offset + i, (uint8_t)(value >> (24u - 8u * i)));
        return;
    }
    m->vram[at] = (uint8_t)(value >> 24);
    m->vram[vram_wrap(m, at + 1)] = (uint8_t)(value >> 16);
    m->vram[vram_wrap(m, at + 2)] = (uint8_t)(value >> 8);
    m->vram[vram_wrap(m, at + 3)] = (uint8_t)value;
    display_host_written(&m->display, m->vram + at, 4);
}

// ============================================================
// Scanout position
// ============================================================

// CRTC_VLINE_CRNT_VLINE's live half: the current scan line, derived from
// the frame phase against a nominal 60 Hz.  It only has to ADVANCE — a
// driver polling for vertical blank spins forever otherwise — so the
// nominal frame is enough and no pixel clock is needed.
// Which scan line the raster is on, as a phase of a nominal 60 Hz frame
// against the programmed vertical total.  Only monotonic-within-frame
// matters: nothing here consumes a pixel clock, the raster is produced at
// the host frame rate.
// The CRTC's current line, framed by the VBL that runs on_vbl
// (pci_card_frame_pos): the blank begins at the VBL, then the active lines.
static uint32_t mach64_scanline(const mach64_t *m, bool *in_vblank) {
    uint32_t vtotal = (m->reg[DW_CRTC_V_TOTAL_DISP] & 0x7FFu) + 1u;
    if (vtotal < 2u || vtotal > 4096u)
        vtotal = 525u;
    uint32_t v_disp = ((m->reg[DW_CRTC_V_TOTAL_DISP] >> 16) & 0x7FFu) + 1u;
    if (v_disp == 0 || v_disp >= vtotal)
        v_disp = vtotal - (vtotal / 16u); // unprogrammed: a plausible blank
    uint64_t period;
    uint64_t at = pci_card_frame_pos(m->dev, m->cfg, &period);
    uint32_t line;
    bool blank = display_beam(at, period, v_disp, vtotal, &line);
    if (in_vblank)
        *in_vblank = blank;
    return line;
}

static uint32_t mach64_current_vline(const mach64_t *m) {
    uint32_t line = mach64_scanline(m, NULL);
    // The register pairs the programmed compare line (15:0) with the live
    // current line (bits 26:16).
    return (m->reg[DW_CRTC_VLINE_CRNT_VLINE] & 0xFFFFu) | ((line & 0x7FFu) << 16);
}

// CRTC_INT_CNTL bit 0 is the LIVE vertical-blank state, not a latch — it
// is high while the raster is past the last displayed line and it toggles
// every frame whether or not any interrupt is enabled.
//
// This one is load-bearing, and finding out why cost a whole boot: the
// System's video driver spins on it
//
//     lwz r3,0(r4) ; li r4,24 ; bl <read8> ; andi. r3,r3,1 ; beq -
//
// reading byte $18 of the memory-mapped register block — CRTC_INT_CNTL,
// bit 0 — and waits for it to go high before it will proceed.  With the
// bit wired to a latch that only the interrupt path ever set, the driver
// spun there forever and System 7.6 never reached the mount, while the
// card looked perfectly healthy by every other measure.  A live status bit
// that never changes is the same trap as a CRTC_VLINE_CRNT_VLINE that never
// advances.
static bool mach64_in_vblank(const mach64_t *m) {
    bool blank;
    mach64_scanline(m, &blank);
    return blank;
}

// ============================================================
// Scanout — the CRTC registers become a display_t
// ============================================================
//
// Field positions are the RRG's per-register bit charts (pages 3-17/3-18,
// 3-20, 3-22, 3-24), and the arithmetic has an external check: Apple's
// TN1062 dump of this card reports width $280, height $1E0, depth 8 and
// linebytes $280, so the 640 x 480 mode line must produce H_DISP = 79,
// V_DISP = 479 and CRTC_PITCH = 80.
//
//   width   = ((CRTC_H_TOTAL_DISP >> 16) & $FF)  + 1, in 8-pixel characters
//   height  = ((CRTC_V_TOTAL_DISP >> 16) & $7FF) + 1  lines
//   stride  = ((CRTC_OFF_PITCH    >> 22) & $3FF) x 8 x bytes-per-pixel
//   base    =  (CRTC_OFF_PITCH & $FFFFF) x 8 bytes into VRAM
//   enabled = CRTC_EN && !CRTC_DISPLAY_DIS
//
// CRTC_PITCH is bits 31:22, NOT 31:20, and the external check is what
// settles it: booted on a pm9500 the guest programs CRTC_OFF_PITCH =
// $14100040, and only the 10-bit read gives 80 — the CRTC_PITCH that makes
// linebytes 80 x 8 = $280, exactly what TN1062 reports for this card.  The
// 12-bit read gives 321 and a 2568-byte stride for a 640-pixel raster.
// (CRTC_OFFSET is the other way round: bits 19:0, since the 22-bit read
// puts the scan base 8 MB into a 2 MB framebuffer.)

static uint32_t mach64_pix_width(const mach64_t *m) {
    return (m->reg[DW_CRTC_GEN_CNTL] >> CRTC_PIX_WIDTH_SH) & 7u;
}

uint32_t mach64_bytes_per_pixel(const mach64_t *m) {
    switch (mach64_pix_width(m)) {
    case CRTC_PIX_15BPP:
    case CRTC_PIX_16BPP:
        return 2;
    case CRTC_PIX_24BPP:
        return 3; // packed RGB888 (GX register guide, CRTC_PIX_WIDTH 5)
    case CRTC_PIX_32BPP:
        return 4;
    case CRTC_PIX_8BPP:
    case CRTC_PIX_4BPP:
    default:
        return 1;
    }
}

// Materialize the palette for the renderer.  Only the indexed depth reads
// it; the direct formats bypass it entirely.
static void mach64_refresh_clut(mach64_t *m) {
    // The Rage Pro's integrated DAC is 6 bits per gun unless DAC_8BIT_EN is
    // set (RRG p. 68); a 6-bit value is widened the way the DAC's own
    // converter spans it.  The GX's RGB514 palette is always 8 bits.
    bool six = m->gp && !(m->reg[DW_DAC_CNTL] & DAC_8BIT_EN);
    for (uint32_t i = 0; i < 256; i++) {
        uint8_t r = m->clut[i][0], g = m->clut[i][1], b = m->clut[i][2];
        if (six) {
            r = (uint8_t)((r << 2) | ((r >> 4) & 3u));
            g = (uint8_t)((g << 2) | ((g >> 4) & 3u));
            b = (uint8_t)((b << 2) | ((b >> 4) & 3u));
        }
        m->clut_view[i].r = r;
        m->clut_view[i].g = g;
        m->clut_view[i].b = b;
        m->clut_view[i].a = 255;
    }
    m->display.clut = m->clut_view;
    m->display.clut_len = 256;
    m->display.clut_dirty = true;
}

void mach64_clut_changed(mach64_t *m) {
    m->clut_dirty = true;
    if (mach64_pix_width(m) == CRTC_PIX_8BPP)
        mach64_refresh_clut(m);
}

// Point the scanout at what the display controller is actually producing:
// VRAM straight through, or a composite of VRAM and the hardware cursor.
//
// The cursor is a display-controller overlay, not something drawn into the
// framebuffer, so the guest's pixels underneath it must survive — which is
// why this composites into a separate buffer rather than touching VRAM.
// It costs a frame copy, and only while the cursor is enabled: with
// GEN_CUR_EN clear (the reset state, and what Mac OS leaves it at, since
// QuickDraw draws its own cursor into the framebuffer) the scanout is the
// same straight pointer into VRAM it always was.  Mac OS X drives the
// hardware cursor, so the copy is made lazily: a frame latches the cursor
// registers and marks the composite stale, and the first reader of `bits`
// after it (display_sync_pixels: the renderer, a checksum, a screenshot)
// builds it -- at most once per frame, and not at all for frames nobody
// reads (a turbo run's guest frames far outnumber the host's).
static void mach64_compose(mach64_t *m);
static void mach64_sync_pixels(void *ctx) {
    mach64_t *m = (mach64_t *)ctx;
    if (m->compose_stale && m->display.bits == m->compose)
        mach64_compose(m);
}

static void mach64_present(mach64_t *m) {
    m->display.sync_pixels = mach64_sync_pixels;
    m->display.sync_ctx = m;
    if (m->scan_blanked) {
        m->display.bits = m->blank;
        return;
    }
    if (!(m->reg[DW_GEN_TEST_CNTL] & GEN_CUR_EN)) {
        m->display.bits = m->vram + m->scan_base;
        return;
    }
    m->cur_latch[0] = m->reg[DW_CUR_HORZ_VERT_POSN];
    m->cur_latch[1] = m->reg[DW_CUR_HORZ_VERT_OFF];
    m->cur_latch[2] = m->reg[DW_CUR_OFFSET];
    m->cur_latch[3] = m->reg[DW_CUR_CLR0];
    m->cur_latch[4] = m->reg[DW_CUR_CLR1];
    m->display.bits = m->compose;
    m->compose_stale = true;
}

// Build the hardware-cursor composite: the frame, with the cursor the
// last frame latched drawn over it
// What the cursor row decoder reads: the definition in VRAM, in the cursor
// engine's own byte order.
typedef struct {
    const uint8_t *vram;
    uint32_t src; // the definition's VRAM offset
    uint32_t swap; // byte-address XOR into the big-endian view
} mach64_cursor_src_t;

// One row of the 2-bit cursor: 0/1 colour, 2 transparent, 3 invert -- the
// DISPLAY_CURSOR_* codes as they are.
static void mach64_cursor_row(const void *ctx, uint32_t row, uint8_t *codes) {
    const mach64_cursor_src_t *c = (const mach64_cursor_src_t *)ctx;
    for (uint32_t col = 0; col < CUR_SIZE; col++) {
        uint8_t byte = c->vram[(c->src + row * CUR_LINE_BYTES + (col >> 2)) ^ c->swap];
        codes[col] = (uint8_t)((byte >> (2u * (col & 3u))) & 3u);
    }
}

static void mach64_compose(mach64_t *m) {
    m->compose_stale = false;
    uint32_t bpp = mach64_bytes_per_pixel(m);
    uint32_t stride = m->display.stride;
    uint32_t height = m->display.height;
    uint32_t width = m->display.width;
    uint8_t *frame = m->vram + m->scan_base;

    // No clamp needed: mach64_update settled this geometry against vram_size
    // through display_set_scanout, and `compose` is vram_size, so the span
    // fits both by construction.
    size_t span = (size_t)stride * height;
    memcpy(m->compose, frame, span);

    // "The mach64 will not display the cursor at all if either the
    // horizontal or vertical cursor position is negative" — the driver
    // saturates the position to zero and moves the offset instead, so a
    // clipped cursor arrives here as a larger CUR_HORZ_VERT_OFF.
    uint32_t px = CUR_POSN_H(m->cur_latch[0]);
    uint32_t py = CUR_POSN_V(m->cur_latch[0]);
    uint32_t ox = CUR_OFF_H(m->cur_latch[1]);
    uint32_t oy = CUR_OFF_V(m->cur_latch[1]);
    uint32_t src = CUR_BASE(m->cur_latch[2]);
    if ((uint64_t)src + CUR_SIZE * CUR_LINE_BYTES > m->vram_size) {
        LOG_OBJ(m->dev->object, 1, "Mach64: hardware cursor definition at $%06X runs past %u MB of VRAM — not drawn",
                src, m->vram_size >> 20);
        return;
    }

    // In a pseudo-colour mode the cursor colours are palette INDICES; in a
    // direct-colour mode they are 24-bit true colour in the upper bits
    // (RRG p. 3-27).
    bool indexed = m->display.format == PIXEL_8BPP;
    uint32_t clr[2] = {indexed ? (m->cur_latch[3] & 0xFFu) : (m->cur_latch[3] >> 8),
                       indexed ? (m->cur_latch[4] & 0xFFu) : (m->cur_latch[4] >> 8)};
    if (m->gp && indexed) {
        // The Rage Pro's integrated DAC overlays the cursor in TRUE colour at
        // every depth — the 24 bits above the index byte.  The ROM's ndrv
        // leaves the index bytes at 0 and 1 (Mac palette white and pale
        // yellow) and the colours at $FFFFFF / $000000, and a real machine
        // shows a black-outlined white arrow.  The composite is built in the
        // frame's own depth, so each colour becomes its nearest palette entry.
        for (int k = 0; k < 2; k++)
            clr[k] = display_nearest_index(m->clut_view, m->cur_latch[k ? 4 : 3] >> 8);
    }

    // At 15/16 bpp a direct colour is packed to the frame's own pixel; the
    // 24/32 bpp frame takes the 24 bits as they are.
    if (!indexed && bpp == 2) {
        bool g6 = m->display.format == PIXEL_16BPP_565;
        for (int k = 0; k < 2; k++) {
            uint32_t r = (clr[k] >> 16) & 0xFFu, g = (clr[k] >> 8) & 0xFFu, b = clr[k] & 0xFFu;
            clr[k] = g6 ? display_pack565(r, g, b) : display_pack555(r, g, b);
        }
    }

    // The cursor engine fetches its definition in the chip's own byte order
    // -- the little-endian aperture's -- and VRAM here is held in the
    // big-endian view (gp_aper_map), swapped within each MEM_PIX_WIDTH
    // pixel.  At 8 bpp the two agree; at 32 bpp, read straight, each dword's
    // four bytes of 2-bit pixels come out reversed and the arrow is drawn in
    // shuffled 4-pixel pieces.
    mach64_cursor_src_t cur = {.vram = m->vram, .src = src, .swap = m->gp ? mach64_aper_swap(m) : 0};
    display_cursor_overlay(m->compose, stride, width, height, bpp, px, py, ox, oy, CUR_SIZE, mach64_cursor_row, &cur,
                           clr);
}

static void mach64_update(mach64_t *m) {
    if (!m->blank)
        return; // registers poked before the buffers exist

    uint32_t bpp = mach64_bytes_per_pixel(m);
    uint32_t width = (((m->reg[DW_CRTC_H_TOTAL_DISP] >> 16) & 0xFFu) + 1u) * 8u;
    uint32_t height = ((m->reg[DW_CRTC_V_TOTAL_DISP] >> 16) & 0x7FFu) + 1u;
    uint32_t pitch_chars = (m->reg[DW_CRTC_OFF_PITCH] >> 22) & 0x3FFu;
    uint32_t stride = pitch_chars * 8u * bpp;
    uint32_t base = (m->reg[DW_CRTC_OFF_PITCH] & 0xFFFFFu) * 8u;

    pixel_format_t format = PIXEL_8BPP;
    switch (mach64_pix_width(m)) {
    case CRTC_PIX_8BPP:
        format = PIXEL_8BPP;
        break;
    case CRTC_PIX_15BPP:
        format = PIXEL_16BPP_555; // the Mac "thousands of colours" mode
        break;
    case CRTC_PIX_32BPP:
        format = PIXEL_32BPP_XRGB;
        break;
    case CRTC_PIX_24BPP:
        // Packed 24 bpp: three bytes a pixel, which no pixel_format_t
        // describes, so the raster is not presented (the screen blanks) --
        // as the Rage 128 does.  Mac drivers use 32 bpp (code 6).
        if (!m->pix_width_warned) {
            m->pix_width_warned = true;
            LOG_OBJ(m->dev->object, 1, "Mach64: packed 24 bpp is not presented; the screen blanks");
        }
        break;
    case CRTC_PIX_16BPP:
        // 5,6,5.  Mac OS never selects it, but the depth is real on this
        // chip and PIXEL_16BPP_565 exists now (added for the Voodoo2).
        format = PIXEL_16BPP_565;
        break;
    case 0:
        // The power-on state: nothing is programmed yet, so there is no
        // mode to derive and nothing has gone wrong.  Present the black
        // stub (the geometry brought within what it holds) and say nothing
        // — a cold boot passes through here.
        display_set_scanout(&m->display, NULL, 0, 0, m->display.stride, m->display.width, m->display.height, m->blank,
                            m->blank_size);
        return;
    default:
        // 4 bpp, or a reserved encoding.  Same rule as 5,6,5 above.
        if (!m->pix_width_warned) {
            m->pix_width_warned = true;
            LOG_OBJ(m->dev->object, 1,
                    "Mach64: CRTC_PIX_WIDTH = %u is not a depth this model renders — keeping the previous mode",
                    mach64_pix_width(m));
        }
        return;
    }

    if (width == 0 || width > 2048u || height == 0 || height > 1536u) {
        LOG_OBJ(m->dev->object, 1, "Mach64: implausible CRTC geometry %ux%u — blanking", width, height);
        width = 640;
        height = 480;
        stride = 0;
    }

    m->display.format = format;
    m->display.par_w = 0;
    m->display.par_h = 0;

    // Blanked when the CRTC is held in reset, when the raster is disabled, or
    // when no pitch has been programmed -- nothing sane is being scanned in
    // any of those cases.
    //
    // On the Rage Pro the raster is gated by CRTC_EXT_DISP_EN instead of
    // CRTC_EN.  The ATI FCode in the beige G3's ROM pulses CRTC_EN
    // ($01000200 -> $03000200 -> $01000200: a CRTC reset strobe) and leaves
    // it clear, and the real machine shows its Open Firmware console on
    // this chip with exactly that value; the Mac OS ndrv later sets both.
    bool on = m->gp ? (m->reg[DW_CRTC_GEN_CNTL] & CRTC_EXT_DISP_EN) != 0 : (m->reg[DW_CRTC_GEN_CNTL] & CRTC_EN) != 0;
    bool blanked =
        !on || (m->reg[DW_CRTC_GEN_CNTL] & CRTC_DISPLAY_DIS) || stride == 0 || mach64_pix_width(m) == CRTC_PIX_24BPP;

    // A scan that runs off the end of VRAM blanks too -- and the geometry and
    // the buffer are settled TOGETHER.  CRTC_PITCH reaches 32,736 and height
    // reaches 1,536, so the advertised span reaches ~50 MB; clamping only the
    // MEMSET to vram_size would leave display.stride x height at the large
    // value over a vram_size buffer, and every consumer would still read what
    // the producer advertised.  display_set_scanout decides both, and
    // a refused descriptor falls back to a raster the blank buffer can
    // actually serve.
    display_set_scanout(&m->display, blanked ? NULL : m->vram, m->vram_size, base, stride ? stride : width * bpp, width,
                        height, m->blank, m->blank_size);
    blanked = m->display.bits == m->blank;
    m->scan_base = base;
    m->scan_blanked = blanked;
    mach64_present(m);

    if (format == PIXEL_8BPP) {
        mach64_refresh_clut(m);
    } else {
        m->display.clut = NULL;
        m->display.clut_len = 0;
    }
    m->display.shape_dirty = true;
    display_mark_dirty(&m->display);
    LOG_OBJ(m->dev->object, 2, "Mach64: mode: %ux%u %u bpp stride=%u base=$%06X%s", width, height, bpp * 8u,
            m->display.stride, base, blanked ? " BLANKED" : "");
}

static display_t *mach64_display(pci_device_t *dev) {
    mach64_t *m = (mach64_t *)dev->priv;
    if (!m || !m->blank)
        return NULL;
    return &m->display;
}

// The guest physical address of the first displayed byte: the aperture's
// BAR0 base plus the CRTC scan offset.  The GX's aperture repeats through the
// BAR, so its first copy is the address; the Rage Pro's lower 8 MB swaps bytes
// within a pixel, so its address is the big-endian aperture at +8 MB, where
// VRAM reads in the order the CRTC scans it.  0 while blanked, or with no
// aperture decoded.
static uint64_t mach64_fb_base(pci_device_t *dev) {
    mach64_t *m = (mach64_t *)dev->priv;
    if (!m || m->scan_blanked || !pci_cfg_bar_enabled(dev, MACH64_BAR_APER))
        return 0;
    if (!m->gp && !mach64_aperture_size(m))
        return 0; // CFG_MEM_AP_SIZE = 0: VRAM is not in the BAR at all
    uint64_t aper = pci_cfg_bar_base(dev, MACH64_BAR_APER) + (m->gp ? MACH64_APER_8MB : 0u);
    return aper + m->scan_base;
}

// The VRAM a power cycle loses (the bus default, card_slots_power_cycle).
static size_t mach64_vram(pci_device_t *dev, uint8_t **base) {
    mach64_t *m = (mach64_t *)dev->priv;
    *base = m ? m->vram : NULL;
    return m ? m->vram_size : 0;
}

// ============================================================
// The vertical-blank interrupt
// ============================================================
//
// The ndrv installs a VBL service through VSLNewInterruptService, so
// CRTC_INT_CNTL's enable/acknowledge must work and the slot's strapped
// INTA-D line must reach Grand Central 23.  The line is LEVEL-sensitive and
// is held until the driver acknowledges: a driver that services its VBL
// from an interrupt handler needs the source still asserted when the
// kernel samples it, or the handler never runs and the cursor task chain
// starves.  (That exact failure is what the Control VBL investigation
// chased on line 26.)

static void mach64_irq_sync(mach64_t *m) {
    bool want = CRTC_INT_ENABLE_FOR(m->reg[DW_CRTC_INT_CNTL]);
    if (want == m->irq_active)
        return;
    m->irq_active = want;
    if (want)
        pci_assert_irq(m->dev);
    else
        pci_deassert_irq(m->dev);
}

static void mach64_on_vbl(pci_device_t *dev, config_t *cfg) {
    (void)cfg;
    mach64_t *m = (mach64_t *)dev->priv;
    if (!m || !m->blank)
        return;
    // The cursor moves by a register write with no CRTC involvement, so the
    // composite has to be rebuilt per frame rather than only on a mode set.
    // Guest stores into live VRAM shown are tracked (display.h); a new
    // scanout pointer or a composite (rebuilt) is a changed frame.
    const uint8_t *was = m->display.bits;
    mach64_present(m);
    if (m->display.bits != was || m->display.bits == m->compose)
        display_mark_dirty(&m->display);
    if (m->clut_dirty) {
        m->clut_dirty = false;
        if (mach64_pix_width(m) == CRTC_PIX_8BPP)
            mach64_refresh_clut(m);
    }
    if (m->reg[DW_CRTC_INT_CNTL] & CRTC_VBLANK_INT_EN) {
        m->reg[DW_CRTC_INT_CNTL] |= CRTC_VBLANK_INT;
        mach64_irq_sync(m);
    }
}

// ============================================================
// The PCI face
// ============================================================

static const pci_config_decl_t mach64gx_decl = {
    .vendor_id = MACH64_VENDOR_ID,
    .device_id = MACH64_DEVICE_ID,
    .revision = MACH64_REVISION,
    .class_code = MACH64_CLASS,
    .header_type = 0x00u,
    .interrupt_pin = 1, // INTA; the slots strap INTA-D together
    // Open Firmware sets memory space, and the ndrv rewrites the command
    // register at run time through ExpMgrConfigWriteLong, so it must stay
    // writable after the firmware is done.  I/O space is writable because
    // the card's own FCode turns its sparse register file on and off there
    // — it sets bit 0 before touching CONFIG_CNTL and clears it again on
    // the way out.
    .command_writable = PCI_CMD_IO_SPACE | PCI_CMD_MEM_SPACE | PCI_CMD_MASTER,
    // Medium DEVSEL (bits 10:9 = 01), which Open Firmware publishes as the
    // node's `devsel-speed` property.  Apple's dump of a real card in a
    // real 9500 reports 1; the generic header would otherwise say "fast".
    .status_reset = 0x0200u,
    .bar = {[MACH64_BAR_APER] = {.size = MACH64_APER_SIZE, .kind = PCI_BAR_MEM}},
    .rom_size = MACH64_ROM_SIZE,
};

static const char *mach64_name(const pci_device_t *dev) {
    const mach64_t *m = (const mach64_t *)dev->priv;
    return (m && m->gp) ? "ATI 3D Rage Pro" : "ATI Mach64 GX";
}

// The Rage Pro header (config $00-$3F).  BAR0 16 MB (the two 8 MB
// apertures, register blocks in the last 2 KB of the lower one), BAR1 the
// 256-byte block-decoded I/O file (Open Firmware 2.4 does not assign it),
// BAR2 the 4 KB register aperture.  No expansion ROM: on the beige G3 the
// chip's FCode and ndrv are in the Mac ROM.  Status: medium DEVSEL and
// fast back-to-back capable, which Open Firmware publishes as
// `devsel-speed 1` and `fast-back-to-back`, beside `min-grant 8`.
#define RAGEPRO_DECL(rev)                                                                                              \
    {                                                                                                                  \
        .vendor_id = MACH64_VENDOR_ID,                                                                                 \
        .device_id = RAGEPRO_DEVICE_ID,                                                                                \
        .revision = rev,                                                                                               \
        .class_code = MACH64_CLASS,                                                                                    \
        .header_type = 0x00u,                                                                                          \
        .interrupt_pin = 1,                                                                                            \
        .command_writable = PCI_CMD_IO_SPACE | PCI_CMD_MEM_SPACE | PCI_CMD_MASTER | 0x0080u,                           \
        .status_reset = 0x0280u,                                                                                       \
        .min_gnt = 8,                                                                                                  \
        .bar = {[MACH64_BAR_APER] = {.size = MACH64_APER_SIZE, .kind = PCI_BAR_MEM},                                   \
                [RAGEPRO_BAR_IO] = {.size = RAGEPRO_IO_SIZE, .kind = PCI_BAR_IO},                                      \
                [RAGEPRO_BAR_AUX] = {.size = RAGEPRO_AUX_SIZE, .kind = PCI_BAR_MEM}},                                  \
        .rom_size = 0,                                                                                                 \
}
const pci_config_decl_t ragepro_decl = RAGEPRO_DECL(RAGEPRO_REVISION_TURBO);
const pci_config_decl_t ragepro_pro_decl = RAGEPRO_DECL(RAGEPRO_REVISION_PRO);

// PCI RST#: the chip returns to its power-on straps.  VRAM survives, as
// real DRAM does across a warm restart.
void mach64_reset(pci_device_t *dev, config_t *cfg) {
    (void)cfg;
    mach64_t *m = (mach64_t *)dev->priv;
    memset(m->reg, 0, sizeof(m->reg));
    // Power-on strap values.  CONFIG_STAT0: PCI bus type (2:0 = 0),
    // enhanced VRAM (5:3 = 5), VGA enabled (bit 23), chip enabled (bit 25).
    // CFG_INIT_DAC_TYPE (11:9) has no IBM RGB514 encoding — see the read
    // path — so it is strapped to a plausible value and logged, not faked
    // into something the manual does not define.
    m->reg[DW_CONFIG_STAT0] = (5u << 3) | (1u << 23) | (1u << 25);
    m->reg[DW_MEM_CNTL] = mach64_mem_size_code(m);
    if (m->gp) {
        // The Rage Pro's straps: SGRAM (type 5), as a real Rev C reports.
        m->reg[DW_CONFIG_STAT0] = RAGEPRO_CONFIG_STAT0;
        memset(m->reg1, 0, sizeof(m->reg1));
        memset(m->pll, 0, sizeof(m->pll));
        m->pll[2] = 0x36; // PLL_REF_DIV reset default (PRG Appendix F)
        m->pll[4] = 0x97; // MCLK_FB_DIV reset default ("40 MHz")
    }
    m->mon_id_dir = 0;
    m->mon_id_out = 7;
    m->sense_seen = false;
    m->sense_primary = 0;
    m->sense_ext = 0;
    m->dac_index = 0;
    m->dac_index_lo = 0;
    m->dac_pixel_mask = 0xFFu;
    ramdac_seq_init(&m->pal, 0);
    memset(m->dac_indexed, 0, sizeof(m->dac_indexed));
    m->dac_indexed[0x01] = 0x01; // RGB514 ID register reset value
    memset(m->clut, 0, sizeof(m->clut));
    m->aperture_warned = false;
    m->host_blit_warned = false;
    m->mix_warned = false;
    m->bres_warned = false;
    m->pix_width_warned = false;
    m->host_op.active = false;
    // The scissor powers up wide open, so an operation from a driver that
    // never programs it is not clipped to a single pixel at the origin.
    m->reg[DW_SC_RIGHT] = 0xFFFFu;
    m->reg[DW_SC_BOTTOM] = 0xFFFFu;
    m->reg[DW_DP_WRITE_MSK] = 0xFFFFFFFFu;
    if (m->irq_active) {
        m->irq_active = false;
        pci_deassert_irq(dev);
    }
    mach64_update(m);
}

static void mach64_teardown(pci_device_t *dev, config_t *cfg) {
    (void)cfg;
    mach64_t *m = (mach64_t *)dev->priv;
    if (!m)
        return;
    free(m->vram);
    free(m->blank);
    free(m->compose); // `m` itself is the bus's (priv_size)
}

// ============================================================
// Checkpoints
// ============================================================
// The generic header (command, BARs, the ROM BAR, $3C) is saved by
// pci_checkpoint_save, and pci_device_regions_changed() replays the decode
// on restore.  What belongs to the chip is saved here, VRAM last — the
// control.c tail-blob shape.  The ROM image is deliberately NOT saved: it
// is provisioned content, re-resolved from the offer registry on restore,
// exactly as vROMs are.

typedef struct mach64_ckpt {
    uint32_t reg[MACH64_NUM_REGS];
    uint32_t io_base;
    uint32_t vram_size;
    uint8_t mon_id_dir, mon_id_out, sense_primary, sense_ext;
    uint8_t sense_seen;
    uint16_t dac_index;
    uint8_t dac_index_lo, dac_pixel_mask;
    ramdac_seq_t pal;
    uint8_t dac_indexed[0x500];
    uint8_t clut[256][3];
    uint32_t reg1[256]; // Rage Pro block 1
    uint8_t pll[64]; // Rage Pro PLL file
    // A host-data operation fed partway: without it the rest of the glyph or
    // image the guest goes on writing to HOST_DATA is dropped.
    uint8_t host_active;
    uint32_t host_x0, host_y0, host_w, host_h, host_col, host_row, host_pixel;
} mach64_ckpt_t;

// The fields staged through mach64_ckpt_t, one list for both directions
// (checkpoint.h, "Staging structs").  vram_size is not among them: the save
// records it and the restore resizes to it, below.
#define MACH64_STAGE_FIELDS(OP, c, m)                                                                                  \
    OP((c)->reg, (m)->reg);                                                                                            \
    OP((c)->io_base, (m)->io_base);                                                                                    \
    OP((c)->mon_id_dir, (m)->mon_id_dir);                                                                              \
    OP((c)->mon_id_out, (m)->mon_id_out);                                                                              \
    OP((c)->sense_primary, (m)->sense_primary);                                                                        \
    OP((c)->sense_ext, (m)->sense_ext);                                                                                \
    OP##_BOOL((c)->sense_seen, (m)->sense_seen);                                                                       \
    OP((c)->dac_index, (m)->dac_index);                                                                                \
    OP((c)->dac_index_lo, (m)->dac_index_lo);                                                                          \
    OP((c)->dac_pixel_mask, (m)->dac_pixel_mask);                                                                      \
    OP((c)->pal, (m)->pal);                                                                                            \
    OP((c)->dac_indexed, (m)->dac_indexed);                                                                            \
    OP((c)->clut, (m)->clut);                                                                                          \
    OP((c)->reg1, (m)->reg1);                                                                                          \
    OP((c)->pll, (m)->pll);                                                                                            \
    OP##_BOOL((c)->host_active, (m)->host_op.active);                                                                  \
    OP((c)->host_x0, (m)->host_op.x0);                                                                                 \
    OP((c)->host_y0, (m)->host_op.y0);                                                                                 \
    OP((c)->host_w, (m)->host_op.w);                                                                                   \
    OP((c)->host_h, (m)->host_op.h);                                                                                   \
    OP((c)->host_col, (m)->host_op.col);                                                                               \
    OP((c)->host_row, (m)->host_op.row);                                                                               \
    OP((c)->host_pixel, (m)->host_op.pixel)

static void mach64_checkpoint_save(pci_device_t *dev, checkpoint_t *cp) {
    mach64_t *m = (mach64_t *)dev->priv;
    mach64_ckpt_t c;
    memset(&c, 0, sizeof(c));
    MACH64_STAGE_FIELDS(CP_STAGE_OUT, &c, m);
    c.vram_size = m->vram_size;
    system_write_checkpoint_data(cp, &c, sizeof(c));
    system_write_checkpoint_data(cp, m->vram, m->vram_size);
}

static void mach64_checkpoint_restore(pci_device_t *dev, checkpoint_t *cp) {
    mach64_t *m = (mach64_t *)dev->priv;
    mach64_ckpt_t c;
    system_read_checkpoint_data(cp, &c, sizeof(c));
    MACH64_STAGE_FIELDS(CP_STAGE_IN, &c, m);
    // The VRAM size is a construction parameter (the card's `vram=` option,
    // from the description): a block from a card of another size is not this
    // card's, and the restore fails -- nothing is resized to fit it.
    if (c.vram_size != m->vram_size) {
        LOG_OBJ(m->dev->object, 0, "Mach64: restore: checkpoint VRAM is %u bytes, this card has %u", c.vram_size,
                m->vram_size);
        checkpoint_set_error(cp);
        return;
    }
    system_read_checkpoint_data(cp, m->vram, m->vram_size);
    // The card's own derived views, from what was just read
    mach64_refresh_clut(m);
    mach64_update(m);
    // Its interrupt line's level, restored silently from the registers that
    // drive it: the interrupt controller holds its own copy of the source
    m->irq_active = CRTC_INT_ENABLE_FOR(m->reg[DW_CRTC_INT_CNTL]);
}

static const pci_device_ops_t mach64_ops = {
    .teardown = mach64_teardown,
    .reset = mach64_reset,
    .name = mach64_name,
    .display = mach64_display,
    .fb_base = mach64_fb_base,
    .vram = mach64_vram,
    .on_vbl = mach64_on_vbl,
    .checkpoint_save = mach64_checkpoint_save,
    .checkpoint_restore = mach64_checkpoint_restore,
};

const pci_device_ops_t ragepro_ops = {
    .teardown = mach64_teardown,
    .reset = mach64_reset,
    .name = mach64_name,
    .display = mach64_display,
    .fb_base = mach64_fb_base,
    .vram = mach64_vram,
    .on_vbl = mach64_on_vbl,
    .checkpoint_save = mach64_checkpoint_save,
    .checkpoint_restore = mach64_checkpoint_restore,
};

// ============================================================
// Options
// ============================================================
// Checked by the generic layer against the advertised values before the boot
// begins; the factory reads them from its slot's entry.

// What a frontend may offer.  The monitor is not an option: it is the slot
// entry's monitor (a configuration's displays.<slot>.monitor), checked
// against mach64_monitors, and the card senses it over the DAC's ID pins
// (mach64_sense_step).  VRAM is a real, physical choice: the 109-31600-00
// expansion module.
static const char *const mach64_vram_values[] = {"2m", "4m", NULL};
static const char *const mach64_vram_labels[] = {"2 MB", "4 MB (expansion module)", NULL};
static const uint32_t mach64_vram_sizes[] = {MACH64_VRAM_2MB, MACH64_VRAM_4MB}; // 4m: the 109-31600-00 module
static const pci_card_option_t mach64_options[] = {
    {.key = "vram",
     .label = "Video memory",
     .values = mach64_vram_values,
     .labels = mach64_vram_labels,
     .payloads = mach64_vram_sizes,
     .default_value = "2m"},
    {.key = NULL},
};

// ============================================================
// The object model — <bridge>.slot[N].card.*
// ============================================================

static mach64_t *node_card(struct object *self) {
    return (mach64_t *)object_data(self);
}

static DEF_GETTER(mon_attr_id) {
    mach64_t *c = node_card(self);
    return val_str(!c ? "" : c->mon ? c->mon->id : MONITOR_NONE);
}
static DEF_GETTER(mon_attr_primary) {
    mach64_t *c = node_card(self);
    return val_uint(1, c ? c->mon_primary : 7);
}
static const member_t monitor_members[] = {
    {.kind = MK_ATTR,
     .name = "id",
     .doc = "Strapped monitor id (see catalog.profile for the card's list)",
     .attr = {.type = VK_STRING, .get = mon_attr_id}                                            },
    {.kind = MK_ATTR,
     .name = "sense_code",
     .doc = "The monitor's 3-bit primary sense code",
     .attr = {.type = VK_UINT, .get = mon_attr_primary}                                         },
    {.kind = MK_ATTR,
     .name = "probed",
     .doc = "True once the guest has driven the monitor-ID pins",
     .attr = {.type = VK_BOOL, OBJ_BOOL_GET(mach64_t, sense_seen)}                              },
    {.kind = MK_ATTR,
     .name = "sensed_primary",
     .doc = "The primary code the guest actually read back",
     .attr = {.type = VK_UINT, OBJ_U8_GET(mach64_t, sense_primary)}                             },
    {.kind = MK_ATTR,
     .name = "sensed_extended",
     .doc = "The 6-bit extended code the guest's four-step walk assembled",
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, OBJ_U8_GET(mach64_t, sense_ext)}},
};
static const class_desc_t mach64_monitor_class = {.name = "mach64_monitor",
                                                  .members = monitor_members,
                                                  .n_members = sizeof(monitor_members) / sizeof(monitor_members[0])};

static DEF_GETTER(regs_attr_chip_id) {
    mach64_t *c = node_card(self);
    return val_uint(4, c && c->gp ? ragepro_chip_id(c) : MACH64_CHIP_ID); // what CONFIG_CHIP_ID reads
}
static DEF_GETTER(regs_attr_aperture) {
    mach64_t *c = node_card(self);
    return val_uint(4, c ? mach64_aperture_size(c) : 0);
}
static DEF_GETTER(regs_attr_dac_cntl) {
    mach64_t *c = node_card(self);
    return val_uint(4, c ? mach64_reg_read(c, DW_DAC_CNTL, true) : 0);
}
static DEF_METHOD(regs_method_read) {
    mach64_t *c = node_card(self);
    int64_t dw = argv[0].i;
    if (!c || dw < 0 || dw >= MACH64_NUM_REGS)
        return val_err("regs.read: dword index must be 0..$%X (or $%X for CONFIG_CNTL)", MACH64_NUM_REGS - 2,
                       DW_CONFIG_CNTL);
    return val_uint(4, mach64_reg_read(c, (int)dw, true));
}

static const arg_decl_t regs_read_arg[] = {
    {.name = "dword", .kind = VK_INT, .doc = "Register DWORD offset (ATI RRG chapter 2)"},
};

static const member_t regs_members[] = {
    {.kind = MK_ATTR,
     .name = "chip_id",
     .doc = "CONFIG_CHIP_ID: 'GX', class 0, revision 2 (GX-2)",
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, .get = regs_attr_chip_id}                    },
    {.kind = MK_ATTR,
     .name = "config_cntl",
     .doc = "CONFIG_CNTL (I/O only): aperture size, location and VGA disable",
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, OBJ_U32_GET(mach64_t, reg[DW_CONFIG_CNTL])}  },
    {.kind = MK_ATTR,
     .name = "aperture_size",
     .doc = "Bytes of BAR0 the aperture currently covers (0 = disabled)",
     .attr = {.type = VK_UINT, .get = regs_attr_aperture}                                                    },
    {.kind = MK_ATTR,
     .name = "vram_size",
     .doc = "Bytes of video memory on this card",
     .attr = {.type = VK_UINT, OBJ_U32_GET(mach64_t, vram_size)}                                             },
    {.kind = MK_ATTR,
     .name = "crtc_gen_cntl",
     .doc = "CRTC_GEN_CNTL: pixel width, extended-display and CRTC enables",
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, OBJ_U32_GET(mach64_t, reg[DW_CRTC_GEN_CNTL])}},
    {.kind = MK_ATTR,
     .name = "mem_cntl",
     .doc = "MEM_CNTL: MEM_SIZE in bits 2:0",
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, OBJ_U32_GET(mach64_t, reg[DW_MEM_CNTL])}     },
    {.kind = MK_ATTR,
     .name = "dac_cntl",
     .doc = "DAC_CNTL, monitor-ID pins read live in bits 26:24",
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, .get = regs_attr_dac_cntl}                   },
    {.kind = MK_METHOD,
     .name = "read",
     .doc = "Read any register by its DWORD offset",
     .method = {.args = regs_read_arg, .nargs = 1, .result = VK_UINT, .fn = regs_method_read}                },
};
static const class_desc_t mach64_regs_class = {
    .name = "mach64_regs", .members = regs_members, .n_members = sizeof(regs_members) / sizeof(regs_members[0])};

static DEF_METHOD(dac_method_read) {
    mach64_t *c = node_card(self);
    int64_t idx = argv[0].i;
    if (!c || idx < 0 || idx >= (int64_t)sizeof(c->dac_indexed))
        return val_err("dac.read: index must be 0..$4FF");
    return val_uint(1, c->dac_indexed[idx]);
}

static const arg_decl_t dac_read_arg[] = {
    {.name = "index", .kind = VK_INT, .doc = "RGB514 indexed register ($00-$4FF)"},
};

static const member_t dac_members[] = {
    {.kind = MK_ATTR,
     .name = "index",
     .doc = "The RGB514's 16-bit indexed-register pointer",
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, OBJ_U16_GET(mach64_t, dac_index)}       },
    {.kind = MK_ATTR,
     .name = "pixel_format",
     .doc = "Indexed $0A Pixel Format (3 = 8 bpp, 4 = 15/16, 5 = 24, 6 = 32)",
     .attr = {.type = VK_UINT, OBJ_U8_GET(mach64_t, dac_indexed[0x0A])}                                 },
    {.kind = MK_ATTR,
     .name = "misc_control_2",
     .doc = "Indexed $71: pixel-clock select, colour resolution, port select",
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, OBJ_U8_GET(mach64_t, dac_indexed[0x71])}},
    {.kind = MK_ATTR,
     .name = "pixel_mask",
     .doc = "The RS 010 pixel mask ($FF = no masking)",
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, OBJ_U8_GET(mach64_t, dac_pixel_mask)}   },
    {.kind = MK_METHOD,
     .name = "read",
     .doc = "Read an RGB514 indexed register",
     .method = {.args = dac_read_arg, .nargs = 1, .result = VK_UINT, .fn = dac_method_read}             },
};
static const class_desc_t mach64_dac_class = {
    .name = "dac", .members = dac_members, .n_members = sizeof(dac_members) / sizeof(dac_members[0])};

// The card's views (card_view.h).  The framebuffer node is the generic
// layer's (the card's object, pci_class.c), with its base from mach64_fb_base.
// The Mach64 GX's DAC is the IBM RGB514, the Rage Pro's its integrated one.
static const card_view_t mach64_gx_views[] = {
    {.name = "monitor", .cls = &mach64_monitor_class, .label = "Monitor", .order = 20},
    {.name = "regs", .cls = &mach64_regs_class, .label = "Registers", .order = 30, .advanced = true},
    {.name = "dac", .cls = &mach64_dac_class, .label = "RAMDAC (IBM RGB514)", .order = 40, .advanced = true},
    {0},
};
const card_view_t ragepro_views[] = {
    {.name = "monitor", .cls = &mach64_monitor_class, .label = "Monitor", .order = 20},
    {.name = "regs", .cls = &mach64_regs_class, .label = "Registers", .order = 30, .advanced = true},
    {.name = "dac", .cls = &mach64_dac_class, .label = "Palette DAC (integrated)", .order = 40, .advanced = true},
    {0},
};

// ============================================================
// The factory and the card kind
// ============================================================

// The card's register faces.  One table each serves every instance: the
// card is passed beside it at every mapping.
MEMORY_IFACE(io); // the sparse I/O face
const memory_interface_t mach64_aper_iface = {MEMORY_IFACE_FIELDS(aper)}; // BAR0: framebuffer + the register alias

// Strap the monitor the slot entry plugs in (the bus made it definite; ""
// is the first row, as for a bare card): its primary and extended codes.
void mach64_strap_monitor(mach64_t *m, const slot_opts_t *opts) {
    m->mon = card_monitor_row(mach64_monitors, opts ? opts->monitor : "");
    display_set_monitor(&m->display, m->mon ? m->mon->monitor : NULL);
    m->mon_primary = m->mon ? m->mon->sense_code : 7u;
    m->mon_ext = card_monitor_ext_sense(m->mon);
}

// The bus has allocated `dev` and its mach64_t and reset the header.
static int mach64_init(pci_device_t *dev, config_t *cfg, const rom_image_t *rom, const slot_opts_t *opts) {
    mach64_t *m = (mach64_t *)dev->priv;
    m->dev = dev;
    m->cfg = cfg;
    m->io_base = MACH64_IO_BASE_DEFAULT;

    // The expansion ROM the card runs is the bus's (requires_prom): resolved
    // before this hook and kept as dev->rom, with the bus's default
    // ROM-BAR face over it.
    size_t prom_size = rom ? rom->size : 0;

    m->vram_size = pci_card_option_payload(mach64_options, opts, "vram", MACH64_VRAM_2MB);
    m->vram = (uint8_t *)calloc(1, m->vram_size);
    m->display.cpu_mem = m->vram; // CPU stores into it are tracked (display.h)
    m->display.cpu_mem_size = m->vram_size;
    m->blank_size = m->vram_size < MACH64_BLANK_MAX ? m->vram_size : MACH64_BLANK_MAX;
    m->blank = (uint8_t *)calloc(1, m->blank_size);
    m->compose = (uint8_t *)calloc(1, m->vram_size);
    if (!m->vram || !m->blank || !m->compose) {
        free(m->vram);
        free(m->blank);
        free(m->compose);
        return -EINVAL;
    }

    mach64_strap_monitor(m, opts);

    mach64_reset(dev, cfg);

    pci_bar_backing_iface(dev, MACH64_BAR_APER, &mach64_aper_iface, m);
    pci_bar_backing_host(dev, MACH64_BAR_APER, mach64_aper_host_page);
    // The sparse I/O register file: not a BAR, a strapped decode.  Only
    // addresses congruent to the strapped base modulo 1024 are ours.
    pci_device_add_fixed_region(dev, PCI_SPACE_IO, 0, MACH64_IO_SPAN, MACH64_IO_MATCH_MASK, m->io_base, &io_iface, m);

    LOG_OBJ(dev->object, 2,
            "Mach64: seated in slot %d: %u MB VRAM, monitor '%s' (primary sense %u), %zu-byte expansion ROM",
            dev->slot_index, m->vram_size >> 20, m->mon ? m->mon->id : MONITOR_NONE, m->mon_primary, prom_size);
    return 0;
}

const pci_card_kind_t mach64_gx_kind = {
    .id = "mach64_gx",
    .display_name = "Apple Accelerated PCI Graphics Card",
    .attach = PCI_ATTACH_PCI,
    .requires_prom = true,
    .card_class = "display",
    .monitors = mach64_monitors,
    .ops = &mach64_ops,
    .decl = &mach64gx_decl,
    .priv_size = sizeof(mach64_t),
    .init = mach64_init,
    .options = mach64_options,
    .views = mach64_gx_views,
};

// ============================================================
