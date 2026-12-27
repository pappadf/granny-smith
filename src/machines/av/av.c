// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// av.c
// The Cyclone/Tempest AV family (Quadra 840AV / Centris 660AV) —
// see av.h.  Implements the family lifecycle plus the pieces unique to this
// generation: the access-triggered ROM-at-zero overlay (no software overlay
// control exists), the YMCA 1-bit register file with the
// machine-ID straps, the CPU-ID register, the MUNI latches (with the 660AV
// bus-error probe behavior), and the family I/O island decode run on the
// shared board_io engine.

#include "av.h"
#include "appletalk.h"
#include "display_class.h" // display_role_ops_t
#include "regfile.h"

#include "cpuid_page.h"

#include "chip_classes.h"
#include "civic.h"
#include "cuda.h"
#include "dsp.h"
#include "enet.h"
#include "floppy.h"
#include "psc.h"
#include "singer.h"
#include "vdc.h"

#include "mmu040.h"

#include "adb.h"
#include "card_slots.h"
#include "checkpoint.h"
#include "chip_classes.h"
#include "cpu.h"
#include "debug.h"
#include "image.h"
#include "log.h"
#include "machine_build.h"
#include "machine_irq.h"
#include "memory.h"
#include "mmu.h"
#include "nubus.h"
#include "rtc.h"
#include "scc.h"
#include "scheduler.h"
#include "scsi.h"
#include "scsi_53c96.h"
#include "via.h"

#include <assert.h>
#include <stdlib.h>
#include <string.h>

LOG_CLASS(av_board);

// The island's register-port rows (board_io.h: BOARD_DEV_FAMILY + n), each
// bound to the chip it decodes -- the board's own for YMCA and MUNI.
#define AV_DEV(n)        ((board_dev_t)(BOARD_DEV_FAMILY + (n)))
#define AV_DEV_PSC_VIA2  AV_DEV(0)
#define AV_DEV_MAC_PROM  AV_DEV(1)
#define AV_DEV_MACE      AV_DEV(2)
#define AV_DEV_NEW_AGE   AV_DEV(3)
#define AV_DEV_CLOCK     AV_DEV(4)
#define AV_DEV_MUNI      AV_DEV(5)
#define AV_DEV_YMCA      AV_DEV(6)
#define AV_DEV_SEBASTIAN AV_DEV(7)
#define AV_DEV_PSC       AV_DEV(8)
#define AV_DEV_CIVIC     AV_DEV(9)

// ============================================================
// YMCA register file ($50F30400)
// ============================================================
// Every register is one bit wide, addressed as a longword with the value in
// bit 31 — i.e. bit 7 of the big-endian MSB byte lane.  The engine
// decomposes wider accesses into bytes, so only lane 0 of each longword
// carries data.  The machine-ID straps read the board's nibble; everything
// else is a latch that reads back (speed/width semantics are not modelled —
// even the ROM only knows fixed patterns).

static uint8_t av_ymca_read(void *board, unsigned reg, bool peek) {
    (void)peek; // reads have no side effects
    av_board_state_t *st = board;
    uint32_t off = reg & 0x3FFu; // island offset $30400 + $000..$3FF
    if ((off & 3) != 0)
        return 0; // only the MSB byte lane carries the bit
    uint32_t idx = off >> 2;
    if (idx >= AV_YMCA_REG_COUNT)
        return 0;
    // Straps CPUID0..3 ($38/$3C/$40/$44): nibble bit n in strap register n.
    if (idx >= AV_YMCA_CPUID0 && idx < AV_YMCA_CPUID0 + 4) {
        uint8_t bit = (uint8_t)((st->desc->strap_nibble >> (idx - AV_YMCA_CPUID0)) & 1);
        return (uint8_t)(bit << 7);
    }
    return (uint8_t)((st->ymca_regs[idx] & 1) << 7);
}

static void av_ymca_remap(av_board_state_t *st);

// The register index of bank `bank`'s bit `bit`: boundary A20..A26 are bits
// 0-6, the size code Sz0..Sz2 bits 7-9.
static inline uint32_t ymca_bank_reg(int bank, int bit) {
    return (AV_YMCA_BANK_BASE + (uint32_t)bank * AV_YMCA_BANK_STRIDE) / 4 + (uint32_t)bit;
}

static void av_ymca_write(void *board, unsigned reg, uint8_t value) {
    av_board_state_t *st = board;
    uint32_t off = reg & 0x3FFu;
    if ((off & 3) != 0)
        return;
    uint32_t idx = off >> 2;
    if (idx >= AV_YMCA_REG_COUNT)
        return;
    if (idx >= AV_YMCA_CPUID0 && idx < AV_YMCA_CPUID0 + 4)
        return; // straps are inputs
    st->ymca_regs[idx] = (uint8_t)((value >> 7) & 1);
    LOG(4, "YMCA write $%03X = %d (pc=%08X)", off, st->ymca_regs[idx], cpu_get_pc(st->cfg->cpu));
    // A bank's ten bits are written boundary first and Sz2 last (the ROM's
    // split and merge passes), so its last write moves the bank.
    for (int b = 0; b < AV_YMCA_BANK_COUNT; b++)
        if (idx == ymca_bank_reg(b, AV_YMCA_BDRY_BITS + AV_YMCA_SIZE_BITS - 1)) {
            av_ymca_remap(st);
            break;
        }
}

// The register file's port: the register is the window offset.
static const reg_port8_t av_ymca_port = {.read = av_ymca_read, .write = av_ymca_write};

// ============================================================
// MUNI ($50F30000)
// ============================================================
// Two latches: IntCntrl (+$00) and Control (+$08).  A 660AV without the
// NuBus adapter has no MUNI at all — reads AND writes of MUNI_Control must
// bus-error so the ROM's TestForMUNI clears MUNIExists (the speed-programming
// write in JumpIntoROM runs under a temp bus-error handler and is skipped).

// The window's island offset: the bus error a missing MUNI raises is
// reported at the island offset of the register (the island's base window;
// the handler row this replaces reported the access's own offset, which
// differs only for an access through the island's mirror).
#define AV_MUNI_ISLAND_OFF 0x30000u

static uint8_t av_muni_read(void *board, unsigned win_off, bool peek) {
    av_board_state_t *st = board;
    uint32_t off = win_off & 0x3FFu;
    uint32_t reg = off & ~3u;
    if (reg == AV_MUNI_CONTROL && !st->desc->muni_present) {
        if (!peek)
            memory_signal_bus_error(AV_MUNI_ISLAND_OFF + off, false);
        return 0xFF;
    }
    uint32_t v = (reg == AV_MUNI_CONTROL) ? st->muni_control : (reg == AV_MUNI_INTCNTRL) ? st->muni_intcntrl : 0;
    return be_lane8(v, off & 3);
}

static void av_muni_write(void *board, unsigned win_off, uint8_t value) {
    av_board_state_t *st = board;
    uint32_t off = win_off & 0x3FFu;
    uint32_t reg = off & ~3u;
    unsigned lane = off & 3u;
    if (reg == AV_MUNI_CONTROL) {
        if (!st->desc->muni_present) {
            memory_signal_bus_error(AV_MUNI_ISLAND_OFF + off, true);
            return;
        }
        be_lane8_set(&st->muni_control, lane, value);
        LOG(2, "MUNI Control = $%08X (pc=%08X)", st->muni_control, cpu_get_pc(st->cfg->cpu));
    } else if (reg == AV_MUNI_INTCNTRL) {
        be_lane8_set(&st->muni_intcntrl, lane, value);
        LOG(2, "MUNI IntCntrl = $%08X (pc=%08X)", st->muni_intcntrl, cpu_get_pc(st->cfg->cpu));
    }
}

// The latches' port: the register is the window offset.
static const reg_port8_t av_muni_port = {.read = av_muni_read, .write = av_muni_write};

// ============================================================
// CPU-ID register ($5FFFFFFC = $A55A2830, read-only)
// ============================================================
// The shared CPU-ID page (cpuid_page.h): the ROM's GetCPUIDReg validates
// the $A55A signature AND that the location is not writable.

#define AV_CPUID_VALUE 0xA55A2830u

// ============================================================
// I/O island decode ($50F00000, 256 KiB, mirrored at $50F40000)
// ============================================================

#define AV_VIA_IO_PENALTY 16
#define AV_SCC_IO_PENALTY 2
// Every other window on the island is a handler row, and every one of them
// completes a bus cycle -- so all of them pay the island's turnaround, the
// way the IIfx table has always charged its handler rows.
#define AV_IO_PENALTY 2

//   base     end      device            penalty          xform            rd wr  rd_fn/wr_fn      name
const board_io_range_t av_io_ranges[] = {
    {0x00000, 0x02000, BOARD_DEV_VIA1, AV_VIA_IO_PENALTY, BOARD_IO_REG, NULL, NULL, "via1", .esync = 1, .reg_shift = 9,
     .reg_mask = 15},
    {0x02000, 0x04000, AV_DEV_PSC_VIA2, AV_IO_PENALTY, BOARD_IO_REG, NULL, NULL, "psc_via2", .reg_mask = 0x1FFF},
    {0x04000, 0x08000, BOARD_DEV_SCC, AV_SCC_IO_PENALTY, BOARD_IO_REG, NULL, NULL, "scc", .reg_shift = 1,
     .reg_mask = 3},
    {0x08000, 0x08080, AV_DEV_MAC_PROM, AV_IO_PENALTY, BOARD_IO_REG, NULL, NULL, "mac_prom", .reg_mask = 0x7F},
    {0x18000, 0x18100, BOARD_DEV_SCSI96, AV_IO_PENALTY, BOARD_IO_REG, NULL, NULL, "scsi_53c96", .reg_shift = 4,
     .reg_mask = 15},
    {0x18100, 0x18200, BOARD_DEV_SCSI96, AV_IO_PENALTY, BOARD_IO_DACK, NULL, NULL, "scsi_rdma"},
    {0x1C000, 0x1C200, AV_DEV_MACE, AV_IO_PENALTY, BOARD_IO_REG, NULL, NULL, "mace", .reg_mask = 0x1FF},
    {0x2A000, 0x2A200, AV_DEV_NEW_AGE, AV_IO_PENALTY, BOARD_IO_REG, NULL, NULL, "new_age", .reg_mask = 0x1FF},
    {0x2E000, 0x2E100, AV_DEV_CLOCK, AV_IO_PENALTY, BOARD_IO_REG, NULL, NULL, "clock", .reg_mask = 0xFF},
    {0x30000, 0x30400, AV_DEV_MUNI, AV_IO_PENALTY, BOARD_IO_REG, NULL, NULL, "muni", .reg_mask = 0x3FF},
    {0x30400, 0x30800, AV_DEV_YMCA, AV_IO_PENALTY, BOARD_IO_REG, NULL, NULL, "ymca", .reg_mask = 0x3FF},
    {0x30800, 0x30C00, AV_DEV_SEBASTIAN, AV_IO_PENALTY, BOARD_IO_REG, NULL, NULL, "sebastian", .reg_mask = 0x3FF},
    {0x31000, 0x33000, AV_DEV_PSC, AV_IO_PENALTY, BOARD_IO_REG, NULL, NULL, "psc", .reg_mask = 0x1FFF},
    {0x36000, 0x38000, AV_DEV_CIVIC, AV_IO_PENALTY, BOARD_IO_REG, NULL, NULL, "civic", .reg_mask = 0x1FFF},
    {0}, // sentinel: end == 0
};

// Bind the devices the island decodes, each on its own port (the board's
// own registers are bound with the table, at construction).
static void av_io_bind(av_board_state_t *st) {
    board_io_t *io = &st->io;
    board_io_bind_port(io, BOARD_DEV_VIA1, st->core.via1, &via_reg_port);
    board_io_bind_port(io, BOARD_DEV_SCC, st->core.scc, &scc_reg_port);
    board_io_bind_port(io, BOARD_DEV_SCSI96, st->scsi96, &scsi_53c96_reg_port);
    board_io_bind_port(io, AV_DEV_PSC_VIA2, st->psc, &av_psc_via2_port);
    board_io_bind_port(io, AV_DEV_PSC, st->psc, &av_psc_reg_port);
    board_io_bind_port(io, AV_DEV_MAC_PROM, st->enet, &av_enet_prom_port);
    board_io_bind_port(io, AV_DEV_MACE, st->enet, &av_enet_mace_port);
    board_io_bind_port(io, AV_DEV_NEW_AGE, st->fdc, &av_new_age_port);
    board_io_bind_port(io, AV_DEV_CLOCK, st->civic, &av_civic_clk_port);
    board_io_bind_port(io, AV_DEV_SEBASTIAN, st->civic, &av_civic_seb_port);
    board_io_bind_port(io, AV_DEV_CIVIC, st->civic, &av_civic_reg_port);
}

// ============================================================
// IRQ routing
// ============================================================

static const machine_irq_route_t av_irq_routes_tbl[] = {
    {AV_IRQ_NMI,  7},
    {AV_IRQ_L6,   6},
    {AV_IRQ_L5,   5},
    {AV_IRQ_L4,   4},
    {AV_IRQ_L3,   3},
    {AV_IRQ_VIA2, 2},
    {AV_IRQ_VIA1, 1},
    {0,           0},
};

const machine_irq_route_t *av_irq_routes(void) {
    return av_irq_routes_tbl;
}

void av_update_ipl(config_t *cfg, int source, bool active) {
    machine_irq_update(cfg, av_irq_routes_tbl, source, active);
}

// VIA1 interrupt line → IPL 1 (the board is the context).
static void av_via1_irq(void *board, bool active) {
    av_update_ipl(((av_board_state_t *)board)->cfg, AV_IRQ_VIA1, active);
}

// The NuBus slots' /NMRQ lines (card_slots_connect_irq) — the PSC aggregates NuBus slot interrupts itself,
// so the bus drives one SInt source per slot and the PSC raises the VIA2
// window's CA1 bit while any of them is asserted (psc.c psc_update_slot_bit).
// The umbrella edge is therefore the chip's business, not ours, exactly as on
// the MDU's RBV.
//
// Slots C/D/E map to SInt bits 3/4/5 (psc.h; the guest's PSCVIA2SlotInt reads
// PSCVIA2SInt under mask ~$78 -- slots C/D/E plus on-board VBL on bit 6 --
// and inverts, the register reading active-LOW).  So bit = slot - $9, and
// av_psc_slot_source owns the inversion.
//
// No AV board declares a slot table yet (.slots = NULL on both, "declared but
// unpopulated"), so nothing reaches this today.  It exists so the first AV
// declaration-ROM card does not have to discover that its /NMRQ went nowhere.
static void av_nubus_slot_irq(void *board, int slot, bool active) {
    int bit = slot - 0x9;
    if (bit < 3 || bit > 5) // only C/D/E exist on this family
        return;
    av_psc_slot_source(((av_board_state_t *)board)->psc, bit, active);
}

// ============================================================
// SCSI: the Curio's 53C96 at island $18000 ($10 register stride)
// ============================================================
// No pseudo-DMA on this platform (pdmaAddr = 0) — data moves through PSC
// channel 0, which the SCSI HAL POLLS (it never installs a channel-0
// handler).  The chip IRQ is level-sensitive into the PSC-VIA2 window,
// bits 3 and mirror 0.

// The register window and Curio's rDMA pseudo-DMA port at +$100 are device
// rows on BOARD_DEV_SCSI96 (see av_io_ranges).  The ROM's boot-time SCSI
// Manager streams 16-bit words through the port — the engine
// byte-decomposes them, and byte order equals wire order.

// The chip INT drives ONLY the CB2-position bit (3).  Bit 0 is nominally
// a "SCSI mirror", but driving it as a second interrupt source feeds the
// ROM's pattern-indexed level-2 dispatcher combinations it never expects
// (IFR $09/$29): the SCSI service then runs on patterns whose table entries
// mis-classify, the manager's deferred-interrupt bookkeeping is left stale,
// and the next transaction's select is never issued — verified against the
// reference CD image, where the boot hangs in SCSIComplete's phase wait with
// the mirror driven and reaches the desktop without it.
static void av_scsi96_irq(void *board, bool active) {
    av_psc_via2_source(((av_board_state_t *)board)->psc, AV_PSC_VIA2_SCSI_CB2, active);
}

// The channel-0 pump: the hardware's DREQ/DACK engine, functionally — while
// the chip has payload to move and the channel's active set is armed,
// shuttle bytes between the 53C96 FIFO and memory.  The SCSI HAL polls CIRQ
// in the CmdStat for completion and never installs a channel-0 handler.
//
// The phase gate matters: `scsi_53c96_dreq()` only reports "a DMA-mode
// transfer is armed", which stays true across a phase change, so without it
// the pump can drain bytes the CPU is about to read out of the FIFO during a
// STATUS or MESSAGE phase.
#define AV_SCSI_PUMP_NS  10000.0 // 10 us cadence
#define AV_SCSI_PUMP_MAX 2048 // bytes per firing (a CD sector burst)

// True while the bus is in a phase whose payload the DMA engine carries.
// DATA IN/OUT are the payload phases, and COMMAND is included because a
// DMA-mode select streams the CDB out of the same engine.  STATUS and the
// MESSAGE phases are always the CPU's through the FIFO, so pumping there
// would steal bytes the driver is about to read.
static bool av_scsi_data_phase(av_board_state_t *st) {
    int ph = scsi_get_bus_phase(st->scsi);
    return ph == scsi_data_in || ph == scsi_data_out || ph == scsi_command;
}

static void av_scsi_pump_event(void *source, uint64_t data) {
    (void)data;
    av_board_state_t *st = source;
    int dir = av_psc_dma_dir(st->psc, AV_PSC_DMA_SCSI);
    // The channel being armed at all is what keeps the pump alive; a
    // transfer that has not reached its first DREQ yet still counts.
    bool running = dir >= 0;
    bool mem_to_scsi = dir == 0;
    int moved = 0;
    // A short read's tail is still payload after the target has moved on
    while (dir >= 0 && moved < AV_SCSI_PUMP_MAX && (av_scsi_data_phase(st) || scsi_53c96_dma_read_tail(st->scsi96)) &&
           scsi_53c96_dreq(st->scsi96)) {
        uint8_t byte;
        // Ask before taking a byte out of the chip: a bus error stops the
        // channel and the byte stays in the FIFO.
        if (!av_psc_dma_addr_ok(st->psc, AV_PSC_DMA_SCSI))
            break;
        if (dir == 1) { // device → memory
            byte = scsi_53c96_pdma_read8(st->scsi96);
            if (av_psc_dma_device_in(st->psc, AV_PSC_DMA_SCSI, &byte, 1) != 1)
                break;
        } else { // memory → device
            if (av_psc_dma_device_out(st->psc, AV_PSC_DMA_SCSI, &byte, 1) != 1)
                break;
            scsi_53c96_pdma_write8(st->scsi96, byte);
        }
        moved++;
        dir = av_psc_dma_dir(st->psc, AV_PSC_DMA_SCSI);
    }
    if (moved)
        running = true; // a pass that did work is asked again next tick
    // Did the loop stop because the TARGET ran out?  Same rule the AMIC
    // pump applies, and for the same reason -- this path had the identical
    // structure and never asked.
    scsi_53c96_dma_end_if_short(st->scsi96, moved, mem_to_scsi, av_scsi_data_phase(st));
    // Re-arm only while there is something to pump.
    //
    // This used to re-arm unconditionally, from av_construct onward, for the life
    // of the machine.  The cost is not the wake-ups: scheduler.md S1.2 gives
    // the sprint length as min(remaining_budget, cycles_to_next_event), so a
    // permanently-scheduled 10 us event caps EVERY sprint at 10 us of guest
    // time -- a few hundred cycles on a 660AV/840AV -- whether or not any SCSI
    // transfer exists.  Measured across the AV suite: 129,200,000 firings in
    // 1,292 s of guest time, of which 24,604 moved a byte.  One in 5,251.
    if (running)
        scheduler_new_cpu_event(st->cfg->scheduler, st->ev_scsi_pump, 0, 0, (uint64_t)AV_SCSI_PUMP_NS);
}

// Arm the pump when the PSC's SCSI channel is touched.
//
// Called on ANY write into that channel's register block, not on the bit that
// starts it: av_psc_dma_ready wants !pause && ENABLED && cnt != 0, a driver may
// assemble those three in any order, and arming on the last one to arrive means
// guessing which that is.
//
// Which makes idempotence the whole job.  An already-running pump is LEFT
// ALONE -- no remove-and-re-add, because that would restart its 10 us phase,
// and this is called several times per transfer setup.  The first version did
// remove-and-re-add and the repeated phase resets moved sprint boundaries
// enough to change CPU/DSP interleaving: suite-av's av-sr-macro row spoke its
// answer for 0.6 s instead of 2.3 s, RMS 528 against the golden's 1184.  The
// pump's phase is an emulation artifact, so nothing may depend on it -- but
// things downstream of sprint boundaries evidently do, and the cheapest way to
// owe them nothing is never to move it.
void av_scsi_pump_arm(void *board, uint32_t chan) {
    (void)chan;
    av_board_state_t *st = board;
    if (has_event(st->cfg->scheduler, st->ev_scsi_pump))
        return; // already pumping: leave its cadence where it is
    scheduler_new_cpu_event(st->cfg->scheduler, st->ev_scsi_pump, 0, 0, (uint64_t)AV_SCSI_PUMP_NS);
}

// The PSC's SCC transmit channels.  The ROM's LocalTalk driver (.MPP,
// $40985070-$409851A0) sends a data frame through channel 5 (SCC B; 6 is
// SCC A's transmit channel): SWRESET, PAUSE, one set armed memory -> device
// with the whole frame (LLAP header included), WR0 reset Tx CRC, un-pause --
// and then at once, interrupts masked, WR0 reset Tx underrun/EOM and Tx off.
// So the bytes must be in the SCC by the time the un-pause write returns:
// the engine moves the armed set into the SCC's data register right there,
// where the bytes assemble into the SDLC frame exactly as CPU writes would,
// the set reaches terminal count, and the driver's EOM reset closes the
// frame.  (No wire time is modelled, as for CPU-written frames.)
#define AV_SCC_TX_MAX 4096 // bytes moved per call (a frame is at most 603)

// Move channel `chan`'s armed memory -> device set into SCC channel
// `scc_ch`'s data register (0 = A).
static void av_scc_tx_deliver(av_board_state_t *st, int chan, unsigned scc_ch) {
    // Both sets may be armed back to back; each terminal count flips to the other.
    while (av_psc_dma_dir(st->psc, chan) == 0) {
        uint8_t buf[AV_SCC_TX_MAX];
        uint32_t want = av_psc_dma_remaining(st->psc, chan);
        int n = av_psc_dma_device_out(st->psc, chan, buf, (int)(want < AV_SCC_TX_MAX ? want : AV_SCC_TX_MAX));
        if (n <= 0)
            break;
        for (int i = 0; i < n; i++)
            scc_reg_write(st->core.scc, scc_ch, true, buf[i]);
        LOG(3, "scc tx dma ch%d: %d bytes to the SCC", chan, n);
    }
}

// The PSC's SCC-channel touch (av_psc_scc_touch): a transmit channel whose
// set is now ready memory -> device sends it.
void av_scc_dma_arm(void *board, uint32_t chan) {
    (void)chan;
    av_scc_tx_deliver(board, AV_PSC_DMA_SCCB, 1);
    av_scc_tx_deliver(board, AV_PSC_DMA_SCCA_TX, 0);
}

// Curio's SCC → PSC level-4 SCCA/SCCB bits, one per channel (the PSC has
// separate L4SCCA = 1 / L4SCCB = 2 inputs).  The ROM installs the same
// SccDecode handler in both slots, which reads RR3 and services both
// channels, so it does not depend on which bit is up; a per-channel guest
// handler does.
static void av_scc_irq(void *board, bool active) {
    av_board_state_t *st = board;
    unsigned chans = active ? scc_irq_channels(st->core.scc) : 0;
    av_psc_level_source(st->psc, AV_PSC_L4, 1, (chans & 1) != 0);
    av_psc_level_source(st->psc, AV_PSC_L4, 2, (chans & 2) != 0);
}

// ============================================================
// RAM mapping
// ============================================================
// YMCA decodes eight banks.  Each bank sits at its boundary register (in
// MB) with a window of its size code -- 1 MB << (code - 1), code 0 = off --
// and a bank smaller than its window repeats through it.  The ROM sizes
// memory against exactly that: @YMCASplit puts bank n at n x 16 MB with
// 16 MB windows, YMCASizeBanks finds each bank's size where its signature
// wraps, and YMCAMerge packs the banks it can use largest first from 0.  A
// bank whose size is not a power of two has no code and is switched off,
// which is why the totals the board can hold are SIMM populations
// (av_ram_banks), not any multiple of 4 MB.
//
// The flat RAM image holds the banks in that merged order, so once the ROM
// has merged them the decode is the image at 0 -- what the 040 bus
// resolver, DMA and checkpoints address.

bool av_ram_banks(const av_board_desc_t *desc, uint32_t ram, uint32_t size[AV_YMCA_BANK_COUNT]) {
    static const uint32_t simm_mb[] = {32, 16, 8, 4};
    memset(size, 0, sizeof(uint32_t) * AV_YMCA_BANK_COUNT);
    if (ram < desc->ram_onboard)
        return false;
    if (desc->ram_onboard)
        size[0] = desc->ram_onboard;
    uint32_t left = ram - desc->ram_onboard;
    // Largest SIMM that fits, slot by slot; the slots then hold a
    // non-increasing population, which reaches every total any population
    // of these sizes reaches.
    for (int k = 0; k < desc->simm_slots && left; k++) {
        uint32_t mb = 0;
        for (size_t i = 0; i < sizeof(simm_mb) / sizeof(simm_mb[0]); i++)
            if ((simm_mb[i] << 20) <= left) {
                mb = simm_mb[i];
                break;
            }
        if (!mb)
            return false;
        int bank = desc->simm_first_bank + 2 * k;
        if (bank + 1 >= AV_YMCA_BANK_COUNT)
            return false;
        if (mb == 32) { // two 16 MB banks
            size[bank] = size[bank + 1] = 16u << 20;
        } else {
            size[bank] = mb << 20;
        }
        left -= mb << 20;
    }
    return left == 0;
}

// Lay the banks into the flat image in the order YMCAMerge packs them:
// largest first, ties in bank order.
static void av_bank_image(av_board_state_t *st) {
    uint32_t off = 0;
    for (uint32_t sz = 16u << 20; sz >= 1u << 20; sz >>= 1)
        for (int b = 0; b < AV_YMCA_BANK_COUNT; b++)
            if (st->bank_size[b] == sz) {
                st->bank_image_off[b] = off;
                off += sz;
            }
}

// The registers' power-on layout, what @YMCASplit also programs: bank n at
// n x 16 MB, every window 16 MB (size code 5).
static void av_ymca_split(av_board_state_t *st) {
    for (int b = 0; b < AV_YMCA_BANK_COUNT; b++) {
        uint32_t boundary = (uint32_t)b * 16, code = 5;
        for (int k = 0; k < AV_YMCA_BDRY_BITS; k++)
            st->ymca_regs[ymca_bank_reg(b, k)] = (uint8_t)((boundary >> k) & 1);
        for (int k = 0; k < AV_YMCA_SIZE_BITS; k++)
            st->ymca_regs[ymca_bank_reg(b, AV_YMCA_BDRY_BITS + k)] = (uint8_t)((code >> k) & 1);
    }
}

// Rebuild the RAM decode from the bank registers.  Not while the ROM
// overlay holds low memory: dropping it maps RAM (av_map_ram).
static void av_ymca_remap(av_board_state_t *st) {
    if (st->overlay.armed)
        return;
    m68k_board_ram_window_t w[AV_YMCA_BANK_COUNT];
    int n = 0;
    for (int b = 0; b < AV_YMCA_BANK_COUNT; b++) {
        uint32_t boundary = 0, code = 0;
        for (int k = 0; k < AV_YMCA_BDRY_BITS; k++)
            boundary |= (uint32_t)st->ymca_regs[ymca_bank_reg(b, k)] << k;
        for (int k = 0; k < AV_YMCA_SIZE_BITS; k++)
            code |= (uint32_t)st->ymca_regs[ymca_bank_reg(b, AV_YMCA_BDRY_BITS + k)] << k;
        if (!code || !st->bank_size[b])
            continue;
        uint32_t window = 1u << (20 + (code > 5 ? 5 : code) - 1);
        w[n++] = (m68k_board_ram_window_t){boundary << 20, window, st->bank_image_off[b], st->bank_size[b]};
    }
    m68k_board_ram_decode(&st->ram, w, n, NULL);
}

// The overlay's change hook: a drop decodes the RAM.
static void av_overlay_changed(void *owner, bool armed) {
    if (!armed)
        av_ymca_remap(owner);
}

// ============================================================
// ROM-at-zero overlay (access-triggered)
// ============================================================
// While armed, the ROM aperture ($40800000-$40A00000) is registered as a
// device window: the first access drops the overlay — RAM appears at zero,
// the aperture pages become direct ROM pages — and the triggering access
// itself returns ROM data.  The reset PC ($0000002A from ROM offset 4)
// executes `JMP $40800074` as its very first instruction, so the drop
// happens before any RAM is touched.

// ============================================================
// Devices the board builds (machine_build.h)
// ============================================================

static void av_civic_life_save(void *self, checkpoint_t *cp) {
    av_civic_checkpoint((av_civic_t *)self, cp);
}
static void av_civic_life_load(void *self, checkpoint_t *cp) {
    av_civic_load((av_civic_t *)self, cp);
}
static bool av_civic_life_check(const void *params, checkpoint_t *cp, const char *path, check_facts_t *facts) {
    (void)params, (void)facts;
    const uint64_t sizes[] = {av_civic_registers_size(), AV_CIVIC_VRAM_SIZE};
    return checkpoint_check_record_sizes(cp, path, sizes, 2);
}

// Power-on: VRAM lost and the first picture black (a restore loads real
// pixels), the frame clock running.
static void part_power_on_av_civic(void *obj) {
    av_civic_power_on((av_civic_t *)obj);
}

// The MACE (a mace_class object, its data the core), on PSC DMA channels 1
// and 2 and level 3, with the address PROM; the board cables its AAUI port to
// the AppleTalk network (av_enet_connect).
static void *av_mace_construct(struct object *self, const void *params, config_t *cfg) {
    (void)params;
    av_enet_t *e = av_enet_init(cfg);
    if (e)
        object_set_data(self, av_enet_mace(e));
    return e;
}
static void av_mace_destroy(void *state, config_t *cfg) {
    (void)cfg;
    av_enet_delete(state);
}
static const object_build_ops_t av_mace_build = {.construct = av_mace_construct, .destroy = av_mace_destroy};

// CIVIC + Sebastian video (Hi-Res 640x480 monitor, 2 MB VRAM).  On /RESET
// its sync goes off until the ROM re-enables video.
static void av_civic_life_reset(void *self) {
    av_civic_reset(self);
}
static const object_life_t av_civic_life = {.save = av_civic_life_save,
                                            .load = av_civic_life_load,
                                            .check = av_civic_life_check,
                                            .power_on = part_power_on_av_civic,
                                            .reset = av_civic_life_reset};
// Its scanout as the machine's display (display_role_ops_t).
static display_t *av_civic_role_display(void *self) {
    return av_civic_display(self);
}
static const display_role_ops_t av_civic_display_role = {.display = av_civic_role_display};
static void *av_civic_construct(struct object *self, const void *params, config_t *cfg) {
    (void)self;
    (void)params;
    // The built-in port's sense lines, the strap the description gives
    return av_civic_init(cfg, (uint8_t)desc_int(desc_root(cfg->desc), "builtin_sense", MACHINE_SENSE_NONE));
}
static void av_civic_destroy(void *state, config_t *cfg) {
    (void)cfg;
    av_civic_delete(state);
}
static const object_build_ops_t av_civic_build = {.construct = av_civic_construct, .destroy = av_civic_destroy};
// The frame clock (saved)
static const event_decl_t av_civic_events[] = {
    {"frame", true },
    {NULL,    false}
};

static const class_desc_t av_civic_class = {
    .events = av_civic_events,
    .build = &av_civic_build,
    .life = &av_civic_life,
    .name = "civic",
    .role = "display",
    .role_ops = &av_civic_display_role,
    .doc = "CIVIC and Sebastian: the AV Quadras' built-in video",
};

// ============================================================
// The board object (machine.board)
// ============================================================

// The board's block: the overlay flag, YMCA and MUNI.  The overlay flag leads
// it; its load marks the overlay's decode stale, and a dropped overlay's RAM
// decodes from the loaded bank registers.
#define AV_PRIVATE_CP_FIELDS(OP, cp, st)                                                                               \
    CP_ARRAY(OP, cp, (st)->ymca_regs);                                                                                 \
    CP_FIELD(OP, cp, (st)->muni_intcntrl);                                                                             \
    CP_FIELD(OP, cp, (st)->muni_control)

static void av_board_save(void *obj, checkpoint_t *cp) {
    av_board_state_t *st = obj;
    CP_FIELD(system_write_checkpoint_data, cp, st->overlay.armed);
    AV_PRIVATE_CP_FIELDS(system_write_checkpoint_data, cp, st);
}

static void av_board_load(void *obj, checkpoint_t *cp) {
    av_board_state_t *st = obj;
    bool overlay = true;
    CP_FIELD(system_read_checkpoint_data, cp, overlay);
    AV_PRIVATE_CP_FIELDS(system_read_checkpoint_data, cp, st);
    m68k_board_overlay_loaded(&st->overlay, overlay);
    av_ymca_remap(st); // nothing while the overlay holds low memory
}

// Power-on: the bank registers come up split (what @YMCASplit also
// programs).
static void av_board_power_on(void *obj) {
    av_ymca_split(obj);
}

// The board's share of its /RESET net: the overlay re-arms (the 040's own MMU
// is reset with the CPU), YMCA and MUNI, the floppy CONTROLLER (the drive and its media are
// reset by their own class) and the MACE, whose registers go to their reset
// values and its FIFOs empty (the station address RAM survives).  The CIVIC,
// the 53C96 and the other devices on the net are reset by their own classes.
static void av_board_reset(void *obj) {
    av_board_state_t *st = obj;
    m68k_board_overlay_arm(&st->overlay);
    // YMCA's bank registers come up split again (the overlay holds low
    // memory, so the decode follows when it drops), and MUNI's latches clear.
    av_ymca_split(st);
    st->muni_control = 0;
    st->muni_intcntrl = 0;
    av_new_age_reset(st->fdc);
    av_enet_reset(st->enet);
}

static const object_life_t av_board_life = {
    .save = av_board_save, .load = av_board_load, .power_on = av_board_power_on, .reset = av_board_reset};

// Built by the engine (machine_build.h): the board's own decode -- the
// installed RAM as its banks, the I/O island (serialized at $50F00000, its
// non-serialized alias at $50F40000, folded by the $3FFFF mirror mask) with
// YMCA and MUNI on it, the CPU-ID page at $5FFFF000 (the register itself is
// $5FFFFFFC), the RAM claim, and the armed ROM-aperture trip-wire; and the
// PSC channel-0 pump's event (registered, not armed: av_scsi_pump_arm()
// starts it when the guest programs the PSC's SCSI channel, and it stops
// itself when the channel goes idle).  The devices it decodes are its
// peers, joined by the family's connect.
static void *av_board_construct(struct object *self, const void *params, config_t *cfg) {
    (void)self;
    (void)params;
    av_board_state_t *st = calloc(1, sizeof(*st));
    if (!st) {
        LOG(0, "Error: out of memory allocating the board state for %s", cfg->machine->name);
        return NULL;
    }
    const av_board_desc_t *desc = ((const av_board_t *)cfg->machine->board)->desc;
    st->cfg = cfg;
    st->desc = desc;
    // The installed RAM as the board's banks
    if (!av_ram_banks(desc, memory_ram_size(cfg->memory_map), st->bank_size)) {
        LOG(0, "Error: %u MB is no SIMM population of the %s", memory_ram_size(cfg->memory_map) >> 20,
            cfg->machine->name);
        free(st);
        return NULL;
    }
    av_bank_image(st);
    st->ev_scsi_pump = scheduler_new_event_type(cfg->scheduler, st, "scsi_pump", &av_scsi_pump_event);
    m68k_board_io_install(&st->io, cfg, &desc->common);
    board_io_bind_port(&st->io, AV_DEV_MUNI, st, &av_muni_port);
    board_io_bind_port(&st->io, AV_DEV_YMCA, st, &av_ymca_port);
    board_io_fill_interface(&st->io_interface);
    memory_map_add(cfg->memory_map, 0x50F00000u, 0x00080000u, "I/O", &st->io_interface, &st->io);
    cpuid_page_install(&st->cpuid, cfg->memory_map, AV_CPUID_VALUE);
    // The RAM the YMCA decodes: a bank boundary is 7 bits of 1 MB and a
    // window at most 16 MB, so its reach ends 144 MB up.
    m68k_board_ram_claim(cfg, &st->ram, (128u << 20) + (16u << 20), "YMCA RAM");
    // The overlay over low memory and its ROM-aperture trip-wire, as claims;
    // its drop decodes the RAM (the change hook).
    m68k_board_overlay_init(&st->overlay, cfg, st, desc->common.rom_base, desc->common.rom_end, "AV");
    st->overlay.on_change = av_overlay_changed;
    m68k_board_overlay_claim(&st->overlay);
    m68k_board_overlay_arm(&st->overlay);
    return st;
}
static void av_board_destroy(void *state, config_t *cfg) {
    (void)cfg;
    free(state);
}
static const object_build_ops_t av_board_build = {.construct = av_board_construct, .destroy = av_board_destroy};

// The SCSI DMA pump (saved)
static const event_decl_t av_board_events[] = {
    {"scsi_pump", true },
    {NULL,        false}
};

static const class_desc_t av_board_class = {
    .events = av_board_events,
    .build = &av_board_build,
    .name = "av_board",
    .doc = "The AV Quadras' decoder (YMCA, MUNI): the RAM decode, the ROM overlay and the CPU-ID page",
    .life = &av_board_life,
};

// ============================================================
// Family lifecycle
// ============================================================

// The machine's objects, in the order they are built (machine_build.h): the
// 68k core with the single VIA (there is no VIA2 chip on this platform), the
// board, the PSC with its sound engine (machine.board.psc), the DSP3210, the
// Cuda with its ADB bus, the MACE, the CIVIC (machine.board.display), Cuda's
// I2C bus with the video digitizer on it, the SuperDrive with the New Age
// FDC (machine.floppy.fdc), and the SCSI bus with Curio's 53C96.
static void av_children(const void *params, struct object_emit *e) {
    const machine_build_params_t *p = params;
    const av_board_t *board = (const av_board_t *)p->profile->board;
    // VIA1 on exact-rational phi2: the integer divisor rounds, and on this
    // family that rounding is not negligible -- the 840AV lands 0.12%
    // fast, the 660AV 0.27% slow.  via_set_exact_clock installs ticks =
    // cycles x 783360/cpu_hz reduced, which is what the PowerPC families
    // already do.  Its idle input levels are its parameters.  Port A: PA0/PA1
    // are the POST CheckLoopBack burn-in probe -- held at differing levels so
    // no jumper is detected (PA0 high, PA1 low); PA2 and PA5 low; PA7
    // vSCCWrReq idles high (no SCC request).  Port B: PB3 is Cuda TREQ
    // (active-low, idle high).  CA1 (60 Hz) and the Cuda CB1/CB2 lines idle
    // high -- the VIA's own power-on state.
    const m68k_core_vias_t vias = {
        .via1_strap_low = {0x26, 0},
          .exact_clock = true
    };
    m68k_board_core_children_vias(e, p, &board->desc->common, 0, &vias);
    object_emit_child(e, "board", &av_board_class, NULL);
    // The PSC interrupt controller + DMA engine (VIA2 window, L3-L6,
    // sndPhase, the 7 channels)
    object_emit_child_at(e, "board", "psc", &av_psc_class, NULL);
    // The DSP3210 aux core on the PSC's dspOverRun reset latch
    object_emit_child(e, "dsp", &av_dsp_class, NULL);
    // The behavioral Cuda on VIA1's shift register + PB3/PB4/PB5, servicing
    // the ADB in packets.  The one-second tick carries the RTC (Mode3Clock):
    // it is how the AV's System seeds its clock.
    object_emit_with(e, "cuda", &cuda_object_class, &machine_cuda_build_ops, sizeof(machine_companion_params_t),
                     &(machine_companion_params_t){.cuda = true, .adb = true, .mode3_clock = true});
    object_emit_with(e, "ethernet", &mace_class, &av_mace_build, 0, NULL);
    object_emit_child_at(e, "board", "display", &av_civic_class, NULL);
    // The video digitizer (DMSD + VDC + frame engine) is an I2C target of
    // Cuda, reached through pseudo-command $22 and CIVIC's video-in gates
    object_emit_child_at(e, "cuda", "i2c", &i2c_bus_class, NULL); // the digitizer's bus
    object_emit_child_at(e, "cuda.i2c", "digitizer", &av_videoin_class, NULL);
    // The internal SuperDrive and the New Age FDC that drives it.  No memory
    // map: the PSC island decodes the controller (av_io_ranges), so the
    // shared module only carries the drive and its media.
    int drives = p->floppies;
    object_emit_child(e, "floppy", floppy_class_for(FLOPPY_TYPE_NEW_AGE),
                      &(floppy_params_t){.type = FLOPPY_TYPE_NEW_AGE, .n_drives = drives});
    object_emit_child_at(e, "floppy", "fdc", &av_new_age_class, NULL);
    // SCSI: the bus/target model carries the disks and CD; the 53C96 chip
    // model fronts it through the external-initiator API.
    object_emit_with(e, "scsi", &scsi_class, &machine_scsi_build_ops, sizeof(machine_scsi_params_t),
                     &(machine_scsi_params_t){.ncr53c96_hz = 25000000});
    // The board decodes slot space: machine.nubus holds the slots and their
    // cards, where the profile declares any (neither AV model does today)
    if (p->profile->nubus_slots)
        object_emit_child(e, "nubus", &nubus_class,
                          &(nubus_params_t){.slots = p->profile->nubus_slots, .opts = p->slots});
}

// The machine's connections, the lowest common ancestor of the board and its
// peers: the board's pointers to the devices it decodes and wires, the board
// chips moved to their places, the CPU MMU's strap, the island's devices,
// the CIVIC's VRAM and low register alias, the 68k core's wiring (the SCC and
// VIA1 reach the PSC's levels, VIA1 drives the Cuda), the Cuda on VIA1
// keeping the RTC, the PSC's hooks into the DSP, the 53C96, the SCC and the
// MACE, the MACE's AAUI cable, the digitizer on Cuda's I2C bus, the New Age
// on its drive, and the cold-boot IRQ state.
static void av_vbl(void *rx, uint32_t word);

static void av_connect(struct object *self, config_t *cfg) {
    av_board_state_t *st = machine_built_child(cfg, self, "board");
    const av_board_desc_t *desc = st->desc;
    m68k_board_core_construct(cfg, self, &st->core);
    g_uncached_read_cycles = desc->uncached_read_cycles;
    st->psc = machine_built_child(cfg, self, "psc");
    av_singer_t *singer = machine_built_child(cfg, machine_built_node(cfg, self, "psc"), "sound");
    av_dsp_t *dsp = machine_built_child(cfg, self, "dsp");
    st->cuda = machine_built_child(cfg, self, "cuda");
    st->enet = machine_built_child(cfg, self, "ethernet");
    st->civic = machine_built_child(cfg, self, "display");
    av_vdc_t *vdc = machine_built_child(cfg, self, "digitizer");
    struct floppy *floppy = machine_built_child(cfg, self, "floppy");
    st->fdc = machine_built_child(cfg, self, "fdc");
    st->scsi = machine_built_child(cfg, self, "scsi");
    st->scsi96 = scsi_controller(st->scsi);
    // Board chips: machine.board.psc and machine.board.display; the
    // digitizer on Cuda's I2C bus; the FDC under the drive it runs
    struct object *board_node = machine_built_node(cfg, self, "board");
    machine_node_move(machine_built_node(cfg, self, "psc"), board_node, NULL);
    machine_node_move(machine_built_node(cfg, self, "display"), board_node, NULL);
    struct object *i2c = machine_built_node(cfg, self, "i2c");
    machine_node_move(i2c, cuda_object(st->cuda), NULL);
    machine_node_move(machine_built_node(cfg, self, "digitizer"), i2c, NULL);
    machine_node_move(machine_built_node(cfg, self, "fdc"), floppy_object(floppy), NULL);
    // The CPU's MMU: RAM decoded up to the ROM base, so RAM-sizing probes
    // above installed memory read $FF, not bus-error (no timeout window).
    m68k_board_strap_mmu(cfg, desc->common.rom_base, desc->common.rom_base, 0);
    // The island's devices; VRAM pages + the $50036000 CIVIC alias layer
    // over the flat map.
    av_io_bind(st);
    av_civic_install_memory(cfg, st->civic);
    // VIA1's port B carries the Cuda handshake (PB3 TREQ in, PB4 BYTEACK
    // out, PB5 TIP out) and its shift register Cuda's command bytes
    m68k_board_core_connect(cfg, &st->core,
                            &(m68k_board_wiring_t){.scc_irq = av_scc_irq, .via1_irq = av_via1_irq, .board = st});
    machine_connect_cuda_via1(st->cuda, st->core.via1, st->core.rtc);
    // The AV Quadras have soft power: Cuda's PwrDown switches them off
    pulse_connect(cuda_power_off(st->cuda), system_power_off_pulse, NULL);
    pulse_connect(av_psc_dsp(st->psc), av_dsp_overrun_hook, dsp);
    av_dsp_connect(dsp, st->psc);
    av_singer_set_dsp(singer, dsp);
    line_connect(scsi_53c96_irq_line(st->scsi96), av_scsi96_irq, st, NULL);
    // The HAL polls PSC-VIA2 IFR bit 0 for the chip's DREQ (see psc.c).
    *av_psc_dreq(st->psc) = scsi_53c96_dreq_line(st->scsi96);
    pulse_connect(av_psc_scsi_touch(st->psc), av_scsi_pump_arm, st);
    pulse_connect(av_psc_scc_touch(st->psc), av_scc_dma_arm, st);
    av_enet_connect(st->enet, st->psc, machine_find_role("appletalk", 0));
    av_civic_connect(st->civic, st->psc, vdc);
    av_vdc_connect(vdc, st->cuda, st->civic);
    av_new_age_attach(st->fdc, floppy, st->psc);
    board_io_validate(&st->io, cfg->machine->id);
    card_slots_connect_irq(cfg, av_nubus_slot_irq, st); // slots C/D/E → PSC SInt bits 3-5
    pulse_connect(scheduler_frame(cfg->scheduler), av_vbl, st); // the frame tick
    cfg->debugger = debug_init();
    machine_irq_cold_reset(cfg);
}

// The family: the Quadra 840AV and the Centris/Quadra 660AV build with it.
const object_build_ops_t av_family = {.children = av_children, .connect = av_connect};

// The frame tick (scheduler_frame): VIA1 CA1 pulse (60 Hz reference) + the
// PSC's own 60.15 Hz level-6 source.
static void av_vbl(void *rx, uint32_t word) {
    (void)word;
    av_board_state_t *st = rx;
    via_pulse_c(st->core.via1, 0, 0); // VBL: CA1 low then high
    av_psc_tick60(st->psc);
    nubus_tick_vbl(st->cfg);
}

// CIVIC's built-in video as a display device.  Its monitor strap is fixed at
// the 13" RGB today; the extended-sense walk that would tell the others apart
// is not modelled, so this is the one monitor offered.
static bool civic_monitor_at(size_t i, const char **id, const char **monitor) {
    if (i != 0)
        return false;
    *id = *monitor = "13in_rgb";
    return true;
}

// Its passive sense code, %110; an unplugged port grounds nothing.
static bool civic_monitor_sense(const char *id, uint8_t *out) {
    if (strcmp(id, "13in_rgb") == 0)
        *out = 6;
    else if (strcmp(id, "none") == 0)
        *out = MACHINE_SENSE_NONE;
    else
        return false;
    return true;
}

// CIVIC's startup modes: slot $9's PRAM record, as each ROM writes it for the
// 13" RGB -- BoardID ($003D Quadra 840AV, $0050 Centris/Quadra 660AV),
// savedMode, the monitor's sResource twice, its sense code -- and the depths
// it honours from a seeded one: 1 to 32 bpp (measured).
#define CIVIC_STARTUP(board)                                                                                           \
    {                                                                                                                  \
        {.monitor = "13in_rgb",                                                                                        \
         .width = 640,                                                                                                 \
         .height = 480,                                                                                                \
         .record = {0x00, (board), 0x80, 0xB1, 0xB1, 0x06, 0, 0},                                                      \
         .modes = {{1, 0x80}, {2, 0x81}, {4, 0x82}, {8, 0x83}, {16, 0x84}, {32, 0x85}}},                               \
        {0},                                                                                                           \
    }
static const builtin_startup_t q840av_startup[] = CIVIC_STARTUP(0x3D);
static const builtin_startup_t q660av_startup[] = CIVIC_STARTUP(0x50);

const builtin_video_desc_t av_builtin_video_q840av = {
    .detail = "CIVIC",
    .monitor_at = civic_monitor_at,
    .monitor_sense = civic_monitor_sense,
    .default_monitor = "13in_rgb",
    .startup_slot = 0x9,
    .startup = q840av_startup,
};

const builtin_video_desc_t av_builtin_video_q660av = {
    .detail = "CIVIC",
    .monitor_at = civic_monitor_at,
    .monitor_sense = civic_monitor_sense,
    .default_monitor = "13in_rgb",
    .startup_slot = 0x9,
    .startup = q660av_startup,
};
