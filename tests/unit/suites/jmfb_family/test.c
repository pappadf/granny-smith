// SPDX-License-Identifier: MIT
// Copyright (c) pappadf
// jmfb_family.c: the JMFB chip as the bus sees it.

#include "../../../../src/core/peripherals/nubus/cards/jmfb_family.c"

#include "test_assert.h"

#include <stdio.h>
#include <string.h>

void nubus_deassert_irq(nubus_card_t *card) {
    (void)card;
}
// The raster (nubus.c): this rig runs no frames, so never in a blank.
bool nubus_card_beam(nubus_card_t *card, uint32_t vactive, uint32_t vtotal, uint32_t *line) {
    (void)card, (void)vactive, (void)vtotal, (void)line;
    return false;
}

static jmfb_regs_t s_r;
static jmfb_bind_t s_b;
static display_t s_d;
static rgba8_t s_clut[256];
static uint8_t s_store[0x200000];

// Block offsets within the register window
#define JMFB_BLK  0x000u
#define CLUT_BLK  0x200u
#define CLUT_ADDR (CLUT_BLK + JMFB_REG_CLUT_ADDR)
#define CLUT_DATA (CLUT_BLK + JMFB_REG_CLUT_DATA)

static void setup(void) {
    memset(&s_r, 0, sizeof s_r);
    memset(&s_d, 0, sizeof s_d);
    memset(s_clut, 0, sizeof s_clut);
    s_b = (jmfb_bind_t){.display = &s_d, .store = s_store, .store_size = sizeof s_store, .clut = s_clut, .tag = "t"};
    ramdac_seq_init(&s_r.clut_seq, 0);
}

static void wr(uint32_t rel, uint32_t val, unsigned width) {
    jmfb_bus_write(&s_r, &s_b, rel, val, width);
}

// The ROM builds the CSR up by read-modify-write; every bit it writes stays,
// and the sense field reads the monitor, not what was written.
TEST(csr_keeps_software_bits) {
    setup();
    s_r.sense_code = 6;
    uint32_t v = jmfb_bus_read(&s_r, &s_b, JMFB_BLK, 4, false);
    ASSERT_EQ_INT(0x00000C00, (int)v);
    wr(JMFB_BLK, (v & 0xF1FFu) | JMFB_CSR_PIXSEL1, 4);
    v = jmfb_bus_read(&s_r, &s_b, JMFB_BLK, 4, false);
    wr(JMFB_BLK, v | JMFB_CSR_VRSTB, 4);
    v = jmfb_bus_read(&s_r, &s_b, JMFB_BLK, 4, false);
    wr(JMFB_BLK, v | JMFB_CSR_REFEN, 4);
    v = jmfb_bus_read(&s_r, &s_b, JMFB_BLK, 4, false);
    ASSERT_EQ_INT(0xA008 | 0x0C00, (int)v);
    // A write cannot change the sense field.
    wr(JMFB_BLK + 2, 0x0E00, 2);
    ASSERT_EQ_INT(0x0C00, (int)jmfb_bus_read(&s_r, &s_b, JMFB_BLK + 2, 2, false));
}

// VRSTB is an active-low level: a write with it set is not a reset, and the
// 1 -> 0 edge resets the palette phase.
TEST(vrstb_is_a_level) {
    setup();
    wr(JMFB_BLK + 2, JMFB_CSR_VRSTB, 2);
    wr(CLUT_ADDR + 2, 5, 2);
    wr(CLUT_DATA, 0x00000011, 4); // R of entry 5
    wr(JMFB_BLK + 2, JMFB_CSR_VRSTB | JMFB_CSR_REFEN, 2); // still running
    ASSERT_EQ_INT(1, s_r.clut_seq.phase);
    wr(JMFB_BLK + 2, 0, 2); // into reset
    ASSERT_EQ_INT(0, s_r.clut_seq.phase);
}

// The Apple driver's per-component protocol: $00BBGGRR, then shifted twice.
TEST(clut_per_component_longs) {
    setup();
    wr(CLUT_ADDR, 7, 4);
    wr(CLUT_DATA, 0x00d6f7ffu, 4);
    wr(CLUT_DATA, 0x0000d6f7u, 4);
    wr(CLUT_DATA, 0x000000d6u, 4);
    ASSERT_EQ_INT(0xff, s_clut[7].r);
    ASSERT_EQ_INT(0xf7, s_clut[7].g);
    ASSERT_EQ_INT(0xd6, s_clut[7].b);
}

// The packed protocol: two cleared longs, then $00BBGGRR; an entry whose
// values could be either (pure red) follows the protocol in use.
TEST(clut_packed_longs) {
    setup();
    wr(CLUT_ADDR, 0, 4);
    wr(CLUT_DATA, 0, 4);
    wr(CLUT_DATA, 0, 4);
    wr(CLUT_DATA, 0x00ffffffu, 4);
    wr(CLUT_DATA, 0, 4);
    wr(CLUT_DATA, 0, 4);
    wr(CLUT_DATA, 0x000000aau, 4);
    ASSERT_EQ_INT(0xff, s_clut[0].b);
    ASSERT_EQ_INT(0xaa, s_clut[1].r);
    ASSERT_EQ_INT(0, s_clut[1].g);
    ASSERT_EQ_INT(0, s_clut[1].b);
}

// Linux's mdc_setpalette: the index as a byte at the address port's high
// lane, each component as a byte at the data port's low lane.
TEST(clut_byte_writes) {
    setup();
    wr(CLUT_ADDR, 5, 1);
    wr(CLUT_DATA + 3, 0x00, 1);
    wr(CLUT_DATA + 3, 0x00, 1);
    wr(CLUT_DATA + 3, 0xAA, 1);
    ASSERT_EQ_INT(0, s_clut[5].r);
    ASSERT_EQ_INT(0, s_clut[5].g);
    ASSERT_EQ_INT(0xAA, s_clut[5].b);
    wr(CLUT_DATA + 3, 0xAA, 1);
    wr(CLUT_DATA + 3, 0x00, 1);
    wr(CLUT_DATA + 3, 0x00, 1);
    ASSERT_EQ_INT(0xAA, s_clut[6].r);
    ASSERT_EQ_INT(0, s_clut[6].b);
}

// The Endeavor block goes to the bind's hooks, and to nothing without them.
static uint16_t s_end_last;
static uint16_t end_read(void *ctx, uint32_t off) {
    (void)ctx;
    return (uint16_t)(0x1200 | off);
}
static void end_write(void *ctx, uint32_t off, uint16_t val) {
    (void)ctx, (void)off;
    s_end_last = val;
}
TEST(endeavor_hooks) {
    setup();
    ASSERT_EQ_INT(0, (int)jmfb_bus_read(&s_r, &s_b, 0x306, 2, false));
    s_b.endeavor_read16 = end_read;
    s_b.endeavor_write16 = end_write;
    ASSERT_EQ_INT(0x1206, (int)jmfb_bus_read(&s_r, &s_b, 0x306, 2, false));
    wr(0x304, 0x0000BEEF, 4);
    ASSERT_EQ_INT(0xBEEF, s_end_last);
}

int main(void) {
    RUN(csr_keeps_software_bits);
    RUN(vrstb_is_a_level);
    RUN(clut_per_component_longs);
    RUN(clut_packed_longs);
    RUN(clut_byte_writes);
    RUN(endeavor_hooks);
    fprintf(stderr, "jmfb_family: all tests passed\n");
    return 0;
}
