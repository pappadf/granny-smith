// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// voodoo2_priv.h
// The Voodoo2 card's state and register file as its files share them: the
// card (voodoo2.c: the register file, triangle setup, the BAR faces, the
// object model and the card kind), its linear frame buffer and texture
// memory addressing (voodoo2_lfb.c), the CMDFIFO engine (voodoo2_fifo.c) and
// its display side (voodoo2_display.c: the ICS5342 DAC and PLLs, the
// pass-through switch, scanout and the VBL).  The raster executor's seam is
// voodoo2_raster.h.

#ifndef VOODOO2_PRIV_H
#define VOODOO2_PRIV_H

#include "card_view.h"
#include "checkpoint.h"
#include "config_space.h"
#include "display.h"
#include "log.h"
#include "memory.h"
#include "object.h"
#include "pci.h"
#include "platform_hooks.h"
#include "raster_float.h"
#include "regfile.h"
#include "scheduler.h"
#include "system.h"
#include "system_internal.h"
#include "value.h"
#include "voodoo2_raster.h"

#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(__x86_64__) || defined(__i386__)
#include <x86intrin.h>
#endif

// The card's little-endian PCI domain.  The ONE sanctioned swap point in
// this file; see the endianness note above.
#define VOODOO2_LE32(x) __builtin_bswap32((uint32_t)(x))
#define VOODOO2_LE16(x) __builtin_bswap16((uint16_t)(x))

// ============================================================
// Identity and geometry
// ============================================================

#define V2_VENDOR_ID 0x121Au
// NOT $0001 — V2 §6.2's "default is 0x1" is a copy-paste leftover from
// the SST-1 spec (V1 p.72 says the same words).  The shipping value is
// $0002, per the kernel's pci_ids.h and sstfb's own match table, and the
// generated OF node name `pci121a,2` depends on it.  [V2 p.102, GPL-src]
#define V2_DEVICE_ID 0x0002u
// Hardwired $02 for backwards compatibility with Voodoo1; the REAL
// revision lives in initEnable[15:12].  [V2 p.103 §6.5]
#define V2_REVISION 0x02u
// Display controller / other (strap fb_addr_a[6]=0).  A display CLASS
// CODE on a card that must never be the machine's display — which is
// exactly why card_class below says "3d", not "display".  [V2 p.103]
#define V2_CLASS 0x038000u

#define V2_BAR_SIZE 0x1000000u // 16 MB, the only BAR [V2 p.104 §6.11]

// The three faces of the legacy map [V2 p.20 §4].
#define V2_OFF_LFB 0x400000u
#define V2_OFF_TEX 0x800000u

// Fixed board geometry: every retail SKU has a 4 MB framebuffer; the 8 MB
// and 12 MB boards differ in texture memory only (2 or 4 MB per TMU).
#define V2_FB_SIZE  0x400000u
#define V2_NUM_TMUS 2
#define V2_TMU_2MB  0x200000u
#define V2_TMU_4MB  0x400000u

// The real revision (initEnable[15:12]) and fab id (initEnable[19:16]).
// CVG production silicon; the PCI header's $02 is the pinned compat value.
// Chuck's REAL silicon revision, reported in initEnable[15:12].  This
// is distinct from the config-space revision at $08, which is pinned
// to $02 for Voodoo1 compatibility: the shipped Glide reads BOTH, and
// its board scan requires config==2 (else it aborts the map) AND
// initEnable revision >= 4 — a CVG below 4 is silently dropped from
// the hardware list AFTER the entire bring-up succeeds, and
// grSstQueryHardware reports no boards [Glide-src init/sst1init.c
// sst1InitMapBoard; glide/src/gpci.c _grSstDetectResources].
#define V2_CHIP_REVISION 0x4u
#define V2_CHIP_FAB      0x1u

// ============================================================
// Register indices (dword offset/4) — V2 pp.22-26, cross-checked by
// scripts/voodoo2/voodoo2-regs.py --check
// ============================================================

#define R_STATUS        0x00
#define R_INTRCTRL      0x01
#define R_VERTEX_AX     0x02 // ..0x07: vertexAx..vertexCy
#define R_TRIANGLECMD   0x20
#define R_FTRIANGLECMD  0x40
#define R_FBZCOLORPATH  0x41
#define R_FOGMODE       0x42
#define R_ALPHAMODE     0x43
#define R_FBZMODE       0x44
#define R_LFBMODE       0x45
#define R_CLIPLR        0x46
#define R_CLIPTB        0x47
#define R_NOPCMD        0x48
#define R_FASTFILLCMD   0x49
#define R_SWAPBUFCMD    0x4A
#define R_FOGCOLOR      0x4B
#define R_ZACOLOR       0x4C
#define R_CHROMAKEY     0x4D
#define R_CHROMARANGE   0x4E
#define R_USERINTRCMD   0x4F
#define R_STIPPLE       0x50
#define R_COLOR0        0x51
#define R_COLOR1        0x52
#define R_PIXELS_IN     0x53
#define R_CHROMA_FAIL   0x54
#define R_ZFUNC_FAIL    0x55
#define R_AFUNC_FAIL    0x56
#define R_PIXELS_OUT    0x57
#define R_FOGTABLE      0x58 // ..0x77
#define R_CMDFIFO_BASE  0x78 // ..0x7E, non-FIFO
#define R_CMDFIFO_BUMP  0x79
#define R_CMDFIFO_RDPTR 0x7A
#define R_CMDFIFO_AMIN  0x7B
#define R_CMDFIFO_AMAX  0x7C
#define R_CMDFIFO_DEPTH 0x7D
#define R_CMDFIFO_HOLES 0x7E
#define R_FBIINIT4      0x80
#define R_VRETRACE      0x81
#define R_BACKPORCH     0x82
#define R_VIDEODIM      0x83
#define R_FBIINIT0      0x84
#define R_FBIINIT1      0x85
#define R_FBIINIT2      0x86
#define R_FBIINIT3      0x87
#define R_HSYNC         0x88
#define R_VSYNC         0x89
#define R_CLUTDATA      0x8A
#define R_DACDATA       0x8B
#define R_MAXRGBDELTA   0x8C
#define R_HBORDER       0x8D
#define R_VBORDER       0x8E
#define R_BORDERCOLOR   0x8F
#define R_HVRETRACE     0x90
#define R_FBIINIT5      0x91
#define R_FBIINIT6      0x92
#define R_FBIINIT7      0x93
#define R_SWAPHISTORY   0x96
#define R_TRIANGLESOUT  0x97
#define R_SETUPMODE     0x98 // ..0xA9: the on-chip setup block
#define R_SDRAWTRICMD   0xA8
#define R_SBEGINTRICMD  0xA9
// The 2D BitBLT engine, 0xB0..0xBF.  It was first scoped out as a
// non-goal; that was wrong by one operation: Mac Glide's grBufferClear
// clears the screen with the SGRAM fill (FRECTFILL), so that one
// command is modelled (v2_blt_go) and the rest stay registers-only.
// Word indices from the vendor struct [Glide-src incsrc/cvgregs.h].
#define R_BLT_FIRST   0xB0
#define R_BLT_DSTBASE 0xB1
#define R_BLT_DSTXY   0xB9
#define R_BLT_SIZE    0xBA
#define R_BLT_COLOR   0xBC
#define R_BLT_COMMAND 0xBE
#define R_TEXTUREMODE 0xC0 // TMU space begins: 0xC0..0xFF per TMU
#define R_TLOD        0xC1
#define R_TDETAIL     0xC2
#define R_TEXBASE     0xC3
#define R_TEXBASE_1   0xC4
#define R_TEXBASE_2   0xC5
#define R_TEXBASE_38  0xC6
#define R_TREXINIT0   0xC7
#define R_TREXINIT1   0xC8
#define R_NCC0_FIRST  0xC9 // ..0xD4
#define R_NCC1_FIRST  0xD5 // ..0xE0

#define V2_NUM_REGS      256
#define V2_TMU_REG_FIRST R_TEXTUREMODE

// fbiInit0 bits [V2 p.67 §5.52]
#define FBIINIT0_VGA_PASS                                                                                              \
    0x00000001u // 1 = the Voodoo drives the monitor
                // (the sstfb DIS_VGA_PASSTHROUGH
                // convention; see voodoo2.md — one
                // bit drives two complementary pins
                // so a convention must be chosen)
#define FBIINIT0_GRX_RESET  0x00000002u
#define FBIINIT0_FIFO_RESET 0x00000004u
#define FBIINIT0_SWIZZLE_EN 0x00000008u // + address bit 20, per access

// fbiInit1 bits [V2 p.68 §5.53]
#define FBIINIT1_LFB_READ_EN 0x00000008u
#define FBIINIT1_VIDEO_RESET 0x00000100u
#define FBIINIT1_SW_BLANK    0x00001000u
// Output enables 16:13 (data, blank, sync, dclk) — all must be driven
// before anything reaches the monitor; they default to tristate.
#define FBIINIT1_OUT_ENABLES 0x0001E000u

// fbiInit2 [V2 p.69 §5.54]
#define FBIINIT2_DRAM_REFRESH_EN 0x00400000u
#define FBIINIT2_MEMOFF_SHIFT    11
#define FBIINIT2_MEMOFF_MASK     0x1FFu

// fbiInit3 [V2 p.70 §5.55]
#define FBIINIT3_ALT_REGMAP 0x00000001u
#define FBIINIT3_TEXMAP_DIS 0x00000040u

// fbiInit7 [V2 p.73 §5.59]
#define FBIINIT7_CMDFIFO_EN 0x00000100u

// Power-on values, assembled from the spec's own per-bit defaults (each
// register's section) — they agree with Glide's SST_FBIINIT*_DEFAULT
// base values, which is a useful cross-check.  [V2 pp.67-73, 3dfx-src]
#define FBIINIT0_RESET 0x00000410u
#define FBIINIT1_RESET 0x00201102u // one write ws, video reset, BLANKED
#define FBIINIT2_RESET 0x80000040u
#define FBIINIT3_RESET 0x001E4000u
#define FBIINIT4_RESET 0x00000001u
// fbiInit7[7:0] mirrors the fb_data[63:56] straps; Glide derives the
// graphics clock as 50 + (fbiInit7>>2 & $3F) MHz, so the strap byte is
// chosen to yield the Voodoo2's ~90 MHz core.  [3dfx-src sst1InitCalcGrxClk]
#define FBIINIT7_RESET 0x000000A0u

// initEnable — the vendor config register that gates everything
// [V2 pp.106-107 §6.16]
#define INITEN_FBIINIT_WR 0x00000001u // gate on fbiInit* writes
#define INITEN_FIFO_WR    0x00000002u // "must be set for normal operation"
#define INITEN_DAC_REMAP  0x00000004u // fbiInit2 read returns DAC data
// 15:12 real revision and 19:16 fab id are hardware facts, read-only —
// even though the prose calls 31:12 scratch, the bit table wins.
#define INITEN_RO_MASK 0x000FF000u

// Vendor config offsets [V2 pp.102-107 §6]
#define CFG_INIT_ENABLE 0x40u
#define CFG_BUS_SNOOP0  0x44u
#define CFG_BUS_SNOOP1  0x48u
#define CFG_STATUS      0x4Cu
#define CFG_SCRATCH     0x50u
#define CFG_SIPROCESS   0x54u

// siProcess fields [Glide-src init/sst1init.h]: bits 15:0 count the
// selected ring-oscillator tree, 27:16 preload a PCI-clock down-counter,
// 28 runs the measurement, 29 selects the NOR tree (NAND when clear).
#define SIPROCESS_OSC_RUN   0x10000000u
#define SIPROCESS_NOR_SEL   0x20000000u
#define SIPROCESS_CTRL_MASK 0xF0000000u
// Reported oscillator counts for a mid-grade CVG die.  The driver
// treats a NAND count under 5000 as a "very slow process" and one
// under 3000 as evidence of a 66 MHz PCI bus [Glide-src init/video.c,
// init/util.c]; both trees sit comfortably above both thresholds.
#define SIPROCESS_NAND_COUNT 6400u
#define SIPROCESS_NOR_COUNT  7424u

// lfbMode fields [V2 pp.50-57 §5.21]
#define LFB_FMT(m)         ((m) & 0xFu)
#define LFB_WRITE_BUF(m)   (((m) >> 4) & 3u)
#define LFB_READ_BUF(m)    (((m) >> 6) & 3u)
#define LFB_PIPELINE(m)    (((m) >> 8) & 1u)
#define LFB_LANES(m)       (((m) >> 9) & 3u)
#define LFB_WR_WORDSWAP(m) (((m) >> 11) & 1u)
#define LFB_WR_SWIZZLE(m)  (((m) >> 12) & 1u)
#define LFB_Y_ORIGIN(m)    (((m) >> 13) & 1u)
#define LFB_RD_WORDSWAP(m) (((m) >> 15) & 1u)
#define LFB_RD_SWIZZLE(m)  (((m) >> 16) & 1u)
#define LFB_FMT_ZZ         15u // depth+depth: both halves land in the aux buffer

// The external DAC: one family modelled — the ICS5342 — and modelled
// exactly; the AT&T and TI back-door probes must NOT answer (Glide walks
// ICS -> ATT -> TI and takes the first that answers, so half-answering
// all three would be less faithful than answering one).  [3dfx-src dac.c]
#define DAC_REG_WMA      0x0 // palette write address / backdoor fsm reset
#define DAC_REG_RMR      0x2 // read mask (the ATT/TI backdoor window)
#define DAC_REG_PLL_WR   0x4
#define DAC_REG_PLL_DATA 0x5
#define DAC_REG_CMD      0x6
#define DAC_REG_PLL_RD   0x7
// ICS5342 PLL register file (addressed through PLL_WR/PLL_RD, data pairs
// M then P<<5|N through PLL_DATA).  Power-on M values are the detection
// signature Glide checks: VCLK1=$55, VCLK7=$71, GCLK1=$79.
#define DAC_PLL_VCLK0         0x0
#define DAC_PLL_VCLK1         0x1
#define DAC_PLL_VCLK7         0x7
#define DAC_PLL_GCLK0         0xA
#define DAC_PLL_GCLK1         0xB
#define DAC_PLL_CTRL          0xE
#define DAC_PLL_VCLK1_M_RESET 0x55u
#define DAC_PLL_VCLK7_M_RESET 0x71u
#define DAC_PLL_GCLK1_M_RESET 0x79u

// ============================================================
// Device state
// ============================================================

typedef struct voodoo2 {
    pci_device_t *dev;
    config_t *cfg;

    // Chuck register file, stored in the card's own (already byte-
    // swapped) domain; per-TMU registers live separately because the
    // chip-select field routes writes to one Bruce or both.
    uint32_t reg[V2_NUM_REGS];
    uint32_t tmu_reg[V2_NUM_TMUS][64];

    // Vendor config block.
    uint32_t init_enable;
    uint32_t bus_snoop[2]; // write-only, read as zero [V2 p.107]
    uint32_t cfg_scratch;
    uint32_t si_process;

    // The ICS5342.
    uint8_t dac_direct[8]; // WMA/RMR/CMD latches
    uint8_t dac_pll[16][2]; // [0] = M, [1] = P<<5 | N
    uint8_t dac_pll_wr_addr, dac_pll_rd_addr;
    uint8_t dac_pll_wr_phase, dac_pll_rd_phase;
    uint8_t dac_read_latch; // what a remapped fbiInit2 read returns

    // Memory.  fb_ram is always 4 MB; tex size is the 8/12 MB SKU choice.
    uint8_t *fb_ram;
    uint8_t *tex_ram[V2_NUM_TMUS];
    uint32_t tex_size; // per TMU

    // Per-TMU triangle-parameter latches.  startS/T and their gradients
    // are Bruce-only registers, startW/dWdX/dWdY go to Chuck AND the
    // selected Bruces — so each Bruce keeps its own copy of the dword
    // 0x02..0x1F latch range, routed by the chip-select field.
    uint32_t tmu_param[V2_NUM_TMUS][0x20];

    // The raster target (voodoo2_raster.h): the memories above plus the
    // NCC tables, the texture palettes, the statistics counters and the
    // stipple register — everything the pipeline mutates.  OWNED BY THE
    // EXECUTOR: the producer side of this file writes it only through
    // commands and reads it only after v2_observe().
    v2_target_t tgt;

    // The on-chip setup engine: the current vertex being assembled from
    // sV*/sARGB/... writes, and the three-vertex window of the strip.
    struct {
        float x, y, r, g, b, a, z, wb, w0, s0, t0, w1, s1, t1;
    } sv_cur, sv[3];
    int sv_count; // vertices accumulated (0..3)
    bool sv_flip; // strip ping-pong: odd triangles reverse the sign

    // The raster backend (voodoo2_raster.h): sw (default, normative), null
    // (pins the analytic-timing invariant) or thread (the worker).
    v2_raster_t *raster;

    // The displayed buffer (status[11:10]).  A swapbufferCMD completes at
    // issue (see R_SWAPBUFCMD), so no swap is ever pending.
    uint32_t displayed_buffer; // physical colour buffer being scanned

    // The display face (milestone 3d).  The card presents
    // PIXEL_32BPP_XRGB: the 5-6-5 framebuffer expanded to the DAC's
    // 8-bit-per-channel output through the gamma CLUT; fb_ram is the
    // card's little-endian domain, so scanout holds the converted
    // raster (the conversion is this card's own edge, per
    // docs/internals/core/peripherals/pci.md "Endianness at a card's edge").
    display_t display;
    uint8_t *scanout;
    bool driving; // last evaluated pass-through state (edge detection)
    // regs.gpu_present: the takeover presents each vblank (default).
    // Cleared, it keeps rendering but never touches the canvas — the
    // diagnostic affordance for headless Chromium, which destroys the
    // WebGPU device on the first canvas present, so a browser gate can
    // still read the GPU's frames back through the shadow.
    bool gpu_no_present;

    // The video gamma CLUT: 33 entries of packed 00RRGGBB written
    // through clutData (index in bits 29:24); the hardware linearly
    // interpolates between every-8th entry to produce 256 corrected
    // levels per channel [Glide-src init/gamma.c sst1InitGammaRGB].
    // While fbiInit5[22] is clear the scanout bypasses the CLUT (the
    // chip's gamma gate, v2_gamma_on); reset loads an identity ramp.
    // gamma_lut is the derived 256-entry expansion, rebuilt when
    // clut_dirty.
    uint32_t clut[33];
    bool clut_written; // the guest has loaded an entry (diagnostic; checkpointed)
    bool clut_dirty;
    uint8_t gamma_lut[3][256]; // [0]=R, [1]=G, [2]=B

    // The CMDFIFO ring lives INSIDE fb_ram, written by the producer while
    // the executor writes pixels elsewhere in the same allocation.  The
    // ranges are disjoint in every real configuration; this flag records
    // the configuration in which they are not, so a silent race becomes a
    // loud diagnostic and a fence.
    bool fifo_overlaps_buffers;
    // A packet-5 LFB run being gathered into span commands (v2_lfb_pixel):
    // `on` while the parser feeds one, `cmd` the span not yet submitted.
    struct {
        bool on;
        v2_cmd_t cmd;
    } lfb_span;

    // One-shot log guards.
    bool warned_narrow_reg;
    bool warned_cfg_unknown;
    bool warned_tex_read;
    bool warned_cmdfifo;

    // The producer side of the decomposition (log.set voodoo2
    // V2_LOG_STATS before the card is created): TSC ticks spent inside
    // the card's aperture handlers (all of it), and the buckets that
    // could in principle move to a renderer thread — the CMDFIFO parser,
    // the setup engine's gradients, the LFB pixel path and texture
    // downloads.  Printed at teardown as fractions of the run.
    struct {
        bool on; // the category was at V2_LOG_STATS when the card was made
        int depth; // aperture-handler nesting (the fifo re-enters it)
        uint64_t run0, card, fifo, setup, lfb, tex;
    } stats;

    // The pixel-provenance watch's object surface (card.watch; the pixels
    // themselves are the target's, tgt.watch[]): the entry objects by id,
    // the next id, and the backend the first add swapped out for the
    // synchronous walker ("" when it swapped none), put back by the last
    // removal.
    struct {
        object_cache_t entries;
        int next_id;
        char restore[8];
    } watch;
} voodoo2_t;

static inline uint64_t v2_tsc(void) {
#if defined(__x86_64__) || defined(__i386__)
    return __rdtsc();
#else
    return 0;
#endif
}

// Card options (read from the slot's entry by the factory, the mach64
// idiom).  The board is the 12 MB SKU (4 MB per TMU) unless
// pci_option="memory=8m" asks for the 8 MB one: nothing needs less texture
// memory, so the choice is not advertised — it exists for the tests that pin
// the sizing probe's aliasing and for the goldens captured on the 8 MB board.
//
// The default backend is the worker thread on every build — its output
// is byte-identical to the normative walker's (the gates assert it), so
// the goldens are indifferent and the CPU emulation gets the overlap.
// -DGS_V2_RASTER_DEFAULT='"sw"' (EXTRA_CFLAGS) makes a build default to
// the synchronous walker; pci_option="raster=..." overrides per boot.
// -DGS_RASTER_THREAD_BACKEND=0 compiles the thread backend out of
// voodoo2_raster.c; the default then falls back to the walker at
// create time, but say so here so the default's name is honest too.
#ifndef GS_V2_RASTER_DEFAULT
#if defined(GS_RASTER_THREAD_BACKEND) && !GS_RASTER_THREAD_BACKEND
#define GS_V2_RASTER_DEFAULT "sw"
#else
#define GS_V2_RASTER_DEFAULT "thread"
#endif
#endif
#define V2_DEFAULT_RASTER GS_V2_RASTER_DEFAULT

// ============================================================

// The scanout raster's allocation: the widest logical line the part
// reaches, and as many lines.  videoDimensions is guest-programmed (11
// bits each way), so both screen dimensions are clamped to it -- a height
// of up to 2047 used to be taken as programmed and the conversion wrote the
// rows past 1024 beyond the allocation every frame.
#define V2_SCANOUT_MAX_W 1024u
#define V2_SCANOUT_MAX_H 1024u

// === The seams between the files ===========================================

void v2_dac_reset(voodoo2_t *v);
void v2_dac_access(voodoo2_t *v, uint32_t value);
uint32_t v2_video_pll_khz(const voodoo2_t *v);
uint32_t v2_graphics_pll_khz(const voodoo2_t *v);
uint32_t v2_tiles_in_x(const voodoo2_t *v);
uint32_t v2_color_buffers(const voodoo2_t *v);
uint32_t v2_buffer_addr(const voodoo2_t *v, uint32_t buffer, uint32_t x, uint32_t y);
void v2_lfb_locate(const voodoo2_t *v, uint32_t off, bool write, uint32_t *buffer, uint32_t *x, uint32_t *y);
bool v2_lfb_expand16(uint32_t fmt, uint32_t lanes, uint16_t d, uint32_t *r, uint32_t *g, uint32_t *b, uint32_t *a);
uint32_t v2_lfb_write_transform(const voodoo2_t *v, uint32_t le_value);
uint32_t v2_lfb_read_transform(const voodoo2_t *v, uint32_t le_value);
void v2_lfb_store16(voodoo2_t *v, uint32_t buffer, uint32_t x, uint32_t y, uint16_t le_pixel);
uint16_t v2_lfb_load16(const voodoo2_t *v, uint32_t buffer, uint32_t x, uint32_t y);
uint32_t v2_tmu_addressable(const voodoo2_t *v, int tmu);
uint32_t v2_tmu_r(const voodoo2_t *v, int tmu, int idx);
uint32_t v2_lod_offset(const voodoo2_t *v, int tmu, int lod);
void v2_lod_dims(const voodoo2_t *v, int tmu, int lod, uint32_t *w, uint32_t *h);
uint32_t v2_tex_lod_base(const voodoo2_t *v, int tmu, int lod);
uint32_t v2_y_sub(const voodoo2_t *v);
uint32_t v2_screen_height(const voodoo2_t *v);
void v2_clip_rect(const voodoo2_t *v, int32_t *x0, int32_t *x1, int32_t *y0, int32_t *y1);
void v2_lfb_span_flush(voodoo2_t *v);
void v2_tex_write_words(voodoo2_t *v, uint32_t off, const uint32_t *words, uint32_t n, uint8_t dis_first,
                        uint8_t dis_last);
void v2_reg_write(voodoo2_t *v, int idx, uint32_t chip_mask, uint32_t value);
void v2_check_fifo_overlap(voodoo2_t *v);
void v2_fifo_execute(voodoo2_t *v);
void v2_cmdfifo_write(voodoo2_t *v, uint32_t off, uint32_t le_value);
void v2_bar_write32(void *ctx, uint32_t off, uint32_t data);
void v2_bar_write16(void *ctx, uint32_t off, uint16_t data);
void v2_bar_write8(void *ctx, uint32_t off, uint8_t data);
bool v2_drives_monitor(const voodoo2_t *v);
void v2_gamma_rebuild(voodoo2_t *v);
bool v2_gamma_on(const voodoo2_t *v);
void v2_push_gamma(voodoo2_t *v);
void v2_display_update(voodoo2_t *v);
display_t *v2_display(pci_device_t *dev);
void v2_on_vbl(pci_device_t *dev, config_t *cfg);

#endif // VOODOO2_PRIV_H
