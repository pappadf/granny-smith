// SPDX-License-Identifier: MIT
// Copyright (c) pappadf
// DP83932 SONIC chip-model tests.
//
// Each case mirrors one of Apple's ROM self-tests
// (OS/StartMgr/UnivTestEnv/SONIC_BitMarch.c / _CAMDMA.c / _Interrupt.c /
// _Loopback.c): the register bit-march quirks, the Load-CAM descriptor DMA
// + CAM port readback, ISR/IMR interrupt gating, and a full MAC loopback
// through the RRA/RDA/TDA linked-list buffer management — all against a
// mock flat guest memory installed through sonic_set_memory_hooks.

#include "checkpoint.h"
#include "sonic.h"
#include "test_assert.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

// === Register indices (mirror sonic.c / SonicEqu.a) ===
enum {
    S_CR = 0x00,
    S_DCR = 0x01,
    S_RCR = 0x02,
    S_TCR = 0x03,
    S_IMR = 0x04,
    S_ISR = 0x05,
    S_UTDA = 0x06,
    S_CTDA = 0x07,
    S_TPS = 0x08,
    S_TFC = 0x09,
    S_TSA0 = 0x0A,
    S_TSA1 = 0x0B,
    S_TFS = 0x0C,
    S_URDA = 0x0D,
    S_CRDA = 0x0E,
    S_CRBA0 = 0x0F,
    S_CRBA1 = 0x10,
    S_RBWC0 = 0x11,
    S_RBWC1 = 0x12,
    S_EOBC = 0x13,
    S_URRA = 0x14,
    S_RSA = 0x15,
    S_REA = 0x16,
    S_RRP = 0x17,
    S_RWP = 0x18,
    S_CEP = 0x21,
    S_CAP2 = 0x22,
    S_CAP1 = 0x23,
    S_CAP0 = 0x24,
    S_CE = 0x25,
    S_CDP = 0x26,
    S_CDC = 0x27,
    S_SR = 0x28,
    S_WT0 = 0x29,
    S_WT1 = 0x2A,
    S_DCR2 = 0x3F,
};

// ISR bits
#define I_LCD   0x1000
#define I_PINT  0x0800
#define I_PKTRX 0x0400
#define I_TXDN  0x0200
#define I_RDE   0x0040

// === Mock guest memory: 256 KB flat buffer based at MOCK_BASE ===

#define MOCK_BASE 0x00040000u
#define MOCK_SIZE 0x40000u
static uint8_t mem[MOCK_SIZE];

static uint32_t mock_read(void *ctx, uint32_t phys, unsigned width) {
    (void)ctx;
    uint32_t off = phys - MOCK_BASE;
    ASSERT_TRUE(off + width <= MOCK_SIZE);
    uint32_t v = 0;
    for (unsigned i = 0; i < width; i++)
        v = (v << 8) | mem[off + i];
    return v;
}

static void mock_write(void *ctx, uint32_t phys, uint32_t value, unsigned width) {
    (void)ctx;
    uint32_t off = phys - MOCK_BASE;
    ASSERT_TRUE(off + width <= MOCK_SIZE);
    for (unsigned i = 0; i < width; i++)
        mem[off + i] = (uint8_t)(value >> (8 * (width - 1 - i)));
}

// 32-bit-mode descriptor field helpers (16-bit value in the low half of a
// big-endian longword slot).
static void poke_field(uint32_t phys, uint16_t v) {
    mock_write(NULL, phys, v, 4);
}
static uint16_t peek_field(uint32_t phys) {
    return (uint16_t)mock_read(NULL, phys, 4);
}

// === IRQ line probe ===
static int irq_edges;
static bool irq_level;
static void irq_cb(void *ctx, bool active) {
    (void)ctx;
    irq_level = active;
    irq_edges++;
}

static sonic_t *fresh(void) {
    static sonic_t *s;
    if (s)
        sonic_delete(s);
    s = sonic_init();
    ASSERT_TRUE(s != NULL);
    static const dma_mem_port_t port = {.read = mock_read, .write = mock_write};
    sonic_set_memory_port(s, &port);
    line_connect(sonic_irq(s), irq_cb, NULL, NULL);
    memset(mem, 0, sizeof(mem));
    irq_edges = 0;
    irq_level = false;
    return s;
}

// ============================================================
// BitMarch: register semantics (SONIC_BitMarch.c)
// ============================================================

TEST(test_bitmarch_register_semantics) {
    sonic_t *s = fresh();

    // Software reset latches and reads back exactly $0094.
    sonic_reg_write(s, S_CR, 0x0094);
    ASSERT_EQ_INT(sonic_reg_read(s, S_CR), 0x0094);

    // 32-bit bus mode, rev>3 extended config (Spike values).
    sonic_reg_write(s, S_DCR2, 0x0000);
    sonic_reg_write(s, S_DCR, 0x832C);

    // IMR: write 0 reads 0.
    sonic_reg_write(s, S_IMR, 0x0000);
    ASSERT_EQ_INT(sonic_reg_read(s, S_IMR), 0);

    // ISR: write-1-to-clear the full $7FFF -> reads 0.
    sonic_reg_write(s, S_ISR, 0x7FFF);
    ASSERT_EQ_INT(sonic_reg_read(s, S_ISR), 0);

    // Plain no-rules registers: full 16-bit r/w walk.
    static const int plain[] = {S_UTDA,  S_CTDA,  S_TFC,   S_TSA0,  S_TSA1, S_URDA, S_CRDA,
                                S_CRBA0, S_CRBA1, S_RBWC0, S_RBWC1, S_URRA, S_WT0,  S_WT1};
    for (unsigned r = 0; r < sizeof(plain) / sizeof(plain[0]); r++) {
        for (uint32_t bit = 1; bit <= 0x8000u; bit <<= 1) {
            sonic_reg_write(s, plain[r], (uint16_t)bit);
            ASSERT_EQ_INT(sonic_reg_read(s, plain[r]), (int)bit);
        }
    }

    // TPS reads back inverted.
    sonic_reg_write(s, S_TPS, 0x1234);
    ASSERT_EQ_INT(sonic_reg_read(s, S_TPS), 0xEDCB);

    // TFS stores >>2 in 32-bit mode, >>1 in 16-bit mode.
    sonic_reg_write(s, S_TFS, 0x0040);
    ASSERT_EQ_INT(sonic_reg_read(s, S_TFS), 0x0010);
    sonic_reg_write(s, S_DCR, 0x830C); // 16-bit mode
    sonic_reg_write(s, S_TFS, 0x0040);
    ASSERT_EQ_INT(sonic_reg_read(s, S_TFS), 0x0020);
    sonic_reg_write(s, S_DCR, 0x832C);

    // Word-pointer registers force bit 0 to zero.
    static const int b0[] = {S_EOBC, S_RSA, S_REA, S_RRP, S_RWP};
    for (unsigned r = 0; r < sizeof(b0) / sizeof(b0[0]); r++) {
        sonic_reg_write(s, b0[r], 0xFFFF);
        ASSERT_EQ_INT(sonic_reg_read(s, b0[r]), 0xFFFE);
    }

    // CAM entry pointer keeps 4 bits, descriptor count 5 bits.
    sonic_reg_write(s, S_CEP, 0xFFFF);
    ASSERT_EQ_INT(sonic_reg_read(s, S_CEP), 0x000F);
    sonic_reg_write(s, S_CDC, 0xFFFF);
    ASSERT_EQ_INT(sonic_reg_read(s, S_CDC), 0x001F);

    // RCR/TCR: only the control halves are writable.
    sonic_reg_write(s, S_RCR, 0xFFFF);
    ASSERT_EQ_INT(sonic_reg_read(s, S_RCR) & 0xFE00, 0xFE00);
    sonic_reg_write(s, S_RCR, 0x0000);
    ASSERT_EQ_INT(sonic_reg_read(s, S_RCR) & 0xFE00, 0);
}

// ============================================================
// CAM DMA: Load CAM + port readback (SONIC_CAMDMA.c)
// ============================================================

TEST(test_camdma_load_and_readback) {
    sonic_t *s = fresh();

    sonic_reg_write(s, S_CR, 0x0094); // reset
    sonic_reg_write(s, S_IMR, 0x0000);
    sonic_reg_write(s, S_ISR, 0x7FFF);
    sonic_reg_write(s, S_DCR2, 0x0000);
    sonic_reg_write(s, S_DCR, 0x832C); // 32-bit mode

    // CAM descriptor area: two entries {index, ap0, ap1, ap2} + enable.
    uint32_t cda = MOCK_BASE + 0x1000;
    poke_field(cda + 0x00, 0); // entry 0
    poke_field(cda + 0x04, 0x0040);
    poke_field(cda + 0x08, 0x0090);
    poke_field(cda + 0x0C, 0xE080);
    poke_field(cda + 0x10, 1); // entry 1
    poke_field(cda + 0x14, 0xFFFF);
    poke_field(cda + 0x18, 0xFFFF);
    poke_field(cda + 0x1C, 0xFFFF);
    poke_field(cda + 0x20, 0x0003); // CAM enable mask

    sonic_reg_write(s, S_CDC, 2);
    sonic_reg_write(s, S_URRA, (uint16_t)((cda >> 16) & 0xFFFF));
    sonic_reg_write(s, S_CDP, (uint16_t)(cda & 0xFFFF));

    // Clear reset, then invoke Load CAM (the CAMDMA test's exact dance).
    uint16_t cr = sonic_reg_read(s, S_CR);
    sonic_reg_write(s, S_CR, cr & 0xFF7F);
    cr = sonic_reg_read(s, S_CR);
    sonic_reg_write(s, S_CR, cr | 0x0200);

    // LCD posted; CDC consumed; CDP past the enable field.
    ASSERT_TRUE(sonic_reg_read(s, S_ISR) & I_LCD);
    ASSERT_EQ_INT(sonic_reg_read(s, S_CDC), 0);
    ASSERT_EQ_INT(sonic_reg_read(s, S_CDP), (int)((cda & 0xFFFF) + 0x24));
    ASSERT_EQ_INT(sonic_reg_read(s, S_CE), 0x0003);

    // Back into reset for the port readback.
    sonic_reg_write(s, S_CR, 0x0094);
    sonic_reg_write(s, S_CEP, 0);
    ASSERT_EQ_INT(sonic_reg_read(s, S_CAP0), 0x0040);
    ASSERT_EQ_INT(sonic_reg_read(s, S_CAP1), 0x0090);
    ASSERT_EQ_INT(sonic_reg_read(s, S_CAP2), 0xE080);
    sonic_reg_write(s, S_CEP, 1);
    ASSERT_EQ_INT(sonic_reg_read(s, S_CAP0), 0xFFFF);
}

// ============================================================
// Interrupt gating (SONIC_Interrupt.c / _Loopback.c interrupt mode)
// ============================================================

TEST(test_interrupt_mask_gating) {
    sonic_t *s = fresh();

    sonic_reg_write(s, S_CR, 0x0094);
    sonic_reg_write(s, S_ISR, 0x7FFF);
    sonic_reg_write(s, S_IMR, 0x0000);
    ASSERT_TRUE(!irq_level);

    // PINTR 0->1 in the TCR raises PINT (the Apple interrupt self-test's
    // generator) — masked, so the line stays low.
    sonic_reg_write(s, S_TCR, 0x0000);
    sonic_reg_write(s, S_TCR, 0x8000);
    ASSERT_TRUE(sonic_reg_read(s, S_ISR) & I_PINT);
    ASSERT_TRUE(!irq_level);

    // Unmask -> line rises; ack -> line falls.
    sonic_reg_write(s, S_IMR, 0x7FFF);
    ASSERT_TRUE(irq_level);
    sonic_reg_write(s, S_ISR, I_PINT);
    ASSERT_TRUE(!irq_level);
    ASSERT_TRUE(irq_edges >= 2);
}

// ============================================================
// MAC loopback (SONIC_Loopback.c): TDA -> frame -> RRA/RBA/RDA
// ============================================================

// Memory layout for the loopback scene (all inside the mock buffer).
#define LB_RDA1 (MOCK_BASE + 0x2000)
#define LB_RDA2 (MOCK_BASE + 0x2100)
#define LB_RRA  (MOCK_BASE + 0x2200)
#define LB_TDA  (MOCK_BASE + 0x2400)
#define LB_TBA  (MOCK_BASE + 0x3000)
#define LB_RBA1 (MOCK_BASE + 0x8000)
#define LB_RBA2 (MOCK_BASE + 0x9000)

static void lb_setup(sonic_t *s) {
    sonic_reg_write(s, S_CR, 0x0094);
    sonic_reg_write(s, S_DCR2, 0x0000);
    sonic_reg_write(s, S_DCR, 0x832C); // 32-bit, Spike config
    sonic_reg_write(s, S_IMR, 0x0000);
    sonic_reg_write(s, S_ISR, 0x7FFF);
    sonic_reg_write(s, S_EOBC, 0x02F8); // 760 words, the Apple value

    // RDA chain: RDA1 -> RDA2 (EOL).
    poke_field(LB_RDA1 + 0x14, (uint16_t)(LB_RDA2 & 0xFFFE)); // link, EOL=0
    poke_field(LB_RDA1 + 0x18, 0xFFFF); // in_use: available
    poke_field(LB_RDA2 + 0x14, (uint16_t)((LB_RDA1 & 0xFFFF) | 1)); // link, EOL=1
    poke_field(LB_RDA2 + 0x18, 0xFFFF);
    sonic_reg_write(s, S_URDA, (uint16_t)(LB_RDA1 >> 16));
    sonic_reg_write(s, S_CRDA, (uint16_t)(LB_RDA1 & 0xFFFF));

    // RRA with two resources of 800 words each.
    poke_field(LB_RRA + 0x00, (uint16_t)(LB_RBA1 & 0xFFFF));
    poke_field(LB_RRA + 0x04, (uint16_t)(LB_RBA1 >> 16));
    poke_field(LB_RRA + 0x08, 800);
    poke_field(LB_RRA + 0x0C, 0);
    poke_field(LB_RRA + 0x10, (uint16_t)(LB_RBA2 & 0xFFFF));
    poke_field(LB_RRA + 0x14, (uint16_t)(LB_RBA2 >> 16));
    poke_field(LB_RRA + 0x18, 800);
    poke_field(LB_RRA + 0x1C, 0);
    sonic_reg_write(s, S_URRA, (uint16_t)(LB_RRA >> 16));
    sonic_reg_write(s, S_RSA, (uint16_t)(LB_RRA & 0xFFFF));
    sonic_reg_write(s, S_RRP, (uint16_t)(LB_RRA & 0xFFFF));
    sonic_reg_write(s, S_REA, (uint16_t)((LB_RRA + 0x20) & 0xFFFF));
    sonic_reg_write(s, S_RWP, (uint16_t)((LB_RRA + 0x20) & 0xFFFF));

    // Prime the first resource (the test's explicit RRRA).
    uint16_t cr = sonic_reg_read(s, S_CR);
    sonic_reg_write(s, S_CR, cr & 0xFF7F); // leave reset
    cr = sonic_reg_read(s, S_CR);
    sonic_reg_write(s, S_CR, cr | 0x0100); // read RRA
    ASSERT_EQ_INT(sonic_reg_read(s, S_CRBA0), (int)(LB_RBA1 & 0xFFFF));
    ASSERT_EQ_INT(sonic_reg_read(s, S_CRBA1), (int)(LB_RBA1 >> 16));
    ASSERT_EQ_INT(sonic_reg_read(s, S_RBWC0), 800);
}

TEST(test_mac_loopback_single_fragment) {
    sonic_t *s = fresh();
    lb_setup(s);

    // One 1500-byte single-fragment packet, EOL TDA.
    for (int i = 0; i < 1500; i++)
        mem[(LB_TBA - MOCK_BASE) + i] = (uint8_t)(0xA5 ^ (i & 0x7F)); // nonzero pattern
    poke_field(LB_TDA + 0x00, 0); // status
    poke_field(LB_TDA + 0x04, 0x0000); // config
    poke_field(LB_TDA + 0x08, 1500); // pkt_size
    poke_field(LB_TDA + 0x0C, 1); // frag_count
    poke_field(LB_TDA + 0x10, (uint16_t)(LB_TBA & 0xFFFF));
    poke_field(LB_TDA + 0x14, (uint16_t)(LB_TBA >> 16));
    poke_field(LB_TDA + 0x18, 1500); // frag_size
    poke_field(LB_TDA + 0x1C, (uint16_t)((LB_TDA & 0xFFFF) | 1)); // link, EOL
    sonic_reg_write(s, S_UTDA, (uint16_t)(LB_TDA >> 16));
    sonic_reg_write(s, S_CTDA, (uint16_t)(LB_TDA & 0xFFFF));

    // MAC loopback + receiver on, then transmit (CR = $0008, $000A).
    sonic_reg_write(s, S_RCR, 0xFA00);
    sonic_reg_write(s, S_CR, 0x0008);
    sonic_reg_write(s, S_CR, 0x000A);

    // TX status: PTX, none of the error bits the test checks ($044E).
    uint16_t txs = peek_field(LB_TDA + 0x00);
    ASSERT_TRUE(txs & 0x0001);
    ASSERT_EQ_INT(txs & 0x044E, 0);

    // RX descriptor 1: LBK+PRX status, byte count = 1500+4 FCS, released.
    uint16_t rxs = peek_field(LB_RDA1 + 0x00);
    ASSERT_TRUE(rxs & 0x0002); // LBK
    ASSERT_TRUE(rxs & 0x0001); // PRX
    ASSERT_EQ_INT(rxs & 0x000C, 0); // no CRC/FAE errors
    ASSERT_EQ_INT(peek_field(LB_RDA1 + 0x04), 1504);
    ASSERT_EQ_INT(peek_field(LB_RDA1 + 0x08), (int)(LB_RBA1 & 0xFFFF));
    ASSERT_EQ_INT(peek_field(LB_RDA1 + 0x0C), (int)(LB_RBA1 >> 16));
    ASSERT_EQ_INT(peek_field(LB_RDA1 + 0x18), 0); // in_use released

    // Payload byte-exact in the RBA.
    for (int i = 0; i < 1500; i++)
        ASSERT_EQ_INT(mem[(LB_RBA1 - MOCK_BASE) + i], (uint8_t)(0xA5 ^ (i & 0x7F)));

    // CRDA advanced to RDA2; TXDN + PKTRX posted (the $1E00 check).
    ASSERT_EQ_INT(sonic_reg_read(s, S_CRDA), (int)(LB_RDA2 & 0xFFFE));
    ASSERT_TRUE(sonic_reg_read(s, S_ISR) & I_TXDN);
    ASSERT_TRUE(sonic_reg_read(s, S_ISR) & I_PKTRX);
    ASSERT_TRUE(sonic_reg_read(s, S_ISR) & 0x1E00);

    // The 1500+4-byte packet ate the 800-word RBA below EOBC: the next
    // resource was fetched automatically.
    ASSERT_EQ_INT(sonic_reg_read(s, S_CRBA0), (int)(LB_RBA2 & 0xFFFF));
}

TEST(test_mac_loopback_two_fragments_and_rde) {
    sonic_t *s = fresh();
    lb_setup(s);

    // A 1500-byte packet split 750+750 across two fragments (the Apple
    // second packet), transmitted twice: the second delivery lands in
    // RDA2 whose link carries EOL -> RDE.
    for (int i = 0; i < 750; i++)
        mem[(LB_TBA - MOCK_BASE) + i] = 0x11;
    for (int i = 0; i < 750; i++)
        mem[(LB_TBA - MOCK_BASE) + 0x800 + i] = 0x22;
    poke_field(LB_TDA + 0x00, 0);
    poke_field(LB_TDA + 0x04, 0x0000);
    poke_field(LB_TDA + 0x08, 1500);
    poke_field(LB_TDA + 0x0C, 2); // two fragments
    poke_field(LB_TDA + 0x10, (uint16_t)(LB_TBA & 0xFFFF));
    poke_field(LB_TDA + 0x14, (uint16_t)(LB_TBA >> 16));
    poke_field(LB_TDA + 0x18, 750);
    poke_field(LB_TDA + 0x1C, (uint16_t)((LB_TBA + 0x800) & 0xFFFF));
    poke_field(LB_TDA + 0x20, (uint16_t)((LB_TBA + 0x800) >> 16));
    poke_field(LB_TDA + 0x24, 750);
    poke_field(LB_TDA + 0x28, (uint16_t)((LB_TDA & 0xFFFF) | 1)); // link, EOL
    sonic_reg_write(s, S_UTDA, (uint16_t)(LB_TDA >> 16));
    sonic_reg_write(s, S_CTDA, (uint16_t)(LB_TDA & 0xFFFF));

    sonic_reg_write(s, S_RCR, 0xFA00);
    sonic_reg_write(s, S_CR, 0x0008);
    sonic_reg_write(s, S_CR, 0x000A);

    // First delivery: both fragments contiguous in the RBA.
    for (int i = 0; i < 750; i++)
        ASSERT_EQ_INT(mem[(LB_RBA1 - MOCK_BASE) + i], 0x11);
    for (int i = 750; i < 1500; i++)
        ASSERT_EQ_INT(mem[(LB_RBA1 - MOCK_BASE) + i], 0x22);

    // Second transmit of the same list: fills RDA2, then hits its EOL.
    poke_field(LB_TDA + 0x00, 0);
    sonic_reg_write(s, S_CTDA, (uint16_t)(LB_TDA & 0xFFFF));
    sonic_reg_write(s, S_CR, 0x000A);
    ASSERT_TRUE(peek_field(LB_RDA2 + 0x00) & 0x0002);
    ASSERT_TRUE(sonic_reg_read(s, S_ISR) & I_RDE);
}

// A packet that does not fit in what is left of the RBA (datasheet 3.4.7):
// buffered only up to the RBA's end, no RDA set up, RBAE raised and the next
// resource fetched.  It used to be written whole, past the RBA the driver
// sized, into whatever guest memory followed.
TEST(test_loopback_packet_larger_than_the_rba_raises_rbae) {
    sonic_t *s = fresh();
    lb_setup(s);
    // Shrink the primed RBA to 100 words (200 bytes) and mark what follows.
    sonic_reg_write(s, S_RBWC0, 100);
    for (int i = 0; i < 64; i++)
        mem[(LB_RBA1 - MOCK_BASE) + 200 + i] = 0xEE;

    for (int i = 0; i < 1500; i++)
        mem[(LB_TBA - MOCK_BASE) + i] = 0x33;
    poke_field(LB_TDA + 0x00, 0);
    poke_field(LB_TDA + 0x04, 0x0000);
    poke_field(LB_TDA + 0x08, 1500);
    poke_field(LB_TDA + 0x0C, 1);
    poke_field(LB_TDA + 0x10, (uint16_t)(LB_TBA & 0xFFFF));
    poke_field(LB_TDA + 0x14, (uint16_t)(LB_TBA >> 16));
    poke_field(LB_TDA + 0x18, 1500);
    poke_field(LB_TDA + 0x1C, (uint16_t)((LB_TDA & 0xFFFF) | 1));
    sonic_reg_write(s, S_UTDA, (uint16_t)(LB_TDA >> 16));
    sonic_reg_write(s, S_CTDA, (uint16_t)(LB_TDA & 0xFFFF));
    sonic_reg_write(s, S_RCR, 0xFA00);
    sonic_reg_write(s, S_CR, 0x0008);
    sonic_reg_write(s, S_CR, 0x000A);

    ASSERT_EQ_INT(mem[(LB_RBA1 - MOCK_BASE) + 199], 0x33); // the part that fit
    for (int i = 0; i < 64; i++)
        ASSERT_EQ_INT(mem[(LB_RBA1 - MOCK_BASE) + 200 + i], 0xEE); // untouched
    ASSERT_TRUE(sonic_reg_read(s, S_ISR) & 0x0010); // RBAE
    ASSERT_TRUE(!(sonic_reg_read(s, S_ISR) & I_PKTRX));
    ASSERT_EQ_INT(peek_field(LB_RDA1 + 0x18), 0xFFFF); // no RDA consumed
    ASSERT_EQ_INT(sonic_reg_read(s, S_CRBA0), (int)(LB_RBA2 & 0xFFFF)); // next RBA
}

// One single-fragment TDA at `tda`: `len` bytes from `tba`, linked to `link`
static void put_tda(uint32_t tda, uint32_t tba, int len, uint16_t link) {
    poke_field(tda + 0x00, 0);
    poke_field(tda + 0x04, 0x0000);
    poke_field(tda + 0x08, (uint16_t)len);
    poke_field(tda + 0x0C, 1);
    poke_field(tda + 0x10, (uint16_t)(tba & 0xFFFF));
    poke_field(tda + 0x14, (uint16_t)(tba >> 16));
    poke_field(tda + 0x18, (uint16_t)len);
    poke_field(tda + 0x1C, link);
}

// Datasheet 3.5.4: a TXP re-issued after the list ended resumes from the
// last descriptor's link field -- the driver appended a descriptor and
// cleared EOL -- and does not send the last packet again.  The receiver
// sees exactly two frames, the second the new one.
TEST(test_reissued_txp_follows_the_link) {
    sonic_t *s = fresh();
    lb_setup(s);
    for (int i = 0; i < 100; i++) {
        mem[(LB_TBA - MOCK_BASE) + i] = 0x44;
        mem[(LB_TBA - MOCK_BASE) + 0x1000 + i] = 0x77;
    }
    uint32_t tda2 = LB_TDA + 0x100;
    put_tda(LB_TDA, LB_TBA, 100, (uint16_t)((LB_TDA & 0xFFFF) | 1));
    sonic_reg_write(s, S_UTDA, (uint16_t)(LB_TDA >> 16));
    sonic_reg_write(s, S_CTDA, (uint16_t)(LB_TDA & 0xFFFF));
    sonic_reg_write(s, S_RCR, 0xFA00);
    sonic_reg_write(s, S_CR, 0x0008);
    sonic_reg_write(s, S_CR, 0x000A);
    ASSERT_EQ_INT(mem[(LB_RBA1 - MOCK_BASE)], 0x44);
    ASSERT_EQ_INT(sonic_reg_read(s, S_CRDA), (int)(LB_RDA2 & 0xFFFE));

    // Append a second packet and clear EOL on the first's link; TXP again
    put_tda(tda2, LB_TBA + 0x1000, 100, (uint16_t)((tda2 & 0xFFFF) | 1));
    poke_field(LB_TDA + 0x1C, (uint16_t)(tda2 & 0xFFFE));
    sonic_reg_write(s, S_ISR, 0x7FFF);
    sonic_reg_write(s, S_CR, 0x000A);
    ASSERT_TRUE(peek_field(LB_RDA2 + 0x00) & 0x0001); // RDA2 received one frame
    uint16_t lo = peek_field(LB_RDA2 + 0x08), hi = peek_field(LB_RDA2 + 0x0C);
    uint32_t at = ((uint32_t)hi << 16) | lo;
    ASSERT_EQ_INT(mem[at - MOCK_BASE], 0x77); // the new packet, not the old again
    ASSERT_EQ_INT(sonic_reg_read(s, S_CTDA), (int)(tda2 & 0xFFFE));
}

// Datasheet 3.4.6.1: the SONIC never reads in_use -- a next descriptor with
// in_use 0 does not raise RDE -- and it keeps the descriptor whose link has
// EOL set (in_use not written), raising RDE from EOL alone.  The looped
// frame's FCS is the real CRC-32.
TEST(test_rx_descriptor_ownership_follows_eol) {
    sonic_t *s = fresh();
    lb_setup(s);
    poke_field(LB_RDA2 + 0x18, 0x0000); // the driver has not re-armed RDA2
    for (int i = 0; i < 100; i++)
        mem[(LB_TBA - MOCK_BASE) + i] = (uint8_t)i;
    put_tda(LB_TDA, LB_TBA, 100, (uint16_t)((LB_TDA & 0xFFFF) | 1));
    sonic_reg_write(s, S_UTDA, (uint16_t)(LB_TDA >> 16));
    sonic_reg_write(s, S_CTDA, (uint16_t)(LB_TDA & 0xFFFF));
    sonic_reg_write(s, S_RCR, 0xFA00);
    sonic_reg_write(s, S_CR, 0x0008);
    sonic_reg_write(s, S_CR, 0x000A);
    ASSERT_TRUE(!(sonic_reg_read(s, S_ISR) & I_RDE));
    ASSERT_EQ_INT(peek_field(LB_RDA1 + 0x18), 0); // released
    // The FCS after the data, least significant byte first
    uint32_t crc = 0xFFFFFFFFu;
    for (int i = 0; i < 100; i++) {
        crc ^= (uint8_t)i;
        for (int b = 0; b < 8; b++)
            crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    crc = ~crc;
    for (int i = 0; i < 4; i++)
        ASSERT_EQ_INT(mem[(LB_RBA1 - MOCK_BASE) + 100 + i], (uint8_t)(crc >> (8 * i)));

    // The next frame lands in RDA2, whose link is EOL: kept, RDE
    sonic_reg_write(s, S_CTDA, (uint16_t)(LB_TDA & 0xFFFF));
    sonic_reg_write(s, S_CR, 0x000A);
    ASSERT_TRUE(peek_field(LB_RDA2 + 0x00) & 0x0001);
    ASSERT_TRUE(sonic_reg_read(s, S_ISR) & I_RDE);
    ASSERT_EQ_INT(peek_field(LB_RDA2 + 0x18), 0x0000); // not written by the chip
    ASSERT_EQ_INT(sonic_reg_read(s, S_CRDA), (int)(LB_RDA2 & 0xFFFE)); // kept
}

// ============================================================
// Checkpoint and power-on defaults
// ============================================================

// A recording checkpoint stream.  This suite used to link the no-op stub; what
// goes INTO the stream is precisely what it tests, so it needs to see it.
static uint8_t cp_buf[8192];
static size_t cp_w, cp_r;

void system_write_checkpoint_data_loc(checkpoint_t *cp, const void *data, size_t size, const char *tag,
                                      const char *file, int line) {
    (void)tag;
    (void)cp, (void)file, (void)line;
    ASSERT_TRUE(cp_w + size <= sizeof cp_buf);
    memcpy(cp_buf + cp_w, data, size);
    cp_w += size;
}
void system_read_checkpoint_data_loc(checkpoint_t *cp, void *data, size_t size, const char *tag, const char *file,
                                     int line) {
    (void)tag;
    (void)cp, (void)file, (void)line;
    ASSERT_TRUE(cp_r + size <= cp_w);
    memcpy(data, cp_buf + cp_r, size);
    cp_r += size;
}

// sonic_checkpoint wrote sizeof(struct sonic) -- the whole struct, trailing
// pointers and all.  It was the LAST whole-struct checkpoint write in the
// tree.  Three host addresses rode in every save file: the IRQ callback, its
// context, and the dma_mem_port_t's function pointers.  A save file with a
// host address in it is a save file that cannot be moved between runs, let
// alone between builds.
//
// The test looks for the callback's own address in the bytes.  That is the
// defect stated directly, rather than through a proxy.
// The cable (ether_common.h): with no loopback programmed, a transmitted
// frame goes on the attached link; a frame off the cable passes the address
// filter -- the CAM, broadcast with RCR.BRD, everything when promiscuous --
// into the receive buffers with PRX and no LBK.
static uint8_t s_wire[2048];
static int s_wire_frames, s_wire_len;
static void on_wire(void *ctx, const uint8_t *frame, int len) {
    (void)ctx;
    memcpy(s_wire, frame, (size_t)len);
    s_wire_len = len;
    s_wire_frames++;
}

TEST(test_the_cable) {
    sonic_t *s = fresh();
    lb_setup(s);
    static const ether_link_t wire = {.tx = on_wire, .ctx = NULL};
    sonic_attach_wire(s, &wire);
    s_wire_frames = 0;
    // CAM entry 0 = 08:00:07:12:34:56, enabled (LCAM, as the CAM test)
    uint32_t cda = MOCK_BASE + 0x1000;
    poke_field(cda + 0x00, 0);
    poke_field(cda + 0x04, 0x0008);
    poke_field(cda + 0x08, 0x1207);
    poke_field(cda + 0x0C, 0x5634);
    poke_field(cda + 0x10, 0x0001);
    sonic_reg_write(s, S_CDC, 1);
    sonic_reg_write(s, S_URRA, (uint16_t)((cda >> 16) & 0xFFFF));
    sonic_reg_write(s, S_CDP, (uint16_t)(cda & 0xFFFF));
    sonic_reg_write(s, S_CR, 0x0200); // Load CAM

    // Transmit with the receiver off and no loopback: onto the cable
    for (int i = 0; i < 60; i++)
        mem[(LB_TBA - MOCK_BASE) + i] = (uint8_t)i;
    poke_field(LB_TDA + 0x00, 0);
    poke_field(LB_TDA + 0x04, 0x0000);
    poke_field(LB_TDA + 0x08, 60);
    poke_field(LB_TDA + 0x0C, 1);
    poke_field(LB_TDA + 0x10, (uint16_t)(LB_TBA & 0xFFFF));
    poke_field(LB_TDA + 0x14, (uint16_t)(LB_TBA >> 16));
    poke_field(LB_TDA + 0x18, 60);
    poke_field(LB_TDA + 0x1C, (uint16_t)((LB_TDA & 0xFFFF) | 1));
    sonic_reg_write(s, S_UTDA, (uint16_t)(LB_TDA >> 16));
    sonic_reg_write(s, S_CTDA, (uint16_t)(LB_TDA & 0xFFFF));
    sonic_reg_write(s, S_RCR, 0x2000); // BRD, no loopback
    sonic_reg_write(s, S_CR, 0x0002); // transmit
    ASSERT_EQ_INT(s_wire_frames, 1);
    ASSERT_EQ_INT(s_wire_len, 60);
    ASSERT_EQ_INT(s_wire[59], 59);

    // Receiver off: nothing is taken
    uint8_t f[64];
    memset(f, 0, sizeof f);
    memcpy(f, (const uint8_t[]){0x08, 0x00, 0x07, 0x12, 0x34, 0x56}, 6);
    ASSERT_TRUE(!sonic_wire_rx(s, f, 60));
    sonic_reg_write(s, S_CR, 0x0008); // receiver on
    // Another station's unicast is filtered; ours (the CAM) is received
    f[5] = 0x57;
    ASSERT_TRUE(!sonic_wire_rx(s, f, 60));
    f[5] = 0x56;
    f[20] = 0xAB;
    ASSERT_TRUE(sonic_wire_rx(s, f, 60));
    uint16_t rxs = peek_field(LB_RDA1 + 0x00);
    ASSERT_TRUE(rxs & 0x0001); // PRX
    ASSERT_EQ_INT(rxs & 0x0002, 0); // not a loopback packet
    ASSERT_EQ_INT(peek_field(LB_RDA1 + 0x04), 64); // with its FCS
    ASSERT_EQ_INT(mem[(LB_RBA1 - MOCK_BASE) + 20], 0xAB);
    ASSERT_TRUE(sonic_reg_read(s, S_ISR) & I_PKTRX);
    // A broadcast is taken with BRD (status BC), and refused without it
    memset(f, 0xFF, 6);
    ASSERT_TRUE(sonic_wire_rx(s, f, 60));
    ASSERT_TRUE(peek_field(LB_RDA2 + 0x00) & 0x0080); // BC
    sonic_reg_write(s, S_RCR, 0x0000);
    ASSERT_TRUE(!sonic_wire_rx(s, f, 60));
}

TEST(test_the_checkpoint_carries_no_host_pointers) {
    sonic_t *s = fresh(); // binds irq_cb and a dma_mem_port_t
    cp_w = cp_r = 0;

    sonic_reg_write(s, S_EOBC, 0x0BEE); // something identifiable in the prefix
    sonic_checkpoint(s, (checkpoint_t *)1);
    ASSERT_TRUE(cp_w > 0);

    const void *needles[] = {(const void *)(uintptr_t)&irq_cb, (const void *)(uintptr_t)&mock_read,
                             (const void *)(uintptr_t)&mock_write};
    for (size_t k = 0; k < sizeof needles / sizeof needles[0]; k++) {
        for (size_t i = 0; i + sizeof(void *) <= cp_w; i++) {
            void *p;
            memcpy(&p, cp_buf + i, sizeof p);
            if (p == needles[k]) {
                fprintf(stderr, "[FAIL] host pointer %p found at byte %zu of the %zu-byte stream\n", p, i, cp_w);
                exit(1);
            }
        }
    }
}

// ...and the prefix that IS written round-trips.
TEST(test_the_checkpoint_round_trips) {
    sonic_t *s = fresh();
    cp_w = cp_r = 0;

    sonic_reg_write(s, S_EOBC, 0x0BEE);
    sonic_checkpoint(s, (checkpoint_t *)1);

    cp_r = 0;
    sonic_t *b = sonic_init();
    sonic_load(b, (checkpoint_t *)1);
    ASSERT_TRUE(b != NULL);
    ASSERT_EQ_INT(0x0BEE, sonic_reg_read(b, S_EOBC));
    sonic_delete(b);
}

// EOBC comes up at $02F8 (DP83932 datasheet 4.3.9), not zero.  It is the
// word count below which the receiver stops treating the remaining RBA
// space as usable; at zero the test is `rbwc < 0`, never true, so a driver
// that relies on the power-on value would fill past the end of the RBA.
// This exercises the DEFAULT, which is the point -- a programmed value read
// back proves nothing about reset.
TEST(test_eobc_powers_up_at_the_datasheet_value) {
    sonic_t *s = fresh();
    ASSERT_EQ_INT(0x02F8, sonic_reg_read(s, S_EOBC));

    sonic_reg_write(s, S_EOBC, 0x0010);
    ASSERT_EQ_INT(0x0010, sonic_reg_read(s, S_EOBC));

    sonic_hard_reset(s);
    ASSERT_EQ_INT(0x02F8, sonic_reg_read(s, S_EOBC));
}

int main(void) {
    RUN(test_the_cable);
    RUN(test_the_checkpoint_carries_no_host_pointers);
    RUN(test_the_checkpoint_round_trips);
    RUN(test_eobc_powers_up_at_the_datasheet_value);
    RUN(test_bitmarch_register_semantics);
    RUN(test_camdma_load_and_readback);
    RUN(test_interrupt_mask_gating);
    RUN(test_mac_loopback_single_fragment);
    RUN(test_mac_loopback_two_fragments_and_rde);
    RUN(test_loopback_packet_larger_than_the_rba_raises_rbae);
    RUN(test_reissued_txp_follows_the_link);
    RUN(test_rx_descriptor_ownership_follows_eol);
    printf("All sonic tests passed\n");
    return 0;
}
