// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// iifx.c
// Macintosh IIfx machine implementation.

#include "appletalk.h"
#include "m68k_board.h"
#include "m68k_board_overlay.h"
#include "mac_io_rows.h"
#include "machine.h"
#include "machine_build.h"
#include "slot_tables.h"
#include "sound_surface.h"
#include "system_internal.h"

#include "adb.h"
#include "asc.h"
#include "card_slots.h"
#include "checkpoint.h"
#include "chip_classes.h"
#include "cpu.h"
#include "cpuid_page.h"
#include "debug.h"
#include "floppy.h"
#include "iifx_scsi_dma.h"
#include "image.h"
#include "iop.h"
#include "log.h"
#include "machine_build.h"
#include "machine_irq.h"
#include "memory.h"
#include "nubus.h"
#include "oss.h"
#include "pram_defaults.h"
#include "ram_banks.h"
#include "regfile.h"
#include "rom.h"
#include "rtc.h"
#include "scc.h"
#include "scheduler.h"
#include "scsi.h"
#include "shell.h"
#include "via.h"

#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

LOG_CLASS(iifx_board);

// Top-level IIfx address-space constants.
#define IIFX_RAM_WINDOW 0x04000000UL // 64 MB RAM decode window (mirrors installed RAM)

#define IIFX_ROM_START 0x40000000UL
#define IIFX_ROM_END   0x50000000UL

// The FMC's ROM-invert test window (iifx_apply_fmc_rom_invert)
#define IIFX_FMC_INVERT_BASE 0x40008000u
#define IIFX_FMC_INVERT_SIZE 0x00008000u
#define IIFX_IO_BASE         0x50000000UL
#define IIFX_CPUID_VALUE     0xA55A000Du // the machine-ID register at $5FFFFFFC

// IIfx I/O devices mirror through the canonical 0x50Fxxxxx island.
#define IIFX_IO_MIRROR MAC_IO_MIRROR

// Compact I/O offsets after IIfx mirroring.
#define IO_VIA1           0x00000
#define IO_VIA1_END       0x02000
#define IO_SCC_IOP        0x04000
#define IO_SCC_IOP_END    0x06000
#define IO_SCSI_DMA       0x08000
#define IO_SCSI_DMA_END   0x0a000
#define IO_SCSI_REG       0x0a000
#define IO_SCSI_REG_END   0x0c000
#define IO_SCSI_DRQ_R     0x0c000
#define IO_SCSI_DRQ_R_END 0x0d000
#define IO_SCSI_DRQ_W     0x0d000
#define IO_SCSI_DRQ_W_END 0x0e000
#define IO_ASC            0x10000
#define IO_ASC_END        0x12000
#define IO_SWIM_IOP       0x12000
#define IO_SWIM_IOP_END   0x14000
#define IO_BIU            0x18000
#define IO_BIU_END        0x1a000
#define IO_OSS            0x1a000
#define IO_OSS_END        0x1c000
// $50F1C000-$50F1FFFF: OSS extension / BIU30 register surface (per the
// IIfx descriptor at $40803530, offsets $4C and $50).  Apple docs name
// these but the register layout is undocumented publicly.  Phase $8F
// at $40842E34 tests $50F1C000 (= $4C(A0))
// as a 16-bit serial shift register: 16 byte writes shift in bit-0 of each
// byte, 16 byte reads shift out the low bit (LSB first).  Phase $93 at
// $408430DC accesses $50F1E000 (= $50(A0)) as a long word inside a
// bus-error-driven probe.  For the rest of the OSS_EXT range we keep a
// simple R/W backing store.
//
// $50F1E000 is the address of the optional RPU (RAM Parity Unit) chip —
// the IIfx DecoderInfo's RPUAddr field lists it as "RPU - (optional)".
// On real hardware the chip is only present if parity SIMMs are
// installed; without it, the IIfx's BIU30 leaves the address undecoded
// and every access bus-errors.  POST phase $93 ($408430DC) probes the
// address by trying 32 BSET / BCLR / MOVE.L cycles and PASSES only if
// every access traps (= no RPU).  Later, the OS's gestaltParityAttr
// handler reads RPUAddr from DecoderInfo and writes to the chip — but
// only after first checking AddrMapFlags bit 20 (RPUExists), which the
// IIfx ROM only sets when POST phase $93 detected an installed chip.
// So when we bus-error at this window:
//   1. POST phase $93 sees the expected bus errors → RPUExists stays 0
//   2. _Gestalt(gestaltParityAttr) takes the @parityExit branch and
//      returns 0 → System 7's ParityINIT skips the dialog.
#define IO_OSS_EXT_START 0x1c000
#define IO_OSS_EXT_END   0x20000
#define IO_OSS_EXT_SHIFT 0x1c000 // 16-bit serial shift register
#define IO_RPU_PROBE     0x1e000 // optional RPU base; bus-errors when absent
#define IO_RPU_PROBE_END 0x1e020 // 32 bytes of register window (mode + reset)
#define IO_FMC_BERR      0x24000
#define IO_FMC_BERR_END  0x28000

// IIfx OSS source numbers (canonical IIfx hardware layout).
#define IIFX_OSS_SLOT9 0
#define IIFX_OSS_PSWM  6
#define IIFX_OSS_PSCC  7
#define IIFX_OSS_SOUND 8
#define IIFX_OSS_SCSI  9
#define IIFX_OSS_60HZ  10
#define IIFX_OSS_VIA1  11

// The SCSI DMA wrapper's register port on the island: the family's first slot
#define IIFX_DEV_SCSI_DMA BOARD_DEV_FAMILY

// I/O bus wait-state penalties (the VIA row's is the shared one).
#define IIFX_IOP_IO_PENALTY  2
#define IIFX_SCSI_IO_PENALTY 2
#define IIFX_ASC_IO_PENALTY  2
#define IIFX_OSS_IO_PENALTY  2
#define IIFX_BIU_IO_PENALTY  2 // a decoded window like any other: reads 0, writes drop, cycle completes

// Per-machine IIfx runtime state.
typedef struct iifx_state {
    // Typed pointers to the machine's devices (machine_build.h): the 68k
    // core, the 5380's bus, the SWIM, the sound block, the OSS (the board's
    // child) and the two IOPs -- the SWIM IOP services the ADB
    m68k_core_t core;
    scsi_t *scsi;
    floppy_t *floppy;
    struct asc *asc;
    oss_t *oss;
    iop_t *scc_iop;
    iop_t *swim_iop;

    m68k_board_overlay_t overlay; // ROM at $00000000 until the first ROM-window access

    // OSS-extension R/W backing store covering $50F1C000-$50F1FFFF
    // (16 KB).  Populated/probed by the IIfx ROM during POST.
    uint8_t oss_ext[0x4000];

    // 16-bit serial shift register at $50F1C000 (byte offset 0 of
    // OSS_EXT).  Phase $8F at $40842E34 loads test patterns by writing
    // 16 bytes and reads them back by reading 16 bytes; bit-0 of each
    // byte is the serial-in / serial-out.  Right-shift model: writes
    // insert at bit 15, reads take bit 0 and shift right.
    uint16_t oss_ext_shift;

    // FMC "ROM-mirror invert" state for phase $90 of POST.  See the
    // full model + algebraic walk-through above iifx_apply_fmc_rom_invert().
    bool fmc_rom_invert; // current state of the FMC's invert flip-flop
    uint8_t *fmc_inverted_rom; // pre-computed ~ROM image; lazy-alloc'd in iifx_apply_fmc_rom_invert
    bool fmc_prev_bit3; // last observed OSS_ROM_CTRL bit 3 (for edge detection)
    bool fmc_invert_spent; // the test mode has run its course since the last power-on

    iifx_scsi_dma_t *dma; // the SCSI DMA wrapper (machine.scsi_dma), its own object

    memory_interface_t io_interface;
    ram_banks_t ram; // the RAM decode (ram_banks.h)
    board_io_t iifx_io; // device context for the shared board_io engine
    cpuid_page_t cpuid; // the machine-ID register page at $5FFFF000

    config_t *cfg; // the machine the board is (its lifecycle's way back)
    struct object *board_object; // machine.board
} iifx_state_t;

// The machine's board (machine.board), for what is handed the machine -- the
// island's handler rows; NULL before it is built.

// Forward declarations for profile callbacks.
static void iifx_memory_layout_init(iifx_state_t *st, struct nubus_decode *slots);
static void iifx_nubus_slot_irq(void *board, int slot, bool active);
static void iifx_vbl(void *rx, uint32_t word);

// Repoints the page-table entries for $40008000-$4000FFFF to either
// the ROM image or a pre-computed bitwise-inverted ROM image,
// depending on `enable`.
//
// ── BACKGROUND ─────────────────────────────────────────────────────
//
// Phase $90 of the IIfx ROM POST (at $40842EB2) is the FMC's "ROM-
// mirror coherency" self-test.  It runs four loops with two
// comparisons:
//
//   Loop 2 — write NOT(read(A3+D5)) to A2+D5   [A3=$40008000, A2=$8000]
//   Loop 4 — compare read(A3+D5) == read(A2+D5)   ← must hold
//   Loop 5 — write NOT(read(A3+D5)) to A2+D5
//   Loop 6 — compare NOT(read(A3+D5)) == read(A2+D5)   ← must hold
//
// Between these, the test toggles bit 3 of OSS_ROM_CTRL ($50F1A204)
// twice: BCLR ($40842F04, $40842F62) and BSET ($40842F2E, $40842F96).
//
// Algebraically, both comparisons can hold simultaneously ONLY if:
//
//   1. A3 reads at Loop 2 and Loop 4 differ (Loop 4 expects A3 read
//      to equal NOT(A3 read in Loop 2), since A2 holds NOT(Loop 2's
//      A3 read) from Loop 2's writes).
//   2. A3 reads at Loop 5 and Loop 6 are equal (Loop 6 expects
//      NOT(A3) to equal A2 = NOT(A3 read in Loop 5)).
//
// Between Loop 2 (bit 3 = 1) and Loop 4 (bit 3 = 1 again after
// BCLR/BSET), the bit-3 value is the SAME — so something else must
// change to flip A3 reads.  That "something else" is an internal
// FMC state flag that TOGGLES on each 0→1 transition of bit 3
// (BSETs that change the bit; BCLRs do not toggle).
//
// ── MODEL ──────────────────────────────────────────────────────────
//
// State:  fmc_rom_invert, fmc_invert_spent  (both false at power-on)
// Set:    the first 0→1 transition of OSS_ROM_CTRL bit 3 since power-on
//         sets fmc_rom_invert.
// Clear:  the next write with bit 3 clear clears it and sets
//         fmc_invert_spent: no later transition sets it again.
// Effect: when fmc_rom_invert is true, reads from
//         $40008000-$4000FFFF (32 KB ROM-mirror page 1) return the
//         BITWISE COMPLEMENT of the corresponding ROM bytes.
//         Writes are ignored (this region is ROM-mirror, read-only).
//
// ── WALK-THROUGH FOR PHASE $90 ─────────────────────────────────────
//
//   $40802E50 (init): write $0D, bit 3 = 1.  First edge 0→1 → set.
//                     invert = true.  A3 reads = ~ROM.
//   Loop 2:           A3 = ~ROM, NOT = ROM, write to A2.  RAM = ROM.
//   $40842F04 BCLR:   bit 3 = 0.  Clear: invert = false, spent.
//   Loop 3:           reads A2 = RAM = ROM.  No state change.
//   $40842F2E BSET:   bit 3 = 1.  Spent: invert stays false.
//                     A3 reads = ROM (normal).
//   Loop 4:           A3 = ROM, A2 = RAM = ROM.  EQUAL.  PASS ✓
//   Loop 5:           A3 = ROM, NOT = NOT(ROM), write to A2.
//                     RAM = NOT(ROM).
//   $40842F62 BCLR:   bit 3 = 0.  invert still false.
//   Loop 6:           A3 = ROM, NOT(A3) = NOT(ROM), A2 = RAM
//                     = NOT(ROM).  EQUAL.  PASS ✓
//   $40842F96 BSET:   cleanup; invert stays false.
//
// Both comparisons hold.  D6 = 0.  Phase $90 succeeds, and the mirror
// reads plain ROM from then on -- which A/UX, mapping the ROM through this
// mirror, depends on.  (The earlier model toggled on every rising edge,
// which left the invert on after the cleanup BSET; translated reads saw
// plain ROM only because the PMMU kept a private copy of the ROM, which
// is gone: the PMMU reads the page table.)
//
// ── CONSTRAINT (why this can't be observed except in the test) ─────
//
// The boot writes $0D to OSS_ROM_CTRL at $40802E50 very early in
// POST init (bit 3 = 1 → invert becomes true).  From that point until
// phase $90's first BCLR, reads at $40008000-$4000FFFF return ~ROM.
//
// This region is ROM-mirror page 1 (= ROM bytes at file offset
// $8000-$FFFF).  The boot's instruction fetches happen at
// $40800000+ (= ROM body, a different mirror) and never reach
// $40008000-$4000FFFF before phase $90.  So having invert=true
// pre-set has no observable effect on normal boot — confirmed
// by live trace.
//
// ── PHYSICAL HYPOTHESIS (why Apple built it this way) ──────────────
//
// Likely an FMC manufacturing/diagnostic feature: a latch on the bit-3
// line drives a bank of XOR gates between the ROM data path and the CPU
// data bus for the $40008000-$4000FFFF window.  Apple's ROM POST then
// runs phase $90 once per boot as a self-check that the FMC's latch and
// inverter logic are functional.
//
// Used by the phase-$90 invert mechanism (`iifx_oss_control()`).
static void iifx_apply_fmc_rom_invert(iifx_state_t *st) {
    config_t *cfg = st->cfg;
    uint32_t rom_size = cfg->machine->rom_size;
    if (rom_size == 0)
        return;
    uint8_t *rom_data = ram_native_pointer(cfg->memory_map, memory_ram_size(cfg->memory_map));
    if (!st->fmc_inverted_rom) {
        st->fmc_inverted_rom = malloc(rom_size);
        if (!st->fmc_inverted_rom) {
            // Returning silently is not neutral: iifx_oss_control has already
            // flipped its state bit, so the caller believes the invert was
            // applied while these pages still point at the plain ROM.  Phase
            // $90's comparison then fails and the ROM reports a bad logic
            // board -- a hardware fault the user cannot act on.  We still
            // cannot invert, but the log now says why the machine did that.
            LOG_OBJ(st->board_object, 0,
                    "Error: out of memory building the %u-byte inverted ROM image; the phase-$90 invert "
                    "cannot be applied and POST will report a logic-board fault",
                    (unsigned)rom_size);
            return;
        }
        for (uint32_t i = 0; i < rom_size; i++)
            st->fmc_inverted_rom[i] = (uint8_t)~rom_data[i];
    }
    // The flag is the caller's; the overlay's claim reads it (iifx_fmc_image)
    // Pages $40008000-$4000FFFF (8 pages × 4 KB = 32 KB) decode afresh.
    memory_decode_changed(cfg->memory_map, IIFX_FMC_INVERT_BASE, IIFX_FMC_INVERT_SIZE);
}

// The dropped ROM aperture's image for one page (m68k_board_overlay_t's
// aperture_image): the inverted copy over the FMC test window while the
// invert is on, else the ROM itself.
static uint8_t *iifx_fmc_image(void *owner, uint32_t page) {
    iifx_state_t *st = owner;
    uint32_t a = page << MEM_PAGE_SHIFT;
    if (st->fmc_rom_invert && st->fmc_inverted_rom && a - IIFX_FMC_INVERT_BASE < IIFX_FMC_INVERT_SIZE)
        return st->fmc_inverted_rom;
    return NULL;
}

// The overlay itself is the shared trip-wire (m68k_board_overlay.h): while
// armed the $40000000 ROM window is its trigger device, so the first genuine
// ROM access clears the overlay (real OSS behaviour); once cleared the whole
// window is host-backed read-only pages (the ROM image mirrored every
// rom_size) so the SoA fast path serves ROM fetches.  Leaving the device in
// place taxed EVERY ROM access with a per-byte function-call dispatch, and
// Mac OS runs QuickDraw out of ROM: measured on Marathon gameplay, 45% of all
// accesses were ROM-bound slow-path, costing ~3.6x whole-machine throughput
// vs the IIcx.  RESET re-arms the trap.  The FMC ROM-invert POST window
// ($40008000-$4000FFFF) shows the inverted image through the same claim
// (iifx_fmc_image).

// ============================================================
// IIfx I/O dispatch — table-driven on the shared board_io engine
// ============================================================
//
// The OSS+FMC I/O map runs on the shared board_io engine (board_io.c).
// Straightforward device windows are device-rows, the FMC and RPU bus-error
// windows `.berr` rows (the engine reports the faulting address); the windows
// a (device, offset) row can't express are handler-rows (read_fn/write_fn) —
// the OSS serial-shift / extension registers and the BIU stub.  The
// one thing even a handler-row can't carry is the machine-ID register at the
// very top of the I/O space (above the $3FFFF mirror), so the read entry-points
// keep a tiny pre-check for it before delegating to the engine.

// --- Handler-rows -----------------------------------------------------------

// The handler rows are owner rows: the island's owner is the board
// (board_io_set_owner), and each handler gets its window-relative offset.

// BIU ($18000): reads 0, writes ignored.
static uint8_t iifx_io_biu_read(void *owner, uint32_t win_off, uint32_t addr) {
    (void)owner, (void)win_off, (void)addr;
    return 0;
}
static void iifx_io_biu_write(void *owner, uint32_t win_off, uint32_t addr, uint8_t value) {
    (void)owner, (void)win_off, (void)addr, (void)value;
}

// OSS extension / serial-shift register ($1c000-$1ffff).  Offset 0 is a 16-bit
// right-shifting serial register (POST phase $8F: writes insert at bit 15,
// reads take bit 0 and shift right); the rest is a plain R/W backing array.
static uint8_t ossext_read(iifx_state_t *st, uint32_t win_off, bool peek) {
    if (win_off == IO_OSS_EXT_SHIFT - IO_OSS_EXT_START) {
        uint8_t v = (uint8_t)(st->oss_ext_shift & 1u);
        if (!peek)
            st->oss_ext_shift >>= 1;
        return v;
    }
    return st->oss_ext[win_off];
}
static uint8_t iifx_io_ossext_read(void *owner, uint32_t win_off, uint32_t addr) {
    (void)addr;
    return ossext_read(owner, win_off, false);
}
static uint8_t iifx_io_ossext_peek(void *owner, uint32_t win_off, uint32_t addr) {
    (void)addr;
    return ossext_read(owner, win_off, true);
}
static void iifx_io_ossext_write(void *owner, uint32_t win_off, uint32_t addr, uint8_t value) {
    (void)addr;
    iifx_state_t *st = owner;
    if (win_off == IO_OSS_EXT_SHIFT - IO_OSS_EXT_START) {
        st->oss_ext_shift = (uint16_t)((st->oss_ext_shift >> 1) | ((value & 1u) << 15));
        return;
    }
    st->oss_ext[win_off] = value;
}

// --- The IIfx I/O window table ----------------------------------------------
// Ordered; RPU-probe precedes OSS-ext (it is a sub-window).  Device-rows route
// to the engine's (handle, iface) slots; handler-rows carry read_fn/write_fn
// (device field unused).  Penalties + decode are the prior dispatcher verbatim.
//   base           end                device              penalty              xform              rd  wr
//   read_fn/write_fn                       name
static const board_io_range_t iifx_io_ranges_tbl[] = {
    MAC_IO_ROW_VIA1,
    {IO_SCC_IOP, IO_SCC_IOP_END, BOARD_DEV_SCC_IOP, IIFX_IOP_IO_PENALTY, BOARD_IO_REG, NULL, NULL, "scc_iop",
      .reg_shift = 1, .reg_mask = 0x1F},
    // The SCSI DMA wrapper (iifx_scsi_dma.c): its register is the window offset
    {IO_SCSI_DMA, IO_SCSI_DMA_END, IIFX_DEV_SCSI_DMA, IIFX_SCSI_IO_PENALTY, BOARD_IO_REG, NULL, NULL, "scsi_dma",
      .reg_mask = 0x1FFF},
    {IO_SCSI_REG, IO_SCSI_REG_END, BOARD_DEV_SCSI, IIFX_SCSI_IO_PENALTY, BOARD_IO_REG, NULL, NULL, "scsi_reg",
      .reg_shift = 4, .reg_mask = 7},
    // The two pseudo-DMA windows: a /DACK read cycle in one, a /DACK write
    // cycle in the other.
    {IO_SCSI_DRQ_R, IO_SCSI_DRQ_R_END, BOARD_DEV_SCSI, IIFX_SCSI_IO_PENALTY, BOARD_IO_DACK, NULL, NULL, "scsi_drq_r",
      .dir = BOARD_IO_DIR_READ},
    {IO_SCSI_DRQ_W, IO_SCSI_DRQ_W_END, BOARD_DEV_SCSI, IIFX_SCSI_IO_PENALTY, BOARD_IO_DACK, NULL, NULL, "scsi_drq_w",
      .dir = BOARD_IO_DIR_WRITE},
    {IO_ASC, IO_ASC_END, BOARD_DEV_ASC, IIFX_ASC_IO_PENALTY, BOARD_IO_REG, NULL, NULL, "asc", .reg_mask = 0xFFF},
    {IO_SWIM_IOP, IO_SWIM_IOP_END, BOARD_DEV_SWIM_IOP, IIFX_IOP_IO_PENALTY, BOARD_IO_REG, NULL, NULL, "swim_iop",
      .reg_shift = 1, .reg_mask = 0x1F},
    {IO_BIU, IO_BIU_END, BOARD_DEV_VIA1, IIFX_BIU_IO_PENALTY, BOARD_IO_NORMAL, NULL, NULL, "biu",
      .read_at = iifx_io_biu_read, .write_at = iifx_io_biu_write},
    {IO_OSS, IO_OSS_END, BOARD_DEV_OSS, IIFX_OSS_IO_PENALTY, BOARD_IO_REG, NULL, NULL, "oss", .reg_mask = 0x1FFF},
    // FMC ($24000) + RPU-probe ($1e000): no chip present -- the engine
    // bus-errors like the real BIU30 does when the parity controller / RPU
    // is absent, reporting the address.  The two windows charge nothing on
    // purpose: the cycle is aborted, so there is no turnaround to pay for.
    {IO_RPU_PROBE, IO_RPU_PROBE_END, 0, 0, BOARD_IO_NORMAL, NULL, NULL, "rpu_probe", .berr = 1},
    {IO_OSS_EXT_START, IO_OSS_EXT_END, BOARD_DEV_VIA1, IIFX_OSS_IO_PENALTY, BOARD_IO_NORMAL, NULL, NULL, "oss_ext",
      .read_at = iifx_io_ossext_read, .write_at = iifx_io_ossext_write, .peek_at = iifx_io_ossext_peek},
    {IO_FMC_BERR, IO_FMC_BERR_END, 0, 0, BOARD_IO_NORMAL, NULL, NULL, "fmc_berr", .berr = 1},
    {0}, // sentinel
};

// Bind the chips the island decodes, the board's peers, and install the IIfx
// table.
static void iifx_io_bind(board_io_t *io, config_t *cfg, iifx_state_t *st, const m68k_board_desc_t *desc) {
    m68k_board_io_install(io, cfg, desc);
    board_io_set_owner(io, st); // the handler rows' context
    board_io_bind_port(io, BOARD_DEV_VIA1, st->core.via1, &via_reg_port);
    board_io_bind_port(io, BOARD_DEV_SCC_IOP, st->scc_iop, &iop_host_port);
    board_io_bind_port(io, BOARD_DEV_SCSI, st->scsi, &ncr5380_reg_port);
    board_io_bind_port(io, IIFX_DEV_SCSI_DMA, st->dma, &iifx_scsi_dma_reg_port);
    board_io_bind_port(io, BOARD_DEV_ASC, st->asc, &asc_reg_port);
    board_io_bind_port(io, BOARD_DEV_SWIM_IOP, st->swim_iop, &iop_host_port);
    board_io_bind_port(io, BOARD_DEV_OSS, st->oss, &oss_reg_port);
}

// Recomputes the CPU IPL from OSS state.  This and the receivers below are
// the board's: their context is the board.
static void iifx_oss_irq_changed(void *context, uint32_t word) {
    (void)word;
    iifx_state_t *st = context;
    config_t *cfg = st->cfg;
    cpu_set_ipl(cfg->cpu, oss_highest_ipl(st->oss));
    cpu_reschedule(cfg->scheduler);
}

// Handles OSS ROM-control and power-off writes.  Bit 7 is the power-off
// signal; other bits are general-purpose status the ROM stores here.
// The main ROM overlay at $0-$7FFFF is dropped automatically by the
// first read from the $4xxxxxxx ROM region.
//
// Bit 3 of OSS_ROM_CTRL drives an FMC test mode used by phase $90 of
// POST.  See the model + algebraic walk above iifx_apply_fmc_rom_invert().
// Briefly: the first 0 → 1 transition of bit 3 after power-on sets an
// internal FMC "ROM-mirror invert" flag that makes reads from
// $40008000-$4000FFFF return the bitwise complement of the corresponding ROM
// bytes; the next write that clears bit 3 clears it until the next power-on.
static void iifx_oss_control(void *context, uint32_t word) {
    uint8_t value = (uint8_t)word;
    iifx_state_t *st = context;
    if (value & 0x80u) {
        LOG_OBJ(st->board_object, 2, "IIfx soft power-off (OSS ROM control bit 7)");
        system_power_off();
    }
    bool new_bit3 = (value & 0x08u) != 0;
    if (new_bit3 && !st->fmc_prev_bit3 && !st->fmc_invert_spent && !st->fmc_rom_invert) {
        // The first 0 → 1 transition since power-on: the invert comes on
        st->fmc_rom_invert = true;
        iifx_apply_fmc_rom_invert(st);
    } else if (!new_bit3 && st->fmc_rom_invert) {
        // Bit 3 cleared: the invert goes off, for good
        st->fmc_rom_invert = false;
        st->fmc_invert_spent = true;
        iifx_apply_fmc_rom_invert(st);
    }
    st->fmc_prev_bit3 = new_bit3;
}

// Routes an IOP host interrupt line to its OSS source.
static void iifx_scc_iop_irq(void *context, bool active) {
    iifx_state_t *st = context;
    oss_set_source(st->oss, IIFX_OSS_PSCC, active);
}

// Routes the ISM/SWIM IOP host interrupt line to OSS.
static void iifx_swim_iop_irq(void *context, bool active) {
    iifx_state_t *st = context;
    oss_set_source(st->oss, IIFX_OSS_PSWM, active);
}

// Routes the ASC interrupt output to OSS source 8 (OSSIntSound; level
// register $008 = OSSMskSnd, status bit 8 in OSSIntStat $202).  The ROM
// programs the source's level register to 2 — sound is CPU level 2 on
// every VIA2/RBV/OSS machine (MskSound).
static void iifx_asc_irq(void *context, bool active) {
    oss_set_source(((iifx_state_t *)context)->oss, IIFX_OSS_SOUND, active);
}

// The SCC's interrupt goes to its IOP, which routes it: to the host as PINT
// on the IOP's /HINT (OSS source PSCC) in bypass mode, to the 65C02 otherwise.
static void iifx_scc_irq(void *context, bool active) {
    iop_set_peripheral_irq(((iifx_state_t *)context)->scc_iop, active);
}

// VIA1 port A: the floppy head select
static void iifx_via1_pa(void *context, uint8_t output, uint8_t changed) {
    (void)changed;
    m68k_board_via1_head_sel(((iifx_state_t *)context)->floppy, output);
}

// VIA1 port B: the RTC
static void iifx_via1_pb(void *context, uint8_t output, uint8_t changed) {
    (void)changed;
    rtc_via1_pb_output(((iifx_state_t *)context)->core.rtc, output);
}

// Routes VIA1 aggregate interrupts through OSS source 11.
static void iifx_via1_irq(void *context, bool active) {
    iifx_state_t *st = context;
    oss_set_source(st->oss, IIFX_OSS_VIA1, active);
}

// The SCSI DMA wrapper's gated /INT (the 5380's /IRQ folded in) → OSS source 9
static void iifx_scsi_dma_int(void *context, bool active) {
    oss_set_source(((iifx_state_t *)context)->oss, IIFX_OSS_SCSI, active);
}

// Handles external machine IRQ requests such as NuBus slots.
// The NuBus slots' /NMRQ lines (card_slots_connect_irq) — the OSS is its own interrupt controller and
// aggregates the slots internally, so the umbrella edge is the chip's
// business (the MDU/RBV shape).  Slots $9..$E are OSS source bits 0..5.
//
// This used to go the long way round: nubus.c dispatched to the shared
// mac030_nubus_slot_irq_via_ipl, which converted the slot to a source mask
// and called back out through a family update_ipl hook into a three-line
// adapter here.  That indirection was the last survivor of nubus.c's old
// "non-VIA2 path"; the IIfx was the only machine still using it, so both
// hops and the vtable slot behind them are gone.
static void iifx_nubus_slot_irq(void *board, int slot, bool active) {
    int source = slot - 0x9;
    if (source < 0 || source > 5)
        return;
    oss_set_source_mask(((iifx_state_t *)board)->oss, (uint16_t)(1u << source), active);
}

// The frame tick (scheduler_frame): pulses the IIfx 60 Hz sources.
static void iifx_vbl(void *rx, uint32_t word) {
    (void)word;
    iifx_state_t *st = rx;
    via_pulse_c(st->core.via1, 0, 0); // VBL: CA1 low then high
    oss_set_source(st->oss, IIFX_OSS_60HZ, true);
    // (Per-IOP periodic state machines run via scheduler_new_cpu_event
    // from iop_swim.c / iop_scc.c — they don't need VBL ticks here.)
    nubus_tick_vbl(st->cfg);
}

// Initializes IIfx physical memory, ROM switching, I/O, and NuBus aliases.
static void iifx_memory_layout_init(iifx_state_t *st, struct nubus_decode *slots) {
    config_t *cfg = st->cfg;
    uint32_t ram_size = memory_ram_size(cfg->memory_map);
    uint8_t *ram_base = ram_native_pointer(cfg->memory_map, 0);

    // Installed RAM is one contiguous region at physical 0 that mirrors
    // itself throughout the 64 MB RAM decode window.  The boot ROM sizes
    // memory by probing down from the window top and reading where the
    // address wraps; with a bare linear map the probe reads unmapped $FF
    // instead of a wrap and POST stalls (4 and 8 MB stalled
    // while 16/32/64 MB happened to survive the descending probe).
    //
    // Unlike the two-bank MDU machines (iici.c, iisi.c) there is no second
    // decode window at $04000000: modelling one regressed the 32 MB case,
    // which the ROM sizes correctly as a single contiguous 32 MB region.
    // RAM larger than the decode window still maps in full (the ROM's
    // descending probe walks above the window), so the span is the larger.
    uint32_t span = ram_size > IIFX_RAM_WINDOW ? ram_size : IIFX_RAM_WINDOW;
    ram_banks_claim(cfg->memory_map, &st->ram, 0, span, "RAM");
    ram_banks_decode(&st->ram, &(ram_window_t){0, span, ram_base, ram_size}, 1); // the strapped decode, once

    // The overlay and its trip-wire over the ROM window ("ROM switch"):
    // while armed the window is the trigger device, once dropped the ROM
    // image mirrored every rom_size (m68k_board_overlay_claim).
    m68k_board_overlay_init(&st->overlay, cfg, st, IIFX_ROM_START, IIFX_ROM_END, "IIfx");
    st->overlay.aperture_image = iifx_fmc_image;
    m68k_board_overlay_claim(&st->overlay);

    // The I/O space through the shared engine (its board_io_t is bound
    // below, once the device interfaces are cached), and its last page, the
    // CPU-ID register page ($A55A000D at $5FFFFFFC: the IIfx's machine ID).
    board_io_fill_interface(&st->io_interface);
    memory_map_add(cfg->memory_map, IIFX_IO_BASE, CPUID_PAGE_BASE - IIFX_IO_BASE, "I/O", &st->io_interface,
                   &st->iifx_io);
    cpuid_page_install(&st->cpuid, cfg->memory_map, IIFX_CPUID_VALUE);

    // The Mode-24 slot windows above installed RAM, which machine.nubus
    // decodes (as on the IIcx: iicx.c).
    nubus_decode_claim_mode24(slots, memory_ram_size(cfg->memory_map));

    m68k_board_overlay_arm(&st->overlay);
}

// The board's share of its /RESET net: the overlay re-arms, and both IOPs
// are on the net (iop_reset cites the F19 theory of operation); the other
// devices on it are reset by their own classes.  The 68030 PMMU is inside
// the CPU, not on the net.
static void iifx_board_reset(void *self) {
    iifx_state_t *st = self;
    m68k_board_overlay_arm(&st->overlay);
    iop_reset(st->scc_iop);
    iop_reset(st->swim_iop);
}

// The board's power-on: the chips it has no /RESET source for are powered up
// into the state their constructors give them -- both IOPs (65C02 in reset,
// RAM blank; the ROM downloads their firmware again) and the FMC's
// ROM-invert flip-flop.  The OSS, the ASC and the SCSI DMA wrapper are
// powered on by their own classes.
static void iifx_board_power_on(void *self) {
    iifx_state_t *st = self;
    iop_power_on(st->scc_iop);
    iop_power_on(st->swim_iop);
    if (st->fmc_rom_invert) {
        st->fmc_rom_invert = false; // "initially false at reset"
        iifx_apply_fmc_rom_invert(st);
    }
    st->fmc_prev_bit3 = false;
    st->fmc_invert_spent = false;
}

// Slot table for the six-slot IIfx NuBus cage.
static const nubus_slot_decl_t iifx_slots[] = {
    {.slot = 0x9, .kind = NUBUS_SLOT_SOCKET, .default_card = "mdc_8_24", .label = "NuBus slot 1", .fill_order = 1},
    {.slot = 0xA, .kind = NUBUS_SLOT_SOCKET, .label = "NuBus slot 2", .fill_order = 2},
    {.slot = 0xB, .kind = NUBUS_SLOT_SOCKET, .label = "NuBus slot 3", .fill_order = 3},
    {.slot = 0xC, .kind = NUBUS_SLOT_SOCKET, .label = "NuBus slot 4", .fill_order = 4},
    {.slot = 0xD, .kind = NUBUS_SLOT_SOCKET, .label = "NuBus slot 5", .fill_order = 5},
    {.slot = 0xE, .kind = NUBUS_SLOT_SOCKET, .label = "NuBus slot 6", .fill_order = 6},
    {0},
};

// The IIfx board descriptor: OSS+FMC hardware data, consumed
// at init by the shared helpers.  ROM at $40000000; the 18-bit $40000 I/O
// mirror; the IIfx window table (device-rows + handler-rows); 0xFF on an
// unmapped read.
static const m68k_board_desc_t iifx_board_desc = {
    .chipset = "OSS+FMC",
    .rom_base = IIFX_ROM_START,
    .rom_end = IIFX_ROM_END,
    .io_ranges = iifx_io_ranges_tbl,
    .io_mirror_mask = IIFX_IO_MIRROR,
    .io_unmapped_read = 0xff,
    .bus_err_lo = NUBUS_BERR_LO,
    .bus_err_hi = NUBUS_BERR_HI,
    // RTxC: the PIC divides the 15.6672 MHz IOCLK to 3.6864 MHz for the SCC
    // (Apple, Macintosh IIfx theory of operation, the PIC's pin list)
    .scc_rtxc_hz = 3686400,
};

// Checkpoint blocks of the IIfx's own objects (checkpoint_blocks.h).

// The board's block: the FMC's overlay and ROM-invert flip-flops and the
// OSS-extension RAM with its shift register.  The board holds them; a
// restore re-derives none.
#define IIFX_BOARD_CP_FIELDS(OP, cp, st)                                                                               \
    CP_ARRAY(OP, cp, (st)->oss_ext);                                                                                   \
    CP_FIELD(OP, cp, (st)->oss_ext_shift);                                                                             \
    CP_FIELD(OP, cp, (st)->fmc_prev_bit3);                                                                             \
    CP_FIELD(OP, cp, (st)->fmc_invert_spent)

// Save the board's block (iifx_board_load reads the same fields).
static void iifx_board_save(void *self, checkpoint_t *cp) {
    iifx_state_t *st = self;
    CP_FIELD(system_write_checkpoint_data, cp, st->overlay.armed);
    CP_FIELD(system_write_checkpoint_data, cp, st->fmc_rom_invert);
    IIFX_BOARD_CP_FIELDS(system_write_checkpoint_data, cp, st);
}

// Load the board's block over the board as built, applying the overlay and
// the ROM invert to its own decode.
static void iifx_board_load(void *self, checkpoint_t *cp) {
    iifx_state_t *st = self;
    bool armed = true, invert = false;
    CP_FIELD(system_read_checkpoint_data, cp, armed);
    CP_FIELD(system_read_checkpoint_data, cp, invert);
    IIFX_BOARD_CP_FIELDS(system_read_checkpoint_data, cp, st);
    m68k_board_overlay_loaded(&st->overlay, armed);
    if (invert != st->fmc_rom_invert) {
        st->fmc_rom_invert = invert;
        iifx_apply_fmc_rom_invert(st);
    }
}

static const object_life_t iifx_board_life = {
    .save = iifx_board_save, .load = iifx_board_load, .power_on = iifx_board_power_on, .reset = iifx_board_reset};

// The board's state: made with its node, freed with it (the FMC's inverted
// ROM image with it).
static void *iifx_board_construct(struct object *self, const void *params, config_t *cfg) {
    (void)params;
    iifx_state_t *st = calloc(1, sizeof(*st));
    if (!st) {
        LOG_OBJ(self, 0, "Error: out of memory allocating the machine state for %s", cfg->machine->name);
        return NULL;
    }
    st->cfg = cfg;
    st->board_object = self;
    return st;
}

static void iifx_board_destroy(void *state, config_t *cfg) {
    iifx_state_t *st = state;
    (void)cfg;
    st->board_object = NULL; // the engine deletes the node
    free(st->fmc_inverted_rom);
    free(st);
}

static const object_build_ops_t iifx_board_build = {.construct = iifx_board_construct, .destroy = iifx_board_destroy};

static const class_desc_t iifx_board_class = {
    .build = &iifx_board_build,
    .name = "iifx_board",
    .doc = "The IIfx's FMC decoder: the ROM overlay and invert, the OSS-extension RAM, the machine-ID register",
    .life = &iifx_board_life,
};

// The machine's objects, in the order they are built (machine_build.h): the
// 68k core with VIA1 alone and no interrupt router -- the OSS routes, and its
// block holds the state -- then the board, the 5380 behind the OSS and the
// SWIM behind its IOP.
static void iifx_children(const void *params, struct object_emit *e) {
    const machine_build_params_t *p = params;
    // VIA1's machine-ID straps: PA7/PA6/PA5/PA4/PA2/PA1/PA0 = 1/1/0/1/0/1/1,
    // PA5 and PA2 tied low; its timers from the CPU clock exactly (the integer
    // divisor rounds, and on this family that is not negligible: 40 MHz
    // lands 0.12% fast)
    m68k_board_core_children_vias(e, p, &iifx_board_desc, M68K_CORE_NO_IRQ_ROUTER,
                                  &(m68k_core_vias_t){
                                      .via1_strap_low = {0x24, 0},
                                        .exact_clock = true
    });
    object_emit_child(e, "board", &iifx_board_class, NULL);
    // A board chip: machine.board.oss
    object_emit_child_at(e, "board", "oss", &oss_class, NULL);
    object_emit_with(e, "scsi", &scsi_class, &machine_scsi_build_ops, sizeof(machine_scsi_params_t),
                     &(machine_scsi_params_t){.ncr5380 = true});
    object_emit_child(e, "scsi_dma", &iifx_scsi_dma_class, NULL);
    int drives = p->floppies;
    object_emit_child(e, "floppy", floppy_class_for(FLOPPY_TYPE_SWIM),
                      &(floppy_params_t){.type = FLOPPY_TYPE_SWIM, .n_drives = drives});
    // The internal speaker takes the left channel
    object_emit_with(e, "sound", sound_class_named("asc"), &machine_asc_build_ops, sizeof(asc_params_t),
                     &(asc_params_t){.mix = ASC_MIX_CH_A});
    // The IIfx's ADB bus is bit-banged by the SWIM IOP firmware ($F032 in
    // iop-swim.bin), not by VIA1's shift register: slot-3 traffic on the SWIM
    // IOP calls adb_transact() directly
    object_emit_with(e, "scc_iop", &iop_scc_class, &machine_iop_build_ops, sizeof(machine_iop_params_t),
                     &(machine_iop_params_t){.kind = SccIopNum});
    object_emit_with(e, "swim_iop", &iop_swim_class, &machine_iop_build_ops, sizeof(machine_iop_params_t),
                     &(machine_iop_params_t){.kind = SwimIopNum, .adb = true});
    // The OSS board decodes slot space: machine.nubus holds the slots and
    // their cards
    object_emit_child(e, "nubus", &nubus_class, &(nubus_params_t){.slots = p->profile->nubus_slots, .opts = p->slots});
}

// The board's address decode once the machine's devices exist: the board's
// typed pointers to its peers -- the 68k core, the 5380 and its DMA wrapper,
// the SWIM, the ASC, the OSS (moved under the board) and the two IOPs -- the
// PMMU's strap, NuBus and the memory layout; the first step of the root's
// connect: the family keeps no state of its own.
static void iifx_setup(struct object *self, config_t *cfg) {
    iifx_state_t *st = machine_built_child(cfg, self, "board");
    m68k_board_core_construct(cfg, self, &st->core);
    st->scsi = machine_built_child(cfg, self, "scsi");
    st->floppy = machine_built_child(cfg, self, "floppy");
    st->asc = machine_built_child(cfg, self, "sound");
    st->oss = machine_built_child(cfg, self, "oss");
    st->scc_iop = machine_built_child(cfg, self, "scc_iop");
    st->swim_iop = machine_built_child(cfg, self, "swim_iop");
    st->dma = machine_built_child(cfg, self, "scsi_dma");
    iifx_scsi_dma_attach(st->dma, st->scsi); // the 5380 is its 53C80 cell
    // A board chip: machine.board.oss
    machine_node_move(oss_object(st->oss), st->board_object, NULL);

    // TT1 identity-maps NuBus space $F0-$FF for supervisor FCs from power-on
    m68k_board_strap_mmu(cfg, cfg->machine->ram_max, iifx_board_desc.rom_base, M68K_BOARD_TT1_NUBUS_SUPER);

    // Slot space is machine.nubus's claim
    iifx_memory_layout_init(st, machine_built_child(cfg, self, "nubus"));
    cfg->debugger = debug_init();
}

// The island's chips, the 68k core's wiring -- the SCC and VIA1 interrupts
// reach the OSS -- the OSS's own outputs, the sound block's and the 5380's
// interrupts (both 5380 outputs reach the SCSI DMA wrapper, which gates them
// onto OSS source 9), the IOPs' interrupts and the chips behind their bypass
// windows, the RTC on VIA1, and the cold-boot IRQ/IPL state.  Every receiver
// is the board's.
static void iifx_connect(struct object *self, config_t *cfg) {
    iifx_setup(self, cfg); // the family root keeps no state of its own
    iifx_state_t *st = machine_built_child(cfg, self, "board");
    iifx_io_bind(&st->iifx_io, cfg, st, &iifx_board_desc);
    board_io_validate(&st->iifx_io, cfg->machine->id);
    m68k_board_core_connect(cfg, &st->core,
                            &(m68k_board_wiring_t){.board = st,
                                                   .scc_irq = iifx_scc_irq,
                                                   .via1_pa = iifx_via1_pa,
                                                   .via1_pb = iifx_via1_pb,
                                                   .via1_sr = m68k_board_sr_ignored,
                                                   .via1_irq = iifx_via1_irq});
    pulse_connect(oss_changed(st->oss), iifx_oss_irq_changed, st);
    pulse_connect(oss_control(st->oss), iifx_oss_control, st);
    line_connect(asc_irq(st->asc), iifx_asc_irq, st, NULL); // sound IRQ → OSS source 8
    line_connect(ncr5380_irq_line(st->scsi), iifx_scsi_dma_chip_changed, st->dma, NULL);
    line_connect(ncr5380_drq_line(st->scsi), iifx_scsi_dma_chip_changed, st->dma, NULL);
    line_connect(iifx_scsi_dma_irq(st->dma), iifx_scsi_dma_int, st, NULL); // gated /INT → OSS source 9
    line_connect(iop_irq(st->scc_iop), iifx_scc_iop_irq, st, NULL);
    iop_set_bypass_port(st->scc_iop, &scc_reg_port, st->core.scc);
    line_connect(iop_irq(st->swim_iop), iifx_swim_iop_irq, st, NULL);
    iop_set_bypass_port(st->swim_iop, &floppy_reg_port, st->floppy);
    iop_swim_attach_drives(st->swim_iop, st->floppy); // the media its block requests reach
    machine_connect_rtc_via1(st->core.rtc, st->core.via1);
    card_slots_connect_irq(cfg, iifx_nubus_slot_irq, st); // slots $9-$E → OSS source bits 0-5
    pulse_connect(scheduler_frame(cfg->scheduler), iifx_vbl, st); // the frame tick
    machine_irq_cold_reset(cfg);
}

static const object_build_ops_t iifx_family = {.children = iifx_children, .connect = iifx_connect};

// Machine descriptor data.
static const uint32_t iifx_ram_options_kb[] = {4096, 8192, 16384, 32768, 65536, 131072, 0};

const hw_profile_t machine_iifx = {
    .name = "Macintosh IIfx",
    .id = "iifx",
    .menu_family = "Macintosh II",
    .menu_order = 7,

    .cpu_model = 68030,
    .freq = 40000000,
    .mmu_kind = MMU_68030_PMMU,

    .address_bits = 32,
    .ram_default = 0x800000,
    .ram_max = 0x8000000,
    .rom_size = 0x080000,

    .ram_options = iifx_ram_options_kb,
    .floppy_slots = mac_floppy_slots_2int,
    .storage = mac_storage_scsi_hd_bay,
    .default_storage = mac_default_storage_hd0_cd3,
    .appletalk = true,
    .cdrom_drive = &scsi_cd_drive_applecd_sc_plus,

    .nubus_slots = iifx_slots,

    .pram = &pram_defaults_iifx,
    .family = &iifx_family,
};
