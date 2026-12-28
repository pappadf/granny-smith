// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// display_card_824gc.c
// "Apple Macintosh Display Card 8•24 GC" ("Dolphin") — HLE.  See
// display_card_824gc.h and, for the JMFB display half,
// docs/internals/core/peripherals/nubus/cards/display_card_8_24.md.
//
// Scope (this file): the CARD SHELL — the card presents the genuine v1.1
// declaration ROM (BoardId $2C), its JMFB-family display half boots a desktop,
// and the accelerator bring-up state machine makes the `.GraphAccel` driver
// believe a live Am29000 card booted (SRAM/DRAM windows, alive registers, the
// ACEFload byte sink, the boot handshake, CB arming, the RPC doorbell
// transport, the per-VBL heartbeat).  The drawing work itself — the
// DrawMultiObject interpreter, the rasterizers, the func $15 blit engine and
// the text machinery — is the "GC QuickDraw" engine in display_card_824gc_qd.c,
// reached through the gc824_* entry points in display_card_824gc_priv.h.
// Anything outside the engine's accept envelope *declines* (the safety net):
// QuickDraw's own ROM path renders it, so the desktop stays pixel-correct.
// gc.force_decline forces every drawing func down the ROM path — the
// differential test oracle.
//
// The firmware bytes are *stored, not executed*: SRAM/DRAM simply accept the
// driver's ACEFload writes into their backing buffers, which automatically
// satisfies the driver's own read-backs (the PublicOu signature, version
// words) — the HLE never runs the Am29000 code.

#include "display_card_824gc.h"

#include "card.h"
#include "card_buf.h"
#include "card_registry.h" // card_monitor_frame_ns, card_monitor_vtotal
#include "card_view.h"
#include "checkpoint.h"
#include "declrom.h"
#include "display.h"
#include "gsvrom.h"
#include "log.h"
#include "memory.h"
#include "memory_iface_sized.h"
#include "nubus.h"
#include "object.h"
#include "scheduler.h"
#include "system.h"
#include "system_internal.h"
#include "value.h"

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "display_card_824gc_priv.h"

LOG_USE_SHARED(mdc);

static pixel_format_t format_for_bpp(int bpp); // fwd (video-mode section)

// === Accelerator: bring-up state machine ====================================

static const char *state_name(gc_state_t s) {
    switch (s) {
    case GC_ST_RESET:
        return "reset";
    case GC_ST_BOOTED:
        return "booted";
    case GC_ST_ARMED:
        return "armed";
    case GC_ST_ON:
        return "gc-on";
    case GC_ST_ERROR:
        return "error";
    default:
        return "?";
    }
}

// The card's Boot/kernel initializes the comm regions when it sees the boot
// magic (the driver reads PublicIn+0x40C at the end of Control 2, so publish
// the CB address here, at magic-clear time, not on the later entry write).
static void gc_boot(display_card_824gc_priv_t *p) {
    // Clear the boot magic, exactly as the Am29000 Boot code does.
    dram_set_be32(p, GC824_DRAM_PUBLICIN + GC824_PI_MAGIC, 0);

    // Initialize the CB image.
    dram_set_be32(p, GC824_DRAM_CB + GC824_CB_STATUS, GC824_CB_INIT);
    p->cb_nubus = p->super_base | (GC824_DRAM_OFFSET + GC824_DRAM_CB); // NuBus(0x4C007000)
    // The args area and free-list heap are addressed by GCQD relative to the
    // gcp window (standard slot): it reconstructs card pointers as
    // (gcp & $FFF00000) | (ptr & $FFFFF), so those pointers must be gcp-relative
    // (not super-slot) to land inside GC824_GCP_WINDOW and reach the DRAM CB.
    dram_set_be32(p, GC824_DRAM_CB + GC824_CB_ARGSOFF, p->gcp_base + GC824_CB_ARGSAREA);
    // Queue-buffer one-block free list: {size, next=0}.
    uint32_t free_base = p->gcp_base + GC824_CB_FREEAREA;
    dram_set_be32(p, GC824_DRAM_CB + GC824_CB_FREEPTR, free_base);
    // GCQD carves the drawing queue from this block, returning free_base + 8
    // (past the {size,next} header) — the base the Transport-B stream lives at.
    p->queue_base = free_base + 8;
    // Queue drain progress (CB+$1C8) is a POINTER in the same gcp-window
    // domain as GCQD's write pointer $B0(C)/$B8(C) — NOT a byte count.
    // QDDone's "is card done" check ($8710) is `CB+$1C8 >= $B8(C)`; with the
    // queue empty the card is idle at the buffer base.  (A byte count here
    // never reaches the pointer and QDDone spins forever — Marathon froze on
    // its FPS-overlay draw exactly this way.)
    dram_set_be32(p, GC824_DRAM_CB + GC824_CB_QUEUE_ACK, p->queue_base);
    uint32_t cb_local = GC824_DRAM_OFFSET + GC824_DRAM_CB; // card-local 0x0C007000
    uint32_t free_size = (GC824_CB_FREE_END_LOCAL - (cb_local + GC824_CB_FREEAREA) - 8u);
    dram_set_be32(p, GC824_DRAM_CB + GC824_CB_FREEAREA + 0, free_size);
    dram_set_be32(p, GC824_DRAM_CB + GC824_CB_FREEAREA + 4, 0);

    // Clear GCQD's private context region so its offscreen-list lock starts
    // unlocked (myflag/peer 0, list head 0) — the Am29000 firmware would zero
    // this shared scratch at GC-OS bring-up; the HLE must do the same.  A
    // fresh GC-OS boot also starts with empty caches.
    memset(p->dram + GC824_DRAM_GCTX, 0, GC824_GCTX_SIZE);
    gc824_font_caches_flush(p);
    gc824_pixpats_flush(p, 0);

    // Fill the runtime PublicOu fields the kernel would (sig/version already
    // arrived as stored ACEF bytes; synthesize the signature too so the check
    // passes regardless of which section carried it).
    dram_set_be32(p, GC824_DRAM_PUBLICOU + GC824_PO_SIG, GC824_PUBLICOU_SIG);
    dram_set_be32(p, GC824_DRAM_PUBLICOU + GC824_PO_MSTICKS, 0);
    dram_set_be32(p, GC824_DRAM_PUBLICOU + GC824_PO_SENSE, p->jmfb.sense_code);
    dram_set_be32(p, GC824_DRAM_PUBLICOU + GC824_PO_DEPTH, display_bpp(p->display.format));
    dram_set_be32(p, GC824_DRAM_PUBLICOU + GC824_PO_ROWBYTES, p->display.stride);
    dram_set_be32(p, GC824_DRAM_PUBLICOU + GC824_PO_VSIZE, p->display.height);
    dram_set_be32(p, GC824_DRAM_PUBLICOU + GC824_PO_FBCFG, 0);

    // Stamp the VidComm firmware tag: from now on the decl-ROM video driver
    // routes every cscSetMode through the VidComm block (programMode $3568
    // tests this magic), handing the card the new geometry explicitly — how
    // runtime depth switches (the Monitors panel) reach the model.  Real
    // hardware behaves the same way: the tag only exists once the GC-OS has
    // booted, so the driver-Open boot mode always takes the direct path.
    dram_set_be32(p, GC824_DRAM_VIDCOMM + GC824_VC_MAGIC_OFF, GC824_VC_MAGIC);

    // Publish NuBus(CB) where the driver polls for it.
    dram_set_be32(p, GC824_DRAM_PUBLICIN + GC824_PI_CBADDR, p->cb_nubus);

    p->booted = true;
    p->expected_seq = 0;
    p->state = GC_ST_BOOTED;
    LOG_OBJ(p->card->object, 2, "8*24 GC: boot handshake: CB published at NuBus $%08x (free %uB)", p->cb_nubus,
            free_size);
}

// RPC (Transport A) dispatch — executed synchronously inside the doorbell write
// handler (the HLE is infinitely fast).  Returns the completion status word
// (3 = OK / 0xB = error).
static uint32_t gc_dispatch_func(display_card_824gc_priv_t *p, uint32_t func, uint32_t *out_result) {
    uint32_t result = 0;
    uint32_t statusw = GC824_STATUSW_OK;
    switch (func) {
    case 0x00: // ping
        result = 0;
        break;
    case 0x01: // HELLO — reset the sequence, return args-area offset
        p->expected_seq = 0;
        result = 1;
        dram_set_be32(p, GC824_DRAM_CB + GC824_CB_ARGSOFF, p->gcp_base + GC824_CB_ARGSAREA);
        // Seed the comm-mode word from the HELLO param (CB+0x04 aliases arg0).
        break;
    case 0x02: // liveness pass — Status $0A returns this (must be 1)
        result = 1;
        break;
    case 0x11: // goodbye — state reset
        result = 0;
        break;
    case 0x12: // memory config: {logical, physical, size} bank bookkeeping
    case 0x13:
    case 0x14: // slot-mask no-op
    case 0x16: // main-screen pair
        result = 0;
        break;
    case 0x17: { // PQDInit / register screen (CB+0x604 = {ScrnBase in, ctx out})
        uint32_t scrnbase = dram_be32(p, GC824_DRAM_CB + 0x604);
        // ctx token GCQD stores as comm+$182 (its cache-descriptor handle) and
        // threads through its bottlenecks, building per-context structures off
        // it (the offscreen-GWorld list lock at ctx+$C0, walked in 32-bit mode).
        // It must be a private card region — NOT the CB window (gcp_base), whose
        // blit scratch at CB+$58.. would overwrite the lock's peer word and spin
        // GCQD forever.  Hand out the dedicated super-slot GCTX region.
        uint32_t ctx = p->super_base | (GC824_DRAM_OFFSET + GC824_DRAM_GCTX);
        dram_set_be32(p, GC824_DRAM_CB + 0x604 + 4, ctx);
        // PQDInit is also the fault-recovery re-init: the real handler
        // flushes all 11 caches — drop the font + PixPat caches.
        gc824_font_caches_flush(p);
        gc824_pixpats_flush(p, 0);
        LOG_OBJ(p->card->object, 2, "8*24 GC: func $17 PQDInit: ScrnBase=$%08x -> ctx=$%08x", scrnbase, ctx);
        // Result 1 = registered OK — sub_61B0 checks this (== 1) and $884A
        // posts error 4 ("having difficulty") otherwise.
        result = 1;
        break;
    }
    case 0x26: // submit + sync (resets the queue) / $38 checkpoint (no reset)
    case 0x38: {
        // Args {bufferBase, byteCount}.  Most bytes are already drained
        // incrementally (gc_drain_queue on CB+$1C0); catch up to the
        // authoritative byteCount here in case the last append wasn't published.
        uint32_t cnt = dram_be32(p, GC824_DRAM_CB + GC824_CB_ARGSAREA + 4);
        if (p->gc_accel && cnt > p->queue_ack) {
            if (p->queue_ack == 0)
                gc824_reset_draw_state(p);
            gc824_interp(p, p->queue_base + p->queue_ack, cnt - p->queue_ack);
            p->queue_bytes += cnt - p->queue_ack;
            p->queue_ack = cnt;
        }
        // Drain progress is a gcp-window POINTER (see gc_boot); the submit's
        // byteCount arg is authoritative for how far this batch reached.
        dram_set_be32(p, GC824_DRAM_CB + GC824_CB_QUEUE_ACK, p->queue_base + cnt);
        if (func == 0x26) {
            // sub_7C56 resets the host's write pointers after every $26
            // submit: the next cycle re-marshals from the buffer start.
            p->queue_ack = 0;
            dram_set_be32(p, GC824_DRAM_CB + GC824_CB_QUEUE_PUB, 0);
        }
        // func $26 (submit+sync) ENDS the port epoch: on the real card the
        // DrawMultiObject activation — and the origin/clip it captured in the
        // func-$2D prologue — dies with the batch (pump status $C9), and the
        // host clears its last-synced-port cache (sub_7C56 clears C+$C8), so
        // the next drawing record ALWAYS re-stages CB+$170 from the live
        // GrafPort and re-sends func $2D ($6684/$66AC/$6702).  Mirroring that
        // here is what keeps a mid-session SetOrigin (the cdev list LDEF)
        // coherent: never interpret another buffer on a stale origin.
        // func $38 is the mid-batch checkpoint — the batch (and port) live on.
        if (func == 0x26)
            p->gc_accel = false;
        result = 0;
        break;
    }
    // --- Drawing surface: decline to the ROM path (the safety net) ---
    // The decline convention is result == 0: for func $15 the host reads
    // "0 = declined → run the ROM blit" (1 = card drew it); for func $2D
    // (SetPort) the result's bit 0 is "accept" (else fall back to ROM for the
    // whole port).  Returning 0 for both makes GCQD render every primitive via
    // QuickDraw's own ROM bottlenecks — the safety net.
    case 0x15: // StretchBits (CopyBits): accelerate the accept-envelope, else
        // decline (result 0 → host runs the ROM blit).  Runs synchronously here,
        // so it lands in the framebuffer in RPC order relative to the queued
        // geometry (drawn at the preceding func $26 submits).  NOT gated on
        // gc_accel: GCQD flushes with func $26 (which ends the port epoch)
        // immediately BEFORE each blit, and the next $2D only accompanies the
        // next queued batch — a gc_accel gate here auto-declines every blit.
        // The request block is self-contained (its own dst base/depth/regions),
        // and gc_stretchbits accepts only screen-destination requests.
        result = (!p->force_decline && gc824_stretchbits(p)) ? 1 : 0;
        break;
    case 0x2D: { // SetPort — accept the port so its geometry queue is interpreted.
        // The staged record at CB+$170 (built by GCQD $4774): +0 thePort,
        // +$E the port pixmap's baseAddr, +$14 its BOUNDS — the port's
        // local→global mapping (window content is drawn in port-LOCAL
        // coordinates; global = local − bounds.topLeft; the WMgr port's
        // bounds are (0,0) so the desktop never exposed this).
        // Accept only ports that target the SCREEN at a supported depth;
        // gc.force_decline (the differential test oracle)
        // declines everything → the ROM path renders the same scene.
        //
        // The screen test reads the LIVE thePort's baseAddr, NOT the staged
        // +$E copy: GCQD does not refresh +$E per SetPort — it leaves the
        // screen base there even when thePort is an OFFSCREEN GrafPort (e.g.
        // Norton's installer draws its caution text into an off-screen bitmap
        // then CopyBits it into the dialog).  Trusting the stale +$E made the
        // card accept that offscreen port as the screen and paint the
        // off-screen-bound text onto the real screen at origin (0,0).  The
        // real card resolves the port synchronously in the func-$2D prologue
        // (text_13264 bus-master-maps the live GrafPort) — do the same:
        // old-style GrafPort → baseAddr at thePort+2 (portBits.rowBytes at +6
        // never has the top two bits set); CGrafPort → portVersion at +6 has
        // both top bits set → portPixMap handle at +2, then PixMap.baseAddr.
        uint32_t tport = dram_be32(p, GC824_DRAM_CB + 0x170) & 0x00FFFFFFu;
        uint32_t pbase;
        if ((memory_debug_read_uint16(tport + 6) & 0xC000u) == 0xC000u) {
            uint32_t pmh = memory_debug_read_uint32(tport + 2) & 0x00FFFFFFu;
            uint32_t pm = memory_debug_read_uint32(pmh) & 0x00FFFFFFu;
            pbase = memory_debug_read_uint32(pm);
        } else {
            pbase = memory_debug_read_uint32(tport + 2);
        }
        uint32_t screen = p->super_base | (GC824_DRAM_OFFSET + p->fb_offset);
        bool depth_ok = p->display.format == PIXEL_1BPP_MSB || p->display.format == PIXEL_8BPP ||
                        p->display.format == PIXEL_16BPP_555 || p->display.format == PIXEL_32BPP_XRGB;
        result = (!p->force_decline && depth_ok && pbase == screen) ? 1 : 0;
        if (result) {
            p->gc_org_y = (int16_t)(0 - (int16_t)dram_be16(p, GC824_DRAM_CB + 0x170 + 0x14));
            p->gc_org_x = (int16_t)(0 - (int16_t)dram_be16(p, GC824_DRAM_CB + 0x170 + 0x16));
            p->gc_port_ptr = dram_be32(p, GC824_DRAM_CB + 0x170);
        }
        p->gc_accel = (result != 0); // gate the interpreter on port acceptance
        LOG_OBJ(p->card->object, 3, "8*24 GC: func $2D SetPort %s (org %d,%d)", result ? "accepted" : "declined",
                p->gc_org_x, p->gc_org_y);
        break;
    }
    case 0x0C: // CachePixPat — expand + cache a patType-1 PixPat (type 5).
        // Declining makes the host fall back to the ROM original for the
        // whole draw (sub_1530 returns -1), so the oracle switch and any
        // out-of-envelope pattern degrade safely.
        result = !p->force_decline ? (uint32_t)gc824_cache_pixpat(p) : 0;
        break;
    case 0x2C: // FlushPixPat (DisposePixPat) — one long arg: the handle.
        gc824_pixpats_flush(p, dram_be32(p, GC824_DRAM_CB + GC824_CB_ARGSAREA));
        result = 1;
        break;
    case 0x30: { // FontDownload — cache the strikes/width tables so ops $67/$06
        // draw text on-card; any failure (or the oracle switch, or an
        // unsupported depth) declines: the host rolls back its checksum and
        // draws text unaccelerated (the safety net).  Accepted at every
        // port-accepted depth (1/8/16/32 — same set as func $2D): the glyph
        // cores render through the depth-generic gc_px, and the real Rev B card
        // accelerates text at the direct depths too.
        bool text_depth_ok = p->display.format == PIXEL_1BPP_MSB || p->display.format == PIXEL_8BPP ||
                             p->display.format == PIXEL_16BPP_555 || p->display.format == PIXEL_32BPP_XRGB;
        result = (!p->force_decline && text_depth_ok) ? (uint32_t)gc824_font_download(p) : 0;
        break;
    }
    default:
        if (func > 0x3B) {
            // Unknown function — flag the sequence/error bits.
            dram_set_be32(p, GC824_DRAM_CB + GC824_CB_STATUS, dram_be32(p, GC824_DRAM_CB + GC824_CB_STATUS) | 0x11u);
            statusw = GC824_STATUSW_ERR;
            LOG_OBJ(p->card->object, 1, "8*24 GC: RPC unknown func $%02x", func);
        } else {
            // A known-but-unimplemented func: succeed benignly (bookkeeping).
            result = 0;
            LOG_OBJ(p->card->object, 1, "8*24 GC: func $%02x accepted (no-op)", func);
        }
        break;
    }
    *out_result = result;
    return statusw;
}

// Doorbell (CB+0x14 = -1): run the pending RPC to completion, in place.
static void gc_rpc(display_card_824gc_priv_t *p) {
    p->rpc_count++;
    // Processing marker — func $02 "returns 1 by construction".
    dram_set_be32(p, GC824_DRAM_CB + GC824_CB_RESULT, 1);
    uint32_t func = dram_be32(p, GC824_DRAM_CB + GC824_CB_FUNC);
    uint32_t seq = dram_be32(p, GC824_DRAM_CB + GC824_CB_SEQ);
    p->last_func = func;

    uint32_t result = 0, statusw;
    if (func != 1 && seq != p->expected_seq) {
        // Sequence desync (GCQD fault recovery relies on the seq-error bits).
        LOG_OBJ(p->card->object, 1, "8*24 GC: RPC seq desync: got %u expected %u (func $%02x)", seq, p->expected_seq,
                func);
        dram_set_be32(p, GC824_DRAM_CB + GC824_CB_STATUS, dram_be32(p, GC824_DRAM_CB + GC824_CB_STATUS) | 3u);
        statusw = GC824_STATUSW_ERR;
    } else {
        statusw = gc_dispatch_func(p, func, &result);
        // HELLO resets the sequence: the host zeroes its counter (comm+$20) and
        // the *first* post-HELLO RPC therefore carries seq 0 (post-increment),
        // so the card must expect 0 next — not 1.  (An off-by-one here desyncs
        // that first ping → error bit → GCQD re-HELLOs forever.)
        p->expected_seq = (func == 1) ? 0 : seq + 1;
    }

    // Complete: result, status word, host-side status mirror, clear doorbell.
    dram_set_be32(p, GC824_DRAM_CB + GC824_CB_RESULT, result);
    dram_set_be32(p, GC824_DRAM_CB + GC824_CB_STATUSW, statusw);
    uint32_t mirror = dram_be32(p, GC824_DRAM_CB + GC824_CB_STATUSMIR);
    if (mirror)
        memory_debug_write_uint32(mirror, statusw); // bus-master into host RAM
    dram_set_be32(p, GC824_DRAM_CB + GC824_CB_DOORBELL, 0);
    LOG_OBJ(p->card->object, 3, "8*24 GC: RPC func $%02x seq %u -> result $%08x status $%x", func, seq, result,
            statusw);
}

// Transport B (CB+0x1C0 bytes published): drain the opcode stream.  Draining
// happens INCREMENTALLY as the host publishes bytes — not batched at the
// func-$26 submit — so accelerated geometry lands in the FB in the same
// temporal order as the ROM-declined ops (text, CopyBits) the Finder draws
// between publishes; a later batch would paint over that ROM output.  The host
// resets the buffer (CB+$1C0 drops) after a func-$26 submit; we detect that as
// the start of a new drawing cycle and reset the interpreter state.
static void gc_drain_queue(display_card_824gc_priv_t *p) {
    uint32_t pub = dram_be32(p, GC824_DRAM_CB + GC824_CB_QUEUE_PUB);
    // A publish value BELOW the high-water mark is NOT a buffer reset: GCQD's
    // $1C0 counter lags one batch behind the func-$38 checkpoint (whose args
    // carry the authoritative count that already advanced queue_ack).
    // Re-interpreting from 0 here replayed the whole cycle after every
    // checkpoint — each ZoomRects/DragGrayRgn XOR frame re-XORed once per
    // step, leaving un-erased outline residue (window-open zoom, window
    // drag).  The REAL cycle reset is the func-$26 submit (sub_7C56 resets
    // the write pointers) — handled there; a lagging counter is ignored.
    if (pub < p->queue_ack)
        return;
    if (pub == p->queue_ack)
        return;
    uint32_t n = pub - p->queue_ack;
    if (p->gc_accel) {
        if (p->queue_ack == 0)
            gc824_reset_draw_state(p); // start of a cycle: QuickDraw defaults
        gc824_interp(p, p->queue_base + p->queue_ack, n);
    }
    p->queue_bytes += n;
    p->queue_ack = pub;
    // Publish drain progress as a gcp-window POINTER (buffer base + consumed),
    // the domain QDDone compares against $B8(C) — see gc_boot.
    dram_set_be32(p, GC824_DRAM_CB + GC824_CB_QUEUE_ACK, p->queue_base + pub);
}

// The depths a VidComm request may name: what format_for_bpp decodes, with
// 24 (programMode's name for the direct 32-bit mode) folded to 32.  Its
// default case maps anything else to 8 bpp, so it cannot be the check.
static bool gc_vidcomm_depth_ok(uint32_t bpp) {
    return bpp == 1 || bpp == 2 || bpp == 4 || bpp == 8 || bpp == 16 || bpp == 24 || bpp == 32;
}

// VidComm mode change: the video driver published new geometry (see the
// header block).  Apply it to the display and clear the ack byte the host
// polls.  The FB base stays inside the DRAM aperture at every shipped mode
// (0x11400 at both 1 and 8 bpp — guest-probed); reject anything that doesn't
// decode rather than tearing the display.  Decoding is not enough: the
// raster must also FIT the 2 MB DRAM, which is display_set_scanout's call --
// a 1152x870 monitor at 32 bpp is 4608 x 870 ~ 4 MB, a legitimate-looking
// request the DRAM cannot back.  This path used to set bits and stride
// directly, and the renderer (and this card's own drawing engine) read and
// wrote past the DRAM.
//
// Before the GC OS has booted, the record's page still holds downloaded
// firmware bytes (stored, never run), so a GO pattern there that does not
// decode as a mode change is left alone (`booted` false): only the substitute
// ROM's driver, which has no firmware to boot, publishes a real request then.
static void gc_vidcomm(display_card_824gc_priv_t *p, bool booted) {
    uint32_t vc = GC824_DRAM_VIDCOMM;
    uint32_t fbbase = dram_be32(p, vc + GC824_VC_FBBASE);
    uint32_t rowbytes = dram_be32(p, vc + GC824_VC_ROWBYTES);
    uint32_t bpp = dram_be32(p, vc + GC824_VC_BPP);
    uint32_t scanlines = dram_be32(p, vc + GC824_VC_SCANLINES);
    uint32_t fboff = fbbase & 0x0FFFFFFFu; // card-local
    bool decodes = fboff >= GC824_DRAM_OFFSET && fboff - GC824_DRAM_OFFSET < GC824_DRAM_SIZE && rowbytes >= 8 &&
                   rowbytes <= 8192 && scanlines >= 1 && scanlines <= 2048 && gc_vidcomm_depth_ok(bpp);
    if (!decodes && !booted)
        return;
    dram_set_be32(p, vc + GC824_VC_GO, 0); // consume the request
    if (decodes) {
        int b = (bpp == 24) ? 32 : (int)bpp; // programMode folds 32 -> 24
        // `scanlines` is programMode's ADJUSTED scan count (the direct modes
        // add +5/+60 blank/overscan lines — 545 for 640×480×32) — a CRT
        // total, NOT the visible height.  The visible geometry is the
        // monitor's; only narrow the width if rowBytes can't hold it.
        uint32_t width = p->mon_w;
        if (rowbytes * 8u / (uint32_t)b < width)
            width = rowbytes * 8u / (uint32_t)b;
        uint32_t height = p->jmfb.raster_h ? p->jmfb.raster_h : 480u;
        p->display.format = format_for_bpp(b);
        bool fits = display_set_scanout(&p->display, p->dram, GC824_DRAM_SIZE, fboff - GC824_DRAM_OFFSET, rowbytes,
                                        width, height, p->blank, GC824_DRAM_SIZE);
        p->display.shape_dirty = true;
        display_mark_dirty(&p->display);
        LOG_OBJ(p->card->object, fits ? 2 : 0,
                "8*24 GC: VidComm mode change%s: fb=$%08x rowBytes=%u bpp=%u scanlines=%u",
                fits ? "" : " does not fit the DRAM (blanked)", fbbase, rowbytes, bpp, scanlines);
    } else {
        LOG_OBJ(p->card->object, 1, "8*24 GC: VidComm mode change rejected: fb=$%08x rowBytes=%u bpp=%u scanlines=%u",
                fbbase, rowbytes, bpp, scanlines);
    }
    dram_set_be32(p, vc + GC824_VC_ACK, 0); // ack: host polls byte 0 == 0
}

// After any guest write into DRAM, check the watched comm-region longwords and
// react.  Writes may be byte/word/long; the driver issues these as MOVE.L, so
// reading the full longword back is robust.
static void gc_check_triggers(display_card_824gc_priv_t *p) {
    // VidComm mode-change request (geometry published + go raised).  Also
    // before the boot handshake: the substitute ROM's driver changes depth
    // this way and never boots the GC OS.
    if (dram_be32(p, GC824_DRAM_VIDCOMM + GC824_VC_GO) == 0x80000000u)
        gc_vidcomm(p, p->booted);
    if (!p->booted) {
        if (dram_be32(p, GC824_DRAM_PUBLICIN + GC824_PI_MAGIC) == GC824_BOOT_MAGIC)
            gc_boot(p);
        return;
    }
    // Arm: reply-mailbox address + arm magic.
    if (!p->armed && dram_be32(p, GC824_DRAM_CB + GC824_CB_STATUS) == GC824_ARM_MAGIC) {
        p->armed = true;
        if (p->state < GC_ST_ARMED)
            p->state = GC_ST_ARMED;
        LOG_OBJ(p->card->object, 2, "8*24 GC: CB armed: reply-mailbox phys $%08x",
                dram_be32(p, GC824_DRAM_CB + GC824_CB_MAILBOX));
    }
    // Doorbell RPC.
    if (dram_be32(p, GC824_DRAM_CB + GC824_CB_DOORBELL) == 0xFFFFFFFFu)
        gc_rpc(p);
    // Transport B queue.
    if (dram_be32(p, GC824_DRAM_CB + GC824_CB_QUEUE_PUB) != p->queue_ack)
        gc_drain_queue(p);
}

// === Unified device dispatcher over every region ===========================
// `phys` is the absolute physical address (region_base + region-relative addr).

// The register window (card-local $04000000-$07FFFFFF) is backed as RAM so
// the driver's write-then-read-back probes behave, but the model gives meaning
// to about fifteen of its cells.  So it is sparse: 4 KB pages, allocated by
// the first non-zero store into them, and a page never stored reads zero.
static uint8_t reg_byte(const display_card_824gc_priv_t *p, uint32_t off) {
    const uint8_t *pg = p->regs[off / GC824_REG_PAGE];
    return pg ? pg[off % GC824_REG_PAGE] : 0;
}
static void reg_set_byte(display_card_824gc_priv_t *p, uint32_t off, uint8_t v) {
    uint8_t **pg = &p->regs[off / GC824_REG_PAGE];
    if (!*pg) {
        if (!v)
            return; // an absent page already reads zero
        *pg = calloc(1, GC824_REG_PAGE);
        if (!*pg)
            return;
    }
    (*pg)[off % GC824_REG_PAGE] = v;
}
// Read `width` bytes big-endian at `off` (as buf_read does over a buffer).
static uint32_t reg_read(const display_card_824gc_priv_t *p, uint32_t off, unsigned width) {
    if (off >= GC824_REGS_SIZE || width > GC824_REGS_SIZE - off)
        return 0xFFFFFFFFu >> ((4 - width) * 8);
    uint32_t v = 0;
    for (unsigned i = 0; i < width; i++)
        v = (v << 8) | reg_byte(p, off + i);
    return v;
}
static void reg_write(display_card_824gc_priv_t *p, uint32_t off, uint32_t val, unsigned width) {
    if (off >= GC824_REGS_SIZE || width > GC824_REGS_SIZE - off)
        return;
    for (unsigned i = 0; i < width; i++)
        reg_set_byte(p, off + i, (uint8_t)(val >> (8 * (width - 1 - i))));
}
static void regs_free(display_card_824gc_priv_t *p) {
    if (!p->regs)
        return;
    for (uint32_t i = 0; i < GC824_REG_PAGES; i++) {
        free(p->regs[i]);
        p->regs[i] = NULL;
    }
}

// A longword MFB/ACDC register whose meaningful state lives in the high bits
// (bit 31, or the ID nibble in bits 24-27) must present the big-endian MSB
// byte/word to a narrow read.  gc_read hands the aligned register value up and
// io_read8/16 slice its low bits, so without this a byte read of a longword
// register (e.g. the strap probe's `BFEXTU {#0:#1}` = a byte read of bit 31)
// would return the low byte (0) instead of the high byte.
static inline uint32_t reg_narrow(uint32_t v, unsigned width) {
    if (width == 1)
        return v >> 24;
    if (width == 2)
        return v >> 16;
    return v;
}

// One monitor-sense line, as the cable presents it.
//
// The three lines are open-collector: a monitor grounds some of them through
// its cable and the rest are pulled up, and the card can pull any of them low
// itself.  A line reads low when the card drives it or the monitor's wiring
// pulls it down.  Apple's sense protocol: the undriven 3-bit code first ($44 =
// line 2, $48 = line 1, $4C = line 0); code 7 (all up) means an extended-sense
// monitor, read by driving one line low at a time and sampling the other two
// (drive line 2 -> lines 1,0 = ext bits 5,4; drive 1 -> lines 2,0 = bits 3,2;
// drive 0 -> lines 2,1 = bits 1,0).
//
// The card drives a line from two places: the drive latches at $2C/$30/$34,
// which PrimaryInit's extended probe ($243C) and the GC firmware use, and a
// write to the sense register itself, which is how MacTest Pro's Expansion
// Card test drives them.  Any non-zero latch value drives.
//
// Which monitor: the one on the connector, by its row's sense code, and for
// code 7 its extended code (Apple's: $2D the 16", $14 the NTSC encoder, $00
// the PAL encoder).  PrimaryInit maps the reading to the configuration it
// boots (gc_configs).  No monitor reads code 7, extended $3F: no display.
// .GraphAccel's start-up check reads the undriven lines too.
static bool gc_sense_line(display_card_824gc_priv_t *p, uint32_t reg) {
    int line = reg == GC824_REG_ALIVE_C ? 2 : reg == GC824_REG_ALIVE_B ? 1 : 0; // $44 / $48 / $4C
    uint8_t drive = 0;
    if (reg_read(p, 0x2C, 4) || reg_read(p, 0x44, 4))
        drive |= 4u;
    if (reg_read(p, 0x30, 4) || reg_read(p, 0x48, 4))
        drive |= 2u;
    if (reg_read(p, 0x34, 4) || reg_read(p, 0x4C, 4))
        drive |= 1u;
    if (drive & (1u << line))
        return false;
    const uint8_t code = p->monitor ? (p->monitor->sense_code & 7u) : 7u;
    if (code != 7 || !drive)
        return (code >> line) & 1u;
    const uint8_t ext = p->monitor ? p->monitor->ext_sense : 0x3Fu;
    switch (drive) {
    case 4: // line 2 driven: line 1 -> bit 5, line 0 -> bit 4
        return line == 1 ? (ext >> 5) & 1u : (ext >> 4) & 1u;
    case 2: // line 1 driven: line 2 -> bit 3, line 0 -> bit 2
        return line == 2 ? (ext >> 3) & 1u : (ext >> 2) & 1u;
    case 1: // line 0 driven: line 2 -> bit 1, line 1 -> bit 0
        return line == 2 ? (ext >> 1) & 1u : ext & 1u;
    default:
        return false; // more than one line driven: no standard reading
    }
}

// The pages around the GCQD command-block window: the decoder maps whole
// pages, and the window ($8C00-$ABFF) shares its first and last with VRAM.
#define GC_CB_PAGES_LO (GC824_GCP_OFFSET & ~0xFFFu)
#define GC_CB_PAGES_HI ((GC824_GCP_OFFSET + GC824_GCP_WINDOW + 0xFFFu) & ~0xFFFu)

// Where `phys` lands in the pages around the command-block window, if it is
// in them: the window (*cb true, *off its offset in it) or the VRAM around it
// (*cb false, *off the VRAM offset).  GCQD's `gcp` pointer is the 24-bit
// form card+$16C+$8C00 ($Fss08C00): in 32-bit mode the CPU puts it on the
// bus as it is (the minor slot base + $8C00, in the frame buffer's 1 MB
// mirror), and in 24-bit mode the ROM's page tables fold the $Fss form to
// $Fs0 (the slot base + $8C00).  The card answers the window at both.
static bool gc_cb_pages(const display_card_824gc_priv_t *p, uint32_t phys, bool *cb, uint32_t *off) {
    uint32_t base;
    if (phys - p->slot_base - GC_CB_PAGES_LO < GC_CB_PAGES_HI - GC_CB_PAGES_LO)
        base = p->slot_base;
    else if (phys - p->minor_base - GC_CB_PAGES_LO < GC_CB_PAGES_HI - GC_CB_PAGES_LO)
        base = p->minor_base;
    else
        return false;
    uint32_t o = phys - base;
    *cb = o - GC824_GCP_OFFSET < GC824_GCP_WINDOW;
    *off = *cb ? o - GC824_GCP_OFFSET : o;
    return true;
}

// Whether the connected monitor's raster is in vertical blanking now
// (nubus_card_beam): the sync bits the card-sync loop polls.
static bool gc_in_vblank(display_card_824gc_priv_t *p) {
    return nubus_card_beam(p->card, p->jmfb.raster_h, card_monitor_vtotal(p->monitor), NULL);
}

// One read: the guest's (`peek` false) or an inspection's
// (memory_interface_t.peek_*), which returns what the read would return now
// and changes nothing.
static uint32_t gc_read(display_card_824gc_priv_t *p, uint32_t phys, unsigned width, bool peek) {
    // GCQD command-block window (standard slot): alias onto the DRAM CB so the
    // marshaller's doorbell/status/heartbeat/args polls hit the live engine.
    bool in_cb;
    uint32_t off;
    if (gc_cb_pages(p, phys, &in_cb, &off))
        return in_cb ? card_buf_read(p->dram, GC824_DRAM_CB + off, GC824_DRAM_SIZE, width)
                     : card_buf_read(p->vram, off, GC824_VRAM_SIZE, width);
    // Display registers (standard slot space): the shared JMFB chip.
    uint32_t jmfb_base = p->slot_base + GC824_JMFB_BLOCK_OFFSET;
    if (phys >= jmfb_base && phys < jmfb_base + JMFB_WINDOW_SIZE)
        return jmfb_bus_read(&p->jmfb, &p->jmfb_bind, phys - jmfb_base, width, peek);
    // --- Super-slot space (card-local = phys - super_base) ---
    uint32_t cl = phys - p->super_base; // card-local offset
    if (cl - GC824_SRAM_OFFSET < GC824_SRAM_SIZE)
        return card_buf_read(p->sram, cl - GC824_SRAM_OFFSET, GC824_SRAM_SIZE, width);
    if (cl >= GC824_SRAM_IALIAS_OFFSET && cl < GC824_SRAM_IALIAS_OFFSET + GC824_SRAM_SIZE)
        return card_buf_read(p->sram, cl - GC824_SRAM_IALIAS_OFFSET, GC824_SRAM_SIZE, width);
    if (cl >= GC824_REGS_OFFSET && cl < GC824_REGS_OFFSET + GC824_REGS_SIZE) {
        switch (cl) {
        case GC824_REG_ALIVE_A:
        case GC824_REG_ALIVE_B:
        case GC824_REG_ALIVE_C: {
            // The three monitor-sense lines, bit 31 each ($44 = line 2,
            // $48 = line 1, $4C = line 0 of Apple's 3-bit sense code), with
            // the extended-sense drives at $2C/$30/$34 (one per line, any
            // non-zero value pulls that line low).  PrimaryInit ($1CF6) reads
            // the code; for code 7 it drives each line in turn ($243C) and
            // reads the other two, Apple's extended sense.  MacTest Pro's
            // Expansion Card test reads the same lines, and so does
            // .GraphAccel's start-up check.  See gc_sense_line.
            uint32_t v = gc_sense_line(p, cl) ? 0x80000000u : 0u;
            // The meaningful state is bit 31, so a narrow read must return the
            // big-endian MSB byte/word (the strap probe BFEXTUs bit 31 via a
            // BYTE read at offset 0 — returning the low byte read the strap as 0
            // and mis-selected the config).
            return reg_narrow(v, width);
        }
        case GC824_REG_SYNC_HB: {
            // The video sync the card-sync primitive polls.  Its delayTouch
            // helper (decl ROM $3420) reads this cell 10× and leaves the LAST
            // read in D0; cardSync ($33C8) then waits for bit 31 to cycle
            // set→clear→set (a full frame).  (The $44001C0 read in that loop
            // is a discarded bus side-effect.)  Bit 31 is vertical blanking,
            // from the raster (nubus_card_beam), so the wait takes a frame as
            // on hardware.  Composed on read (not stored): delayTouch writes
            // the value back each iteration, so a RAM cell would be frozen.
            if (width != 4)
                return reg_read(p, cl - GC824_REGS_OFFSET, width);
            uint32_t v = reg_read(p, cl - GC824_REGS_OFFSET, 4) & ~0x80000000u;
            return v | (gc_in_vblank(p) ? 0x80000000u : 0u);
        }
        case GC824_REG_MFB_SYNC:
            // MFB register the card-sync loop reads for its bus side-effect;
            // its value is discarded (clobbered by delayTouch).  Bit 31 is the
            // same vertical blanking, in case other code polls it directly.
            return gc_in_vblank(p) ? 0x80000000u : 0u;
        case GC824_REG_ACDC_ID:
            // ACDC ID register: read-only, returns the ACDC identifier
            // (bits 24-27 = 6).  The video driver's ACDC probe writes then
            // reads this and requires (read & 0x0F000000) == 0x06000000 to
            // detect the ACDC (decl-ROM $4488); a RAM read-back would fail it.
            return reg_narrow(0x06000000u, width);
        default:
            // Every other MFB/config/ACDC register is backed as RAM so the
            // driver's write-then-read-back hardware probes behave.
            return reg_read(p, cl - GC824_REGS_OFFSET, width);
        }
    }
    if (cl >= GC824_DRAM_OFFSET && cl < GC824_DRAM_OFFSET + GC824_DRAM_SIZE)
        return card_buf_read(p->dram, cl - GC824_DRAM_OFFSET, GC824_DRAM_SIZE, width);
    if (cl >= GC824_DRAM_MIRROR_OFFSET && cl < GC824_DRAM_MIRROR_OFFSET + GC824_DRAM_SIZE)
        return card_buf_read(p->dram, cl - GC824_DRAM_MIRROR_OFFSET, GC824_DRAM_SIZE, width);
    if (!peek)
        LOG_OBJ(p->card->object, 1, "8*24 GC: read card-local $%07x (unmapped) w%u", cl, width);
    return 0xFFFFFFFFu >> ((4 - width) * 8); // NuBus unmapped reads float high
}

static void gc_write(display_card_824gc_priv_t *p, uint32_t phys, uint32_t val, unsigned width) {
    // GCQD command-block window (standard slot): write into the DRAM CB and run
    // the comm-region trigger check, exactly as a super-slot CB write would.
    bool in_cb;
    uint32_t off;
    if (gc_cb_pages(p, phys, &in_cb, &off) && !in_cb) {
        card_buf_write(p->vram, off, GC824_VRAM_SIZE, val, width);
        return;
    }
    if (gc_cb_pages(p, phys, &in_cb, &off)) {
        card_buf_write(p->dram, GC824_DRAM_CB + off, GC824_DRAM_SIZE, val, width);
        gc_check_triggers(p);
        return;
    }
    uint32_t jmfb_base = p->slot_base + GC824_JMFB_BLOCK_OFFSET;
    if (phys >= jmfb_base && phys < jmfb_base + JMFB_WINDOW_SIZE) {
        jmfb_bus_write(&p->jmfb, &p->jmfb_bind, phys - jmfb_base, val, width);
        return;
    }
    // --- Super-slot space ---
    uint32_t cl = phys - p->super_base;
    if (cl - GC824_SRAM_OFFSET < GC824_SRAM_SIZE) {
        card_buf_write(p->sram, cl - GC824_SRAM_OFFSET, GC824_SRAM_SIZE, val, width);
        return;
    }
    if (cl >= GC824_SRAM_IALIAS_OFFSET && cl < GC824_SRAM_IALIAS_OFFSET + GC824_SRAM_SIZE) {
        card_buf_write(p->sram, cl - GC824_SRAM_IALIAS_OFFSET, GC824_SRAM_SIZE, val, width);
        return;
    }
    if (cl >= GC824_REGS_OFFSET && cl < GC824_REGS_OFFSET + GC824_REGS_SIZE) {
        // Store into the register-space RAM (so read-backs see it), then act
        // on the two semantic control registers.
        reg_write(p, cl - GC824_REGS_OFFSET, val, width);
        if (cl == GC824_REG_ATTACH) {
            if (val == 0xFFFFFFFFu)
                LOG_OBJ(p->card->object, 2, "8*24 GC: attach ($04000028 = -1)");
        } else if (cl == GC824_REG_SYNC_HB) {
            // Serial command shift register (see priv fields): every write
            // shifts bit 31 in.  The command is taken at the strobe below,
            // not every 12 writes: cardSync's delayTouch ($3420) reads this
            // register and writes it back 10 times a call, an open-ended
            // number of calls, so a free-running frame counter loses the
            // frame boundary and a misframed heartbeat reads as "stop".
            p->risc_cmd_shift = (uint16_t)((p->risc_cmd_shift << 1) | ((val >> 31) & 1u));
        } else if (cl == GC824_REG_VBL_CTL) {
            // The latch strobe (CLR.L) that follows every command frame:
            // the last 12 bits shifted in are the command.
            uint16_t cmd = p->risc_cmd_shift & 0xFFFu;
            if (cmd == 1) {
                if (!p->vbl_enabled)
                    LOG_OBJ(p->card->object, 2, "8*24 GC: RISC serial command 1 (run) -> slot VBL on");
                p->vbl_enabled = true;
            } else if (cmd == 3) {
                if (p->vbl_enabled)
                    LOG_OBJ(p->card->object, 2, "8*24 GC: RISC serial command 3 (stop) -> slot VBL off");
                p->vbl_enabled = false;
                nubus_deassert_irq(p->card);
            } else {
                // 0 and the CRTC words of loadCRTCandCLUT: no VBL effect
                LOG_OBJ(p->card->object, 3, "8*24 GC: RISC serial command $%03x", cmd);
            }
        } else if (cl == GC824_REG_VBL_ACK) {
            // The slot VBL ISR ($39E2) acks with CLR.L; PrimaryInit and the
            // mode loaders also clear it as part of their latch dance.
            nubus_deassert_irq(p->card);
        } else if (cl == GC824_REG_KICK && val == 0xFFFFFFFFu) {
            p->gc_on = true;
            if (p->state < GC_ST_ON)
                p->state = GC_ST_ON;
            LOG_OBJ(p->card->object, 2, "8*24 GC: firmware kick ($04000050 = -1) -> GC ON");
        } else if (cl == GC824_REG_ACDC_ADDR) {
            // ACDC RAMDAC address port: a write sets the palette index and
            // resets the R/G/B phase.  (The ACDC probe / loadCRTCandCLUT write
            // this too — harmless: they never follow with DATA-port writes.)
            ramdac_seq_set_waddr(&p->acdc, (uint8_t)(val & 0xFFu));
        } else if (cl == GC824_REG_ACDC_DATA) {
            // ACDC RAMDAC data port: three successive byte writes are R, G, B
            // (8 bpc); after B, commit clut[index] and auto-increment the index.
            uint8_t idx;
            if (ramdac_seq_write(&p->acdc, (uint8_t)(val & 0xFFu), &idx)) {
                const uint8_t *c = p->acdc.pending;
                p->clut[idx] = (rgba8_t){c[0], c[1], c[2], 255};
                p->display.clut_dirty = true;
            }
        }
        return;
    }
    if (cl >= GC824_DRAM_OFFSET && cl < GC824_DRAM_OFFSET + GC824_DRAM_SIZE) {
        card_buf_write(p->dram, cl - GC824_DRAM_OFFSET, GC824_DRAM_SIZE, val, width);
        display_host_written(&p->display, p->dram + (cl - GC824_DRAM_OFFSET), width);
        gc_check_triggers(p);
        return;
    }
    if (cl >= GC824_DRAM_MIRROR_OFFSET && cl < GC824_DRAM_MIRROR_OFFSET + GC824_DRAM_SIZE) {
        card_buf_write(p->dram, cl - GC824_DRAM_MIRROR_OFFSET, GC824_DRAM_SIZE, val, width);
        display_host_written(&p->display, p->dram + (cl - GC824_DRAM_MIRROR_OFFSET), width);
        gc_check_triggers(p);
        return;
    }
    LOG_OBJ(p->card->object, 1, "8*24 GC: write card-local $%07x = $%08x (unmapped) w%u", cl, val, width);
}

// === Memory interface (single dispatcher over every region) =================

// The sized handlers over one region's context: its offset within the card.
static uint32_t gc824_io_read(gc_reg_ctx_t *c, uint32_t addr, unsigned width, bool peek) {
    return gc_read(c->p, c->region_base + addr, width, peek);
}
static void gc824_io_write(gc_reg_ctx_t *c, uint32_t addr, uint32_t val, unsigned width) {
    gc_write(c->p, c->region_base + addr, val, width);
}

MEMORY_IFACE_SIZED(s_gc824_mem_iface, gc_reg_ctx_t, gc824_io_read, gc824_io_write);

static const nubus_monitor_t display_card_824gc_monitors[]; // fwd

// The card's monitor configurations, as its declaration ROM declares them
// (the 32-bit `$Ax` family, which the frame buffer in DRAM is): which
// configuration PrimaryInit boots for a monitor, where that configuration's
// frame buffer sits in DRAM and its row bytes at 1, 2, 4, 8, 16 and 32 bpp
// (0: no such mode).  PrimaryInit reads the sense lines ($1CF6): codes 1, 2,
// 3, 4 and 6 are their own configurations, code 0 (the 21" RGB) is 7, and
// code 7 runs the extended probe ($243C): $2D (the 16") is 5, $14 (the NTSC
// encoder) 4, $00 and $30 (the PAL encoder) 0.  Code 5 (the RGB Portrait)
// and any other extended code take a fixed fallback block this model does
// not offer.  The NTSC and PAL encoders' full-frame modes (configurations
// $C and 8) are the same monitors' alternates, chosen in Monitors.
typedef struct gc_config {
    uint8_t config;
    uint32_t fb_offset;
    uint16_t row_bytes[6]; // 1, 2, 4, 8, 16, 32 bpp
} gc_config_t;
static const gc_config_t gc_configs[] = {
    {0, 0x11400, {1024, 1024, 1024, 1024, 2560, 2560}}, // PAL encoder, 640 x 480 (underscan)
    {1, 0x10000, {128, 256, 512, 1024, 0, 0}         }, // 15" Portrait, 640 x 870
    {2, 0x10000, {64, 128, 256, 512, 1024, 2048}     }, // 12" RGB, 512 x 384
    {3, 0x10000, {256, 512, 576, 1152, 0, 0}         }, // 21" two-page mono, 1152 x 870
    {4, 0x11400, {1024, 1024, 1024, 1024, 1280, 2560}}, // NTSC encoder, 512 x 384 (underscan)
    {5, 0x10000, {128, 256, 512, 1024, 1664, 0}      }, // 16" RGB, 832 x 624
    {6, 0x10000, {128, 256, 320, 640, 1280, 2560}    }, // 13" RGB, 640 x 480
    {7, 0x10000, {256, 512, 576, 1152, 0, 0}         }, // 21" RGB, 1152 x 870
};

// A monitor row's configuration: its sister byte's low three bits (the
// config code PrimaryInit keeps in slot PRAM).  No monitor: the PAL one's.
static const gc_config_t *gc_config_of(const nubus_monitor_t *m) {
    unsigned c = m ? (m->srsrc_sister & 7u) : 0u;
    return &gc_configs[c < sizeof gc_configs / sizeof gc_configs[0] ? c : 0];
}

// A configuration's row bytes at `bpp` (1024 where it has no such depth).
static uint32_t gc_config_row_bytes(const gc_config_t *c, int bpp) {
    int i = bpp == 1 ? 0 : bpp == 2 ? 1 : bpp == 4 ? 2 : bpp == 8 ? 3 : bpp == 16 ? 4 : 5;
    return c && c->row_bytes[i] ? c->row_bytes[i] : 1024u;
}

static pixel_format_t format_for_bpp(int bpp) {
    switch (bpp) {
    case 1:
        return PIXEL_1BPP_MSB;
    case 2:
        return PIXEL_2BPP_MSB;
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

// === Card vtable ============================================================

// Power-on register/display/accelerator state (shared by card_init and the
// /RESET hook).  VRAM, the declaration ROM, SRAM/DRAM buffers, and the host
// memory-map regions persist across a warm reset — only the externally visible
// state resets, as the /RESET pin does in silicon.
static void set_poweron_defaults(display_card_824gc_priv_t *p) {
    // JMFB display defaults: power up at 1 bpp (the video driver switches
    // depth via CLUTPBCR at boot; jmfb convention).
    p->jmfb.sw_ic = JMFB_SWIC_VINT_DISABLE; // VBL IRQ masked until installed
    p->jmfb.csr = 0;
    p->jmfb.video_base = 0xA00 / 32; // $A00 byte offset (driver convention)
    p->jmfb.row_words = p->display.width ? (uint16_t)(p->display.width / 32u) : (640u / 32u);
    ramdac_seq_init(&p->jmfb.clut_seq, 0);
    p->jmfb.clut_pbcr = 0;
    ramdac_seq_init(&p->acdc, 0);
    p->jmfb.clut_long_hi = 0;
    p->jmfb.clut_packed = 0;

    // The GC decl-ROM video driver brings the screen up in the configuration
    // the monitor selects, at the depth the slot PRAM selects (the video_mode
    // seed wrote it; 1 bpp is the virgin default).  With 32-bit QuickDraw
    // present, its SecondaryInit puts the framebuffer in the super-slot DRAM
    // aperture, at the configuration's offset and row bytes (gc_configs; for
    // the PAL encoder's 640x480, ScrnBase = NuBus 0x9C011400 = p->dram +
    // $11400, 1024 bytes a row at every indexed depth).  QuickDraw
    // draws the entire Finder desktop there, so that is what the host display
    // surfaces (NOT the standard-slot VRAM, which only holds the early
    // "Welcome to Macintosh" startup screen).  The boot mode must match what
    // the driver will program at Open (the direct MFB/ACDC path isn't
    // decoded); RUNTIME depth switches arrive via VidComm (gc_vidcomm).
    p->display.format = format_for_bpp(p->seeded_bpp ? p->seeded_bpp : 1);
    // The raster is the sensed monitor's, both axes (VidComm narrows only
    // the width, and only when rowBytes can't hold it).
    p->display.width = p->mon_w ? p->mon_w : 640u;
    p->display.height = p->jmfb.raster_h ? p->jmfb.raster_h : 480u;
    // Row pitch: the configuration's at the boot depth.  The direct modes
    // can never be the BOOT depth (the boot family stops at 8 bpp); they
    // arrive at run time through VidComm.
    p->display.stride = gc_config_row_bytes(p->config, p->seeded_bpp ? p->seeded_bpp : 1);
    p->display.bits = p->dram + p->fb_offset;
    // NOT blanked, deliberately.  Unlike every other source here the 8*24 GC's
    // framebuffer lives inside the accelerator's own DRAM, which the GC engine
    // and its driver treat as a CLEARED drawing surface -- the engine composes
    // into it and the guest reads the result back.  Pre-filling it with the
    // 1 bpp black pattern is not a cosmetic choice there, it is drawing:
    // iicx-824gc's oval (rows 3C/7E/FF) and iicx-824gc-16bpp's 50%-red blend
    // both read the composed bytes and see the fill instead.  A card whose
    // scanout buffer doubles as engine memory has to keep powering up zeroed.
    p->display.clut = p->clut;
    p->display.clut_len = 256;
    p->display.crt_response = NULL;
    display_mark_all_dirty(&p->display);

    // Accelerator: cold, no firmware.  DRAM/SRAM buffers keep their contents
    // (the ROM re-downloads the firmware on reboot).
    p->state = GC_ST_RESET;
    p->booted = false;
    p->armed = false;
    // The slot VBL the RISC side arms (command 1).  card_on_vbl asserts on
    // `!(sw_ic & VINT_DISABLE) || vbl_enabled`, so leaving this set after a
    // /RESET keeps the card driving a VBL interrupt the newly-reset chip should
    // not be driving -- and the disjunction means the documented mask bit
    // cannot suppress it.  A slot IRQ asserted before the rebooting ROM
    // installs its SlotIQE is the interrupt-storm shape.
    p->vbl_enabled = false;
    p->gc_on = false;
    p->cb_nubus = 0;
    p->expected_seq = 0;
    p->last_func = 0;
    p->queue_ack = 0;
    p->error = 0;
    p->gc_accel = false;
    p->draw_count = 0;

    display_seed_gray_ramp(p->clut);
    // 1-bpp mono palette (Mac convention: pixel 0 = white, 1 = black).  The GC
    // OS programs the real palette into the ACDC (0x6C00000), not this clut[],
    // so seed the mono pair here so a B&W desktop reads correctly.  (Colour-
    // depth CLUT capture from the ACDC is a follow-up.)
    p->clut[0] = (rgba8_t){255, 255, 255, 255};
    p->clut[1] = (rgba8_t){0, 0, 0, 255};
}

static bool video_mode_lookup(const char *id, const nubus_monitor_t **out_monitor, int *out_depth_bpp);

// What the card answers in slot space, which the slot holder maps.
static void card_regions(nubus_card_t *card, nubus_regions_t *rs) {
    display_card_824gc_priv_t *p = card->priv;
    // --- Standard slot space: VRAM, framebuffer alias, declrom, display regs.
    // VRAM, but for the pages of the command-block window at offset $8C00
    // (below), which the card answers there: in 24-bit mode GCQD's `gcp`
    // pointer reaches the card at that offset (gc_cb_pages).
    const uint32_t lo = GC_CB_PAGES_LO, hi = GC_CB_PAGES_HI;
    nubus_region_host(rs, "gc824_vram", p->vram, p->slot_base, lo, /*writable*/ true);
    nubus_region_host(rs, "gc824_vram_hi", p->vram + hi, p->slot_base + hi, GC824_VRAM_SIZE - hi, /*writable*/ true);
    nubus_region_device(rs, p->slot_base + lo, hi - lo, "gc824_gcp_std", &s_gc824_mem_iface, &p->ctx_gcp_std);
    // The frame buffer again in the card's 1 MB window at slot offset $s00000
    // (nubus_minor_slot_base), where a 32-bit-mode access to a 24-bit-form
    // address ($Fss00000) lands, around the same window.
    nubus_region_alias_sized(rs, p->minor_base, p->slot_base, lo);
    nubus_region_alias_sized(rs, p->minor_base + hi, p->slot_base + hi, NUBUS_MINOR_SLOT_SIZE - hi);
    nubus_region_host(rs, "gc824_declrom", card->declrom, p->slot_base + GC824_DECLROM_BUS_OFFSET,
                      GC824_DECLROM_BUS_SIZE, /*writable*/ false);
    nubus_region_device(rs, p->slot_base + GC824_JMFB_BLOCK_OFFSET, JMFB_WINDOW_SIZE, "gc824_jmfb_regs",
                        &s_gc824_mem_iface, &p->ctx_jmfb);
    // GCQD command-block window (card+$16C+$8C00, in the mirror above) — a
    // device region so CB writes fire the trigger engine, over its whole pages.
    nubus_region_device(rs, p->minor_base + lo, hi - lo, "gc824_gcp", &s_gc824_mem_iface, &p->ctx_gcp);

    // --- Super-slot space: a catch-all device region over the whole 256 MB
    // slot super-space, with the card's plain memories mapped over it as
    // host memory.  The dispatcher (gc_read/gc_write) serves the control
    // registers, the config register, unmapped space, and the DRAM pages
    // that hold the comm regions, whose writes drive the bring-up/RPC state
    // machine (gc_check_triggers).  Everything else in SRAM and DRAM is plain
    // memory nothing observes, so it is host-mapped: the decoder gives host
    // memory precedence over a device region, and every guest pixel access
    // to the framebuffer (DRAM + $11400) runs at memory speed.
    nubus_region_device(rs, p->super_base, 0x10000000u, "gc824_super", &s_gc824_mem_iface, &p->ctx_super);
    nubus_region_host(rs, "gc824_sram", p->sram, p->super_base + GC824_SRAM_OFFSET, GC824_SRAM_SIZE, true);
    nubus_region_host(rs, "gc824_sram_ialias", p->sram, p->super_base + GC824_SRAM_IALIAS_OFFSET, GC824_SRAM_SIZE,
                      true);
    static const uint32_t bank[2] = {GC824_DRAM_OFFSET, GC824_DRAM_MIRROR_OFFSET};
    static const char *const lo_name[2] = {"gc824_dram_lo", "gc824_dram_mirror_lo"};
    static const char *const hi_name[2] = {"gc824_dram_hi", "gc824_dram_mirror_hi"};
    for (int i = 0; i < 2; i++) {
        nubus_region_host(rs, lo_name[i], p->dram, p->super_base + bank[i], GC824_DRAM_COMM_LO, true);
        nubus_region_host(rs, hi_name[i], p->dram + GC824_DRAM_COMM_HI, p->super_base + bank[i] + GC824_DRAM_COMM_HI,
                          GC824_DRAM_SIZE - GC824_DRAM_COMM_HI, true);
    }
}

static int card_init(nubus_card_t *card, config_t *cfg, const slot_opts_t *opts) {
    (void)cfg;
    display_card_824gc_priv_t *p = calloc(1, sizeof(*p));
    if (!p)
        return -ENOMEM;
    p->card = card;
    p->slot_base = nubus_slot_base(card->slot);
    p->super_base = nubus_super_slot_base(card->slot);
    // GCQD command-block window: card+$16C = std base | (slot<<20); gcp = +$8C00.
    p->minor_base = nubus_minor_slot_base(card->slot);
    p->gcp_base = p->minor_base + GC824_GCP_OFFSET;

    // The slot's video mode (checked against this card's catalog before the
    // boot began): its depth is the power-on one below.
    int seeded_depth_bpp = 0;
    if (!opts->video_mode[0] || !video_mode_lookup(opts->video_mode, NULL, &seeded_depth_bpp))
        seeded_depth_bpp = 0;

    p->vram = calloc(1, GC824_VRAM_SIZE);
    p->sram = calloc(1, GC824_SRAM_SIZE);
    p->dram = calloc(1, GC824_DRAM_SIZE);
    p->display.cpu_mem = p->dram; // CPU stores into it are tracked (display.h)
    p->display.cpu_mem_size = GC824_DRAM_SIZE;
    p->blank = calloc(1, GC824_DRAM_SIZE);
    p->regs = calloc(GC824_REG_PAGES, sizeof *p->regs);
    p->gc_clipmask = calloc(1, (size_t)GC824_CLIP_STRIDE * GC824_CLIP_ROWS);
    p->gc_blitmask = calloc(1, (size_t)GC824_CLIP_STRIDE * GC824_CLIP_ROWS);
    p->gc_cliprgn = calloc(1, GC824_RGN_MAX);
    p->gc_visrgn = calloc(1, GC824_RGN_MAX);
    if (!p->vram || !p->sram || !p->dram || !p->blank || !p->regs || !p->gc_clipmask || !p->gc_blitmask ||
        !p->gc_cliprgn || !p->gc_visrgn) {
        free(p->vram);
        free(p->sram);
        free(p->dram);
        free(p->blank);
        free(p->regs);
        free(p->gc_clipmask);
        free(p->gc_blitmask);
        free(p->gc_cliprgn);
        free(p->gc_visrgn);
        free(p);
        return -EINVAL;
    }

    // Bind the shared JMFB model to what THIS card's registers address.  The
    // store is `vram`, NOT the `dram` the accelerator composes into -- that
    // distinction is what let a register write repoint the descriptor between
    // two different allocations, and keeping the bindings explicit is what
    // stops the two being confused again.
    p->jmfb_bind = (jmfb_bind_t){.display = &p->display,
                                 .store = p->vram,
                                 .store_size = GC824_VRAM_SIZE,
                                 .clut = p->clut,
                                 .card = card,
                                 .tag = "8*24 GC"};

    // The monitor on the connector: its seat's row and sense code (640×480
    // geometry with none plugged in), and the slot's video-mode depth.  The
    // seeded depth persists in priv (not just PRAM) so set_poweron_defaults
    // restores it across every /RESET — the guest's boot-time mode
    // programming (the direct MFB/ACDC path) isn't decoded, and the seeded
    // PRAM record tells the driver to bring the screen up at exactly this
    // depth.
    const nubus_monitor_t *monitor = nubus_entry_monitor(&display_card_824gc_kind, opts);
    p->jmfb.sense_code = opts->sense;
    p->monitor = monitor;
    p->config = gc_config_of(monitor);
    p->fb_offset = p->config->fb_offset;
    p->display.width = monitor ? monitor->width : 640;
    p->jmfb.raster_h = monitor ? monitor->height : 480;
    p->seeded_bpp = seeded_depth_bpp ? seeded_depth_bpp : 1;
    p->display.height = p->jmfb.raster_h;
    p->mon_w = p->display.width;
    set_poweron_defaults(p);

    card->priv = p;

    // The register windows' contexts (card_regions maps them)
    p->ctx_jmfb = (gc_reg_ctx_t){.p = p, .region_base = p->slot_base + GC824_JMFB_BLOCK_OFFSET};
    p->ctx_gcp = (gc_reg_ctx_t){.p = p, .region_base = p->minor_base + GC_CB_PAGES_LO};
    p->ctx_gcp_std = (gc_reg_ctx_t){.p = p, .region_base = p->slot_base + GC_CB_PAGES_LO};
    p->ctx_super = (gc_reg_ctx_t){.p = p, .region_base = p->super_base};

    return 0;
}

static void card_teardown(nubus_card_t *card, config_t *cfg) {
    (void)cfg;
    display_card_824gc_priv_t *p = card->priv;
    if (!p)
        return;
    free(p->vram);
    free(p->sram);
    free(p->dram);
    free(p->blank);
    regs_free(p);
    free(p->regs);
    free(p->gc_clipmask);
    free(p->gc_blitmask);
    free(p->gc_cliprgn);
    free(p->gc_visrgn);
    gc824_font_caches_flush(p);
    gc824_pixpats_flush(p, 0);
    free(p);
    card->priv = NULL;
}

static void card_reset(nubus_card_t *card, config_t *cfg) {
    (void)cfg;
    display_card_824gc_priv_t *p = card->priv;
    if (!p)
        return;
    nubus_deassert_irq(card);
    set_poweron_defaults(p);
    LOG_OBJ(p->card->object, 2, "8*24 GC: /RESET -> power-on state");
}

static void card_on_vbl(nubus_card_t *card, config_t *cfg) {
    display_card_824gc_priv_t *p = card->priv;
    if (!p)
        return;
    if (!(p->jmfb.sw_ic & JMFB_SWIC_VINT_DISABLE) || p->vbl_enabled)
        nubus_assert_irq(card);
    // Heartbeat + ms-tick counter (the driver watchdogs these when it spins).
    // The counter advances by the milliseconds this frame took: the whole
    // milliseconds of scheduler time crossed since the previous VBL, so it
    // keeps time at any refresh.
    if (p->booted) {
        dram_set_be32(p, GC824_DRAM_CB + GC824_CB_HEARTBEAT, dram_be32(p, GC824_DRAM_CB + GC824_CB_HEARTBEAT) + 1);
        uint64_t now_ns = (uint64_t)scheduler_time_ns(cfg->scheduler);
        uint64_t frame = nubus_card_frame_ns(card);
        uint32_t ms = (uint32_t)(now_ns / 1000000u - (now_ns > frame ? now_ns - frame : 0) / 1000000u);
        dram_set_be32(p, GC824_DRAM_PUBLICOU + GC824_PO_MSTICKS,
                      dram_be32(p, GC824_DRAM_PUBLICOU + GC824_PO_MSTICKS) + ms);
    }
}

static display_t *card_display(nubus_card_t *card) {
    display_card_824gc_priv_t *p = card->priv;
    return p ? &p->display : NULL;
}

// The frame period of the connected monitor's raster: the card's VBL rate.
static uint64_t card_frame_ns(nubus_card_t *card) {
    display_card_824gc_priv_t *p = card->priv;
    return p ? card_monitor_frame_ns(p->monitor) : 0;
}

// The guest physical address of the first displayed byte, in whichever of
// the card's two framebuffers is scanned: the accelerator's DRAM, which the
// super-slot space decodes at GC824_DRAM_OFFSET (where 32-bit QuickDraw's
// ScrnBase points), or the standard-slot VRAM the early boot screen uses.
// 0 while the blank is scanned.
static uint64_t card_fb_base(nubus_card_t *card) {
    display_card_824gc_priv_t *p = card->priv;
    if (!p)
        return 0;
    uint64_t dram = display_guest_addr(&p->display, p->dram, GC824_DRAM_SIZE, p->super_base + GC824_DRAM_OFFSET);
    return dram ? dram : display_guest_addr(&p->display, p->vram, GC824_VRAM_SIZE, p->slot_base);
}

// The VRAM a power cycle loses (the bus default, card_slots_power_cycle).
static size_t card_vram(nubus_card_t *card, uint8_t **base) {
    display_card_824gc_priv_t *p = card->priv;
    *base = p ? p->vram : NULL;
    return p ? GC824_VRAM_SIZE : 0;
}

// === Checkpoint ==============================================================
//
// The scalar state is ONE range (see display_card_824gc_priv.h: field order is
// the format).  Everything below that line is handled here, explicitly.
//
// The register window goes as its non-zero pages, in the stream form
// checkpoint_write_sparse uses: the count, then {index, page} each.
static void ckpt_save_regs(checkpoint_t *cp, display_card_824gc_priv_t *p) {
    static const uint8_t zero[GC824_REG_PAGE];
    uint32_t live = 0;
    for (uint32_t i = 0; i < GC824_REG_PAGES; i++)
        if (p->regs[i] && memcmp(p->regs[i], zero, GC824_REG_PAGE) != 0)
            live++;
    system_write_checkpoint_data(cp, &live, sizeof(live));
    for (uint32_t i = 0; i < GC824_REG_PAGES; i++) {
        if (!p->regs[i] || memcmp(p->regs[i], zero, GC824_REG_PAGE) == 0)
            continue;
        system_write_checkpoint_data(cp, &i, sizeof(i));
        system_write_checkpoint_data(cp, p->regs[i], GC824_REG_PAGE);
    }
}

// Read what ckpt_save_regs wrote; pages absent from the stream are zero.
static void ckpt_restore_regs(checkpoint_t *cp, display_card_824gc_priv_t *p) {
    regs_free(p);
    uint32_t live = 0;
    if (!checkpoint_read_count(cp, &live, GC824_REG_PAGES, "8*24 GC register pages"))
        return;
    for (uint32_t n = 0; n < live; n++) {
        uint32_t i = 0;
        system_read_checkpoint_data(cp, &i, sizeof(i));
        if (checkpoint_has_error(cp))
            return;
        if (i >= GC824_REG_PAGES || p->regs[i] || !(p->regs[i] = malloc(GC824_REG_PAGE))) {
            LOG_OBJ(p->card->object, 0, "8*24 GC: checkpoint register page %u refused", i);
            checkpoint_set_error(cp);
            return;
        }
        system_read_checkpoint_data(cp, p->regs[i], GC824_REG_PAGE);
    }
}
#define GC824_REGS_CP(OP, cp, p)                          GC824_REGS_CP_##OP((cp), (p))
#define GC824_REGS_CP_system_write_checkpoint_data(cp, p) ckpt_save_regs((cp), (p))
#define GC824_REGS_CP_system_read_checkpoint_data(cp, p)  ckpt_restore_regs((cp), (p))

// A host-keyed cache entry: {key, blob}.  Serialised, NOT flushed --
// see the note in display_card_824gc_priv.h.
static void ckpt_save_cache(checkpoint_t *cp, uint32_t key, uint32_t size, const uint8_t *data) {
    system_write_checkpoint_data(cp, &key, sizeof(key));
    checkpoint_write_blob(cp, data, size, NULL);
}

// The caches hold copies of data the guest keeps in the card's DRAM, so no
// entry is larger than it; the cap bounds what the file may ask us to
// allocate.
static uint8_t *ckpt_restore_cache(checkpoint_t *cp, uint32_t *key, uint32_t *size, uint8_t *old) {
    free(old);
    system_read_checkpoint_data(cp, key, sizeof(*key));
    uint8_t *d = checkpoint_read_blob(cp, GC824_DRAM_SIZE, size, "8*24 GC cache bytes");
    if (!d)
        *key = 0;
    return d;
}

// A pattern-cache entry: the tile's w*h pixels while it is keyed.
static void ckpt_save_pixpat(checkpoint_t *cp, const struct gc_pixpat *pp) {
    uint32_t bytes = pp->key ? (uint32_t)pp->w * pp->h * 4u : 0u;
    ckpt_save_cache(cp, pp->key, bytes, (const uint8_t *)pp->pix);
}

// Read what ckpt_save_pixpat wrote; w/h/fmt come back with the prefix.
static void ckpt_restore_pixpat(checkpoint_t *cp, struct gc_pixpat *pp) {
    uint32_t bytes = 0;
    pp->pix = (uint32_t *)ckpt_restore_cache(cp, &pp->key, &bytes, (uint8_t *)pp->pix);
}

// A font or width-table cache entry.
static void ckpt_save_ent(checkpoint_t *cp, const struct gc_cache_ent *e) {
    ckpt_save_cache(cp, e->key, e->size, e->data);
}

// Read what ckpt_save_ent wrote.
static void ckpt_restore_ent(checkpoint_t *cp, struct gc_cache_ent *e) {
    e->data = ckpt_restore_cache(cp, &e->key, &e->size, e->data);
}

// The cache entries as entries of GC824_CP_FIELDS: OP picks the direction.
#define GC824_PIXPAT_CP(OP, cp, pp)                          GC824_PIXPAT_CP_##OP((cp), (pp))
#define GC824_PIXPAT_CP_system_write_checkpoint_data(cp, pp) ckpt_save_pixpat((cp), (pp))
#define GC824_PIXPAT_CP_system_read_checkpoint_data(cp, pp)  ckpt_restore_pixpat((cp), (pp))
#define GC824_ENT_CP(OP, cp, e)                              GC824_ENT_CP_##OP((cp), (e))
#define GC824_ENT_CP_system_write_checkpoint_data(cp, e)     ckpt_save_ent((cp), (e))
#define GC824_ENT_CP_system_read_checkpoint_data(cp, e)      ckpt_restore_ent((cp), (e))

// The checkpointed plain-data prefix, up to the first host pointer
CHECKPOINT_PREFIX(display_card_824gc_priv_t, card);

// The card's checkpoint, one list for save and restore: the prefix, the
// display head, the memories, the sparse register window, the host-keyed
// caches, and the clip/vis REGIONS (guest state: ops $6A/$6C replace them;
// the two masks derive from them and are rebuilt on restore).
#define GC824_CP_FIELDS(OP, cp, p)                                                                                     \
    CP_PREFIX(OP, cp, p, display_card_824gc_priv_t);                                                                   \
    DISPLAY_HEAD_CP(OP, cp, &(p)->display);                                                                            \
    OP((cp), (p)->vram, GC824_VRAM_SIZE);                                                                              \
    OP((cp), (p)->sram, GC824_SRAM_SIZE);                                                                              \
    OP((cp), (p)->dram, GC824_DRAM_SIZE);                                                                              \
    GC824_REGS_CP(OP, cp, p);                                                                                          \
    for (int i_ = 0; i_ < 4; i_++)                                                                                     \
        GC824_PIXPAT_CP(OP, cp, &(p)->gc_pixpats[i_]);                                                                 \
    for (int i_ = 0; i_ < 8; i_++)                                                                                     \
        GC824_ENT_CP(OP, cp, &(p)->gc_fonts[i_]);                                                                      \
    for (int i_ = 0; i_ < 4; i_++)                                                                                     \
        GC824_ENT_CP(OP, cp, &(p)->gc_wtabs[i_]);                                                                      \
    OP((cp), (p)->gc_cliprgn, GC824_RGN_MAX);                                                                          \
    OP((cp), (p)->gc_visrgn, GC824_RGN_MAX)

// What cache_index returns when no cache entry holds the bytes.
#define GC_CACHE_NONE (-1)

// The index of the cache entry whose bytes `ptr` points at, or -1.
static int8_t cache_index(const struct gc_cache_ent *ents, int n, const uint8_t *ptr) {
    for (int i = 0; ptr && i < n; i++)
        if (ents[i].key && ents[i].data == ptr)
            return (int8_t)i;
    return GC_CACHE_NONE;
}

static void card_checkpoint_save(nubus_card_t *card, checkpoint_t *cp) {
    display_card_824gc_priv_t *p = card ? card->priv : NULL;
    if (!p)
        return;
    // What the host pointers point at, as plain data the range carries.
    uint64_t off;
    if ((off = display_guest_addr(&p->display, p->dram, GC824_DRAM_SIZE, 1)) != 0) {
        p->scan_store = GC824_SCAN_DRAM;
        p->scan_offset = (uint32_t)(off - 1);
    } else if ((off = display_guest_addr(&p->display, p->vram, GC824_VRAM_SIZE, 1)) != 0) {
        p->scan_store = GC824_SCAN_VRAM;
        p->scan_offset = (uint32_t)(off - 1);
    } else {
        p->scan_store = GC824_SCAN_BLANK;
        p->scan_offset = 0;
    }
    p->cur_wt_idx = cache_index(p->gc_wtabs, 4, p->gc_cur_wt);
    p->cur_strike_idx = cache_index(p->gc_fonts, 8, p->gc_cur_strike);
    GC824_CP_FIELDS(system_write_checkpoint_data, cp, p);
}

static void card_checkpoint_restore(nubus_card_t *card, checkpoint_t *cp) {
    display_card_824gc_priv_t *p = card ? card->priv : NULL;
    if (!p)
        return;
    GC824_CP_FIELDS(system_read_checkpoint_data, cp, p);

    // gc_cur_wt / gc_cur_strike point INTO the caches above, so they are
    // re-resolved from the entries the save recorded -- the buffers moved.
    p->gc_cur_wt = NULL;
    p->gc_cur_strike = NULL;
    p->gc_cur_strike_size = 0;
    if (p->cur_wt_idx >= 0 && p->cur_wt_idx < 4 && p->gc_wtabs[p->cur_wt_idx].key)
        p->gc_cur_wt = p->gc_wtabs[p->cur_wt_idx].data;
    if (p->cur_strike_idx >= 0 && p->cur_strike_idx < 8 && p->gc_fonts[p->cur_strike_idx].key) {
        p->gc_cur_strike = p->gc_fonts[p->cur_strike_idx].data;
        p->gc_cur_strike_size = p->gc_cur_strike ? p->gc_fonts[p->cur_strike_idx].size : 0;
    }

    // The descriptor's geometry came back with its head; rebind it to the
    // buffer it scanned at save time.  NOT jmfb_apply_scanout: that derives
    // a VRAM descriptor from JMFB registers the GC driver never programs,
    // while the live picture is normally in the accelerator's DRAM.
    const uint8_t *buf = NULL;
    size_t size = 0;
    if (p->scan_store == GC824_SCAN_DRAM) {
        buf = p->dram;
        size = GC824_DRAM_SIZE;
    } else if (p->scan_store == GC824_SCAN_VRAM) {
        buf = p->vram;
        size = GC824_VRAM_SIZE;
    }
    display_set_scanout(&p->display, buf, size, p->scan_offset, p->display.stride, p->display.width, p->display.height,
                        p->blank, GC824_DRAM_SIZE);
    gc824_clip_rebuild(p); // masks derive from the restored regions

    display_mark_all_dirty(&p->display);
}

// The block's fixed records: the registers, the display head and the three
// memories, each its size in this build (the sparse register window and the
// caches after them are as long as what they hold).
static bool card_checkpoint_check(checkpoint_t *cp, const char *path) {
    const uint64_t sizes[] = {display_card_824gc_priv_t_cp_prefix, sizeof(display_head_t), GC824_VRAM_SIZE,
                              GC824_SRAM_SIZE, GC824_DRAM_SIZE};
    return checkpoint_check_record_sizes(cp, path, sizes, 5);
}

static const nubus_card_ops_t display_card_824gc_ops = {
    .init = card_init,
    .regions = card_regions,
    .checkpoint_save = card_checkpoint_save,
    .checkpoint_restore = card_checkpoint_restore,
    .checkpoint_check = card_checkpoint_check,
    .teardown = card_teardown,
    .reset = card_reset,
    .on_vbl = card_on_vbl,
    .frame_ns = card_frame_ns,
    .display = card_display,
    .fb_base = card_fb_base,
    .vram = card_vram,
};

// === Factory + kind descriptor ==============================================

// Seedable BOOT depths: the boot family stops at 8 bpp; the configurations'
// 16 and 32 bpp modes are reached at run time through Monitors (cscSetMode →
// VidComm), as on hardware.
static const int display_card_824gc_depths[] = {1, 2, 4, 8, 0};
// The 21" monitors' boot family stops at 4 bpp (the 1152 x 870 raster at
// 8 bpp needs the 32-bit family's frame buffer); 8 bpp is a run-time mode.
static const int display_card_824gc_depths_21[] = {1, 2, 4, 0};
// Every monitor the card drives, each the configuration PrimaryInit boots for
// it (srsrc_sister: the config code in its low three bits, the `$Ax` family
// id, which the slot PRAM keeps).  Ids are prefixed "gc_" so they do not
// collide with another card's when a slot entry's video_mode= names one.
// The 13" RGB leads: the card's default monitor.
static const nubus_monitor_t display_card_824gc_monitors[] = {
    {.id = "gc_13in_rgb",
     .monitor = "13in_rgb",
     .width = 640,
     .height = 480,
     .depths = display_card_824gc_depths,
     .sense_code = 6,
     .srsrc_sister = 0xA6},
    {.id = "gc_12in_rgb",
     .monitor = "12in_rgb",
     .width = 512,
     .height = 384,
     .depths = display_card_824gc_depths,
     .sense_code = 2,
     .srsrc_sister = 0xA2},
    {.id = "gc_15in_bw",
     .monitor = "15in_portrait",
     .width = 640,
     .height = 870,
     .depths = display_card_824gc_depths,
     .sense_code = 1,
     .srsrc_sister = 0xA1},
    {.id = "gc_21in_mono",
     .monitor = "21in_mono",
     .width = 1152,
     .height = 870,
     .depths = display_card_824gc_depths_21,
     .sense_code = 3,
     .srsrc_sister = 0xA3},
    {.id = "gc_21in_rgb",
     .monitor = "21in_rgb",
     .width = 1152,
     .height = 870,
     .depths = display_card_824gc_depths_21,
     .sense_code = 0,
     .srsrc_sister = 0xA7},
    {.id = "gc_832x624",
     .monitor = "16in_rgb",
     .width = 832,
     .height = 624,
     .depths = display_card_824gc_depths,
     .sense_code = 7,
     .ext_sense = 0x2D,
     .srsrc_sister = 0xA5,
     .refresh_mhz = 74550,
     .vtotal = 667},
    {.id = "gc_ntsc",
     .monitor = "ntsc",
     .width = 512,
     .height = 384,
     .depths = display_card_824gc_depths,
     .sense_code = 7,
     .ext_sense = 0x14,
     .srsrc_sister = 0xA4,
     .refresh_mhz = 59940,
     .vtotal = 525},
    {.id = "gc_640x480",
     .monitor = "pal",
     .width = 640,
     .height = 480,
     .depths = display_card_824gc_depths,
     .sense_code = 7,
     .ext_sense = 0x00,
     // config 0; PrimaryInit compares the saved low 3 bits with the detected
     // configuration and resets spDepth to $80 on a mismatch.
     .srsrc_sister = 0x80,
     .refresh_mhz = 50000,
     .vtotal = 625},
    {0},
};

// The card's private state behind a view node (the view exists only on this
// card's kind, card_view.h).
static display_card_824gc_priv_t *node_priv(struct object *self) {
    nubus_card_t *card = (nubus_card_t *)object_data(self);
    return card ? card->priv : NULL;
}

// --- machine.nubus.slot[N].card.gc -------------------------------------------
// This card's own views, which its KIND declares (card_view.h).
static DEF_GETTER(gc_attr_state) {
    display_card_824gc_priv_t *p = node_priv(self);
    return val_str(p ? state_name(p->state) : "");
}
static DEF_GETTER(gc_attr_cb) {
    display_card_824gc_priv_t *p = node_priv(self);
    return val_uint(4, p ? p->cb_nubus : 0);
}
static DEF_GETTER(gc_attr_seq) {
    display_card_824gc_priv_t *p = node_priv(self);
    return val_uint(4, p ? p->expected_seq : 0);
}
static DEF_GETTER(gc_attr_lastfunc) {
    display_card_824gc_priv_t *p = node_priv(self);
    return val_uint(4, p ? p->last_func : 0);
}
static DEF_GETTER(gc_attr_rpc_count) {
    display_card_824gc_priv_t *p = node_priv(self);
    return val_uint(8, p ? p->rpc_count : 0);
}
static DEF_GETTER(gc_attr_queue_bytes) {
    display_card_824gc_priv_t *p = node_priv(self);
    return val_uint(8, p ? p->queue_bytes : 0);
}
static DEF_GETTER(gc_attr_on) {
    display_card_824gc_priv_t *p = node_priv(self);
    return val_bool(p && p->gc_on);
}
static DEF_GETTER(gc_attr_error) {
    display_card_824gc_priv_t *p = node_priv(self);
    return val_int(p ? p->error : 0);
}
static DEF_GETTER(gc_attr_force_decline_get) {
    display_card_824gc_priv_t *p = node_priv(self);
    return val_bool(p && p->force_decline);
}
static DEF_SETTER(gc_attr_force_decline_set) {
    if (in.kind != VK_BOOL) {
        value_free(&in);
        return val_err("gc.force_decline: expected a boolean");
    }
    display_card_824gc_priv_t *p = node_priv(self);
    if (p)
        p->force_decline = in.b;
    value_free(&in);
    return val_none();
}
static const member_t gc_members[] = {
    {.kind = MK_ATTR,
     .name = "state",
     .doc = "Bring-up state: reset / booted / armed / gc-on / error",
     .attr = {.type = VK_STRING, .get = gc_attr_state}                                            },
    {.kind = MK_ATTR,
     .name = "cb",
     .doc = "Published NuBus address of the command block (0 until booted)",
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, .get = gc_attr_cb}                },
    {.kind = MK_ATTR,
     .name = "seq",
     .doc = "Next expected RPC sequence word",
     .attr = {.type = VK_UINT, .get = gc_attr_seq}                                                },
    {.kind = MK_ATTR,
     .name = "lastfunc",
     .doc = "Last dispatched RPC func code",
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, .get = gc_attr_lastfunc}          },
    {.kind = MK_ATTR,
     .name = "rpc_count",
     .doc = "Total RPCs (Transport A doorbell) serviced",
     .attr = {.type = VK_UINT, .get = gc_attr_rpc_count}                                          },
    {.kind = MK_ATTR,
     .name = "queue_bytes",
     .doc = "Total Transport-B (DrawMultiObject queue) bytes drained",
     .attr = {.type = VK_UINT, .get = gc_attr_queue_bytes}                                        },
    {.kind = MK_ATTR,
     .name = "on",
     .doc = "Acceleration turned ON (Control $0D firmware kick observed)",
     .attr = {.type = VK_BOOL, .get = gc_attr_on}                                                 },
    {.kind = MK_ATTR,
     .name = "error",
     .doc = "Last posted accelerator error code (0 = none)",
     .attr = {.type = VK_INT, .get = gc_attr_error}                                               },
    {.kind = MK_ATTR,
     .name = "force_decline",
     .doc = "Decline the drawing funcs ($2D/$15/$30) so the ROM path renders everything (the differential oracle)",
     .attr = {.type = VK_BOOL, .get = gc_attr_force_decline_get, .set = gc_attr_force_decline_set}},
};
static const class_desc_t display_card_824gc_gc_class = {.name = "gc",
                                                         .doc = "The 8*24 GC card's accelerator: RPC state and queue",
                                                         .members = gc_members,
                                                         .n_members = sizeof(gc_members) / sizeof(gc_members[0])};

// The card's views (card_view.h): the accelerator, kept out of the default
// SYSTEM tree.
static const card_view_t display_card_824gc_views[] = {
    {.name = "gc", .cls = &display_card_824gc_gc_class, .label = "GC Accelerator", .order = 50, .advanced = true},
    {0},
};

// The rows the substitute ROM carries: config 0 (640×480) only for now --
// the 16" config rides the GC-OS VidComm channel and lands with the
// extended-mode work.
static const nubus_monitor_t display_card_824gc_substitute_monitors[] = {
    {.id = "gc_640x480",
     .monitor = "13in_rgb",
     .width = 640,
     .height = 480,
     .depths = display_card_824gc_depths,
     .sense_code = 6,
     // The GS ROM's boot family id (low 3 bits = config 0); its
     // PrimaryInit rewrites the sister bytes to this id.
     .srsrc_sister = 0x80},
    {0},
};

static bool startup_record(const slot_opts_t *e, uint8_t rec[8]);

const nubus_card_kind_t display_card_824gc_kind = {
    .id = "824gc",
    .class_name = "display_card_824gc",
    .display_name = "Macintosh Display Card 8\xe2\x80\xa2"
                    "24 GC",
    .attach = CARD_ATTACH_NUBUS,
    .requires_vrom = true,
    .substitute = true,
    .monitors = display_card_824gc_monitors,
    .substitute_monitors = display_card_824gc_substitute_monitors,
    .declrom_bus_size = GC824_DECLROM_BUS_SIZE,
    .gsvrom = GSVROM_MDCGC,
    .ops = &display_card_824gc_ops,
    .startup_record = startup_record,
    .views = display_card_824gc_views,
};

// === Video-mode selection ===================================================

static bool video_mode_lookup(const char *id, const nubus_monitor_t **out_monitor, int *out_depth_bpp) {
    return nubus_monitor_mode_lookup(display_card_824gc_monitors, id, out_monitor, out_depth_bpp);
}

// The slot's startup-mode record: the sPRAMRec the Monitors control
// panel saves -- BoardID $002C, savedMode (spDepth), and in bytes 3/4 the
// monitor's CONFIG CODE rather than an sResource id (the row's
// srsrc_sister; PrimaryInit compares its low 3 bits with the detected
// configuration).
static bool startup_record(const slot_opts_t *e, uint8_t rec[8]) {
    const nubus_monitor_t *row = NULL;
    int depth = 0;
    if (!e->video_mode[0] || !video_mode_lookup(e->video_mode, &row, &depth))
        return false;
    uint8_t sp_depth = nubus_spdepth_for_bpp(depth, 0x83);
    const uint8_t r[8] = {0x00, 0x2C, sp_depth, row->srsrc_sister, row->srsrc_sister, 0, 0, 0};
    memcpy(rec, r, sizeof r);
    return true;
}
