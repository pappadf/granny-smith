// SPDX-License-Identifier: MIT
// Copyright (c) pappadf
// DAFB register-level tests.
//
// Drives dafb.c through its memory interface exactly as the bus would.
// The Swatch/DP8531 values are the boot ROM's observed 640×480 mode set
// (captured from the Quadra 700 boot ROM), so the geometry
// derivations are pinned to real programming, not invented numbers.

#include "crt_response.h"
#include "dafb.h"
#include "test_assert.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// A DAFB with `monitor` (an indexed sense code) strapped to its port.
static dafb_t *make_dafb_monitor(uint8_t monitor) {
    dafb_t *d = dafb_init(0x200000u, monitor);
    ASSERT_TRUE(d != NULL);
    return d;
}

static dafb_t *make_dafb(void) {
    return make_dafb_monitor(6); // 13" RGB, the board default
}

static void w32(dafb_t *d, uint32_t off, uint32_t val) {
    const memory_interface_t *m = dafb_reg_interface(d);
    m->write_uint32((void *)d, off, val);
}

static uint32_t r32(dafb_t *d, uint32_t off) {
    const memory_interface_t *m = dafb_reg_interface(d);
    return m->read_uint32((void *)d, off);
}

// Program the ROM's observed 640×480 mode: DP8531 nibbles (25.175 MHz),
// Swatch geometry, base $1000, stride $100 (1024 bytes).
static void program_640x480(dafb_t *d) {
    static const uint8_t clk[16] = {0xF, 0x1, 0x1, 0x0, 0x9, 0x3, 0x0, 0x0, 0x0, 0x2, 0x5, 0x6, 0x4, 0x1, 0x0, 0x0};
    for (int i = 0; i < 16; i++)
        w32(d, 0x300u + (uint32_t)i * 0x10u, clk[i]);
    w32(d, 0x000, 0x008); // base hi → $1000
    w32(d, 0x004, 0x000);
    w32(d, 0x008, 0x100); // stride 256 words = 1024 bytes
    w32(d, 0x00C, 0x61E); // timing control
    w32(d, 0x140, 0x088); // HAL
    w32(d, 0x144, 0x308); // HFP → width 640
    w32(d, 0x148, 0x31E); // HPIX → h_total 800
    w32(d, 0x15C, 0x044); // VAL
    w32(d, 0x160, 0x404); // VFP → height 480
    w32(d, 0x164, 0x408); // VFPEQ → v_total 516
    w32(d, 0x168, 0x02A); // the line's fetch start
    w32(d, 0x100, 0xFF2); // Swatch enable (mode-set commit point)
}

TEST(geometry_from_rom_mode_set) {
    dafb_t *d = make_dafb();
    program_640x480(d);
    w32(d, 0x220, 0x80); // PCBR0: 1bpp, divide 1 (the ROM's gray screen)
    display_t *disp = dafb_display(d);
    ASSERT_EQ_INT(640, (int)disp->width);
    ASSERT_EQ_INT(480, (int)disp->height);
    ASSERT_EQ_INT(1024, (int)disp->stride);
    ASSERT_EQ_INT(PIXEL_1BPP_MSB, (int)disp->format);
    ASSERT_TRUE(disp->bits == dafb_vram(d) + 0x1000);
    dafb_delete(d);
}

TEST(depth_matrix_pcbr0) {
    dafb_t *d = make_dafb();
    program_640x480(d);
    // 640 pixels at 32 bpp need 2560 bytes, more than the 1024-byte stride:
    // that mode is refused (blank), and display_set_scanout narrows the
    // advertised width to the 256 pixels a row holds.
    static const struct {
        uint8_t pcbr0;
        pixel_format_t fmt;
        int width;
    } rows[] = {
        {0x00, PIXEL_1BPP_MSB,   640},
        {0x08, PIXEL_2BPP_MSB,   640},
        {0x10, PIXEL_4BPP_MSB,   640},
        {0x18, PIXEL_8BPP,       640},
        {0x1C, PIXEL_32BPP_XRGB, 256},
    };
    for (unsigned i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
        w32(d, 0x220, rows[i].pcbr0);
        ASSERT_EQ_INT((int)rows[i].fmt, (int)dafb_display(d)->format);
        ASSERT_EQ_INT(rows[i].width, (int)dafb_display(d)->width);
    }
    // Undefined depth pattern: mode unchanged, no crash (logged)
    w32(d, 0x220, 0x04);
    ASSERT_EQ_INT((int)PIXEL_32BPP_XRGB, (int)dafb_display(d)->format);
    // PCBR0's VidClk field (bits 6:5) picks the RAMDAC's PixClk/1,/2,/4 tap,
    // which is what SWATCH is clocked from — so each SWATCH horizontal count
    // carries that many DOTS and the field MULTIPLIES the derived width
    // (dividing would make every monitor whose CRTC runs below the dot clock
    // come out 1/2 or 1/4 size).  See dafb.c's pixel_multiplier() for the
    // measured table.
    // (A 1280-pixel 8 bpp row needs a 1280-byte stride, or the mode is
    // refused and the width narrowed to what a row holds.)
    w32(d, 0x008, 0x140); // stride 320 words = 1280 bytes
    w32(d, 0x220, 0x18 | 0x20);
    ASSERT_EQ_INT(1280, (int)dafb_display(d)->width);
    dafb_delete(d);
}

// One mode of the ROM's own tables: the registers the geometry comes from.
typedef struct {
    uint32_t base_hi, stride, timing_ctl, hal, hfp, hpix, val, vfp, vfpeq, fetch, pcbr0;
    int width, height, row_bytes; // the picture the ROM's GDevice describes
    uint32_t screen_base; // its ScrnBase, from the start of VRAM
} rom_mode_t;

static void check_rom_modes(uint8_t monitor, const rom_mode_t *m, unsigned n) {
    dafb_t *d = make_dafb_monitor(monitor);
    for (unsigned i = 0; i < n; i++, m++) {
        program_640x480(d); // the ROM's gray screen comes first
        w32(d, 0x000, m->base_hi);
        w32(d, 0x008, m->stride);
        w32(d, 0x00C, m->timing_ctl);
        w32(d, 0x140, m->hal);
        w32(d, 0x144, m->hfp);
        w32(d, 0x148, m->hpix);
        w32(d, 0x15C, m->val);
        w32(d, 0x160, m->vfp);
        w32(d, 0x164, m->vfpeq);
        w32(d, 0x168, m->fetch);
        w32(d, 0x220, m->pcbr0);
        const display_t *disp = dafb_display(d);
        ASSERT_EQ_INT(m->width, (int)disp->width);
        ASSERT_EQ_INT(m->height, (int)disp->height);
        ASSERT_EQ_INT(m->row_bytes, (int)disp->stride);
        ASSERT_TRUE(disp->bits == dafb_vram(d) + m->screen_base);
    }
    dafb_delete(d);
}

// The 12" RGB at 1 bpp starts its line fetch at tick $0A, one half-line behind
// the row address, and is programmed one line and half a row early to suit;
// the deeper modes are not.  All show the same 512x384 at $1000.
TEST(rom_modes_12in) {
    static const rom_mode_t modes[] = {
        {0x7, 0x100, 0x61E, 0x68, 0x268, 0x27E, 0x28, 0x32A, 0x32B, 0x0A, 0x80, 512, 384, 1024, 0x1000},
        {0x8, 0x100, 0x60E, 0x68, 0x268, 0x27E, 0x2A, 0x32A, 0x32B, 0x3A, 0x88, 512, 384, 1024, 0x1000},
        {0x8, 0x100, 0x602, 0x68, 0x268, 0x27E, 0x2A, 0x32A, 0x32B, 0x5E, 0x98, 512, 384, 1024, 0x1000},
        {0x8, 0x200, 0x6FF, 0x69, 0x269, 0x27E, 0x2A, 0x32A, 0x32B, 0x69, 0x9C, 512, 384, 2048, 0x1000},
    };
    check_rom_modes(2, modes, 4);
}

// The 16": the indexed depths count ticks of two dots, and 32 bpp whole dots, although
// the RAMDAC divides its clock by two in all of them.
TEST(rom_modes_16in) {
    static const rom_mode_t modes[] = {
        {0x7, 0x0D0, 0x60E, 0x08B, 0x22B, 0x23E, 0x52, 0x532, 0x533, 0x05D, 0xA0, 832, 624, 832,  0xE00},
        {0x7, 0x0D0, 0x600, 0x08B, 0x22B, 0x23E, 0x52, 0x532, 0x533, 0x087, 0xB8, 832, 624, 832,  0xE00},
        {0x7, 0x340, 0x000, 0x119, 0x459, 0x47E, 0x52, 0x532, 0x533, 0x118, 0x3C, 832, 624, 3328, 0xE00},
    };
    check_rom_modes(DAFB_SENSE_INDEXED_GF, modes, 3);
}

TEST(clut_component_phase) {
    dafb_t *d = make_dafb();
    display_t *disp = dafb_display(d);
    w32(d, 0x200, 5); // index 5
    w32(d, 0x210, 0x11);
    w32(d, 0x210, 0x22);
    w32(d, 0x210, 0x33); // commit entry 5, auto-increment
    w32(d, 0x210, 0x44);
    w32(d, 0x210, 0x55);
    w32(d, 0x210, 0x66); // commit entry 6
    ASSERT_EQ_INT(0x11, disp->clut[5].r);
    ASSERT_EQ_INT(0x22, disp->clut[5].g);
    ASSERT_EQ_INT(0x33, disp->clut[5].b);
    ASSERT_EQ_INT(0x44, disp->clut[6].r);
    ASSERT_EQ_INT(0x66, disp->clut[6].b);
    // A partial triplet is real state: an address write resets the phase
    // without committing.
    w32(d, 0x200, 9);
    w32(d, 0x210, 0x77); // R only
    w32(d, 0x200, 9); // phase reset
    w32(d, 0x210, 0xAA);
    w32(d, 0x210, 0xBB);
    w32(d, 0x210, 0xCC);
    ASSERT_EQ_INT(0xAA, disp->clut[9].r);
    dafb_delete(d);
}

// A run-read walks consecutive entries: after the third (blue) data read the
// index advances, as a run-write's does, so a guest reading N entries back in
// one run gets N entries, not the first one N times.
TEST(clut_run_read_advances) {
    dafb_t *d = make_dafb();
    w32(d, 0x200, 5);
    static const uint8_t rgb[6] = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66};
    for (int i = 0; i < 6; i++)
        w32(d, 0x210, rgb[i]); // entries 5 and 6
    w32(d, 0x200, 5); // re-address for the read
    for (int i = 0; i < 6; i++) {
        int got = (int)(r32(d, 0x210) & 0xFF); // read once: the read steps the port
        ASSERT_EQ_INT(rgb[i], got);
    }
    ASSERT_EQ_INT(7, (int)(r32(d, 0x200) & 0xFF)); // index left one past the run
    dafb_delete(d);
}

TEST(sense_protocol_13in) {
    dafb_t *d = make_dafb_monitor(6); // 13" RGB: line 0 grounded by the monitor
    // Reset state: drives tristate; read returns the inverted passive code.
    ASSERT_EQ_INT(0x1, (int)(r32(d, 0x01C) & 7)); // ~6 & 7
    // The extended cross-drive tuple (DepVideoEqu.a masks): each probe
    // drives one line low (bit clear) and reads the others.
    w32(d, 0x01C, 0x3); // drive line 2
    ASSERT_EQ_INT(0x5, (int)(r32(d, 0x01C) & 7)); // ~0b010
    w32(d, 0x01C, 0x5); // drive line 1
    ASSERT_EQ_INT(0x3, (int)(r32(d, 0x01C) & 7)); // ~0b100
    w32(d, 0x01C, 0x6); // drive line 0
    ASSERT_EQ_INT(0x1, (int)(r32(d, 0x01C) & 7)); // ~0b110
    w32(d, 0x01C, 0x7); // release all
    ASSERT_EQ_INT(0x1, (int)(r32(d, 0x01C) & 7)); // passive code again
    dafb_delete(d);
}

// The extended (tie-matrix) probe, replayed exactly as PrimaryInit.a's
// DoDAFBExtendedSense does it: drive one line, read the other two, three
// times, assembling "bc/ac/ab".  GoldFish (the Apple 16", raw $2D) is the
// one extended monitor this ROM family has timings for, and it is what the
// Quadra's 832x624 coverage rides on.
TEST(sense_protocol_extended_16in) {
    dafb_t *d = make_dafb_monitor(DAFB_SENSE_INDEXED_GF);
    // Passive probe must read as no-connect ($7) — that is what makes the
    // ROM run the extended algorithm at all.  Register is inverted.
    ASSERT_EQ_INT(0x0, (int)(r32(d, 0x01C) & 7)); // ~7 & 7

    // $2D = 0b101101.  Reassemble it the way the ROM does and check the
    // answer end-to-end rather than asserting three magic register reads.
    w32(d, 0x01C, 0x3); // drive A -> released lines carry ext[5:4]
    unsigned a = (~r32(d, 0x01C)) & 0x3u; // ROM: ANDI #dafbAMask
    w32(d, 0x01C, 0x5); // drive B -> ext[3:2], A read in bit 2
    unsigned b = (~r32(d, 0x01C)) & 0x5u; // ROM: ANDI #dafbBMask
    b = (b & 0x1u) | ((b & 0x4u) ? 0x2u : 0u); // ROM: move bit A into bit B
    w32(d, 0x01C, 0x6); // drive C -> ext[1:0], in bits 2:1
    unsigned c = ((~r32(d, 0x01C)) & 0x6u) >> 1; // ROM: ANDI #dafbCMask, LSR #1
    ASSERT_EQ_INT(0x2D, (int)((a << 4) | (b << 2) | c));

    dafb_delete(d);

    // A passive monitor must not answer the tie matrix at all.
    d = make_dafb_monitor(6);
    w32(d, 0x01C, 0x3);
    ASSERT_EQ_INT(0x5, (int)(r32(d, 0x01C) & 7));
    dafb_delete(d);
}

// Load CLUT entry `i` through the palette port.
static void load_clut(dafb_t *d, uint8_t i, uint8_t r, uint8_t g, uint8_t b) {
    w32(d, 0x200, i);
    w32(d, 0x210, r);
    w32(d, 0x210, g);
    w32(d, 0x210, b);
}

// What the monitor shows for CLUT entry `i`: the bus's colour through its response.
static rgba8_t shown(dafb_t *d, uint8_t i) {
    const display_t *disp = dafb_display(d);
    rgba8_t c = disp->clut[i];
    if (disp->crt_response) {
        c.r = disp->crt_response[0][c.r];
        c.g = disp->crt_response[1][c.g];
        c.b = disp->crt_response[2][c.b];
    }
    return c;
}

// The Quadra 700/900 ROM's driver loads "Page-White Gamma" for the 16" and 21"
// RGB; the bytes below are what it writes for white and two grays.  The monitor
// shows them neutral, at the levels "Mac Std Gamma" gives the other monitors.
TEST(page_white_monitors_show_neutral) {
    static const uint8_t monitors[] = {0, DAFB_SENSE_INDEXED_GF};
    static const struct {
        uint8_t bus[3], std;
    } rows[] = {
        {{255, 247, 214}, 255},
        {{148, 146, 126}, 151},
        {{97, 98, 84},    98 },
        {{0, 0, 0},       0  },
    };
    for (size_t m = 0; m < sizeof monitors; m++) {
        dafb_t *d = make_dafb_monitor(monitors[m]);
        dafb_set_page_white(d, true);
        program_640x480(d);
        w32(d, 0x220, 0x18); // 8 bpp
        for (uint8_t i = 0; i < sizeof rows / sizeof rows[0]; i++) {
            load_clut(d, i, rows[i].bus[0], rows[i].bus[1], rows[i].bus[2]);
            ASSERT_EQ_INT(rows[i].bus[2], dafb_display(d)->clut[i].b); // captures keep the bus's bytes
            rgba8_t c = shown(d, i);
            ASSERT_TRUE(abs(c.r - rows[i].std) <= 2);
            ASSERT_TRUE(abs(c.g - rows[i].std) <= 2);
            ASSERT_TRUE(abs(c.b - rows[i].std) <= 2);
        }
        ASSERT_EQ_INT(255, shown(d, 0).b); // white is exact
        // A gamma without the correction shows: the response is the monitor's, not the CLUT's inverse
        load_clut(d, 9, 200, 200, 200);
        ASSERT_TRUE(shown(d, 9).b > shown(d, 9).r + 10);
        // 32 bpp goes past the CLUT, so there is no correction to invert; back at 8 bpp there is
        dafb_display(d)->response_dirty = false;
        w32(d, 0x220, 0x1C);
        ASSERT_TRUE(dafb_display(d)->crt_response == NULL);
        ASSERT_TRUE(dafb_display(d)->response_dirty);
        w32(d, 0x220, 0x18);
        ASSERT_TRUE(dafb_display(d)->crt_response == crt_response_page_white);
        dafb_delete(d);
    }
}

// Every other monitor, and a board whose ROM loads "Mac Std Gamma" for these
// two (the Quadra 950, the MEMC boards), has the identity response.
TEST(other_monitors_have_no_response) {
    static const uint8_t others[] = {1, 2, 3, 5, 6, DAFB_SENSE_INDEXED_19};
    for (size_t m = 0; m < sizeof others; m++) {
        dafb_t *d = make_dafb_monitor(others[m]);
        dafb_set_page_white(d, true);
        ASSERT_TRUE(dafb_display(d)->crt_response == NULL);
        dafb_delete(d);
    }
    dafb_t *d = make_dafb_monitor(0);
    dafb_set_page_white(d, false);
    ASSERT_TRUE(dafb_display(d)->crt_response == NULL);
    dafb_delete(d);
}

// A monochrome monitor (15" portrait, 21" two-page) shows the blue output as
// gray; the driver leaves red and green at 0.  Readback is the DAC's own bytes.
TEST(mono_monitors_show_blue_as_gray) {
    static const uint8_t monos[] = {1, 3};
    for (size_t m = 0; m < sizeof monos; m++) {
        dafb_t *d = make_dafb_monitor(monos[m]);
        dafb_set_mono(d, true); // the board's strap for a monochrome monitor
        program_640x480(d);
        w32(d, 0x220, 0x18); // 8 bpp
        load_clut(d, 7, 0, 0, 163);
        rgba8_t c = shown(d, 7);
        ASSERT_EQ_INT(163, c.r);
        ASSERT_EQ_INT(163, c.g);
        ASSERT_EQ_INT(163, c.b);
        w32(d, 0x200, 7);
        ASSERT_EQ_INT(0, (int)(r32(d, 0x210) & 0xFF));
        dafb_delete(d);
    }
    dafb_t *d = make_dafb(); // a colour monitor shows all three
    load_clut(d, 7, 0, 0, 163);
    ASSERT_EQ_INT(0, shown(d, 7).r);
    dafb_delete(d);
}

// The interrupt status is read-only: only the frame event sets its bits and
// the clear registers clear them, so a guest write cannot forge or drop a
// pending interrupt.  (No frame runs here: the suite's scheduler is a stub.)
TEST(swatch_interrupt_status_is_read_only) {
    dafb_t *d = make_dafb();
    w32(d, 0x108, 0x5);
    ASSERT_EQ_INT(0x0, (int)r32(d, 0x108));
    w32(d, 0x10C, 0); // clear cursor
    w32(d, 0x114, 0); // clear VBL
    ASSERT_EQ_INT(0x0, (int)r32(d, 0x108));
    dafb_delete(d);
}

int main(void) {
    RUN(geometry_from_rom_mode_set);
    RUN(depth_matrix_pcbr0);
    RUN(rom_modes_12in);
    RUN(rom_modes_16in);
    RUN(clut_component_phase);
    RUN(clut_run_read_advances);
    RUN(sense_protocol_13in);
    RUN(sense_protocol_extended_16in);
    RUN(page_white_monitors_show_neutral);
    RUN(other_monitors_have_no_response);
    RUN(mono_monitors_show_blue_as_gray);
    RUN(swatch_interrupt_status_is_read_only);
    printf("[dafb] all tests passed\n");
    return 0;
}
