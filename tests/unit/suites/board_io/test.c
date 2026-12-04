// SPDX-License-Identifier: MIT
// Copyright (c) pappadf
//
// Unit test for the board_io I/O dispatch engine + the GLUE and MDU+RBV family
// tables: address-map tests and IRQ-routing tests per board.
//
// The dispatcher's decode and the IRQ→IPL routing are ordered tables walked by
// generic engines (board_io.c, machine_irq.c).  Because they are data, the address map
// and the interrupt priority are directly checkable without booting a machine:
// assert every $50Fxxxxx window decodes to the expected device with the
// expected offset transform / penalty, the gaps decode to nothing, the mirror
// aliases, and each IRQ source raises the right CPU IPL with correct priority.
// Deterministic, no emulator/ROM/MMU required.

#include "glue_io.h" // engine + GLUE table
#include "m68k_board.h" // machine_irq_route_t, resolver, M68K_BOARD_IRQ_*
#include "mdu_io.h" // MDU table
#include "test_assert.h"

#include "asc.h" // device typedefs for the linker stubs below
#include "builtin_rbv_video.h"
#include "floppy.h"
#include "rbv.h"
#include "scc.h"
#include "scsi.h"
#include "via.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define GLUE_MIRROR GLUE_IO_MIRROR
#define MDU_MIRROR  0x0003FFFFUL

// --- Stubs ----------------------------------------------------------------
// The bind() / byte-dispatch code in glue_io.c + mdu_io.c references
// these symbols, but this test only calls the pure decode / resolve functions,
// so trivial definitions satisfy the linker. (g_sprint_io.cpi_x256 == 0 makes
// memory_io_penalty a no-op anyway.)
sprint_io_t g_sprint_io;

void memory_signal_bus_error(uint32_t addr, bool write) {
    (void)addr;
    (void)write;
}

// The VIA's register port: recorded, for the register-row tests below.
static int g_port_calls;
static unsigned g_port_reg;
static bool g_port_peek;
static uint8_t g_port_value;
static int g_port_dack;
static uint8_t stub_port_read(void *chip, unsigned reg, bool peek) {
    (void)chip;
    g_port_calls++;
    g_port_reg = reg;
    g_port_peek = peek;
    return (uint8_t)(0xA0 | reg);
}
static void stub_port_write(void *chip, unsigned reg, uint8_t value) {
    (void)chip;
    g_port_calls++;
    g_port_reg = reg;
    g_port_value = value;
}
const reg_port8_t via_reg_port = {.read = stub_port_read, .write = stub_port_write};
const reg_port8_t scc_reg_port = {.read = stub_port_read, .write = stub_port_write};
const reg_port8_t ncr5380_reg_port = {.read = stub_port_read, .write = stub_port_write};
const memory_interface_t *asc_get_memory_interface(asc_t *a) {
    (void)a;
    return NULL;
}
const memory_interface_t *floppy_get_memory_interface(floppy_t *f) {
    (void)f;
    return NULL;
}
const memory_interface_t *rbv_get_memory_interface(rbv_t *r) {
    (void)r;
    return NULL;
}
uint8_t builtin_rbv_video_vdac_read(nubus_card_t *c, uint32_t off) {
    (void)c;
    (void)off;
    return 0;
}
uint8_t builtin_rbv_video_vdac_peek(nubus_card_t *c, uint32_t off) {
    (void)c;
    (void)off;
    return 0;
}
void builtin_rbv_video_vdac_write(nubus_card_t *c, uint32_t off, uint8_t v) {
    (void)c;
    (void)off;
    (void)v;
}

// --- Address map ----------------------------------------------------------

// Assert that `offset` in `ranges` (under `mirror`) decodes to a window with
// the given device, name, penalty and offset transform.
static void expect_window(const board_io_range_t *ranges, uint32_t mirror, uint32_t offset, board_dev_t dev,
                          const char *name, uint16_t penalty, board_io_xform_t xform) {
    const board_io_range_t *r = board_io_decode(ranges, mirror, offset);
    ASSERT_TRUE(r != NULL);
    ASSERT_EQ_INT(r->device, dev);
    ASSERT_TRUE(strcmp(r->debug_name, name) == 0);
    ASSERT_EQ_INT(r->penalty, penalty);
    ASSERT_EQ_INT(r->xform, xform);
}

// The stride is only useful if it actually produces a register index.  Every
// one of the SWIM's sixteen registers must be reachable and distinct: baking
// the SE/30 decode into the chip instead is what collapsed all sixteen on to
// index 0 through the IIfx/Q900 IOP bypass.
TEST(test_swim_window_decodes_register_index) {
    const board_io_range_t *g = glue_io_ranges();
    int seen[16] = {0};
    for (unsigned reg = 0; reg < 16; reg++) {
        uint32_t offset = 0x16000u + (reg << 9);
        const board_io_range_t *r = board_io_decode(g, GLUE_MIRROR, offset);
        ASSERT_TRUE(r != NULL);
        ASSERT_EQ_INT(r->device, BOARD_DEV_FLOPPY);
        ASSERT_EQ_INT((int)(((offset - r->base) >> 9) & 0x0Fu), (int)reg);
        seen[reg]++;
    }
    for (int i = 0; i < 16; i++)
        ASSERT_EQ_INT(seen[i], 1);
}

TEST(test_glue_addr_map) {
    const board_io_range_t *g = glue_io_ranges();
    // VIA windows: A0-masked, E-clock penalty 16.
    expect_window(g, GLUE_MIRROR, 0x00000, BOARD_DEV_VIA1, "via1", 16, BOARD_IO_REG);
    expect_window(g, GLUE_MIRROR, 0x01FFF, BOARD_DEV_VIA1, "via1", 16, BOARD_IO_REG);
    expect_window(g, GLUE_MIRROR, 0x02000, BOARD_DEV_VIA2, "via2", 16, BOARD_IO_REG);
    expect_window(g, GLUE_MIRROR, 0x03FFF, BOARD_DEV_VIA2, "via2", 16, BOARD_IO_REG);
    // SCC + SCSI register window + ASC + SWIM: normal offset, penalty 2.
    expect_window(g, GLUE_MIRROR, 0x04000, BOARD_DEV_SCC, "scc", 2, BOARD_IO_REG);
    expect_window(g, GLUE_MIRROR, 0x10000, BOARD_DEV_SCSI, "scsi_reg", 2, BOARD_IO_REG);
    expect_window(g, GLUE_MIRROR, 0x14000, BOARD_DEV_ASC, "asc", 2, BOARD_IO_NORMAL);
    // The SWIM window carries its own stride: the chip's A0-A3 are wired to
    // A9-A12, so the table decodes the register index rather than handing the
    // chip a bus offset.
    expect_window(g, GLUE_MIRROR, 0x16000, BOARD_DEV_FLOPPY, "swim", 2, BOARD_IO_STRIDE_512);
    expect_window(g, GLUE_MIRROR, 0x17FFF, BOARD_DEV_FLOPPY, "swim", 2, BOARD_IO_STRIDE_512);
    // SCSI pseudo-DMA windows: /DACK cycles in both directions.
    expect_window(g, GLUE_MIRROR, 0x06000, BOARD_DEV_SCSI, "scsi_drq", 2, BOARD_IO_DACK);
    expect_window(g, GLUE_MIRROR, 0x12000, BOARD_DEV_SCSI, "scsi_blind", 2, BOARD_IO_DACK);
    const board_io_range_t *drq = board_io_decode(g, GLUE_MIRROR, 0x06000);
    ASSERT_EQ_INT(drq->dir, 0);

    // Gaps: [$08000,$10000) and past $18000 are unmapped.
    ASSERT_TRUE(board_io_decode(g, GLUE_MIRROR, 0x08000) == NULL);
    ASSERT_TRUE(board_io_decode(g, GLUE_MIRROR, 0x0FFFF) == NULL);
    ASSERT_TRUE(board_io_decode(g, GLUE_MIRROR, 0x18000) == NULL);
    ASSERT_TRUE(board_io_decode(g, GLUE_MIRROR, 0x1FFFF) == NULL);

    // The island repeats every 128 KB; decode masks, so a mirror up aliases.
    expect_window(g, GLUE_MIRROR, 0x00000 + 0x20000, BOARD_DEV_VIA1, "via1", 16, BOARD_IO_REG);
    expect_window(g, GLUE_MIRROR, 0x06000 + 0x20000, BOARD_DEV_SCSI, "scsi_drq", 2, BOARD_IO_DACK);
}

TEST(test_mdu_addr_map) {
    const board_io_range_t *m = mdu_io_ranges();
    // VIA1 (A0-masked, pen 16); NO VIA2 window (the RBV replaces it).
    expect_window(m, MDU_MIRROR, 0x00000, BOARD_DEV_VIA1, "via1", 16, BOARD_IO_REG);
    ASSERT_TRUE(board_io_decode(m, MDU_MIRROR, 0x02000) == NULL); // VIA2 hole
    ASSERT_TRUE(board_io_decode(m, MDU_MIRROR, 0x03FFF) == NULL);
    // SCC / SCSI {reg,drq,blind} / ASC / SWIM, same as GLUE.
    expect_window(m, MDU_MIRROR, 0x04000, BOARD_DEV_SCC, "scc", 2, BOARD_IO_REG);
    expect_window(m, MDU_MIRROR, 0x06000, BOARD_DEV_SCSI, "scsi_drq", 2, BOARD_IO_DACK);
    expect_window(m, MDU_MIRROR, 0x10000, BOARD_DEV_SCSI, "scsi_reg", 2, BOARD_IO_REG);
    expect_window(m, MDU_MIRROR, 0x12000, BOARD_DEV_SCSI, "scsi_blind", 2, BOARD_IO_DACK);
    expect_window(m, MDU_MIRROR, 0x14000, BOARD_DEV_ASC, "asc", 2, BOARD_IO_NORMAL);
    expect_window(m, MDU_MIRROR, 0x16000, BOARD_DEV_FLOPPY, "swim", 2, BOARD_IO_STRIDE_512);
    // The two MDU-only windows: VDAC ($24000) + RBV ($26000).
    expect_window(m, MDU_MIRROR, 0x24000, BOARD_DEV_VDAC, "vdac", 2, BOARD_IO_NORMAL);
    expect_window(m, MDU_MIRROR, 0x26000, BOARD_DEV_RBV, "rbv", 2, BOARD_IO_NORMAL);
    // Gaps unmapped; the 18-bit ($40000) mirror aliases.
    ASSERT_TRUE(board_io_decode(m, MDU_MIRROR, 0x08000) == NULL);
    ASSERT_TRUE(board_io_decode(m, MDU_MIRROR, 0x28000) == NULL);
    expect_window(m, MDU_MIRROR, 0x26000 + 0x40000, BOARD_DEV_RBV, "rbv", 2, BOARD_IO_NORMAL);
}

// --- Handler rows + decode-miss bookkeeping -------------------------------
// These two go through the real byte dispatcher rather than board_io_decode,
// because what they pin is what the ENGINE hands a handler row and what it
// records when nothing matches.

static uint32_t g_probe_win_off, g_probe_addr;
static int g_probe_reads, g_probe_writes;
static uint8_t g_probe_value;

static uint8_t probe_read(struct config *cfg, uint32_t win_off, uint32_t addr) {
    (void)cfg;
    g_probe_win_off = win_off;
    g_probe_addr = addr;
    g_probe_reads++;
    return 0x5A;
}
static void probe_write(struct config *cfg, uint32_t win_off, uint32_t addr, uint8_t value) {
    (void)cfg;
    g_probe_win_off = win_off;
    g_probe_addr = addr;
    g_probe_value = value;
    g_probe_writes++;
}

// A deliberately narrow island: $1FFFF, half the AV family's $3FFFF.  A
// handler that re-derives its own offset has to name SOME mask, and any
// board whose mask differs from the one it named is then decoded twice,
// differently.  That is exactly what psc.c and new_age.c were doing with a
// hardcoded `(addr & 0x3FFFFu) - <base>`.
#define PROBE_MIRROR 0x0001FFFFu
#define PROBE_BASE   0x00001000u
// A second, adjacent window, so a wide access can be made to straddle the
// boundary between two rows.
static uint8_t g_probe2_calls[8];
static uint32_t g_probe2_offs[8];
static int g_probe2_n;

static uint8_t probe2_read(struct config *cfg, uint32_t win_off, uint32_t addr) {
    (void)cfg;
    (void)addr;
    if (g_probe2_n < 8) {
        g_probe2_calls[g_probe2_n] = 2;
        g_probe2_offs[g_probe2_n++] = win_off;
    }
    return 0xA5;
}

static const board_io_range_t k_probe_ranges[] = {
    {.base = PROBE_BASE, .end = 0x00002000u, .read_fn = probe_read, .write_fn = probe_write, .debug_name = "probe"},
    {.base = 0x00002000u, .end = 0x00003000u, .read_fn = probe2_read, .debug_name = "probe2"},
    {0},
};

// Go through the real installer, so the tests run against the page index the
// dispatch path actually uses rather than a hand-built struct.
static void probe_io_init(board_io_t *io, const board_io_range_t *ranges, uint32_t mirror) {
    m68k_board_desc_t desc = {
        .chipset = "probe", .io_ranges = ranges, .io_mirror_mask = mirror, .io_unmapped_read = 0xFF};
    m68k_board_io_install(io, NULL, &desc);
}

// A stub 53C96 port: records the register each byte access reaches, and
// /DACK cycles as register 0x10.
static unsigned g_s96_reg;
static int g_s96_writes;
static uint8_t s96_read(void *chip, unsigned reg, bool peek) {
    (void)chip, (void)peek;
    g_s96_reg = reg;
    return (uint8_t)reg;
}
static void s96_write(void *chip, unsigned reg, uint8_t v) {
    (void)chip, (void)v;
    g_s96_reg = reg;
    g_s96_writes++;
}
static uint8_t s96_dack_read(void *chip, bool peek) {
    (void)chip, (void)peek;
    g_s96_reg = 0x10;
    return 0x10;
}
static void s96_dack_write(void *chip, uint8_t v) {
    (void)chip, (void)v;
    g_s96_reg = 0x10;
    g_s96_writes++;
}
static const reg_port8_t k_s96_port = {
    .read = s96_read, .write = s96_write, .dack_read = s96_dack_read, .dack_write = s96_dack_write};

// The MCU/AV 53C96 rows: registers on a 16-byte stride (and the +2 byte lane
// of the Q900's second chip), the pseudo-DMA port a /DACK row.
static const board_io_range_t k_s96_ranges[] = {
    {0x0F000, 0x0F100, BOARD_DEV_SCSI96, 2, BOARD_IO_REG, NULL, NULL, "scsi_53c96", .reg_shift = 4, .reg_mask = 15},
    {0x0F100, 0x0F102, BOARD_DEV_SCSI96, 2, BOARD_IO_DACK, NULL, NULL, "scsi_pdma"},
    {0x0F400, 0x0F500, BOARD_DEV_SCSI96_EXT, 2, BOARD_IO_REG, NULL, NULL, "scsi1_53c96", .reg_shift = 4,
     .reg_mask = 15},
    {0},
};

TEST(test_scsi96_rows_decode_register_stride_and_pdma_port) {
    board_io_t io;
    probe_io_init(&io, k_s96_ranges, 0x0003FFFFu);
    static int chip0, chip1; // distinct handles
    board_io_bind_port(&io, BOARD_DEV_SCSI96, &chip0, &k_s96_port);
    board_io_bind_port(&io, BOARD_DEV_SCSI96_EXT, &chip1, &k_s96_port);
    for (unsigned reg = 0; reg < 16; reg++) {
        ASSERT_EQ_INT(board_io_read_uint8(&io, 0x50F0F000u + (reg << 4)), (int)reg);
        ASSERT_EQ_INT(board_io_read_uint8(&io, 0x50F0F402u + (reg << 4)), (int)reg); // +2 lane
    }
    board_io_write_uint8(&io, 0x50F0F030u, 0x11);
    ASSERT_EQ_INT(g_s96_reg, 3u);
    ASSERT_EQ_INT(board_io_read_uint8(&io, 0x50F0F101u), 0x10);
    board_io_write_uint8(&io, 0x50F0F100u, 0x22);
    ASSERT_EQ_INT(g_s96_reg, 0x10u);
    ASSERT_EQ_INT(g_s96_writes, 2);
}

TEST(test_handler_row_gets_engine_decoded_sub_offset) {
    board_io_t io;
    probe_io_init(&io, k_probe_ranges, PROBE_MIRROR);

    // Inside the first copy of the island: re-derivation and the engine agree.
    ASSERT_EQ_INT(board_io_read_uint8(&io, 0x50F01004u), 0x5A);
    ASSERT_EQ_INT(g_probe_win_off, 0x004u);
    ASSERT_EQ_INT(g_probe_addr, 0x50F01004u); // raw address, for fault reporting

    // Now the same register through the $20000 mirror, which this board folds
    // away but a hardcoded $3FFFF mask would not: the engine still says $004,
    // where `(addr & 0x3FFFF) - $1000` would say $20004 and fall off the end
    // of every register switch.
    board_io_write_uint8(&io, 0x50F21004u, 0xC3);
    ASSERT_EQ_INT(g_probe_win_off, 0x004u);
    ASSERT_EQ_INT(g_probe_addr, 0x50F21004u);
    ASSERT_EQ_INT(g_probe_value, 0xC3);
    ASSERT_EQ_INT((0x50F21004u & 0x0003FFFFu) - PROBE_BASE, 0x20004u); // what the old code computed
    ASSERT_EQ_INT(g_probe_reads, 1);
    ASSERT_EQ_INT(g_probe_writes, 1);
}

// A 16/32-bit access now decodes once and hands the row to each byte -- the
// four table scans a longword used to do were the waste, not the four device
// calls.  The hoist must not become a promise that all four bytes live in one
// window: nothing forbids an access straddling a window edge, so the row is
// re-validated per byte and a straddle falls back to the full scan.
TEST(test_wide_access_straddling_a_window_edge_redecodes) {
    board_io_t io;
    probe_io_init(&io, k_probe_ranges, PROBE_MIRROR);
    g_probe_reads = g_probe2_n = 0;

    // $1FFE..$2001: two bytes in "probe", two in "probe2".
    uint32_t v = board_io_read_uint32(&io, 0x50F01FFEu);
    ASSERT_EQ_INT((int)v, (int)0x5A5AA5A5u); // probe returns $5A, probe2 $A5
    ASSERT_EQ_INT(g_probe_reads, 2);
    ASSERT_EQ_INT(g_probe2_n, 2);
    ASSERT_EQ_INT((int)g_probe2_offs[0], 0x000); // $2000 - $2000
    ASSERT_EQ_INT((int)g_probe2_offs[1], 0x001);

    // And wholly inside one window the four bytes still get four sub-offsets.
    g_probe_reads = 0;
    board_io_read_uint32(&io, 0x50F01100u);
    ASSERT_EQ_INT(g_probe_reads, 4);
    ASSERT_EQ_INT((int)g_probe_win_off, 0x103); // last byte of the four
}

// The five families on this engine used to return `unmapped_read` in silence.
// Each first touch of an unwired 4K now logs once; the bitmaps are the
// observable half of that (the log call itself is a no-op in this harness).
TEST(test_decode_miss_is_recorded_once_per_4k) {
    board_io_t io;
    probe_io_init(&io, k_probe_ranges, PROBE_MIRROR);

    ASSERT_EQ_INT(board_io_read_uint8(&io, 0x50F00000u), 0xFF); // unwired: below the window
    ASSERT_EQ_INT((uint32_t)io.miss_logged_read[0], 0x1u); // 4K #0
    ASSERT_EQ_INT((uint32_t)io.miss_logged_write[0], 0x0u); // reads and writes count apart

    board_io_read_uint8(&io, 0x50F00FFFu); // same 4K: no second bit
    ASSERT_EQ_INT((uint32_t)io.miss_logged_read[0], 0x1u);

    board_io_read_uint8(&io, 0x50F03000u); // 4K #3
    ASSERT_EQ_INT((uint32_t)io.miss_logged_read[0], 0x9u);

    board_io_write_uint8(&io, 0x50F03000u, 0x11); // same 4K, other direction
    ASSERT_EQ_INT((uint32_t)io.miss_logged_write[0], 0x8u);

    // A hit inside the handler window records nothing.
    board_io_read_uint8(&io, 0x50F01004u);
    ASSERT_EQ_INT((uint32_t)io.miss_logged_read[0], 0x9u);

    // Per instance, not per process: a second board starts clean.
    board_io_t io2;
    probe_io_init(&io2, k_probe_ranges, PROBE_MIRROR);
    board_io_read_uint8(&io2, 0x50F00000u);
    ASSERT_EQ_INT((uint32_t)io2.miss_logged_read[0], 0x1u);
}

// The index must not require any particular table order.  The IIfx nests a
// 32-byte bus-error window inside the 16 KB oss_ext window and declares the
// narrow one FIRST, so the linear walk's first-match semantics carve it out
// -- a correct table that the first cut at the index rejected outright.
#define NEST_WIDE_BASE 0x00004000u
#define NEST_WIDE_END  0x00008000u
#define NEST_HOLE_BASE 0x00006000u
#define NEST_HOLE_END  0x00006020u
static const board_io_range_t k_nested[] = {
    // the narrow carve-out, declared first, exactly as iifx.c orders it
    {.base = NEST_HOLE_BASE, .end = NEST_HOLE_END, .penalty = 2, .read_fn = probe2_read, .debug_name = "hole"},
    {.base = NEST_WIDE_BASE,
     .end = NEST_WIDE_END,
     .penalty = 2,
     .read_fn = probe_read,
     .write_fn = probe_write,
     .debug_name = "wide"},
    {0},
};

// The index must be invisible: for every board, at every offset of its
// island, the indexed decode the dispatch path takes has to name exactly the
// row the plain linear walk names.
static void sweep_index_against_linear(const board_io_range_t *ranges, uint32_t mirror) {
    board_io_t io;
    probe_io_init(&io, ranges, mirror);
    ASSERT_TRUE(io.indexed); // every shipped table must be indexable
    for (uint32_t off = 0; off <= mirror; off++) {
        const board_io_range_t *want = board_io_decode(ranges, mirror, off);
        const board_io_range_t *got = board_io_decode_indexed(&io, off);
        if (want != got) {
            fprintf(stderr, "[FAIL] offset $%05X: linear=%s indexed=%s\n", off, want ? want->debug_name : "(none)",
                    got ? got->debug_name : "(none)");
            exit(1);
        }
    }
}

TEST(test_page_index_agrees_with_linear_decode_everywhere) {
    sweep_index_against_linear(glue_io_ranges(), GLUE_MIRROR);
    sweep_index_against_linear(mdu_io_ranges(), MDU_MIRROR);
    sweep_index_against_linear(k_probe_ranges, PROBE_MIRROR);
    sweep_index_against_linear(k_nested, PROBE_MIRROR);
}

TEST(test_nested_window_keeps_first_match_wins) {
    board_io_t io;
    probe_io_init(&io, k_nested, PROBE_MIRROR);
    ASSERT_TRUE(io.indexed); // a nested table is indexable, not a fallback
    ASSERT_TRUE(board_io_decode_indexed(&io, 0x50F04000u) == &k_nested[1]); // wide
    ASSERT_TRUE(board_io_decode_indexed(&io, 0x50F06000u) == &k_nested[0]); // the carve-out
    ASSERT_TRUE(board_io_decode_indexed(&io, 0x50F0601Fu) == &k_nested[0]);
    ASSERT_TRUE(board_io_decode_indexed(&io, 0x50F06020u) == &k_nested[1]); // wide again
    ASSERT_TRUE(board_io_decode_indexed(&io, 0x50F07FFFu) == &k_nested[1]);
    ASSERT_TRUE(board_io_decode_indexed(&io, 0x50F08000u) == NULL);
}

// --- Bus penalties --------------------------------------------------------
// Every window that completes a bus cycle charges the island's turnaround.  The
// handler rows were the ones that did not: av.c and mcu.c left the field at its
// zero default on twenty-six rows between them, so a PSC or 53C96 access on a
// Quadra was free while an SCC access two rows above it cost 2.  The IIfx table
// had it right all along -- its scsi_dma and oss_ext handler rows charge, and
// only its two bus-error windows do not -- which is the evidence that the
// penalty models the island's bus turnaround and not the part behind it.

static void expect_all_rows_declare_a_penalty(const board_io_range_t *ranges) {
    for (const board_io_range_t *r = ranges; r->end; r++) {
        if (r->penalty == 0 && !r->esync && !r->berr) {
            fprintf(stderr, "[FAIL] window '%s' ($%05X-$%05X) declares no bus penalty\n",
                    r->debug_name ? r->debug_name : "(unnamed)", r->base, r->end);
            exit(1);
        }
    }
}

TEST(test_every_shipped_window_declares_a_bus_penalty) {
    expect_all_rows_declare_a_penalty(glue_io_ranges());
    expect_all_rows_declare_a_penalty(mdu_io_ranges());
}

// ...and the validator says so for a table that does not, so a new family
// cannot recreate the gap silently.
static const board_io_range_t k_free_window[] = {
    {.base = PROBE_BASE, .end = 0x00002000u, .read_fn = probe_read, .write_fn = probe_write, .debug_name = "free"},
    {0},
};
static const board_io_range_t k_paid_window[] = {
    {.base = PROBE_BASE,
     .end = 0x00002000u,
     .penalty = 2,
     .read_fn = probe_read,
     .write_fn = probe_write,
     .debug_name = "paid"},
    {0},
};
// A bus-error window legitimately charges nothing: the cycle is aborted, so
// there is no turnaround to pay for.  `.berr` is how a row says that out loud.
static const board_io_range_t k_berr_window[] = {
    {.base = PROBE_BASE,
     .end = 0x00002000u,
     .read_fn = probe_read,
     .write_fn = probe_write,
     .debug_name = "berr",
     .berr = 1},
    {0},
};

TEST(test_validate_flags_a_window_with_no_declared_penalty) {
    board_io_t io;
    probe_io_init(&io, k_paid_window, PROBE_MIRROR);
    ASSERT_EQ_INT(board_io_validate(&io, "probe"), 0);
    probe_io_init(&io, k_berr_window, PROBE_MIRROR);
    ASSERT_EQ_INT(board_io_validate(&io, "probe"), 0);
    probe_io_init(&io, k_free_window, PROBE_MIRROR);
    ASSERT_EQ_INT(board_io_validate(&io, "probe"), 1);
}

// --- The direct page map (board_io_mark_untimed) -----------------------------
// The PowerPC islands (AMIC, Grand Central, Heathrow) route their byte
// accesses through board_io_direct_{read,peek,write}_uint8, which serve a page
// owned by one plain row straight from the page map and hand everything else
// to the general engine.  The fast path must be invisible: at every offset of
// an island (and its mirror), for each board guard state, it has to make
// exactly the calls the engine makes -- the same callee, the same arguments,
// in the same order -- charge the same bus penalty, and return the same value.

// One recorded call: which callee, and every argument it saw.
typedef struct {
    int fn; // DREC_* below
    const void *ctx; // the cfg (handler rows) or the device handle (device rows)
    uint32_t off; // window offset / device sub-offset
    uint32_t addr; // raw bus address (handler rows; 0 for device calls)
    uint32_t value; // written value (writes; 0 otherwise)
} drec_call_t;

enum {
    DREC_H1_READ = 1,
    DREC_H1_PEEK,
    DREC_H1_WRITE,
    DREC_H2_READ,
    DREC_H2_WRITE,
    DREC_DEV_READ,
    DREC_DEV_PEEK,
    DREC_DEV_WRITE,
    DREC_PORT_READ,
    DREC_PORT_PEEK,
    DREC_PORT_WRITE
};

#define DREC_MAX 8
static drec_call_t g_drec[DREC_MAX];
static int g_drec_n;
static bool g_drec_present; // what the guarded rows' present() answers

// Append one call to the log.
static void drec(int fn, const void *ctx, uint32_t off, uint32_t addr, uint32_t value) {
    ASSERT_TRUE(g_drec_n < DREC_MAX);
    g_drec[g_drec_n++] = (drec_call_t){fn, ctx, off, addr, value};
}

// A value that depends on the callee and every argument, so a call with any
// argument wrong reads back differently too.
static uint8_t drec_value(int fn, const void *ctx, uint32_t off, uint32_t addr) {
    return (uint8_t)(fn * 37u + off * 7u + (addr >> 3) + (uint32_t)(uintptr_t)ctx);
}

// Handler row with a side-effect-free peek_fn of its own.
static uint8_t h1_read(struct config *cfg, uint32_t win_off, uint32_t addr) {
    drec(DREC_H1_READ, cfg, win_off, addr, 0);
    return drec_value(DREC_H1_READ, cfg, win_off, addr);
}
static uint8_t h1_peek(struct config *cfg, uint32_t win_off, uint32_t addr) {
    drec(DREC_H1_PEEK, cfg, win_off, addr, 0);
    return drec_value(DREC_H1_PEEK, cfg, win_off, addr);
}
static void h1_write(struct config *cfg, uint32_t win_off, uint32_t addr, uint8_t value) {
    drec(DREC_H1_WRITE, cfg, win_off, addr, value);
}
// Handler row without one: its read_fn serves inspections too.
static uint8_t h2_read(struct config *cfg, uint32_t win_off, uint32_t addr) {
    drec(DREC_H2_READ, cfg, win_off, addr, 0);
    return drec_value(DREC_H2_READ, cfg, win_off, addr);
}
static void h2_write(struct config *cfg, uint32_t win_off, uint32_t addr, uint8_t value) {
    drec(DREC_H2_WRITE, cfg, win_off, addr, value);
}
// Device faces: one interface with a peek side, one without.
static uint8_t dev_read(void *dev, uint32_t sub) {
    drec(DREC_DEV_READ, dev, sub, 0, 0);
    return drec_value(DREC_DEV_READ, dev, sub, 0);
}
static uint8_t dev_peek(void *dev, uint32_t sub) {
    drec(DREC_DEV_PEEK, dev, sub, 0, 0);
    return drec_value(DREC_DEV_PEEK, dev, sub, 0);
}
static void dev_write(void *dev, uint32_t sub, uint8_t v) {
    drec(DREC_DEV_WRITE, dev, sub, 0, v);
}
static const memory_interface_t k_dev_peeking = {
    .read_uint8 = dev_read, .write_uint8 = dev_write, .peek_uint8 = dev_peek};
static const memory_interface_t k_dev_plain = {.read_uint8 = dev_read, .write_uint8 = dev_write};
// A register port: the register number arrives in `off`.
static uint8_t port_read(void *chip, unsigned reg, bool peek) {
    int fn = peek ? DREC_PORT_PEEK : DREC_PORT_READ;
    drec(fn, chip, reg, 0, 0);
    return drec_value(fn, chip, reg, 0);
}
static void port_write(void *chip, unsigned reg, uint8_t v) {
    drec(DREC_PORT_WRITE, chip, reg, 0, v);
}
static const reg_port8_t k_port = {.read = port_read, .write = port_write};

// The board guard on the guarded rows.
static bool drec_present(struct config *cfg) {
    (void)cfg;
    return g_drec_present;
}

// A 64 KB island with one of each kind of page the map has to decide: whole
// pages owned by one plain row (handler with and without peek_fn, device with
// and without a peek interface, a two-page device row, a device row whose
// slot nobody bound), and pages it must leave to the engine (a guarded row
// alone, a guarded row over a fallback, two rows sharing a page, a row that
// covers part of its page, an offset transform, a bus penalty, an unmapped
// page).
#define DIRECT_MIRROR 0x0000FFFFu
static const board_io_range_t k_direct_ranges[] = {
    {0x0000, 0x1000, 0, 0, BOARD_IO_NORMAL, h1_read, h1_write, "plain_peek", .peek_fn = h1_peek},
    {0x1000, 0x2000, 0, 0, BOARD_IO_NORMAL, h2_read, h2_write, "plain_nopeek"},
    {0x2000, 0x4000, BOARD_DEV_VIA1, 0, BOARD_IO_NORMAL, NULL, NULL, "dev_two_pages"},
    {0x4000, 0x5000, BOARD_DEV_SCC, 0, BOARD_IO_NORMAL, NULL, NULL, "dev_nopeek"},
    {0x5000, 0x6000, BOARD_DEV_SCSI, 0, BOARD_IO_NORMAL, NULL, NULL, "dev_unbound"},
    {0x6000, 0x7000, 0, 0, BOARD_IO_NORMAL, h1_read, h1_write, "guarded", .peek_fn = h1_peek, .present = drec_present},
    {0x7000, 0x8000, 0, 0, BOARD_IO_NORMAL, h1_read, h1_write, "guarded_over", .peek_fn = h1_peek,
     .present = drec_present},
    {0x7000, 0x8000, 0, 0, BOARD_IO_NORMAL, h2_read, h2_write, "fallback"},
    {0x8000, 0x8800, 0, 0, BOARD_IO_NORMAL, h2_read, h2_write, "shared_lo"},
    {0x8800, 0x9000, BOARD_DEV_VIA1, 0, BOARD_IO_NORMAL, NULL, NULL, "shared_hi"},
    {0x9000, 0x9400, 0, 0, BOARD_IO_NORMAL, h1_read, h1_write, "part_page", .peek_fn = h1_peek},
    {0xA000, 0xB000, 0, 0, BOARD_IO_STRIDE_16, h1_read, h1_write, "stride", .peek_fn = h1_peek},
    {0xB000, 0xC000, BOARD_DEV_VIA2, 0, BOARD_IO_REG, NULL, NULL, "reg_lane", .reg_shift = 9, .reg_mask = 15,
     .lane_mask = 1, .lane_sel = 0, .lane_idle = 0x33},
    {0xC000, 0xD000, 0, 3, BOARD_IO_NORMAL, h2_read, h2_write, "penalty"},
    // $D000-$EFFF unmapped
    {0xF000, 0x10000, BOARD_DEV_VIA1, 0, BOARD_IO_NORMAL, NULL, NULL, "dev_last"},
    {0},
};

// What one access did: the calls in order, the bus penalty it charged, and
// (reads) the value it returned.
typedef struct {
    drec_call_t calls[DREC_MAX];
    int n;
    uint32_t phantom;
    uint8_t value;
} drec_trace_t;

static uint32_t g_drec_burndown;

// Start recording one access, with the bus-penalty mechanism live so a
// penalty the direct path dropped would show.
static void drec_begin(void) {
    g_drec_n = 0;
    g_drec_burndown = 1000000u;
    g_sprint_io.burndown = &g_drec_burndown;
    g_sprint_io.cpi_x256 = 256;
    g_sprint_io.penalty_remainder = 0;
    g_sprint_io.phantom_instructions = 0;
}

static drec_trace_t drec_end(uint8_t value) {
    drec_trace_t t = {.n = g_drec_n, .phantom = g_sprint_io.phantom_instructions, .value = value};
    memcpy(t.calls, g_drec, sizeof g_drec);
    g_sprint_io.burndown = NULL;
    g_sprint_io.cpi_x256 = 0;
    return t;
}

// The engine's trace and the fast path's must be identical.
static void drec_expect_same(const char *what, uint32_t addr, const drec_trace_t *eng, const drec_trace_t *dir) {
    bool same = eng->n == dir->n && eng->phantom == dir->phantom && eng->value == dir->value;
    for (int i = 0; same && i < eng->n; i++) {
        const drec_call_t *a = &eng->calls[i], *b = &dir->calls[i];
        same = a->fn == b->fn && a->ctx == b->ctx && a->off == b->off && a->addr == b->addr && a->value == b->value;
    }
    if (same)
        return;
    fprintf(stderr,
            "[FAIL] %s at $%05X: engine %d call(s) penalty %u -> $%02X, direct %d call(s) penalty %u -> $%02X\n", what,
            addr, eng->n, eng->phantom, eng->value, dir->n, dir->phantom, dir->value);
    for (int i = 0; i < eng->n || i < dir->n; i++) {
        if (i < eng->n)
            fprintf(stderr, "    engine[%d]: fn %d off $%X addr $%X value $%X\n", i, eng->calls[i].fn,
                    eng->calls[i].off, eng->calls[i].addr, eng->calls[i].value);
        if (i < dir->n)
            fprintf(stderr, "    direct[%d]: fn %d off $%X addr $%X value $%X\n", i, dir->calls[i].fn,
                    dir->calls[i].off, dir->calls[i].addr, dir->calls[i].value);
    }
    exit(1);
}

TEST(test_direct_page_map_matches_the_engine) {
    static int cfg_token, via1, scc, via2; // distinct cfg and device handles
    struct config *cfg = (struct config *)&cfg_token;
    board_io_t io;
    board_io_install_table(&io, cfg, k_direct_ranges, DIRECT_MIRROR, 0x5Cu);
    board_io_mark_untimed(&io);
    board_io_bind_dev(&io, BOARD_DEV_VIA1, &via1, &k_dev_peeking);
    board_io_bind_dev(&io, BOARD_DEV_SCC, &scc, &k_dev_plain);
    board_io_bind_port(&io, BOARD_DEV_VIA2, &via2, &k_port);
    // BOARD_DEV_SCSI left unbound

    // The map holds exactly the plain whole-page rows, so the sweep below
    // exercises both halves of each fast path.
    ASSERT_TRUE(io.direct);
    const int want_direct[16] = {0, 1, 2, 2, 3, 4, -1, -1, -1, -1, -1, 12, -1, -1, -1, 14};
    for (unsigned pg = 0; pg < 16; pg++) {
        const board_io_range_t *want = want_direct[pg] < 0 ? NULL : &k_direct_ranges[want_direct[pg]];
        if (io.page_row[pg] != want) {
            fprintf(stderr, "[FAIL] page %u: direct map holds %s, expected %s\n", pg,
                    io.page_row[pg] ? io.page_row[pg]->debug_name : "(none)", want ? want->debug_name : "(none)");
            exit(1);
        }
    }

    // Every offset of the island and of its first mirror, both guard states.
    int hits = 0;
    for (int present = 0; present < 2; present++) {
        g_drec_present = present;
        for (uint32_t addr = 0; addr < 2u * (DIRECT_MIRROR + 1u); addr++) {
            drec_begin();
            uint8_t v = board_io_read_uint8(&io, addr);
            drec_trace_t eng = drec_end(v);
            drec_begin();
            v = board_io_direct_read_uint8(&io, addr);
            drec_trace_t dir = drec_end(v);
            drec_expect_same("read", addr, &eng, &dir);

            drec_begin();
            v = board_io_peek_uint8(&io, addr);
            eng = drec_end(v);
            drec_begin();
            v = board_io_direct_peek_uint8(&io, addr);
            dir = drec_end(v);
            drec_expect_same("peek", addr, &eng, &dir);

            uint8_t value = (uint8_t)(addr * 13u + 0x41u);
            drec_begin();
            board_io_write_uint8(&io, addr, value);
            eng = drec_end(0);
            drec_begin();
            board_io_direct_write_uint8(&io, addr, value);
            dir = drec_end(0);
            drec_expect_same("write", addr, &eng, &dir);
            hits += eng.n > 0;
        }
    }
    // Not a vacuous sweep: most offsets reached a callee, and the guard and
    // penalty rows did what they say.
    ASSERT_TRUE(hits > 0x10000);
    g_drec_present = false;
    drec_begin();
    ASSERT_EQ_INT(board_io_direct_read_uint8(&io, 0x6010), 0x5C); // guard off: unmapped
    drec_end(0);
    ASSERT_EQ_INT(g_drec_n, 0);
    drec_begin();
    board_io_direct_read_uint8(&io, 0x7010); // guard off: the fallback row
    drec_end(0);
    ASSERT_EQ_INT(g_drec[0].fn, DREC_H2_READ);
    drec_begin();
    board_io_direct_read_uint8(&io, 0xC010);
    ASSERT_EQ_INT(drec_end(0).phantom, 3);
    drec_begin();
    ASSERT_EQ_INT(board_io_direct_read_uint8(&io, 0x5010), 0x5C); // unbound device slot
    drec_end(0);
    ASSERT_EQ_INT(g_drec_n, 0);
}

// --- Register-port rows ----------------------------------------------------

// The register field, both lane policies, peek, wide accesses, a two-field
// gather, a direction mask and DACK rows, against a recording port.
static uint8_t dack_read_rec(void *chip, bool peek) {
    (void)chip;
    g_port_dack++;
    g_port_peek = peek;
    return 0xDA;
}
static void dack_write_rec(void *chip, uint8_t value) {
    (void)chip;
    g_port_dack++;
    g_port_value = value;
}
static const reg_port8_t k_rec_port = {
    .read = stub_port_read, .write = stub_port_write, .dack_read = dack_read_rec, .dack_write = dack_write_rec};
static const reg_port8_t k_rec_port_nodack = {.read = stub_port_read, .write = stub_port_write};
static const board_io_range_t k_reg_ranges[] = {
    // every lane, RS on A12..A9 (the 68K VIA rows)
    {0x0000, 0x2000, BOARD_DEV_VIA1, 1, BOARD_IO_REG, NULL, NULL, "both_lanes", .reg_shift = 9, .reg_mask = 15},
    // the upper lane only, idle $00 (the PowerPC VIA rows)
    {0x2000, 0x4000, BOARD_DEV_VIA2, 1, BOARD_IO_REG, NULL, NULL, "upper_lane", .reg_shift = 9, .reg_mask = 15,
     .lane_mask = 1, .lane_sel = 0, .lane_idle = 0x00},
    // two one-bit fields, swapped: bit 5 then bit 4 (the MacRISC ESCC)
    {0x4000, 0x4040, BOARD_DEV_SCC, 1, BOARD_IO_REG, NULL, NULL, "gather", .reg_shift = 5, .reg_mask = 1,
     .reg_shift1 = 4, .reg_mask1 = 1},
    // read-only and write-only DACK windows, and one serving both
    {0x5000, 0x5100, BOARD_DEV_SCSI, 1, BOARD_IO_DACK, NULL, NULL, "dack_r", .dir = BOARD_IO_DIR_READ},
    {0x5100, 0x5200, BOARD_DEV_SCSI, 1, BOARD_IO_DACK, NULL, NULL, "dack_w", .dir = BOARD_IO_DIR_WRITE},
    {0x5200, 0x5300, BOARD_DEV_SCSI, 1, BOARD_IO_DACK, NULL, NULL, "dack_rw"},
    // a DACK row on a chip with no DACK entries
    {0x6000, 0x6100, BOARD_DEV_ASC, 1, BOARD_IO_DACK, NULL, NULL, "dack_none"},
    {0},
};

TEST(test_register_rows_decode_through_the_port) {
    static int cfg_token, chip1, chip2, chip3, chip4, chip5;
    board_io_t io;
    board_io_install_table(&io, (struct config *)&cfg_token, k_reg_ranges, 0xFFFFu, 0x5Cu);
    board_io_bind_port(&io, BOARD_DEV_VIA1, &chip1, &k_rec_port);
    board_io_bind_port(&io, BOARD_DEV_VIA2, &chip2, &k_rec_port);
    board_io_bind_port(&io, BOARD_DEV_SCC, &chip3, &k_rec_port);
    board_io_bind_port(&io, BOARD_DEV_SCSI, &chip4, &k_rec_port);
    board_io_bind_port(&io, BOARD_DEV_ASC, &chip5, &k_rec_port_nodack);
    ASSERT_EQ_INT(board_io_validate(&io, "test"), 0);

    // The register field, on both lanes: register 13 at $1A00 and $1A01
    g_port_calls = 0;
    ASSERT_EQ_INT(board_io_read_uint8(&io, 0x1A00), 0xAD);
    ASSERT_EQ_INT(board_io_read_uint8(&io, 0x1A01), 0xAD);
    ASSERT_EQ_INT(g_port_calls, 2);
    ASSERT_TRUE(!g_port_peek);
    board_io_write_uint8(&io, 0x0601, 0x42);
    ASSERT_EQ_INT(g_port_reg, 3);
    ASSERT_EQ_INT(g_port_value, 0x42);

    // The upper lane only: the odd byte reads the idle value, a write there
    // is dropped, and a word read is <reg>,idle
    g_port_calls = 0;
    ASSERT_EQ_INT(board_io_read_uint8(&io, 0x2201), 0x00);
    board_io_write_uint8(&io, 0x2201, 0x99);
    ASSERT_EQ_INT(g_port_calls, 0);
    ASSERT_EQ_INT(board_io_read_uint16(&io, 0x2400), 0xA200);
    ASSERT_EQ_INT(g_port_calls, 1);
    // A long write lands both even bytes in the same register: the second wins
    board_io_write_uint32(&io, 0x2600, 0x11002200u);
    ASSERT_EQ_INT(g_port_calls, 3);
    ASSERT_EQ_INT(g_port_reg, 3);
    ASSERT_EQ_INT(g_port_value, 0x22);

    // Peek passes the flag through
    ASSERT_EQ_INT(board_io_peek_uint8(&io, 0x2A00), 0xA5);
    ASSERT_TRUE(g_port_peek);

    // The two-field gather: bit 5 is register bit 0, bit 4 register bit 1
    ASSERT_EQ_INT(board_io_read_uint8(&io, 0x4020), 0xA1);
    ASSERT_EQ_INT(board_io_read_uint8(&io, 0x4010), 0xA2);
    ASSERT_EQ_INT(board_io_read_uint8(&io, 0x4030), 0xA3);

    // DACK rows and their direction masks
    g_port_dack = 0;
    ASSERT_EQ_INT(board_io_read_uint8(&io, 0x5004), 0xDA);
    board_io_write_uint8(&io, 0x5004, 0x77); // a read-only window drops the write
    ASSERT_EQ_INT(g_port_dack, 1);
    ASSERT_EQ_INT(board_io_read_uint8(&io, 0x5104), 0x5C); // a write-only window reads unmapped
    board_io_write_uint8(&io, 0x5104, 0x78);
    ASSERT_EQ_INT(g_port_dack, 2);
    ASSERT_EQ_INT(g_port_value, 0x78);
    ASSERT_EQ_INT(board_io_peek_uint8(&io, 0x5204), 0xDA);
    ASSERT_TRUE(g_port_peek);
    board_io_write_uint8(&io, 0x5204, 0x79);
    ASSERT_EQ_INT(g_port_dack, 4);
    // A chip with no DACK entries: unmapped, the write dropped
    ASSERT_EQ_INT(board_io_read_uint8(&io, 0x6000), 0x5C);
    board_io_write_uint8(&io, 0x6000, 0x7A);
    ASSERT_EQ_INT(g_port_dack, 4);

    // The one-row adapter decodes the same row the same way
    board_io_range_t one[2] = {k_reg_ranges[1], {0}};
    one[0].base = 0;
    one[0].end = 0x2000;
    board_io_row_dev_t rd = {.rows = one, .mirror = ~0u, .port = &k_rec_port, .chip = &chip2, .unmapped_read = 0xEE};
    ASSERT_EQ_INT(board_io_row_iface.read_uint8(&rd, 0x1A00), 0xAD);
    ASSERT_EQ_INT(board_io_row_iface.read_uint8(&rd, 0x1A01), 0x00);
    ASSERT_EQ_INT(board_io_row_iface.read_uint16(&rd, 0x0200), 0xA100);
    ASSERT_EQ_INT(board_io_row_iface.read_uint8(&rd, 0x2000), 0xEE); // outside the row
    g_port_peek = false;
    ASSERT_EQ_INT(board_io_row_iface.peek_uint8(&rd, 0x0400), 0xA2);
    ASSERT_TRUE(g_port_peek);
    board_io_row_iface.write_uint16(&rd, 0x0600, 0x5500);
    ASSERT_EQ_INT(g_port_reg, 3);
    ASSERT_EQ_INT(g_port_value, 0x55);

    // A row whose wide cycles are not decoded: open bus, writes dropped
    rd.wide_open_bus = true;
    g_port_calls = 0;
    ASSERT_EQ_INT(board_io_row_iface.read_uint16(&rd, 0x0200), 0xFFFF);
    ASSERT_TRUE(board_io_row_iface.read_uint32(&rd, 0x0200) == 0xFFFFFFFFu);
    ASSERT_EQ_INT(board_io_row_iface.peek_uint16(&rd, 0x0200), 0xFFFF);
    board_io_row_iface.write_uint32(&rd, 0x0200, 0x12345678u);
    ASSERT_EQ_INT(g_port_calls, 0);
    ASSERT_EQ_INT(board_io_row_iface.read_uint8(&rd, 0x0200), 0xA1); // a byte cycle still reaches it
}

// A register row with no register field is a table error.
TEST(test_validate_flags_a_register_row_with_no_field) {
    static int cfg_token, chip;
    static const board_io_range_t bad[] = {
        {0x0000, 0x2000, BOARD_DEV_VIA1, 1, BOARD_IO_REG, NULL, NULL, "no_field"},
        {0},
    };
    board_io_t io;
    board_io_install_table(&io, (struct config *)&cfg_token, bad, 0xFFFFu, 0);
    board_io_bind_port(&io, BOARD_DEV_VIA1, &chip, &k_rec_port);
    ASSERT_EQ_INT(board_io_validate(&io, "test"), 1);
}

// --- IRQ routing ----------------------------------------------------------

TEST(test_irq_single_sources) {
    const machine_irq_route_t *routes = m68k_board_irq_routes();
    ASSERT_TRUE(routes != NULL);
    ASSERT_EQ_INT(machine_irq_resolve_ipl(routes, 0), 0); // none active
    ASSERT_EQ_INT(machine_irq_resolve_ipl(routes, M68K_BOARD_IRQ_VIA1), 1);
    ASSERT_EQ_INT(machine_irq_resolve_ipl(routes, M68K_BOARD_IRQ_VIA2), 2);
    ASSERT_EQ_INT(machine_irq_resolve_ipl(routes, M68K_BOARD_IRQ_SCC), 4);
    ASSERT_EQ_INT(machine_irq_resolve_ipl(routes, M68K_BOARD_IRQ_NMI), 7);
}

TEST(test_irq_priority) {
    const machine_irq_route_t *routes = m68k_board_irq_routes();
    // Highest-priority active source wins.
    ASSERT_EQ_INT(machine_irq_resolve_ipl(routes, M68K_BOARD_IRQ_VIA1 | M68K_BOARD_IRQ_VIA2), 2);
    ASSERT_EQ_INT(machine_irq_resolve_ipl(routes, M68K_BOARD_IRQ_VIA1 | M68K_BOARD_IRQ_SCC), 4);
    ASSERT_EQ_INT(machine_irq_resolve_ipl(routes, M68K_BOARD_IRQ_VIA2 | M68K_BOARD_IRQ_SCC), 4);
    ASSERT_EQ_INT(machine_irq_resolve_ipl(routes, M68K_BOARD_IRQ_NMI | M68K_BOARD_IRQ_VIA1), 7);
    ASSERT_EQ_INT(machine_irq_resolve_ipl(routes, M68K_BOARD_IRQ_VIA1 | M68K_BOARD_IRQ_VIA2 | M68K_BOARD_IRQ_SCC |
                                                      M68K_BOARD_IRQ_NMI),
                  7);
}

int main(void) {
    RUN(test_glue_addr_map);
    RUN(test_swim_window_decodes_register_index);
    RUN(test_mdu_addr_map);
    RUN(test_handler_row_gets_engine_decoded_sub_offset);
    RUN(test_scsi96_rows_decode_register_stride_and_pdma_port);
    RUN(test_wide_access_straddling_a_window_edge_redecodes);
    RUN(test_page_index_agrees_with_linear_decode_everywhere);
    RUN(test_nested_window_keeps_first_match_wins);
    RUN(test_decode_miss_is_recorded_once_per_4k);
    RUN(test_every_shipped_window_declares_a_bus_penalty);
    RUN(test_validate_flags_a_window_with_no_declared_penalty);
    RUN(test_direct_page_map_matches_the_engine);
    RUN(test_register_rows_decode_through_the_port);
    RUN(test_validate_flags_a_register_row_with_no_field);
    RUN(test_irq_single_sources);
    RUN(test_irq_priority);
    printf("[PASS] All board_io dispatch-table tests passed\n");
    return 0;
}
