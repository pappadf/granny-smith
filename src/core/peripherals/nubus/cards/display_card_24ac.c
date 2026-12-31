// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// display_card_24ac.c
// "Apple Macintosh Display Card 24AC" — a 24-bit colour NuBus display
// card with a hardware QuickDraw fill/raster accelerator.  See
// docs/internals/core/peripherals/nubus/cards/display_card_24ac.md.  Cloned from the
// 8•24 (jmfb.c) shape, plus the acceleration engine that document describes.
//
// Two halves:
//   * Display: loads the genuine display-card-24ac-d8daab87.vrom and
//     presents a linear framebuffer + CLUT + VBL slot IRQ.  The card's own
//     System 7 video driver (in the vrom) programs the standard video
//     registers; we model the ones it touches (CLUT, depth/mode latch,
//     VBL mask/ACK, monitor sense, the CRTC's raster size) and
//     accept-and-log the rest (RAMDAC command, serial PLL).  Register offsets and
//     semantics were reverse-engineered from the vrom driver (see
//     display_card_24ac.h).
//   * Engine: STATUS/CONFIG/CONTROL registers, the operand aperture
//     (+ commit alias), and the +0x400000 active-bank alias that transforms
//     writes (run-length pattern fill / block copy).  Modelled as a synchronous
//     software-equivalent straight into the passive VRAM model — its output
//     must match the driver's own CPU fallback (the built-in oracle).
//
// Notable differences from the JMFB (per the RE):
//   * No VideoBase / RowWords slot register — the framebuffer base is a
//     driver-private VRAM pointer, so VRAM is modelled as a flat aperture
//     at offset 0.
//   * The standard video registers and the engine share the high slot
//     pages (0xC8/0xD0/0xD4/0xD8xxxx); one dispatcher serves them all.

#include "display_card_24ac.h"

#include "card.h"
#include "card_buf.h"
#include "card_registry.h" // card_monitor_frame_ns, card_monitor_vtotal
#include "card_view.h"
#include "checkpoint.h"
#include "declrom.h"
#include "display.h"
#include "display_ramdac.h"
#include "gsvrom.h"
#include "log.h"
#include "memory.h"
#include "memory_iface_sized.h"
#include "monitor_catalog.h"
#include "nubus.h"
#include "object.h"
#include "system.h"
#include "system_internal.h"
#include "value.h"

#include <stddef.h> // offsetof — the checkpoint range
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

LOG_CLASS(display_card_24ac, .role = "display");

// === Per-card private state =================================================

typedef struct display_card_24ac_priv display_card_24ac_priv_t;

// A device-region callback context: binds the card to the slot-relative
// base offset of the region it was registered for, so a single
// memory_interface_t can serve every register/engine region and dispatch
// on the full slot offset (region_off + region-relative addr).
typedef struct {
    display_card_24ac_priv_t *p;
    uint32_t region_off; // slot-relative base of this region
} reg_ctx_t;

// Field order IS the checkpoint format (the via_t / adb_t / asc_t idiom): the
// scalars the card must restore come first and go as ONE range ending at
// `display`.  A scalar added above that line is checkpointed automatically; a
// POINTER added above it restores a stale address, which is why every pointer,
// construction fact and region context sits below the marker.
struct display_card_24ac_priv {
    rgba8_t clut[256];

    // CLUT / RAMDAC write sub-state.  Both the init (0xC8000E/0xC8000A)
    // and runtime (0xC8001E/0xC8001A) index/data pairs feed this; an index
    // write resets the R/G/B sub-counter, then three data writes load R,G,B.
    ramdac_seq_t clut_seq; // index, R/G/B phase and the accumulating entry

    // Standard video register shadows (the few the vrom driver drives).
    uint8_t vidctl; // 0xD00403 shadow (VBL mask / commit / depth bits)
    uint8_t mode_reg; // 0xD80001 shadow (bits 7-5 depth code)
    uint8_t depth_reg; // 0xD80005 shadow (low nibble depth/clock)
    // CRTC timing file (raster_size): all zero, unwritten, is the connected
    // monitor's own raster
    uint8_t crtc[DISPLAY_CARD_24AC_CRTC_REGS];
    // Monitor sense (0xD8000D).  The vrom driver does an Apple 3-line + extended
    // sense: it drives the sense lines (writes here) and reads them back; the
    // primary code (bits 7-5, inverted) plus a 6-bit extended code disambiguate
    // the monitor.  We model the connected monitor as a (primary, ext) pair and
    // synthesise the read-back the driver expects for each line it drives.
    uint8_t sense_primary; // primary sense code 0-7 the monitor reports
    uint8_t sense_ext; // 6-bit extended-sense code (for primary 6/7 monitors)
    uint8_t sense_last_write; // last byte written to 0xD8000D (which lines driven)
    // The CONNECTED monitor — physical-plug state, chosen at card_init
    // (default or the slot's video mode).  Survives the /RESET hook: a bus
    // reset re-initialises registers, it does not unplug the display.
    uint16_t mon_width; // connected monitor geometry
    uint16_t mon_height;
    uint8_t mon_sense_ext; // its extended-sense code
    uint8_t mon_sense_primary; // its primary sense code (6 or 7 here)
    bool vbl_enabled; // slot VBL IRQ armed (VIDCTL bit 7 clear)

    // === Acceleration engine ===
    bool engine_enabled; // false ⇒ active bank behaves as plain VRAM (oracle)
    uint8_t engine_mode; // latched CONTROL byte: $7F copy, anything else a
                         // fill ($01/$03/$07: pattern row of 2/4/8 longs)
    uint32_t engine_operand; // latched 32-bit operand (fill colour / pattern)
    // The 8x8 pattern block.  QuickDraw expands a pattern into 8 rows of 8
    // bytes (at 8 bpp) and the driver stages all 64 bytes in the operand
    // aperture, then latches them a row at a time before committing.  A
    // commit that saw row latches uses this block; one that did not uses the
    // 4-byte `engine_operand` replicated, which is how solid fills arrive.
    // The engine's CURRENT pattern, replicated across every fill: 4 bytes
    // from an operand commit (a solid colour, or a pattern whose period
    // divides 4), or one row of QuickDraw's expanded 8x8 pattern from a
    // pattern-row select -- 8, 16 or 32 bytes at 8, 16 or 32 bpp.  The
    // driver stages the row already rotated to the run's phase, so the
    // pattern position starts at 0 on each load and runs on across the
    // executes of one run (a run split at a stripe boundary continues).
    uint8_t engine_pat[32];
    uint32_t engine_pat_len; // 4, 8, 16 or 32
    uint32_t engine_pat_pos; // where the next fill byte is in the pattern
    uint32_t engine_copy_src; // block-copy handshake: the source pointer (latched, then stepped)
    // Engine activity counters (diagnostic; see engine.fill_ops/copy_ops object
    // attrs).  Count hardware fills vs copies + total bytes the engine touched,
    // to measure which QuickDraw ops actually offload to the accelerator.
    uint64_t fill_ops; // engine_fill_run invocations
    uint64_t fill_bytes; // total bytes filled by the engine
    uint64_t copy_ops; // engine_store_long execute invocations (copy/ROP)
    uint64_t copy_bytes; // total bytes copied by the engine
    uint8_t status_depth_code; // STATUS[2:0] — current depth/mode (for the cdev)
    bool status_class_bit; // STATUS[3] — card-class / VRAM-organisation
    bool config_variant_bit; // CONFIG[0] — geometry variant

    // --- Pointers and construction facts last; NOT in the range above ---
    // `display` leads them because it embeds `bits`/`clut` pointers of its own;
    // its scalar head is checkpointed separately as a display_head_t.
    display_t display;
    nubus_card_t *card; // back-pointer for IRQ helpers
    const nubus_monitor_t *monitor; // the connected monitor's row (NULL: none), fixed at card_init
    uint8_t *vram; // DISPLAY_CARD_24AC_VRAM_SIZE
    rgba8_t pixel_clut[256]; // the palette by pixel value, derived from clut[] (update_pixel_clut)
    uint32_t slot_base; // physical bus base (== nubus_slot_base(slot))

    // Region contexts (one per registered register/engine region).
    reg_ctx_t ctx_clut; // 0xC80000 — CLUT / RAMDAC
    reg_ctx_t ctx_d00; // 0xD00000 — STATUS + VIDCTL
    reg_ctx_t ctx_d40; // 0xD40000 — CONFIG + CONTROL (engine)
    reg_ctx_t ctx_d80; // 0xD80000 — MODE / DEPTH / SENSE / CRTC
    reg_ctx_t ctx_operand; // 0x3FE000 — engine operand aperture
    reg_ctx_t ctx_active; // 0x400000 — engine active-bank alias
};

// The layout above is load-bearing.  If this fires, a member moved across the
// boundary: re-check what the checkpoint range now covers before updating it.
_Static_assert(offsetof(struct display_card_24ac_priv, display) < offsetof(struct display_card_24ac_priv, card),
               "24AC checkpoint range must end before the pointer block");

// === Display-format helpers =================================================

// Storage bits-per-pixel of a display format.
// The depth code (cscSetMode's csMode[2:0]) matching a display format.  The
// 24AC's depth ladder has NO 2-bpp mode (vrom RE: cscSetMode depth table at
// chip 0x1F88 + CountTbl 0x2A28): code 0/1/2/3/4 = 1/4/8/16/32 bpp.  STATUS[2:0]
// and the cdev's stride-table index both follow this code, so keep them aligned.
static uint8_t depth_code_for_format(pixel_format_t f) {
    switch (f) {
    case PIXEL_1BPP_MSB:
        return 0;
    case PIXEL_4BPP_MSB:
        return 1;
    case PIXEL_8BPP:
        return 2;
    case PIXEL_16BPP_555:
        return 3;
    case PIXEL_32BPP_XRGB:
        return 4;
    default:
        return 2; // 8 bpp default (2-bpp is not a 24AC mode)
    }
}

// The scanout for the current geometry and depth.  The 24AC has no RowWords
// register; the driver lays VRAM out tightly from offset 0, so stride =
// width × bpp / 8, and display_set_scanout decides it against the 4 MB.
static void apply_scanout(display_card_24ac_priv_t *p, uint32_t width, uint32_t height) {
    uint32_t bpp = display_bpp(p->display.format);
    uint32_t stride = (width * bpp + 7u) / 8u;
    display_set_scanout(&p->display, p->vram, DISPLAY_CARD_24AC_VRAM_SIZE, 0, stride, width, height, NULL, 0);
}

// The raster's size: what the CRTC is programmed for, which the driver changes
// with the resolution picked on a multiple-scan monitor; the connected
// monitor's own until the CRTC is written (the substitute ROM leaves it alone).
// The file holds the active width in 8-pixel characters and the active height
// in lines, each less one.
static void raster_size(const display_card_24ac_priv_t *p, uint32_t *width, uint32_t *height) {
    const uint8_t *c = p->crtc;
    const bool programmed = c[CRTC_H_ACTIVE] && (c[CRTC_V_ACTIVE_LO] || c[CRTC_V_ACTIVE_HI]);
    *width = programmed ? (c[CRTC_H_ACTIVE] + 1u) * 8u : p->mon_width;
    *height = programmed ? (((uint32_t)c[CRTC_V_ACTIVE_HI] << 8 | c[CRTC_V_ACTIVE_LO]) + 1u) : p->mon_height;
}

// The raster's lines including the blanked ones (0: not known).  The file
// holds the front porch, the sync and the back porch, each less one.
static uint32_t raster_vtotal(const display_card_24ac_priv_t *p) {
    const uint8_t *c = p->crtc;
    uint32_t width, height;
    raster_size(p, &width, &height);
    if (!c[CRTC_H_ACTIVE])
        return card_monitor_vtotal(p->monitor);
    return height + c[CRTC_V_FRONT] + c[CRTC_V_SYNC] + c[CRTC_V_BACK] + 3u;
}

// The end of the scanned raster, as a VRAM offset: where the driver may put
// its engine operand aperture (the aperture always lies above the picture).
// Never below DISPLAY_CARD_24AC_APERTURE_FLOOR, so the engine's ordinary
// work in lower VRAM is not read as aperture commands at any mode.
static uint32_t raster_end(const display_card_24ac_priv_t *p) {
    uint64_t end = 0;
    if (p->display.bits && p->display.bits >= p->vram && p->display.bits < p->vram + DISPLAY_CARD_24AC_VRAM_SIZE)
        end = (uint64_t)(p->display.bits - p->vram) + (uint64_t)p->display.stride * p->display.height;
    return end > DISPLAY_CARD_24AC_APERTURE_FLOOR ? (uint32_t)end : DISPLAY_CARD_24AC_APERTURE_FLOOR;
}

// A pixel of less than 8 bits addresses the RAMDAC with its bits at the top
// and zeros below: the driver loads the colour of a 4 bpp pixel n at n << 4
// and of a 1 bpp one at n << 7 (vrom shift table, chip 0x2230: 07 04 00).
// The display is handed the palette by pixel value.
static void update_pixel_clut(display_card_24ac_priv_t *p) {
    const uint32_t bpp = display_bpp(p->display.format);
    const uint32_t shift = bpp < 8 ? 8 - bpp : 0;
    for (uint32_t i = 0; i < 256; i++)
        p->pixel_clut[i] = p->clut[(i << shift) & 0xFFu];
    p->display.clut_dirty = true;
}

// Apply the raster size in the CRTC file, which the driver writes before MODE,
// and the depth selected by the MODE register's top three bits.  The depth
// ladder is the cscSetMode table the vrom video driver writes from (chip
// 0x1F88; verified against the per-mode VPBlocks and the CountTbl 0x2A28):
//   MODE[7:5]  0x00  0x20  0x40  0xA0  0xC0
//   bpp           1     4     8    16    32
// There is NO 2-bpp mode.  When System 7 selects 8-bpp colour it writes MODE
// bits 0x40 (NOT 0xA0); mapping that to 8 bpp here is what makes the colour
// desktop render.  Other (unlisted) values keep the current format.
static void apply_mode_depth(display_card_24ac_priv_t *p, uint8_t mode_byte) {
    pixel_format_t f = p->display.format;
    switch (mode_byte & 0xE0u) {
    case 0x00u:
        f = PIXEL_1BPP_MSB;
        break;
    case 0x20u:
        f = PIXEL_4BPP_MSB;
        break;
    case 0x40u:
        f = PIXEL_8BPP;
        break;
    case 0xA0u:
        f = PIXEL_16BPP_555;
        break;
    case 0xC0u:
        f = PIXEL_32BPP_XRGB;
        break;
    default:
        break; // unlisted timing-only write — leave format unchanged
    }
    p->status_depth_code = depth_code_for_format(f);
    uint32_t width, height;
    raster_size(p, &width, &height);
    if (f != p->display.format || width != p->display.width || height != p->display.height) {
        p->display.format = f;
        apply_scanout(p, width, height);
        update_pixel_clut(p);
        p->display.shape_dirty = true;
        LOG_OBJ(p->card->object, 2, "24AC: MODE → %ux%u at %u bpp (stride %u)", width, height, display_bpp(f),
                p->display.stride);
    }
}

// === CLUT load ==============================================================

// Index-register write: latch the palette index and reset the R/G/B
// sub-counter so the next three data writes load that entry.
//
// The 24AC's RAMDAC port is active-low: the video driver writes the ONE'S-
// COMPLEMENT of both the palette index and each RGB component, and the
// RAMDAC inverts them back internally before they reach the colour store /
// pixel-lookup.  See the vrom cscSetEntries body — the index is staged as
// `NOT.B` ("CLUT loads inverted index byte", chip 0x203C) and each component
// as `NOT.B` ("RAMDAC wants inverted", chip 0x206A/0x2078/0x2082).  We undo
// the inversion at the port so clut[] holds true colours at true indices.
// (Without it, white/black still round-trip — they're complementary in both
// index AND colour, so the two missing inversions cancel — but every other
// entry lands at the wrong index with inverted components, scrambling the
// palette.)  The index is the pixel's address in the RAMDAC, not its value,
// below 8 bpp: see update_pixel_clut.
static void clut_set_index(display_card_24ac_priv_t *p, uint8_t idx) {
    ramdac_seq_set_waddr(&p->clut_seq, (uint8_t)~idx);
}

// Data-register write: accumulate R, G, B over three writes, commit, and
// auto-increment the index for a run-write.
static void clut_write_data(display_card_24ac_priv_t *p, uint8_t comp) {
    // Active-low RAMDAC: the driver writes ~component (see clut_set_index).
    uint8_t idx;
    if (ramdac_seq_write(&p->clut_seq, (uint8_t)~comp, &idx)) {
        const uint8_t *c = p->clut_seq.pending;
        p->clut[idx] = (rgba8_t){c[0], c[1], c[2], 255};
        update_pixel_clut(p);
    }
}

// === The acceleration engine ================================================
//
// Every engine behaviour reduces to "produce the software-equivalent
// result straight into the passive VRAM model".  The driver feeds the
// engine synchronously and never polls a busy flag, so there is no timing to
// model.

// Command flags the live cdev OR-s into the longword it writes through the
// active aperture, for BOTH the fill run-length and the copy length.  They sit
// above the bank-width count counter, so the engine takes only the low bits as
// the count and ignores them.
//   * bit 30 ($40000000) — "execute" marker: in the copy handshake it marks the
//     execute write (vs. the no-flag source latch); the fill always sets it.
//     See errata E8/E9.
//   * bit 31 ($80000000) — "decrement / backward direction": the cdev sets it on
//     an overlapping copy whose destination is ABOVE its source — a left-scroll
//     (ScrollRect right), where the engine must copy high→low so it doesn't
//     clobber the source before reading it.  Right-scrolls (dst<src, forward)
//     leave it clear.  memmove() already picks that direction from src vs dest,
//     so we only strip the flag from the count and step the source pointer in
//     the copy direction — but we MUST strip it: a left-scroll count arrives as
//     e.g. $8000017c, and taking that as the byte count copies ~2 GB (clamped to
//     end-of-VRAM), shredding the window.  See errata E11 (QCOD backward-copy
//     routine at $079E).
#define DISPLAY_CARD_24AC_ENGINE_CMD_FLAG 0x40000000u
#define DISPLAY_CARD_24AC_ENGINE_DIR_FLAG 0x80000000u
// The count is what's left after both command flags are stripped.
#define DISPLAY_CARD_24AC_ENGINE_COUNT_MASK (~(DISPLAY_CARD_24AC_ENGINE_CMD_FLAG | DISPLAY_CARD_24AC_ENGINE_DIR_FLAG))

// Replicate the latched 32-bit operand across `len` bytes of VRAM starting
// at passive offset `dest`, phase-aligned to absolute 4-byte VRAM columns
// (operand byte i lands wherever (addr & 3) == i).  This matches a hardware
// pattern engine that aligns its 4-byte pattern to the framebuffer; for a
// solid fill (operand = colour replicated ×4) the alignment is irrelevant.
static void engine_fill_run(display_card_24ac_priv_t *p, uint32_t dest, uint32_t len) {
    // Mask the command flag off the run length (errata E8): the cdev writes
    // `$40000000 | L`, e.g. a 640-byte scanline fill as $40000280.  Without
    // this the fill ran to end-of-VRAM; the boot desktop's top-to-bottom
    // full-width fills self-corrected (each scanline finalised by its own
    // fill), but the Apple menu's narrow bottom-up fills smeared into solid
    // white/black bands.  (The Part-A unit test wrote raw small run lengths
    // with no flag bit, so it never exercised this.)  Strip the direction flag
    // (bit 31) too — a fill's direction is immaterial (errata E11).
    len &= DISPLAY_CARD_24AC_ENGINE_COUNT_MASK;
    if (dest >= DISPLAY_CARD_24AC_VRAM_SIZE)
        return;
    if (len > DISPLAY_CARD_24AC_VRAM_SIZE - dest)
        len = DISPLAY_CARD_24AC_VRAM_SIZE - dest; // clamp to VRAM
    // Replicate the current pattern from where the last fill left it: the
    // phase is the run's, not the address's (the driver rotates the staged
    // row to the run's first long, and a run split at a stripe boundary
    // continues where the first part stopped).  An address-based phase
    // agreed only for runs starting on a multiple of the row length, and
    // seamed the dither of region-masked runs at 32 bpp.
    uint32_t plen = p->engine_pat_len ? p->engine_pat_len : 4u;
    uint32_t pos = p->engine_pat_pos;
    uint8_t *d = p->vram + dest;
    bool solid = true;
    for (uint32_t i = 1; i < plen; i++)
        solid = solid && p->engine_pat[i] == p->engine_pat[0];
    if (solid) {
        memset(d, p->engine_pat[0], len);
    } else {
        // Up to the start of the next period, then whole periods, then the
        // tail.
        uint32_t i = 0;
        for (; i < len && (pos + i) % plen; i++)
            d[i] = p->engine_pat[(pos + i) % plen];
        for (; len - i >= plen; i += plen)
            memcpy(d + i, p->engine_pat, plen);
        for (; i < len; i++)
            d[i] = p->engine_pat[(pos + i) % plen];
    }
    p->engine_pat_pos = (pos + len) % plen;
    p->fill_ops++;
    p->fill_bytes += len;
    display_mark_dirty(&p->display);
}

// Block copy through the active aperture (`CONTROL=$7F`).
// This is a VRAM→VRAM block copy driven by a two-write handshake (the path
// ScrollRect and window CopyBits use, RE'd from the live cdev — errata E9):
//
//   * a write WITHOUT the command flag latches the SOURCE: source offset =
//     (active addr − 0x400000), length = the low bits of the value;
//   * a write WITH the flag copies that many bytes from the latched source to
//     this dest (active addr − 0x400000).
//
// The engine's source pointer AUTO-INCREMENTS as it copies (errata E10): one
// latch can feed several executes.  The driver exploits this to split a copy
// that would straddle a 32 KB destination boundary into two executes from a
// SINGLE latch — e.g. a 512-byte scanline copy whose dest crosses $008000 is
// issued as `copy 120 → $7f88` then `copy 392 → $8000`, both reusing the one
// latched source, with the engine advancing the source by 120 between them.
// Pinning the source at the latched value (the original model) re-read the
// first bytes for the second execute, dribbling stale pixels at every
// boundary-crossing scanline — the dotted artifacts seen scrolling one line at
// a time.  Page-jump scrolls hid it because their copies rarely straddle a
// boundary.  So: step engine_copy_src by every executed length, IN the copy
// direction — decrement for a backward copy (bit 31, dst>src), so a split
// left-scroll scanline's follow-on execute lands on the right source (E11).
//
// `val` is the raw longword written through the active alias.  The earlier "the
// written longword IS the source pixels, store it at dest" model was an
// over-broad reading of an unverified inference: it stored the run-length/flag
// *command words* as pixels, which tore scrolled windows apart.  Every other
// CONTROL code is a pattern fill (engine_fill_run), never a copy.
static void engine_store_long(display_card_24ac_priv_t *p, uint32_t dest, uint32_t val) {
    if (!(val & DISPLAY_CARD_24AC_ENGINE_CMD_FLAG)) {
        // Source latch: remember where to copy FROM.  The length the driver
        // writes with it does not affect the copy.
        p->engine_copy_src = dest;
        return;
    }
    // Execute: copy `len` bytes from the source pointer to dest, then step
    // the pointer so a follow-on execute (same latch) continues on.  Strip
    // BOTH command flags (bit 30 execute + bit 31 direction) from the count.
    //
    // A backward copy (bit 31: the destination is above the source) names
    // the LAST longword of the run in both its latch and its execute: the
    // driver walks from the exclusive right end with its pointers pre-
    // decremented by 4.  So the run is [addr + 4 - len, addr + 4), and the
    // source pointer steps down by `len` for the next execute (errata E11).
    bool backward = (val & DISPLAY_CARD_24AC_ENGINE_DIR_FLAG) != 0;
    uint32_t len = val & DISPLAY_CARD_24AC_ENGINE_COUNT_MASK;
    uint32_t src = p->engine_copy_src;
    p->engine_copy_src = backward ? src - len : src + len; // step in copy direction
    if (backward) {
        if (len == 0 || len > src + 4u || len > dest + 4u)
            return;
        src = src + 4u - len;
        dest = dest + 4u - len;
    }
    if (src >= DISPLAY_CARD_24AC_VRAM_SIZE || dest >= DISPLAY_CARD_24AC_VRAM_SIZE || len == 0)
        return;
    if (len > DISPLAY_CARD_24AC_VRAM_SIZE - src)
        len = DISPLAY_CARD_24AC_VRAM_SIZE - src;
    if (len > DISPLAY_CARD_24AC_VRAM_SIZE - dest)
        len = DISPLAY_CARD_24AC_VRAM_SIZE - dest;
    memmove(p->vram + dest, p->vram + src, len); // source/dest may overlap
    p->copy_ops++;
    p->copy_bytes += len;
    display_mark_dirty(&p->display);
}

// === Unified register/engine dispatcher =====================================
// `off` is the full slot-relative offset (region_off + region-relative addr).
// An inspection (`peek`) reads the same value with no side effect.

static uint32_t reg_read(display_card_24ac_priv_t *p, uint32_t off, unsigned width, bool peek) {
    switch (off) {
    // --- Display side -------------------------------------------------------
    case DISPLAY_CARD_24AC_STATUS_OFFSET: {
        // STATUS byte: [2:0] depth (cdev), [3] class, [4] vertical blanking,
        // which the driver's CLUT-safe / VBL-sync poll waits on: it follows
        // the raster (nubus_card_beam), so the wait takes frame time.
        (void)peek;
        bool blank = nubus_card_beam(p->card, p->display.height, raster_vtotal(p), NULL);
        return (uint32_t)((p->status_depth_code & 7u) | (p->status_class_bit ? 0x08u : 0x00u) |
                          (blank ? DISPLAY_CARD_24AC_STATUS_BUSY : 0u));
    }
    case DISPLAY_CARD_24AC_VIDCTL_OFFSET:
        // The low bits are the card's own, whatever was written there
        return (uint32_t)((p->vidctl & ~DISPLAY_CARD_24AC_VIDCTL_ID_MASK) | DISPLAY_CARD_24AC_VIDCTL_ID);
    case DISPLAY_CARD_24AC_MODE_REG:
        return p->mode_reg;
    case DISPLAY_CARD_24AC_DEPTH_REG:
        return p->depth_reg;
    case DISPLAY_CARD_24AC_SENSE_CLK: {
        // Monitor sense read-back, keyed by which line the driver last drove
        // (vrom chip 0x9C-0x13A).  Primary probe drives all lines low (last
        // write 0) and expects (~read & 0xE0)>>5 == primary code.  The extended
        // probe drives one line and reads the other two; each pair of read-back
        // bits is inverted into two bits of the 6-bit ext code (see the disasm
        // BTST/BSET sequence — bit set in the read ⇒ 0 in the ext code).
        uint8_t e = p->sense_ext;
        switch (p->sense_last_write & 0xE0u) {
        case 0x00u: // primary probe
            return (uint32_t)(((uint8_t)(~p->sense_primary) & 7u) << 5);
        case 0x80u: // drove bit7 → ext bit5 = !read.bit6, ext bit4 = !read.bit5
            return (uint32_t)(((e & 0x20u) ? 0u : 0x40u) | ((e & 0x10u) ? 0u : 0x20u));
        case 0x40u: // drove bit6 → ext bit3 = !read.bit7, ext bit2 = !read.bit5
            return (uint32_t)(((e & 0x08u) ? 0u : 0x80u) | ((e & 0x04u) ? 0u : 0x20u));
        case 0x20u: // drove bit5 → ext bit1 = !read.bit7, ext bit0 = !read.bit6
            return (uint32_t)(((e & 0x02u) ? 0u : 0x80u) | ((e & 0x01u) ? 0u : 0x40u));
        default:
            return 0;
        }
    }
    // --- Engine side --------------------------------------------------------
    case DISPLAY_CARD_24AC_CONFIG_OFFSET:
        return (uint32_t)(p->config_variant_bit ? 0x01u : 0x00u);
    default:
        break;
    }
    // Top-of-bank carve-out [VRAM_VISIBLE .. active alias): the VRAM host
    // region stops at DISPLAY_CARD_24AC_VRAM_VISIBLE (so the framebuffer alias clears
    // the register pages and the operand aperture isn't shadowed by the MMU
    // VRAM slot).  Every byte here other than the operand longword is still
    // plain passive VRAM, so serve it from p->vram — otherwise this range
    // would be an unmapped hole.
    if (off >= DISPLAY_CARD_24AC_VRAM_VISIBLE && off < DISPLAY_CARD_24AC_ENGINE_ALIAS_OFFSET)
        return card_buf_read(p->vram, off, DISPLAY_CARD_24AC_VRAM_SIZE, width);
    // Active-bank alias reads are just the underlying passive VRAM.
    if (off >= DISPLAY_CARD_24AC_ENGINE_ALIAS_OFFSET &&
        off < DISPLAY_CARD_24AC_ENGINE_ALIAS_OFFSET + DISPLAY_CARD_24AC_VRAM_SIZE)
        return card_buf_read(p->vram, off - DISPLAY_CARD_24AC_ENGINE_ALIAS_OFFSET, DISPLAY_CARD_24AC_VRAM_SIZE, width);
    LOG_OBJ(p->card->object, 1, "24AC: unmodeled read off $%06x width %u", off, width);
    return 0;
}

static void reg_write(display_card_24ac_priv_t *p, uint32_t off, uint32_t val, unsigned width) {
    switch (off) {
    // --- CLUT / RAMDAC ------------------------------------------------------
    case DISPLAY_CARD_24AC_CLUT0_ADDR:
    case DISPLAY_CARD_24AC_CLUT_ADDR:
        clut_set_index(p, (uint8_t)val);
        return;
    case DISPLAY_CARD_24AC_CLUT0_DATA:
    case DISPLAY_CARD_24AC_CLUT_DATA:
        clut_write_data(p, (uint8_t)val);
        return;
    case DISPLAY_CARD_24AC_RAMDAC_CMD:
        LOG_OBJ(p->card->object, 4, "24AC: RAMDAC command = $%02x (accept-and-log)", (uint8_t)val);
        return;
    case DISPLAY_CARD_24AC_CLUT_CTL:
        LOG_OBJ(p->card->object, 4, "24AC: CLUT control strobe = $%02x (accept-and-log)", (uint8_t)val);
        return;
    // --- Display control ----------------------------------------------------
    case DISPLAY_CARD_24AC_VIDCTL_OFFSET:
        // Central video latch.  Bit 7 = slot-VBL-IRQ mask (1 = masked).
        // The driver enables by clearing bit 7, disables by setting it, and
        // the ISR pulses set→clear to acknowledge the pending IRQ — so a set
        // bit 7 always means "release the line now" (deassert), and a clear
        // bit 7 re-arms it for the next VBL.
        p->vidctl = (uint8_t)val;
        if (val & DISPLAY_CARD_24AC_VIDCTL_VBL_MASK) {
            p->vbl_enabled = false;
            nubus_deassert_irq(p->card);
        } else {
            p->vbl_enabled = true;
        }
        return;
    case DISPLAY_CARD_24AC_MODE_REG:
        p->mode_reg = (uint8_t)val;
        apply_mode_depth(p, (uint8_t)val);
        return;
    case DISPLAY_CARD_24AC_DEPTH_REG:
        p->depth_reg = (uint8_t)val;
        return;
    case DISPLAY_CARD_24AC_SENSE_CLK:
        // Drives the sense lines (bits 7-5, read back by the sense probe) and
        // bit-bangs the serial PLL (low bits).  Track the driven lines so the
        // sense read-back above can answer the probe; the clock program itself
        // has no modelled effect.
        p->sense_last_write = (uint8_t)val;
        LOG_OBJ(p->card->object, 4, "24AC: SENSE_CLK write $%02x (sense drive / PLL)", (uint8_t)val);
        return;
    // --- Engine -------------------------------------------------------------
    case DISPLAY_CARD_24AC_CONTROL_OFFSET:
        p->engine_mode = (uint8_t)val; // latch op mode for active-bank writes
        LOG_OBJ(p->card->object, 4, "24AC: engine: CONTROL = $%02x", p->engine_mode);
        return;
    default:
        break;
    }
    // CRTC timing register file (write-only): the raster size, taken at the
    // MODE write that follows
    if (off >= DISPLAY_CARD_24AC_CRTC_LO && off <= DISPLAY_CARD_24AC_CRTC_HI) {
        if (!((DISPLAY_CARD_24AC_CRTC_HI - off) & 3u))
            p->crtc[(DISPLAY_CARD_24AC_CRTC_HI - off) / 4u] = (uint8_t)val;
        LOG_OBJ(p->card->object, 4, "24AC: CRTC[$%06x] = $%02x", off, (uint8_t)val);
        return;
    }
    // Top-of-bank carve-out [VRAM_VISIBLE .. active alias): the operand
    // longword is intercepted above; every other byte is plain passive VRAM
    // (the VRAM host region stops at DISPLAY_CARD_24AC_VRAM_VISIBLE — see reg_read).
    if (off >= DISPLAY_CARD_24AC_VRAM_VISIBLE && off < DISPLAY_CARD_24AC_ENGINE_ALIAS_OFFSET) {
        card_buf_write(p->vram, off, DISPLAY_CARD_24AC_VRAM_SIZE, val, width);
        display_mark_dirty(&p->display);
        return;
    }
    // Active-bank alias (engine-transforming): off ∈ [0x400000, +VRAM).
    if (off >= DISPLAY_CARD_24AC_ENGINE_ALIAS_OFFSET &&
        off < DISPLAY_CARD_24AC_ENGINE_ALIAS_OFFSET + DISPLAY_CARD_24AC_VRAM_SIZE) {
        uint32_t dest = off - DISPLAY_CARD_24AC_ENGINE_ALIAS_OFFSET;
        // Operand commit.  The aperture is NOT at a fixed offset: the cdev
        // picks a per-slot base at init and the choice is configuration-
        // dependent -- measured, the same card and cdev use $3FE000 on a IIcx
        // and $3F8000 on a Power Macintosh 8100.  So it is recognised by
        // where it can be -- above the scanned raster (raster_end), which is
        // where the driver puts it at every mode, the 1152x870 raster at
        // 32 bpp ($3D2C00 bytes) included -- and by the command codes
        // written through the alias.  The pattern longwords the driver
        // staged at the passive aperture are already in VRAM, so they are
        // latched from there.  Anything else aimed above the raster is
        // engine CONTROL, never a fill: treating these as fills is what broke
        // patterned drawing (the row latches wrote the current colour over
        // the very pattern block the commit then read back).
        if (dest >= raster_end(p) && width == 4) {
            if (val == DISPLAY_CARD_24AC_COMMIT_CMD && dest + 4 <= DISPLAY_CARD_24AC_VRAM_SIZE) {
                // Operand commit: take the longword the driver staged at the
                // aperture as the current pattern.  This is the solid-colour
                // path (`bSETUP8`'s one-longword case).
                p->engine_operand = LOAD_BE32(p->vram + dest);
                memcpy(p->engine_pat, p->vram + dest, 4);
                p->engine_pat_len = 4;
                p->engine_pat_pos = 0;
                LOG_OBJ(p->card->object, 3, "24AC: engine: operand commit from $%06x ($%08x)", dest, p->engine_operand);
                return;
            }
            if ((val == DISPLAY_CARD_24AC_PATTERN_ROW_BYTES || val == 2 * DISPLAY_CARD_24AC_PATTERN_ROW_BYTES ||
                 val == 4 * DISPLAY_CARD_24AC_PATTERN_ROW_BYTES) &&
                dest + val <= DISPLAY_CARD_24AC_VRAM_SIZE) {
                // Pattern-row select.  The row is 8 pixels: 8, 16 or 32
                // bytes at 8, 16 or 32 bpp, and the command is its length
                // (QCOD bXMAIN8 $110A: 4 + patHMask).  QuickDraw expands an
                // 8x8 pattern into 8 rows and stages them at the aperture; before
                // each scanline's fill the driver points the engine at the
                // row that scanline needs, cycling 0..7 (the ROM's pattern
                // selector, offloaded).  Measured on the live cdev: the
                // select is interleaved BETWEEN the fills, one per row, and
                // is not followed by a commit.
                memcpy(p->engine_pat, p->vram + dest, val);
                p->engine_pat_len = val;
                p->engine_pat_pos = 0;
                return;
            }
            LOG_OBJ(p->card->object, 1, "24AC: engine: unmodeled aperture command $%08x at $%06x", val, dest);
            return;
        }
        if (!p->engine_enabled || width != 4) {
            // Oracle mode (engine off) or a narrow write the driver never
            // issues through the active bank — behave as plain VRAM so
            // nothing bus-errors and the model can be compared to the
            // driver's software fallback.
            card_buf_write(p->vram, dest, DISPLAY_CARD_24AC_VRAM_SIZE, val, width);
            display_mark_dirty(&p->display);
            return;
        }
        // CONTROL $7F is the block copy; every other code the accelerator
        // writes is a pattern fill: bXMAIN8 / rXMASK8 / slXMASK8 compute
        // (patHMask >> 2) = 1, 3, 7 for an 8-, 16- or 32-byte row, and
        // SetUpStretch writes 3 ahead of an 8-byte pattern.
        if (p->engine_mode != DISPLAY_CARD_24AC_MODE_COPY)
            engine_fill_run(p, dest, val); // longword value == run length
        else
            engine_store_long(p, dest, val); // source latch / copy execute
        return;
    }
    LOG_OBJ(p->card->object, 1, "24AC: unmodeled write off $%06x = $%08x width %u", off, val, width);
}

// === Memory interface (single dispatcher over every region) =================

// The sized handlers over one region's context: its offset within the card.
static uint32_t ac24_io_read(reg_ctx_t *c, uint32_t addr, unsigned width, bool peek) {
    return reg_read(c->p, c->region_off + addr, width, peek);
}
static void ac24_io_write(reg_ctx_t *c, uint32_t addr, uint32_t val, unsigned width) {
    reg_write(c->p, c->region_off + addr, val, width);
}

MEMORY_IFACE_SIZED(s_display_card_24ac_mem_iface, reg_ctx_t, ac24_io_read, ac24_io_write);

// === VROM load ==============================================================

// bpp → MODE register depth bits (vrom RE depth ladder; no 2-bpp mode).
static uint8_t modebits_for_format(pixel_format_t f) {
    switch (f) {
    case PIXEL_1BPP_MSB:
        return 0x00u;
    case PIXEL_4BPP_MSB:
        return 0x20u;
    case PIXEL_8BPP:
        return 0x40u;
    case PIXEL_16BPP_555:
        return 0xA0u;
    case PIXEL_32BPP_XRGB:
        return 0xC0u;
    default:
        return 0x40u;
    }
}
static pixel_format_t format_for_bpp(int bpp) {
    switch (bpp) {
    case 1:
        return PIXEL_1BPP_MSB;
    case 4:
        return PIXEL_4BPP_MSB;
    case 8:
        return PIXEL_8BPP;
    case 16:
        return PIXEL_16BPP_555;
    case 32:
        return PIXEL_32BPP_XRGB;
    default:
        return PIXEL_8BPP;
    }
}
// bpp → slot sPRAMRec savedMode byte (the depth sub-resource id; vrom RE):
// 1/4/8/16/32 bpp → 0x80/0x81/0x82/0x83/0x84 (no 0x?? for 2 bpp).
static uint8_t savedmode_for_bpp(int bpp) {
    switch (bpp) {
    case 1:
        return 0x80u;
    case 4:
        return 0x81u;
    case 8:
        return 0x82u;
    case 16:
        return 0x83u;
    case 32:
        return 0x84u;
    default:
        return 0x82u;
    }
}
// Monitor sister sRsrc id → the (primary, extended) sense pair the card
// reports on SENSE_CLK so PrimaryInit lands on that monitor.
//
// The vrom's own dispatch tables are the authority (chip 0x14E-0x171): a
// word-per-primary-code table, then a $FF-terminated (ext, monitor-id) list
// for each code that uses extended sense.  Codes 6 and 7 do; the rest take
// the default id $40+code.  Decoded:
//
//   primary 6 → (03,$6B) (0B,$6C) (23,$6D)
//   primary 7 → (2D,$80) (17,$81) (3A,$82)
//
// The monitor id is NOT a sResource id — it indexes the on-vrom timing
// directory at chip 0x62E, which is what actually picks the geometry.  Which
// id means which raster was measured by booting 7.5 once per code and reading
// the resulting GDevice's pixMap bounds:
//
//   $6B 640×480   $6C 832×624   $6D 1152×870
//   $81 640×480   $80 832×624   $82 1024×768
//
// Only the primary-6 trio is offered as a monitor (see the table below for
// why); the primary-7 row is recorded because it is measured fact and is what
// a 1024×768 monitor would need.  The codes agree with Apple's extended-sense
// assignments: $03/$0B/$23 are the three multiscan bands, $17 VGA, $2D the
// 16" (GoldFish) and $3A the 19".
//
// (The 800×600 and 640×870 sResources in the vrom image are not reachable
// from primary 6 or 7 at all; 640×870 is the primary-1 portrait default.)
// Every monitor this card offers is a primary-6 multisync, and the primary
// code is the seat's sense (card_init); the extended code is its row's
// `ext_sense` (the table below), which the substitute ROM's ExtMap mirrors
// (checked when it is generated).

// === Card vtable ============================================================

// Power-on register/engine/display state, shared by card_init and the /RESET
// hook (card_reset).  Restores exactly what the card's silicon presents at
// power-on WITHOUT touching VRAM, the declaration ROM, or the host memory-map
// regions — those persist across a warm /RESET, as the hardware does.  The
// slot's video mode (card_init only) is applied over these defaults by
// the caller; a warm reset keeps the power-on default because the mode is
// re-selected from the (battery-backed, un-reset) PRAM as the ROM re-boots.
// `cold` is true only for card_init.  A warm /RESET must leave VRAM alone --
// see the paragraph above, and card.h's contract -- so display_blank_raster(),
// which memsets stride * height bytes OF VRAM, runs only when cold; control.c
// and mach64gx.c likewise keep the previous frame across a warm reset.
static void set_poweron_defaults(display_card_24ac_priv_t *p, bool cold) {
    // VIDCTL: the slot VBL IRQ masked
    p->vidctl = DISPLAY_CARD_24AC_VIDCTL_VBL_MASK;
    p->vbl_enabled = false;
    p->mode_reg = 0x40u; // 8 bpp depth code in bits 7-5 (0x40 = code 2, vrom RE)
    p->depth_reg = 0;
    memset(p->crtc, 0, sizeof p->crtc);
    // Monitor sense reflects the CONNECTED monitor (p->mon_*, set at
    // card_init — default 640×480 multisync, ext code $03, or the slot's
    // video mode).  A warm /RESET must not "unplug" the display:
    // the boot ROM executes a 68k RESET early in StartBoot, and the
    // sensed monitor has to survive it or a chosen mode silently falls
    // back to the default monitor when PrimaryInit re-reads the lines.
    p->sense_primary = p->mon_sense_primary;
    p->sense_ext = p->mon_sense_ext;
    p->sense_last_write = 0;

    // CLUT write sub-state (index / R-G-B phase / accumulating entry).
    ramdac_seq_init(&p->clut_seq, 0);

    // Engine geometry bits, kept consistent with the large-VRAM framebuffer
    // we present; engine handshake latches idle.
    p->engine_enabled = true;
    p->engine_mode = DISPLAY_CARD_24AC_MODE_COPY;
    p->engine_operand = 0;
    memset(p->engine_pat, 0, sizeof p->engine_pat);
    p->engine_pat_len = 4;
    p->engine_pat_pos = 0;
    p->engine_copy_src = 0;
    p->status_depth_code = depth_code_for_format(PIXEL_8BPP);
    p->status_class_bit = true; // large-VRAM organisation
    p->config_variant_bit = true; // large-VRAM geometry variant

    // Connected-monitor geometry at 8 bpp.  cscSetMode (→ apply_mode_depth)
    // re-derives the pixel format and stride as the OS changes depth; the
    // power-on default matches the MODE register seed above so the
    // framebuffer alias has the right 8-bpp stride before the OS runs.
    // The framebuffer sits at VRAM offset 0 (a 24-bit ScrnBase reaches it
    // through the minor-slot alias).
    p->display.format = PIXEL_8BPP;
    apply_scanout(p, p->mon_width, p->mon_height); // 640 bytes/row at 8 bpp
    // Cold boot scans out black (already so at 8 bpp: index 0 of the seeded
    // ramp is black); go through the helper so a depth change stays right.
    // COLD ONLY: on a warm /RESET the DRAM keeps the previous frame.
    if (cold)
        display_blank_raster(&p->display);
    p->display.clut = p->pixel_clut;
    p->display.clut_len = 256;
    display_mark_all_dirty(&p->display);

    // Initial CLUT — grayscale ramp so the canvas isn't blank before the OS
    // programs a palette; the driver's first cscSetEntries overwrites it.
    display_seed_gray_ramp(p->clut);
    update_pixel_clut(p);
}

static bool video_mode_lookup(const char *id, const nubus_monitor_t **out_monitor, int *out_depth_bpp);
static bool startup_record(const slot_opts_t *e, uint8_t rec[8]);

// What the card answers in slot space, which the slot holder maps.
static void card_regions(nubus_card_t *card, nubus_regions_t *rs) {
    display_card_24ac_priv_t *p = card->priv;
    // Host-backed regions: VRAM (writable), declaration ROM (read-only).
    //
    // The VRAM host region covers only DISPLAY_CARD_24AC_VRAM_VISIBLE, the
    // part of the bank below the operand aperture: the aperture's page is a
    // device page (the operand region below), and host memory takes
    // precedence over a register window, so the host range must stop short of
    // it.  The board-config scratch and the operand aperture above it are
    // served by the operand region's passive fall-through (reg_read /
    // reg_write), so the whole bank remains addressable.
    nubus_region_host(rs, "display_card_24ac_vram", p->vram, p->slot_base, DISPLAY_CARD_24AC_VRAM_VISIBLE,
                      /*writable*/ true);
    // The declaration ROM the bus seated (declrom_seat)
    nubus_region_host(rs, "display_card_24ac_declrom", card->declrom,
                      p->slot_base + DISPLAY_CARD_24AC_DECLROM_BUS_OFFSET, DISPLAY_CARD_24AC_DECLROM_BUS_SIZE,
                      /*writable*/ false);
    // The frame buffer again in the card's 1 MB 24-bit window, slot offset
    // $s00000 (nubus_minor_slot_base): 24-bit-mode boot drawing writes there
    // until the base is rewritten to the 32-bit form.  In slots $C and $D the
    // window spans the register pages, which keep precedence over a mirror.
    nubus_region_alias_sized(rs, nubus_minor_slot_base(card->slot), p->slot_base, NUBUS_MINOR_SLOT_SIZE);

    nubus_region_device(rs, p->slot_base + DISPLAY_CARD_24AC_CLUT_PAGE, MEM_PAGE_SIZE, "display_card_24ac_clut",
                        &s_display_card_24ac_mem_iface, &p->ctx_clut);
    nubus_region_device(rs, p->slot_base + DISPLAY_CARD_24AC_D00_PAGE, MEM_PAGE_SIZE, "display_card_24ac_d00",
                        &s_display_card_24ac_mem_iface, &p->ctx_d00);
    nubus_region_device(rs, p->slot_base + DISPLAY_CARD_24AC_D40_PAGE, MEM_PAGE_SIZE, "display_card_24ac_d40",
                        &s_display_card_24ac_mem_iface, &p->ctx_d40);
    nubus_region_device(rs, p->slot_base + DISPLAY_CARD_24AC_D80_PAGE, MEM_PAGE_SIZE, "display_card_24ac_d80",
                        &s_display_card_24ac_mem_iface, &p->ctx_d80);
    // Carved-off top of the passive bank [DISPLAY_CARD_24AC_VRAM_VISIBLE,
    // 0x400000): the VRAM host region stops at DISPLAY_CARD_24AC_VRAM_VISIBLE so the
    // framebuffer alias clears the register pages.  This device region covers
    // the rest of the bank up to the active alias — it intercepts the operand
    // longword (0x3FE000) and serves every other byte as plain passive VRAM
    // (reg_read/reg_write fall through to p->vram), leaving no unmapped hole.
    nubus_region_device(rs, p->slot_base + DISPLAY_CARD_24AC_VRAM_VISIBLE,
                        DISPLAY_CARD_24AC_ENGINE_ALIAS_OFFSET - DISPLAY_CARD_24AC_VRAM_VISIBLE,
                        "display_card_24ac_operand", &s_display_card_24ac_mem_iface, &p->ctx_operand);
    // Active-bank alias: the engine-transforming mirror of the passive bank
    // (covers the operand commit window at +0x400000 too).
    nubus_region_device(rs, p->slot_base + DISPLAY_CARD_24AC_ENGINE_ALIAS_OFFSET, DISPLAY_CARD_24AC_VRAM_SIZE,
                        "display_card_24ac_engine", &s_display_card_24ac_mem_iface, &p->ctx_active);
}

static int card_init(nubus_card_t *card, config_t *cfg, const slot_opts_t *opts) {
    (void)cfg;
    display_card_24ac_priv_t *p = calloc(1, sizeof(*p));
    if (!p)
        return -ENOMEM;
    p->card = card;
    p->slot_base = nubus_slot_base(card->slot);

    // The slot's video mode ("rgb_640x480_8bpp", checked against this card's
    // catalog before the boot began) sets the power-on depth below; the
    // seeding step saves it in the slot's PRAM record (startup_record) so the
    // OS boots at it.
    int seeded_depth_bpp = 0;
    if (!opts->video_mode[0] || !video_mode_lookup(opts->video_mode, NULL, &seeded_depth_bpp))
        seeded_depth_bpp = 0;

    p->vram = calloc(1, DISPLAY_CARD_24AC_VRAM_SIZE);
    p->display.cpu_mem = p->vram; // CPU stores into it are tracked (display.h)
    p->display.cpu_mem_size = DISPLAY_CARD_24AC_VRAM_SIZE;
    if (!p->vram) {
        free(p);
        return -EINVAL;
    }

    // The monitor on the connector: its seat's row and sense code, or none
    // (every line open, the extended answer "nothing": PrimaryInit turns the
    // card off).  Stored as plug state so it survives the /RESET hook
    // (set_poweron_defaults derives sense + geometry from it).
    const nubus_monitor_t *monitor = nubus_entry_monitor(&display_card_24ac_kind, opts);
    p->mon_width = 640;
    p->mon_height = 480;
    p->mon_sense_ext = 0x3F;
    p->monitor = monitor;
    display_set_monitor(&p->display, monitor ? monitor->monitor : NULL);
    if (monitor) {
        p->mon_width = (uint16_t)monitor->width;
        p->mon_height = (uint16_t)monitor->height;
        p->mon_sense_ext = monitor->ext_sense;
    }
    p->mon_sense_primary = opts->sense;

    // Display starting state: 8 bpp at the connected monitor's geometry,
    // framebuffer at VRAM offset 0.  The vrom's video driver re-programs
    // depth/CLUT/timing at boot.  The power-on register/engine/display state
    // (and the grayscale CLUT ramp) is shared with the /RESET hook — see
    // set_poweron_defaults.
    set_poweron_defaults(p, /*cold*/ true);

    // Apply the slot entry's video_mode DEPTH over the power-on defaults
    // (the OS re-confirms it via the sResource + the seeded PRAM record).
    if (seeded_depth_bpp) {
        pixel_format_t f = format_for_bpp(seeded_depth_bpp);
        p->display.format = f;
        p->mode_reg = modebits_for_format(f);
        p->status_depth_code = depth_code_for_format(f);
        apply_scanout(p, p->mon_width, p->mon_height);
        update_pixel_clut(p);
    }

    card->priv = p;

    // Register/engine regions share the one dispatcher; each region's
    // reg_ctx carries its slot-relative base so reg_read/reg_write see full
    // slot offsets.  Registered AFTER the VRAM host region so the
    // operand-aperture page overlays it (last registration wins per page).
    p->ctx_clut = (reg_ctx_t){.p = p, .region_off = DISPLAY_CARD_24AC_CLUT_PAGE};
    p->ctx_d00 = (reg_ctx_t){.p = p, .region_off = DISPLAY_CARD_24AC_D00_PAGE};
    p->ctx_d40 = (reg_ctx_t){.p = p, .region_off = DISPLAY_CARD_24AC_D40_PAGE};
    p->ctx_d80 = (reg_ctx_t){.p = p, .region_off = DISPLAY_CARD_24AC_D80_PAGE};
    p->ctx_operand = (reg_ctx_t){.p = p, .region_off = DISPLAY_CARD_24AC_VRAM_VISIBLE};
    p->ctx_active = (reg_ctx_t){.p = p, .region_off = DISPLAY_CARD_24AC_ENGINE_ALIAS_OFFSET};

    return 0;
}

static void card_teardown(nubus_card_t *card, config_t *cfg) {
    (void)cfg;
    display_card_24ac_priv_t *p = card->priv;
    if (!p)
        return;
    free(p->vram);
    free(p);
    card->priv = NULL;
}

// Bus /RESET line (68k RESET instruction): return the card to power-on state.
// The rebooting boot ROM re-programs depth/CLUT/timing via the declaration
// ROM's video driver from here, and re-selects the configured mode from PRAM.
// VRAM, the declaration ROM, and the host memory-map regions are untouched.
static void card_reset(nubus_card_t *card, config_t *cfg) {
    (void)cfg;
    display_card_24ac_priv_t *p = card->priv;
    if (!p)
        return;
    nubus_deassert_irq(card); // drop any pending slot VBL IRQ before re-arm
    set_poweron_defaults(p, /*cold*/ false); // VRAM keeps the previous frame
    LOG_OBJ(card->object, 2, "24AC: display_card_24ac: /RESET → power-on state (8 bpp %u×%u)", p->mon_width,
            p->mon_height);
}

static void card_on_vbl(nubus_card_t *card, config_t *cfg) {
    (void)cfg;
    display_card_24ac_priv_t *p = card->priv;
    if (!p)
        return;
    if (p->vbl_enabled)
        nubus_assert_irq(card);
}

static display_t *card_display(nubus_card_t *card) {
    display_card_24ac_priv_t *p = card->priv;
    return p ? &p->display : NULL;
}

// The frame period of the scanned raster, its VBL rate: that of the monitor
// row of the raster's size (the pixel clock's PLL program is not modelled),
// or the connected monitor's.
static uint64_t card_frame_ns(nubus_card_t *card) {
    display_card_24ac_priv_t *p = card->priv;
    if (!p)
        return 0;
    const nubus_monitor_t *row = p->monitor;
    if (row && (p->display.width != row->width || p->display.height != row->height))
        for (const nubus_monitor_t *m = display_card_24ac_kind.monitors; m->id; m++)
            if (m->width == p->display.width && m->height == p->display.height)
                row = m;
    return card_monitor_frame_ns(row);
}

// The guest physical address of the first displayed byte: the VRAM sits at
// the bottom of the card's slot space.  0 while the blank is scanned.
static uint64_t card_fb_base(nubus_card_t *card) {
    display_card_24ac_priv_t *p = card->priv;
    return p ? display_guest_addr(&p->display, p->vram, DISPLAY_CARD_24AC_VRAM_SIZE, p->slot_base) : 0;
}

// The VRAM a power cycle loses (the bus default, card_slots_power_cycle).
static size_t card_vram(nubus_card_t *card, uint8_t **base) {
    display_card_24ac_priv_t *p = card->priv;
    *base = p ? p->vram : NULL;
    return p ? DISPLAY_CARD_24AC_VRAM_SIZE : 0;
}

// The checkpointed plain-data prefix, up to the first host pointer
CHECKPOINT_PREFIX(display_card_24ac_priv_t, display);

// === Checkpoint =============================================================
// VRAM is a private calloc (card_init), not part of the RAM image
// memory_map_checkpoint saves, so without these a restored machine comes back
// with a blank screen and a default palette until the guest redraws.
//
// Excluded on purpose: the two pointer members (card, vram), the construction
// fact beside them (slot_base), and the six
// reg_ctx_t region bindings at the tail -- each of those holds a back-pointer
// to this struct and is re-registered with the memory map by card_init, so
// writing them back from a checkpoint would install stale addresses.
//
// Save and restore share ONE field list, walked in both directions.  Two
// hand-mirrored lists are how a checkpoint stream silently goes out of step.
static void card_checkpoint_save(nubus_card_t *card, checkpoint_t *cp) {
    display_card_24ac_priv_t *p = card ? card->priv : NULL;
    if (!p)
        return;
    system_write_checkpoint_data(cp, p->vram, DISPLAY_CARD_24AC_VRAM_SIZE);
    checkpoint_save_prefix(cp, p, display_card_24ac_priv_t);
    display_head_save(cp, &p->display);
}

static void card_checkpoint_restore(nubus_card_t *card, checkpoint_t *cp) {
    display_card_24ac_priv_t *p = card ? card->priv : NULL;
    if (!p)
        return;
    system_read_checkpoint_data(cp, p->vram, DISPLAY_CARD_24AC_VRAM_SIZE);
    checkpoint_load_prefix(cp, p, display_card_24ac_priv_t);
    display_head_restore(cp, &p->display);

    // stride follows from the restored width and format, and the geometry
    // is decided against the VRAM like any mode change's.
    apply_scanout(p, p->display.width, p->display.height);
    update_pixel_clut(p);

    // Everything the frontend caches is now stale.
    display_mark_all_dirty(&p->display);
}

// The block: the VRAM, the registers and the display head, each its size in
// this build.
static bool card_checkpoint_check(checkpoint_t *cp, const char *path) {
    const uint64_t sizes[] = {DISPLAY_CARD_24AC_VRAM_SIZE, display_card_24ac_priv_t_cp_prefix, sizeof(display_head_t)};
    return checkpoint_check_record_sizes(cp, path, sizes, 3);
}

static const nubus_card_ops_t display_card_24ac_ops = {
    .init = card_init,
    .regions = card_regions,
    .teardown = card_teardown,
    .reset = card_reset,
    .on_vbl = card_on_vbl,
    .frame_ns = card_frame_ns,
    .display = card_display,
    .fb_base = card_fb_base,
    .vram = card_vram,
    .checkpoint_save = card_checkpoint_save,
    .checkpoint_restore = card_checkpoint_restore,
    .checkpoint_check = card_checkpoint_check,
};

// === Factory + kind descriptor ==============================================

// Advertised monitors.  The card is a 24-bit colour board (4 MB VRAM), so
// every one supports 1/4/8/16/32 bpp — there is NO 2-bpp mode (vrom RE depth
// ladder).  Each row's geometry is the raster the REAL vrom programs when the
// card reports that monitor's sense pair; see the sense notes above for the
// decode of the vrom's own dispatch tables and how the id↔geometry column was
// measured.  Getting this wrong is not a cosmetic labelling error: the vrom
// programs the guest's GDevice from the sensed monitor while the card scans
// out at the geometry named here, so a mislabelled row shreds the picture.
//
// (There is no "800 × 600" row.  The vrom does carry 800×600 sResources, but
// no sense code on this board reaches them — sister 0x6C is the 16" 832×624
// monitor.)
//
// Deliberately three rows, not more.  The card's primary-sense-7 monitors were
// measured too ($2D → 832×624, $17 → 640×480, $3A → 1024×768 on the real
// vrom), but the GENERIC sibling shares this table and its GS vrom
// personality (vrom68k/ops_boogie.s) is written around exactly the three
// 0x6B/0x6C/0x6D multisync spIDs (its SpidTab and ExtMap): a fourth row
// would leave a video sResource its PrimaryInit does not prune, so the
// substitute ROM's generation refuses it (gsvrom_tables_check).  Adding a
// monitor here means teaching that personality first.
static const int display_card_24ac_depths[] = {1, 4, 8, 16, 32, 0};
static const nubus_monitor_t display_card_24ac_monitors[] = {
    {.id = "rgb_640x480",
     .monitor = "13in_rgb",
     .width = 640,
     .height = 480,
     .depths = display_card_24ac_depths,
     .sense_code = 6,
     .srsrc_sister = 0x6B,
     .ext_sense = 0x03},
    {.id = "rgb_832x624",
     .monitor = "16in_rgb",
     .width = 832,
     .height = 624,
     .depths = display_card_24ac_depths,
     .sense_code = 6,
     .srsrc_sister = 0x6C,
     .ext_sense = 0x0B,
     .refresh_mhz = 74550,
     .vtotal = 667},
    {.id = "rgb_1152x870",
     .monitor = "21in_rgb",
     .width = 1152,
     .height = 870,
     .depths = display_card_24ac_depths,
     .sense_code = 6,
     .srsrc_sister = 0x6D,
     .ext_sense = 0x23,
     .refresh_mhz = 75000,
     .vtotal = 915},
    {0},
};

// The card's private state behind a view node (the view exists only on this
// card's kind, card_view.h).
static display_card_24ac_priv_t *node_priv(struct object *self) {
    nubus_card_t *card = (nubus_card_t *)object_data(self);
    return card ? card->priv : NULL;
}

// --- machine.nubus.slot[N].card.engine ---------------------------------------
// This card's own views, which its KIND declares (card_view.h).
static DEF_GETTER(eng_attr_enabled_get) {
    display_card_24ac_priv_t *p = node_priv(self);
    return val_bool(p && p->engine_enabled);
}
static DEF_SETTER(eng_attr_enabled_set) {
    if (in.kind != VK_BOOL) {
        value_free(&in);
        return val_err("engine.enabled: expected a boolean");
    }
    display_card_24ac_priv_t *p = node_priv(self);
    if (p)
        p->engine_enabled = in.b;
    value_free(&in);
    return val_none();
}
static DEF_GETTER(eng_attr_mode) {
    display_card_24ac_priv_t *p = node_priv(self);
    return val_uint(1, p ? p->engine_mode : 0);
}
static DEF_GETTER(eng_attr_operand) {
    display_card_24ac_priv_t *p = node_priv(self);
    return val_uint(4, p ? p->engine_operand : 0);
}
static DEF_GETTER(eng_attr_fill_ops) {
    display_card_24ac_priv_t *p = node_priv(self);
    return val_uint(8, p ? p->fill_ops : 0);
}
static DEF_GETTER(eng_attr_fill_bytes) {
    display_card_24ac_priv_t *p = node_priv(self);
    return val_uint(8, p ? p->fill_bytes : 0);
}
static DEF_GETTER(eng_attr_copy_ops) {
    display_card_24ac_priv_t *p = node_priv(self);
    return val_uint(8, p ? p->copy_ops : 0);
}
static DEF_GETTER(eng_attr_copy_bytes) {
    display_card_24ac_priv_t *p = node_priv(self);
    return val_uint(8, p ? p->copy_bytes : 0);
}
static const member_t engine_members[] = {
    {.kind = MK_ATTR,
     .name = "enabled",
     .doc = "Acceleration gate; clear to force the software-fallback path (the oracle)",
     .attr = {.type = VK_BOOL, .get = eng_attr_enabled_get, .set = eng_attr_enabled_set}},
    {.kind = MK_ATTR,
     .name = "mode",
     .doc = "Latched CONTROL op byte ($7F copy; $01/$03/$07 fill with an 8/16/32-byte pattern row)",
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, .get = eng_attr_mode}   },
    {.kind = MK_ATTR,
     .name = "operand",
     .doc = "Latched 32-bit fill/pattern operand",
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, .get = eng_attr_operand}},
    {.kind = MK_ATTR,
     .name = "fill_ops",
     .doc = "Diagnostic: hardware run-length fills executed by the engine",
     .attr = {.type = VK_UINT, .get = eng_attr_fill_ops}                                },
    {.kind = MK_ATTR,
     .name = "fill_bytes",
     .doc = "Diagnostic: total bytes filled by the engine",
     .attr = {.type = VK_UINT, .get = eng_attr_fill_bytes}                              },
    {.kind = MK_ATTR,
     .name = "copy_ops",
     .doc = "Diagnostic: hardware block-copy executes by the engine",
     .attr = {.type = VK_UINT, .get = eng_attr_copy_ops}                                },
    {.kind = MK_ATTR,
     .name = "copy_bytes",
     .doc = "Diagnostic: total bytes copied by the engine",
     .attr = {.type = VK_UINT, .get = eng_attr_copy_bytes}                              },
};
static const class_desc_t display_card_24ac_engine_class = {
    .name = "engine", .members = engine_members, .n_members = sizeof(engine_members) / sizeof(engine_members[0])};

// The card's views (card_view.h): the accelerator, kept out of the default
// SYSTEM tree.
static const card_view_t display_card_24ac_views[] = {
    {.name = "engine", .cls = &display_card_24ac_engine_class, .label = "Accelerator", .order = 50, .advanced = true},
    {0},
};

const nubus_card_kind_t display_card_24ac_kind = {
    .id = "display_card_24ac",
    .display_name = "Macintosh Display Card 24AC",
    .attach = CARD_ATTACH_NUBUS,
    .requires_vrom = true,
    // The substitute ROM drives the same monitors.
    .substitute = true,
    .monitors = display_card_24ac_monitors,
    .declrom_bus_size = DISPLAY_CARD_24AC_DECLROM_BUS_SIZE,
    .gsvrom = GSVROM_BOOGIE,
    .ops = &display_card_24ac_ops,
    .startup_record = startup_record,
    .views = display_card_24ac_views,
};

// === Video-mode selection ===================================================

// Parse "<monitor>_<N>bpp" (e.g. "rgb_640x480_8bpp") into (monitor, N): the
// monitor name is matched against display_card_24ac_monitors[] and N validated
// against that monitor's depth list.
static bool video_mode_lookup(const char *id, const nubus_monitor_t **out_monitor, int *out_depth_bpp) {
    return nubus_monitor_mode_lookup(display_card_24ac_monitors, id, out_monitor, out_depth_bpp);
}

// The slot's startup-mode record: the sPRAMRec the Monitors control
// panel saves -- BoardID $05FA, savedMode (the depth), and the monitor's
// sister sResource in the last two bytes, which must equal the sensed
// monitor or PrimaryInit resets the depth.
static bool startup_record(const slot_opts_t *e, uint8_t rec[8]) {
    const nubus_monitor_t *row = NULL;
    int depth = 0;
    if (!e->video_mode[0] || !video_mode_lookup(e->video_mode, &row, &depth))
        return false;
    const uint8_t r[8] = {0x05, 0xFA, savedmode_for_bpp(depth), 0, 0, 0, row->srsrc_sister, row->srsrc_sister};
    memcpy(rec, r, sizeof r);
    return true;
}
