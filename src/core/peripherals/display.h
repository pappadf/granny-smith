// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// display.h
// Display descriptor used by all display sources (machine-owned framebuffers
// on Plus, NuBus video cards on the glue030 family).  Consumers (WebGL
// renderer, PNG save/match, screen.* surface) read the descriptor every
// frame; the renderer additionally watches the per-resource dirty flags
// below to decide what to re-upload to the GPU.
//
// All fields are live-mutable: a card may change `bits`, `width`, `height`,
// `stride`, `format`, `clut`, or `clut_len` at any time.  Whenever it does,
// it sets the matching `*_dirty` flag.  The renderer clears the flag after
// consuming it.

#ifndef DISPLAY_H
#define DISPLAY_H

#include "common.h" // GS_UNIMPLEMENTED
#include "gs_assert.h"
#include <stdbool.h>
#include <stddef.h>

#include <stdint.h>
#include <string.h>

// Pixel encodings exposed by display sources.
typedef enum pixel_format {
    PIXEL_1BPP_MSB = 0, // 1 bpp packed, MSB = leftmost pixel (Plus, SE/30 builtin)
    PIXEL_2BPP_MSB, // 2 bpp packed, MSB-first; 4-entry CLUT
    PIXEL_4BPP_MSB, // 4 bpp packed, MSB-first; 16-entry CLUT
    PIXEL_8BPP, // 8 bpp indexed; 256-entry CLUT
    PIXEL_16BPP_555, // direct: 1-5-5-5 RGB, big-endian (Mac convention)
    PIXEL_32BPP_XRGB, // direct: 32 bpp [X][R][G][B] big-endian, X unused.
                      // The Apple 8•24 / JMFB's "millions of colours" mode
                      // uses this storage layout — QuickDraw and the JMFB
                      // driver agree the framebuffer is 4 bytes/pixel, but
                      // the RAMDAC scans only the RGB triple per pixel and
                      // discards the X byte (per the JMFB driver's TFBM30
                      // mode-data and the Designing Cards & Drivers
                      // "24bpp packed-pixel" terminology).  The 24-bit name
                      // describes the visible colour depth, not the storage.
    PIXEL_16BPP_565, // direct: 5-6-5 RGB, big-endian (same byte order as
                     // 5-5-5 above).  The natural format of the 3dfx
                     // Voodoo2's framebuffer and of the Mach64's
                     // CRTC_PIX_WIDTH=4 mode; appended after 32 bpp so the
                     // existing formats keep their values.
} pixel_format_t;

// The byte a display source should fill fresh VRAM with so a cold boot
// scans out BLACK, which is what a real monitor shows before the video
// circuitry starts driving it.
//
// Zero-filled VRAM is not black everywhere: 1 bpp is scanned out inverted
// (1 = black, 0 = white — the Mac convention), so an all-zero 1 bpp buffer
// is a WHITE screen, and that is what the user sees for the first second of
// a cold boot, before the ROM programs the card and paints anything.  Every
// other format already reads black at zero — the direct formats encode
// black as all-zero, and the indexed formats power up with an all-zero
// (i.e. black) CLUT — so this only has to special-case 1 bpp.
static inline uint8_t display_black_fill(pixel_format_t format) {
    return format == PIXEL_1BPP_MSB ? 0xFFu : 0x00u;
}

// Bits per pixel for a format.  A property of the encoding, not of the card
// that scans it out, so it lives with the enum: five display sources each
// carried a private copy of this switch, and two of them had fallen behind
// the enum (Ariel had no 32 bpp case, the RBV built-in had neither 16 nor
// 32), silently answering 8 for anything they had not been taught.
static inline uint32_t display_bpp(pixel_format_t format) {
    switch (format) {
    case PIXEL_1BPP_MSB:
        return 1;
    case PIXEL_2BPP_MSB:
        return 2;
    case PIXEL_4BPP_MSB:
        return 4;
    case PIXEL_8BPP:
        return 8;
    case PIXEL_16BPP_555:
    case PIXEL_16BPP_565:
        return 16;
    case PIXEL_32BPP_XRGB:
        return 32;
    }
    // Not a pixel_format_t this build knows.  Answering a plausible number
    // here is how a bad format becomes a wrong stride three layers away,
    // where it looks like a garbled screen rather than a missing case: the
    // 5-6-5 arm above was absent until 2026-09-16, and -Wswitch had been
    // saying so on every build of both targets for as long as the format
    // existed.  Nothing reached it -- the Mach64 selects 565 and computes its
    // own stride -- but the point of this function is to route every caller
    // HERE, which would have turned a latent 8-for-16 into a live one.
    GS_UNIMPLEMENTED("display_bpp: pixel format %d has no bits-per-pixel rule", (int)format);
    return 8;
}

// Single CLUT entry; rgba layout matches QuickDraw's RGBColor packed for
// host consumption (alpha is always 255 on Mac displays).
typedef struct rgba8 {
    uint8_t r, g, b, a;
} rgba8_t;

// Display descriptor.  Owned by whichever source (machine or NuBus card)
// drives the active display.  Consumers must not retain the pointer across
// frames — read fresh each frame and consume the dirty flags to learn
// which GPU resources need re-uploading.
//
// WHO APPLIES crt_response, AND WHY THE TWO CONSUMERS DIFFER ON PURPOSE
//
// The WebGL renderer applies it; `screen.save` and `screen.match` do not.
// That can look like a divergence to unify.  It is not:
//
//   * Capture answers "did the emulation produce the right bytes".  It emits
//     what the card put on the bus, which is byte-stable against the model
//     alone -- a regression reference that does not move when a monitor's
//     response table is corrected.
//   * The renderer answers "does this look like the monitor".  Applying the
//     response in the fragment shader is the correct place for it.
//
// Two Apple drivers pre-distort for a monitor with unequal channels: the
// JMFB's for the 21" RGB and the Quadra 700/900 ROM's for the 16" and 21" RGB
// (crt_response.h).  Captures of those carry the pre-distortion, so their
// white reads (255, 247, 214) rather than (255, 255, 255).
// tests/integration/iicx-video-modes/test.lua records the reasoning with the
// driver disassembly ($40FF7E06).  For the picture on the monitor use
// `recorder.snapshot`, which applies the curve as the renderer does.
//
// Unifying them would make four goldens depend on a table transcribed from
// Apple's driver, and make a gamma bug indistinguishable from an emulation bug
// in a diff.
//
// `dac_lut` is the other side of that line, and BOTH consumers apply it.  It
// is the card's own RAMDAC lookup in a direct-colour mode -- Control's
// RaDACal keeps its 256-entry table in the DAC path at 16 and 32 bpp, one
// lookup per channel, and MkLinux's console relies on it: it programs the
// Linux palette and draws by replicating the colour index into every pixel
// byte, letting the DAC expand it.  That table is what the card puts on the
// bus, the same way the CLUT is at 8 bpp, so capture applies it too (#147).
//
// `crt_response` models the physical response curve of the monitor on the
// far end of the cable.  Mac System 7's video drivers gamma-pre-correct
// every CLUT write per a per-monitor gamma table (see the JMFB driver's
// SetGamma / ProgramCLUT); on real hardware
// the CRT's phosphor/electron-gun gamma applies the inverse and the user
// sees a perceptually-neutral image.  Software displays have no CRT to
// cancel the pre-correction, so without modelling the monitor's response
// the gamma table shows through as a chromatic tint (Kong's blue
// attenuation surfaces as yellow on screen).  `crt_response` is the
// inverse LUT applied per channel at display time; identity means
// "no monitor response model — show what the card put on the bus."
//
// Layout: 3 × 256 bytes.  crt_response[c][v] = the perceptual output
// value when channel c receives byte v on the bus.  Channel order is
// R/G/B = 0/1/2.  The display source owns the storage; consumers read
// const.
//
// Dirty flags: producers set the relevant flag(s) at every mutation
// point; the renderer reads them at refresh time and clears them after
// consuming.  Flags are not mutually exclusive — e.g. an SE/30 alt-buffer
// swap changes only `bits` (fb_dirty); a JMFB depth change re-derives
// stride and format (shape_dirty); a CLUT entry write only touches the
// palette (clut_dirty).  shape_dirty implies the framebuffer texture
// must be reallocated and its contents re-uploaded; the renderer treats
// shape_dirty as fb-implying so producers don't need to set both.
//
// fb_dirty is exact: while it is false, `bits` (and the bytes it points
// at) are what the consumer last took (display_frame_shown).  The renderer
// trusts it and compares nothing.  Two kinds of producer keep it so:
//   * the card or chip, for every change it makes itself (a pointer swap,
//     an engine's drawing, a handler-served store, a conversion into a
//     buffer of its own): display_mark_dirty, or display_mark_rows when it
//     knows the rows;
//   * guest stores into a frame the CPU maps as host pages -- the machine's
//     RAM, or a card's VRAM it names in `cpu_mem` -- are tracked:
//     display_frame_shown write-watches the frame's pages (memory.h,
//     MEM_CODE_FB), and the first store into one marks that page's rows.
typedef struct display {
    uint32_t width; // pixels
    uint32_t height; // pixels
    uint32_t stride; // bytes per row in `bits`
    pixel_format_t format; // pixel encoding

    // Pixel aspect ratio: the physical shape of ONE framebuffer pixel on the
    // real monitor, as host-pixel width:height (par_w : par_h).  Most displays
    // are square (1:1) — the Macintosh XL screen mod even reshaped the raster to
    // 608x431 specifically to get square pixels.  The Lisa 2's native 720x364
    // raster is NOT square: its pixels are taller than wide, so the renderer
    // must stretch the vertical axis to avoid a squashed image.  0 in either
    // field means "square" (the consumer normalizes 0 -> 1), so producers that
    // don't care leave both zero.  This is display metadata only — `bits`,
    // `width`, `height`, and `stride` are unaffected, so PNG capture and
    // pixel-exact matching see the raw framebuffer regardless.
    uint32_t par_w; // pixel-aspect numerator (display pixel width);  0 => 1
    uint32_t par_h; // pixel-aspect denominator (display pixel height); 0 => 1

    const uint8_t *bits; // primary framebuffer; stride * height bytes
    const rgba8_t *clut; // 0/4/16/256-entry palette; NULL for direct formats
    uint32_t clut_len; // entries in clut (0 for direct formats)
    const uint8_t (*crt_response)[256]; // 3 × 256 bytes (R/G/B inverse gamma); NULL = identity
    const uint8_t (*dac_lut)[256]; // the card's DAC table in a direct-colour mode (see above); NULL = none

    bool fb_dirty; // `bits` contents may have changed (incl. pointer swap): rows [dirty_y0, dirty_y1)
    uint32_t dirty_y0, dirty_y1; // while fb_dirty: the rows that may have changed (y1 may exceed height)
    bool shape_dirty; // width/height/stride/format changed — texture needs reallocation
    bool clut_dirty; // CLUT entries changed
    bool response_dirty; // crt_response or dac_lut changed

    // The frame is being presented by someone else — the Voodoo2 under
    // the WebGPU takeover shows its own frames on an overlay canvas —
    // so `bits` is NOT refreshed per frame and the renderer must skip
    // its pixel upload (shape changes still apply: the canvas keeps
    // the card's geometry).  `sync_pixels` brings `bits` current on
    // demand (a screenshot, a checksum): call display_sync_pixels()
    // before READING bits.  NULL when bits are always current.
    bool presented_externally;
    void (*sync_pixels)(void *ctx);
    void *sync_ctx;

    // The host buffer `bits` lies in when the CPU maps that buffer as host
    // pages, page for page from its start (a card's VRAM): guest stores into
    // the frame are tracked (see the dirty flags above).  The machine's RAM
    // needs no naming.  NULL: the producer reports every change of `bits`.
    uint8_t *cpu_mem;
    uint32_t cpu_mem_size;
} display_t;

// ============================================================================
// Format authority
// ============================================================================
// Everything below is a property of pixel_format_t, not of the card that
// scans it out, so it lives with the enum.  Before 2026-09-16 each of these
// existed two to eight times across debug.c, nubus_class.c and the WebGL
// renderer, and the copies had drifted: display_bpp answered 8 for a 5-6-5
// format while nubus_class.c's copy answered 16, and the two disagreed about
// what an unknown format means (8 vs 0).

// 5-bit and 6-bit channels expanded to 8, by bit replication.  (v << 3) |
// (v >> 2) maps 31 to 255 and 0 to 0, and is exactly round(v * 255 / 31) at
// every input -- the WebGL shaders divide instead and land on the same values.
//
// These have been described as "three different 5-bit->8-bit expansions,
// disagreeing by 1 LSB".  Audited 2026-09-16: they do NOT disagree.  Every
// copy in the tree is this same replication, and the renderer's /31.0 is the
// identity above, not a rival.  The duplication is real -- it was six copies,
// counting the Voodoo2's two -- but the divergence is not, and an earlier
// version of this comment asserted a bare (v << 3) variant that does not
// exist anywhere.
static inline uint8_t display_expand5(uint8_t v) {
    return (uint8_t)((v << 3) | (v >> 2));
}
static inline uint8_t display_expand6(uint8_t v) {
    return (uint8_t)((v << 2) | (v >> 4));
}

// The inverse: 8-bit channels truncated into an x-5-5-5 / 5-6-5 pixel (the
// packing every chip's 16 bpp cursor, scaler and rasteriser path uses).
static inline uint16_t display_pack555(uint32_t r, uint32_t g, uint32_t b) {
    return (uint16_t)(((r >> 3) << 10) | ((g >> 3) << 5) | (b >> 3));
}
static inline uint16_t display_pack565(uint32_t r, uint32_t g, uint32_t b) {
    return (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
}

// The index of the 256-entry palette's colour nearest `rgb` (0xRRGGBB) by
// squared distance, the first on a tie: how a DAC that overlays true colour
// (a hardware cursor) is shown in an 8 bpp composite.
static inline uint32_t display_nearest_index(const rgba8_t clut[256], uint32_t rgb) {
    int r = (int)(rgb >> 16) & 0xFF, g = (int)(rgb >> 8) & 0xFF, b = (int)rgb & 0xFF;
    uint32_t best = 0, best_d = 0xFFFFFFFFu;
    for (uint32_t i = 0; i < 256; i++) {
        int dr = (int)clut[i].r - r, dg = (int)clut[i].g - g, db = (int)clut[i].b - b;
        uint32_t d = (uint32_t)(dr * dr + dg * dg + db * db);
        // Strictly closer only, so the lowest index wins a tie
        if (d < best_d) {
            best_d = d;
            best = i;
        }
    }
    return best;
}

// Where a raster's beam is, from time: `elapsed` cycles since its vertical
// blanking began (the producer's VBL), in a frame of `period` cycles.
// Returns true inside vertical blanking, with *line (optional) the line being
// scanned counting from the first active line (vactive..vtotal-1 in the
// blank).  `vtotal` 0 takes a plausible blank of a sixteenth of the active
// lines.  The one beam model every producer's sync and scan-line status bits
// read, so a guest that polls for blanking waits as long as hardware makes it.
bool display_beam(uint64_t elapsed, uint64_t period, uint32_t vactive, uint32_t vtotal, uint32_t *line);

// One hardware-cursor pixel, as a cursor's row decoder reports it.
#define DISPLAY_CURSOR_CLR0        0 // colour 0
#define DISPLAY_CURSOR_CLR1        1 // colour 1
#define DISPLAY_CURSOR_TRANSPARENT 2 // the frame shows through
#define DISPLAY_CURSOR_INVERT      3 // the frame's bytes inverted

// Decode row `row` of a cursor definition into codes[0..size-1]
// (DISPLAY_CURSOR_*): the per-chip half of a hardware-cursor overlay.
typedef void (*display_cursor_row_fn)(const void *ctx, uint32_t row, uint8_t *codes);

// Overlay a size x size hardware cursor on a composite frame `dst` (`stride`
// bytes a row, `width` x `height` pixels of `bpp` bytes, big-endian): the
// definition's pixel (ox, oy) lands at frame (px, py), and the walk stops at
// the frame's right and bottom edges.  `clr` holds the two colours already in
// the frame's own pixel format.  The clip walk shared by the Mach64 and the
// Rage 128; how a definition encodes its pixels is the decoder's (size <= 64).
void display_cursor_overlay(uint8_t *dst, uint32_t stride, uint32_t width, uint32_t height, uint32_t bpp, uint32_t px,
                            uint32_t py, uint32_t ox, uint32_t oy, uint32_t size, display_cursor_row_fn decode,
                            const void *ctx, const uint32_t clr[2]);

// The shell-facing name of a format.  One spelling, so machine.screen and a
// card's framebuffer node cannot disagree about what the guest is running.
static inline const char *display_format_name(pixel_format_t format) {
    switch (format) {
    case PIXEL_1BPP_MSB:
        return "1bpp";
    case PIXEL_2BPP_MSB:
        return "2bpp";
    case PIXEL_4BPP_MSB:
        return "4bpp";
    case PIXEL_8BPP:
        return "8bpp_clut";
    case PIXEL_16BPP_555:
        return "16bpp_555";
    case PIXEL_16BPP_565:
        return "16bpp_565";
    case PIXEL_32BPP_XRGB:
        return "32bpp_xrgb";
    }
    return "?";
}

// ============================================================================
// The checkpointed head of a descriptor
// ============================================================================
//
// Five producers -- builtin_rbv_video.c, builtin_se30_video.c, jmfb.c,
// display_card_24ac.c, display_card_824gc.c -- save the descriptor's scalar
// head with `system_write_checkpoint_data(cp, &display, offsetof(display_t,
// bits))`.  That puts a bare `pixel_format_t` into a positional, untagged
// stream, and `sizeof(enum)` is implementation-defined: a `-fshort-enums`
// build shifts every field after it, in five files at once -- five
// producers, not just the RBV.
//
// This is LATENT rather than live, and the reason is worth writing down so
// nobody "fixes" the gate instead: checkpoints carry the build id
// (`__DATE__ " " __TIME__`, force-recompiled every build), and a stream from a
// differently-compiled binary is refused before any of these bytes are read.
// The fix is still worth having: it stops the trap arming itself the day
// checkpoints become portable between the wasm and native builds.
//
// Fixed widths throughout, so the layout is the same on every target.  The
// producers write it through display_head_save / display_head_restore.
typedef struct display_head {
    uint32_t width, height, stride;
    uint32_t par_w, par_h;
    uint32_t format; // pixel_format_t, widened to a fixed width
} display_head_t;

static inline display_head_t display_head_of(const display_t *d) {
    display_head_t h = {0};
    if (d) {
        h.width = d->width;
        h.height = d->height;
        h.stride = d->stride;
        h.par_w = d->par_w;
        h.par_h = d->par_h;
        h.format = (uint32_t)d->format;
    }
    return h;
}

static inline void display_head_apply(display_t *d, const display_head_t *h) {
    if (!d || !h)
        return;
    d->width = h->width;
    d->height = h->height;
    d->stride = h->stride;
    d->par_w = h->par_w;
    d->par_h = h->par_h;
    // A stream that names a format this build does not have is corrupt, not
    // merely unknown -- fall back to the one format every producer can scan
    // rather than leaving the enum holding a value no switch handles.
    switch ((pixel_format_t)h->format) {
    case PIXEL_1BPP_MSB:
    case PIXEL_2BPP_MSB:
    case PIXEL_4BPP_MSB:
    case PIXEL_8BPP:
    case PIXEL_16BPP_555:
    case PIXEL_16BPP_565:
    case PIXEL_32BPP_XRGB:
        d->format = (pixel_format_t)h->format;
        break;
    default:
        d->format = PIXEL_1BPP_MSB;
        break;
    }
}

struct checkpoint;

// Save the head of `d` as one fixed-width block, tag "display.head"
// (display.c: this header stays free of checkpoint.h).
void display_head_save(struct checkpoint *cp, const display_t *d);

// Read what display_head_save wrote and apply it to `d`.
void display_head_restore(struct checkpoint *cp, display_t *d);

// The head as an entry of a card's CP_FIELD list (checkpoint.h): OP is
// system_write_checkpoint_data or system_read_checkpoint_data, and picks
// display_head_save or display_head_restore.
#define DISPLAY_HEAD_CP(OP, cp, d)                          DISPLAY_HEAD_CP_##OP((cp), (d))
#define DISPLAY_HEAD_CP_system_write_checkpoint_data(cp, d) display_head_save((cp), (d))
#define DISPLAY_HEAD_CP_system_read_checkpoint_data(cp, d)  display_head_restore((cp), (d))

// One pixel of a row, as RGB.
//
// `clut_len` of zero used to reach `idx % clut_len` and divide by zero; a
// direct format has no CLUT and an indexed one with an empty CLUT has
// nothing to look up, so both answer black.
static inline void display_pixel_rgb(const display_t *d, const uint8_t *src_row, uint32_t x, uint8_t out[3]) {
    const rgba8_t *clut = d->clut;
    const uint32_t clut_len = d->clut_len;
    uint8_t r = 0, g = 0, b = 0;
    uint32_t idx = 0;
    switch (d->format) {
    case PIXEL_1BPP_MSB: {
        int bit = (src_row[x >> 3] >> (7 - (x & 7))) & 1;
        r = g = b = bit ? 0 : 255; // 1 = black, 0 = white (Mac convention)
        goto done;
    }
    case PIXEL_2BPP_MSB:
        idx = (uint32_t)((src_row[x >> 2] >> ((3 - (x & 3)) * 2)) & 0x3);
        break;
    case PIXEL_4BPP_MSB:
        idx = (uint32_t)((src_row[x >> 1] >> ((1 - (x & 1)) * 4)) & 0xF);
        break;
    case PIXEL_8BPP:
        idx = src_row[x];
        break;
    case PIXEL_16BPP_555: {
        uint16_t v = RD_BE16(src_row + x * 2);
        r = display_expand5((uint8_t)((v >> 10) & 0x1F));
        g = display_expand5((uint8_t)((v >> 5) & 0x1F));
        b = display_expand5((uint8_t)(v & 0x1F));
        goto done;
    }
    case PIXEL_16BPP_565: {
        uint16_t v = RD_BE16(src_row + x * 2);
        r = display_expand5((uint8_t)((v >> 11) & 0x1F));
        g = display_expand6((uint8_t)((v >> 5) & 0x3F));
        b = display_expand5((uint8_t)(v & 0x1F));
        goto done;
    }
    case PIXEL_32BPP_XRGB:
        // [X][R][G][B] big-endian; the RAMDAC scans the RGB triple and
        // discards X (see the enum comment).
        r = src_row[x * 4 + 1];
        g = src_row[x * 4 + 2];
        b = src_row[x * 4 + 3];
        goto done;
    }
    if (clut && clut_len) {
        rgba8_t c = clut[idx % clut_len];
        r = c.r;
        g = c.g;
        b = c.b;
    }
done:
    // A direct-colour DAC table sits between the pixel and the cable.
    if (d->dac_lut) {
        r = d->dac_lut[0][r];
        g = d->dac_lut[1][g];
        b = d->dac_lut[2][b];
    }
    out[0] = r;
    out[1] = g;
    out[2] = b;
}

// One row of a framebuffer as packed RGBA, written at `out_rgba`, which must
// hold at least width*4 bytes.  `out_rgba` is a base pointer rather than a
// row index so the PNG writer can aim it past its per-row filter byte.
static inline void display_row_to_rgba(const display_t *d, uint32_t y, uint8_t *out_rgba) {
    const uint8_t *src_row = d->bits + (size_t)y * d->stride;
    for (uint32_t x = 0; x < d->width; x++) {
        uint8_t *px = out_rgba + x * 4;
        display_pixel_rgb(d, src_row, x, px);
        px[3] = 255;
    }
}

// Make `bits` current before reading them (a no-op for every display
// whose producer keeps them current).
static inline void display_sync_pixels(display_t *d) {
    if (d && d->sync_pixels)
        d->sync_pixels(d->sync_ctx);
}

// The rows [y0, y1) of `bits` changed (or may have): widen the dirty range.
static inline void display_mark_rows(display_t *d, uint32_t y0, uint32_t y1) {
    if (y1 <= y0)
        return;
    if (!d->fb_dirty) {
        d->fb_dirty = true;
        d->dirty_y0 = y0;
        d->dirty_y1 = y1;
        return;
    }
    if (y0 < d->dirty_y0)
        d->dirty_y0 = y0;
    if (y1 > d->dirty_y1)
        d->dirty_y1 = y1;
}

// `len` bytes at `host` changed (a handler-served store, an engine's
// write): the frame's rows they cover, if any, are dirty.
static inline void display_host_written(display_t *d, const uint8_t *host, uint32_t len) {
    if (!d->bits || !d->stride || host + len <= d->bits)
        return;
    size_t off = (size_t)(host - d->bits);
    if (off >= (size_t)d->stride * d->height)
        return;
    display_mark_rows(d, (uint32_t)(off / d->stride), (uint32_t)((off + len - 1) / d->stride) + 1);
}

// `bits` changed anywhere (or now points elsewhere).
static inline void display_mark_dirty(display_t *d) {
    d->fb_dirty = true;
    d->dirty_y0 = 0;
    d->dirty_y1 = UINT32_MAX;
}

// The consumer took the frame: every flag clears, and guest stores into the
// frame's host pages are watched again (display.c).  The renderer and the
// headless dirty audit call it; nothing else clears the flags.
void display_frame_shown(display_t *d);

// Mark everything the frontend caches from `d` stale (geometry, pixels,
// palette and response curve), as a construction or a restore must.
static inline void display_mark_all_dirty(display_t *d) {
    d->shape_dirty = true;
    d->clut_dirty = true;
    display_mark_dirty(d);
    d->response_dirty = true;
}

// Seed a 256-entry palette with an opaque grey ramp, the power-up CLUT that
// keeps the canvas from being blank before the guest's driver programs one
// (its first cscSetEntries overwrites it).
static inline void display_seed_gray_ramp(rgba8_t clut[256]) {
    for (int i = 0; i < 256; i++)
        clut[i] = (rgba8_t){.r = (uint8_t)i, .g = (uint8_t)i, .b = (uint8_t)i, .a = 255};
}

// Blank the visible raster of a fully-populated descriptor to black.
//
// Only `bits[0 .. stride*height)` is touched — NOT the whole VRAM
// allocation.  A card's buffer is mapped into the slot aperture in one piece
// and the framebuffer usually starts at an offset inside it (the 8•24 puts it
// at +0xA00), so filling the whole allocation writes bytes the guest can read
// that are not pixels at all.  Doing that changed what MacTest's video test
// saw on a IIcx and diverged the run — blank the raster, nothing else.
static inline void display_blank_raster(display_t *d) {
    if (!d || !d->bits || !d->stride || !d->height)
        return;
    memset((uint8_t *)d->bits, display_black_fill(d->format), (size_t)d->stride * d->height);
}

// ============================================================================
// The scanout transition
// ============================================================================
// Point a descriptor at a framebuffer, or refuse and blank it.
//
// This exists because many separate symptoms across the producers are one bug:
// the descriptor is assembled from guest registers and never checked against
// the buffer behind it, so `bits` and `stride * height` come from different
// authorities and a consumer reads past the end.  Measured instances:
//
//   - the JMFB's 16-bit VideoBase yields a 5,592,320-byte offset into a
//     2 MB VRAM -- 2.7x past the end, from one move.l
//   - display_card_824gc.c carries the identical val*32*8/3, and can
//     repoint the descriptor between two different allocations
//   - Civic masks its base into range, leaves stride unbounded, and never
//     checks base + stride*h
//   - PDM's depth and mode registers are independent: 640x870 at 16 bpp
//     advertises 1,113,600 bytes from a 614,400-byte blank buffer
//   - Control caps 2048x1536 -- 12 MB at 32 bpp against 4 MB of VRAM --
//     with stride taken from the raw, uncapped CR_PITCH
//   - the JMFB's power-on stride is hard-coded 640/8 while width can be
//     512, 640 or 1152
//
// Three of them already clamp their memset.  Clamping the FILL was never the
// problem: the descriptor kept the large geometry, so the consumer still read
// what the producer advertised.  The fix is that the geometry and the buffer
// are decided together, here, and cannot disagree afterwards.
//
// REFUSING, not clamping.  A descriptor that does not fit blanks -- the
// producer shows black, which is what a misprogrammed guest already gets on the
// paths that set `blanked` by hand.  Clamping would present a shortened raster
// that reads as an emulation bug rather than a guest one.
//
// `blank` is the producer's zero buffer and `blank_size` its real allocated
// size -- not its nominal VRAM size.  On refusal the geometry is reduced to
// what `blank` can actually back, so even the blanked descriptor is one the
// buffer satisfies.  Returns true when the requested scanout was accepted.
static inline bool display_set_scanout(display_t *d, const uint8_t *buf, size_t buf_size, uint32_t offset,
                                       uint32_t stride, uint32_t width, uint32_t height, uint8_t *blank,
                                       size_t blank_size) {
    if (!d)
        return false;

    // A row holds at most `stride` bytes: a width whose pixels need more
    // would have every consumer read the last row past the span checked
    // below, so the width is narrowed to what a row holds (the format is the
    // descriptor's, which every producer sets before calling).
    uint32_t bpp = display_bpp(d->format);
    if (bpp && (uint64_t)width * bpp > (uint64_t)stride * 8u)
        width = (uint32_t)((uint64_t)stride * 8u / bpp);

    // 64-bit throughout: stride comes from guest registers and can be a full
    // 32-bit value (Control's CR_PITCH), so stride * height overflows 32 bits
    // long before it stops being a plausible-looking number.
    uint64_t span = (uint64_t)stride * height;
    bool fits = buf && stride && height && width && (uint64_t)offset + span <= (uint64_t)buf_size;

    if (fits) {
        d->width = width;
        d->height = height;
        d->stride = stride;
        d->bits = buf + offset;
        return true;
    }

    // Refused.  Keep the width the guest asked for where it is harmless -- a
    // consumer sizes its canvas from it -- but bring stride and height down to
    // what `blank` holds, so the advertised span is backed.
    d->bits = blank;
    if (!blank || !blank_size || !stride) {
        d->height = 0;
        d->stride = 0;
        return false;
    }
    if (width)
        d->width = width;
    d->stride = stride;
    uint64_t rows = (uint64_t)blank_size / stride;
    if (rows > height)
        rows = height;
    d->height = (uint32_t)rows;
    memset(blank, display_black_fill(d->format), (size_t)stride * (size_t)rows);
    return false;
}

// The guest physical address of the first byte `d` scans, for a producer
// whose `bits` points into `store` -- a buffer the guest reaches at
// `store_addr`.  0 when `bits` is somewhere else (the blank, a composed
// frame, a private buffer): that frame is not in guest-addressable memory.
// This is what every framebuffer node's `base` reports (display_class.h).
static inline uint64_t display_guest_addr(const display_t *d, const uint8_t *store, size_t store_size,
                                          uint64_t store_addr) {
    if (!d || !d->bits || !store)
        return 0;
    uintptr_t bits = (uintptr_t)d->bits, lo = (uintptr_t)store;
    // Compared as integers: `bits` may point into a different allocation
    if (bits < lo || bits - lo >= store_size)
        return 0;
    return store_addr + (bits - lo);
}

// True when the visible raster still holds nothing but its power-on blank,
// i.e. the guest has not drawn.  A depth change reinterprets every byte, so
// the fill chosen at the old depth stops meaning black at the new one (0xFF
// is black at 1 bpp but index 255 -- white in the seeded ramp -- at 8 bpp).
// Test BEFORE changing the descriptor, re-blank after, so the new raster
// size is the one that gets filled.  A depth switch under a live desktop
// must keep its pixels, which is what this guards.
static inline bool display_raster_is_pristine(const display_t *d) {
    if (!d || !d->bits || !d->stride || !d->height)
        return false;
    uint8_t fill = display_black_fill(d->format);
    size_t n = (size_t)d->stride * d->height;
    for (size_t i = 0; i < n; i++)
        if (d->bits[i] != fill)
            return false;
    return true;
}

#endif // DISPLAY_H
