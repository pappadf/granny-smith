// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// av.c
// The Cyclone/Tempest AV family substrate (Quadra 840AV / Centris 660AV) —
// see av.h.  Implements the family lifecycle plus the pieces unique to this
// generation: the access-triggered ROM-at-zero overlay (no software overlay
// control exists), the YMCA 1-bit register file with the
// machine-ID straps, the CPU-ID register, the MUNI latches (with the 660AV
// bus-error probe behavior), and the family I/O island decode run on the
// shared board_io engine.

#include "av.h"
#include "appletalk.h"
#include "regfile.h"

#include "config_seed.h"
#include "cpuid_page.h"

#include "civic.h"
#include "cuda.h"
#include "dsp.h"
#include "enet.h"
#include "floppy.h"
#include "psc.h"
#include "singer.h"
#include "vdc.h"

#include "mac_host_io.h" // mac_fd_*/mac_input_*
#include "mmu040.h"

#include "adb.h"
#include "checkpoint.h"
#include "cpu.h"
#include "cpu_internal.h" // cpu->mmu (attach the 040 walker to the bus resolver)
#include "debug.h"
#include "image.h"
#include "log.h"
#include "machine_build.h"
#include "machine_checkpoint.h"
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

LOG_USE_CATEGORY_NAME("board");

static inline const av_board_t *av_board(config_t *cfg) {
    return (const av_board_t *)cfg->machine->board;
}

static inline av_state_t *av_st(config_t *cfg) {
    return (av_state_t *)cfg->machine_context;
}

// ============================================================
// YMCA register file ($50F30400)
// ============================================================
// Every register is one bit wide, addressed as a longword with the value in
// bit 31 — i.e. bit 7 of the big-endian MSB byte lane.  The engine
// decomposes wider accesses into bytes, so only lane 0 of each longword
// carries data.  The machine-ID straps read the board's nibble; everything
// else is a latch that reads back (speed/width semantics are not modelled —
// even the ROM only knows fixed patterns).

static uint8_t av_ymca_read(config_t *cfg, uint32_t win_off, uint32_t addr) {
    (void)win_off; // this window's handler decodes from addr itself
    av_state_t *st = av_st(cfg);
    uint32_t off = addr & 0x3FFu; // island offset $30400 + $000..$3FF
    if ((off & 3) != 0)
        return 0; // only the MSB byte lane carries the bit
    uint32_t idx = off >> 2;
    if (idx >= AV_YMCA_REG_COUNT)
        return 0;
    // Straps CPUID0..3 ($38/$3C/$40/$44): nibble bit n in strap register n.
    if (idx >= AV_YMCA_CPUID0 && idx < AV_YMCA_CPUID0 + 4) {
        uint8_t bit = (uint8_t)((av_board(cfg)->desc->strap_nibble >> (idx - AV_YMCA_CPUID0)) & 1);
        return (uint8_t)(bit << 7);
    }
    return (uint8_t)((st->ymca_regs[idx] & 1) << 7);
}

static void av_ymca_remap(config_t *cfg);

// The register index of bank `bank`'s bit `bit`: boundary A20..A26 are bits
// 0-6, the size code Sz0..Sz2 bits 7-9.
static inline uint32_t ymca_bank_reg(int bank, int bit) {
    return (AV_YMCA_BANK_BASE + (uint32_t)bank * AV_YMCA_BANK_STRIDE) / 4 + (uint32_t)bit;
}

static void av_ymca_write(config_t *cfg, uint32_t win_off, uint32_t addr, uint8_t value) {
    (void)win_off; // this window's handler decodes from addr itself
    av_state_t *st = av_st(cfg);
    uint32_t off = addr & 0x3FFu;
    if ((off & 3) != 0)
        return;
    uint32_t idx = off >> 2;
    if (idx >= AV_YMCA_REG_COUNT)
        return;
    if (idx >= AV_YMCA_CPUID0 && idx < AV_YMCA_CPUID0 + 4)
        return; // straps are inputs
    st->ymca_regs[idx] = (uint8_t)((value >> 7) & 1);
    LOG(3, "YMCA write $%03X = %d (pc=%08X)", off, st->ymca_regs[idx], cpu_get_pc(cfg->cpu));
    // A bank's ten bits are written boundary first and Sz2 last (the ROM's
    // split and merge passes), so its last write moves the bank.
    for (int b = 0; b < AV_YMCA_BANK_COUNT; b++)
        if (idx == ymca_bank_reg(b, AV_YMCA_BDRY_BITS + AV_YMCA_SIZE_BITS - 1)) {
            av_ymca_remap(cfg);
            break;
        }
}

// ============================================================
// MUNI ($50F30000)
// ============================================================
// Two latches: IntCntrl (+$00) and Control (+$08).  A 660AV without the
// NuBus adapter has no MUNI at all — reads AND writes of MUNI_Control must
// bus-error so the ROM's TestForMUNI clears MUNIExists (the speed-programming
// write in JumpIntoROM runs under a temp bus-error handler and is skipped).

static uint8_t av_muni_read_access(config_t *cfg, uint32_t win_off, uint32_t addr, bool peek) {
    (void)win_off; // this window's handler decodes from addr itself
    av_state_t *st = av_st(cfg);
    uint32_t off = addr & 0x3FFu;
    uint32_t reg = off & ~3u;
    if (reg == AV_MUNI_CONTROL && !av_board(cfg)->desc->muni_present) {
        if (!peek)
            memory_signal_bus_error(addr, false);
        return 0xFF;
    }
    uint32_t v = (reg == AV_MUNI_CONTROL) ? st->muni_control : (reg == AV_MUNI_INTCNTRL) ? st->muni_intcntrl : 0;
    return be_lane8(v, off & 3);
}

static uint8_t av_muni_read(config_t *cfg, uint32_t win_off, uint32_t addr) {
    return av_muni_read_access(cfg, win_off, addr, false);
}
static uint8_t av_muni_peek(config_t *cfg, uint32_t win_off, uint32_t addr) {
    return av_muni_read_access(cfg, win_off, addr, true);
}

static void av_muni_write(config_t *cfg, uint32_t win_off, uint32_t addr, uint8_t value) {
    (void)win_off; // this window's handler decodes from addr itself
    av_state_t *st = av_st(cfg);
    uint32_t off = addr & 0x3FFu;
    uint32_t reg = off & ~3u;
    unsigned lane = off & 3u;
    if (reg == AV_MUNI_CONTROL) {
        if (!av_board(cfg)->desc->muni_present) {
            memory_signal_bus_error(addr, true);
            return;
        }
        be_lane8_set(&st->muni_control, lane, value);
        LOG(2, "MUNI Control = $%08X (pc=%08X)", st->muni_control, cpu_get_pc(cfg->cpu));
    } else if (reg == AV_MUNI_INTCNTRL) {
        be_lane8_set(&st->muni_intcntrl, lane, value);
        LOG(2, "MUNI IntCntrl = $%08X (pc=%08X)", st->muni_intcntrl, cpu_get_pc(cfg->cpu));
    }
}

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
    {0x02000, 0x04000, 0, AV_IO_PENALTY, BOARD_IO_NORMAL, av_psc_via2_read, av_psc_via2_write, "psc_via2"},
    {0x04000, 0x08000, BOARD_DEV_SCC, AV_SCC_IO_PENALTY, BOARD_IO_REG, NULL, NULL, "scc", .reg_shift = 1,
     .reg_mask = 3},
    {0x08000, 0x08080, 0, AV_IO_PENALTY, BOARD_IO_NORMAL, av_enet_prom_read, av_enet_prom_write, "mac_prom"},
    {0x18000, 0x18100, BOARD_DEV_SCSI96, AV_IO_PENALTY, BOARD_IO_REG, NULL, NULL, "scsi_53c96", .reg_shift = 4,
     .reg_mask = 15},
    {0x18100, 0x18200, BOARD_DEV_SCSI96, AV_IO_PENALTY, BOARD_IO_DACK, NULL, NULL, "scsi_rdma"},
    {0x1C000, 0x1C200, 0, AV_IO_PENALTY, BOARD_IO_NORMAL, av_enet_mace_read, av_enet_mace_write, "mace",
     .peek_fn = av_enet_mace_peek},
    {0x2A000, 0x2A200, 0, AV_IO_PENALTY, BOARD_IO_NORMAL, av_new_age_read, av_new_age_write, "new_age",
     .peek_fn = av_new_age_peek},
    {0x2E000, 0x2E100, 0, AV_IO_PENALTY, BOARD_IO_NORMAL, av_civic_clk_read, av_civic_clk_write, "clock"},
    {0x30000, 0x30400, 0, AV_IO_PENALTY, BOARD_IO_NORMAL, av_muni_read, av_muni_write, "muni", .peek_fn = av_muni_peek},
    {0x30400, 0x30800, 0, AV_IO_PENALTY, BOARD_IO_NORMAL, av_ymca_read, av_ymca_write, "ymca"},
    {0x30800, 0x30C00, 0, AV_IO_PENALTY, BOARD_IO_NORMAL, av_civic_seb_read, av_civic_seb_write, "sebastian",
     .peek_fn = av_civic_seb_peek},
    {0x31000, 0x33000, 0, AV_IO_PENALTY, BOARD_IO_NORMAL, av_psc_reg_read, av_psc_reg_write, "psc"},
    {0x36000, 0x38000, 0, AV_IO_PENALTY, BOARD_IO_NORMAL, av_civic_read, av_civic_write, "civic"},
    {0}, // sentinel: end == 0
};

// Bind the family device set + board tables into the shared I/O engine.
static void av_io_bind(board_io_t *io, config_t *cfg, const av_board_desc_t *desc) {
    m68k_board_io_install(io, cfg, &desc->common);
    av_state_t *st = av_st(cfg);
    board_io_bind_port(io, BOARD_DEV_VIA1, st->core.via1, &via_reg_port);
    if (st->core.scc)
        board_io_bind_port(io, BOARD_DEV_SCC, st->core.scc, &scc_reg_port);
    board_io_bind_port(io, BOARD_DEV_SCSI96, st->scsi96, &scsi_53c96_reg_port);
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

// VIA1 interrupt line → IPL 1.
static void av_via1_irq(void *context, bool active) {
    av_update_ipl((config_t *)context, AV_IRQ_VIA1, active);
}

// substrate.nubus_slot_irq — the PSC aggregates NuBus slot interrupts itself,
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
static void av_nubus_slot_irq(config_t *cfg, int slot, bool active) {
    av_state_t *st = (av_state_t *)cfg->machine_context;
    if (!st || !st->psc)
        return;
    int bit = slot - 0x9;
    if (bit < 3 || bit > 5) // only C/D/E exist on this family
        return;
    av_psc_slot_source(st->psc, bit, active);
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
// Manager (SCSIMgrHWPSC.a) streams 16-bit words through the port — the engine
// byte-decomposes them, and byte order equals wire order.

// The chip INT drives ONLY the CB2-position bit (3).  Bit 0 is nominally
// a "SCSI mirror", but driving it as a second interrupt source feeds the
// ROM's pattern-indexed level-2 dispatcher combinations it never expects
// (IFR $09/$29): the SCSI service then runs on patterns whose table entries
// mis-classify, the manager's deferred-interrupt bookkeeping is left stale,
// and the next transaction's select is never issued — verified against the
// reference CD image, where the boot hangs in SCSIComplete's phase wait with
// the mirror driven and reaches the desktop without it.
static void av_scsi96_irq(void *context, bool active) {
    config_t *cfg = (config_t *)context;
    av_state_t *st = av_st(cfg);
    if (!st || !st->psc)
        return;
    av_psc_via2_source(st->psc, AV_PSC_VIA2_SCSI_CB2, active);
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
static bool av_scsi_data_phase(config_t *cfg) {
    int ph = scsi_get_bus_phase(av_st(cfg)->scsi);
    return ph == scsi_data_in || ph == scsi_data_out || ph == scsi_command;
}

static void av_scsi_pump_event(void *source, uint64_t data) {
    (void)data;
    config_t *cfg = (config_t *)source;
    av_state_t *st = av_st(cfg);
    bool running = false;
    if (st && st->psc && st->scsi96 && st->scsi) {
        int dir = av_psc_dma_dir(st->psc, AV_PSC_DMA_SCSI);
        // The channel being armed at all is what keeps the pump alive; a
        // transfer that has not reached its first DREQ yet still counts.
        running = dir >= 0;
        bool mem_to_scsi = dir == 0;
        int moved = 0;
        while (dir >= 0 && moved < AV_SCSI_PUMP_MAX && av_scsi_data_phase(cfg) && scsi_53c96_dreq(st->scsi96)) {
            uint8_t byte;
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
        scsi_53c96_dma_end_if_short(st->scsi96, moved, mem_to_scsi, av_scsi_data_phase(cfg));
    }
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
        scheduler_new_cpu_event(cfg->scheduler, &av_scsi_pump_event, cfg, 0, 0, (uint64_t)AV_SCSI_PUMP_NS);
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
void av_scsi_pump_arm(void *ctx) {
    config_t *cfg = (config_t *)ctx;
    if (!cfg || !cfg->scheduler)
        return;
    if (has_event(cfg->scheduler, &av_scsi_pump_event))
        return; // already pumping: leave its cadence where it is
    scheduler_new_cpu_event(cfg->scheduler, &av_scsi_pump_event, cfg, 0, 0, (uint64_t)AV_SCSI_PUMP_NS);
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
static void av_scc_tx_deliver(config_t *cfg, int chan, unsigned scc_ch) {
    av_state_t *st = av_st(cfg);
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

// The PSC's SCC-channel touch hook (av_psc_chan_touch_fn): a transmit
// channel whose set is now ready memory -> device sends it.
void av_scc_dma_arm(void *ctx) {
    config_t *cfg = (config_t *)ctx;
    av_state_t *st = av_st(cfg);
    if (!cfg || !st || !st->psc || !st->core.scc)
        return;
    av_scc_tx_deliver(cfg, AV_PSC_DMA_SCCB, 1);
    av_scc_tx_deliver(cfg, AV_PSC_DMA_SCCA_TX, 0);
}

// PSC bus-master DMA: guest-physical accesses through the bus resolver
// (the sonic memory-hook pattern — the CPU MMU is deliberately not in the
// path).
// SCC chip INT → PSC level-4 SCCA/SCCB bits.  The chip has one INT line;
// the ROM's SccDecode handler reads SCC RR3 to find the channel, so both
// bits track the line.  (Guarded: scc_init fires this before the PSC is
// built.)
static void av_scc_irq(void *context, bool active) {
    config_t *cfg = (config_t *)context;
    av_state_t *st = av_st(cfg);
    if (!st || !st->psc)
        return;
    av_psc_level_source(st->psc, AV_PSC_L4, 1, active);
    av_psc_level_source(st->psc, AV_PSC_L4, 2, active);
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
static void av_bank_image(av_state_t *st) {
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
static void av_ymca_split(av_state_t *st) {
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
static void av_ymca_remap(config_t *cfg) {
    av_state_t *st = av_st(cfg);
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

static void av_map_ram(config_t *cfg) {
    av_ymca_remap(cfg);
}

// The overlay's change hook: a drop decodes the RAM.
static void av_overlay_changed(config_t *cfg, bool armed) {
    if (!armed)
        av_map_ram(cfg);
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
// Memory layout
// ============================================================

static void av_memory_layout(config_t *cfg) {
    av_state_t *st = av_st(cfg);
    const av_board_desc_t *desc = av_board(cfg)->desc;

    // I/O island: the serialized window at $50F00000 plus its non-serialized
    // alias at $50F40000, folded by the $3FFFF mirror mask.
    board_io_fill_interface(&st->io_interface);
    memory_map_add(cfg->memory_map, 0x50F00000u, 0x00080000u, "I/O", &st->io_interface, &st->io);

    // CPU-ID register page at $5FFFF000 (the register itself is $5FFFFFFC).
    cpuid_page_install(&st->cpuid, cfg->memory_map, AV_CPUID_VALUE);

    // The RAM the YMCA decodes: a bank boundary is 7 bits of 1 MB and a
    // window at most 16 MB, so its reach ends 144 MB up.
    m68k_board_ram_claim(cfg, &st->ram, (128u << 20) + (16u << 20), "YMCA RAM");

    // The overlay over low memory and its ROM-aperture trip-wire, as claims;
    // its drop decodes the RAM (av_map_ram, the change hook).
    m68k_board_overlay_init(&st->overlay, cfg, desc->common.rom_base, desc->common.rom_end, av_map_ram, "AV");
    st->overlay.on_change = av_overlay_changed;
    m68k_board_overlay_claim(&st->overlay);

    m68k_board_overlay_arm(&av_st(cfg)->overlay);
}

// ============================================================
// VIA1 callbacks (shared by both leaves)
// ============================================================
// Port B carries the Cuda handshake (PB3 TREQ in, PB4 BYTEACK out, PB5 TIP
// out); the SR shift-out is a Cuda command byte.

void av_via1_output(void *context, uint8_t port, uint8_t value) {
    av_state_t *st = av_st((config_t *)context);
    cuda_via1_port_output(st ? st->cuda : NULL, port, value);
}

void av_via1_shift_out(void *context, uint8_t byte) {
    av_state_t *st = av_st((config_t *)context);
    cuda_via1_shift_input(st ? st->cuda : NULL, byte);
}

// ============================================================
// Devices the board builds (machine_build.h)
// ============================================================

MACHINE_PART_SAVE(av_enet_checkpoint, av_enet_t)
MACHINE_PART_SAVE(av_civic_checkpoint, av_civic_t)
MACHINE_PART_LOAD_EXTERN(av_enet, av_enet_load, av_enet_t)
MACHINE_PART_LOAD_EXTERN(av_civic, av_civic_load, av_civic_t)

// A fresh machine's first picture: black (a restore loads real pixels).
static void part_power_on_av_civic(void *obj) {
    av_civic_cold((av_civic_t *)obj);
}

// The MACE, on PSC DMA channels 1 and 2 and level 3, with the address PROM;
// the board cables its AAUI port to the AppleTalk network (av_enet_connect).
static const object_life_t av_mace_life = {.save = av_enet_checkpoint_part, .load = part_load_av_enet};
static void *av_mace_construct(struct object *self, const void *params, config_t *cfg) {
    (void)self;
    (void)params;
    return av_enet_init(cfg);
}
static void av_mace_destroy(void *state, config_t *cfg) {
    (void)cfg;
    av_enet_delete(state);
}
static const object_build_ops_t av_mace_build = {.construct = av_mace_construct, .destroy = av_mace_destroy};
static const class_desc_t av_mace_class = {
    .build = &av_mace_build,
    .life = &av_mace_life,
    .name = "mace",
    .role = "ethernet",
    .doc = "The MACE Ethernet controller, on PSC DMA channels 1 and 2",
};

// CIVIC + Sebastian video (Hi-Res 640x480 monitor, 2 MB VRAM).
static const object_life_t av_civic_life = {
    .save = av_civic_checkpoint_part, .load = part_load_av_civic, .power_on = part_power_on_av_civic};
static void *av_civic_construct(struct object *self, const void *params, config_t *cfg) {
    (void)self;
    (void)params;
    return av_civic_init(cfg);
}
static void av_civic_destroy(void *state, config_t *cfg) {
    (void)cfg;
    av_civic_delete(state);
}
static const object_build_ops_t av_civic_build = {.construct = av_civic_construct, .destroy = av_civic_destroy};
static const class_desc_t av_civic_class = {
    .build = &av_civic_build,
    .life = &av_civic_life,
    .name = "civic",
    .role = "display",
    .doc = "CIVIC and Sebastian: the AV Quadras' built-in video",
};

// Cuda's I2C bus: the node its targets hang under (the digitizer).
static void *av_i2c_construct(struct object *self, const void *params, config_t *cfg) {
    (void)params;
    (void)cfg;
    return self;
}
static const object_build_ops_t av_i2c_build = {.construct = av_i2c_construct};
static const class_desc_t av_i2c_class = {
    .build = &av_i2c_build,
    .name = "i2c_bus",
    .doc = "Cuda's I2C bus",
};

// ============================================================
// Substrate lifecycle
// ============================================================

// The substrate-private part after its leading overlay flag (which is
// restored into a local and applied through av_set_overlay): YMCA and MUNI.
#define AV_PRIVATE_CP_FIELDS(OP, cp, st)                                                                               \
    CP_ARRAY(OP, cp, (st)->ymca_regs);                                                                                 \
    CP_FIELD(OP, cp, (st)->muni_intcntrl);                                                                             \
    CP_FIELD(OP, cp, (st)->muni_control)

// The substrate-private part: the overlay flag, YMCA and MUNI.
static void part_save_av_private(void *obj, checkpoint_t *cp) {
    av_state_t *st = av_st((config_t *)obj);
    CP_FIELD(system_write_checkpoint_data, cp, st->overlay.armed);
    AV_PRIVATE_CP_FIELDS(system_write_checkpoint_data, cp, st);
}

// Load the private part over the board as built, then the overlay (the layout
// armed it; a post-overlay snapshot drops it).  The lines it derives are a
// restore step (av_restore_lines).
static void part_load_av_private(void *obj, checkpoint_t *cp) {
    config_t *cfg = obj;
    av_state_t *st = av_st(cfg);
    bool overlay = true;
    CP_FIELD(system_read_checkpoint_data, cp, overlay);
    AV_PRIVATE_CP_FIELDS(system_read_checkpoint_data, cp, st);
    if (!overlay)
        av_set_overlay(cfg, false);
}

static const object_life_t av_board_life = {.save = part_save_av_private, .load = part_load_av_private};

static const class_desc_t av_board_class = {
    .name = "av_board",
    .doc = "The AV Quadras' decoder (YMCA, MUNI): the RAM decode, the ROM overlay and the CPU-ID page",
    .life = &av_board_life,
};

// Lines a restore derives from the loaded state: the bus TLB and VIA1's
// outputs.
static void av_restore_lines(config_t *cfg) {
    av_state_t *st = av_st(cfg);
    mmu_invalidate_tlb(st->bus_mmu);
    via_redrive_outputs(st->core.via1);
}

// The machine's objects, in the order they are built (machine_build.h): the
// 68k core with the single VIA (there is no VIA2 chip on this platform), the
// board, the PSC with its sound engine (machine.board.psc), the DSP3210, the
// Cuda with its ADB bus, the MACE, the CIVIC (machine.board.display), Cuda's
// I2C bus with the video digitizer on it, the SuperDrive with the New Age
// FDC (machine.floppy.fdc), and the SCSI bus with Curio's 53C96.
static void av_children(const void *params, struct object_emit *e) {
    const machine_build_params_t *p = params;
    const av_board_t *board = (const av_board_t *)p->profile->board;
    m68k_board_core_children(e, p, &board->desc->common, 0);
    object_emit_with(e, "board", &av_board_class, &machine_board_build_ops, 0, NULL);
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
    object_emit_child(e, "ethernet", &av_mace_class, NULL);
    object_emit_child_at(e, "board", "display", &av_civic_class, NULL);
    // The video digitizer (DMSD + VDC + frame engine) is an I2C target of
    // Cuda, reached through pseudo-command $22 and CIVIC's video-in gates
    object_emit_child_at(e, "cuda", "i2c", &av_i2c_class, NULL);
    object_emit_child_at(e, "cuda.i2c", "digitizer", &av_videoin_class, NULL);
    // The internal SuperDrive and the New Age FDC that drives it.  No memory
    // map: the PSC island decodes the controller (av_io_ranges), so the
    // shared module only carries the drive and its media.
    int drives = p->opts->n_floppies >= 0 ? p->opts->n_floppies : profile_floppy_count(p->profile);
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
                          &(nubus_params_t){.slots = p->profile->nubus_slots, .opts = p->opts});
}

// The board's own work once its devices exist: the typed pointers, the board
// chips moved to their places, VIA1's straps, the RAM banks, the bus
// resolver, the island and the memory layout, NuBus.
static void *av_construct(struct object *self, const void *params, config_t *cfg) {
    (void)params;
    const av_board_t *board = av_board(cfg);
    const av_board_desc_t *desc = board->desc;
    av_state_t *st = calloc(1, sizeof(*st));
    if (!st) {
        LOG(0, "Error: out of memory allocating the machine state for %s", cfg->machine->name);
        return NULL;
    }
    cfg->machine_context = st;
    m68k_board_core_construct(cfg, self, &st->core);
    st->psc = machine_built_child(cfg, self, "psc");
    st->singer = machine_built_child(cfg, machine_built_node(cfg, self, "psc"), "sound");
    st->dsp = machine_built_child(cfg, self, "dsp");
    st->cuda = machine_built_child(cfg, self, "cuda");
    st->enet = machine_built_child(cfg, self, "ethernet");
    st->civic = machine_built_child(cfg, self, "display");
    st->vdc = machine_built_child(cfg, self, "digitizer");
    st->floppy = machine_built_child(cfg, self, "floppy");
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
    machine_node_move(machine_built_node(cfg, self, "fdc"), floppy_object(st->floppy), NULL);

    g_uncached_read_cycles = desc->uncached_read_cycles;
    // Exact-rational phi2: the integer divisor rounds, and on this substrate
    // that rounding is not negligible -- the 840AV lands 0.12% fast, the
    // 660AV 0.27% slow.  via_set_exact_clock installs ticks = cycles x
    // 783360/cpu_hz reduced, which is what the PowerPC families already do.
    via_t *via1 = st->core.via1;
    via_set_exact_clock(via1, cfg->machine->freq);
    // VIA1 idle input levels.  Port A: PA0/PA1 are the POST CheckLoopBack
    // burn-in probe -- held at differing levels so no jumper is detected;
    // PA7 vSCCWrReq idles high (no SCC request).
    via_input(via1, 0, 0, 1);
    via_input(via1, 0, 1, 0);
    via_input(via1, 0, 2, 0);
    via_input(via1, 0, 5, 0);
    via_input(via1, 0, 7, 1);
    // Port B: PB3 is Cuda TREQ (active-low, idle high).  CA1 (60 Hz) and the
    // Cuda CB1/CB2 lines idle high -- the VIA's own power-on state.
    via_input(via1, 1, 3, 1);

    // The installed RAM as the board's banks; the registers start split.
    if (!av_ram_banks(desc, cfg->ram_size, st->bank_size)) {
        LOG(0, "Error: %u MB is no SIMM population of the %s", cfg->ram_size >> 20, cfg->machine->name);
        return NULL;
    }
    av_bank_image(st);
    av_ymca_split(st);

    // The PSC channel-0 pump (the hardware's DREQ/DACK engine).  Registered,
    // not armed: av_scsi_pump_arm() starts it when the guest programs the
    // PSC's SCSI channel, and it stops itself when the channel goes idle.
    scheduler_new_event_type(cfg->scheduler, "av", cfg, "scsi_pump", &av_scsi_pump_event);

    // Bus-side physical resolver for the 040 walker: RAM decoded up to the
    // ROM base, the 2 MB ROM at $40800000.  ram aperture max = $40800000 so
    // RAM-sizing probes above installed memory read $FF, not bus-error.
    st->bus_mmu = m68k_board_build_bus_mmu040(cfg, desc->common.rom_base, desc->common.rom_base, desc->common.rom_end);
    if (!st->bus_mmu)
        return NULL;

    // Bind the I/O island + CPU-ID + ROM aperture, then arm the overlay;
    // VRAM pages + the $50036000 CIVIC alias layer over the flat map.
    av_io_bind(&st->io, cfg, desc);
    av_memory_layout(cfg);
    av_civic_install_memory(cfg, st->civic);

    nubus_map_slots(cfg); // the slot cards' windows, where there are any
    board_io_validate(&st->io, cfg->machine->id);
    cfg->debugger = debug_init();
    return st;
}

// The 68k core's wiring (the SCC and VIA1 reach the PSC's levels, VIA1 drives
// the Cuda), the Cuda on VIA1 keeping the RTC, the PSC's hooks into the DSP,
// the 53C96, the SCC and the MACE, the MACE's AAUI cable, the digitizer on
// Cuda's I2C bus, the New Age on its drive, the restore step and the
// cold-boot IRQ state.
static void av_connect(struct object *self, config_t *cfg) {
    (void)self;
    const av_board_t *board = av_board(cfg);
    av_state_t *st = av_st(cfg);
    checkpoint_t *cp = machine_build_checkpoint();
    m68k_board_core_connect(cfg, &st->core,
                            &(m68k_board_wiring_t){.scc_irq = av_scc_irq,
                                                   .via1_output = board->via1_output,
                                                   .via1_shift_out = board->via1_shift_out,
                                                   .via1_irq = av_via1_irq});
    cuda_connect(st->cuda, st->core.via1, st->core.rtc);
    av_psc_set_dsp_hook(st->psc, av_dsp_overrun_hook, st->dsp);
    line_connect(scsi_53c96_irq_line(st->scsi96), av_scsi96_irq, cfg, NULL);
    // The HAL polls PSC-VIA2 IFR bit 0 for the chip's DREQ (see psc.c).
    av_psc_set_dreq_query(st->psc, (av_psc_dreq_fn)scsi_53c96_dreq, st->scsi96);
    av_psc_set_scsi_touch_hook(st->psc, av_scsi_pump_arm, cfg);
    av_psc_set_scc_touch_hook(st->psc, av_scc_dma_arm, cfg);
    av_enet_connect(st->enet, st->psc, machine_find_role("appletalk", 0));
    av_vdc_attach_cuda(st->vdc, st->cuda);
    av_new_age_attach(st->fdc, st->floppy);
    machine_part_restored(cfg, cp, (machine_part_step_fn)av_restore_lines, cfg);
    machine_irq_cold_reset(cfg, cp);
}

// The family's state goes after its teardown (av_teardown)
static void av_destroy(void *state, config_t *cfg) {
    if (cfg->machine_context == state)
        cfg->machine_context = NULL;
    free(state);
}

static const object_build_ops_t av_build = {
    .children = av_children, .construct = av_construct, .connect = av_connect, .destroy = av_destroy};

// A power cycle's power-on-only half (machine_profile.h): Cuda stays
// powered, but the host side of its VIA1 handshake went down under it, and
// YMCA's bank registers return to their power-on layout.
static void av_power_on(config_t *cfg) {
    cuda_host_power_cycle(av_st(cfg)->cuda);
    av_civic_power_on(av_st(cfg)->civic); // Civic's VRAM goes with main RAM
    av_ymca_split(av_st(cfg)); // the bank registers come up split
}

static void av_bus_reset(config_t *cfg) {
    av_state_t *st = av_st(cfg);
    // Overlay re-arms; the 040's own MMU is reset by cpu_hardware_reset_040.
    m68k_board_overlay_arm(&st->overlay);
    // The AV's BUS mmu is a board part, so it stays on this side.
    if (st->bus_mmu) {
        st->bus_mmu->enabled = false;
        mmu_invalidate_tlb(st->bus_mmu);
    }
    av_civic_reset(st->civic); // sync off until the ROM re-enables video
    // The floppy CONTROLLER; the drive and its media are reset by the shared
    // chain.
    av_new_age_reset(st->fdc);
    // The 53C96 is on /RESET as on PDM and TNT: its configuration and FIFO
    // clear (the bus itself is reset by the shared chain).
    scsi_53c96_reset(st->scsi96);
    // The MACE is on /RESET too: its registers to their reset values and
    // its FIFOs empty (the station address RAM survives).
    av_enet_reset(st->enet);
    system_reset_common_devices(cfg);
}

// What the engine did not build, before it destroys what it did.
static void av_teardown(config_t *cfg) {
    av_state_t *st = av_st(cfg);
    if (st && st->bus_mmu) {
        mmu_delete(st->bus_mmu);
        st->bus_mmu = NULL;
    }
}

// VBL tick: VIA1 CA1 pulse (60 Hz reference) + the PSC's own 60.15 Hz
// level-6 source.
static void av_trigger_vbl(config_t *cfg) {
    av_state_t *st = av_st(cfg);
    via_pulse_c(st->core.via1, 0, 0); // VBL: CA1 low then high
    if (st && st->psc)
        av_psc_tick60(st->psc);
    nubus_tick_vbl(cfg);
    image_tick_all(cfg);
}

// Primary display: the CIVIC scanout (substrate .display hook).
static struct display *av_display(config_t *cfg) {
    av_state_t *st = av_st(cfg);
    return (st && st->civic) ? av_civic_display(st->civic) : NULL;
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

const machine_substrate_t av_substrate = {
    .build = &av_build,
    .bus_reset = av_bus_reset,
    .power_on = av_power_on,
    .teardown = av_teardown,
    .seed = mac_seed_rtc_pram,
    .nubus_slot_irq = av_nubus_slot_irq, // slots C/D/E → PSC SInt bits 3-5
    .trigger_vbl = av_trigger_vbl,
    MAC_SUBSTRATE_HOST_IO,
    MAC_SUBSTRATE_MEDIA_STD,
    .display = av_display,
};

// Public overlay control for checkpoint restore / tests.
void av_set_overlay(config_t *cfg, bool on) {
    if (on)
        m68k_board_overlay_arm(&av_st(cfg)->overlay);
    else
        m68k_board_overlay_drop(&av_st(cfg)->overlay);
}
