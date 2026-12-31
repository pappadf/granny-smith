// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// mach64_priv.h
// The mach64 family's shared core, as its files see it: the register file,
// the device state, and the seams between the core (mach64gx.c: the two
// register faces, monitor sense, the aperture, scanout, the VBL, the PCI
// face, checkpoints and the GX card kind), the draw engine
// (mach64_engine.c), the IBM RGB514 RAMDAC (rgb514.c) and the Rage Pro
// personality (ragepro.c: its block-0 differences, its register aperture
// and I/O face, its card kind).

#ifndef MACH64_PRIV_H
#define MACH64_PRIV_H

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
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MACH64_LE32(x) __builtin_bswap32((uint32_t)(x))

// ============================================================
// Identity and geometry
// ============================================================

#define MACH64_VENDOR_ID 0x1002u
#define MACH64_DEVICE_ID 0x4758u // 'GX'
// GX-2.  Not cosmetic: DAC_MON_ID_STATE / _DIR exist on the GX-2 and later
// rows of the manual's bit chart and NOT on GX-0/GX-1, so a card reporting
// an earlier revision sends the FCode down a path where it never senses a
// monitor.  Apple's own dump reports `revision-id 00000002`.
#define MACH64_REVISION 0x02u
#define MACH64_CLASS    0x030000u // display / VGA-compatible / no prog-if

// The Rage Pro as soldered to the beige Power Macintosh G3 (Rev B/C boards):
// PCI $1002:$4750, revision $7C on the Rev C board (ragepro.h).
// CONFIG_CHIP_ID repeats the device ID and revision (ragepro_chip_id); CONFIG_STAT0 = $0080001D (SGRAM, type 5) and
// CONFIG_CNTL = $2042 (a 2 x 8 MB aperture, its location fixed by the BAR) are the values a real Rev C machine reports.
#define RAGEPRO_DEVICE_ID    0x4750u
#define RAGEPRO_CONFIG_STAT0 0x0080001Du
#define RAGEPRO_CONFIG_CNTL  0x00002042u
#define GUI_STAT_FIFO_FREE   32u // GUI_STAT FIFO_CNT with the command FIFO empty
#define RAGEPRO_BAR_IO       1 // config $14 — 256 B of block-decoded I/O
#define RAGEPRO_BAR_AUX      2 // config $18 — the 4 KB register aperture
#define RAGEPRO_IO_SIZE      0x100u
#define RAGEPRO_AUX_SIZE     0x1000u
#define RAGEPRO_BLOCK1_OFF   0x7FF800u // block 1 in the little-endian aperture

#define MACH64_BAR_APER  0 // config $10 — the 16 MB aperture BAR
#define MACH64_APER_SIZE 0x1000000u // 16 MB, what the card's `reg` declares
#define MACH64_ROM_SIZE  0x8000u // the physical 32 KB chip

// The aperture the FCode selects: 8 MB placed at the assigned BAR0 base,
// with the 1 KB memory-mapped register alias in its last kilobyte.
#define MACH64_APER_8MB       0x800000u
#define MACH64_APER_4MB       0x400000u
#define MACH64_MMIO_OFF_8MB   0x7FFC00u
#define MACH64_MMIO_OFF_4MB   0x3FFC00u
#define MACH64_MMIO_BLOCK_LEN 0x400u

// VRAM: 2 MB soldered (what Apple shipped), 4 MB with the 109-31600-00
// expansion module.
#define MACH64_VRAM_2MB 0x200000u
#define MACH64_VRAM_4MB 0x400000u
#define RAGEPRO_VRAM    0x600000u // the beige G3: 2 MB on board + a 4 MB SO-DIMM

// Sparse I/O decode (RRG ch. 1).  The register file is selected by the top
// six bits of a 16-bit I/O address; the bottom ten are the strapped base.
// The match mask is $3FC, not $3FF: each selected register is 32 bits wide,
// so base+0..base+3 are byte lanes of the same register — and the card's
// own FCode uses them, driving CONFIG_CNTL's upper halfword at $6AEE and
// reading the monitor-sense byte at DAC_CNTL+3 = $62EF.
#define MACH64_IO_BASE_DEFAULT 0x2ECu
#define MACH64_IO_MATCH_MASK   0x3FCu
#define MACH64_IO_SPAN         0x10000u

// ============================================================
// The register file — dword offsets (RRG ch. 2 cross-reference)
// ============================================================
// The memory alias indexes these directly; the I/O face maps its select
// through io_select_to_dword[] below.

#define DW_CRTC_H_TOTAL_DISP     0x00
#define DW_CRTC_H_SYNC_STRT_WID  0x01
#define DW_CRTC_V_TOTAL_DISP     0x02
#define DW_CRTC_V_SYNC_STRT_WID  0x03
#define DW_CRTC_VLINE_CRNT_VLINE 0x04
#define DW_CRTC_OFF_PITCH        0x05
#define DW_CRTC_INT_CNTL         0x06
#define DW_CRTC_GEN_CNTL         0x07
#define DW_OVR_CLR               0x10
#define DW_OVR_WID_LEFT_RIGHT    0x11
#define DW_OVR_WID_TOP_BOTTOM    0x12
// Hardware cursor (PRG, "Hardware Cursor"; RRG pp. 3-27..3-30, 3-57).
// A 64 x 64 block of 2-bit pixels in VRAM: 00 = colour 0, 01 = colour 1,
// 10 = transparent, 11 = complement the pixel underneath.  The pitch is
// ALWAYS 64 pixels — 16 bytes a line — whatever the cursor's real width,
// and the pixels are in Intel order, so the leftmost is the LOW two bits
// of the low byte.  CUR_HORZ_VERT_OFF says where inside that block the
// visible part starts ("offset = 64 - size"), which is also how a cursor
// whose hot spot has gone off the top or left edge is clipped.
#define CUR_POSN_H(v)         ((v) & 0x7FFu) // CUR_HORZ_VERT_POSN bits 10:0
#define CUR_POSN_V(v)         (((v) >> 16) & 0x7FFu) // ...and 26:16
#define CUR_OFF_H(v)          ((v) & 0x3Fu) // CUR_HORZ_VERT_OFF bits 5:0
#define CUR_OFF_V(v)          (((v) >> 16) & 0x3Fu) // ...and 21:16
#define CUR_BASE(v)           (((v) & 0xFFFFFu) * 8u) // CUR_OFFSET: 64-bit words
#define CUR_SIZE              64u
#define CUR_LINE_BYTES        16u
#define GEN_CUR_EN            0x80u // GEN_TEST_CNTL bit 7 (RRG p. 3-57)
#define GEN_GUI_EN            0x100u // GEN_TEST_CNTL bit 8: 0 resets the draw engine (RRG p. 3-57)
#define DW_CUR_CLR0           0x18
#define DW_CUR_CLR1           0x19
#define DW_CUR_OFFSET         0x1A
#define DW_CUR_HORZ_VERT_POSN 0x1B
#define DW_CUR_HORZ_VERT_OFF  0x1C
#define DW_SCRATCH_REG0       0x20
#define DW_SCRATCH_REG1       0x21
#define DW_CLOCK_CNTL         0x24
#define DW_BUS_CNTL           0x28
#define DW_MEM_CNTL           0x2C
#define DW_MEM_VGA_WP_SEL     0x2D
#define DW_MEM_VGA_RP_SEL     0x2E
#define DW_DAC_REGS           0x30
#define DW_DAC_CNTL           0x31
#define DW_GEN_TEST_CNTL      0x34
#define DW_CONFIG_CHIP_ID     0x38
#define DW_CONFIG_STAT0       0x39
#define DW_CONFIG_STAT1       0x3A
#define DW_FIFO_STAT          0xC4
#define DW_GUI_STAT           0xCE

// --- the Rage Pro (mach64 GP) differences in block 0 -----------------------
// The CT-generation parts integrate the DAC and the clock synthesizer and
// move CONFIG_CNTL into the memory-mapped file (ATI, *3D RAGE PRO Register
// Reference* ch. 3; the GX has it on the I/O face only, see DW_CONFIG_CNTL).
#define DW_DSP_CONFIG     0x08
#define DW_DSP_ON_OFF     0x09
#define DW_GP_IO          0x1E
#define DW_GP_IO_CNTL     0x1F
#define DW_EXT_MEM_CNTL   0x2B
#define DW_CONFIG_CNTL_GP 0x37

// BUS_CNTL (RRG p. 36; PRG p. 140).
#define BUS_APER_REG_DIS 0x00000010u // block 0 no longer aliased at the top of BAR0
#define BUS_EXT_REG_EN   0x08000000u // block 1 decoded at BAR0 + 8 MB - 2 KB

// CLOCK_CNTL: the indirect port to the PLL register file.  Byte 1 carries
// PLL_WR_EN (bit 9) and PLL_ADDR (bits 15:10), byte 2 the data.
#define CLOCK_PLL_WR_EN      0x00000200u
#define CLOCK_PLL_ADDR(v)    (((v) >> 10) & 0x3Fu)
#define CLOCK_PLL_DATA_SHIFT 16

// GP_IO: Apple wires the three monitor-sense lines to data bits 13, 12 and
// 8 (A, B, C), with their direction bits 16 higher (1 = output).
#define GPIO_SENSE_A    0x2000u
#define GPIO_SENSE_B    0x1000u
#define GPIO_SENSE_C    0x0100u
#define GPIO_SENSE_MASK (GPIO_SENSE_A | GPIO_SENSE_B | GPIO_SENSE_C)
#define GPIO_DIR_SHIFT  16

// The draw engine occupies dwords $40 and up; its WRITES pass a 16-entry
// command FIFO while everything below $40 is unFIFOed and reads never are
// (PRG, "The Command FIFO").  That documented split is why the model can
// treat < $40 as ordinary registers.
#define DW_DRAW_ENGINE_FIRST 0x40

// --- the draw engine (RRG ch. 2; behaviour per PRG chapters 3-5) -----------
#define DW_DST_OFF_PITCH      0x40
#define DW_DST_X              0x41
#define DW_DST_Y              0x42
#define DW_DST_Y_X            0x43
#define DW_DST_WIDTH          0x44
#define DW_DST_HEIGHT         0x45
#define DW_DST_HEIGHT_WIDTH   0x46
#define DW_DST_X_WIDTH        0x47
#define DW_DST_BRES_LNTH      0x48
#define DW_DST_BRES_ERR       0x49
#define DW_DST_BRES_INC       0x4A
#define DW_DST_BRES_DEC       0x4B
#define DW_DST_CNTL           0x4C
#define DW_SRC_OFF_PITCH      0x60
#define DW_SRC_X              0x61
#define DW_SRC_Y              0x62
#define DW_SRC_Y_X            0x63
#define DW_SRC_WIDTH1         0x64
#define DW_SRC_HEIGHT1        0x65
#define DW_SRC_HEIGHT1_WIDTH1 0x66
#define DW_SRC_X_START        0x67
#define DW_SRC_Y_START        0x68
#define DW_SRC_Y_X_START      0x69
#define DW_SRC_WIDTH2         0x6A
#define DW_SRC_HEIGHT2        0x6B
#define DW_SRC_HEIGHT2_WIDTH2 0x6C
#define DW_SRC_CNTL           0x6D
#define DW_HOST_DATA0         0x80
#define DW_HOST_DATA_LAST     0x8F
#define DW_HOST_CNTL          0x90
#define DW_SC_LEFT            0xA8
#define DW_SC_RIGHT           0xA9
#define DW_SC_LEFT_RIGHT      0xAA
#define DW_SC_TOP             0xAB
#define DW_SC_BOTTOM          0xAC
#define DW_SC_TOP_BOTTOM      0xAD
#define DW_DP_BKGD_CLR        0xB0
#define DW_DP_FRGD_CLR        0xB1
#define DW_DP_WRITE_MSK       0xB2
#define DW_DP_PIX_WIDTH       0xB4
#define DW_DP_MIX             0xB5
#define DW_DP_SRC             0xB6
#define DW_CONTEXT_LOAD_CNTL  0xCB

// DP_SRC: which generator feeds each of the three muxes in the pixel data
// path (RRG p. 3-40).  Every draw operation colour-expands a MONOCHROME
// source into two colour sources: where the mono bit is 1 the foreground
// colour source and foreground mix are used, where it is 0 the background
// pair is (PRG, "Logical Pixel Data Path").
#define DP_BKGD_SRC(v) ((v) & 7u)
#define DP_FRGD_SRC(v) (((v) >> 8) & 7u)
#define DP_MONO_SRC(v) (((v) >> 16) & 3u)

// Colour-source encodings, shared by DP_BKGD_SRC and DP_FRGD_SRC.
#define DP_SRC_BKGD_CLR 0u
#define DP_SRC_FRGD_CLR 1u
#define DP_SRC_HOST     2u
#define DP_SRC_BLIT     3u
#define DP_SRC_PATTERN  4u

// Monochrome-source encodings (a DIFFERENT table — 1 is the pattern here,
// not the foreground colour).
#define DP_MONO_ALWAYS_1 0u
#define DP_MONO_PATTERN  1u
#define DP_MONO_HOST     2u
#define DP_MONO_BLIT     3u

// HOST_CNTL (dword $90): bit 0 byte-aligns 1 bpp host data per row; bit 1
// byte-swaps colour host data for a big-endian host.
#define HOST_CNTL_BIG_ENDIAN_EN 0x2u

// PAT_REG0/PAT_REG1 hold an 8 x 8 monochrome pattern, one bit per pixel.
#define DW_PAT_REG0 0xA0
#define DW_PAT_REG1 0xA1
#define DW_PAT_CNTL 0xA2
// DP_MIX: the raster op the pixel ALU applies, foreground in bits 20:16 and
// background in bits 4:0.  The function table is ATI's own (PRG, "Source
// and Destination Mixing Logic") and is implemented in full by
// mach64_mix() — reading it off the manual mattered, because the driver
// uses function 0 ("not D", an invert) heavily and treating everything as
// "source" painted solid blocks of foreground colour over the desktop.
#define DP_FRGD_MIX(v) (((v) >> 16) & 0x1Fu)
#define DP_BKGD_MIX(v) ((v) & 0x1Fu)
#define DP_MIX_SRC     7u
#define DP_MIX_AVERAGE 0x17u // (D+S) >> 1, with DP_CHAIN_MSK breaking carries

// CLR_CMP_CNTL: a per-pixel comparison that can veto the write.  "If the
// result of the comparison is FALSE, the result of the ALU is written to
// the destination; otherwise the destination data is written" (PRG), so a
// TRUE comparison leaves the pixel alone — which is how a transparent blit
// is expressed.
#define DW_CLR_CMP_CLR   0xC0
#define DW_CLR_CMP_MSK   0xC1
#define DW_CLR_CMP_CNTL  0xC2
#define DW_CONTEXT_MASK  0xC8
#define DW_GUI_TRAJ_CNTL 0xCC

// CONTEXT_LOAD_CNTL fields.  The names and values are ATI's own, from the
// SDK's DEFINES.H (CONTEXT_LOAD $10000, CONTEXT_LOAD_AND_DO_FILL $20000,
// CONTEXT_LOAD_AND_DO_LINE $30000, CONTEXT_CMD_DISABLE $80000000), which
// agrees with the RRG's bit chart on p. 3-15: DIS at 31, CMD at 17:16,
// PTR at 14:0.
#define CTX_CMD(v)       (((v) >> 16) & 3u)
#define CTX_PTR(v)       ((v) & 0x7FFFu)
#define CTX_DISABLE      0x80000000u
#define CTX_CMD_NONE     0u
#define CTX_CMD_LOAD     1u
#define CTX_CMD_FILL     2u
#define CTX_CMD_LINE     3u
#define CTX_BLOCK_DWORDS 64u
#define CLR_CMP_FN(v)    ((v) & 7u)
#define CLR_CMP_FALSE    0u // never veto
#define CLR_CMP_TRUE     1u // always veto
#define CLR_CMP_NE       4u // veto where the pixel differs from CLR_CMP_CLR
#define CLR_CMP_EQ       5u // veto where it matches — the transparent blit
#define CLR_CMP_SRC(v)   (((v) >> 24) & 3u) // 0 = compare the destination
// DST_CNTL / GUI_TRAJ_CNTL trajectory bits.  GUI_TRAJ_CNTL is the combined
// register (RRG p. 3-82) whose low bits ARE DST_CNTL's, which matters
// because a context block carries GUI_TRAJ_CNTL (DWORD $1B) and no
// DST_CNTL entry.  Values are ATI's own, from the SDK's DEFINES.H.
#define DST_X_DIR     0x01u // 1 = left-to-right
#define DST_Y_DIR     0x02u // 1 = top-to-bottom
#define DST_Y_MAJOR   0x04u // Bresenham major axis: 1 = Y
#define DST_LAST_PEL  0x20u // draw the final pixel of a line
#define DST_BRES_SIGN 0x800u // 1 = an error term of 0 counts as negative

// Source-control bits.  They live at bit 0 upward in SRC_CNTL (the SDK's
// SRC_PATTERN_ENABLE etc.) and at bit 16 upward in the combined
// GUI_TRAJ_CNTL, which is the copy a context block carries.
#define SRC_PATT_EN        0x01u
#define SRC_PATT_ROT_EN    0x02u
#define SRC_LINEAR_EN      0x04u
#define GUI_TRAJ_SRC_SHIFT 16

// The four source trajectories, selected by those three bits exactly as
// RRG p. 3-86 tabulates them:
//
//   LINEAR  ROT  PATT   trajectory
//     1      0    0     strictly linear
//     0      0    0     unbounded Y      — the source advances 1:1
//     0      0    1     general pattern  — it wraps every WIDTH1/HEIGHT1
//     0      1    1     general pattern with rotation
typedef enum mach64_traj {
    SRC_TRAJ_UNBOUNDED = 0,
    SRC_TRAJ_LINEAR,
    SRC_TRAJ_PATTERN,
    SRC_TRAJ_PATTERN_ROT,
} mach64_traj_t;

static inline mach64_traj_t mach64_src_traj(uint32_t src_cntl) {
    if (src_cntl & SRC_LINEAR_EN)
        return SRC_TRAJ_LINEAR;
    if (src_cntl & SRC_PATT_ROT_EN)
        return SRC_TRAJ_PATTERN_ROT;
    if (src_cntl & SRC_PATT_EN)
        return SRC_TRAJ_PATTERN;
    return SRC_TRAJ_UNBOUNDED;
}

static inline const char *mach64_traj_name(mach64_traj_t t) {
    switch (t) {
    case SRC_TRAJ_LINEAR:
        return "linear";
    case SRC_TRAJ_PATTERN:
        return "pattern";
    case SRC_TRAJ_PATTERN_ROT:
        return "pattern-rot";
    default:
        return "unbounded";
    }
}

// CONFIG_CNTL has NO memory-mapped alias, so it has no natural dword
// index.  It lives one slot above the 256-dword alias window, which the
// memory face masks to $00-$FF and therefore can never reach.
#define DW_CONFIG_CNTL  0x100
#define MACH64_NUM_REGS 0x101

// --- CONFIG_CHIP_ID (RRG p. 3-8) -------------------------------------------
// CFG_CHIP_TYPE 15:0 = 'GX' = $00D7, CFG_CHIP_CLASS 23:16 = 0,
// CFG_CHIP_REV 31:24 = 2 (GX-2, the revision with the monitor-ID pins).
// The largest frame mach64_update presents (2048 x 1536 at 32 bpp): what
// the black blank has to cover, however much VRAM the card has.
#define MACH64_BLANK_MAX (2048u * 1536u * 4u)
#define MACH64_CHIP_ID   0x020000D7u

// --- CONFIG_CNTL (RRG p. 3-9) ----------------------------------------------
#define CFG_MEM_AP_SIZE   0x0003u // 0 = disabled, 1 = 4 MB, 2 = 8 MB
#define CFG_MEM_VGA_AP_EN 0x0004u
#define CFG_MEM_AP_LOC    0x3FF0u // aperture location, 4 MB units, at bit 4
#define CFG_VGA_DIS       0x80000u

// --- DAC_CNTL (RRG p. 3-31) ------------------------------------------------
#define DAC_EXT_SEL         0x0003u // RS[2] for the RAMDAC cell select
#define DAC_8BIT_EN         0x0100u
#define DAC_TYPE_SHIFT      16
#define DAC_MON_ID_STATE_SH 24 // bits 26:24 — monitor ID pin state
#define DAC_MON_ID_DIR_SH   27 // bits 29:27 — which pin is an output

// --- MEM_CNTL: MEM_SIZE (bits 2:0) -----------------------------------------
#define MEM_SIZE_512K 0u
#define MEM_SIZE_1M   1u
#define MEM_SIZE_2M   2u
#define MEM_SIZE_4M   3u

// --- CRTC_GEN_CNTL ---------------------------------------------------------
#define CRTC_PIX_WIDTH_SH 8 // bits 10:8
#define CRTC_EXT_DISP_EN  0x01000000u
#define CRTC_EN           0x02000000u
#define CRTC_DISPLAY_DIS  0x00000040u

// CRTC_PIX_WIDTH encodings (RRG p. 3-24).
#define CRTC_PIX_4BPP  1u
#define CRTC_PIX_8BPP  2u
#define CRTC_PIX_15BPP 3u // 5,5,5 — the Mac "thousands of colours" mode
#define CRTC_PIX_16BPP 4u // 5,6,5
#define CRTC_PIX_24BPP 5u
#define CRTC_PIX_32BPP 6u

// --- CRTC_INT_CNTL (RRG p. 3-21) -------------------------------------------
// Bit 0 is the live blank state; bits 2 and 4 read as the pending latch and
// write as the acknowledge (write-1-to-clear).
#define CRTC_VBLANK        0x01u
#define CRTC_VBLANK_INT_EN 0x02u
#define CRTC_VBLANK_INT    0x04u
#define CRTC_VLINE_INT_EN  0x08u
#define CRTC_VLINE_INT     0x10u
#define CRTC_INT_ACK_BITS  (CRTC_VBLANK_INT | CRTC_VLINE_INT)
#define CRTC_INT_RO_BITS   0x60u // bits 5 CRTC_VLINE_SYNC and 6 CRTC_FRAME: read-only (not modelled, read 0)

// Is either interrupt both enabled and pending?  The slot line follows this.
#define CRTC_INT_ENABLE_FOR(v)                                                                                         \
    (((((v) & CRTC_VBLANK_INT_EN) && ((v) & CRTC_VBLANK_INT)) ||                                                       \
      (((v) & CRTC_VLINE_INT_EN) && ((v) & CRTC_VLINE_INT)))                                                           \
         ? true                                                                                                        \
         : false)

// ============================================================
// Device state
// ============================================================

typedef struct mach64 {
    pci_device_t *dev;
    config_t *cfg;

    uint32_t reg[MACH64_NUM_REGS]; // the register file, little-endian values
    uint32_t io_base; // strapped sparse-I/O base ($2EC default)

    // The Rage Pro variant (the beige G3's on-board chip): integrated DAC
    // and PLL, register block 1, the BAR2 register aperture and the
    // big-endian framebuffer view.  Everything below the flag is GP-only.
    bool gp;
    uint32_t reg1[256]; // register block 1 (overlay, scaler, 3D setup): latches
    uint8_t pll[64]; // the PLL register file behind CLOCK_CNTL

    uint8_t *vram;
    uint32_t vram_size;

    const struct nubus_monitor *mon; // the strapped monitor; NULL: no cable
    uint8_t mon_primary; // its primary sense code, pins (2,1,0) tri-stated
    uint8_t mon_ext; // its 6-bit extended code (card_monitor_ext_sense)
    uint8_t mon_id_dir; // DAC_CNTL 29:27, latched from the last write
    uint8_t mon_id_out; // DAC_CNTL 26:24 as WRITTEN (the driven levels)
    bool sense_seen; // the guest has exercised the sense engine
    uint8_t sense_primary; // what it read with all pins input
    uint8_t sense_ext; // the assembled 6-bit extended code

    // IBM RGB514 (see §"The RAMDAC" below)
    uint16_t dac_index; // the 16-bit indexed-register pointer
    uint8_t dac_index_lo; // index-low cell, awaiting its high half
    uint8_t dac_indexed[0x500]; // indexed file + the 1 KB cursor array
    uint8_t dac_pixel_mask; // RS 010
    uint8_t clut[256][3];
    ramdac_seq_t pal; // palette address (RS 000 write / 011 read) and R/G/B phase

    // Scanout.  The descriptor is rebuilt from the CRTC registers whenever
    // one of them moves; `blank` is the black stub shown while the raster
    // is disabled, and `compose` carries the hardware-cursor composite.
    display_t display;
    rgba8_t clut_view[256];
    uint8_t *blank;
    size_t blank_size; // the largest frame mach64_update presents, or the VRAM if less
    uint8_t *compose;
    // The cursor registers as the last frame latched them, and whether
    // `compose` still has to be built from them (mach64_compose)
    uint32_t cur_latch[5]; // CUR_HORZ_VERT_POSN, _OFF, CUR_OFFSET, CUR_CLR0, _CLR1
    bool compose_stale;
    uint32_t scan_base; // VRAM byte offset the CRTC is scanning
    bool scan_blanked; // ...or nothing, because the raster is off
    bool clut_dirty; // palette changed since the last scanout refresh
    bool irq_active; // the slot line this card is currently driving
    bool aperture_warned; // the "guest touched the BAR0 slack" log is once-only
    bool pix_width_warned; // the unsupported-depth log is once-only
    bool host_blit_warned; // the host-data-blit log is once-only
    bool mix_warned; // the unsupported-raster-op log is once-only
    bool bres_warned; // the Bresenham-line log is once-only
    bool in_context; // the operation in flight came from a context load
    uint64_t blits; // operations the engine has executed (diagnostics)
    // Per-operation tallies of every way a pixel can fail to reach the
    // framebuffer.  Each of those paths is a silent `return` in the pixel
    // loop, and a blit that draws nothing at all looks exactly like a blit
    // that was never issued — so the counts are logged beside the op.
    struct {
        uint32_t scissor; // clipped away
        uint32_t off_dst; // destination outside VRAM
        uint32_t off_src; // blit source outside VRAM
        uint32_t vetoed; // the colour compare said "leave it"
        uint32_t drawn; // reached mach64_put_pixel
    } tally;
    // A host-data operation in flight.  Host data is a STREAM: the
    // trajectory is set up, then pixels arrive one HOST_DATA write at a
    // time until the rectangle is full (PRG, "Monochrome Expansion
    // Bitblit").
    struct {
        bool active;
        uint32_t x0, y0, w, h;
        uint32_t col, row;
        uint32_t pixel; // the colour host source's current pixel
    } host_op;
} mach64_t;

// ============================================================

// === The seams between the files ===========================================

// mach64gx.c (the core)
extern const struct nubus_monitor mach64_monitors[];
uint8_t mach64_reg_read_lane(mach64_t *m, int dw, uint32_t lane, bool peek);
void mach64_reg_write_lane(mach64_t *m, int dw, uint32_t lane, uint8_t value);
uint32_t mach64_reg_read(mach64_t *m, int dw, bool peek);
void mach64_reg_write(mach64_t *m, int dw, uint32_t value);
uint8_t mach64_mon_id_state_dir(const mach64_t *m, uint8_t dir);
void mach64_sense_step(mach64_t *m);
uint32_t mach64_mem_size_code(const mach64_t *m);
uint8_t *mach64_aper_host_page(void *ctx, uint32_t offset);
uint32_t mach64_bytes_per_pixel(const mach64_t *m);
void mach64_clut_changed(mach64_t *m);
extern const pci_config_decl_t ragepro_decl; // the Rage Pro Turbo's header
extern const pci_config_decl_t ragepro_pro_decl; // ...and the Rage Pro's
void mach64_reset(pci_device_t *dev, config_t *cfg);
extern const pci_device_ops_t ragepro_ops;
extern const card_view_t ragepro_views[];
extern const memory_interface_t mach64_aper_iface; // BAR0, the GX's and the Rage Pro's
void mach64_strap_monitor(mach64_t *m, const slot_opts_t *opts);

// mach64_engine.c (the draw engine)
void mach64_engine_run(mach64_t *m);
void mach64_host_feed(mach64_t *m, uint32_t value);
void mach64_host_feed_n(mach64_t *m, const uint32_t *values, uint32_t n);
uint32_t mach64_aper_swap(const mach64_t *m);
void mach64_engine_line(mach64_t *m);
bool mach64_engine_write(mach64_t *m, int dw, uint32_t value);

// rgb514.c (the RAMDAC)
uint8_t rgb514_palette_data_read(mach64_t *m, bool peek);
void rgb514_palette_data_write(mach64_t *m, uint8_t value);
uint8_t mach64_dac_read_lane(mach64_t *m, uint32_t lane, bool peek);
void mach64_dac_write_lane(mach64_t *m, uint32_t lane, uint8_t value);
uint32_t mach64_dac_read(mach64_t *m, bool peek);
void mach64_dac_write(mach64_t *m, uint32_t value);

// ragepro.c (the Rage Pro)
uint32_t ragepro_chip_id(const mach64_t *m); // CONFIG_CHIP_ID
bool gp_reg_read(mach64_t *m, int dw, uint32_t *out, bool peek);
bool gp_reg_write(mach64_t *m, int dw, uint32_t value);
uint8_t gp_dac_read_lane(mach64_t *m, uint32_t lane, bool peek);
void gp_dac_write_lane(mach64_t *m, uint32_t lane, uint8_t value);

#endif // MACH64_PRIV_H
