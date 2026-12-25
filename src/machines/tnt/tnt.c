// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// tnt.c
// The TNT family (Power Macintosh 7500/8500/9500) — the second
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
//   $F3000000-$F3FFFFFF Bandit 1 pass-through memory — Grand Central
//                       decodes the 128 KB at its base (grand_central.c)
//   $F4000000-$F5FFFFFF Bandit 2 (9500/9600 and the Network Servers)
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
#include "card_slots.h"
#include "checkpoint.h"
#include "chip_classes.h"
#include "debug.h"
#include "floppy.h"
#include "image.h"
#include "log.h"
#include "machine_build.h"
#include "machine_checkpoint.h"
#include "nvram8k.h"
#include "of_nvram.h"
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
#include "via.h"

#include <assert.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

LOG_SHARED(tnt_board, .classes = {"tnt_board", "tnt_board_control"});

// ============================================================
// Chaos window probe ($F0000000 / $F1000000, unclaimed space)
// ============================================================
// The rest of the Chaos display-bus window, logged open bus: reads 0, and
// every access is recorded so the firmware's probe sequence can be fitted
// (the R1 Hammerhead method).

static uint32_t chaos_probe(void *ctx, uint32_t offset, bool write, unsigned width, uint32_t value) {
    const tnt_board_t *b = ctx;
    LOG_OBJ(b->object, 1, "Chaos window %s%u $%08X%s%s$%08X", write ? "write" : "read", width * 8,
            TNT_CHAOS_BASE + offset, write ? " = " : "", write ? "" : " -> ", write ? value : 0);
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
// The board (machine_build.h)
// ============================================================

// A bridge: its mode registers (Bandit, or Chaos), and a Bandit's own PCI
// header (the board wires its ports and bus as it lays out the memory map,
// tnt_bandit_*).
static void bridge_life_save(void *obj, checkpoint_t *cp) {
    tnt_bandit_t *b = obj;
    CP_FIELD(system_write_checkpoint_data, cp, b->cfg_addr);
    CP_FIELD(system_write_checkpoint_data, cp, b->mode_select);
    if (!b->is_chaos)
        CP_FIELD(system_write_checkpoint_data, cp, b->self_dev.cfg);
}
static void bridge_life_load(void *obj, checkpoint_t *cp) {
    tnt_bandit_t *b = obj;
    CP_FIELD(system_read_checkpoint_data, cp, b->cfg_addr);
    CP_FIELD(system_read_checkpoint_data, cp, b->mode_select);
    if (!b->is_chaos)
        CP_FIELD(system_read_checkpoint_data, cp, b->self_dev.cfg);
}
static const object_life_t tnt_bridge_life = {.save = bridge_life_save, .load = bridge_life_load};
static void *tnt_bridge_construct(struct object *self, const void *params, config_t *cfg) {
    (void)params;
    (void)cfg;
    tnt_bandit_t *b = calloc(1, sizeof(tnt_bandit_t));
    if (b)
        b->object = self;
    return b;
}
// The bridge and the bus its board made for it
static void tnt_bridge_destroy(void *state, config_t *cfg) {
    (void)cfg;
    tnt_bandit_delete_bus(state);
    free(state);
}
static const object_build_ops_t tnt_bridge_build = {.construct = tnt_bridge_construct, .destroy = tnt_bridge_destroy};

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

// Whether the slot table seats Control (the display bridge's soldered
// function, its 9500 stand-in unless a socket supplies the display): then the
// board keeps no clock synthesiser of its own.
static bool tnt_control_seated(const machine_build_params_t *p) {
    pci_slot_plan_t plan[16]; // slot numbers are 1-based, at most 15
    int n = p->profile->pci_slots ? pci_plan_slots(p->profile->pci_slots, p->slots, plan, 16) : 0;
    for (int i = 0; i < n; i++)
        if (plan[i].kind == &tnt_control_kind)
            return true;
    return false;
}

// The board's chips, in the order they are built: the memory controller
// (Platinum on the 7200, Hammerhead elsewhere), the bridges (Chaos where
// there is one, machine.board.display_bridge, with Control as its display on
// the Macintosh boards; the Bandits, machine.board.pci_bridge[k]), the PCI
// slots under the bridges that decode them, each with the card its seat
// names (pci_bridge[k] for Bandit k+1, the display bridge the VCI bus), and
// Grand Central behind the first Bandit.
static void tnt_board_children(const void *params, struct object_emit *e) {
    const machine_build_params_t *p = params;
    const tnt_board_desc_t *bd = (const tnt_board_desc_t *)p->profile->board;
    if (bd->platinum)
        object_emit_child(e, "platinum", &tnt_platinum_class, NULL);
    else
        object_emit_child(e, "hammerhead", &tnt_hammerhead_class, NULL);
    if (bd->has_chaos)
        object_emit_child(e, "display_bridge", &tnt_chaos_class, NULL);
    for (int k = 0; k < bd->bandit_count; k++)
        object_emit_entry_with(e, "pci_bridge", k, &tnt_bandit_class, tnt_bandit_class.build, 0, NULL);
    if (bd->has_chaos)
        pci_emit_slots(e, tnt_pci_bus_places[TNT_PCI_BUS_VCI], TNT_PCI_BUS_VCI, p->profile->pci_slots, p->slots);
    for (int k = 0; k < bd->bandit_count; k++) {
        int bus = k == 0 ? TNT_PCI_BUS_1 : TNT_PCI_BUS_2;
        pci_emit_slots(e, tnt_pci_bus_places[bus], bus, p->profile->pci_slots, p->slots);
    }
    object_emit_with_at(e, "board.pci_bridge[0]", "gc", &tnt_gc_class, tnt_gc_class.build,
                        sizeof(machine_build_params_t), p);
}

// The board's typed pointers to its chips, and its own decode: the ROM, the
// bridges (config ports, buses with the cards of their slots, Grand
// Central's config presence on Bandit 1's), and the rest of the Chaos
// window, logged open bus.
static void *tnt_board_construct(struct object *self, const void *params, config_t *cfg) {
    (void)params;
    tnt_board_t *b = calloc(1, sizeof *b);
    if (!b)
        return NULL;
    b->object = self;
    const tnt_board_desc_t *bd = tnt_board(cfg);
    b->desc = bd;
    b->hh = machine_built_child(cfg, self, "hammerhead");
    b->plat = machine_built_child(cfg, self, "platinum");
    int nb = 0;
    if (bd->has_chaos)
        b->bridge[nb++] = machine_built_child(cfg, self, "display_bridge");
    for (int k = 0; k < bd->bandit_count; k++)
        b->bridge[nb++] = machine_built_state(cfg, machine_indexed_entry(cfg, self, "pci_bridge", k));
    b->gc = machine_built_child(cfg, self, "gc");
    // Control: the chip of the display bridge's soldered function where the
    // board seats it, else the clock synthesiser the board's own block carries
    pci_device_t *control = tnt_control_card(cfg);
    b->control = control ? control->priv : NULL;
    if (!b->control) {
        b->control = &b->synth;
        tnt_control_init_chip(&b->synth, cfg);
    }

    // ROM: 4 MB at $FFC00000 (a host claim, read-only).
    uint8_t *rom = ram_native_pointer(cfg->memory_map, memory_ram_size(cfg->memory_map));
    memory_claim_host(cfg->memory_map, TNT_ROM_BASE, cfg->machine->rom_size, rom, cfg->machine->rom_size, false, 1,
                      "ROM");

    // PCI: the bridges -- config ports, per-bridge bus with the cards its
    // slots were built with, each bridge's own device-11 header and the PCI
    // I/O windows.
    tnt_bandit_init(b, cfg);

    // The rest of the Chaos display-bus window, logged open bus until the
    // Control model claims its apertures.
    b->chaos_probe_interface.read_uint8 = chaos_probe_read8;
    b->chaos_probe_interface.read_uint16 = chaos_probe_read16;
    b->chaos_probe_interface.read_uint32 = chaos_probe_read32;
    b->chaos_probe_interface.write_uint8 = chaos_probe_write8;
    b->chaos_probe_interface.write_uint16 = chaos_probe_write16;
    b->chaos_probe_interface.write_uint32 = chaos_probe_write32;
    memory_map_add(cfg->memory_map, TNT_CHAOS_BASE, TNT_PCI_CFG_ADDR, "Chaos window", &b->chaos_probe_interface, b);
    // Without Chaos (the Catalyst board) $F1000000 is Platinum's frame-buffer
    // aperture instead, which it claims itself.
    if (bd->has_chaos)
        memory_map_add(cfg->memory_map, TNT_CHAOS_BASE + 0x01000000u, 0x01000000u, "Chaos window hi",
                       &b->chaos_probe_interface, b);
    return b;
}

// The board's connections: the video chip's RAMDAC behind Grand Central and
// its retrace line into it; Control on the card the VCI slot seats (the
// BUILTIN video entry, or the 9500's stand-in) -- VRAM, display and the BAR
// backings; then the PCI memory windows, $90000000 going to Chaos or to
// Bandit 2 depending on whether the VCI bus seated anything.
static void tnt_board_connect(struct object *self, config_t *cfg) {
    tnt_board_t *b = machine_built_state(cfg, self);
    b->control->gc = b->gc;
    b->gc->control = b->control;
    if (b->plat) {
        b->plat->gc = b->gc;
        b->gc->dac = &tnt_platinum_dac;
        b->gc->dac_chip = b->plat;
    } else {
        b->gc->dac = &tnt_control_dac;
        b->gc->dac_chip = b->control;
    }
    if (b->control->dev)
        tnt_control_reset(b->control); // the power-on registers, its VBL source on Grand Central
    tnt_bandit_claim_memory(b);
}

static void tnt_board_destroy(void *state, config_t *cfg) {
    (void)cfg;
    free(state);
}

static const object_build_ops_t tnt_board_build = {.children = tnt_board_children,
                                                   .construct = tnt_board_construct,
                                                   .connect = tnt_board_connect,
                                                   .destroy = tnt_board_destroy};

// The board's share of its /RESET net: the chipset registers to their
// power-on state.  The CPU going back to $FFF00100 is the CPU half and
// belongs to level 2 (system_machine_reset), not to the net.  NVRAM survives
// -- it is non-volatile, and POST's log plus the Open Firmware environment
// must persist across restarts.  The floppy CONTROLLER behind Grand Central
// +$15000 (the drive and its media are reset by their own class).  The
// bridges are put back, not by zeroing mode_select: BANDIT_BIG_ENDIAN SET is
// big-endian, so a zeroed register is one with its byte lanes REVERSED
// (little-endian, for Windows NT), and every reset would leave the Mac OS
// half of the machine talking to its PCI devices backwards; tnt_bandit_reset
// puts each bridge back to big-endian and re-applies the lane mapping to its
// bus, and the bridges' own device-11 headers follow.  The DBDMA engine, the
// SCSI controllers, the SCC, the PCI cards (RST#) and the other devices on
// the net are reset by their own classes.
static void tnt_board_reset(void *self) {
    tnt_board_t *b = self;
    tnt_gc_t *gc = b->gc;
    if (b->hh)
        tnt_hh_reset(b->hh);
    else
        tnt_plat_reset(b->plat);
    tnt_gc_reset(gc);
    swim3_reset(&gc->fdc->swim3);
    if (gc->mace)
        tnt_mace_reset(gc);
    tnt_awacs_reset(gc->snd);
    if (!b->plat && !b->control->dev)
        tnt_control_reset(b->control); // the board's clock synthesiser (a seated Control is its card's)
    if (gc->gbus) {
        tnt_gbus_reset(gc->gbus);
        tnt_lcd_reset(gc->lcd);
    }
    tnt_bandit_reset(b);
    tnt_bandit_bus_reset(b);
    tnt_gc_recompute(gc);
}

static const object_life_t tnt_board_life = {.reset = tnt_board_reset};

static const class_desc_t tnt_board_class = {
    .life = &tnt_board_life,
    .name = "tnt_board",
    .doc = "The TNT board: its memory controller, its bridges and the I/O controller behind the first",
};

// The boards with no Control node (the Network Servers, the 7200): only
// Control's clock synthesiser is live there (Cuda hands it every I2C write),
// and the board's block carries it.
static void board_synth_save(void *self, checkpoint_t *cp) {
    tnt_control_save(&((tnt_board_t *)self)->synth, cp);
}
static void board_synth_load(void *self, checkpoint_t *cp) {
    tnt_control_load(&((tnt_board_t *)self)->synth, cp);
}
static bool board_synth_check(const void *params, checkpoint_t *cp, const char *path, check_facts_t *facts) {
    (void)params, (void)facts;
    return tnt_control_check(cp, path, false);
}
static const object_life_t tnt_board_synth_life = {
    .save = board_synth_save, .load = board_synth_load, .reset = tnt_board_reset, .check = board_synth_check};
static const class_desc_t tnt_board_control_class = {
    .life = &tnt_board_synth_life,
    .name = "tnt_board_control",
    .doc = "The TNT board: its memory controller, its bridges, the I/O controller behind the first, and Control's "
           "clock synthesiser",
};

tnt_board_t *tnt_board_of(config_t *cfg) {
    return machine_built_child(cfg, machine_object(), "board");
}

// ============================================================
// The family
// ============================================================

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
// bound, so there is no EtherTalk to prefer.
//
// VIA1: one real 6522 behind the Grand Central decode, byte-wide on $200
// centres.  Timer clock: 783.36 kHz is the classic rate (the ladder's
// tick-rate rung T8).
static const ppc_lowspeed_opts_t tnt_lowspeed = {
    .scc_irq = tnt_gc_scc_irq,
    .scc_rtxc_hz = 3672000,
    .via1_irq = tnt_gc_via1_irq,
};

// The machine's objects, in the order they are built (machine_build.h): the
// PowerPC core (its I/O cells end up under Grand Central), the board with its
// chips.  A 53C825A's bus is its own child (a card in a socket, and the
// Network Servers' two fast/wide controllers): `pci_bridge[0].scsi[0].bus` is
// channel 0 (Open Firmware's `scsi-int`, bays 0-3, the `disk0`..`disk3`
// aliases), where hd= / cd= and the boot disk go; channel 1 (`scsi-int2`, bays
// 4-6 plus the 700's two rear drives) is `pci_bridge[0].scsi[1].bus`.
static void tnt_children(const void *params, struct object_emit *e) {
    const machine_build_params_t *p = params;
    const tnt_board_desc_t *bd = (const tnt_board_desc_t *)p->profile->board;
    // The core's straps: the 601's RTC input keeps the PDM 7.8336 MHz, the
    // 604's timebase/DEC ticks at a quarter of the bus clock (Motorola
    // MPC604UM/AD S1.3.2.2)
    const ppc_core_opts_t core_opts = {
        .cpi = TNT_CPI,
        .tb_hz = (p->profile->cpu_model == CPU_MODEL_PPC601) ? 7833600u : bd->bus_hz / 4u,
    };
    ppc_core_children(e, p, &core_opts, &tnt_lowspeed, "board.pci_bridge[0].gc");
    object_emit_with(e, "board", tnt_control_seated(p) ? &tnt_board_class : &tnt_board_control_class, &tnt_board_build,
                     sizeof(machine_build_params_t), p);
}

// The core's time base (no 68k MMU owns this machine's page table), and its
// low-speed cells and the floppy placed under Grand Central in the tree's
// order.
static void tnt_setup(struct object *self, config_t *cfg) {
    ppc_core_t core;
    ppc_core_cells(cfg, self, &core);
    tnt_board_t *b = machine_built_child(cfg, self, "board");
    struct object *gc = machine_built_node(cfg, machine_built_node(cfg, self, "board"), "gc");
    machine_node_move(via_object(core.via1), gc, NULL);
    machine_node_move(cuda_object(core.cuda), gc, NULL);
    machine_node_move(rtc_object(core.rtc), gc, NULL);
    machine_node_move(scc_object(core.scc), gc, NULL);
    machine_node_move(floppy_object(b->gc->floppy), gc, NULL);
    cfg->debugger = debug_init();
}

static void tnt_pci_slot_irq(void *rx, int slot, bool active);
static void tnt_vbl(void *rx, uint32_t word);

// The core's cells into Grand Central (its island rows, the ESCC's DBDMA
// ports, the interrupts), the Cuda on VIA1 with Control's pixel-clock
// synthesiser on its I2C bus (device $50: the video driver programs it with
// three RdWrIIC packets per mode-set, and the retrace period derives from
// what it wrote), the serial side, and the SCSI buses of the 53C825As.
static void tnt_connect(struct object *self, config_t *cfg) {
    tnt_setup(self, cfg); // the family root keeps no state of its own
    tnt_board_t *b = tnt_board_of(cfg);
    ppc_core_t core;
    ppc_core_cells(cfg, self, &core);
    static const cuda_i2c_ops_t control_i2c = {.write = tnt_control_i2c_write}; // write-only
    cuda_connect_i2c(core.cuda, &control_i2c, b->control);
    tnt_gc_take_core(b->gc, &core, cfg->machine->id);
    ppc_core_connect(cfg, &core, &tnt_lowspeed, b->gc);
    card_slots_connect_irq(cfg, tnt_pci_slot_irq, cfg); // the slots' INTA-D lines into Grand Central
    pulse_connect(scheduler_frame(cfg->scheduler), tnt_vbl, b); // the frame tick
}

// The family: every TNT board -- the Power Macintosh 7200 to 9600 and the
// Network Servers -- builds with it.
const object_build_ops_t tnt_family = {.children = tnt_children, .connect = tnt_connect};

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
static void tnt_vbl(void *rx, uint32_t word) {
    (void)word;
    tnt_board_t *b = rx;
    via_pulse_c(b->gc->core.via1, 0, 0); // VBL: CA1 low then high
    if (b->plat)
        tnt_plat_host_vbl(b->plat);
    else
        tnt_control_host_vbl(b->control);
    tnt_bandit_tick_vbl(b->gc->machine);
}

// A PCI slot's strapped INTA-D line.  The slot table names the Grand
// Central external it reaches (23-25 on Bandit 1, 27-29 on Bandit 2 — the
// 9500's own published external-interrupt assignment); the lines are
// level-sensitive, which the interrupt block's mode-1 "interrupt on
// change" semantics already handle, deassert edge included.  The receiver
// of the slots' lines (card_slots_connect_irq), with the machine as `rx`.
static void tnt_pci_slot_irq(void *rx, int slot, bool active) {
    config_t *cfg = rx;
    const pci_slot_decl_t *d = pci_slot_decl_find(cfg->machine->pci_slots, slot);
    if (!d || d->int_line <= 0) {
        LOG_OBJ(tnt_board_of(cfg)->object, 1, "PCI slot %d asserted an interrupt but declares no line", slot);
        return;
    }
    tnt_gc_set_source(tnt_board_of(cfg)->gc, d->int_line, active);
}

// Floppy: the one internal SuperDrive behind SWIM3 (swim3.c).  Drive 1 is
// the only bay the family has — no external port — so slot 1 refuses
// whatever the caller asks.
//
// The board's one internal SuperDrive is the same shape the Quadras and the
// PDM Power Macs present, so the five profiles reference the shared
// mac_floppy_slots_1hd (slot_tables.h) rather than the TNT keeping a seventh
// identical copy.  The floppy controller's operations (bounded by the drive count) refuse
// every drive past that one slot.

// The Power Macintosh boards' internal bus, MESH: the hard disk bay at ID 0
// and the 3.5" bay at ID 1 (the 8500 and 9500 add a second 3.5" bay at ID 2).
// The external connector and the CD-ROM bay are on the board's other bus, the
// 53C94 in Curio (`gc.scsi[0]`): the factory CD-ROM drive is at ID 3.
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
    {.path = "machine.board.pci_bridge[0].gc.scsi[0].bus",                                                             \
     .label = "SCSI",                                                                                                  \
     .kind = STORAGE_KIND_SCSI,                                                                                        \
     .units = MAC_SCSI_UNITS,                                                                                          \
     .reserved = MAC_SCSI_RESERVED,                                                                                    \
     .external_connector = true,                                                                                       \
     .bays = tnt_bays_53c94,                                                                                           \
     .accepts = STORAGE_DEV_HD | STORAGE_DEV_CD}

const storage_bus_decl_t tnt_storage_7500[] = {
    MAC_SCSI_BUS("machine.board.pci_bridge[0].gc.scsi[1].bus", "Internal fast SCSI", tnt_bays_7500, false),
    TNT_SCSI_53C94_BUS,
    {0},
};

const storage_bus_decl_t tnt_storage_8500[] = {
    MAC_SCSI_BUS("machine.board.pci_bridge[0].gc.scsi[1].bus", "Internal fast SCSI", tnt_bays_8500, false),
    TNT_SCSI_53C94_BUS,
    {0},
};

// A hard disk in the internal bay, and the factory CD-ROM drive at ID 3 on
// the 53C94's bus.
const storage_device_decl_t tnt_default_storage[] = {
    {.bus = 0, .unit = 0, .type = STORAGE_DEV_HD},
    {.bus = 1, .unit = 3, .type = STORAGE_DEV_CD},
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
    {.bus = 0, .unit = 0, .type = STORAGE_DEV_CD},
    {.bus = 0, .unit = 2, .type = STORAGE_DEV_HD},
    {0},
};

// The front keyswitch, a construction input (gbus.c): Apple's position
// names, Unlocked by default -- the machine's normal running position.
static const config_value_decl_t ans_keyswitch_values[] = {
    {.id = ANS_KEY_ID_UNLOCKED, .label = "Unlocked"},
    {.id = ANS_KEY_ID_SERVICE, .label = "Service"},
    {.id = ANS_KEY_ID_LOCKED, .label = "Locked"},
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
     .builtin_card_id = "tnt_control",                                                                                 \
     .function = "display",                                                                                            \
     .function_index = -1}

// The one-Bandit boards' PCI topology (7500, 8500).  Three sockets on Bandit
// 1 at IDSEL 13/14/15 — the ROM's own `slot-names` bitmask ($0000E000) on
// the bandit node, corroborated by Apple's Network Server developer note
// IDSEL table — with their strapped INTA-D lines on Grand Central
// externals 23/24/25 (Apple's 9500 external-interrupt table, §1.4).
// Control is the soldered-down video device the machine names, on the
// Chaos display bus.
const char *const tnt_pci_bus_places[] = {
    [TNT_PCI_BUS_1] = "board.pci_bridge[0]",
    [TNT_PCI_BUS_2] = "board.pci_bridge[1]",
    [TNT_PCI_BUS_VCI] = "board.display_bridge",
};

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
     .builtin_card_id = "cirrus_54m30",
     .function = "display", // soldered to Bandit 1: its `display`
     .function_index = -1},
    // The two 53C825As are SCSI controllers soldered to Bandit 1: by their
    // role's name under it, `scsi[0]` and `scsi[1]` in device order, each
    // with its bus.
    {.slot = 8,
     .kind = PCI_SLOT_BUILTIN,
     .label = "Fast and wide SCSI-2 controller (channel 0)",
     .detail = "FWSCSI0",
     .bus = TNT_PCI_BUS_1,
     .device = 17,
     .int_line = ANS_INT_FW0,
     .builtin_card_id = "sym53c825_0",
     .function = "scsi",
     .function_index = 0},
    {.slot = 9,
     .kind = PCI_SLOT_BUILTIN,
     .label = "Fast and wide SCSI-2 controller (channel 1)",
     .detail = "FWSCSI1",
     .bus = TNT_PCI_BUS_1,
     .device = 18,
     .int_line = ANS_INT_FW1,
     .builtin_card_id = "sym53c825_1",
     .function = "scsi",
     .function_index = 1},
    {0},
};

// The configuration's records in Grand Central's NVRAM (its construct
// writes them): Mac OS keeps its PRAM in the NVRAM's XPRAM partition here,
// not in Cuda, so the SysParam and startup-device records go there.
void tnt_nvram_seed(uint8_t *nv, const machine_build_params_t *p) {
    mac_seed_of_nvram(nv, p->profile, p->desc, &of_nvram_defaults_tnt);
    mac_seed_of_config_vars(nv, p->desc); // last: its boot-device wins
}
