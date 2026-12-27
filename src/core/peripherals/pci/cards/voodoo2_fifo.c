// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// voodoo2_fifo.c
// The Voodoo2's CMDFIFO engine (V2 §11, pp.120-127): the second 2 MB of the
// aperture as a command ring in frame-buffer memory, its packet types
// executed against the register file and the memories.

#include "voodoo2_priv.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

LOG_USE_CLASS(voodoo2);

// The CMDFIFO engine (V2 §11, pp.120-127)
// ============================================================
// With fbiInit7[8] set, the second 2 MB of the aperture becomes a
// write-only command port: writes land in a circular buffer in offscreen
// framebuffer memory (cmdFifoBaseAddr's page range), the hardware counts
// them in (with hole counting for out-of-order CPU write buffers, or a
// software-managed bump), and an on-chip parser executes the packet
// stream, advancing cmdFifoRdPtr.  Mac Glide's whole RENDER path runs
// through this engine — grSstWinOpen polls cmdFifoRdPtr for fifo room,
// so a model that never advances it hangs the guest (the idle-contract
// lesson, §12.3, in different clothes).
//
// The execution model is the synchronous one used everywhere else in
// this file: after every fifo write (or bump), all COMPLETE packets are
// parsed and executed immediately, so the read pointer is always caught
// up and depth returns to zero.  Partial packets wait for their tail.

static uint32_t v2_fifo_base_bytes(const voodoo2_t *v) {
    return (v->reg[R_CMDFIFO_BASE] & 0x3FFu) << 12; // pageStart
}
static uint32_t v2_fifo_end_bytes(const voodoo2_t *v) {
    return ((((v->reg[R_CMDFIFO_BASE] >> 16) & 0x3FFu) + 1u) << 12); // pageEnd, inclusive
}

// The disjointness check: does the fifo's page range intersect
// any colour/aux buffer's extent (rows of the programmed raster at the
// programmed stride)?  Re-evaluated when the fifo or the buffer
// geometry is programmed; a true answer is logged once and makes every
// fifo write fence, so the executor and the parser never race on the
// shared pages.
void v2_check_fifo_overlap(voodoo2_t *v) {
    bool overlap = false;
    if (v->reg[R_FBIINIT7] & FBIINIT7_CMDFIFO_EN) {
        uint32_t f0 = v2_fifo_base_bytes(v), f1 = v2_fifo_end_bytes(v);
        uint32_t rows = v2_screen_height(v), stride = v2_tiles_in_x(v) * 32u * 2u;
        uint32_t nbuf = v2_color_buffers(v) + 1u; // colour buffers plus the aux
        for (uint32_t b = 0; b < nbuf && !overlap; b++) {
            uint32_t sel = b == nbuf - 1u ? 3u : b; // the last is the aux select
            uint32_t b0 = v2_buffer_addr(v, sel, 0u, 0u);
            uint32_t b1 = b0 + rows * stride;
            overlap = b0 < f1 && f0 < b1;
        }
    }
    if (overlap && !v->fifo_overlaps_buffers)
        LOG_OBJ(v->dev->object, 1,
                "cmdFifo pages [%06X,%06X) overlap a render buffer — every fifo write now fences the rasteriser",
                v2_fifo_base_bytes(v), v2_fifo_end_bytes(v));
    v->fifo_overlaps_buffers = overlap;
}

static uint32_t v2_fifo_read32(const voodoo2_t *v, uint32_t addr) {
    addr &= V2_FB_SIZE - 1u;
    return (uint32_t)v->fb_ram[addr] | ((uint32_t)v->fb_ram[(addr + 1) & (V2_FB_SIZE - 1u)] << 8) |
           ((uint32_t)v->fb_ram[(addr + 2) & (V2_FB_SIZE - 1u)] << 16) |
           ((uint32_t)v->fb_ram[(addr + 3) & (V2_FB_SIZE - 1u)] << 24);
}

// Register writes issued by the fifo parser, logged so a level-5 trace
// really is "all writes" — the packet stream carries the entire render
// path, and a trace blind to it reads as a card nobody is drawing on.
static void v2_fifo_reg_write(voodoo2_t *v, int idx, uint32_t chip_mask, uint32_t value) {
    LOG_OBJ(v->dev->object, 5, "fifo wr $%03X = %08X (chip %X)", idx * 4, value, chip_mask);
    v2_reg_write(v, idx, chip_mask, value);
}

// Words per vertex of a packet-3 data group, from the parameter mask.
static uint32_t v2_pkt3_vertex_words(uint32_t w0) {
    uint32_t mask = (w0 >> 10) & 0xFFu;
    bool packed = (w0 >> 28) & 1u;
    uint32_t n = 2; // X, Y
    if (mask & 0x01u)
        n += packed ? 1u : 3u; // ARGB packed, or R,G,B
    if ((mask & 0x02u) && !packed)
        n += 1; // separate alpha
    if (mask & 0x04u)
        n += 1; // Z
    if (mask & 0x08u)
        n += 1; // Wb
    if (mask & 0x10u)
        n += 1; // W0
    if (mask & 0x20u)
        n += 2; // S0, T0
    if (mask & 0x40u)
        n += 1; // W1
    if (mask & 0x80u)
        n += 2; // S1, T1
    return n;
}

// Total length in words of the packet whose header is `w0`, or 0 when
// the type is unknown (the stream is broken; the parser stops).
static uint32_t v2_packet_words(uint32_t w0) {
    switch (w0 & 7u) {
    case 0:
        return ((w0 >> 3) & 7u) == 4u ? 2u : 1u; // JMP AGP takes 2 words
    case 1:
        return 1u + (w0 >> 16);
    case 2:
        return 1u + (uint32_t)__builtin_popcount(w0 >> 3);
    case 3:
        return 1u + ((w0 >> 6) & 0xFu) * v2_pkt3_vertex_words(w0) + ((w0 >> 29) & 7u);
    case 4:
        return 1u + (uint32_t)__builtin_popcount((w0 >> 15) & 0x3FFFu) + ((w0 >> 29) & 7u);
    case 5:
        return 2u + ((w0 >> 3) & 0x7FFFFu);
    default:
        return 0;
    }
}

// Execute complete packets from the fifo until depth runs dry.
static void v2_fifo_execute_body(voodoo2_t *v);
void v2_fifo_execute(voodoo2_t *v) {
    uint64_t t0 = v->stats.on ? v2_tsc() : 0;
    v2_fifo_execute_body(v);
    if (v->stats.on)
        v->stats.fifo += v2_tsc() - t0;
}
static void v2_fifo_execute_body(voodoo2_t *v) {
    int guard = 1 << 20; // a bounded parser, never a hung emulator
    while (v->reg[R_CMDFIFO_DEPTH] > 0 && guard-- > 0) {
        uint32_t rd = v->reg[R_CMDFIFO_RDPTR];
        uint32_t w0 = v2_fifo_read32(v, rd);
        uint32_t len = v2_packet_words(w0);
        if (len == 0 || len > v->reg[R_CMDFIFO_DEPTH])
            return; // unknown type or incomplete packet: wait
        uint32_t type = w0 & 7u;
        uint32_t p = rd + 4;
        LOG_OBJ(v->dev->object, 5, "fifo pkt @%06X type %u hdr %08X len %u", rd, type, w0, len);
        switch (type) {
        case 0: {
            uint32_t func = (w0 >> 3) & 7u;
            if (func == 3u) { // JMP LOCAL FRAME BUFFER
                v->reg[R_CMDFIFO_DEPTH] -= len;
                v->reg[R_CMDFIFO_RDPTR] = ((w0 >> 6) & 0x7FFFFFu) << 2;
                continue; // depth accounting done; do not fall through
            }
            // NOP (and the JSR/RET/AGP functions nothing on these
            // machines uses) just advance.
            break;
        }
        case 1: {
            uint32_t n = w0 >> 16;
            bool inc = (w0 >> 15) & 1u;
            uint32_t base = (w0 >> 3) & 0xFFFu;
            uint32_t chip = (base >> 8) & 0xFu, regn = base & 0xFFu;
            for (uint32_t i = 0; i < n; i++, p += 4)
                v2_fifo_reg_write(v, (int)((regn + (inc ? i : 0u)) & 0xFFu), chip, v2_fifo_read32(v, p));
            break;
        }
        case 2: {
            uint32_t mask = w0 >> 3;
            for (int n = 0; n < 29; n++) {
                if (mask & (1u << n)) {
                    v2_fifo_reg_write(v, R_BLT_FIRST + n, 1u, v2_fifo_read32(v, p));
                    p += 4;
                }
            }
            break;
        }
        case 3: {
            // On-chip-setup vertices: write sSetupMode from the header
            // (parameter mask into [11:0], the mode bits into [19:16] —
            // the header's own layout, mapped onto §5.69's fields), then
            // feed vertices through the same begin/draw sequencing the
            // registers use.
            uint32_t smode = ((w0 >> 10) & 0xFFFu) | (((w0 >> 22) & 0xFu) << 16);
            v2_fifo_reg_write(v, R_SETUPMODE, 1u, smode);
            uint32_t nvert = (w0 >> 6) & 0xFu;
            uint32_t cmd = (w0 >> 3) & 7u;
            uint32_t mask = (w0 >> 10) & 0xFFu;
            bool packed = (w0 >> 28) & 1u;
            for (uint32_t i = 0; i < nvert; i++) {
                v2_fifo_reg_write(v, 0x99, 1u, v2_fifo_read32(v, p)); // sVx
                p += 4;
                v2_fifo_reg_write(v, 0x9A, 1u, v2_fifo_read32(v, p)); // sVy
                p += 4;
                if (mask & 0x01u) {
                    if (packed) {
                        v2_fifo_reg_write(v, 0x9B, 1u, v2_fifo_read32(v, p));
                        p += 4;
                    } else {
                        for (int c = 0; c < 3; c++, p += 4)
                            v2_fifo_reg_write(v, 0x9C + c, 1u, v2_fifo_read32(v, p));
                    }
                }
                if ((mask & 0x02u) && !packed) {
                    v2_fifo_reg_write(v, 0x9F, 1u, v2_fifo_read32(v, p));
                    p += 4;
                }
                if (mask & 0x04u) {
                    v2_fifo_reg_write(v, 0xA0, 1u, v2_fifo_read32(v, p));
                    p += 4;
                }
                if (mask & 0x08u) {
                    v2_fifo_reg_write(v, 0xA1, 1u, v2_fifo_read32(v, p));
                    p += 4;
                }
                if (mask & 0x10u) {
                    v2_fifo_reg_write(v, 0xA2, 1u, v2_fifo_read32(v, p));
                    p += 4;
                }
                if (mask & 0x20u) {
                    v2_fifo_reg_write(v, 0xA3, 1u, v2_fifo_read32(v, p));
                    p += 4;
                    v2_fifo_reg_write(v, 0xA4, 1u, v2_fifo_read32(v, p));
                    p += 4;
                }
                if (mask & 0x40u) {
                    v2_fifo_reg_write(v, 0xA5, 1u, v2_fifo_read32(v, p));
                    p += 4;
                }
                if (mask & 0x80u) {
                    v2_fifo_reg_write(v, 0xA6, 1u, v2_fifo_read32(v, p));
                    p += 4;
                    v2_fifo_reg_write(v, 0xA7, 1u, v2_fifo_read32(v, p));
                    p += 4;
                }
                // The implied command sequencing (V2 p.126): independent
                // triangles B D D | B D D..., a new strip B D D D...,
                // a continued strip D D D...
                bool begin;
                if (cmd == 0u)
                    begin = (i % 3u) == 0u;
                else if (cmd == 1u)
                    begin = i == 0u;
                else
                    begin = false;
                v2_fifo_reg_write(v, begin ? R_SBEGINTRICMD : R_SDRAWTRICMD, 1u, 1u);
            }
            break;
        }
        case 4: {
            uint32_t mask = (w0 >> 15) & 0x3FFFu;
            uint32_t base = (w0 >> 3) & 0xFFFu;
            uint32_t chip = (base >> 8) & 0xFu, regn = base & 0xFFu;
            for (int n = 0; n < 14; n++) {
                if (mask & (1u << n)) {
                    v2_fifo_reg_write(v, (int)((regn + n) & 0xFFu), chip, v2_fifo_read32(v, p));
                    p += 4;
                }
            }
            break;
        }
        case 5: {
            uint32_t nwords = (w0 >> 3) & 0x7FFFFu;
            uint32_t space = w0 >> 30;
            // Byte-lane disables of the first and the last data word
            // (1 = the byte is not written) [V2 §11.3.8 p.127].
            uint8_t dis_first = (uint8_t)((w0 >> 26) & 0xFu), dis_last = (uint8_t)((w0 >> 22) & 0xFu);
            // The base word carries a BYTE offset within the target
            // space, not a word address [Glide-src fxglide.h
            // FIFO_LINEAR_WRITE_BEGIN: hdr2 = __addr &
            // SSTCP_PKT5_BASEADDR, where __addr is tex_address -
            // tex_ptr in bytes].  Texture rows arrive one packet per
            // row at T<<9 strides; a scaled base smears every row.
            uint32_t base = v2_fifo_read32(v, p) & 0x1FFFFFFu;
            p += 4;
            if (space == 3u) {
                // Texture rows: gather the payload and hand the executor
                // whole runs (one command per V2_TEX_WRITE_MAX_WORDS).
                uint32_t words[V2_TEX_WRITE_MAX_WORDS];
                uint32_t off = base & (V2_OFF_TEX - 1u);
                uint32_t n = 0;
                for (uint32_t i = 0; i < nwords; i++, p += 4) {
                    words[n++] = v2_fifo_read32(v, p);
                    if (n == V2_TEX_WRITE_MAX_WORDS || i + 1u == nwords) {
                        bool first = i + 1u == n, last = i + 1u == nwords;
                        v2_tex_write_words(v, off, words, n, first ? dis_first : 0u, last ? dis_last : 0u);
                        off = (off + 4u * n) & (V2_OFF_TEX - 1u);
                        n = 0;
                    }
                }
            } else {
                v->lfb_span.on = space == 2u; // gather the run's pixels into spans
                for (uint32_t i = 0; i < nwords; i++, p += 4) {
                    uint32_t d = v2_fifo_read32(v, p);
                    if (space != 2u)
                        continue;
                    uint32_t at = V2_OFF_LFB + ((base + 4u * i) & (V2_OFF_TEX - V2_OFF_LFB - 1u));
                    uint32_t dis = (i == 0 ? dis_first : 0u) | (i + 1u == nwords ? dis_last : 0u);
                    if (!dis) {
                        v2_bar_write32(v, at, VOODOO2_LE32(d));
                        continue;
                    }
                    // A partial word: each 16-bit half whose lanes are
                    // both enabled is one halfword write, a lone enabled
                    // byte a byte write.
                    for (uint32_t h = 0; h < 2u; h++) {
                        uint32_t hd = (dis >> (2u * h)) & 3u;
                        uint16_t half = (uint16_t)(d >> (16u * h));
                        if (hd == 0u)
                            v2_bar_write16(v, at + 2u * h, VOODOO2_LE16(half));
                        else if (hd == 2u)
                            v2_bar_write8(v, at + 2u * h, (uint8_t)half);
                        else if (hd == 1u)
                            v2_bar_write8(v, at + 2u * h + 1u, (uint8_t)(half >> 8));
                    }
                }
                v2_lfb_span_flush(v);
                v->lfb_span.on = false;
            }
            break;
        }
        default:
            break;
        }
        v->reg[R_CMDFIFO_DEPTH] -= len;
        v->reg[R_CMDFIFO_RDPTR] = rd + len * 4u;
        // Never run past the fifo's end page: software always JMPs back
        // before that, so hitting it means a broken stream — park.
        if (v->reg[R_CMDFIFO_RDPTR] >= v2_fifo_end_bytes(v))
            v->reg[R_CMDFIFO_RDPTR] = v2_fifo_base_bytes(v);
    }
}

// One write into the CMDFIFO port: store into the offscreen buffer,
// account it (hole counting per the driver's-eye description on V2
// p.123, or wait for the software bump when fbiInit7[10] disables it),
// and run the parser.
void v2_cmdfifo_write(voodoo2_t *v, uint32_t off, uint32_t le_value) {
    if (off & (1u << 18))
        le_value = __builtin_bswap32(le_value); // per-access byte swizzle
    if (v->fifo_overlaps_buffers)
        v2_raster_sync(v->raster); // the ring shares pages with a buffer
    uint32_t fb_addr = (v2_fifo_base_bytes(v) + (off & 0x3FFFCu)) & (V2_FB_SIZE - 1u);
    v->fb_ram[fb_addr] = (uint8_t)le_value;
    v->fb_ram[(fb_addr + 1) & (V2_FB_SIZE - 1u)] = (uint8_t)(le_value >> 8);
    v->fb_ram[(fb_addr + 2) & (V2_FB_SIZE - 1u)] = (uint8_t)(le_value >> 16);
    v->fb_ram[(fb_addr + 3) & (V2_FB_SIZE - 1u)] = (uint8_t)(le_value >> 24);
    if (v->reg[R_FBIINIT7] & (1u << 10))
        return; // software-managed: depth moves on cmdFifoBump only
    uint32_t amin = v->reg[R_CMDFIFO_AMIN], amax = v->reg[R_CMDFIFO_AMAX];
    bool hole_open = v->reg[R_CMDFIFO_HOLES] != 0;
    if (!hole_open && (fb_addr == amax + 4u || fb_addr == v2_fifo_base_bytes(v))) {
        // In-order (or the explicit wrap back to the base after the
        // guest's JMP packet): the common path.
        v->reg[R_CMDFIFO_AMAX] = v->reg[R_CMDFIFO_AMIN] = fb_addr;
        v->reg[R_CMDFIFO_DEPTH] += 1u;
    } else if (fb_addr == amax + 4u) {
        // In order behind an open hole: aMin stops, aMax keeps
        // incrementing [V2 §11.3.1.2 p.123]; the words count in when the
        // hole closes.
        v->reg[R_CMDFIFO_AMAX] = fb_addr;
    } else if (fb_addr > amax + 4u) {
        // A hole opened: count the skipped words, hold aMin back.
        v->reg[R_CMDFIFO_HOLES] += (fb_addr - amax - 4u) >> 2;
        v->reg[R_CMDFIFO_AMAX] = fb_addr;
    } else {
        // A hole filled.
        if (v->reg[R_CMDFIFO_HOLES] > 0)
            v->reg[R_CMDFIFO_HOLES] -= 1u;
        if (v->reg[R_CMDFIFO_HOLES] == 0 && amax > amin) {
            v->reg[R_CMDFIFO_DEPTH] += (amax - amin) >> 2;
            v->reg[R_CMDFIFO_AMIN] = amax;
        }
    }
    v2_fifo_execute(v);
}

// ============================================================
