// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// tnt.c
// The TNT family substrate (Power Macintosh 7500/8500/9500) — the second
// PowerPC family and the first PCI machine.  See tnt.h.
//
// Memory model (Apple, "Power Macintosh 7500 and 8500 Computers"
// Developer Note, 1995; the shipping ROM's Open Firmware device tree):
//   $00000000-RAM top   main DRAM, contiguous from 0 (Hammerhead-banked
//                       on hardware; Open Firmware sizes it and the tree
//                       is authoritative afterwards)
//   $80000000-$8FFFFFFF Bandit 1 PCI memory space — empty: recoverable
//                       transfer error (bandit.c)
//   $90000000-$9FFFFFFF Chaos/VCI memory space — likewise
//   $F0000000-$F1FFFFFF Chaos bridge + display-bus device space
//   $F2000000-$F2FFFFFF Bandit 1 bridge (config ports at +$800000/+$C00000)
//   $F3000000-$F3FFFFFF Bandit 1 PCI I/O window — Grand Central decodes
//                       the 128 KB at its base (grand_central.c)
//   $F4000000-$F5FFFFFF Bandit 2 (8500/9500 only)
//   $F8000000           Hammerhead register window (hammerhead.c)
//   $FFC00000-$FFFFFFFF the 4 MB ROM (601/604 reset vector $FFF00100 =
//                       image + $300100, the NanoKernel reset entry)
//
// Everything else is decoded by nobody and reads zero; the boot path is
// not expected to touch it (Open Firmware probes only what its drivers
// know, under fault catchers that the claimed windows provide).

#include "tnt.h"
#include "config_seed.h"

#include "cuda.h" // the shared behavioral Cuda model (core/peripherals/)
#include "dbdma.h"

#include "adb.h"
#include "appletalk.h"
#include "checkpoint.h"
#include "debug.h"
#include "floppy.h"
#include "image.h"
#include "log.h"
#include "mac_host_io.h"
#include "machine_build.h"
#include "machine_checkpoint.h"
#include "machine_teardown.h" // the shared config_t-owned delete chain
#include "of_nvram.h"
#include "page_fill.h"
#include "pci.h"
#include "ppc.h"
#include "ppc_build.h"
#include "rtc.h"
#include "scc.h"
#include "scheduler.h"
#include "scsi.h"
#include "scsi_53c96.h"
#include "slot_tables.h"
#include "sound_surface.h"
#include "swim3.h"
#include "sym53c8xx.h" // the fast/wide controllers the ANS slot table seats
#include "via.h"

#include <assert.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

LOG_USE_CATEGORY_NAME("board");

// ============================================================
// Grand Central island interface ($F3000000, 128 KB)
// ============================================================
// The island mixes byte-wide cells ($10/$200 centres) with 32-bit
// little-endian registers; grand_central.c dispatches by block.  16-bit
// access is not a natural size for anything in the chip — decompose into
// bytes, big-endian, matching what the bus would deliver.

//
// The island is PCI pass-through memory behind Bandit 1, mapped directly
// here for speed — so Bandit 1's byte-lane mode (bandit.c, pci.h) has to
// be applied at this edge exactly as the bus windows apply it: with the
// lanes reversed an N-byte access at offset o is the straight access at
// o ^ (8-N) with its bytes reversed.

// Is Bandit 1 reversing its lanes right now?
static inline bool gc_lanes_reversed(config_t *cfg) {
    tnt_state_t *st = tnt_st(cfg);
    return st && st->gc_bus && pci_bus_lane_reverse(st->gc_bus);
}

static uint8_t gc_read8(void *ctx, uint32_t offset) {
    config_t *cfg = (config_t *)ctx;
    if (gc_lanes_reversed(cfg))
        offset ^= 7u;
    return tnt_gc_read8(cfg, offset);
}

static uint8_t gc_peek8(void *ctx, uint32_t offset) {
    config_t *cfg = (config_t *)ctx;
    if (gc_lanes_reversed(cfg))
        offset ^= 7u;
    return tnt_gc_peek8(cfg, offset);
}

static uint16_t gc_peek16(void *ctx, uint32_t offset) {
    config_t *cfg = (config_t *)ctx;
    bool rev = gc_lanes_reversed(cfg);
    if (rev)
        offset ^= 6u;
    uint16_t v = (uint16_t)((tnt_gc_peek8(cfg, offset) << 8) | tnt_gc_peek8(cfg, offset + 1));
    return rev ? __builtin_bswap16(v) : v;
}

static uint32_t gc_peek32(void *ctx, uint32_t offset) {
    config_t *cfg = (config_t *)ctx;
    if (!gc_lanes_reversed(cfg))
        return tnt_gc_peek32(cfg, offset);
    return __builtin_bswap32(tnt_gc_peek32(cfg, offset ^ 4u));
}

static void gc_write8(void *ctx, uint32_t offset, uint8_t value) {
    config_t *cfg = (config_t *)ctx;
    if (gc_lanes_reversed(cfg))
        offset ^= 7u;
    tnt_gc_write8(cfg, offset, value);
}

static uint16_t gc_read16(void *ctx, uint32_t offset) {
    config_t *cfg = (config_t *)ctx;
    bool rev = gc_lanes_reversed(cfg);
    if (rev)
        offset ^= 6u;
    uint16_t v = (uint16_t)((tnt_gc_read8(cfg, offset) << 8) | tnt_gc_read8(cfg, offset + 1));
    return rev ? __builtin_bswap16(v) : v;
}

static void gc_write16(void *ctx, uint32_t offset, uint16_t value) {
    config_t *cfg = (config_t *)ctx;
    if (gc_lanes_reversed(cfg)) {
        offset ^= 6u;
        value = __builtin_bswap16(value);
    }
    tnt_gc_write8(cfg, offset, (uint8_t)(value >> 8));
    tnt_gc_write8(cfg, offset + 1, (uint8_t)value);
}

static uint32_t gc_read32(void *ctx, uint32_t offset) {
    config_t *cfg = (config_t *)ctx;
    if (!gc_lanes_reversed(cfg))
        return tnt_gc_read32(cfg, offset);
    return __builtin_bswap32(tnt_gc_read32(cfg, offset ^ 4u));
}

static void gc_write32(void *ctx, uint32_t offset, uint32_t value) {
    config_t *cfg = (config_t *)ctx;
    if (!gc_lanes_reversed(cfg))
        tnt_gc_write32(cfg, offset, value);
    else
        tnt_gc_write32(cfg, offset ^ 4u, __builtin_bswap32(value));
}

// ============================================================
// Hammerhead window interface ($F8000000)
// ============================================================
// Byte-wide model with big-endian decomposition for wider access — the
// one block on the machine that is NOT little-endian (processor bus).
// Whichever controller the board has answers it (tnt_mc_ops_t).

static uint8_t hh_read8(void *ctx, uint32_t offset) {
    config_t *cfg = (config_t *)ctx;
    return tnt_st(cfg)->mc->read(cfg, offset);
}

static void hh_write8(void *ctx, uint32_t offset, uint8_t value) {
    config_t *cfg = (config_t *)ctx;
    tnt_st(cfg)->mc->write(cfg, offset, value);
}

static uint16_t hh_read16(void *ctx, uint32_t offset) {
    return (uint16_t)((hh_read8(ctx, offset) << 8) | hh_read8(ctx, offset + 1));
}

static uint32_t hh_read32(void *ctx, uint32_t offset) {
    return ((uint32_t)hh_read16(ctx, offset) << 16) | hh_read16(ctx, offset + 2);
}

static void hh_write16(void *ctx, uint32_t offset, uint16_t value) {
    hh_write8(ctx, offset, (uint8_t)(value >> 8));
    hh_write8(ctx, offset + 1, (uint8_t)value);
}

static void hh_write32(void *ctx, uint32_t offset, uint32_t value) {
    hh_write16(ctx, offset, (uint16_t)(value >> 16));
    hh_write16(ctx, offset + 2, (uint16_t)value);
}

// ============================================================
// Chaos-window probe logging (see tnt_memory_layout)
// ============================================================

static uint32_t chaos_probe(void *ctx, uint32_t offset, bool write, unsigned width, uint32_t value) {
    (void)ctx;
    LOG(1, "Chaos window %s%u $%08X%s%s$%08X", write ? "write" : "read", width * 8, TNT_CHAOS_BASE + offset,
        write ? " = " : "", write ? "" : " -> ", write ? value : 0);
    return 0;
}

static uint8_t chaos_probe_read8(void *ctx, uint32_t offset) {
    return (uint8_t)chaos_probe(ctx, offset, false, 1, 0);
}
static uint16_t chaos_probe_read16(void *ctx, uint32_t offset) {
    return (uint16_t)chaos_probe(ctx, offset, false, 2, 0);
}
static uint32_t chaos_probe_read32(void *ctx, uint32_t offset) {
    return chaos_probe(ctx, offset, false, 4, 0);
}
static void chaos_probe_write8(void *ctx, uint32_t offset, uint8_t value) {
    chaos_probe(ctx, offset, true, 1, value);
}
static void chaos_probe_write16(void *ctx, uint32_t offset, uint16_t value) {
    chaos_probe(ctx, offset, true, 2, value);
}
static void chaos_probe_write32(void *ctx, uint32_t offset, uint32_t value) {
    chaos_probe(ctx, offset, true, 4, value);
}

// ============================================================
// Memory layout
// ============================================================

static int tnt_memory_layout(config_t *cfg, checkpoint_t *cp) {
    tnt_state_t *st = tnt_st(cfg);

    // ROM: 4 MB at $FFC00000 (direct read-only pages).
    uint8_t *rom = ram_native_pointer(cfg->memory_map, cfg->ram_size);
    for (uint32_t p = 0; p < (cfg->machine->rom_size >> MEM_PAGE_SHIFT); p++)
        page_fill_identity_sv((TNT_ROM_BASE >> MEM_PAGE_SHIFT) + p, rom + (p << MEM_PAGE_SHIFT), false);

    // Grand Central: the 128 KB island.
    st->gc_interface.read_uint8 = gc_read8;
    st->gc_interface.read_uint16 = gc_read16;
    st->gc_interface.read_uint32 = gc_read32;
    st->gc_interface.write_uint8 = gc_write8;
    st->gc_interface.write_uint16 = gc_write16;
    st->gc_interface.write_uint32 = gc_write32;
    st->gc_interface.peek_uint8 = gc_peek8;
    st->gc_interface.peek_uint16 = gc_peek16;
    st->gc_interface.peek_uint32 = gc_peek32;
    memory_map_add(cfg->memory_map, TNT_GC_BASE, TNT_GC_ISLAND_SIZE, "Grand Central", &st->gc_interface, cfg);

    // Hammerhead: the register window (page granularity is ours; the file
    // answers $000..$7FF and logs above it).
    st->hh_interface.read_uint8 = hh_read8;
    st->hh_interface.read_uint16 = hh_read16;
    st->hh_interface.read_uint32 = hh_read32;
    st->hh_interface.write_uint8 = hh_write8;
    st->hh_interface.write_uint16 = hh_write16;
    st->hh_interface.write_uint32 = hh_write32;
    memory_map_add(cfg->memory_map, TNT_HH_BASE, MEM_PAGE_SIZE, st->mc->name, &st->hh_interface, cfg);

    // PCI: the root first (the bridges create their buses on it), then the
    // bridges themselves — config ports, per-bridge bus, each bridge's own
    // device-11 header and the PCI memory windows.
    cfg->pci = pci_root_create(cfg);
    pci_init(cfg->pci, cfg->machine->pci_slots);
    tnt_bandit_init(cfg);

    // The rest of the Chaos display-bus window, logged open bus until the
    // Control model claims its apertures: reads 0, and every access is
    // recorded so the firmware's probe sequence can be fitted (the R1
    // Hammerhead method).
    st->chaos_probe_interface.read_uint8 = chaos_probe_read8;
    st->chaos_probe_interface.read_uint16 = chaos_probe_read16;
    st->chaos_probe_interface.read_uint32 = chaos_probe_read32;
    st->chaos_probe_interface.write_uint8 = chaos_probe_write8;
    st->chaos_probe_interface.write_uint16 = chaos_probe_write16;
    st->chaos_probe_interface.write_uint32 = chaos_probe_write32;
    memory_map_add(cfg->memory_map, TNT_CHAOS_BASE, TNT_PCI_CFG_ADDR, "Chaos window", &st->chaos_probe_interface, cfg);
    // Without Chaos (the Catalyst board) $F1000000 is Platinum's frame-buffer
    // aperture instead, which its map claims below.
    if (tnt_board(cfg)->has_chaos)
        memory_map_add(cfg->memory_map, TNT_CHAOS_BASE + 0x01000000u, 0x01000000u, "Chaos window hi",
                       &st->chaos_probe_interface, cfg);

    // RAM: wherever the memory controller's bank base registers put the
    // DIMMs (hammerhead.c, platinum.c).  POST sizes them and re-bases them
    // contiguously from 0; Open Firmware then publishes /memory's reg -- the
    // tree is the contract.
    return st->mc->map(cfg, cp);
}

// ============================================================
// DBDMA hooks — guest-physical movers + the channel interrupt line
// ============================================================
// Bus-master DMA: RAM is moved through the host backing store directly
// (descriptors and data buffers live there); anything outside RAM (a
// STORE_QUAD/LOAD_QUAD aimed at a device register) goes through the
// bus's slow path byte by byte.  The CPU MMU is deliberately not in the
// path (the sonic/psc memory-hook precedent).

// The DBDMA port: RAM by memcpy, everything else through the bus.  NOT
// dma_mem_port_physical, which resolves host memory only and reads device
// space as zero (dma_mem.h).
//
// The engine is a bus master behind Bandit 1, so its traffic crosses the
// same reversed lanes as the CPU's when the bridge is in little-endian
// mode: PCI byte n of the transfer is host byte n^7.  The RAM fast path
// stays a memcpy in the straight case; the reversed case walks bytes (the
// XOR never leaves the aligned 8-byte group, so a block inside RAM stays
// inside RAM).
static void tnt_dbdma_mem_read(void *ctx, uint32_t phys, uint8_t *buf, uint32_t len) {
    config_t *cfg = (config_t *)ctx;
    bool rev = gc_lanes_reversed(cfg);
    if (phys < cfg->ram_size && len <= cfg->ram_size - phys) {
        const uint8_t *ram = ram_native_pointer(cfg->memory_map, 0);
        if (!rev)
            memcpy(buf, ram + phys, len);
        else
            for (uint32_t i = 0; i < len; i++)
                buf[i] = ram[(phys + i) ^ 7u];
        return;
    }
    for (uint32_t i = 0; i < len; i++)
        buf[i] = memory_read_uint8_slow(rev ? ((phys + i) ^ 7u) : (phys + i));
}

static void tnt_dbdma_mem_write(void *ctx, uint32_t phys, const uint8_t *buf, uint32_t len) {
    config_t *cfg = (config_t *)ctx;
    bool rev = gc_lanes_reversed(cfg);
    if (phys < cfg->ram_size && len <= cfg->ram_size - phys) {
        uint8_t *ram = ram_native_pointer(cfg->memory_map, 0);
        if (!rev) {
            memory_host_written(ram + phys, len); // bus-master DMA over cached code
            memcpy(ram + phys, buf, len);
        } else {
            // Reversed lanes keep each byte within its aligned doubleword.
            uint32_t lo = phys & ~7u;
            memory_host_written(ram + lo, ((phys + len + 7u) & ~7u) - lo);
            for (uint32_t i = 0; i < len; i++)
                ram[(phys + i) ^ 7u] = buf[i];
        }
        return;
    }
    for (uint32_t i = 0; i < len; i++)
        memory_write_uint8_slow(rev ? ((phys + i) ^ 7u) : (phys + i), buf[i]);
}

// Scalar access (STORE_QUAD/LOAD_QUAD): RAM as the block path; a device
// register as ONE access of the command's width through the bus, the way
// the bridge presents it.  Reversed lanes move an aligned 2- or 4-byte
// unit to the mirrored slot of its doubleword with its bytes reversed.
static void tnt_dbdma_mem_write1(void *ctx, uint32_t phys, uint32_t value, unsigned width) {
    config_t *cfg = (config_t *)ctx;
    if (phys < cfg->ram_size || width == 1 || (phys & (width - 1u))) {
        uint8_t buf[4];
        for (unsigned i = 0; i < width; i++)
            buf[i] = (uint8_t)(value >> ((width - 1 - i) * 8));
        tnt_dbdma_mem_write(ctx, phys, buf, width);
        return;
    }
    bool rev = gc_lanes_reversed(cfg);
    if (width == 2)
        memory_write_uint16_slow(rev ? phys ^ 6u : phys, rev ? __builtin_bswap16((uint16_t)value) : (uint16_t)value);
    else
        memory_write_uint32_slow(rev ? phys ^ 4u : phys, rev ? __builtin_bswap32(value) : value);
}

static uint32_t tnt_dbdma_mem_read1(void *ctx, uint32_t phys, unsigned width) {
    config_t *cfg = (config_t *)ctx;
    if (phys < cfg->ram_size || width == 1 || (phys & (width - 1u))) {
        uint8_t buf[4] = {0, 0, 0, 0};
        tnt_dbdma_mem_read(ctx, phys, buf, width);
        uint32_t v = 0;
        for (unsigned i = 0; i < width; i++)
            v = (v << 8) | buf[i];
        return v;
    }
    bool rev = gc_lanes_reversed(cfg);
    if (width == 2) {
        uint16_t v = memory_read_uint16_slow(rev ? phys ^ 6u : phys);
        return rev ? __builtin_bswap16(v) : v;
    }
    uint32_t v = memory_read_uint32_slow(rev ? phys ^ 4u : phys);
    return rev ? __builtin_bswap32(v) : v;
}

// Channel completion -> Grand Central interrupt n (== channel n), an
// edge event into the fabric.
// A DBDMA channel interrupt is a LEVEL, not a pulse: the channel holds
// its request asserted — visible in Grand Central's Levels register —
// until the host acknowledges it through the interrupt-clear register.
// That is the only way Mac OS can see one at all: the NanoKernel's
// ExtIntHandlerTNT classifies from Levels & Mask and never reads Events,
// so a completion raised as a one-shot event reached the 68k side never.
// The shipping sound driver shows the contract from the other end: it
// acknowledges channel 8 (clear $100) before it starts a program, and
// its completion handler acknowledges again — with a pulse model those
// acknowledges cleared nothing, the handler never ran after the first
// program parked, and every sound after the firmware beep was silence.
static void tnt_dbdma_irq(void *ctx, int chan) {
    tnt_gc_set_source((config_t *)ctx, chan, true);
}

// ============================================================
// VIA1 callbacks — Cuda transport (the PDM/AV pattern, third instance)
// ============================================================

// Port B carries the Cuda handshake (PB3 TREQ in, PB4 BYTEACK out, PB5 TIP
// out — the classic Cuda bit positions); the SR shift-out is a command byte.
static void tnt_via1_output(void *context, uint8_t port, uint8_t value) {
    tnt_state_t *st = tnt_st((config_t *)context);
    cuda_via1_port_output(st ? st->cuda : NULL, port, value);
}

static void tnt_via1_shift_out(void *context, uint8_t byte) {
    tnt_state_t *st = tnt_st((config_t *)context);
    cuda_via1_shift_input(st ? st->cuda : NULL, byte);
}

// VIA1 aggregate IRQ -> Grand Central interrupt 18 (level-sensitive; the
// NanoKernel classifies it to 68k IPL 1).
static void tnt_via1_irq(void *context, bool active) {
    config_t *cfg = (config_t *)context;
    if (tnt_st(cfg))
        tnt_gc_set_source(cfg, TNT_INT_VIA1, active);
}

// SCC chip INT (one line for both channels) -> Grand Central interrupts 15
// (ch A) and 16 (ch B) together; the guest discriminates channels via
// RR2B/RR3 exactly as on every other Mac.  Both classify to 68k IPL 4.
static void tnt_scc_irq(void *context, bool active) {
    config_t *cfg = (config_t *)context;
    if (!tnt_st(cfg))
        return;
    tnt_gc_set_source(cfg, TNT_INT_SCCA, active);
    tnt_gc_set_source(cfg, TNT_INT_SCCB, active);
}

// 53C94 /IRQ -> Grand Central interrupt 12 (level; 68k IPL 2).
// MESH's interrupt line goes to Grand Central's MESH source; its DBDMA data
// phases go to channel 10.  Both used to be reached from inside the model.
static void tnt_mesh_irq(void *ctx, bool level) {
    tnt_gc_set_source((config_t *)ctx, TNT_INT_MESH, level);
}

static void tnt_mesh_dbdma_kick(void *ctx) {
    config_t *cfg = (config_t *)ctx;
    dbdma_kick(tnt_st(cfg)->dbdma, 10);
}

// MESH's interrupt bits changed, and with them channel 10's s-bits: a
// command held by a WAIT on them re-evaluates.  Only a waiting channel is
// kicked -- a data command's own pacing stays with tnt_mesh_dbdma_kick.
static void tnt_mesh_dbdma_status(void *ctx) {
    config_t *cfg = (config_t *)ctx;
    tnt_state_t *st = tnt_st(cfg);
    if (st && st->dbdma && dbdma_waiting(st->dbdma, 10))
        dbdma_kick(st->dbdma, 10);
}

static void tnt_scsi96_irq(void *context, bool active) {
    config_t *cfg = (config_t *)context;
    if (tnt_st(cfg))
        tnt_gc_set_source(cfg, TNT_INT_SCSI0, active);
}

// DBDMA channel-0 device port for the 53C94: the classic DREQ-gated
// pseudo-DMA byte stream.  A channel that ran before the chip raised DREQ
// stalls; the 53C94's register write that raises it kicks the channel
// again (grand_central.c).
static int tnt_scsi0_port_in(void *ctx, uint8_t *buf, int len) {
    tnt_state_t *st = tnt_st((config_t *)ctx);
    int n = 0;
    while (n < len && scsi_53c96_dreq(st->scsi96))
        buf[n++] = scsi_53c96_pdma_read8(st->scsi96);
    return n;
}

static int tnt_scsi0_port_out(void *ctx, const uint8_t *buf, int len) {
    tnt_state_t *st = tnt_st((config_t *)ctx);
    int n = 0;
    while (n < len && scsi_53c96_dreq(st->scsi96))
        scsi_53c96_pdma_write8(st->scsi96, buf[n++]);
    return n;
}

// The 53C94's DREQ, wired to channel 0's device status bit s5: the SCSI
// Manager's HAL polls it (a byte read of channelStatus) to learn that a DMA
// select has reached the command phase and wants the CDB.
#define TNT_SCSI0_SBIT_DREQ 0x20u

static uint8_t tnt_scsi0_port_s_bits(void *ctx) {
    tnt_state_t *st = tnt_st((config_t *)ctx);
    return scsi_53c96_dreq(st->scsi96) ? TNT_SCSI0_SBIT_DREQ : 0;
}

static void tnt_scsi0_port_init(config_t *cfg) {
    dbdma_port_t port = {
        .out = tnt_scsi0_port_out,
        .in = tnt_scsi0_port_in,
        .s_bits = tnt_scsi0_port_s_bits,
        .ctx = cfg,
    };
    dbdma_set_port(tnt_st(cfg)->dbdma, 0, &port);
}

// Hand each fast/wide controller the bus it drives.  The two 53C825As are
// PCI cards the slot table seated (slots 8 and 9 in the Network Server
// profiles), so this runs after pci_seat_slots and after both bus objects
// exist.  Channel 0 gets machine.scsi -- the bus every existing consumer
// knows -- and channel 1 gets machine.scsi2.  A Macintosh board seats
// neither card and this does nothing.
static void tnt_fwscsi_attach(config_t *cfg) {
    struct scsi **bus = tnt_st(cfg)->fw_bus;
    for (const pci_slot_decl_t *d = cfg->machine->pci_slots; d && d->slot; d++) {
        // A 53C825A card in a socket brings its own bus (machine_card_scsi_buses).
        if (d->kind == PCI_SLOT_SOCKET)
            continue;
        sym53c8xx_t *chip = sym53c8xx_from_device(pci_slot_device(cfg->pci, d->slot));
        if (!chip)
            continue;
        if (chip->channel < 0 || chip->channel > 1) {
            LOG(0, "53C825A in slot %d declares channel %d, which no bus serves", d->slot, chip->channel);
            continue;
        }
        sym53c8xx_attach_bus(chip, bus[chip->channel]);
        LOG(1, "fast/wide channel %d bound to %s", chip->channel, chip->channel ? "machine.scsi2" : "machine.scsi");
    }
}

// ============================================================
// Substrate lifecycle
// ============================================================

// The NVRAM part is NON-VOLATILE: an 8 KB store whose content survives
// power cycles, and it does so here for the hardware's own reason --
// machine.restart (the power switch) and machine.reset never destroy the
// machine, so the part is simply never touched.  A new machine
// (machine.boot) gets a new part; nothing carries a store
// across a teardown.  That rule is the fix for #112: the store used to ride
// a process-lifetime holder across every teardown, and a run stopped part-
// way through Open Firmware's format of a blank store left it torn.
//
// A new Macintosh board's part is not blank: it holds the store its own
// firmware formats (of_nvram.h) -- a valid Open Firmware partition and the
// ROM's parameter RAM defaults -- so the firmware skips its format pass and
// the FIRST boot can match a boot driver (XPRAM $77 "Default OS" = 1) and
// reach the startup volume.  On a blank store it could not: the format
// clears the PRAM partition, and only the second boot found a disk.
//
// The Network Server still starts blank.  Its firmware versions and their
// defaults are not characterised, and its POST caches the DIMM sizing in
// the store; rows that need the second boot (suite-ans's ans500-diag-floppy)
// take it with machine.restart.  A checkpoint restore loads the store from
// the gc blob.
static void tnt_nvram_factory(config_t *cfg) {
    tnt_state_t *st = tnt_st(cfg);
    if (!st)
        return;
    if (tnt_board(cfg)->kind == TNT_BOARD_MAC)
        of_nvram_factory(st->gc->nvram, &of_nvram_defaults_tnt);
    else
        memset(st->gc->nvram, 0, TNT_NVRAM_SIZE);
}

// Clear the non-volatile store -- what pulling the battery does: the store
// goes back to what a new board carries (above).
//
// Apple, Network Server Hardware Developer Notes, §2.7: "Removal of a
// battery from the Main Logic Board will reset all parameter and NVRAM to
// default values."  It is the machine's own documented way back to a virgin
// configuration, and it is a real need rather than a test convenience: the
// ROM caches its DIMM sizing and its Open Firmware environment in there, so
// a store written by one model is not necessarily meaningful to another.
void tnt_nvram_clear(config_t *cfg) {
    tnt_nvram_factory(cfg);
    LOG(1, "NVRAM cleared (battery removed)");
}

// Checkpoint parts of the TNT board's own (machine_parts.h), each the block of
// one node in machine.board.

// Hammerhead's register file, powered on on every board (machine.board.hammerhead,
// or machine.board.platinum with Platinum's own state after it).  The DIMM
// inventory (bank sizes and host-RAM offsets) is construction data, carved
// from the profile's RAM size by tnt_hh_init: the file's copy is read past,
// never trusted, since the remap points page entries at ram + bank_host_off.
static void part_save_tnt_mc(void *obj, checkpoint_t *cp) {
    tnt_state_t *st = tnt_st((config_t *)obj);
    CP_FIELD(system_write_checkpoint_data, cp, *st->hh);
    if (st->video->save)
        st->video->save(st, cp);
}

// Load the memory controller over the board as built.
static void part_load_tnt_mc(void *obj, checkpoint_t *cp) {
    tnt_state_t *st = tnt_st((config_t *)obj);
    tnt_hammerhead_t hh_built = *st->hh;
    CP_FIELD(system_read_checkpoint_data, cp, *st->hh);
    memcpy(st->hh->bank_size, hh_built.bank_size, sizeof st->hh->bank_size);
    memcpy(st->hh->bank_host_off, hh_built.bank_host_off, sizeof st->hh->bank_host_off);
    // The board video's own state, which keeps its construction data the
    // same way (Platinum's DIMM inventory and strap).
    if (st->video->load)
        st->video->load(st, cp);
}

// A bridge's mode registers (Bandit, or Chaos), and a Bandit's own PCI header.
static void part_save_tnt_bridge(void *obj, checkpoint_t *cp) {
    tnt_bandit_t *b = obj;
    CP_FIELD(system_write_checkpoint_data, cp, b->cfg_addr);
    CP_FIELD(system_write_checkpoint_data, cp, b->mode_select);
    if (!b->is_chaos)
        CP_FIELD(system_write_checkpoint_data, cp, b->self_dev.cfg);
}

// Loads a bridge's mode registers.
static void part_load_tnt_bridge(void *obj, checkpoint_t *cp) {
    tnt_bandit_t *b = obj;
    CP_FIELD(system_read_checkpoint_data, cp, b->cfg_addr);
    CP_FIELD(system_read_checkpoint_data, cp, b->mode_select);
    if (!b->is_chaos)
        CP_FIELD(system_read_checkpoint_data, cp, b->self_dev.cfg);
}

// A restore: the memory controller's bank bases and the bridges' lanes.
static void tnt_board_restored(void *ctx) {
    config_t *cfg = ctx;
    tnt_state_t *st = tnt_st(cfg);
    if (st->mc->board_restored)
        st->mc->board_restored(cfg); // the restored bank bases
    tnt_bandit_modes_restored(cfg); // the buses are rebuilt, not restored
}

// Control and the on-board VRAM where the board has any.  A Network
// Server's video is a PCI card in a socket, so `vram` is NULL and the block
// is absent on both sides.
#define TNT_CONTROL_CP_FIELDS(OP, cp, st)                                                                              \
    CP_FIELD(OP, cp, (st)->control);                                                                                   \
    if ((st)->vram)                                                                                                    \
    OP((cp), (st)->vram, TNT_VRAM_SIZE)

// Saves Control and its VRAM.
static void part_save_tnt_control(void *obj, checkpoint_t *cp) {
    tnt_state_t *st = tnt_st((config_t *)obj);
    TNT_CONTROL_CP_FIELDS(system_write_checkpoint_data, cp, st);
}

// Load Control over the board as built.  The monitor strap is not chip
// state: it was set at construction from the slot entry
// (tnt_control_init), and the saved copy does not replace it.
static void part_load_tnt_control(void *obj, checkpoint_t *cp) {
    tnt_state_t *st = tnt_st((config_t *)obj);
    uint8_t mon_grounded = st->control.mon_grounded;
    TNT_CONTROL_CP_FIELDS(system_read_checkpoint_data, cp, st);
    st->control.mon_grounded = mon_grounded;
}

// The floppy controller (its plain-data prefix) with its DBDMA byte ring.
#define TNT_SWIM3_CP_FIELDS(OP, cp, st)                                                                                \
    SWIM3_CP(OP, cp, &(st)->fdc->swim3);                                                                               \
    CP_FIELD(OP, cp, (st)->fdc->fdport.ring)

// Saves the SWIM3 and its ring.
static void part_save_tnt_swim3(void *obj, checkpoint_t *cp) {
    tnt_state_t *st = tnt_st((config_t *)obj);
    TNT_SWIM3_CP_FIELDS(system_write_checkpoint_data, cp, st);
}

// Loads the SWIM3 and its ring.
static void part_load_tnt_swim3(void *obj, checkpoint_t *cp) {
    tnt_state_t *st = tnt_st((config_t *)obj);
    TNT_SWIM3_CP_FIELDS(system_read_checkpoint_data, cp, st);
}

// Saves the MACE (machine.board.pci_bridge[0].gc.ethernet).
static void part_save_tnt_mace(void *obj, checkpoint_t *cp) {
    MACE_CP(system_write_checkpoint_data, cp, (mace_t *)obj);
}

// Loads the MACE.
static void part_load_tnt_mace(void *obj, checkpoint_t *cp) {
    MACE_CP(system_read_checkpoint_data, cp, (mace_t *)obj);
}

// A restore: the SWIM3's pointer tail, and the mesh/53C94 lines folded into the fabric.
static void tnt_io_restored(void *ctx) {
    config_t *cfg = ctx;
    tnt_swim3_bind(cfg);
    tnt_gc_recompute(cfg);
}

// A restore: every PCI device loaded its config header; its decode waits for
// the bus windows, which the build made.
static void tnt_pci_restored(void *ctx) {
    pci_replay_decode(((config_t *)ctx)->pci);
}

// A restore: VIA1's outputs, the fabric's lines and the board video's
// derived views, from the loaded registers.
static void tnt_av_restored(void *ctx) {
    config_t *cfg = ctx;
    via_redrive_outputs(tnt_st(cfg)->core.via1);
    tnt_gc_recompute(cfg);
    tnt_st(cfg)->video->restored(cfg);
}

// === The board's nodes =======================================================

static const class_desc_t tnt_board_class = {
    .name = "tnt_board",
    .doc = "The TNT board: its memory controller, its bridges and the I/O controller behind the first",
};

// Control and the on-board VRAM where the board has any: the display node on
// the Macintosh boards with Chaos (machine.board.display_bridge.display);
// elsewhere only its clock synthesiser is live (Cuda hands it every I2C
// write), and the board's block carries that.
static const object_life_t tnt_control_life = {.save = part_save_tnt_control, .load = part_load_tnt_control};
static const class_desc_t tnt_board_control_class = {
    .life = &tnt_control_life,
    .name = "tnt_board_control",
    .doc = "The TNT board: its memory controller, its bridges, the I/O controller behind the first, and Control's "
           "clock synthesiser",
};
static void *tnt_control_construct(struct object *self, const void *params, config_t *cfg) {
    (void)params;
    object_set_data(self, cfg);
    return self; // Control is a device on the Chaos bus (its factory made it)
}
static const object_build_ops_t tnt_control_build = {.construct = tnt_control_construct};

// A plain allocation freed whole.
static void tnt_free_destroy(void *state, config_t *cfg) {
    (void)cfg;
    free(state);
}

// The memory controller: Hammerhead's register file (and the 7200's
// Platinum beside it), the node's data the machine (its block spans the
// board video's construction data).
static const object_life_t tnt_mc_life = {.save = part_save_tnt_mc, .load = part_load_tnt_mc};
static void *tnt_mc_construct(struct object *self, const void *params, config_t *cfg) {
    (void)params;
    object_set_data(self, cfg);
    return calloc(1, sizeof(tnt_mc_state_t));
}
static const object_build_ops_t tnt_mc_build = {.construct = tnt_mc_construct, .destroy = tnt_free_destroy};

static const class_desc_t tnt_hammerhead_class = {
    .build = &tnt_mc_build,
    .life = &tnt_mc_life,
    .name = "hammerhead",
    .doc = "Hammerhead: the memory and L2 cache controller, the bus arbiter and the IPI register",
};

static const class_desc_t tnt_platinum_class = {
    .build = &tnt_mc_build,
    .life = &tnt_mc_life,
    .name = "platinum",
    .doc = "Platinum: the Catalyst board's memory controller and video",
};

// A bridge: its mode registers (the board wires its ports and bus as it
// lays out the memory map, tnt_bandit_*).
static const object_life_t tnt_bridge_life = {.save = part_save_tnt_bridge, .load = part_load_tnt_bridge};
static void *tnt_bridge_construct(struct object *self, const void *params, config_t *cfg) {
    (void)self;
    (void)params;
    (void)cfg;
    return calloc(1, sizeof(tnt_bandit_t));
}
static const object_build_ops_t tnt_bridge_build = {.construct = tnt_bridge_construct, .destroy = tnt_free_destroy};

static const class_desc_t tnt_bandit_class = {
    .build = &tnt_bridge_build,
    .life = &tnt_bridge_life,
    .name = "bandit",
    .doc = "Bandit, a PCI host bridge",
};

static const class_desc_t tnt_chaos_class = {
    .build = &tnt_bridge_build,
    .life = &tnt_bridge_life,
    .name = "chaos",
    .doc = "Chaos, the display-bus bridge Control sits behind",
};

static const member_t tnt_control_members[] = {
    {.kind = MK_ATTR,
     .name = "depth",
     .doc = "The depth Control's driver saved in the NVRAM, in bpp (8/16/32; 0 = not saved yet), read at boot",
     .attr = {.type = VK_UINT, .get = tnt_control_attr_depth, .set = tnt_control_attr_depth_set}},
};

static const class_desc_t tnt_control_class = {
    .build = &tnt_control_build,
    .life = &tnt_control_life,
    .name = "control",
    .members = tnt_control_members,
    .n_members = sizeof tnt_control_members / sizeof tnt_control_members[0],
    .role = "display",
    .doc = "Control, the on-board video, with its VRAM and the clock synthesiser on Cuda's I2C bus",
};

// Grand Central's DBDMA engine; the board attaches its memory port and its
// interrupt.  No device ports yet: each datapath registers its port as it
// lands; until then a channel's data commands stall honestly.
static const object_life_t tnt_dbdma_life = {.save = part_save_dbdma, .load = part_load_dbdma};
static void *tnt_dbdma_construct(struct object *self, const void *params, config_t *cfg) {
    (void)self;
    (void)params;
    (void)cfg;
    return dbdma_init(DBDMA_CHANNELS_GRAND_CENTRAL);
}
static void tnt_dbdma_destroy(void *state, config_t *cfg) {
    (void)cfg;
    dbdma_delete(state);
}
static const object_build_ops_t tnt_dbdma_build = {.construct = tnt_dbdma_construct, .destroy = tnt_dbdma_destroy};
static const class_desc_t tnt_dbdma_class = {
    .build = &tnt_dbdma_build,
    .life = &tnt_dbdma_life,
    .name = "dbdma",
    .doc = "Grand Central's DBDMA engine: eleven channels",
};

// The on-board MACE; the board wires its interrupt and its channels.
static const object_life_t tnt_mace_life = {.save = part_save_tnt_mace, .load = part_load_tnt_mace};
static void *tnt_mace_construct(struct object *self, const void *params, config_t *cfg) {
    (void)self;
    (void)params;
    (void)cfg;
    return mace_init();
}
static void tnt_mace_destroy(void *state, config_t *cfg) {
    (void)cfg;
    mace_delete(state);
}
static const object_build_ops_t tnt_mace_build = {.construct = tnt_mace_construct, .destroy = tnt_mace_destroy};
static const class_desc_t tnt_mace_class = {
    .build = &tnt_mace_build,
    .life = &tnt_mace_life,
    .name = "mace",
    .role = "ethernet",
    .doc = "MACE, the on-board Ethernet",
};

// The SWIM3 with its DBDMA byte ring, the node's data the machine; the
// board binds it to the drive and channel 1 (tnt_swim3_bind, tnt_swim3_init).
static const object_life_t tnt_fdc_life = {.save = part_save_tnt_swim3, .load = part_load_tnt_swim3};
static void *tnt_fdc_construct(struct object *self, const void *params, config_t *cfg) {
    (void)params;
    tnt_fdc_t *fdc = calloc(1, sizeof *fdc);
    if (!fdc)
        return NULL;
    object_set_data(self, cfg);
    tnt_swim3_register_events(fdc, cfg->scheduler);
    return fdc;
}
static void tnt_fdc_destroy(void *state, config_t *cfg) {
    scheduler_forget_source(cfg->scheduler, &((tnt_fdc_t *)state)->swim3);
    free(state);
}
static const object_build_ops_t tnt_fdc_build = {.construct = tnt_fdc_construct, .destroy = tnt_fdc_destroy};
static const class_desc_t tnt_fdc_class = {
    .build = &tnt_fdc_build,
    .life = &tnt_fdc_life,
    .name = "swim3_fdc",
    .role = "floppy_fdc",
    .doc = "The SWIM3 floppy controller, on Grand Central's DBDMA channel 1",
};

static const object_life_t tnt_scsi_curio_life = {.save = part_save_scsi96, .load = part_load_scsi96};
static void *tnt_scsi_curio_construct(struct object *self, const void *params, config_t *cfg) {
    (void)self;
    (void)params;
    scsi_53c96_t *chip = scsi_53c96_init(cfg->scheduler, 25000000);
    if (chip)
        scsi_53c96_set_bus_master(chip, true); // Grand Central DBDMA channel 0
    return chip;
}
static void tnt_scsi_curio_destroy(void *state, config_t *cfg) {
    (void)cfg;
    scsi_53c96_delete(state);
}
static const object_build_ops_t tnt_scsi_curio_build = {.construct = tnt_scsi_curio_construct,
                                                        .destroy = tnt_scsi_curio_destroy};
static const class_desc_t tnt_scsi_curio_class = {
    .build = &tnt_scsi_curio_build,
    .life = &tnt_scsi_curio_life,
    .name = "ncr53c96",
    .role = "scsi_controller",
    .doc = "The 53C94 in Curio (no bus attached on the Network Servers: every select times out)",
};

// Place the chips the shared code made under Grand Central, in the tree's order.
static void tnt_place_nodes(config_t *cfg) {
    tnt_state_t *st = tnt_st(cfg);
    struct object *gc = st->gc_object;
    machine_node_move(via_object(st->core.via1), gc, NULL);
    machine_node_move(cuda_object(st->cuda), gc, NULL);
    machine_node_move(rtc_object(st->core.rtc), gc, NULL);
    machine_node_move(scc_object(st->core.scc), gc, NULL);
    machine_node_move(floppy_object(st->floppy), gc, NULL);
}

// CPI 2: a real 601/604 under Mac OS sustains well under one instruction per
// clock (cache misses, the 68k emulator's dispatch); CPI 1 over-modeled the
// chip and demanded 100+ host MIPS to pace real time -- beyond what the wasm
// build delivers, which surfaced as stretched guest time and a jumpy,
// accelerated-step mouse.
#define TNT_CPI 2

// The ESCC cell behind the Grand Central decode, reachable through two
// apertures (legacy +$12000 for the 68k Serial Driver, ESCC +$13000 for Open
// Firmware/native drivers -- grand_central.c).  Clocks follow the PDM values
// pending a TNT-specific measurement.  The chip's one INT line fans to Grand
// Central interrupts 15/16 (ch A/B) -- per-channel splitting belongs to the
// serial datapath.
//
// AppleTalk rides the SCC's LocalTalk channel.  LocalTalk is the only
// AppleTalk path these machines have here: the MACE (tnt_mace.c) has no cable
// bound, so there is no EtherTalk to prefer.  NOTE: the stack has only ever
// been exercised against a Mac Plus guest (tests/integration/appletalk-*), so
// this wires the family up rather than proving it.
//
// VIA1: one real 6522 behind the Grand Central decode, byte-wide on $200
// centres.  Timer clock: 783.36 kHz is the classic rate and the starting
// assumption -- the actual TNT VIA input clock is pinned at the ladder's
// tick-rate rung (T8).
static const ppc_lowspeed_opts_t tnt_lowspeed = {
    .scc_irq = tnt_scc_irq,
    .scc_rtxc_hz = 3672000,
    .via1_output = tnt_via1_output,
    .via1_shift_out = tnt_via1_shift_out,
    .via1_irq = tnt_via1_irq,
};

// The machine's objects, in the order they are built (machine_build.h): the
// PowerPC core (its I/O cells end up under Grand Central), the board with
// its bridges (Chaos where there is one, machine.board.display_bridge; the
// Bandits, machine.board.pci_bridge[k]) and its memory controller, Grand
// Central behind the first Bandit with its store, its DBDMA engine, the
// SuperDrive and its SWIM3, the MACE on the Macintosh boards, and the
// Network Servers' GBUS island and front-panel LCD.
static void tnt_children(const void *params, struct object_emit *e) {
    const machine_build_params_t *p = params;
    const tnt_board_desc_t *bd = (const tnt_board_desc_t *)p->profile->board;
    ppc_core_children(e, p, TNT_CPI, "board.pci_bridge[0].gc");
    bool control_node = bd->has_chaos && bd->kind == TNT_BOARD_MAC;
    object_emit_with(e, "board", control_node ? &tnt_board_class : &tnt_board_control_class, &machine_board_build_ops,
                     0, NULL);
    bool plat = bd->mc == &tnt_platinum_mc;
    object_emit_child_at(e, "board", plat ? "platinum" : "hammerhead",
                         plat ? &tnt_platinum_class : &tnt_hammerhead_class, NULL);
    if (bd->has_chaos)
        object_emit_child_at(e, "board", "display_bridge", &tnt_chaos_class, NULL);
    if (control_node)
        object_emit_child_at(e, "board.display_bridge", "display", &tnt_control_class, NULL);
    for (int k = 0; k < bd->bandit_count; k++)
        object_emit_entry_at(e, "board", "pci_bridge", k, &tnt_bandit_class, NULL, 0, NULL);
    const char *gc = "board.pci_bridge[0].gc";
    object_emit_child_at(e, "board.pci_bridge[0]", "gc", &tnt_gc_class, NULL);
    object_emit_child_at(e, gc, "nvram", &tnt_nvram_class, NULL);
    object_emit_child_at(e, gc, "dma", &tnt_dbdma_class, NULL);
    // The internal SuperDrive behind SWIM3: the shared floppy module owns the
    // drive and media, the shared SWIM3 model the chip.  No memory map of its
    // own: the island decodes it.
    int drives = p->opts->n_floppies >= 0 ? p->opts->n_floppies : profile_floppy_count(p->profile);
    object_emit_with_at(e, gc, "floppy", floppy_class_for(FLOPPY_TYPE_SWIM3),
                        floppy_class_for(FLOPPY_TYPE_SWIM3)->build, sizeof(floppy_params_t),
                        &(floppy_params_t){.type = FLOPPY_TYPE_SWIM3, .n_drives = drives});
    object_emit_child_at(e, "board.pci_bridge[0].gc.floppy", "fdc", &tnt_fdc_class, NULL);
    if (bd->has_gbus) {
        object_emit_child_at(e, gc, "gbus", &tnt_gbus_class, NULL);
        object_emit_child_at(e, gc, "lcd", &tnt_lcd_class, NULL);
    } else {
        object_emit_child_at(e, gc, "ethernet", &tnt_mace_class, NULL);
    }
    // The AWACS sound face on channel 8 (Open Firmware's beep is the first
    // exerciser, long before the 68k chime)
    object_emit_with_at(e, gc, "sound", sound_class_named("davbus"), &tnt_awacs_build_ops, 0, NULL);
    // SCSI.  The 53C94 in Curio (25 MHz, the OF clock-frequency; Grand
    // Central DBDMA channel 0 is its bus master) and, on the Macintosh boards
    // with one, MESH.  hd= media land on `scsi`: the MESH internal bus where
    // there is one (boot disks are internal on the real machines), and the
    // 53C94 drives `scsi2`, the internal CD-ROM drive and the external DB-25
    // chain ("a SCSI bus for external SCSI devices and for the internal
    // CD-ROM drive", Power Macintosh 7500/8500 Developer Note, S3).  The
    // Catalyst board (7200) has no MESH and so one bus: the 53C94 drives
    // `scsi` itself ("One bus, 5 MB per sec. transfer rates for internal and
    // external SCSI devices", Power Macintosh 7200 Developer Note, Table
    // 1-1).
    if (bd->kind == TNT_BOARD_MAC) {
        object_emit_entry_at(e, gc, "scsi", 0, &scsi_class, &machine_scsi_build_ops, sizeof(machine_scsi_params_t),
                             &(machine_scsi_params_t){.bus_id = bd->has_mesh ? "scsi2" : "scsi",
                                                      .ncr53c96_hz = 25000000,
                                                      .bus_master = true});
        if (bd->has_mesh)
            object_emit_entry_at(e, gc, "scsi", 1, &scsi_class, &machine_scsi_build_ops, sizeof(machine_scsi_params_t),
                                 &(machine_scsi_params_t){.bus_id = "scsi", .mesh = true});
        return;
    }
    // The Network Servers carry TWO fast/wide buses, driven by the 53C825A
    // PCI controllers (tnt_fwscsi_attach): `scsi` is channel 0 (Open
    // Firmware's `scsi-int`, bays 0-3, the `disk0`..`disk3` aliases), so
    // hd= / cd= and every consumer of machine.scsi land where the boot disk
    // goes; channel 1 (`scsi-int2`, bays 4-6 plus the 700's two rear drives)
    // is `scsi2`.  Their 53C94 has no bus attached: every select times out,
    // the empty-chain presentation.
    object_emit_with(e, "scsi", &scsi_class, &machine_scsi_build_ops, sizeof(machine_scsi_params_t),
                     &(machine_scsi_params_t){0});
    object_emit_with(e, "scsi2", &scsi_class, &machine_scsi_build_ops, sizeof(machine_scsi_params_t),
                     &(machine_scsi_params_t){0});
    object_emit_entry_at(e, gc, "scsi", 0, &tnt_scsi_curio_class, NULL, 0, NULL);
}

static void *tnt_construct(struct object *self, const void *params, config_t *cfg) {
    (void)params;
    checkpoint_t *cp = machine_build_checkpoint();
    tnt_state_t *st = calloc(1, sizeof(*st));
    if (!st) {
        LOG(0, "Error: out of memory allocating the machine state for %s", cfg->machine->name);
        return NULL;
    }
    cfg->machine_context = st;
    const tnt_board_desc_t *bd = tnt_board(cfg);
    // The board's chips (tnt.h): Hammerhead and Control unless it names others.
    st->mc = bd->mc ? bd->mc : &tnt_hammerhead_mc;
    st->video = bd->video ? bd->video : &tnt_control_video;
    struct object *board = machine_built_node(cfg, self, "board");
    tnt_mc_state_t *mcs = machine_built_child(cfg, self, st->mc == &tnt_platinum_mc ? "platinum" : "hammerhead");
    st->hh = &mcs->hh;
    st->plat = &mcs->plat;
    int nb = 0;
    if (bd->has_chaos)
        st->bridge[nb++] = machine_built_child(cfg, self, "display_bridge");
    for (int k = 0; k < bd->bandit_count; k++)
        st->bridge[nb++] = machine_built_state(cfg, machine_indexed_entry(cfg, board, "pci_bridge", k));
    st->gc = machine_built_child(cfg, self, "gc");
    st->gc_object = machine_built_node(cfg, self, "gc");
    // Grand Central sits behind the first Bandit
    machine_node_move(st->gc_object, machine_indexed_entry(cfg, board, "pci_bridge", 0), NULL);
    st->nvram_object = machine_built_node(cfg, self, "nvram");
    st->dbdma = machine_built_child(cfg, self, "dma");
    st->floppy = machine_built_child(cfg, self, "floppy");
    st->fdc = machine_built_child(cfg, self, "fdc");
    st->mace = machine_built_child(cfg, self, "ethernet");
    st->gbus = machine_built_child(cfg, self, "gbus");
    st->lcd = machine_built_child(cfg, self, "lcd");
    st->board_object = machine_built_node(cfg, self, "gbus");
    st->lcd_object = machine_built_node(cfg, self, "lcd");
    st->snd = machine_built_child(cfg, self, "sound");
    struct object *gc_node = st->gc_object;
    if (bd->kind == TNT_BOARD_MAC) {
        st->scsi96 = scsi_controller(machine_built_state(cfg, machine_indexed_entry(cfg, gc_node, "scsi", 0)));
        st->mesh = scsi_controller(machine_built_state(cfg, machine_indexed_entry(cfg, gc_node, "scsi", 1)));
    } else {
        st->scsi96 = machine_built_state(cfg, machine_indexed_entry(cfg, gc_node, "scsi", 0));
        st->fw_bus[0] = machine_built_child(cfg, self, "scsi");
        st->fw_bus[1] = machine_built_child(cfg, self, "scsi2");
    }
    tnt_nvram_factory(cfg); // a checkpoint restores over it
    // The bridges hold the PCI buses: pci_bridge[k] for Bandit k+1, the
    // display bridge the VCI bus
    for (int k = 0; k < bd->bandit_count; k++)
        machine_set_slot_holder(cfg, MACHINE_SLOTS_PCI, k == 0 ? TNT_PCI_BUS_1 : TNT_PCI_BUS_2,
                                machine_indexed_entry(cfg, board, "pci_bridge", k));
    struct object *display_bridge = machine_built_node(cfg, self, "display_bridge");
    if (display_bridge)
        machine_set_slot_holder(cfg, MACHINE_SLOTS_PCI, TNT_PCI_BUS_VCI, display_bridge);

    // No 68k MMU owns this machine's page table, so host-backed regions
    // that core code registers on the bus map are filled through our filler.
    // Time: the 601's RTC input keeps the PDM 7.8336 MHz assumption until
    // ladder rung T2 proves otherwise; the 604's timebase/DEC tick at a
    // quarter of the bus clock (Motorola, MPC604UM/AD, S1.3.2.2).
    const int cpu_model = cfg->machine->cpu_model;
    const ppc_core_opts_t core = {
        .fill_page = page_fill_identity_sv,
        .cpi = TNT_CPI,
        .tb_hz = (cpu_model == CPU_MODEL_PPC601) ? 7833600u : bd->bus_hz / 4u,
    };
    ppc_core_construct(cfg, self, &core, &tnt_lowspeed, &st->core);

    // The behavioral Cuda (firmware 2.37 -- the same 341S0788 part as the AV
    // and PDM machines) on the VIA1 shift register + PB3/4/5.  Control's
    // pixel-clock synthesiser hangs off its I2C bus (device $50): the video
    // driver programs it with three RdWrIIC packets per mode-set, and the
    // retrace period derives from what it wrote.
    st->cuda = st->core.cuda;
    cuda_attach_i2c_write(st->cuda, tnt_control_i2c_write, cfg);

    // The DBDMA engine behind the island's +$8000 channel windows, the
    // floppy on channel 1, the ESCC's ports and the MACE's.
    static const dma_mem_port_t dbdma_port = {
        .read = tnt_dbdma_mem_read1,
        .write = tnt_dbdma_mem_write1,
        .read_block = tnt_dbdma_mem_read,
        .write_block = tnt_dbdma_mem_write,
    };
    dma_mem_port_t port = dbdma_port;
    port.ctx = cfg;
    dbdma_set_memory_port(st->dbdma, &port);
    dbdma_set_irq_hook(st->dbdma, tnt_dbdma_irq, cfg);
    tnt_swim3_bind(cfg);
    tnt_swim3_init(cfg);
    tnt_scc_dma_init(cfg);
    if (st->mace)
        tnt_mace_init(cfg);

    // The AWACS cell's channels 8 and 9
    tnt_awacs_connect(cfg);
    if (st->video->register_events)
        st->video->register_events(cfg);

    // Board state + memory map.  Hammerhead's register file is powered on
    // on every board: it is in the memory controller's block whatever the
    // controller.
    tnt_hh_init(cfg);
    tnt_gc_init(cfg);
    tnt_gc_io_bind(cfg); // the island byte decode; construction only, not on reset
    // The Network Server's GBUS island -- powered on before the memory
    // layout so the LCD is answering from the very first POST write.  That
    // ordering is the whole point of it: POST establishes its LCD path
    // before it sizes DRAM, so the panel is the only narrator during the
    // phase most likely to break.
    if (bd->has_gbus) {
        tnt_gbus_init(cfg);
        tnt_lcd_reset(cfg);
    }
    if (tnt_memory_layout(cfg, cp) != 0)
        return NULL;

    // The PCI slot walk: seats every device the machine's slot table names
    // — Control (the BUILTIN video entry, whose factory allocates its VRAM
    // and display) and any card the boot document names for a socket — then
    // projects the whole topology into the object model.
    pci_seat_slots(cfg->pci, cp);

    // The PCI memory windows come after the walk: $90000000 goes to Chaos
    // or to Bandit 2 depending on whether the VCI bus seated anything.
    tnt_bandit_claim_memory(cfg);
    machine_part_restored(cfg, cp, tnt_board_restored, cfg);
    // Every PCI device read its config header with its own part; its decode
    // waits for the bus windows, which exist now.
    machine_part_restored(cfg, cp, tnt_pci_restored, cfg);

    machine_part_restored(cfg, cp, tnt_av_restored, cfg);

    // The 53C94's interrupt, and MESH's: its interrupt, its DBDMA kicks and
    // its channel-10 port.
    line_connect(scsi_53c96_irq_line(st->scsi96), tnt_scsi96_irq, cfg, NULL);
    if (st->mesh) {
        line_connect(mesh_irq_line(st->mesh), tnt_mesh_irq, cfg, NULL);
        mesh_set_dbdma_kick(st->mesh, tnt_mesh_dbdma_kick, cfg);
        mesh_set_dbdma_status_kick(st->mesh, tnt_mesh_dbdma_status);
        dbdma_port_t mesh_port = {
            .out = mesh_port_out,
            .in = mesh_port_in,
            .s_bits = mesh_dbdma_s_bits,
            // MESH pops straight off the SCSI bus, so it never returns
            // short and the channel would run a whole transfer inside one
            // register store; the burst makes it yield and MESH's own pump
            // kicks it back on the bus's cadence.
            .burst = MESH_DMA_BURST,
            .ctx = st->mesh,
        };
        dbdma_set_port(st->dbdma, 10, &mesh_port);
    }

    machine_part_restored(cfg, cp, tnt_io_restored, cfg);
    // MESH is a Macintosh-only cell.  The Network Servers deleted it — two
    // 53C825A PCI controllers carry the internal fast/wide buses instead —
    // so the board flag gates construction, the island decode
    // (grand_central.c) and DBDMA channel 10, which simply goes unused
    // there along with TNT_INT_MESH.
    tnt_scsi0_port_init(cfg); // DBDMA ch-0 port (53C94 pdma)
    // Hand each 53C825A its bus.  The controllers are PCI cards seated by
    // the slot walk, so this runs after it — and after the buses exist,
    // which is why it is here rather than in the card factory.
    tnt_fwscsi_attach(cfg);
    // And every card in a socket that brings a SCSI bus of its own.
    machine_card_scsi_buses(cfg, cp);

    tnt_place_nodes(cfg);

    // Finish: the debugger.
    cfg->debugger = debug_init();
    return st;
}

static void tnt_connect(struct object *self, config_t *cfg) {
    (void)self;
    ppc_core_connect(cfg, &tnt_lowspeed);
}

// The family's state goes after its teardown (tnt_teardown)
static void tnt_destroy(void *state, config_t *cfg) {
    if (cfg->machine_context == state)
        cfg->machine_context = NULL;
    free(state);
}

static const object_build_ops_t tnt_build = {
    .children = tnt_children, .construct = tnt_construct, .connect = tnt_connect, .destroy = tnt_destroy};

// A power cycle's power-on-only half (machine_profile.h): Cuda stays
// powered, but the host side of its VIA1 handshake went down under it.
static void tnt_power_on(config_t *cfg) {
    cuda_host_power_cycle(tnt_st(cfg)->cuda);
}

static void tnt_bus_reset(config_t *cfg) {
    tnt_state_t *st = tnt_st(cfg);
    // Chipset registers to their power-on state.  The CPU going back to
    // $FFF00100 is the CPU half and belongs to level 2
    // (system_machine_reset); see the PDM twin.  NVRAM survives — it is
    // non-volatile, and POST's log plus the Open Firmware environment must
    // persist across restarts (warm-restart semantics proper are observed at
    // the ladder).
    tnt_hh_init(cfg);
    if (st->mc->reset)
        st->mc->reset(cfg);
    tnt_gc_init(cfg);
    dbdma_reset(st->dbdma);
    // The floppy CONTROLLER behind Grand Central +$15000.  cfg->floppy (the
    // drive and its media) is reset by the shared chain; the SWIM3 was the
    // one controller in the tree that survived a reset.
    swim3_reset(&st->fdc->swim3);
    if (!tnt_board(cfg)->has_gbus)
        tnt_mace_reset(cfg);
    tnt_awacs_reset(cfg);
    if (st->video->reset)
        st->video->reset(cfg);
    if (tnt_board(cfg)->has_mesh)
        mesh_reset(st->mesh);
    if (tnt_board(cfg)->has_gbus) {
        tnt_gbus_reset(cfg);
        tnt_lcd_reset(cfg);
    }
    if (st->scsi96)
        scsi_53c96_reset(st->scsi96);
    scc_reset(st->core.scc);
    // The bridges first, and not by zeroing mode_select: BANDIT_BIG_ENDIAN
    // SET is big-endian, so a zeroed register is one with its byte lanes
    // REVERSED (little-endian, for Windows NT), and every reset would leave
    // the Mac OS half of the machine talking to its PCI devices backwards.
    // tnt_bandit_reset puts each bridge back to big-endian and re-applies the
    // lane mapping to its bus.
    tnt_bandit_reset(cfg);
    // PCI RST# (every seated device's header back to power-on, dropping the
    // assigned BARs and with them the decode), NuBus and SCSI -- the shared
    // fan-out, since they are all on the one net.
    system_reset_common_devices(cfg);
    tnt_gc_recompute(cfg);
}

// What the engine did not build, before it destroys what it did.
static void tnt_teardown(config_t *cfg) {
    tnt_state_t *st = tnt_st(cfg);
    // The PCI root is NOT deleted here: system_destroy owns both expansion
    // buses and tears them down before calling this, which is what frees
    // Control's VRAM and display buffers (its ops->teardown) and what puts
    // the 53C825As in their graves before the buses they borrow.
    if (st && st->video->teardown)
        st->video->teardown(cfg);
    ppc_core_teardown(cfg);
    machine_teardown_config_devices(cfg); // the SCSI bus, the debugger
}

// Frame tick (scheduler-paced, one per VBL frame-unit): the 60.15 Hz
// reference into VIA1 CA1 — the same line AMIC (PDM) and the AV feed
// their VIA1, third instance.  This is load-bearing: the Cuda driver's
// init waits for a CA1 edge right after its SecMode exchange (it polls
// IFR bit 1, then enables the CA1 interrupt) and the whole boot — ADB
// enumeration, DrawBeepScreen, the video driver — hangs forever without
// it (a boot that seemed to stall at video init was parked HERE, inside
// InitADB).
// Also: media insertion polling and the display's re-upload mark (guest
// CPU writes into VRAM bypass the renderer).
static void tnt_trigger_vbl(config_t *cfg) {
    via_pulse_c(tnt_st(cfg)->core.via1, 0, 0); // VBL: CA1 low then high
    image_tick_all(cfg);
    tnt_st(cfg)->video->host_vbl(cfg);
    pci_tick_vbl(cfg->pci);
}

// A PCI slot's strapped INTA-D line.  The slot table names the Grand
// Central external it reaches (23-25 on Bandit 1, 27-29 on Bandit 2 — the
// 9500's own published external-interrupt assignment); the lines are
// level-sensitive, which the interrupt block's mode-1 "interrupt on
// change" semantics already handle, deassert edge included.
static void tnt_pci_slot_irq(config_t *cfg, int slot, bool active) {
    const pci_slot_decl_t *d = pci_slot_decl_get(cfg->pci, slot);
    if (!d || d->int_line <= 0) {
        LOG(1, "PCI slot %d asserted an interrupt but declares no line", slot);
        return;
    }
    tnt_gc_set_source(cfg, d->int_line, active);
}

// Floppy: the one internal SuperDrive behind SWIM3 (swim3.c).  Drive 1 is
// the only bay the family has — no external port — so slot 1 refuses
// whatever the caller asks.
//
// The board's one internal SuperDrive is the same shape the Quadras and the
// PDM Power Macs present, so the five profiles reference the shared
// mac_floppy_slots_1hd (slot_tables.h) rather than the TNT keeping a seventh
// identical copy.  The shared mac_fd_* (MAC_SUBSTRATE_HOST_IO) refuse
// every drive past that one slot.

// The Power Macintosh boards' internal bus, MESH: the hard disk bay at ID 0
// and the 3.5" bay at ID 1 (the 8500 and 9500 add a second 3.5" bay at ID 2).
// The external connector and the CD-ROM bay are on the board's other bus, the
// 53C94 in Curio (`machine.scsi2`): the factory CD-ROM drive is at ID 3.
static const storage_bay_decl_t tnt_bays_7500[] = {
    {.unit = 0, .label = "Internal hard disk bay"},
    {.unit = 1, .label = "3.5\xe2\x80\xb3 bay"},
    {0},
};

static const storage_bay_decl_t tnt_bays_8500[] = {
    {.unit = 0, .label = "Internal hard disk bay"},
    {.unit = 1, .label = "3.5\xe2\x80\xb3 bay"},
    {.unit = 2, .label = "Second 3.5\xe2\x80\xb3 bay"},
    {0},
};

static const storage_bay_decl_t tnt_bays_53c94[] = {
    {.unit = 3, .label = "CD-ROM bay"},
    {0},
};

// The 53C94's bus: its own SCSI ID space, separate from MESH's.  The startup
// device is a MESH disk; holding C to start up from the CD is the guest's
// business, not a configuration's.
#define TNT_SCSI_53C94_BUS                                                                                             \
    {.id = "scsi2",                                                                                                    \
     .label = "SCSI",                                                                                                  \
     .kind = STORAGE_KIND_SCSI,                                                                                        \
     .media_bus = MEDIA_BUS_SCSI2,                                                                                     \
     .units = MAC_SCSI_UNITS,                                                                                          \
     .reserved = MAC_SCSI_RESERVED,                                                                                    \
     .external_connector = true,                                                                                       \
     .bays = tnt_bays_53c94,                                                                                           \
     .accepts = STORAGE_DEV_HD | STORAGE_DEV_CD}

const storage_bus_decl_t tnt_storage_7500[] = {
    MAC_SCSI_BUS("scsi", "Internal fast SCSI", MEDIA_BUS_SCSI, tnt_bays_7500, false),
    TNT_SCSI_53C94_BUS,
    {0},
};

const storage_bus_decl_t tnt_storage_8500[] = {
    MAC_SCSI_BUS("scsi", "Internal fast SCSI", MEDIA_BUS_SCSI, tnt_bays_8500, false),
    TNT_SCSI_53C94_BUS,
    {0},
};

// A hard disk in the internal bay, and the factory CD-ROM drive at ID 3 on
// the 53C94's bus.
const storage_device_decl_t tnt_default_storage[] = {
    {.bus = "scsi", .unit = 0, .type = STORAGE_DEV_HD},
    {.bus = "scsi2", .unit = 3, .type = STORAGE_DEV_CD},
    {0},
};

// The Network Servers' front backplane: "seven slots with hot swap.  It is
// expected (but not required) that slot 0 will be a CD ROM."  Bay numbering
// runs top to bottom with 0 uppermost, and the production ROM's own device
// aliases settle which controller owns which bay -- `disk0`..`disk3` resolve
// through `/bandit/53c825@11` (bus 0), `disk4` onward through `@12` (bus 1).
// Open Firmware's default boot device is disk2:aix, bay 2.
//
// The second controller's table is deliberately NOT shared: the 700 hangs two
// rear bays off it and the 500 does not, and that is the "More drive Bays"
// half of Apple's own four-way split between the models (Network Server
// Hardware Developer Notes, 1996, S1.1.2).
const storage_bay_decl_t ans_bays_bus0[] = {
    {.unit = 0, .label = "Front bay 0"},
    {.unit = 1, .label = "Front bay 1"},
    {.unit = 2, .label = "Front bay 2"},
    {.unit = 3, .label = "Front bay 3"},
    {0},
};

// The CD-ROM drive in front bay 0, the hard disk in front bay 2.
const storage_device_decl_t ans_default_storage[] = {
    {.bus = "scsi", .unit = 0, .type = STORAGE_DEV_CD},
    {.bus = "scsi", .unit = 2, .type = STORAGE_DEV_HD},
    {0},
};

// The front keyswitch, a construction input (gbus.c): Apple's position
// names, Unlocked by default -- the machine's normal running position.
static const config_value_decl_t ans_keyswitch_values[] = {
    {.id = "unlocked", .label = "Unlocked"},
    {.id = "service", .label = "Service"},
    {.id = "locked", .label = "Locked"},
    {.id = NULL},
};

#define ANS_KEYSWITCH_OPTION                                                                                           \
    {.id = "keyswitch", .label = "Keyswitch", .values = ans_keyswitch_values, .default_value = "unlocked"}

const config_option_decl_t ans500_options[] = {
    ANS_KEYSWITCH_OPTION,
    {.id = NULL},
};

// The 700 takes a second, redundant power supply; it shipped with one.
static const config_value_decl_t ans_psu_values[] = {
    {.id = "one", .label = "One"},
    {.id = "two", .label = "Two"},
    {.id = NULL},
};

const config_option_decl_t ans700_options[] = {
    {.id = "power_supplies", .label = "Power supplies", .values = ans_psu_values, .default_value = "one"},
    ANS_KEYSWITCH_OPTION,
    {.id = NULL},
};

// The Cirrus Logic 54M30's VGA port: a multisync monitor the guest drives at
// its own choice of raster, so there is no monitor to pick (the 54M30 kind's
// one row).
const builtin_video_desc_t ans_builtin_video = {
    .detail = "Cirrus Logic 54M30",
    .default_monitor = "vga",
    .slot_monitors = true,
};

// The Power Macintosh boards' DIMM totals (8500, 9500 and the 1997 boards;
// the 7500 adds 8 MB): 168-pin DIMMs in 8 slots, interleaved in pairs; 1 GB
// architectural max.  The totals are TNT_RAM_TOTALS_KB (tnt.h).
const uint32_t tnt_ram_options_kb[] = {TNT_RAM_TOTALS_KB, 0};

// Control on the Chaos display bus (device 11, VBL on Grand Central line
// 26): the soldered-down video entry slot `n_` names, as `kind_` (BUILTIN,
// or the 9500's BUILTIN_FALLBACK stand-in).
#define TNT_VCI_CONTROL(n_, kind_)                                                                                     \
    {.slot = (n_),                                                                                                     \
     .kind = (kind_),                                                                                                  \
     .label = "Built-in video",                                                                                        \
     .detail = "VCI",                                                                                                  \
     .bus = TNT_PCI_BUS_VCI,                                                                                           \
     .device = 11,                                                                                                     \
     .int_line = TNT_INT_VBL,                                                                                          \
     .builtin_card_id = "tnt_control"}

// The one-Bandit boards' PCI topology (7500, 8500).  Three sockets on Bandit
// 1 at IDSEL 13/14/15 — the ROM's own `slot-names` bitmask ($0000E000) on
// the bandit node, corroborated by Apple's Network Server developer note
// IDSEL table — with their strapped INTA-D lines on Grand Central
// externals 23/24/25 (Apple's 9500 external-interrupt table, §1.4).
// Control is the soldered-down video device the machine names, on the
// Chaos display bus.
const pci_slot_decl_t tnt_pci_slots_1bandit[] = {
    TNT_BANDIT1_SOCKETS(NULL),
    TNT_VCI_CONTROL(4, PCI_SLOT_BUILTIN),
    {0},
};

// The 9500's PCI topology.  Six sockets — three on
// each Bandit, all at IDSEL 13/14/15 on their own bus (the bandit node's
// FCode instantiates twice) — with their strapped INTA-D lines on Grand
// Central externals 23/24/25 (Bandit 1) and 27/28/29 (Bandit 2), which is
// Apple's own 9500 external-interrupt table verbatim.  Slot 7 carries the
// Control/Chaos video deviation pm9500.c documents (a BUILTIN_FALLBACK:
// the real 9500 has no on-board video).
//
// The slot LABELS come from each bridge's own `slot-names` property, dumped
// live from a real 9500 under Open Firmware (Apple Technote 1062):
// Bandit 1 publishes `0000E000 "A1" "B1" "C1"` and Bandit 2 publishes
// `0000E000 "D2" "E2" "F2"`.  An earlier model declared the second bank
// D1/E1/F1, having judged the strings "not decidable from the token
// stream"; the ROM's own property decides them.
// Shared with the 9600, the same six-slot board.
const pci_slot_decl_t tnt_pci_slots_9500[] = {
    // The factory card: the Apple Accelerated PCI Graphics Card (the Mach64
    // GX) -- when its expansion ROM is offered; without it the default
    // configuration has no card and Control stands in (slot 7).
    TNT_BANDIT1_SOCKETS("mach64_gx"),
    TNT_MAC_SOCKET(4, "D2", TNT_PCI_BUS_2, 13, 27, NULL),
    TNT_MAC_SOCKET(5, "E2", TNT_PCI_BUS_2, 14, 28, NULL),
    TNT_MAC_SOCKET(6, "F2", TNT_PCI_BUS_2, 15, 29, NULL),
    TNT_VCI_CONTROL(7, PCI_SLOT_BUILTIN_FALLBACK),
    {0},
};

// The Network Servers' DIMM totals (500 and 700).  Eight DIMM slots in four interleaved bank pairs (against the 9500's
// twelve), and a hard 512 MB ceiling that is a ROM DECODE limit, not a
// Hammerhead one: "Production ROMs through (TBD) August 1996? provide
// decoding of up to 512 Mbytes" (the Network Server developer note, §5), and the documented failure
// mode above it is a HANG during the RAM test rather than a clean error.
// Being less permissive than the silicon is the faithful choice here.
const uint32_t ans_ram_options_kb[] = {16384,  32768,  49152,  65536,  81920,  98304,  114688, 131072, 147456, 163840,
                                       180224, 196608, 212992, 229376, 245760, 262144, 278528, 294912, 311296, 327680,
                                       344064, 360448, 393216, 409600, 425984, 458752, 524288, 0};

// The Shiner backplane -- the PCI topology of BOTH Network Servers, which
// share one board ("Shiner LE" = 500/132, "Shiner HE" = 700/150).  The two
// models differ only in clock, L2 size, supply count and drive bays; not one
// of those is visible here, which is why this is one table and not two.
//
// It is NOT the 9500's, despite the ANS being a 9500 derivative everywhere
// else (same Hammerhead, same two Bandits, same Grand Central).  Before
// merging this with tnt_pci_slots_9500, note that all five of these differ:
//
//   * the split is 2/4 across the Bandits, not 3/3
//   * bus 2 carries a FOURTH IDSEL (16) that no Power Macintosh uses
//   * bus 1 IDSEL 15 is a soldered VIDEO device here, a socket ("C1") there
//   * three builtins (VIDEO + two 53C825As) against the Power Macs' one VCI,
//     because MESH is gone and video moved onto the bus
//   * the slots are numbered 1-6 (the firmware's slot-names are the detail),
//     not lettered A1..F2
//
// PCI topology (Apple, ibid., §4.6.2 and §7.1.1; independently confirmed by
// the six per-slot Open Firmware boot commands printed in "Using the PCI
// RAID Card").  Two facts here are boot-critical and are pure data:
//
//   * The split is 2/4, not the 9500's 3/3: "The Network Server uses two
//     separate PCI buses for on-board I/O (and two slots) and card
//     expansion (four slots)" — "For PCI Bus 2, PCI Slot 3 is moved to the
//     second Bandit."  Bandit 1 therefore carries SIX devices with no
//     PCI-to-PCI bridge: two sockets plus the 54M30, Grand Central and both
//     53C825As.
//   * A slot's interrupt does NOT follow its bridge.  Slot 3 sits on Bandit
//     2 but keeps EXT5 (ANS_INT_SLOT3) — the line a 9500 gives Bandit 1's
//     third slot.  Deriving the line from the bus is wrong for exactly one
//     slot, which is the worst possible failure shape, so the map is data.
//
// Apple gives IDSELs in DECIMAL in §4.6.2/§7.1.1 and the matching unit
// addresses in HEX in Listing 6-1 and the RAID boot commands; `device`
// below is the decimal IDSEL AD line, which is what the config-cycle
// encoding wants.
//
// The DETAILS are the ROM's own slot names, read out of each bridge node's
// `slot-names` property under Open Firmware: Bandit 1 publishes
// `00006000 "SLOT1_PCI0" "SLOT2_PCI0"` and Bandit 2 publishes
// `0001E000 "SLOT3_PCI1" "SLOT4_PCI1" "SLOT5_PCI1" "SLOT6_PCI1"`.  Note
// the bus number in the string is ZERO-based while Apple's own prose and
// its `pci1`/`pci2` device aliases are one-based — which is why the
// worked example in the Software Developer Notes shows a slot-SIX card as
// `SLOT6_PCI1` and not `SLOT6_PCI2`.  The bitmask halves also confirm the
// 2/4 split and the IDSELs: bits 13-14 on the first bridge, 13-16 on the
// second.  Apple's recommended order for adding cards is slot 6 first (slot 1
// is kept for the RAID card), which `fill_order` records.
const pci_slot_decl_t ans_pci_slots[] = {
    {.slot = 1,
     .kind = PCI_SLOT_SOCKET,
     .label = "PCI slot 1",
     .detail = "SLOT1_PCI0",
     .fill_order = 6,
     .bus = TNT_PCI_BUS_1,
     .device = 13,
     .int_line = ANS_INT_SLOT1},
    {.slot = 2,
     .kind = PCI_SLOT_SOCKET,
     .label = "PCI slot 2",
     .detail = "SLOT2_PCI0",
     .fill_order = 5,
     .bus = TNT_PCI_BUS_1,
     .device = 14,
     .int_line = ANS_INT_SLOT2},
    {.slot = 3,
     .kind = PCI_SLOT_SOCKET,
     .label = "PCI slot 3",
     .detail = "SLOT3_PCI1",
     .fill_order = 4,
     .bus = TNT_PCI_BUS_2,
     .device = 13,
     .int_line = ANS_INT_SLOT3},
    {.slot = 4,
     .kind = PCI_SLOT_SOCKET,
     .label = "PCI slot 4",
     .detail = "SLOT4_PCI1",
     .fill_order = 3,
     .bus = TNT_PCI_BUS_2,
     .device = 14,
     .int_line = ANS_INT_SLOT4},
    {.slot = 5,
     .kind = PCI_SLOT_SOCKET,
     .label = "PCI slot 5",
     .detail = "SLOT5_PCI1",
     .fill_order = 2,
     .bus = TNT_PCI_BUS_2,
     .device = 15,
     .int_line = ANS_INT_SLOT5},
    {.slot = 6,
     .kind = PCI_SLOT_SOCKET,
     .label = "PCI slot 6",
     .detail = "SLOT6_PCI1",
     .fill_order = 1,
     .bus = TNT_PCI_BUS_2,
     .device = 16,
     .int_line = ANS_INT_SLOT6},
    // The three soldered-down PCI devices, all on Bandit 1 (Apple, ibid.,
    // §4.6.2 — the six-device bus).  Grand Central's own config presence at
    // IDSEL 16 is attached by grand_central.c, not from this table, exactly
    // as on the Macintosh boards.
    //
    // The 54M30 takes NO interrupt line: "the 54M30 does not have an
    // interrupt" (ibid., §4.2), and allocating it a Grand Central external
    // would corrupt the map.  The two 53C825As take EXT2 and EXT6, the two
    // positions the Network Server freed by ganging both Bandits' error
    // interrupts onto EXT1.
    {.slot = 7,
     .kind = PCI_SLOT_BUILTIN,
     .label = "Built-in video",
     .detail = "VIDEO",
     .bus = TNT_PCI_BUS_1,
     .device = 15,
     .int_line = 0,
     .builtin_card_id = "cirrus_54m30"},
    {.slot = 8,
     .kind = PCI_SLOT_BUILTIN,
     .label = "Fast and wide SCSI-2 controller (channel 0)",
     .detail = "FWSCSI0",
     .bus = TNT_PCI_BUS_1,
     .device = 17,
     .int_line = ANS_INT_FW0,
     .builtin_card_id = "sym53c825_0"},
    {.slot = 9,
     .kind = PCI_SLOT_BUILTIN,
     .label = "Fast and wide SCSI-2 controller (channel 1)",
     .detail = "FWSCSI1",
     .bus = TNT_PCI_BUS_1,
     .device = 18,
     .int_line = ANS_INT_FW1,
     .builtin_card_id = "sym53c825_1"},
    {0},
};

// The seeding step: Mac OS keeps its PRAM in the NVRAM's XPRAM partition
// here, not in Cuda, so the SysParam and startup-device records go there.
static void tnt_seed(config_t *cfg) {
    tnt_state_t *st = tnt_st(cfg);
    if (!st)
        return;
    mac_seed_of_nvram(st->gc->nvram, cfg, &of_nvram_defaults_tnt);
    mac_seed_of_config_vars(st->gc->nvram, cfg); // last: its boot-device wins
}

// substrate.display: Platinum's raster on the Catalyst board, which is no
// slot device; every other board's built-in video is a PCI device (Control).
static display_t *tnt_display(config_t *cfg) {
    tnt_state_t *st = tnt_st(cfg);
    return (st && st->video->display) ? st->video->display(cfg) : NULL;
}

const machine_substrate_t tnt_substrate = {
    .build = &tnt_build,
    .bus_reset = tnt_bus_reset,
    .power_on = tnt_power_on,
    .teardown = tnt_teardown,
    .seed = tnt_seed,
    .pci_slot_irq = tnt_pci_slot_irq,
    .trigger_vbl = tnt_trigger_vbl,
    MAC_SUBSTRATE_HOST_IO,
    MAC_SUBSTRATE_MEDIA_STD,
    .display = tnt_display,
};
