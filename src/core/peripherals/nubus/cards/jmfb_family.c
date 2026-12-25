// SPDX-License-Identifier: MIT
// Copyright (c) pappadf
//
// jmfb_family.c
// See jmfb_family.h.  This is jmfb.c's model, moved -- not a merge of the two
// copies.  Where they differed it was only ever that the 8*24 GC's port had
// dropped things: the log lines, the LSR decode, the comments recording WHY a
// bus convention is what it is.  Taking the poorer copy's silence into the
// shared model would have thrown away the thing that made sharing worth doing.

#include "jmfb_family.h"

#include "log.h"
#include "nubus.h"

LOG_SHARED(mdc, .role = "display", .classes = {"mdc_8_24", "display_card_824gc"});

pixel_format_t jmfb_depth_to_format(uint16_t pbcr) {
    // 24 bpp is depth=3 plus PBCR bit 1, and the System 7 driver only toggles
    // bit 1 once it is already at 8 bpp -- so this result is the right
    // starting point and the write handler upgrades it.
    switch ((pbcr >> 3) & 0x3) {
    case 0:
        return PIXEL_1BPP_MSB;
    case 1:
        return PIXEL_2BPP_MSB;
    case 2:
        return PIXEL_4BPP_MSB;
    case 3:
    default:
        return PIXEL_8BPP;
    }
}

void jmfb_apply_scanout(jmfb_regs_t *r, const jmfb_bind_t *b) {
    if (!r || !b || !b->display)
        return;
    if (r->row_words == 0)
        return; // chip-reset sentinel; preserve the last good descriptor

    uint32_t stride, width;
    if (b->display->format == PIXEL_32BPP_XRGB) {
        stride = (uint32_t)r->row_words * 32u / 3u;
        width = stride / 4u;
    } else {
        stride = (uint32_t)r->row_words * 4u;
        width = (uint32_t)r->row_words * 32u / display_bpp(b->display->format);
    }

    // Byte offset into the store is depth-dependent.  For <=8 bpp the encoded
    // value x 32 = byte offset.  For 24 bpp the JMFB driver writes
    // `(defmBaseOffset * 3/4) >> 5 >> 1` (its TFBM30 parms) -- inverted, that
    // is `value * 32 * 8/3`, which is the x32/3 stride formula scaled by 8 to
    // get from row-stride units back to bytes.
    uint64_t offset = (b->display->format == PIXEL_32BPP_XRGB) ? (uint64_t)r->video_base * 32u * 8u / 3u
                                                               : (uint64_t)r->video_base * 32u;
    if (offset > UINT32_MAX)
        offset = UINT32_MAX; // guaranteed to fail the fit test below

    // Held blanked (a /RESET with sync off, until the guest writes VideoBase):
    // refuse the store, so the descriptor falls back to `blank`.  Otherwise
    // there is no blank: a descriptor VRAM cannot back scans nothing.
    if (r->blanked)
        display_set_scanout(b->display, NULL, b->store_size, (uint32_t)offset, stride, width, r->raster_h, b->blank,
                            b->blank_size);
    else
        display_set_scanout(b->display, b->store, b->store_size, (uint32_t)offset, stride, width, r->raster_h, NULL, 0);
}

// Decode the three completed long writes into one palette entry.  Two
// protocols share the register, and the driver picks one per monitor:
//
//   * per component: each long's low byte is one component, R, G, B in turn
//     (the 12"/13" RGB and Kong modes: the driver writes $00BBGGRR, then the
//     same shifted right by 8, twice);
//   * packed: two cleared longs, then all three components as $00BBGGRR in
//     the last one (the Portrait modes).
//
// Neither the RAMDAC's mode bits nor the register state the driver leaves
// says which one is in use (a Portrait at 8 bpp has CLUTPBCR $B8, the 13" RGB
// $98, and bit 1 -- direct mode -- is clear in both), so the protocol is read
// from the entries, and an entry the values cannot decide takes the protocol
// the last decidable entry used.  Packed pure red ($0, $0, $000000RR) and a
// per-component (0, 0, B) are the same three longs; the latch tells them
// apart wherever the driver has loaded any other entry first.
static void clut_finalize_entry(jmfb_regs_t *r, const jmfb_bind_t *b, uint8_t idx) {
    uint32_t w0 = r->clut_pending[0];
    uint32_t w1 = r->clut_pending[1];
    uint32_t w2 = r->clut_pending[2];
    if (w0 != 0 || w1 != 0)
        r->clut_packed = 0; // a component in an early long: per-component
    else if ((w2 & 0xFFFFFF00u) != 0)
        r->clut_packed = 1; // components above the low byte: packed
    rgba8_t e;
    if (r->clut_packed) {
        e.r = (uint8_t)(w2 & 0xFFu);
        e.g = (uint8_t)((w2 >> 8) & 0xFFu);
        e.b = (uint8_t)((w2 >> 16) & 0xFFu);
    } else {
        e.r = (uint8_t)(w0 & 0xFFu);
        e.g = (uint8_t)(w1 & 0xFFu);
        e.b = (uint8_t)(w2 & 0xFFu);
    }
    e.a = 255;
    if (b->clut)
        b->clut[idx] = e;
    if (b->display)
        b->display->clut_dirty = true;
}

// --- JMFB block -------------------------------------------------------------
//
// LSR / VideoBase / RowWords are 16-bit registers occupying the LOW half of a
// 32-bit-aligned slot -- Apple's bus convention for half-word registers in
// long-aligned slot space.  When the driver writes one with `move.l #N,
// (slot)`, the card's io_write32 splits it into io_write16(slot, hi=0) and
// io_write16(slot+2, lo=N): the meaningful value lands at slot+2 and slot is a
// no-op write of zero.  Reads mirror it -- slot+2 returns the register, slot
// returns the high half's zero.
//
// The header keeps Apple's spec naming (the slot offset), and the handlers
// dispatch on slot+2 for data while accepting the high-half pass.  Without the
// split, the OS's `move.l #$50, (VideoBase)` clobbered video_base to 0 -- the
// high-half write hit the slot case while the meaningful $50 fell through to
// the unmodelled default -- pointing display.bits at the store's base instead
// of +$A00 and shifting the rendered framebuffer ~32 rows up.

static void jmfb_block_write16(jmfb_regs_t *r, const jmfb_bind_t *b, uint32_t off, uint16_t val) {
    switch (off) {
    case JMFB_REG_CSR:
        // High 16 bits of the 32-bit CSR.  No documented soft-controlled bits
        // modelled here -- accept-and-ignore.
        return;
    case JMFB_REG_CSR + 2: {
        // Low 16 bits: the software control bits.  The ROM builds the
        // register up by read-modify-write (PIXSEL1, then VRSTB, then REFEN),
        // so every bit it writes is kept; the sense field is the monitor's and
        // is not writable.  VRSTB is an active-low reset level: the chip is
        // held in reset while it reads 0, and it is the 1 -> 0 edge that
        // resets the RAMDAC's R/G/B phase.
        uint16_t old = r->csr;
        r->csr = (uint16_t)(val & JMFB_CSR_MASK_SENSE);
        if ((old & JMFB_CSR_VRSTB) && !(val & JMFB_CSR_VRSTB)) {
            ramdac_seq_set_waddr(&r->clut_seq, ramdac_seq_addr(&r->clut_seq));
            LOG_OBJ(b->card->object, 2, "%s CSR: VRSTB low (master reset)", b->tag);
        }
        if ((val & ~old) & JMFB_CSR_REFEN)
            LOG_OBJ(b->card->object, 4, "%s CSR: REFEN set", b->tag);
        if ((val & ~old) & JMFB_CSR_VIDGO)
            LOG_OBJ(b->card->object, 4, "%s CSR: VIDGO set (video transfer enabled)", b->tag);
        return;
    }
    case JMFB_REG_LSR:
    case JMFB_REG_VIDEO_BASE:
    case JMFB_REG_ROW_WORDS:
        return; // high half of a long write -- bus discards
    case JMFB_REG_LSR + 2:
        r->lsr = val;
        LOG_OBJ(b->card->object, 4, "%s LSR write %04x (accept-and-log)", b->tag, val);
        return;
    case JMFB_REG_VIDEO_BASE + 2:
        r->video_base = val;
        // The guest programming the scan base is what ends the blank a /RESET
        // left: every driver writes it (Apple's PrimaryInit, the GS vROM's),
        // where the CSR strobes are Apple's alone.  Apple's PrimaryInit writes
        // it just before its gray fill, so the old VRAM can show for a few
        // milliseconds, as it would on the hardware.
        r->blanked = 0;
        jmfb_apply_scanout(r, b);
        if (b->display)
            b->display->fb_dirty = true;
        return;
    case JMFB_REG_ROW_WORDS + 2:
        r->row_words = val;
        jmfb_apply_scanout(r, b);
        if (b->display)
            b->display->shape_dirty = true;
        return;
    default:
        LOG_OBJ(b->card->object, 1, "%s block write at +%02x = %04x (unmodeled)", b->tag, off, val);
        return;
    }
}

static uint16_t jmfb_block_read16(jmfb_regs_t *r, const jmfb_bind_t *b, uint32_t off) {
    switch (off) {
    case JMFB_REG_CSR:
        // The CSR is a 32-bit register at offset $00.  Apple's PrimaryInit
        // reads sense via `BFEXTU (A1,D1.L){20:3},D4` -- bits 20..22 of the
        // 32-bit memory value, which is the LOW 16-bit half (bits 9..11
        // LSB-numbered).  So the sense lines live at offset $02, and offset
        // $00 is the high half, which has no modelled bits.
        return 0;
    case JMFB_REG_CSR + 2:
        return (uint16_t)((r->csr & JMFB_CSR_MASK_SENSE) | ((r->sense_code & 7) << 9));
    case JMFB_REG_LSR:
    case JMFB_REG_VIDEO_BASE:
    case JMFB_REG_ROW_WORDS:
        return 0; // high half of a long read -- bus drives zero
    case JMFB_REG_LSR + 2:
        return r->lsr;
    case JMFB_REG_VIDEO_BASE + 2:
        return r->video_base;
    case JMFB_REG_ROW_WORDS + 2:
        return r->row_words;
    default:
        LOG_OBJ(b->card->object, 1, "%s block read at +%02x (unmodeled, returning 0)", b->tag, off);
        return 0;
    }
}

// --- Stopwatch block --------------------------------------------------------
//
// Same 16-bit-in-32-bit-slot convention.  SWStatusReg's +2 read path was
// always right because the Apple driver's `BFEXTU (A0){#$1D:#$1}` test made
// the convention obvious there; SWICReg / SWClrVInt writes were silently lost
// on long-write paths until it was applied to them too.

static void stopwatch_write16(jmfb_regs_t *r, const jmfb_bind_t *b, uint32_t off, uint16_t val) {
    switch (off) {
    case JMFB_REG_SW_IC:
    case JMFB_REG_SW_CLR_INT:
    case JMFB_REG_SW_STATUS:
        return; // high half of a long write -- bus discards
    case JMFB_REG_SW_IC + 2:
        // Bit 1 = VINT_DISABLE (active-high mask): cleared = VBL IRQ on every
        // VBL, set = masked.  The card's on_vbl hook gates on this.
        r->sw_ic = val;
        if (val & JMFB_SWIC_SRST)
            LOG_OBJ(b->card->object, 2, "%s SWICReg: soft reset", b->tag);
        return;
    case JMFB_REG_SW_CLR_INT + 2:
        // Write any value clears the pending VBL and de-asserts the slot's IRQ
        // on the bus controller.
        if (b->card)
            nubus_deassert_irq(b->card);
        return;
    case JMFB_REG_SW_STATUS + 2:
        // Read-mostly on hardware; the System 7 driver writes here to clear
        // bits.  Accept-and-log.
        r->sw_status = val;
        return;
    default:
        LOG_OBJ(b->card->object, 1, "%s Stopwatch block write at +%02x = %04x (unmodeled)", b->tag, off, val);
        return;
    }
}

static uint16_t stopwatch_read16(jmfb_regs_t *r, const jmfb_bind_t *b, uint32_t off, bool peek) {
    switch (off) {
    case JMFB_REG_SW_STATUS:
        // Top half of the 32-bit status word.  Real hardware exposes the VBL
        // toggle at LONG-word bit 2 (= byte $C3 bit 2, big-endian), which the
        // Apple driver polls via BFEXTU (A0){#$1D:#$1}.  The toggle is in the
        // +2 path below; this half is a stable 0.
        return 0;
    case JMFB_REG_SW_STATUS + 2:
        // Bit 2 of this half is the VBL toggle the OS polls.  Flip it on every
        // read so the poll sees both edges; a peek reports the edge the next
        // read would see, without flipping it.
        if (peek)
            return (r->sw_status ^ 0x0004u) & 0x0004u;
        r->sw_status ^= 0x0004u;
        return r->sw_status & 0x0004u;
    case JMFB_REG_SW_IC:
        return 0; // high half -- bus drives zero
    case JMFB_REG_SW_IC + 2:
        return r->sw_ic;
    default:
        LOG_OBJ(b->card->object, 1, "%s Stopwatch block read at +%02x (unmodeled)", b->tag, off);
        return 0;
    }
}

// --- CLUT block -------------------------------------------------------------
//
// The RAMDAC registers follow the same 16-bit-in-32-bit-slot convention as the
// JMFB block: the meaningful half is at slot+2.  Without that, the driver's
// cscSetEntries writes land on the unmodelled default while the slot+0 cases
// catch only the high-half zero -- the palette stays pinned to the init
// grayscale ramp -- and cscSetMode's CLUTPBCR writes are likewise lost, so
// depth changes from the Monitors control panel never reach display.format.

static void clut_write16(jmfb_regs_t *r, const jmfb_bind_t *b, uint32_t off, uint16_t val) {
    switch (off) {
    case JMFB_REG_CLUT_ADDR:
    case JMFB_REG_CLUT_PBCR:
        return; // high half of a long write -- bus discards
    case JMFB_REG_CLUT_DATA:
        // High half of a CLUTDataReg long write -- stash it so the low half
        // can reassemble the full 32-bit value below.
        r->clut_long_hi = val;
        return;
    case JMFB_REG_CLUT_ADDR + 2:
        // The index maps into the low byte; a write resets the R/G/B
        // sub-counter so the next three data writes load the new entry.
        ramdac_seq_set_waddr(&r->clut_seq, (uint8_t)(val & 0xFFu));
        return;
    case JMFB_REG_CLUT_DATA + 2: {
        uint32_t full = ((uint32_t)r->clut_long_hi << 16) | val;
        r->clut_long_hi = 0;
        // The sequencer latches the low byte; the whole long is kept here,
        // since the 24 bpp protocol carries all three components in the last long
        uint8_t idx;
        r->clut_pending[r->clut_seq.phase % 3u] = full;
        if (ramdac_seq_write(&r->clut_seq, (uint8_t)full, &idx))
            clut_finalize_entry(r, b, idx);
        return;
    }
    case JMFB_REG_CLUT_PBCR + 2: {
        r->clut_pbcr = val;
        pixel_format_t f = jmfb_depth_to_format(val);
        // Bit 1 = 24 bpp packed (RAMDAC bypass) on top of the depth=3 case.
        if ((val & JMFB_PBCR_DIRECT) && f == PIXEL_8BPP)
            f = PIXEL_32BPP_XRGB;
        if (b->display && b->display->format != f) {
            b->display->format = f;
            // A depth change moves BOTH halves -- the 24 bpp offset formula
            // and the stride -- so re-decide the whole descriptor.
            jmfb_apply_scanout(r, b);
            b->display->shape_dirty = true;
        }
        return;
    }
    default:
        LOG_OBJ(b->card->object, 1, "%s CLUT block write at +%02x = %04x (unmodeled)", b->tag, off, val);
        return;
    }
}

static uint16_t clut_read16(jmfb_regs_t *r, const jmfb_bind_t *b, uint32_t off) {
    switch (off) {
    case JMFB_REG_CLUT_ADDR:
    case JMFB_REG_CLUT_PBCR:
        return 0; // high half of a long read -- bus drives zero
    case JMFB_REG_CLUT_ADDR + 2:
        return ramdac_seq_addr(&r->clut_seq);
    case JMFB_REG_CLUT_PBCR + 2:
        return r->clut_pbcr;
    default:
        LOG_OBJ(b->card->object, 1, "%s CLUT block read at +%02x (unmodeled)", b->tag, off);
        return 0;
    }
}

// --- Dispatch ---------------------------------------------------------------

void jmfb_write16(jmfb_regs_t *r, const jmfb_bind_t *b, int blk, uint32_t off, uint16_t val) {
    if (!r || !b)
        return;
    switch (blk) {
    case JMFB_BLK_JMFB:
        jmfb_block_write16(r, b, off, val);
        return;
    case JMFB_BLK_STOPWATCH:
        stopwatch_write16(r, b, off, val);
        return;
    case JMFB_BLK_CLUT:
        clut_write16(r, b, off, val);
        return;
    default:
        return; // Endeavor is the caller's (jmfb_family.h)
    }
}

static uint16_t jmfb_access16(jmfb_regs_t *r, const jmfb_bind_t *b, int blk, uint32_t off, bool peek) {
    if (!r || !b)
        return 0;
    switch (blk) {
    case JMFB_BLK_JMFB:
        return jmfb_block_read16(r, b, off);
    case JMFB_BLK_STOPWATCH:
        return stopwatch_read16(r, b, off, peek);
    case JMFB_BLK_CLUT:
        return clut_read16(r, b, off);
    default:
        return 0; // Endeavor is the caller's (jmfb_family.h)
    }
}

uint16_t jmfb_read16(jmfb_regs_t *r, const jmfb_bind_t *b, int blk, uint32_t off) {
    return jmfb_access16(r, b, blk, off, false);
}

uint16_t jmfb_peek16(jmfb_regs_t *r, const jmfb_bind_t *b, int blk, uint32_t off) {
    return jmfb_access16(r, b, blk, off, true);
}

// --- The bus side -----------------------------------------------------------
//
// The card sees the CPU's access width.  A long is two 16-bit register halves
// (the high half first), a word is one register half, and a byte is one lane
// of its half -- except at the CLUT ports, which take bytes directly: Linux's
// macfb (mdc_setpalette) stores the index as one byte at the address port's
// high lane ($200200) and each component as one byte at the data port's low
// lane ($200207).  The index byte loads the palette index wherever it lands
// in the slot; a data byte arrives in its own lane of the long, so the low
// lane presents $000000vv (the component), not the byte copied into both
// halves of a word.

static uint16_t bus_read16(jmfb_regs_t *r, const jmfb_bind_t *b, uint32_t rel, bool peek) {
    int blk = (int)(rel >> 8);
    uint32_t off = rel & 0xFFu;
    uint16_t v;
    if (blk == JMFB_BLK_ENDEAVOR)
        v = b->endeavor_read16 ? b->endeavor_read16(b->endeavor_ctx, off) : 0;
    else
        v = jmfb_access16(r, b, blk, off, peek);
    // Register-level trace (`log.set class=mdc level=5`): every guest access.
    if (!peek)
        LOG_OBJ(b->card->object, 5, "%s rd %d:%02x = %04x", b->tag, blk, off, v);
    return v;
}

static void bus_write16(jmfb_regs_t *r, const jmfb_bind_t *b, uint32_t rel, uint16_t val) {
    int blk = (int)(rel >> 8);
    uint32_t off = rel & 0xFFu;
    LOG_OBJ(b->card->object, 5, "%s wr %d:%02x = %04x", b->tag, blk, off, val);
    if (blk == JMFB_BLK_ENDEAVOR) {
        if (b->endeavor_write16)
            b->endeavor_write16(b->endeavor_ctx, off, val);
        return;
    }
    jmfb_write16(r, b, blk, off, val);
}

uint32_t jmfb_bus_read(jmfb_regs_t *r, const jmfb_bind_t *b, uint32_t rel, unsigned width, bool peek) {
    if (!r || !b || rel >= JMFB_WINDOW_SIZE)
        return 0;
    if (width == 1) {
        uint16_t v = bus_read16(r, b, rel & ~1u, peek);
        return (rel & 1) ? (v & 0xFFu) : (uint32_t)(v >> 8);
    }
    if (width == 2)
        return bus_read16(r, b, rel, peek);
    return ((uint32_t)bus_read16(r, b, rel, peek) << 16) | bus_read16(r, b, rel + 2, peek);
}

void jmfb_bus_write(jmfb_regs_t *r, const jmfb_bind_t *b, uint32_t rel, uint32_t val, unsigned width) {
    if (!r || !b || rel >= JMFB_WINDOW_SIZE)
        return;
    if (width == 4) {
        bus_write16(r, b, rel, (uint16_t)(val >> 16));
        bus_write16(r, b, rel + 2, (uint16_t)val);
        return;
    }
    if (width == 2) {
        bus_write16(r, b, rel, (uint16_t)val);
        return;
    }
    uint8_t v = (uint8_t)val;
    if ((rel >> 8) == JMFB_BLK_CLUT) {
        uint32_t slot = rel & 0xFCu, lane = rel & 3u;
        if (slot == JMFB_REG_CLUT_ADDR) {
            LOG_OBJ(b->card->object, 5, "%s wr8 %d:%02x = %02x", b->tag, JMFB_BLK_CLUT, rel & 0xFFu, v);
            ramdac_seq_set_waddr(&r->clut_seq, v);
            return;
        }
        if (slot == JMFB_REG_CLUT_DATA) {
            // The byte in its own lane of the long, the other lanes zero.
            uint32_t full = (uint32_t)v << (8u * (3u - lane));
            if (lane < 2) {
                r->clut_long_hi = (uint16_t)(full >> 16); // the high half; the low half completes it
                return;
            }
            r->clut_long_hi = 0;
            bus_write16(r, b, (rel & ~3u) + 2, (uint16_t)full);
            return;
        }
    }
    // Any other register: the byte on both lanes of its 16-bit half, as the
    // 68020/030 drives a byte store.
    bus_write16(r, b, rel & ~1u, (uint16_t)((uint16_t)v | ((uint16_t)v << 8)));
}
