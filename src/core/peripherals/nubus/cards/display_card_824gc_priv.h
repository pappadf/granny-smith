// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// display_card_824gc_priv.h
// Internal (card-private) header shared by the two halves of the 8•24 GC
// model: display_card_824gc.c (the card shell — decl ROM, display registers,
// NuBus dispatch, CB bring-up and RPC transport) and the "GC QuickDraw"
// drawing engine, display_card_824gc_qd.c and its blit and text siblings
// (the C reimplementation of the drawing work the card's Am29000 firmware
// performed), whose state is the gc824_qd_t below.  Nothing outside the card
// model includes this; the public surface stays in display_card_824gc.h.

#ifndef DISPLAY_CARD_824GC_PRIV_H
#define DISPLAY_CARD_824GC_PRIV_H

#include "display_card_824gc.h"

#include "display.h"
#include "display_ramdac.h"
#include "jmfb_family.h"
#include "memory.h"
#include "nubus.h"

#include <stdbool.h>
#include <stddef.h> // offsetof — the checkpoint range
#include <stdint.h>

// Clip/blit mask geometry (1 bit per pixel over the largest raster any of
// the card's monitors has, 1152 x 870; the engine bounds every walk by the
// live raster inside it) and the cap on a stored/fetched QuickDraw region —
// shared by the engine's rasterizers and the shell's allocations.
#define GC824_CLIP_STRIDE 144
#define GC824_CLIP_ROWS   870
#define GC824_RGN_MAX     4096

// The register window's sparse backing: GC824_REGS_SIZE in 4 KB pages.
#define GC824_REG_PAGE  4096u
#define GC824_REG_PAGES (GC824_REGS_SIZE / GC824_REG_PAGE)

// Which buffer the display scans, recorded in the checkpoint so a restore
// rebuilds the descriptor against the same one (the two candidate stores are
// the accelerator DRAM and the standard-slot VRAM).
enum { GC824_SCAN_BLANK = 0, GC824_SCAN_DRAM = 1, GC824_SCAN_VRAM = 2 };

// === Bring-up state (for the object model + logging) ========================
typedef enum {
    GC_ST_RESET = 0, // power-on; no firmware
    GC_ST_BOOTED, // boot handshake done; CB published
    GC_ST_ARMED, // host armed the CB (reply mailbox + arm magic)
    GC_ST_ON, // acceleration kicked on (Control $0D / firmware kick)
    GC_ST_ERROR, // a hard bring-up gate failed
} gc_state_t;

// === The GC QuickDraw engine's state ========================================
// The drawing engine (display_card_824gc_qd.c, _blit.c, _text.c) keeps its
// state in a gc824_qd_t of its own, grouped by the engine part that owns
// each piece.  The card shell embeds one, starts and stops it, and calls the
// engine's checkpoint functions; it reads only the port's origin and the
// draw count for its log and introspection.  Every scalar has a fixed width:
// the engine's checkpoint writes the plain parts as they lie in memory.

// What the DrawMultiObject state opcodes set and the next primitive resolves
// (the GCQD marshaller stages drawing as a queue of opcode records; func $2D,
// SetPort, has the card interpret them).  Plain data.
typedef struct gc824_draw {
    uint8_t pat[4][8]; // pattern slots 1=pnPat 2=bkPat 3=fillPat (opPattern $71)
    int16_t align_x, align_y; // patAlign (op $75 which=1): pattern phase
    uint8_t pat_kind[4]; // 0 = classic 1-bit; 2 = RGB 2x2 dither (op $74);
                         // 3 = cached PixPat tile (op $72)
    uint32_t pat_cell[4][4]; // RGBPat resolved device pixels, cell 0..3
    uint8_t pat_pp[4]; // active pixpats index per slot (kind 3)
    uint8_t pat_slot; // active pattern slot selected by opWhichPat ($73)
    uint16_t mode; // current transfer mode (opMode $69); 8 = patCopy
    uint32_t fg, bg; // fg/bg PIXEL VALUES resolved from the RGBs of ops
                     // $64/$66 and $6B/$6D: bit 0 meaningful at 1 bpp, the
                     // low byte at 8 bpp
    uint32_t hilite; // hilite PIXEL (op $70 rgbHiliteColor; default low-mem
                     // HiliteRGB $0DA0): the $32/$3A bk<->hilite swap
    uint16_t op_rgb[3]; // opColor raw RGB: the blend weight / pin value for
                        // the arithmetic modes (pin EQU weight)
    int16_t pen_x, pen_y; // pen location (opPenLoc $68), GLOBAL coords
    uint16_t pen_hfrac; // pnLocHFrac (op $68 +2; default $8000): the pen's
                        // 16.16 fraction, threaded through text runs
    int16_t pen_w, pen_h; // pen size (opPenSize $6E)
} gc824_draw_t;

// The port func $2D accepted.  Plain data.
typedef struct gc824_port {
    uint32_t ptr; // thePort (staged at CB+$170+0): the card re-reads the
                  // LIVE port bounds at each drain.  GCQD flushes (func $26)
                  // BEFORE SetOrigin changes them, so a drained batch is
                  // single-origin, but it never re-stages the port record ($23AC)
    int16_t org_x, org_y; // the port's local->global origin:
                          // global = local - portBits.bounds.topLeft
                          // (staged at CB+$170+$14; 0 for the WMgr port)
    uint8_t accepted; // func $2D accepted the port: interpret its queue
} gc824_port_t;

// The interpreter's clip: the CURRENT clip and vis region records (raw QD
// region bytes).  Each op $6A/$6C REPLACES its region (QuickDraw semantics),
// so the drawable mask is rebuilt as clip AND vis, never intersected
// cumulatively; a restore rebuilds it from the regions.
typedef struct gc824_clip {
    uint32_t cliprgn_len, visrgn_len; // 0 = wide open
    int16_t rgn_ox, rgn_oy; // port origin the stored regions carry
    uint8_t *cliprgn, *visrgn; // GC824_RGN_MAX bytes each
    uint8_t *mask; // 1 bit/pixel drawable mask, GC824_CLIP_STRIDE x GC824_CLIP_ROWS
} gc824_clip_t;

// A cache entry: the host handle the card keys it by, and its bytes.
typedef struct gc824_cache_ent {
    uint32_t key; // host handle (the cache key); 0 = empty
    uint8_t *data;
    uint32_t size;
} gc824_cache_ent_t;

// Text (func $30 FontDownload, ops $67/$06).  The host downloads font data
// into card caches: type 8 = strikes (raw FontRec/NFNT bytes, keyed by the
// host handle), type 10 = Font-Manager width tables (0x434 bytes: 256 Fixed
// advances + a trailer holding the strike handle at +$410 and the gc24
// checksum at +$432).  op $67 selects the current font from the caches; op
// $06 renders with it.  The caches are NOT flushed on a restore: the host
// never re-downloads what it believes the card holds (gc824_font_caches_flush
// is for GC-OS bring-up and PQDInit fault recovery, when the host KNOWS).
typedef struct gc824_text {
    uint8_t font_info[26]; // op $67 font-info block (style/scale fields)
    uint32_t cur_strike_size;
    int32_t font_rr, wtab_rr; // round-robin replacement cursors
    gc824_cache_ent_t fonts[8], wtabs[4]; // type 8 / type 10
    uint8_t *cur_wt; // current width table (points into wtabs)
    uint8_t *cur_strike; // current strike (points into fonts)
} gc824_text_t;

// Type-5 cache: PixPats downloaded via func $0C (CachePixPat), keyed by the
// HOST PixPat Handle (the card keys its cache the same way: the host passes
// no card address and consumes none back).  The tile is expanded at cache
// time (PATCONVERT): every pixel resolved through the pattern's OWN
// ColorTable to a device pixel at the CURRENT screen depth.
typedef struct gc824_pixpat {
    uint32_t key; // PixPat host Handle; 0 = free
    uint16_t w, h; // tile bounds (powers of two, enforced at cache time)
    uint8_t fmt; // pixel_format_t the tile was resolved at
    uint32_t *pix; // w*h device pixels, row-major
} gc824_pixpat_t;
typedef struct gc824_pixpats {
    int32_t rr; // round-robin replacement cursor
    gc824_pixpat_t ent[4];
} gc824_pixpats_t;

typedef struct gc824_qd {
    gc824_draw_t draw; // the interpreter (display_card_824gc_qd.c)
    gc824_port_t port;
    gc824_clip_t clip;
    gc824_text_t text; // the text machinery (display_card_824gc_text.c)
    gc824_pixpats_t pixpats;
    uint8_t *blitmask; // func $15's per-blit mask (display_card_824gc_blit.c):
                       // rgnA AND rgnB AND rgnC, as the clip mask's geometry
    uint64_t draw_count; // primitives rasterized (introspection)
} gc824_qd_t;

// === Per-card private state =================================================

typedef struct display_card_824gc_priv display_card_824gc_priv_t;

// A device-region callback context: binds the card to the absolute physical
// base of the region it was registered for, so one memory_interface_t serves
// every accelerator/display region and dispatches on the full physical addr.
typedef struct {
    display_card_824gc_priv_t *p;
    uint32_t region_base; // absolute physical base of this region
} gc_reg_ctx_t;

// Field order IS the checkpoint format (the via_t / adb_t / asc_t idiom), and
// every field in that range has a fixed width (no enum, int or bool, whose
// sizes the compiler picks).  Every scalar the card must restore comes first, and card_checkpoint_save writes the
// single range ending at `card`.  A scalar added above that line is checkpointed
// automatically; a POINTER added above it restores a stale address, so every
// pointer, construction fact, heap cache and region context lives below the
// marker and is handled explicitly.
struct display_card_824gc_priv {
    rgba8_t clut[256];
    // The JMFB chip's registers.  This card IS an 8*24 with an accelerator
    // bolted on, so it carries the same chip, and the model is shared with
    // jmfb.c rather than ported into it (jmfb_family.h).
    // Plain data, so it rides the checkpointed range exactly as the loose
    // fields it replaced did.  Named `jmfb`, not `regs`: `regs` below is the
    // ACCELERATOR's register window, a different thing entirely.
    jmfb_regs_t jmfb;
    int32_t seeded_bpp; // boot depth from machine.nubus.video_mode (default 1):
                        // the depth the display powers up in, until the guest
                        // programs one (gc_write_pcbr0, gc_vidcomm).
    // ACDC RAMDAC palette load state (GC decl-ROM SetEntries path).
    ramdac_seq_t acdc; // palette index, R/G/B phase and the entry being loaded
                       // (card-local 0x04000000..0x07FFFFFF), backed as RAM so the
                       // video driver's write-then-read-back register probes and
                       // ACDC CLUT accesses behave; the few semantic registers
                       // (alive, MFB heartbeat, attach, kick) are intercepted.

    uint8_t state; // gc_state_t
    uint8_t booted; // boot handshake completed (CB published)
    uint8_t armed; // CB armed
    uint8_t gc_on; // Control $0D observed ($04000050 kick)
    uint32_t cb_nubus; // published NuBus(CB) address
    uint32_t expected_seq; // next RPC sequence expected
    uint32_t last_func; // last dispatched func code
    uint64_t rpc_count; // total RPCs serviced
    uint32_t queue_ack; // Transport-B bytes consumed so far
    uint32_t queue_base; // gcp address of the queue buffer (carved from free list)
    uint64_t queue_bytes; // total Transport-B bytes drained
    int32_t error; // last posted error (0 = none)
    // Am29000 serial command latch ($04C00000): the decl-ROM driver bit-bangs
    // 12-bit frames into it (serialWrite $39C6: one long write per bit,
    // bit 31, MSB first) and strobes $0440003C (CLR.L) after each frame;
    // the command is the last 12 bits at the strobe.  cardSync's delayTouch
    // also writes the register back, so the bits are not counted.  Command
    // 1 = run -> slot VBL generation on (enableCardVBL $304A); 3 =
    // idle/stop -> off (disableCardVBL $2FFA, also PrimaryInit's icache
    // echo-fill terminator).
    uint16_t risc_cmd_shift;
    uint8_t vbl_enabled; // slot VBL armed by RISC command 1

    // The CRTC's registers, each the last 12 bits shifted into the command
    // latch above when its cell at GC824_REG_CRTC was strobed.
    uint16_t crtc[16];
    uint8_t config_code; // the configuration the display scans (config below)

    // Written by card_checkpoint_save just before the range goes out, read
    // back by the restore: what the host pointers below pointed at.
    uint8_t scan_store; // GC824_SCAN_*: the buffer display.bits points into
    uint32_t scan_offset; // display.bits' offset in that buffer

    // ==================================================================
    // NOT in the checkpoint range above.  Handled explicitly, or not at all:
    //   * vram / sram / dram / regs -- CONTENTS saved beside the range
    //   * qd -- the drawing engine's state, which it saves itself after the
    //     card's (gc824_qd_save / gc824_qd_restore)
    //   * display / card / ctx_* -- embed pointers card_init rebuilds
    //   * blank -- allocated at card_init
    //   * config / fb_offset / mon_w -- rebuilt from config_code
    //   * force_decline -- a harness switch, not guest state (see below)
    // ==================================================================

    nubus_card_t *card; // back-pointer for IRQ helpers
    uint32_t slot_base; // standard slot space base ($Fs000000)
    uint32_t super_base; // super-slot space base ($s0000000)
    uint32_t gcp_base; // GCQD "gcp" CB window (standard slot; = card+$16C+$8C00)
    uint32_t minor_base; // the 1 MB frame-buffer mirror at slot offset $s00000 (nubus_minor_slot_base)

    // --- Display half (standard slot space) ---
    uint8_t *vram; // GC824_VRAM_SIZE
    display_t display;
    jmfb_bind_t jmfb_bind; // what `jmfb` acts on; rebuilt at init, never checkpointed
    // A refused VidComm scanout shows this instead (display_set_scanout);
    // GC824_DRAM_SIZE bytes, like the DRAM a mode would have scanned.
    uint8_t *blank;
    uint32_t mon_w; // the raster's visible width (the height is jmfb.raster_h)
    const struct nubus_monitor *monitor; // the connected monitor's row (NULL: none)
    bool mono; // the monitor is monochrome: it shows the blue output alone
    // The configuration the display scans: where its frame buffer sits in
    // DRAM and its row bytes at each depth.  The connected monitor's, until
    // the CRTC is loaded with its alternate (gc_apply_crtc).
    const struct gc824_config *config;
    uint32_t fb_offset; // the frame buffer's DRAM offset (config->fb_offset)

    // --- Accelerator (super-slot space) ---
    uint8_t *sram; // GC824_SRAM_SIZE (firmware code sink; plain RAM)
    uint8_t *dram; // GC824_DRAM_SIZE (firmware data + comm regions)
    uint8_t **regs; // GC824_REG_PAGES page pointers (NULL = a page never stored,
                    // reads zero) over the MFB / config / ACDC register space
    // The GC QuickDraw engine (display_card_824gc_qd.c and its two siblings).
    gc824_qd_t qd;
    bool force_decline; // harness switch (gc.force_decline): decline the drawing
                        // funcs ($2D/$15/$30) so the ROM path renders everything —
                        // the differential test oracle.  Not guest
                        // state: survives /RESET, cleared only at card_init.

    // Region contexts.
    gc_reg_ctx_t ctx_jmfb; // slot+$200000 display registers (standard slot)
    gc_reg_ctx_t ctx_super; // whole super-slot space (SRAM/DRAM/ctl/comm)
    gc_reg_ctx_t ctx_gcp; // the pages of the GCQD CB window in the mirror (aliases DRAM CB)
    gc_reg_ctx_t ctx_gcp_std; // the same pages at the slot base (where 24-bit mode reaches them)
};

// The layout above is load-bearing: card_checkpoint_save writes the range that
// ends at `card`.  If this fires, a member crossed the boundary -- re-check what
// the range now covers before touching it.
_Static_assert(offsetof(struct display_card_824gc_priv, card) < offsetof(struct display_card_824gc_priv, display),
               "`card` must lead the non-checkpointed block: it is the range boundary");

// === DRAM big-endian accessors ==============================================
// The comm protocol is big-endian longwords; the DRAM buffer holds them
// natively.  These raw accessors do NOT run the trigger check (the state
// machine uses them to write its own responses back).
static inline uint32_t dram_be32(display_card_824gc_priv_t *p, uint32_t off) {
    if (off + 4 > GC824_DRAM_SIZE)
        return 0;
    return LOAD_BE32(p->dram + off);
}
static inline uint16_t dram_be16(display_card_824gc_priv_t *p, uint32_t off) {
    if (off + 2 > GC824_DRAM_SIZE)
        return 0;
    return LOAD_BE16(p->dram + off);
}
static inline void dram_set_be32(display_card_824gc_priv_t *p, uint32_t off, uint32_t val) {
    if (off + 4 > GC824_DRAM_SIZE)
        return;
    STORE_BE32(p->dram + off, val);
}

// === Engine API (display_card_824gc_qd.c) ===================================
// The card shell calls into the drawing engine through these entry points;
// everything else in the engine is file-local.

// Drain entry: interpret `count` bytes of DrawMultiObject opcode records
// starting at DRAM offset `base`.
void gc824_interp(display_card_824gc_priv_t *p, uint32_t base, uint32_t count);
// func $15 StretchBits/CopyBits: rasterize the request block at CB+$58 if it
// is inside the accept envelope.  Returns 1 if drawn, 0 to decline (ROM path).
int gc824_stretchbits(display_card_824gc_priv_t *p);
// The address bits of a host pointer (see its definition).
uint32_t gc_host_strip(uint32_t ptr);

// func $0C CachePixPat: expand + cache a PixPat (type-5 cache).  Returns the
// RPC result (1 = cached, 0 = decline the whole draw to the ROM original).
int gc824_cache_pixpat(display_card_824gc_priv_t *p);
// func $2C FlushPixPat (key = the host PixPat Handle; 0 = flush all).
void gc824_pixpats_flush(display_card_824gc_priv_t *p, uint32_t key);
// func $30 FontDownload.  Returns the RPC result (1 = cached, 0 = decline).
int gc824_font_download(display_card_824gc_priv_t *p);
// Flush the font caches (PQDInit, boot, teardown).
void gc824_font_caches_flush(display_card_824gc_priv_t *p);

// The engine's life (display_card_824gc_qd.c): its buffers (0, or -ENOMEM
// with nothing held), freed with the caches; its checkpoint, written after
// the card's own records.  A restore rebuilds the clip mask from the
// regions it brings back.
int gc824_qd_init(gc824_qd_t *q);
void gc824_qd_free(gc824_qd_t *q);
void gc824_qd_save(gc824_qd_t *q, checkpoint_t *cp);
void gc824_qd_restore(gc824_qd_t *q, checkpoint_t *cp);
// Reset the interpreter's per-cycle QuickDraw drawing state (queue reset).
void gc824_reset_draw_state(display_card_824gc_priv_t *p);

#endif // DISPLAY_CARD_824GC_PRIV_H
