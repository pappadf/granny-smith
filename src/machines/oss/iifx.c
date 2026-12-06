// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// iifx.c
// Macintosh IIfx machine implementation.

#include "appletalk.h"
#include "config_seed.h"
#include "m68k_board.h"
#include "m68k_board_overlay.h"
#include "mac_host_io.h"
#include "machine.h"
#include "machine_build.h"
#include "slot_tables.h"
#include "sound_surface.h"
#include "system_internal.h"

#include "adb.h"
#include "asc.h"
#include "checkpoint.h"
#include "checkpoint_machine.h"
#include "cpu.h"
#include "cpu_internal.h"
#include "debug.h"
#include "floppy.h"
#include "image.h"
#include "iop.h"
#include "log.h"
#include "machine_checkpoint.h"
#include "memory.h"
#include "mmu.h"
#include "nubus.h"
#include "oss.h"
#include "pram_defaults.h"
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

LOG_USE_CATEGORY_NAME("board");

// Top-level IIfx address-space constants.
#define IIFX_RAM_WINDOW 0x04000000UL // 64 MB RAM decode window (mirrors installed RAM)

#define IIFX_ROM_START 0x40000000UL
#define IIFX_ROM_END   0x50000000UL
#define IIFX_IO_BASE   0x50000000UL
#define IIFX_IO_SIZE   0x10000000UL

// IIfx I/O devices mirror through the canonical 0x50Fxxxxx island.
#define IIFX_IO_MIRROR 0x0003ffffUL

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

// I/O bus wait-state penalties.
#define IIFX_VIA_IO_PENALTY  16
#define IIFX_IOP_IO_PENALTY  2
#define IIFX_SCSI_IO_PENALTY 2
#define IIFX_ASC_IO_PENALTY  2
#define IIFX_OSS_IO_PENALTY  2
#define IIFX_BIU_IO_PENALTY  2 // a decoded window like any other: reads 0, writes drop, cycle completes

// IIfx SCSI DMA controller — Apple 343S0064-A "IIfx Custom SCSI DMA
// Controller, QFP-100".
//
// Register offsets are spaced by $10 and decoded from A[8:4]; the
// embedded NCR 53C80 cell occupies $000..$070 (one byte each on
// D[31:24]), and Apple's wrapper registers occupy $080..$1FF (32-bit).
#define SCSIDMA_DCTRL 0x080 // DMA control / status
#define SCSIDMA_DCNT  0x0c0 // DMA byte count
#define SCSIDMA_DADDR 0x100 // DMA address
#define SCSIDMA_DTIME 0x140 // Watchdog timer reload
#define SCSIDMA_FIFO  0x180 // FIFO register
// $080 bits (spec §4). Bit 4 is asymmetric: write=RESET_53C80 strobe,
// read=FIFO_BYTES_LEFT status. Bits 6/7/8/13 are read-only latches.
#define SCSIDMA_DMAEN   0x0001 // bit 0 (R/W): Apple bus-master DMA enable
#define SCSIDMA_INTREN  0x0002 // bit 1 (R/W): SCSI/DMA interrupt enable
#define SCSIDMA_TIMEEN  0x0004 // bit 2 (R/W): watchdog interrupt enable
#define SCSIDMA_HSKEN   0x0008 // bit 3 (R/W): HW-handshake / pseudo-DMA mode
#define SCSIDMA_RESET   0x0010 // bit 4 (W):  reset embedded 53C80 (strobe)
#define SCSIDMA_FIFONE  0x0010 // bit 4 (R):  FIFO not empty
#define SCSIDMA_TEST    0x0020 // bit 5 (R/W): FIFO loopback test mode
#define SCSIDMA_SCSIP   0x0040 // bit 6 (R):  53C80 IRQ or Apple DMA done
#define SCSIDMA_TIMEP   0x0080 // bit 7 (R):  watchdog timeout pending
#define SCSIDMA_DMABERR 0x0100 // bit 8 (R):  DMA halted by /BERR
#define SCSIDMA_ID0     0x0200 // bit 9 (R/W): auto-arb SCSI ID bit 0
#define SCSIDMA_ID1     0x0400 // bit 10 (R/W): auto-arb SCSI ID bit 1
#define SCSIDMA_ID2     0x0800 // bit 11 (R/W): auto-arb SCSI ID bit 2
#define SCSIDMA_ID_MASK 0x0E00 // bits 9..11
#define SCSIDMA_ARBEN   0x1000 // bit 12 (R/W): auto-arbitration enable
#define SCSIDMA_WONARB  0x2000 // bit 13 (R):  auto-arbitration won

// Mask of bits the kernel can store via writes to $080.
#define SCSIDMA_CTRL_WRITABLE                                                                                          \
    (SCSIDMA_DMAEN | SCSIDMA_INTREN | SCSIDMA_TIMEEN | SCSIDMA_HSKEN | SCSIDMA_TEST | SCSIDMA_ID_MASK | SCSIDMA_ARBEN)

// Per-machine IIfx runtime state.
// The SCSI DMA wrapper around the 5380 (machine.scsi_dma): its address
// counter, FIFO, watchdog and latches.
typedef struct iifx_scsi_dma {
    uint32_t ctrl;
    uint32_t count;
    uint32_t addr; // internal DMA Address Counter
    uint32_t addr_latch; // $100 CPU latch
    bool prev_mr_dma; // last-observed MR_DMA, for edge detect
    uint32_t watchdog_reload;
    uint32_t fifo_word;
    bool fifo_valid[4];
    unsigned fifo_count;
    bool active;
    bool done_latch;
    bool bus_error_latch;
    bool watchdog_irq_latch;
    bool wonarb_latch;
    bool tri_state_test;
    bool fifo_loopback_test;
} iifx_scsi_dma_t;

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

    // ── IIfx SCSI DMA controller state (Apple 343S0064-A spec) ──────
    //
    // Register-visible state ($080 / $0C0 / $100 / $140 / $180):
    //   ctrl              — sticky writable bits of $080
    //   count             — $0C0 byte count, auto-decrements per
    //                       SCSI-side byte (spec §5.1, §15.1)
    //   addr              — $100 current byte address, auto-increments
    //                       per SCSI-side byte (spec §5.2)
    //   watchdog_reload   — $140 stored reload value (spec §5.3)
    //   fifo_word         — $180 FIFO byte-router word (spec §13)
    //
    // FIFO byte-router: one 32-bit word + per-lane validity. Bytes
    // cross between the 53C80 data register and main memory through
    // these four lanes. dma_addr's two low bits select the active
    // lane on each side; refills/flushes align to longword
    // boundaries (spec §15, §16).
    //
    // Read-side latches (composed into $080 reads):
    //   done_latch         — bit 6: Apple DMA completed successfully
    //                        (OR'd with chip /IRQ for SCSIP)
    //   bus_error_latch    — bit 8: DMA halted by /BERR
    //   watchdog_irq_latch — bit 7: watchdog timeout pending
    //   wonarb_latch       — bit 13: auto-arb won
    //   tri_state_test     — $010 bit 6 stored (manufacturing mode)
    //   fifo_loopback_test — $080 bit 5 cached for fast checks
    //
    // Latch / counter split (ERS §6.1.1.1, §6.2.3.3, §6.5.1):
    //
    //   The chip has two physically distinct objects for the DMA
    //   address: an "initial-value-holding register" exposed at
    //   $100 (CPU latch, scsi_dma_addr_latch) AND an internal DMA
    //   Address Counter (scsi_dma_addr) that advances per byte
    //   transferred.  CPU reads of $100 return the live counter
    //   through the Address Readback Buffer.
    //
    //   The counter is reloaded from the latch on the rising edge
    //   (0 → 1) of MR_DMA — bit 1 of the 53C80 cell's Mode Register
    //   at offset $020 — **and only when the wrapper is actually
    //   in bus-master mode** ($080.DMAEN = 1).  Mac OS uses pseudo-
    //   DMA / iHSKEN: it also sets MR_DMA on the 53C80 (it's the
    //   same physical bit) but never touches the bus-master DMA
    //   registers ($100 / $0C0 / $080.DMAEN stays 0), so the
    //   counter-load semantics don't apply to its transfers.
    //   The DMAEN gate naturally restricts the chip-internal cur_addr
    //   behaviour to A/UX-driven bus-master transfers.
    //
    //   A 2026-05-26 byte-level trace audit observed that A/UX
    //   writes $100 = $2EBA00 byte-identically before every arm of
    //   the 10-arm exec-load, with no chip-bus signal (no $080 bit 4
    //   reset, no ARBEN cycling, no different $020 sequence)
    //   distinguishing arm 1 (must overwrite) from arms 2..10 (must
    //   advance), and concluded that this chip-faithful model alone
    //   cannot load libc1_s — that a "credit offset" derived from
    //   the CDB's LBA field was needed.  That conclusion was WRONG:
    //   the 343S0064-A engine cannot decode CDBs, and none is
    //   needed.  The distinguishing state lives on the 53C80 side
    //   of the wrapper, in scsi.c: the faithful scatter-gather READ
    //   (scsi_pop_data_in_byte keeps /REQ asserted so the driver
    //   re-arms a fresh $100 per SG segment) and the WRITE path
    //   (the bus-master engine supersedes the iHSKEN primer instead
    //   of force-completing data_out per segment).  With both in
    //   place, the driver programs a new $100 per segment and the
    //   chip simply loads it on the MR_DMA edge — libc1_s loads
    //   with no CDB inspection.  The temporary shim the audit
    //   spawned was verified inert and removed; see the note above
    //   iifx_scsidma_pump().
    struct iifx_scsi_dma *dma; // the SCSI DMA wrapper (machine.scsi_dma), its own object

    memory_interface_t io_interface;
    board_io_t iifx_io; // device context for the shared board_io engine

    config_t *cfg; // the machine the board is (its lifecycle's way back)
    struct object *board_object; // machine.board
} iifx_state_t;

// Returns the IIfx state for a config.
static inline iifx_state_t *iifx_st(config_t *cfg) {
    return (iifx_state_t *)cfg->machine_context;
}

// Forward declarations for profile callbacks.
static void iifx_teardown(config_t *cfg);
static void iifx_bus_reset(config_t *cfg);
static void iifx_memory_layout_init(config_t *cfg);
static void iifx_nubus_slot_irq(config_t *cfg, int slot, bool active);
static void iifx_trigger_vbl(config_t *cfg);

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
static void iifx_apply_fmc_rom_invert(config_t *cfg, bool enable) {
    iifx_state_t *st = iifx_st(cfg);
    uint32_t rom_size = cfg->machine->rom_size;
    if (rom_size == 0)
        return;
    uint8_t *rom_data = ram_native_pointer(cfg->memory_map, cfg->ram_size);
    if (!st->fmc_inverted_rom) {
        st->fmc_inverted_rom = malloc(rom_size);
        if (!st->fmc_inverted_rom) {
            // Returning silently is not neutral: iifx_oss_control has already
            // flipped its state bit, so the caller believes the invert was
            // applied while these pages still point at the plain ROM.  Phase
            // $90's comparison then fails and the ROM reports a bad logic
            // board -- a hardware fault the user cannot act on.  We still
            // cannot invert, but the log now says why the machine did that.
            LOG(0,
                "Error: out of memory building the %u-byte inverted ROM image; the phase-$90 invert "
                "cannot be applied and POST will report a logic-board fault",
                (unsigned)rom_size);
            return;
        }
        for (uint32_t i = 0; i < rom_size; i++)
            st->fmc_inverted_rom[i] = (uint8_t)~rom_data[i];
    }
    uint8_t *src = enable ? st->fmc_inverted_rom : rom_data;
    // Pages $40008000-$4000FFFF (8 pages × 4 KB = 32 KB) get repointed.
    uint32_t start_page = 0x40008000u >> MEM_PAGE_SHIFT;
    uint32_t end_page = 0x40010000u >> MEM_PAGE_SHIFT;
    for (uint32_t p = start_page; p < end_page; p++) {
        uint32_t guest = p << MEM_PAGE_SHIFT;
        uint8_t *host_ptr = src + ((guest - 0x40000000u) % rom_size);
        page_fill_68k(p, host_ptr, false);
    }
}

// RAM back at zero once the overlay drops: the same wrapped RAM mapping
// iifx_memory_layout_init installs (identical to a linear one while
// rom_size <= ram_size, but keep the two expressions in lock-step).
//
// The overlay itself is the shared trip-wire (m68k_board_overlay.h): while
// armed the $40000000 ROM window sits on its trigger device, so the first
// genuine ROM access clears the overlay (real OSS behaviour); once cleared
// the whole window becomes host-backed read-only pages (the ROM image
// mirrored every rom_size) so the SoA fast path serves ROM fetches.  Leaving
// the device in place taxed EVERY ROM access with a per-byte function-call
// dispatch, and Mac OS runs QuickDraw out of ROM: measured on Marathon
// gameplay, 45% of all accesses were ROM-bound slow-path, costing ~3.6x
// whole-machine throughput vs the IIcx.  RESET re-arms the trap.  The FMC
// ROM-invert POST window ($40008000-$4000FFFF) re-points its 8 pages after
// the drop through page_fill_68k.
static void iifx_overlay_map_ram(config_t *cfg) {
    uint32_t rom_pages = cfg->machine->rom_size >> MEM_PAGE_SHIFT;
    uint32_t ram_pages = cfg->ram_size >> MEM_PAGE_SHIFT;
    uint8_t *ram_base = ram_native_pointer(cfg->memory_map, 0);
    for (uint32_t p = 0; p < rom_pages && p < g_page_count; p++)
        page_fill_68k(p, ram_base + ((p % ram_pages) << MEM_PAGE_SHIFT), true);
}

// ============================================================================
// IIfx SCSI DMA controller — Apple 343S0064-A spec-compliant model
// ============================================================================
//
// The IIfx ships a custom QFP-100 SCSI controller built around an
// enhanced NCR 53C80 cell. Apple's wrapper adds bus-master DMA, a
// 32-bit FIFO byte-router, a watchdog, and auto-arbitration.
//
// Register layout (spec §2):
//   $000..$070  embedded 53C80 (8-bit on D[31:24]), passed through
//   $080        DMA control / status (32-bit)
//   $0C0        DMA byte count    (32-bit, auto-decrements per byte)
//   $100        DMA address       (32-bit, auto-increments per byte)
//   $140        Watchdog reload   (32-bit)
//   $180        FIFO              (32-bit, R/W only in loopback test)
//
// Three byte-transport modes coexist (spec §8):
//
//   (1) Slave / PIO. CPU pokes 5380 registers via $000..$070; chip
//       drives REQ/ACK and runs SCSI protocol directly.
//
//   (2) Hardware-handshake / pseudo-DMA. $080.HW_HANDSHAKE=1 + chip
//       MR_DMA=1 + Start-DMA-Send/Recv. CPU writes/reads $000 or
//       $060; wrapper blocks the bus cycle until the SCSI byte
//       handshake completes. No bus mastering.
//
//   (3) Apple direct DMA (bus-master). $080.DMAEN=1 + chip MR_DMA=1
//       + Start-DMA-Send/Recv. Wrapper transfers bytes between main
//       memory and the 53C80's data register through the FIFO
//       byte-router. dma_addr and dma_count advance per SCSI-side
//       byte, not per memory bus cycle (spec §15.1 "important").
//
// Bus-master byte-router (spec §13, §15, §16):
//
//   mem -> SCSI ("DMA Read"):
//     refill: read 1..4 bytes from RAM[dma_addr..] into FIFO lanes,
//             aligned to longword boundary (spec §15.1)
//     drain : pop FIFO[lane = dma_addr & 3], hand to chip via auto-
//             handshake; dma_addr++, dma_count--
//
//   SCSI -> mem ("DMA Write"):
//     accept: byte from chip lands in FIFO[lane = dma_addr & 3];
//             dma_addr++, dma_count--
//     flush : write back when FIFO full or count exhausted, at
//             address (dma_addr - fifo_count) (spec §16.2 / Apple
//             write example)
//
// On completion (dma_count == 0 and FIFO drained):
//   - done_latch <- true (composes into $080 bit 6)
//   - signal EOP to chip (chip latches end_of_dma -> /IRQ)
//   - /INT asserts if $080.SCSI_INT_EN
//
// Direction is inferred from the chip's bus phase: data_in implies
// the kernel armed Start-DMA-Initiator-Receive ($070), data_out
// implies Start-DMA-Send ($050). The kernel sets the chip's phase
// expectation via $030/$010 before writing the Start-DMA register
// (spec §11.2, §11.3).
//
// Pump trigger points:
//   - DRQ assertion from chip (chip has/wants a byte)
//   - Writes to ctrl/count/addr (post-arm state change)
//
// Memory access bypasses the CPU MMU: the chip is a bus master that
// drives the physical address bus directly. A/UX converts virtual
// buffer pointers via realvtop before programming sDADDR, so the
// value stored there is a physical address.

// Forward declarations.
static void iifx_scsidma_pump(config_t *cfg);
static void iifx_scsidma_update_int(config_t *cfg);

// (Removed: the A/UX "kernel-credit shim".  It decoded the SCSI READ/WRITE
// CDB LBA — which the real 343S0064-A DMA engine cannot see — to add a credit
// offset to the $100 latch, working around a missing chip behaviour.  With the
// faithful scatter-gather READ (scsi.c scsi_pop_data_in_byte keeps /REQ
// asserted so the driver re-arms each SG segment) and WRITE (scsi_signal_eop
// no longer force-completes data_out per segment; the bus-master engine
// supersedes the iHSKEN primer) paths in place, the driver programs a fresh
// $100 per segment and the chip simply loads it on the MR_DMA edge — no CDB
// inspection.  The shim was verified inert (0 credits applied across a full
// boot) before removal.)

// MR_DMA edge-load (ERS §6.5.1, §6.6.4): the DMA Address Counter is loaded
// from the $100 register on the rising edge of 53C80 MR_DMA (bit 1 of $020
// going 0 → 1) — i.e. the chip starts a DMA from the address the driver
// programmed.  We sample MR_DMA after every 53C80 register access.  Gated on
// DMAEN: Mac OS pseudo-DMA / iHSKEN also sets MR_DMA on the chip but doesn't
// arm the wrapper's bus-master engine, so the counter-load doesn't apply.
// The driver re-arms each scatter-gather segment by writing a fresh $100 and
// toggling MR_DMA, so each segment loads its own (possibly non-contiguous)
// address here — no CDB inspection needed.
static inline void iifx_scsidma_observe_mr_dma(iifx_state_t *st, scsi_t *scsi) {
    bool now = scsi_get_mr_dma(scsi);
    if (now && !st->dma->prev_mr_dma && (st->dma->ctrl & SCSIDMA_DMAEN))
        st->dma->addr = st->dma->addr_latch;
    st->dma->prev_mr_dma = now;
}

// ── FIFO state (spec §13) ──────────────────────────────────────────
static void scsidma_fifo_clear(iifx_state_t *st) {
    st->dma->fifo_count = 0;
    for (int i = 0; i < 4; i++)
        st->dma->fifo_valid[i] = false;
}

// ── Reset & completion ────────────────────────────────────────────
// Spec §6.2: "$080 bit 4 = 1" resets the embedded 53C80 cell only.
// Apple DMA registers (addr, count, watchdog, FIFO) are NOT touched
// by this strobe per spec, but in practice we also drop any pending
// engine state — the kernel's reset path issues this before re-arming
// from scratch, and not clearing the engine state would leave a
// stale active flag and FIFO content.
static void iifx_scsidma_reset_chip_only(config_t *cfg) {
    iifx_state_t *st = iifx_st(cfg);
    st->dma->active = false;
    st->dma->done_latch = false;
    st->dma->bus_error_latch = false;
    scsidma_fifo_clear(st);
}

// The SCSI DMA wrapper as construction leaves it: no transfer, no latches,
// every register zero.  A power cycle's half (iifx_power_on).
static void iifx_scsidma_power_on(config_t *cfg) {
    iifx_state_t *st = iifx_st(cfg);
    iifx_scsidma_reset_chip_only(cfg);
    st->dma->ctrl = 0;
    st->dma->count = 0;
    st->dma->addr = 0;
    st->dma->addr_latch = 0;
    st->dma->prev_mr_dma = false;
    st->dma->watchdog_reload = 0;
    st->dma->watchdog_irq_latch = false;
    st->dma->wonarb_latch = false;
    st->dma->tri_state_test = false;
    st->dma->fifo_loopback_test = false;
    iifx_scsidma_update_int(cfg);
}

// Successful Apple DMA completion (spec §17).
static void iifx_scsidma_finish_success(config_t *cfg) {
    iifx_state_t *st = iifx_st(cfg);
    st->dma->active = false;
    st->dma->done_latch = true;
    scsi_signal_eop(iifx_st(cfg)->scsi);
    iifx_scsidma_update_int(cfg);
}

// ── $080 read composition (spec §4.1) ─────────────────────────────
// Compose the read-side value of $080 from the sticky writable bits
// plus the read-only status latches and live status bits.
static uint32_t iifx_scsidma_read_ctrl_status(const iifx_state_t *st, scsi_t *scsi) {
    uint32_t v = st->dma->ctrl & SCSIDMA_CTRL_WRITABLE;
    if (st->dma->fifo_count != 0)
        v |= SCSIDMA_FIFONE;
    if (st->dma->done_latch || scsi_get_irq_active(scsi))
        v |= SCSIDMA_SCSIP;
    if (st->dma->watchdog_irq_latch)
        v |= SCSIDMA_TIMEP;
    if (st->dma->bus_error_latch)
        v |= SCSIDMA_DMABERR;
    if (st->dma->wonarb_latch)
        v |= SCSIDMA_WONARB;
    return v;
}

// ── $080 write (spec §4.2) ────────────────────────────────────────
// Store writable bits; if bit 4 strobed, reset embedded 53C80 only;
// if DMAEN cleared, abort active DMA; if ARBEN cleared, clear
// WONARB latch.
static void iifx_scsidma_write_ctrl(config_t *cfg, uint32_t data) {
    iifx_state_t *st = iifx_st(cfg);
    uint32_t prev = st->dma->ctrl;

    if (data & SCSIDMA_RESET)
        iifx_scsidma_reset_chip_only(cfg);

    st->dma->ctrl = data & SCSIDMA_CTRL_WRITABLE;
    st->dma->fifo_loopback_test = (st->dma->ctrl & SCSIDMA_TEST) != 0;

    if (!(st->dma->ctrl & SCSIDMA_DMAEN)) {
        st->dma->active = false;
        st->dma->done_latch = false;
        st->dma->bus_error_latch = false;
    }
    if (!(st->dma->ctrl & SCSIDMA_ARBEN))
        st->dma->wonarb_latch = false;

    // Auto-arbitration model (spec §21): the embedded 53C80 already
    // handles bus-free / BSY / ID-assertion mechanics under software
    // control. When ARBEN is set, treat the wrapper as having won
    // immediately — this matches the kernel's expectation of
    // "ARBEN=1 -> WONARB will be true on next read" without requiring
    // a separate state machine.
    if (st->dma->ctrl & SCSIDMA_ARBEN)
        st->dma->wonarb_latch = true;

    // INTREN rising edge with chip /IRQ already asserted: the wrapper's
    // IRQ output is level-sensitive through the enable gate. If the
    // chip /IRQ is high when the gate transitions 0->1, propagate.
    // (A/UX arms SDMA with INTREN=0, waits for chip EOP, then enables
    //  INTREN once the request is fully recorded.)
    bool intren_rising = !(prev & SCSIDMA_INTREN) && (st->dma->ctrl & SCSIDMA_INTREN);
    bool timeen_rising = !(prev & SCSIDMA_TIMEEN) && (st->dma->ctrl & SCSIDMA_TIMEEN);
    (void)intren_rising;
    (void)timeen_rising;

    iifx_scsidma_update_int(cfg);
    iifx_scsidma_pump(cfg);
}

// ── IRQ aggregation (spec §20, A/UX-compatible) ───────────────────
//
// Spec §20 composes /INT from:
//   (SCSI_INT_EN && (53C80 /IRQ || dma_done || dma_bus_err || wonarb))
//     || (WD_INT_EN && watchdog_timeout)
//
// But A/UX's scsiirq cleanup only reads $070 to ack the chip's /IRQ;
// it does NOT clear DMAEN between consecutive transfers (scsi_in just
// reasserts DMAEN+TIMEEN on the next arm). Per the spec's recommended
// `write_dma_control`, the wrapper's done/bus_err latches only clear
// when DMAEN is dropped — so including them in the live /INT gate
// would keep /INT asserted forever after the first completion,
// causing infinite scsiirq re-entry.
//
// Resolution: the latches still compose into $080 reads (so polling
// software can observe them), but the gated /INT output is driven by
// the chip's level-sensitive /IRQ line only. A/UX clears /IRQ via the
// $070 read in scsiirq — that's what releases the wrapper's gate.
// The result is functionally what the kernel expects and what the
// pre-rewrite heuristic model already did; the latches give the spec
// model its register-visible behaviour without driving a redundant
// IRQ source.
static void iifx_scsidma_update_int(config_t *cfg) {
    iifx_state_t *st = iifx_st(cfg);
    bool scsi_side = scsi_get_irq_active(iifx_st(cfg)->scsi);
    bool wd_side = st->dma->watchdog_irq_latch;
    bool asserted = ((st->dma->ctrl & SCSIDMA_INTREN) && scsi_side) || ((st->dma->ctrl & SCSIDMA_TIMEEN) && wd_side);
    if (st->oss)
        oss_set_source(st->oss, IIFX_OSS_SCSI, asserted);
}

// ── Register access ───────────────────────────────────────────────
//
// Reads one SCSI DMA register byte. Offsets $000..$070 forward to
// the embedded 53C80; $080..$1FF are wrapper-local.  An inspection (`peek`)
// reads the same value and clears no latch.
static uint8_t iifx_scsidma_read_uint8(config_t *cfg, uint32_t offset, bool peek) {
    iifx_state_t *st = iifx_st(cfg);
    uint32_t off = offset & 0x1fff;

    if (off < 0x80) {
        uint8_t v = ncr5380_reg_read(iifx_st(cfg)->scsi, off >> 4, peek);
        // Reading $070 clears the 53C80 IRQ latch (spec §6.4 / §20).
        // Re-evaluate the wrapper's gated /INT output.
        if ((off & 0xf0) == 0x70 && !peek)
            iifx_scsidma_update_int(cfg);
        return v;
    }
    if (off >= SCSIDMA_DCTRL && off < SCSIDMA_DCTRL + 4) {
        uint32_t v = iifx_scsidma_read_ctrl_status(st, iifx_st(cfg)->scsi);
        return be_lane8(v, off);
    }
    if (off >= SCSIDMA_DCNT && off < SCSIDMA_DCNT + 4)
        return be_lane8(st->dma->count, off);
    if (off >= SCSIDMA_DADDR && off < SCSIDMA_DADDR + 4)
        return be_lane8(st->dma->addr, off);
    if (off >= SCSIDMA_DTIME && off < SCSIDMA_DTIME + 4) {
        // Reading $140 clears the watchdog IRQ latch (spec §19.3).
        uint8_t v = be_lane8(st->dma->watchdog_reload, off);
        if ((off & 3) == 3 && st->dma->watchdog_irq_latch && !peek) {
            st->dma->watchdog_irq_latch = false;
            iifx_scsidma_update_int(cfg);
        }
        return v;
    }
    if (off >= SCSIDMA_FIFO && off < SCSIDMA_FIFO + 4)
        return be_lane8(st->dma->fifo_word, off);
    return 0;
}

// Writes one SCSI DMA register byte.
static void iifx_scsidma_write_uint8(config_t *cfg, uint32_t offset, uint8_t value) {
    iifx_state_t *st = iifx_st(cfg);
    uint32_t off = offset & 0x1fff;

    // Per-register PC trace for the SCSI-DMA discriminator investigation.
    // One line per interesting wrapper-register write, with the CPU PC at
    // issue time.  $0C0/$100 emit only on the final byte so the assembled
    // 32-bit value appears; $020/$050/$070 are byte-wide registers.
    //
    // Gated on the `board` log category at level 9, not on GS_IIFX_SHIM_TRACE.
    // `log.set board 9` turns it on, `file=` can redirect it, and it is
    // visible in the object model -- none of which an env var offered.  Unlike
    // the other env-var overrides this replaced, this one only ever produced
    // output and never changed emulated behaviour.
    if (log_would_log(log_local_category(), 9)) {
        unsigned long long ic = (unsigned long long)cpu_instr_count();
        if (off == 0x020 || off == 0x050 || off == 0x070) {
            LOG(9, "REG W i=%llu $%03x = $%02x  pc=$%08x  ctrl=$%08x cur=$%08x", ic, off, value, cpu_get_pc(cfg->cpu),
                st->dma->ctrl, st->dma->addr);
        } else if ((off & 0xff0) == SCSIDMA_DCTRL && (off & 3) == 3) {
            uint32_t composed = st->dma->ctrl;
            be_lane8_set(&composed, off, value);
            LOG(9, "REG W i=%llu $080 = $%08x  pc=$%08x", ic, composed, cpu_get_pc(cfg->cpu));
        } else if ((off & 0xff0) == SCSIDMA_DCNT && (off & 3) == 3) {
            uint32_t composed = st->dma->count;
            be_lane8_set(&composed, off, value);
            LOG(9, "REG W i=%llu $0c0 = $%08x  pc=$%08x", ic, composed, cpu_get_pc(cfg->cpu));
        } else if ((off & 0xff0) == SCSIDMA_DADDR && (off & 3) == 3) {
            uint32_t composed = st->dma->addr_latch;
            be_lane8_set(&composed, off, value);
            LOG(9, "REG W i=%llu $100 = $%08x  pc=$%08x", ic, composed, cpu_get_pc(cfg->cpu));
        }
    }

    if (off < 0x80) {
        // Hardware-handshake write path: when HW_HANDSHAKE=1, byte
        // writes to the chip's ODR ($000..$00F) auto-handshake onto
        // the SCSI bus. Bypass the chip's pseudo-DMA primer-slot
        // gate (which is an A/UX-driver heuristic that would drop a
        // leading $00 byte). 5380 decodes (addr >> 4) & 7, so $00..$0F
        // all map to ODR; MOVE.L (A2)+,(scsi_data) decomposes into
        // four byte writes at offsets 0..3.
        if (off < 0x10 && (st->dma->ctrl & SCSIDMA_HSKEN)) {
            scsi_hsken_data_out_byte(iifx_st(cfg)->scsi, value);
            return;
        }
        // Track $010 bit 6 (TRI_STATE_TEST, spec §3.2 / §7.2).
        if ((off & 0xf0) == 0x10)
            st->dma->tri_state_test = (value & 0x40) != 0;
        // MR_DMA edge-load (ERS §6.5.1 / §6.7.2.3) MUST happen BEFORE
        // the write reaches scsi.c.  Reason: scsi.c's write_mr fires
        // a DRQ callback (via scsi_update_drq) when MR_DMA goes 0→1,
        // and that callback re-enters our pump (iifx_scsi_irq).  If
        // the counter hasn't yet been reloaded from $100, the pump
        // drains bytes to whatever stale cur_addr is left over from
        // the previous arm.  Predict the new MR_DMA value from the
        // write target + value before forwarding.
        if ((off & 0xf0) == 0x20) {
            bool prev = scsi_get_mr_dma(iifx_st(cfg)->scsi);
            bool now = (value & 0x02) != 0;
            if (now && !prev && (st->dma->ctrl & SCSIDMA_DMAEN))
                st->dma->addr = st->dma->addr_latch;
            st->dma->prev_mr_dma = now;
        }
        ncr5380_reg_write(iifx_st(cfg)->scsi, off >> 4, value);
        // Writing $050 / $070 (Start DMA Send / Initiator Receive)
        // arms the chip's DMA mode; if Apple bus-master DMA is also
        // enabled, mark the engine active so the pump can run.
        if (((off & 0xf0) == 0x50 || (off & 0xf0) == 0x70) && (st->dma->ctrl & SCSIDMA_DMAEN))
            st->dma->active = true;
        // Re-sample MR_DMA for non-MR writes (e.g. RESET via $010
        // can clear MR_DMA chip-side).
        if ((off & 0xf0) != 0x20)
            iifx_scsidma_observe_mr_dma(st, iifx_st(cfg)->scsi);
        // Re-evaluate /INT (reset bit may have raised chip IRQ;
        // mode/start writes can also change chip state) and pump
        // any pending bytes.
        iifx_scsidma_update_int(cfg);
        iifx_scsidma_pump(cfg);
        return;
    }
    if (off >= SCSIDMA_DCTRL && off < SCSIDMA_DCTRL + 4) {
        // Compose the new 32-bit value over the STORED writable bits
        // (not the read-side status composition: FIFONE at bit 4
        // would collide with the RESET strobe semantics on write).
        // The kernel typically does a full MOVE.L; byte decomposition
        // is an artifact of our I/O dispatch, so we treat the cumulative
        // byte writes as overlays on the stored value.
        uint32_t composed = st->dma->ctrl;
        be_lane8_set(&composed, off, value);
        iifx_scsidma_write_ctrl(cfg, composed);
        return;
    }
    if (off >= SCSIDMA_DCNT && off < SCSIDMA_DCNT + 4) {
        // sDCNT — direct-access counter (ERS §6.6.3): CPU writes
        // load the counter, per-byte transfer decrements it.
        be_lane8_set(&st->dma->count, off, value);
        if ((off & 3) == 3) {
            scsidma_fifo_clear(st);
            if (st->dma->count != 0 && (st->dma->ctrl & SCSIDMA_DMAEN))
                st->dma->active = true;
        }
        iifx_scsidma_pump(cfg);
        return;
    }
    if (off >= SCSIDMA_DADDR && off < SCSIDMA_DADDR + 4) {
        // sDADDR — DMA Address Register (ERS §6.6.4): holds the DMA address.
        // The CPU programs it here; the counter loads it when DMA starts (the
        // MR_DMA 0→1 edge, iifx_scsidma_observe_mr_dma) and auto-increments per
        // byte during the transfer.  Reads of $100 return the live counter
        // (scsi_dma_addr).  The driver writes a fresh address per scatter-
        // gather segment, so each segment loads its own destination.
        be_lane8_set(&st->dma->addr_latch, off, value);
        if ((off & 3) == 3)
            scsidma_fifo_clear(st);
        iifx_scsidma_pump(cfg);
        return;
    }
    if (off >= SCSIDMA_DTIME && off < SCSIDMA_DTIME + 4) {
        be_lane8_set(&st->dma->watchdog_reload, off, value);
        // Writing $140 loads the watchdog counter and clears its IRQ
        // latch (spec §19.3). We don't actively tick the counter
        // (DMA bytes complete synchronously here, so the watchdog
        // would only matter across a true stall), but the latch
        // semantics matter for the kernel.
        if ((off & 3) == 3 && st->dma->watchdog_irq_latch) {
            st->dma->watchdog_irq_latch = false;
            iifx_scsidma_update_int(cfg);
        }
        return;
    }
    if (off >= SCSIDMA_FIFO && off < SCSIDMA_FIFO + 4) {
        // $180 writes are ignored unless FIFO loopback test mode is
        // active (spec §5.4 / §7.3).
        if (st->dma->fifo_loopback_test)
            be_lane8_set(&st->dma->fifo_word, off, value);
        return;
    }
}

// ── Bus-master pump (spec §15, §16) ───────────────────────────────
// Maps a DMA address counter value onto the bus address the hardware would
// actually drive.  Mac OS 7.6 runs the IIfx in 24-bit addressing mode, and a
// Memory Manager master pointer carries lock/purge/resource flags in its high
// byte — a locked handle reaches a driver as $80xxxxxx.  Real hardware drives
// only 24 address lines, so those flag bits never reach the DMA controller;
// strip them here too, exactly as swim_host_dma_ptr does for the SWIM IOP
// (see src/core/peripherals/iop_swim.c).  Without this the transfer lands outside
// RAM and the data silently goes nowhere.
static inline uint32_t iifx_scsidma_bus_addr(uint32_t addr) {
    if (g_mmu && g_mmu->enabled && TC_IS(g_mmu->tc) == 8)
        return addr & 0x00FFFFFFu;
    return addr;
}

//
// Walks the FIFO byte-router in whichever direction the chip phase
// implies. Refill/drain (mem -> SCSI) or accept/flush (SCSI -> mem).
// Bytes are moved one at a time through the FIFO lane addressed by
// (dma_addr & 3); dma_addr and dma_count advance per byte.
//
// Idempotent: if not armed, MR_DMA not set, count=0, or phase has no
// work, returns immediately. The chip-side helpers (push/pop) drive
// REQ/ACK / EOP / phase transitions internally; we re-check phase
// on each iteration so a phase change mid-burst cleanly exits.
static void iifx_scsidma_pump(config_t *cfg) {
    iifx_state_t *st = iifx_st(cfg);
    scsi_t *scsi = iifx_st(cfg)->scsi;

    // Engine runs whenever:
    //   - Apple DMA is enabled in $080
    //   - There are bytes left to move (count > 0 or FIFO not empty)
    //   - The 53C80 is in pseudo-DMA mode (MR_DMA set)
    // The kernel may write the register set in different orders;
    // the spec doesn't require a strict "Start-DMA" trigger to arm
    // the byte-router beyond these preconditions.
    if (!(st->dma->ctrl & SCSIDMA_DMAEN))
        return;
    if (st->dma->count == 0 && st->dma->fifo_count == 0)
        return;
    if (!scsi_get_mr_dma(scsi))
        return;
    // ERS §6.7.2.3: the chip starts DMA only after one of the
    // Start-DMA registers is written ($050 = Start DMA Send, $070
    // = Start DMA Initiator Receive).  Without this gate the pump
    // would drain bytes the moment MR_DMA is written — before the
    // kernel has finished the rest of its setup sequence — and the
    // resulting early EOP IRQ would race the kernel's sleep,
    // dropping the wakeup.  scsi_dma_active is set when $050/$070
    // is written with DMAEN already enabled (see SCSI register
    // write path) and cleared on RESET, DMAEN-clear, or EOP
    // completion.
    if (!st->dma->active)
        return;

    int phase = scsi_get_bus_phase(scsi);

    if (phase == scsi_data_in) {
        // SCSI -> mem. Direct byte-at-a-time transfer between chip
        // and RAM. The spec describes a 4-byte FIFO byte-router that
        // assembles longword bus cycles; its only externally visible
        // side effects are $080 bit 4 (FIFONE) and $180 (FIFO word),
        // both of which are zero / unread under A/UX's driver
        // pattern (transfers complete before the kernel inspects
        // them). The byte-router is therefore behaviourally
        // equivalent to a direct byte path for this caller.
        uint8_t byte;
        while (st->dma->count > 0 && scsi_pop_data_in_byte(scsi, &byte)) {
            memory_phys_write8(iifx_scsidma_bus_addr(st->dma->addr), byte);
            st->dma->addr++;
            st->dma->count--;
        }
    } else if (phase == scsi_data_out) {
        // mem -> SCSI. Direct byte path, same reasoning as data-in.
        while (st->dma->count > 0) {
            uint8_t byte = memory_phys_read8(iifx_scsidma_bus_addr(st->dma->addr));
            scsi_push_data_out_byte(scsi, byte);
            st->dma->addr++;
            st->dma->count--;
            if (scsi_get_bus_phase(scsi) != scsi_data_out)
                break;
        }
    } else {
        // Any other phase: the chip wouldn't be driving DRQ on real
        // hardware. Nothing to do.
        return;
    }

    // Completion: count exhausted and FIFO drained. Signal EOP and
    // latch the done bit.
    if (st->dma->count == 0 && st->dma->fifo_count == 0)
        iifx_scsidma_finish_success(cfg);
}

// ============================================================
// IIfx I/O dispatch — table-driven on the shared board_io engine
// ============================================================
//
// The OSS+FMC I/O map runs on the shared board_io engine (board_io.c).
// Straightforward device windows are device-rows, the FMC and RPU bus-error
// windows `.berr` rows (the engine reports the faulting address); the windows
// a (device, offset) row can't express are handler-rows (read_fn/write_fn) —
// the SCSI-DMA engine, the OSS serial-shift / extension registers, and the BIU stub.  The
// one thing even a handler-row can't carry is the machine-ID register at the
// very top of the I/O space (above the $3FFFF mirror), so the read entry-points
// keep a tiny pre-check for it before delegating to the engine.

// --- Handler-rows -----------------------------------------------------------

// SCSI-DMA engine ($08000).
static uint8_t iifx_io_scsidma_read(config_t *cfg, uint32_t win_off, uint32_t addr) {
    (void)win_off; // this window's handler decodes from addr itself
    return iifx_scsidma_read_uint8(cfg, (addr & IIFX_IO_MIRROR) - IO_SCSI_DMA, false);
}
static uint8_t iifx_io_scsidma_peek(config_t *cfg, uint32_t win_off, uint32_t addr) {
    (void)win_off;
    return iifx_scsidma_read_uint8(cfg, (addr & IIFX_IO_MIRROR) - IO_SCSI_DMA, true);
}
static void iifx_io_scsidma_write(config_t *cfg, uint32_t win_off, uint32_t addr, uint8_t value) {
    (void)win_off; // this window's handler decodes from addr itself
    iifx_scsidma_write_uint8(cfg, (addr & IIFX_IO_MIRROR) - IO_SCSI_DMA, value);
}

// BIU ($18000): reads 0, writes ignored.
static uint8_t iifx_io_biu_read(config_t *cfg, uint32_t win_off, uint32_t addr) {
    (void)win_off; // this window's handler decodes from addr itself
    (void)cfg;
    (void)addr;
    return 0;
}
static void iifx_io_biu_write(config_t *cfg, uint32_t win_off, uint32_t addr, uint8_t value) {
    (void)win_off; // this window's handler decodes from addr itself
    (void)cfg;
    (void)addr;
    (void)value;
}

// OSS extension / serial-shift register ($1c000-$1ffff).  Offset 0 is a 16-bit
// right-shifting serial register (POST phase $8F: writes insert at bit 15,
// reads take bit 0 and shift right); the rest is a plain R/W backing array.
static uint8_t ossext_read(config_t *cfg, uint32_t addr, bool peek) {
    iifx_state_t *st = iifx_st(cfg);
    uint32_t offset = addr & IIFX_IO_MIRROR;
    if (offset == IO_OSS_EXT_SHIFT) {
        uint8_t v = (uint8_t)(st->oss_ext_shift & 1u);
        if (!peek)
            st->oss_ext_shift >>= 1;
        return v;
    }
    return st->oss_ext[offset - IO_OSS_EXT_START];
}
static uint8_t iifx_io_ossext_read(config_t *cfg, uint32_t win_off, uint32_t addr) {
    (void)win_off; // this window's handler decodes from addr itself
    return ossext_read(cfg, addr, false);
}
static uint8_t iifx_io_ossext_peek(config_t *cfg, uint32_t win_off, uint32_t addr) {
    (void)win_off;
    return ossext_read(cfg, addr, true);
}
static void iifx_io_ossext_write(config_t *cfg, uint32_t win_off, uint32_t addr, uint8_t value) {
    (void)win_off; // this window's handler decodes from addr itself
    iifx_state_t *st = iifx_st(cfg);
    uint32_t offset = addr & IIFX_IO_MIRROR;
    if (offset == IO_OSS_EXT_SHIFT) {
        st->oss_ext_shift = (uint16_t)((st->oss_ext_shift >> 1) | ((value & 1u) << 15));
        return;
    }
    st->oss_ext[offset - IO_OSS_EXT_START] = value;
}

// --- The IIfx I/O window table ----------------------------------------------
// Ordered; RPU-probe precedes OSS-ext (it is a sub-window).  Device-rows route
// to the engine's (handle, iface) slots; handler-rows carry read_fn/write_fn
// (device field unused).  Penalties + decode are the prior dispatcher verbatim.
//   base           end                device              penalty              xform              rd  wr
//   read_fn/write_fn                       name
static const board_io_range_t iifx_io_ranges_tbl[] = {
    {IO_VIA1, IO_VIA1_END, BOARD_DEV_VIA1, IIFX_VIA_IO_PENALTY, BOARD_IO_REG, NULL, NULL, "via1", .esync = 1,
     .reg_shift = 9, .reg_mask = 15},
    {IO_SCC_IOP, IO_SCC_IOP_END, BOARD_DEV_SCC_IOP, IIFX_IOP_IO_PENALTY, BOARD_IO_REG, NULL, NULL, "scc_iop",
     .reg_shift = 1, .reg_mask = 0x1F},
    {IO_SCSI_DMA, IO_SCSI_DMA_END, BOARD_DEV_VIA1, IIFX_SCSI_IO_PENALTY, BOARD_IO_NORMAL, iifx_io_scsidma_read,
     iifx_io_scsidma_write, "scsi_dma", .peek_fn = iifx_io_scsidma_peek},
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
    {IO_BIU, IO_BIU_END, BOARD_DEV_VIA1, IIFX_BIU_IO_PENALTY, BOARD_IO_NORMAL, iifx_io_biu_read, iifx_io_biu_write,
     "biu"},
    {IO_OSS, IO_OSS_END, BOARD_DEV_OSS, IIFX_OSS_IO_PENALTY, BOARD_IO_REG, NULL, NULL, "oss", .reg_mask = 0x1FFF},
    // FMC ($24000) + RPU-probe ($1e000): no chip present -- the engine
    // bus-errors like the real BIU30 does when the parity controller / RPU
    // is absent, reporting the address.  The two windows charge nothing on
    // purpose: the cycle is aborted, so there is no turnaround to pay for.
    {IO_RPU_PROBE, IO_RPU_PROBE_END, 0, 0, BOARD_IO_NORMAL, NULL, NULL, "rpu_probe", .berr = 1},
    {IO_OSS_EXT_START, IO_OSS_EXT_END, BOARD_DEV_VIA1, IIFX_OSS_IO_PENALTY, BOARD_IO_NORMAL, iifx_io_ossext_read,
     iifx_io_ossext_write, "oss_ext", .peek_fn = iifx_io_ossext_peek},
    {IO_FMC_BERR, IO_FMC_BERR_END, 0, 0, BOARD_IO_NORMAL, NULL, NULL, "fmc_berr", .berr = 1},
    {0}, // sentinel
};

// Cache device handles/interfaces and install the IIfx table.  Call after the
// devices + their cached interfaces (st->*_iface) are up.
static void iifx_io_bind(board_io_t *io, config_t *cfg, iifx_state_t *st, const m68k_board_desc_t *desc) {
    m68k_board_io_install(io, cfg, desc);
    board_io_bind_port(io, BOARD_DEV_VIA1, iifx_st(cfg)->core.via1, &via_reg_port);
    board_io_bind_port(io, BOARD_DEV_SCC_IOP, st->scc_iop, &iop_host_port);
    board_io_bind_port(io, BOARD_DEV_SCSI, iifx_st(cfg)->scsi, &ncr5380_reg_port);
    board_io_bind_port(io, BOARD_DEV_ASC, st->asc, &asc_reg_port);
    board_io_bind_port(io, BOARD_DEV_SWIM_IOP, st->swim_iop, &iop_host_port);
    board_io_bind_port(io, BOARD_DEV_OSS, st->oss, &oss_reg_port);
}

// Read entry-points: the machine-ID register sits above the I/O mirror, so it
// is resolved here before delegating to the shared engine.  Writes have no such
// special case and use the engine directly (see the substrate registration).
static uint8_t iifx_io_read_uint8(void *ctx, uint32_t addr) {
    if (addr >= 0x0ffffffc) // machine-ID register at the top of the I/O space
        return be_lane8(0xa55a000d, addr);
    return board_io_read_uint8(ctx, addr);
}
static uint8_t iifx_io_peek_uint8(void *ctx, uint32_t addr) {
    if (addr >= 0x0ffffffc)
        return be_lane8(0xa55a000d, addr);
    return board_io_peek_uint8(ctx, addr); // wider peeks compose
}
static uint16_t iifx_io_read_uint16(void *ctx, uint32_t addr) {
    return (uint16_t)(((uint16_t)iifx_io_read_uint8(ctx, addr) << 8) | iifx_io_read_uint8(ctx, addr + 1));
}
static uint32_t iifx_io_read_uint32(void *ctx, uint32_t addr) {
    return ((uint32_t)iifx_io_read_uint16(ctx, addr) << 16) | iifx_io_read_uint16(ctx, addr + 2);
}

// Recomputes the CPU IPL from OSS state.
static void iifx_oss_irq_changed(void *context) {
    config_t *cfg = (config_t *)context;
    iifx_state_t *st = iifx_st(cfg);
    cfg->rt.irq = oss_pending(st->oss);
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
static void iifx_oss_control(void *context, uint8_t value) {
    config_t *cfg = (config_t *)context;
    iifx_state_t *st = iifx_st(cfg);
    if (value & 0x80u) {
        LOG(0, "IIfx soft power-off (OSS ROM control bit 7)");
        if (cfg->scheduler)
            scheduler_stop(cfg->scheduler);
    }
    bool new_bit3 = (value & 0x08u) != 0;
    if (new_bit3 && !st->fmc_prev_bit3 && !st->fmc_invert_spent && !st->fmc_rom_invert) {
        // The first 0 → 1 transition since power-on: the invert comes on
        st->fmc_rom_invert = true;
        iifx_apply_fmc_rom_invert(cfg, true);
    } else if (!new_bit3 && st->fmc_rom_invert) {
        // Bit 3 cleared: the invert goes off, for good
        st->fmc_rom_invert = false;
        st->fmc_invert_spent = true;
        iifx_apply_fmc_rom_invert(cfg, false);
    }
    st->fmc_prev_bit3 = new_bit3;
}

// Routes an IOP host interrupt line to its OSS source.
static void iifx_scc_iop_irq(void *context, bool active) {
    config_t *cfg = (config_t *)context;
    iifx_state_t *st = iifx_st(cfg);
    oss_set_source(st->oss, IIFX_OSS_PSCC, active);
}

// Routes the ISM/SWIM IOP host interrupt line to OSS.
static void iifx_swim_iop_irq(void *context, bool active) {
    config_t *cfg = (config_t *)context;
    iifx_state_t *st = iifx_st(cfg);
    oss_set_source(st->oss, IIFX_OSS_PSWM, active);
}

// Routes the ASC interrupt output to OSS source 8 (OSSIntSound; level
// register $008 = OSSMskSnd, status bit 8 in OSSIntStat $202).  The ROM
// programs the source's level register to 2 — sound is CPU level 2 on
// every VIA2/RBV/OSS machine (MskSound).
static void iifx_asc_irq(void *context, bool active) {
    config_t *cfg = (config_t *)context;
    iifx_state_t *st = iifx_st(cfg);
    if (st && st->oss)
        oss_set_source(st->oss, IIFX_OSS_SOUND, active);
}

// Routes a direct SCC interrupt to the SCC IOP OSS source.
static void iifx_scc_irq(void *context, bool active) {
    config_t *cfg = (config_t *)context;
    iifx_state_t *st = iifx_st(cfg);
    if (st && st->oss)
        oss_set_source(st->oss, IIFX_OSS_PSCC, active);
}

// Handles VIA1 output pins.
static void iifx_via1_output(void *context, uint8_t port, uint8_t output) {
    config_t *cfg = (config_t *)context;
    if (port == 0) {
        if (iifx_st(cfg)->floppy)
            floppy_set_sel_signal(iifx_st(cfg)->floppy, (output & 0x20) != 0);
        return;
    }
    rtc_via1_pb_output(iifx_st(cfg)->core.rtc, output);
}

// Ignores VIA1 shift-register output because ADB lives behind the ISM IOP.
static void iifx_via1_shift_out(void *context, uint8_t byte) {
    (void)context;
    (void)byte;
}

// Routes VIA1 aggregate interrupts through OSS source 11.
static void iifx_via1_irq(void *context, bool active) {
    config_t *cfg = (config_t *)context;
    iifx_state_t *st = iifx_st(cfg);
    oss_set_source(st->oss, IIFX_OSS_VIA1, active);
}

// Routes NCR 53C80 /IRQ and /DRQ from the chip to the IIfx-specific
// hardware around it.
//
//   /IRQ → composed into the wrapper's gated /INT (spec §20). Routed
//          to OSS source 9 (IIFX_OSS_SCSI) via iifx_scsidma_update_int,
//          which also folds in the wrapper's own latches
//          (done/bus-err/wonarb/watchdog).
//
//   /DRQ → drives the bus-master pump. On real hardware each DRQ pulse
//          handshakes one byte; we model that by calling the pump on
//          DRQ assertion, which drains as many bytes as it can in a
//          single pass (the chip-side emulator delivers buffer
//          contents in bulk, not one byte per REQ).
static void iifx_scsi_irq(void *context, bool level) {
    (void)level;
    config_t *cfg = (config_t *)context;
    iifx_state_t *st = iifx_st(cfg);
    if (!st || !st->oss)
        return;
    iifx_scsidma_update_int(cfg);
    if (line_get(ncr5380_drq_line(iifx_st(cfg)->scsi)))
        iifx_scsidma_pump(cfg);
}

// Handles external machine IRQ requests such as NuBus slots.
// substrate.nubus_slot_irq — the OSS is its own interrupt controller and
// aggregates the slots internally, so the umbrella edge is the chip's
// business (the MDU/RBV shape).  Slots $9..$E are OSS source bits 0..5.
//
// This used to go the long way round: nubus.c dispatched to the shared
// mac030_nubus_slot_irq_via_ipl, which converted the slot to a source mask
// and called back out through substrate.update_ipl into a three-line
// adapter here.  That indirection was the last survivor of nubus.c's old
// "non-VIA2 path"; the IIfx was the only machine still using it, so both
// hops and the vtable slot behind them are gone.
static void iifx_nubus_slot_irq(config_t *cfg, int slot, bool active) {
    int source = slot - 0x9;
    if (source < 0 || source > 5)
        return;
    iifx_state_t *st = iifx_st(cfg);
    if (!st || !st->oss)
        return;
    oss_set_source_mask(st->oss, (uint16_t)(1u << source), active);
}

// Pulses the IIfx 60 Hz sources.
static void iifx_trigger_vbl(config_t *cfg) {
    iifx_state_t *st = iifx_st(cfg);
    via_pulse_c(iifx_st(cfg)->core.via1, 0, 0); // VBL: CA1 low then high
    if (st && st->oss)
        oss_set_source(st->oss, IIFX_OSS_60HZ, true);
    // (Per-IOP periodic state machines run via scheduler_new_cpu_event
    // from iop_swim.c / iop_scc.c — they don't need VBL ticks here.)
    nubus_tick_vbl(cfg);
    image_tick_all(cfg);
}

// Initializes IIfx physical memory, ROM switching, I/O, and NuBus aliases.
static void iifx_memory_layout_init(config_t *cfg) {
    iifx_state_t *st = iifx_st(cfg);
    uint32_t ram_size = cfg->ram_size;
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
    memory_claim_host(cfg->memory_map, 0, ram_size > IIFX_RAM_WINDOW ? ram_size : IIFX_RAM_WINDOW, ram_base, ram_size,
                      true, 1, "RAM");

    // The overlay and its trip-wire over the ROM window ("ROM switch"):
    // while armed the window is the trigger device, once dropped the ROM
    // image mirrored every rom_size (m68k_board_overlay_claim).
    m68k_board_overlay_init(&st->overlay, cfg, IIFX_ROM_START, IIFX_ROM_END, iifx_overlay_map_ram, "IIfx");
    m68k_board_overlay_claim(&st->overlay);

    // Reads keep the machID pre-check (above the mirror) then delegate to the
    // shared engine; writes go straight to the engine.  ctx is the engine's
    // board_io_t (bound below, once the device interfaces are cached).
    st->io_interface = (memory_interface_t){
        .read_uint8 = iifx_io_read_uint8,
        .read_uint16 = iifx_io_read_uint16,
        .read_uint32 = iifx_io_read_uint32,
        .write_uint8 = board_io_write_uint8,
        .write_uint16 = board_io_write_uint16,
        .write_uint32 = board_io_write_uint32,
        .peek_uint8 = iifx_io_peek_uint8,
    };
    memory_map_add(cfg->memory_map, IIFX_IO_BASE, IIFX_IO_SIZE, "I/O", &st->io_interface, &st->iifx_io);

    // Project card host regions (VRAM/declaration ROMs) plus their Mode-24
    // slot aliases into the page table (shared helper; see iicx.c).
    memory_map_host_regions_fill(cfg->memory_map, page_set_68k_lazy, cfg->ram_size);

    m68k_board_overlay_arm(&st->overlay);
}

// Reasserts reset-time IIfx hardware state.
static void iifx_bus_reset(config_t *cfg) {
    iifx_state_t *st = iifx_st(cfg);
    m68k_board_overlay_arm(&st->overlay);
    system_reset_common_devices(cfg);
    // Both IOPs are on the net (iop_reset cites the F19 theory of operation).
    iop_reset(st->scc_iop);
    iop_reset(st->swim_iop);
    // The 68030 PMMU is inside the CPU and moved to cpu_hardware_reset.
}

// A power cycle's power-on-only half (machine_profile.h): the chips this
// board has no /RESET source for are powered up again into the state their
// constructors give them -- the OSS, both IOPs (65C02 in reset, RAM blank;
// the ROM downloads their firmware again), the ASC's Power On Clear and the
// FMC's ROM-invert flip-flop.
static void iifx_power_on(config_t *cfg) {
    iifx_state_t *st = iifx_st(cfg);
    iop_power_on(st->scc_iop);
    iop_power_on(st->swim_iop);
    oss_power_on(st->oss);
    asc_power_on(st->asc);
    iifx_scsidma_power_on(cfg);
    if (st->fmc_rom_invert) {
        st->fmc_rom_invert = false; // "initially false at reset"
        iifx_apply_fmc_rom_invert(cfg, false);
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
};

// Checkpoint parts of the IIfx's own (machine_parts.h).

// The SCSI DMA engine's registers, which live in the machine state: one
// list for the save and the restore (checkpoint.h, "Field lists").
#define IIFX_SCSI_DMA_CP_FIELDS(OP, cp, st)                                                                            \
    CP_FIELD(OP, cp, (st)->ctrl);                                                                                      \
    CP_FIELD(OP, cp, (st)->count);                                                                                     \
    CP_FIELD(OP, cp, (st)->addr);                                                                                      \
    CP_FIELD(OP, cp, (st)->watchdog_reload);                                                                           \
    CP_FIELD(OP, cp, (st)->fifo_word);                                                                                 \
    CP_FIELD(OP, cp, (st)->addr_latch);                                                                                \
    CP_FIELD(OP, cp, (st)->prev_mr_dma);                                                                               \
    CP_ARRAY(OP, cp, (st)->fifo_valid);                                                                                \
    CP_FIELD(OP, cp, (st)->fifo_count);                                                                                \
    CP_FIELD(OP, cp, (st)->active);                                                                                    \
    CP_FIELD(OP, cp, (st)->done_latch);                                                                                \
    CP_FIELD(OP, cp, (st)->bus_error_latch);                                                                           \
    CP_FIELD(OP, cp, (st)->watchdog_irq_latch);                                                                        \
    CP_FIELD(OP, cp, (st)->wonarb_latch);                                                                              \
    CP_FIELD(OP, cp, (st)->tri_state_test);                                                                            \
    CP_FIELD(OP, cp, (st)->fifo_loopback_test)

// Save the SCSI DMA engine's registers.
static void part_save_scsi_dma(void *obj, checkpoint_t *cp) {
    iifx_scsi_dma_t *st = obj;
    IIFX_SCSI_DMA_CP_FIELDS(system_write_checkpoint_data, cp, st);
}

// Load the SCSI DMA engine's registers.
static void part_load_scsi_dma(void *obj, checkpoint_t *cp) {
    iifx_scsi_dma_t *st = obj;
    IIFX_SCSI_DMA_CP_FIELDS(system_read_checkpoint_data, cp, st);
}

static const object_life_t iifx_scsi_dma_life = {.save = part_save_scsi_dma, .load = part_load_scsi_dma};

// Built by the engine (machine_build.h): the wrapper's registers at reset.
static void *iifx_scsi_dma_construct(struct object *self, const void *params, config_t *cfg) {
    (void)self;
    (void)params;
    (void)cfg;
    return calloc(1, sizeof(iifx_scsi_dma_t));
}
static void iifx_scsi_dma_destroy(void *state, config_t *cfg) {
    (void)cfg;
    free(state);
}
static const object_build_ops_t iifx_scsi_dma_build = {.construct = iifx_scsi_dma_construct,
                                                       .destroy = iifx_scsi_dma_destroy};

static const class_desc_t iifx_scsi_dma_class = {
    .build = &iifx_scsi_dma_build,
    .name = "iifx_scsi_dma",
    .doc = "The IIfx's SCSI DMA wrapper around the 5380: the address counter, the FIFO and the watchdog",
    .life = &iifx_scsi_dma_life,
};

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
    if (armed)
        m68k_board_overlay_arm(&st->overlay);
    else
        m68k_board_overlay_drop(&st->overlay);
    if (invert != st->fmc_rom_invert) {
        st->fmc_rom_invert = invert;
        iifx_apply_fmc_rom_invert(st->cfg, invert);
    }
}

static const object_life_t iifx_board_life = {.save = iifx_board_save, .load = iifx_board_load};

// The board's state is the family's (config_t.machine_context): made with
// its node, freed with it once the devices it holds are gone (iifx_teardown).
static void *iifx_board_construct(struct object *self, const void *params, config_t *cfg) {
    (void)params;
    iifx_state_t *st = calloc(1, sizeof(*st));
    if (!st) {
        LOG(0, "Error: out of memory allocating the machine state for %s", cfg->machine->name);
        return NULL;
    }
    st->cfg = cfg;
    st->board_object = self;
    cfg->machine_context = st;
    return st;
}

static void iifx_board_destroy(void *state, config_t *cfg) {
    iifx_state_t *st = state;
    st->board_object = NULL; // the engine deletes the node
    if (cfg->machine_context == st)
        cfg->machine_context = NULL;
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
    m68k_board_core_children(e, p, &iifx_board_desc, M68K_CORE_NO_IRQ_ROUTER);
    object_emit_child(e, "board", &iifx_board_class, NULL);
    // A board chip: machine.board.oss
    object_emit_child_at(e, "board", "oss", &oss_class, NULL);
    object_emit_with(e, "scsi", &scsi_class, &machine_scsi_build_ops, sizeof(machine_scsi_params_t),
                     &(machine_scsi_params_t){.ncr5380 = true});
    object_emit_child(e, "scsi_dma", &iifx_scsi_dma_class, NULL);
    int drives = p->opts->n_floppies >= 0 ? p->opts->n_floppies : profile_floppy_count(p->profile);
    object_emit_child(e, "floppy", floppy_class_for(FLOPPY_TYPE_SWIM),
                      &(floppy_params_t){.type = FLOPPY_TYPE_SWIM, .n_drives = drives});
    // The internal speaker takes the left channel
    object_emit_with(e, "sound", sound_class_named("asc"), &machine_asc_build_ops, sizeof(asc_params_t),
                     &(asc_params_t){.mix = ASC_MIX_CH_A});
    // The IIfx's ADB bus is bit-banged by the SWIM IOP firmware ($F032 in
    // iop-swim.bin), not by VIA1's shift register: slot-3 traffic on the SWIM
    // IOP calls adb_iop_transact() directly
    object_emit_with(e, "scc_iop", &iop_scc_class, &machine_iop_build_ops, sizeof(machine_iop_params_t),
                     &(machine_iop_params_t){.kind = SccIopNum});
    object_emit_with(e, "swim_iop", &iop_swim_class, &machine_iop_build_ops, sizeof(machine_iop_params_t),
                     &(machine_iop_params_t){.kind = SwimIopNum, .adb = true});
    // The OSS board decodes slot space: machine.nubus holds the slots and
    // their cards
    object_emit_child(e, "nubus", &nubus_class, &(nubus_params_t){.slots = p->profile->nubus_slots, .opts = p->opts});
}

// The board's own work once its devices exist: VIA1's straps, the ASC, the
// OSS, the two IOPs (the SWIM IOP drives ADB), the PMMU, NuBus and the
// memory layout.
static void *iifx_construct(struct object *self, const void *params, config_t *cfg) {
    (void)params;
    iifx_state_t *st = iifx_st(cfg);
    if (!st)
        return NULL;
    m68k_board_core_construct(cfg, self, &st->core);
    st->scsi = machine_built_child(cfg, self, "scsi");
    st->floppy = machine_built_child(cfg, self, "floppy");
    st->asc = machine_built_child(cfg, self, "sound");
    st->oss = machine_built_child(cfg, self, "oss");
    st->scc_iop = machine_built_child(cfg, self, "scc_iop");
    st->swim_iop = machine_built_child(cfg, self, "swim_iop");
    st->dma = machine_built_child(cfg, self, "scsi_dma");
    // A board chip: machine.board.oss
    machine_node_move(oss_object(st->oss), st->board_object, NULL);
    via_t *via1 = st->core.via1;
    // Exact-rational phi2: the integer divisor rounds, and on this substrate
    // that rounding is not negligible -- 40 MHz lands 0.12% fast.
    // via_set_exact_clock installs ticks = cycles x 783360/cpu_hz reduced,
    // which is what the PowerPC families already do.
    via_set_exact_clock(via1, cfg->machine->freq);

    via_input(via1, 0, 7, 1);
    via_input(via1, 0, 6, 1);
    via_input(via1, 0, 5, 0);
    via_input(via1, 0, 4, 1);
    via_input(via1, 0, 2, 0);
    via_input(via1, 0, 1, 1);
    via_input(via1, 0, 0, 1);
    via_input_c(via1, 0, 0, 1);
    via_input_c(via1, 0, 1, 1);
    via_input_c(via1, 1, 0, 1);
    via_input_c(via1, 1, 1, 1);

    // All device interfaces are cached — install the board's I/O window table
    // into the shared-engine context registered above.
    iifx_io_bind(&st->iifx_io, cfg, st, &iifx_board_desc);

    // TT1 identity-maps NuBus space $F0-$FF for supervisor FCs from power-on
    m68k_board_strap_mmu(cfg, cfg->machine->ram_max, iifx_board_desc.rom_base, M68K_BOARD_TT1_NUBUS_SUPER);

    // Slot space: the cards' windows, once the PMMU that resolves them exists
    nubus_map_slots(cfg);

    iifx_memory_layout_init(cfg);
    board_io_validate(&st->iifx_io, cfg->machine->id);
    cfg->debugger = debug_init();
    return st;
}

// The 68k core's wiring -- the SCC and VIA1 interrupts reach the OSS -- the
// OSS's own outputs, the sound block's and the 5380's interrupts (both 5380
// outputs reach the SCSI DMA wrapper, which gates them onto OSS source 9),
// the IOPs' interrupts and the chips behind their bypass windows, the RTC on
// VIA1, VIA1 re-driven once a restore has loaded everything, and the
// cold-boot IRQ/IPL state.
static void iifx_connect(struct object *self, config_t *cfg) {
    (void)self;
    iifx_state_t *st = iifx_st(cfg);
    checkpoint_t *checkpoint = machine_build_checkpoint();
    m68k_board_core_connect(cfg, &st->core,
                            &(m68k_board_wiring_t){.scc_irq = iifx_scc_irq,
                                                   .via1_output = iifx_via1_output,
                                                   .via1_shift_out = iifx_via1_shift_out,
                                                   .via1_irq = iifx_via1_irq});
    oss_connect(st->oss, iifx_oss_irq_changed, iifx_oss_control, cfg);
    asc_set_irq_handler(st->asc, iifx_asc_irq, cfg); // sound IRQ → OSS source 8
    line_connect(ncr5380_irq_line(st->scsi), iifx_scsi_irq, cfg, NULL);
    line_connect(ncr5380_drq_line(st->scsi), iifx_scsi_irq, cfg, NULL);
    iop_set_irq(st->scc_iop, iifx_scc_iop_irq, cfg);
    iop_set_bypass_port(st->scc_iop, &scc_reg_port, st->core.scc);
    iop_set_irq(st->swim_iop, iifx_swim_iop_irq, cfg);
    iop_set_bypass_port(st->swim_iop, &floppy_reg_port, st->floppy);
    rtc_set_via(st->core.rtc, st->core.via1);
    machine_part_redrive_vias(cfg, checkpoint, st->core.via1, NULL);
    machine_irq_cold_reset(cfg, checkpoint);
}

// What the engine did not build, before it destroys what it did.
static void iifx_teardown(config_t *cfg) {
    iifx_state_t *st = iifx_st(cfg);
    if (st) {
        free(st->fmc_inverted_rom);
        st->fmc_inverted_rom = NULL;
    }
}

static const object_build_ops_t iifx_build = {
    .children = iifx_children, .construct = iifx_construct, .connect = iifx_connect};

// Machine descriptor data.
static const uint32_t iifx_ram_options_kb[] = {4096, 8192, 16384, 32768, 65536, 131072, 0};

static const machine_substrate_t iifx_substrate = {
    .build = &iifx_build,
    .bus_reset = iifx_bus_reset,
    .power_on = iifx_power_on,
    .teardown = iifx_teardown,
    .seed = mac_seed_rtc_pram,
    .trigger_vbl = iifx_trigger_vbl,
    .nubus_slot_irq = iifx_nubus_slot_irq, // slots $9-$E → OSS source bits 0-5
    MAC_SUBSTRATE_HOST_IO,
    MAC_SUBSTRATE_MEDIA_STD,
};

const hw_profile_t machine_iifx = {
    .name = "Macintosh IIfx",
    .id = "iifx",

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
    .substrate = &iifx_substrate,
};
