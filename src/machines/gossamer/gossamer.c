// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// gossamer.c
// The Gossamer family substrate (the beige Power Macintosh G3).  See
// gossamer.h for the platform.
//
// Memory model (Grackle address map B, MPC106UM Table 3-4; Apple, "Power
// Macintosh G3 Computers" Developer Note, 1998):
//   $00000000-RAM top   SDRAM, decoded by Grackle's bank registers once
//                       the boot program has programmed them from the
//                       DIMMs' SPD bytes (grackle.c); before that the
//                       range reads all-ones
//   $80000000-$FCFFFFFF PCI memory, 1:1 — Heathrow's BAR0 at $F3000000,
//                       the on-board ATI and slot cards wherever Open
//                       Firmware assigns them
//   $FD000000-$FDFFFFFF PCI memory 0-16 MB
//   $FE000000-$FE7FFFFF PCI I/O 0-8 MB
//   $FEC00000/$FEE00000 Grackle CONFIG_ADDR / CONFIG_DATA
//   $FEF00000           PCI interrupt acknowledge (nothing answers)
//   $FF000000-$FF7FFFFF ROM bank 1: the board register at +4
//   $FF800000-$FFFFFFFF ROM bank 0: the 4 MB image, aliased through 8 MB
//                       (the 750 fetches its reset vector at $FFF00100)

#include "gossamer.h"
#include "config_seed.h"

#include "cuda.h" // the shared behavioral Cuda model (core/peripherals/)
#include "davbus.h"
#include "dbdma.h"

#include "adb.h"
#include "appletalk.h"
#include "checkpoint.h"
#include "checkpoint_images.h"
#include "debug.h"
#include "floppy.h"
#include "image.h"
#include "log.h"
#include "mac_host_io.h"
#include "machine_build.h"
#include "machine_checkpoint.h"
#include "machine_teardown.h"
#include "of_nvram.h"
#include "page_fill.h"
#include "pci.h"
#include "ppc.h"
#include "ppc_build.h"
#include "rom.h"
#include "rtc.h"
#include "scc.h"
#include "scheduler.h"
#include "scsi.h"
#include "scsi_mesh.h"
#include "slot_tables.h"
#include "swim3.h"
#include "swim3_dbdma.h"
#include "via.h"

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

LOG_USE_CATEGORY_NAME("board");

// ============================================================
// Memory layout
// ============================================================

static void gos_memory_layout(config_t *cfg) {
    // ROM: the 4 MB image at $FFC00000, and its alias at $FF800000 — "any
    // system ROM space that is not physically implemented in a bank will be
    // aliased to the physical device(s) within that bank" (MPC106UM §6.5).
    uint8_t *rom = ram_native_pointer(cfg->memory_map, cfg->ram_size);
    uint32_t rom_pages = cfg->machine->rom_size >> MEM_PAGE_SHIFT;
    for (uint32_t p = 0; p < rom_pages; p++) {
        page_fill_identity_sv((GOS_ROM_BASE >> MEM_PAGE_SHIFT) + p, rom + (p << MEM_PAGE_SHIFT), false);
        page_fill_identity_sv((GOS_ROM_BANK0 >> MEM_PAGE_SHIFT) + p, rom + (p << MEM_PAGE_SHIFT), false);
    }

    // PCI: the root, then the bridge (config ports, the bus, Grackle's own
    // header, the windows, the board page), then Heathrow on the bus.
    cfg->pci = pci_root_create(cfg);
    pci_init(cfg->pci, cfg->machine->pci_slots);
    gos_grackle_init(cfg);
    gos_heathrow_pci_attach(cfg);
}

// ============================================================
// DBDMA hooks
// ============================================================
// Bus-master DMA: RAM through the host backing store (descriptors and
// data buffers live there), anything else through the bus's slow path.
// The RAM fast path must respect the Grackle decode — RAM is contiguous
// from 0 once the ROM has sized it, and DMA never runs before that.

static void gos_dbdma_mem_read(void *ctx, uint32_t phys, uint8_t *buf, uint32_t len) {
    config_t *cfg = (config_t *)ctx;
    if (phys < cfg->ram_size && len <= cfg->ram_size - phys) {
        memcpy(buf, ram_native_pointer(cfg->memory_map, 0) + phys, len);
        return;
    }
    for (uint32_t i = 0; i < len; i++)
        buf[i] = memory_read_uint8_slow(phys + i);
}

static void gos_dbdma_mem_write(void *ctx, uint32_t phys, const uint8_t *buf, uint32_t len) {
    config_t *cfg = (config_t *)ctx;
    if (phys < cfg->ram_size && len <= cfg->ram_size - phys) {
        uint8_t *dst = ram_native_pointer(cfg->memory_map, 0) + phys;
        memory_host_written(dst, len); // bus-master DMA over cached code
        memcpy(dst, buf, len);
        return;
    }
    for (uint32_t i = 0; i < len; i++)
        memory_write_uint8_slow(phys + i, buf[i]);
}

// A channel completion is a held level on the channel's source (the
// Heathrow table, not the index) until its Clear bit is written.
static void gos_dbdma_irq(void *ctx, int chan) {
    int src = gos_dbdma_source(chan);
    if (src >= 0)
        gos_set_source((config_t *)ctx, src, true);
}

// ============================================================
// VIA / Cuda, SCC, MESH wiring
// ============================================================

static void gos_via1_output(void *context, uint8_t port, uint8_t value) {
    gossamer_state_t *st = gos_st((config_t *)context);
    cuda_via1_port_output(st ? st->cuda : NULL, port, value);
}

static void gos_via1_shift_out(void *context, uint8_t byte) {
    gossamer_state_t *st = gos_st((config_t *)context);
    cuda_via1_shift_input(st ? st->cuda : NULL, byte);
}

// VIA IRQ -> Heathrow source $12 (IPL 1 in the kind-7 classification).
static void gos_via1_irq(void *context, bool active) {
    config_t *cfg = (config_t *)context;
    if (gos_st(cfg))
        gos_set_source(cfg, GOS_INT_VIA, active);
}

// Each ESCC channel interrupts on its own Heathrow source: ch-a $0F, ch-b
// $10.  Mac OS 9 binds the native Open Transport LocalTalk driver's
// handler to ch-b alone; with a channel B event raised on both sources,
// the 68k SCC dispatcher took it first and reset the External/Status
// latch, and the LocalTalk driver's handler never ran.
static void gos_scc_irq(void *context, bool active) {
    config_t *cfg = (config_t *)context;
    if (!gos_st(cfg))
        return;
    unsigned chans = active ? scc_irq_channels(cfg->scc) : 0;
    gos_set_source(cfg, GOS_INT_SCCA, (chans & 1) != 0);
    gos_set_source(cfg, GOS_INT_SCCB, (chans & 2) != 0);
}

static void gos_mesh_irq(void *ctx, bool level) {
    gos_set_source((config_t *)ctx, GOS_INT_MESH, level);
}

static void gos_mesh_dbdma_kick(void *ctx) {
    dbdma_kick(gos_st((config_t *)ctx)->dbdma, GOS_DMA_MESH);
}

// ============================================================
// SWIM3 glue: +$15000, source $13, DBDMA channel 1 -- the chip, and the
// byte ring and channel port shared with TNT (runtime/swim3_dbdma.c)
// ============================================================

// The chip's IRQ pin: Heathrow source $13
static void fd_set_irq(void *ctx, bool level) {
    gos_set_source((config_t *)ctx, GOS_INT_SWIM3, level);
}

void gos_swim3_bind(config_t *cfg) {
    gossamer_state_t *st = gos_st(cfg);
    swim3_dbdma_bind(&st->fdport, &st->swim3, cfg->floppy, cfg->scheduler);
}

// Wire the port to DBDMA channel 1 (once, at construction)
static void gos_swim3_init(config_t *cfg) {
    swim3_dbdma_init(&gos_st(cfg)->fdport, gos_st(cfg)->dbdma, GOS_DMA_SWIM3, fd_set_irq, cfg);
}

// ============================================================
// Substrate lifecycle
// ============================================================

// The NVRAM is non-volatile: its content survives machine.restart (the
// power switch) because a restart never destroys the machine, and a new
// machine (machine.boot) gets a new part -- the TNT rule
// and its reasons (tnt.c).  Nothing carries it across a teardown.  The new
// part holds what the board's own firmware formats (of_nvram.h): OF 2.4's
// variables and the ROM's parameter RAM defaults.  The Rev A ROM's OF
// 2.0f1 accepts it as it stands (its own format differs in one default,
// diag-device).

// Pulling the battery: the store goes back to what a new board carries.
void gos_nvram_clear(config_t *cfg) {
    gossamer_state_t *st = gos_st(cfg);
    if (st)
        of_nvram_factory(st->hr.nvram, &of_nvram_defaults_g3);
    LOG(1, "NVRAM cleared (battery removed)");
}

// Checkpoint parts of the board's own (machine_parts.h), each the block of
// one node in machine.board: Grackle, Heathrow and its NVRAM, the I2C bus
// and its devices, and the Screamer registers.

// Grackle's config space and its CONFIG_ADDR latch, and its device-0 header.
#define GOS_GRACKLE_CP_FIELDS(OP, cp, st)                                                                              \
    CP_FIELD(OP, cp, (st)->grackle.cfg);                                                                               \
    CP_FIELD(OP, cp, (st)->grackle.cfg_addr);                                                                          \
    CP_FIELD(OP, cp, (st)->grackle_dev.cfg)
// Heathrow's registers, and its PCI header; its store is the nvram node's.
#define GOS_HR_CP_FIELDS(OP, cp, st)                                                                                   \
    OP((cp), &(st)->hr, offsetof(gos_heathrow_t, nvram));                                                              \
    CP_FIELD(OP, cp, (st)->heathrow_dev.cfg)
#define GOS_NVRAM_CP_FIELDS(OP, cp, st) CP_FIELD(OP, cp, (st)->hr.nvram)
// The I2C bus's byte pointer, and its devices.
#define GOS_I2C_CP_FIELDS(OP, cp, st) CP_FIELD(OP, cp, (st)->i2c.ptr)
#define GOS_PERCH_CP_FIELDS(OP, cp, st)                                                                                \
    CP_FIELD(OP, cp, (st)->i2c.perch);                                                                                 \
    CP_FIELD(OP, cp, (st)->i2c.perch_present)
#define GOS_TDA_CP_FIELDS(OP, cp, st)      CP_FIELD(OP, cp, (st)->i2c.tda7433)
#define GOS_SCREAMER_CP_FIELDS(OP, cp, st) CP_FIELD(OP, cp, (st)->screamer)

// Saves and loads one of the board's chip blocks (the ones above).
#define GOS_CHIP_PART(NAME, FIELDS)                                                                                    \
    static void part_save_gos_##NAME(void *obj, checkpoint_t *cp) {                                                    \
        FIELDS(system_write_checkpoint_data, cp, gos_st((config_t *)obj));                                             \
    }                                                                                                                  \
    static void part_load_gos_##NAME(void *obj, checkpoint_t *cp) {                                                    \
        FIELDS(system_read_checkpoint_data, cp, gos_st((config_t *)obj));                                              \
    }
GOS_CHIP_PART(grackle, GOS_GRACKLE_CP_FIELDS)
GOS_CHIP_PART(heathrow, GOS_HR_CP_FIELDS)
GOS_CHIP_PART(nvram, GOS_NVRAM_CP_FIELDS)
GOS_CHIP_PART(i2c, GOS_I2C_CP_FIELDS)
GOS_CHIP_PART(perch, GOS_PERCH_CP_FIELDS)
GOS_CHIP_PART(tda7433, GOS_TDA_CP_FIELDS)
GOS_CHIP_PART(screamer, GOS_SCREAMER_CP_FIELDS)

// An SPD EEPROM's 256 bytes.
static void part_save_gos_spd(void *obj, checkpoint_t *cp) {
    system_write_checkpoint_data(cp, obj, GOS_SPD_SIZE);
}

// Loads an SPD EEPROM.
static void part_load_gos_spd(void *obj, checkpoint_t *cp) {
    system_read_checkpoint_data(cp, obj, GOS_SPD_SIZE);
}

// === The board's nodes =======================================================

static const class_desc_t gos_board_class = {
    .name = "gossamer_board",
    .doc = "The Gossamer board: the $FF000000 board register page",
};

static const class_desc_t gos_dbdma_class = {
    .name = "dbdma",
    .doc = "Heathrow's DBDMA engine: thirteen channel blocks",
};

static const class_desc_t gos_i2c_class = {
    .name = "i2c_bus",
    .doc = "Cuda's I2C bus: the DIMMs' SPD EEPROMs, the personality card's ID EEPROM and the audio processor",
};

static const class_desc_t gos_spd_class = {
    .name = "spd_eeprom",
    .doc = "A DIMM's serial presence detect EEPROM",
};

static const class_desc_t gos_perch_class = {
    .name = "perch_eeprom",
    .doc = "The personality card's ID EEPROM (Open Firmware's /perch)",
};

static const class_desc_t gos_tda7433_class = {
    .name = "tda7433",
    .doc = "The TDA7433 audio processor between the codec and the speaker",
};

// Place the chips the shared code made under Heathrow, in the tree's order.
static void gos_place_nodes(config_t *cfg) {
    gossamer_state_t *st = gos_st(cfg);
    struct object *hr = st->hr_object;
    machine_node_move(via_object(cfg->via1), hr, NULL);
    machine_node_move(cuda_object(st->cuda), hr, NULL);
    machine_node_move(rtc_object(cfg->rtc), hr, NULL);
    machine_node_move(scc_object(cfg->scc), hr, NULL);
    machine_node_move(floppy_object(cfg->floppy), hr, NULL);
    machine_node_move(scsi_object(cfg->scsi), hr, NULL);
    machine_node_move(st->screamer_host.snd_object, hr, NULL);
    machine_node_move(st->ata_object, hr, NULL);
    machine_node_move(st->bmac_object, hr, "ethernet");
}

// The floppy controller (its plain-data prefix) and its DBDMA byte ring.
static void part_save_gossamer_swim3(void *obj, checkpoint_t *cp) {
    gossamer_state_t *st = gos_st((config_t *)obj);
    swim3_checkpoint(&st->swim3, cp);
    CP_FIELD(system_write_checkpoint_data, cp, st->fdport.ring);
}

// Load the part over the board as built.
static void part_load_gossamer_swim3(void *obj, checkpoint_t *cp) {
    config_t *cfg = obj;
    gossamer_state_t *st = gos_st(cfg);
    swim3_restore(&st->swim3, cp);
    CP_FIELD(system_read_checkpoint_data, cp, st->fdport.ring);
    gos_swim3_bind(cfg);
    gos_recompute_irq(cfg);
}

MACHINE_PART_SAVE(gos_ata_checkpoint_save, config_t)
MACHINE_PART_SAVE(gos_bmac_checkpoint_save, config_t)
MACHINE_PART_LOAD_EXTERN(gos_bmac, gos_bmac_load, config_t)
MACHINE_PART_LOAD_EXTERN(gos_ata, gos_ata_load, config_t)

// A restore: every PCI device loaded its config header (its decode waits for
// the bus windows, which the build made); VIA1's outputs and the interrupt
// fabric from the loaded registers.
static void gos_board_restored(void *ctx) {
    config_t *cfg = ctx;
    gos_grackle_remap(cfg); // reads only the Grackle fields
    pci_replay_decode(cfg->pci);
    via_redrive_outputs(cfg->via1);
    gos_recompute_irq(cfg);
}

// A restore: the interrupt fabric once every cell feeding it is loaded.
static void gos_irq_restored(void *ctx) {
    gos_recompute_irq((config_t *)ctx);
}

// CPI 1: the 750 sustains close to one instruction per clock, and with the
// translation tier the host can pace 267 MIPS of busy guest at 1x (CPI 2
// halved a fully busy guest to 134 MIPS of real time).
#define GOS_CPI 1

// The ESCC behind Heathrow's two apertures; RTxC 3.6864 MHz, the value every
// driver assumes (Linux ZS_CLOCK 3686400; NetBSD "RTxC is 230400*16").
// VIA1: the 6522 cell at Heathrow +$16000 ($200 stride), timers at the
// classic 783.36 kHz.
static const ppc_lowspeed_opts_t gos_lowspeed = {
    .scc_irq = gos_scc_irq,
    .scc_rtxc_hz = 3686400,
    .via1_output = gos_via1_output,
    .via1_shift_out = gos_via1_shift_out,
    .via1_irq = gos_via1_irq,
};

// The machine's objects, in the order they are built (machine_build.h): the
// PowerPC core, its I/O cells moved under Heathrow once it exists.  The
// chipset and the devices behind it are the family construct's.
static void gos_children(const void *params, struct object_emit *e) {
    ppc_core_children(e, params, GOS_CPI, "board.grackle.heathrow");
}

static void *gos_construct(struct object *self, const void *params, config_t *cfg) {
    (void)params;
    checkpoint_t *cp = machine_build_checkpoint();
    gossamer_state_t *st = calloc(1, sizeof(*st));
    if (!st) {
        LOG(0, "Error: out of memory allocating the machine state for %s", cfg->machine->name);
        return NULL;
    }
    cfg->machine_context = st;
    of_nvram_factory(st->hr.nvram, &of_nvram_defaults_g3); // a checkpoint below restores over it
    const gossamer_board_desc_t *board = gos_board(cfg);

    // The 750 with the board's PVR and PLL straps.  Time base and
    // decrementer at bus/4 = 16,705,000 Hz (the tree's timebase-frequency
    // $00FEE5E8; MPC750UM S2.1.1).
    const ppc_core_opts_t core = {
        .fill_page = page_fill_identity_sv,
        .cpi = GOS_CPI,
        .tb_hz = board->bus_hz / 4u,
        .set_identity = true,
        .pvr = board->pvr,
        .hid1 = board->hid1,
    };
    ppc_core_construct(cfg, self, &core, &gos_lowspeed);

    // Cuda: the 341S0060 part with firmware 2.40, the RTC seed in the
    // Mode3Clock tick (the PDM/TNT choice), and the board's I2C bus.
    st->cuda = ppc_build_cuda(cfg, cp);
    if (!st->cuda)
        return NULL;
    cuda_set_firmware_240(st->cuda);
    cuda_attach_i2c_bus(st->cuda, gos_i2c_read, gos_i2c_write, cfg);

    // The board, Grackle and Heathrow behind it: machine.board.grackle.heathrow,
    // with its non-volatile store.
    struct object *board_node = machine_board_node(cfg, &gos_board_class);
    gos_grackle_attach_objects(cfg);
    gos_heathrow_attach_objects(cfg);
    machine_node_move(st->grackle_object, board_node, NULL);
    machine_set_slot_holder(cfg, MACHINE_SLOTS_PCI, GOS_PCI_BUS, st->grackle_object);
    machine_node_move(st->hr_object, st->grackle_object, NULL);
    machine_node_move(st->nvram_object, st->hr_object, NULL);

    // DBDMA: Heathrow's thirteen channel blocks.
    st->dbdma = dbdma_init(DBDMA_CHANNELS_HEATHROW);
    if (!st->dbdma)
        return NULL;
    machine_part_node(cfg, cp, machine_chip_node(cfg, st->hr_object, &gos_dbdma_class, st->dbdma, "dma"),
                      part_save_dbdma, part_load_dbdma, st->dbdma);
    cfg->floppy = floppy_init(FLOPPY_TYPE_SWIM3, cfg->scheduler, machine_floppy_count(cfg), config_images(cfg));
    machine_part_object(cfg, cp, floppy_object(cfg->floppy));
    gos_swim3_bind(cfg);
    gos_swim3_init(cfg);
    gos_scc_dma_init(cfg);
    static const dma_mem_port_t dbdma_port = {
        .read_block = gos_dbdma_mem_read,
        .write_block = gos_dbdma_mem_write,
    };
    dma_mem_port_t port = dbdma_port;
    port.ctx = cfg;
    dbdma_set_memory_port(st->dbdma, &port);
    dbdma_set_irq_hook(st->dbdma, gos_dbdma_irq, cfg);
    swim3_register_events(&st->swim3);
    swim3_xfer_register_events(&st->swim3);

    // The Screamer face of the DAVbus cell, output on channel 8 (the ROM's
    // boot program polls its status word for codec-ready before anything
    // else sound-related; the 68k Start Manager plays the boot beep here).
    davbus_host_t *snd = &st->screamer_host;
    snd->regs = &st->screamer;
    snd->sched = cfg->scheduler;
    snd->dbdma = st->dbdma;
    snd->out_chan = GOS_DMA_AUD_OUT;
    snd->input = true; // the record channel runs (silence): see davbus.c
    snd->in_chan = GOS_DMA_AUD_IN;
    snd->cpu_hz = cfg->machine->freq;
    snd->screamer = true;
    snd->post_gains = gos_tda7433_gains; // the TDA7433 between the codec and the speaker
    snd->post_ctx = cfg;
    davbus_register_events(snd);
    davbus_init(snd);
    davbus_reset(snd);

    // Board state: the DIMMs and their SPD bytes first (the Grackle bank
    // inventory reads them), then Heathrow, then the memory map.
    gos_i2c_init(cfg);
    gos_heathrow_init(cfg);
    gos_memory_layout(cfg);

    // The PCI slot walk: builtins and whatever the boot document names.
    pci_seat_slots(cfg->pci, cp);

    // The board's own chips: Grackle, Heathrow and its store, the I2C bus
    // with its EEPROMs and audio processor, the Screamer registers.
    machine_part_node(cfg, cp, st->grackle_object, part_save_gos_grackle, part_load_gos_grackle, cfg);
    machine_part_node(cfg, cp, st->hr_object, part_save_gos_heathrow, part_load_gos_heathrow, cfg);
    machine_part_node(cfg, cp, st->nvram_object, part_save_gos_nvram, part_load_gos_nvram, cfg);
    struct object *i2c = machine_chip_node(cfg, cuda_object(st->cuda), &gos_i2c_class, cfg, "i2c");
    machine_part_node(cfg, cp, i2c, part_save_gos_i2c, part_load_gos_i2c, cfg);
    for (int n = 0; n < GOS_DIMMS; n++)
        machine_part_node(cfg, cp, machine_indexed_chip(cfg, i2c, "spd", n, &gos_spd_class, st->i2c.spd[n]),
                          part_save_gos_spd, part_load_gos_spd, st->i2c.spd[n]);
    machine_part_node(cfg, cp, machine_chip_node(cfg, i2c, &gos_perch_class, cfg, "personality_id"),
                      part_save_gos_perch, part_load_gos_perch, cfg);
    machine_part_node(cfg, cp, machine_chip_node(cfg, i2c, &gos_tda7433_class, cfg, "audio_processor"),
                      part_save_gos_tda7433, part_load_gos_tda7433, cfg);
    machine_part_node(cfg, cp, st->screamer_host.snd_object, part_save_gos_screamer, part_load_gos_screamer, cfg);
    // Every PCI device read its config header with its own part; its decode
    // waits for the bus windows, which exist now.
    machine_part_restored(cfg, cp, gos_board_restored, cfg);

    // SCSI: the one MESH bus (internal and external connectors share it).
    cfg->scsi = machine_scsi_bus_init(cfg, "scsi");
    machine_part_object(cfg, cp, scsi_object(cfg->scsi));
    st->mesh = mesh_init(cfg->scheduler);
    machine_part_scsi_chip(cfg, cp, cfg->scsi, "mesh", part_save_mesh, part_load_mesh, st->mesh);
    mesh_attach_bus(st->mesh, cfg->scsi);
    line_connect(mesh_irq_line(st->mesh), gos_mesh_irq, cfg, NULL);
    mesh_set_dbdma_kick(st->mesh, gos_mesh_dbdma_kick, cfg);
    // The SCSI bus of every card in a PCI socket that brings one; the slot
    // walk above seated the cards.
    machine_card_scsi_buses(cfg, cp);
    dbdma_port_t mesh_port = {
        .out = mesh_port_out,
        .in = mesh_port_in,
        .s_bits = NULL,
        .burst = MESH_DMA_BURST,
        .ctx = st->mesh,
    };
    dbdma_set_port(st->dbdma, GOS_DMA_MESH, &mesh_port);

    machine_part_node(cfg, cp, floppy_controller_object(cfg->floppy), part_save_gossamer_swim3,
                      part_load_gossamer_swim3, cfg);

    // The two ATA cells and their ATAPI back end.
    gos_ata_init(cfg);
    gos_ata_attach_objects(cfg);
    machine_part_node(cfg, cp, st->ata_object, gos_ata_checkpoint_save_part, part_load_gos_ata, cfg);
    gos_bmac_init(cfg);
    gos_bmac_attach_objects(cfg);
    machine_part_node(cfg, cp, st->bmac_object, gos_bmac_checkpoint_save_part, part_load_gos_bmac, cfg);
    machine_part_restored(cfg, cp, gos_irq_restored, cfg);
    gos_place_nodes(cfg);

    cfg->debugger = debug_init();
    return st;
}

static void gos_connect(struct object *self, config_t *cfg) {
    (void)self;
    ppc_core_connect(cfg, &gos_lowspeed);
}

// The family's state goes after its teardown (gos_teardown)
static void gos_destroy(void *state, config_t *cfg) {
    if (cfg->machine_context == state)
        cfg->machine_context = NULL;
    free(state);
}

static const object_build_ops_t gos_build = {
    .children = gos_children, .construct = gos_construct, .connect = gos_connect, .destroy = gos_destroy};

// The board's reset net: every chip back to power-on (NVRAM survives).
// A power cycle's power-on-only half (machine_profile.h): Cuda stays
// powered, but the host side of its VIA1 handshake went down under it.
static void gossamer_power_on(config_t *cfg) {
    cuda_host_power_cycle(gos_st(cfg)->cuda);
}

static void gossamer_bus_reset(config_t *cfg) {
    gossamer_state_t *st = gos_st(cfg);
    gos_grackle_reset(cfg);
    gos_heathrow_init(cfg);
    dbdma_reset(st->dbdma);
    davbus_reset(&st->screamer_host);
    swim3_reset(&st->swim3);
    mesh_reset(st->mesh);
    gos_ata_reset(cfg);
    gos_bmac_reset(cfg);
    scc_reset(cfg->scc);
    system_reset_common_devices(cfg);
    gos_recompute_irq(cfg);
}

static void gossamer_teardown(config_t *cfg) {
    gossamer_state_t *st = gos_st(cfg);
    if (st) {
        gos_bmac_detach_objects(cfg);
        gos_ata_detach_objects(cfg);
        gos_heathrow_detach_objects(cfg);
        gos_grackle_detach_objects(cfg);
        davbus_teardown(&st->screamer_host);
        if (st->mesh) {
            mesh_delete(st->mesh);
            st->mesh = NULL;
        }
        gos_ata_teardown(cfg);
        gos_bmac_teardown(cfg);
    }
    if (cfg->floppy) {
        floppy_delete(cfg->floppy);
        cfg->floppy = NULL;
    }
    if (st && st->dbdma) {
        dbdma_delete(st->dbdma);
        st->dbdma = NULL;
    }
    if (st && st->cuda) {
        cuda_delete(st->cuda);
        st->cuda = NULL;
    }
    ppc_core_teardown(cfg);
    machine_teardown_config_devices(cfg); // the adb after the Cuda above, then the rest
}

// Frame tick: the 60.15 Hz reference into VIA1 CA1 (the Cuda driver waits
// for a CA1 edge in its init — the TNT/PDM/AV wiring), media polling and
// the PCI cards' VBL.
static void gossamer_trigger_vbl(config_t *cfg) {
    via_pulse_c(cfg->via1, 0, 0); // VBL: CA1 low then high
    image_tick_all(cfg);
    pci_tick_vbl(cfg->pci);
}

// A PCI slot's INTA-D line reaches the Heathrow source its declaration
// names (A1/B1/C1 -> $17/$18/$19, the ATI -> $16).
static void gossamer_pci_slot_irq(config_t *cfg, int slot, bool active) {
    const pci_slot_decl_t *d = pci_slot_decl_get(cfg->pci, slot);
    if (!d || d->int_line <= 0) {
        LOG(1, "PCI slot %d asserted an interrupt but declares no line", slot);
        return;
    }
    gos_set_source(cfg, d->int_line, active);
}

// The board's storage: the MESH SCSI bus (the internal 50-pin cable and the
// external DB-25 on one bus, with no named bay) and Heathrow's two ATA
// buses.  A stock machine has its hard disk and CD-ROM drive on ATA; the
// default configuration keeps them on SCSI until the ROM's expected ATA
// placement is checked.  An ATA bus takes hard disks and ATAPI CD-ROM
// drives: the Mac OS X 10.0 install CD boots and installs from the secondary
// bus's master (Open Firmware's ide@21000/@0).  The startup record names a
// SCSI ID, so only the SCSI bus can hold the startup device.
const storage_bus_decl_t gossamer_storage[] = {
    {.id = "scsi",
     .label = "SCSI",
     .detail = "MESH",
     .kind = STORAGE_KIND_SCSI,
     .media_bus = MEDIA_BUS_SCSI,
     .units = MAC_SCSI_UNITS,
     .reserved = MAC_SCSI_RESERVED,
     .external_connector = true,
     .accepts = STORAGE_DEV_HD | STORAGE_DEV_CD,
     .startup_ok = true},
    {.id = "ata0",
     .label = "Primary ATA bus",
     .kind = STORAGE_KIND_ATA,
     .media_bus = MEDIA_BUS_ATA,
     .media_unit_base = 0,
     .units = 0x3u,
     .accepts = STORAGE_DEV_HD | STORAGE_DEV_CD,
     .startup_ok = true},
    {.id = "ata1",
     .label = "Secondary ATA bus",
     .kind = STORAGE_KIND_ATA,
     .media_bus = MEDIA_BUS_ATA,
     .media_unit_base = 2,
     .units = 0x3u,
     .accepts = STORAGE_DEV_HD | STORAGE_DEV_CD,
     .startup_ok = true},
    {0},
};

// The SCSI path the install CD boots through: a hard disk at ID 0 and the
// CD-ROM drive at the era's ID 3.
const storage_device_decl_t gossamer_default_storage[] = {
    {.bus = "scsi", .unit = 0, .type = STORAGE_DEV_HD},
    {.bus = "scsi", .unit = 3, .type = STORAGE_DEV_CD},
    {0},
};

// The ATI Rage Pro on the board, the machine's built-in video.  Its monitors
// are the card kind's rows (mach64gx.c, the GX's): the 13" (Apple's 14" RGB
// sense), the 15", 17" and 20" multiple-scan displays and the 21".  The sense
// code decides the modes the ATI driver offers: Mac OS X 10.0 runs the 17" at
// 640 x 480 through 1024 x 768.  Or nothing at all ("none"): the FCode then
// reports nothing attached and Mac OS puts its desktop on a PCI display card.
const builtin_video_desc_t gossamer_builtin_video = {
    .detail = "ATI Rage Pro",
    .default_monitor = "13in_rgb",
    .slot_monitors = true,
};

// The DIMM totals both G3 profiles offer.
const uint32_t gossamer_ram_options_kb[] = {32768,  65536,  98304,  131072, 163840, 196608, 229376,
                                            262144, 294912, 327680, 360448, 393216, 425984, 458752,
                                            524288, 557056, 589824, 655360, 786432, 0};

// The Whisper card's ID EEPROM (I2C $53): a length/marker byte, the
// AA 55 AA signature, the NUL-terminated name, the version the tree
// surfaces as `version 00000002` (read back from a real Rev C machine with
// `8c 0 0a6 read-iic` at an Open Firmware prompt).
const uint8_t gossamer_whisper_eeprom[16] = {0x0F, 0xAA, 0x55, 0xAA, 'W',  'h',  'i',  's',
                                             'p',  'e',  'r',  0x00, 0x00, 0x00, 0x00, 0x02};

// The PCI topology: the three expansion sockets at devices $0D/$0E/$0F
// (the Grackle node's `slot-names 0000e000 "A1" "B1" "C1"`) with their
// strapped lines $17/$18/$19 (the ROM's device -> source pairs).  Grackle
// and Heathrow are the family's own devices, attached by grackle.c /
// heathrow.c, not slot entries.
const pci_slot_decl_t gossamer_pci_slots[] = {
    {.slot = 1,
     .kind = PCI_SLOT_SOCKET,
     .label = "PCI slot A1",
     .detail = "A1",
     .fill_order = 1,
     .bus = GOS_PCI_BUS,
     .device = GOS_DEV_SLOT_A1,
     .int_line = GOS_INT_SLOT_A1},
    {.slot = 2,
     .kind = PCI_SLOT_SOCKET,
     .label = "PCI slot B1",
     .detail = "B1",
     .fill_order = 2,
     .bus = GOS_PCI_BUS,
     .device = GOS_DEV_SLOT_B1,
     .int_line = GOS_INT_SLOT_B1},
    {.slot = 3,
     .kind = PCI_SLOT_SOCKET,
     .label = "PCI slot C1",
     .detail = "C1",
     .fill_order = 3,
     .bus = GOS_PCI_BUS,
     .device = GOS_DEV_SLOT_C1,
     .int_line = GOS_INT_SLOT_C1},
    // The on-board ATI Rage Pro, "slot" F1 in the firmware's slot names.
    // Its display is the screen when the configuration connects the monitor
    // to it (the built-in video's slot entry).
    {.slot = 4,
     .kind = PCI_SLOT_BUILTIN,
     .label = "Built-in video",
     .detail = "F1",
     .bus = GOS_PCI_BUS,
     .device = GOS_DEV_ATI,
     .int_line = GOS_INT_ATI,
     .builtin_card_id = "ati_rage_pro"},
    {0},
};

// Apple's Mac OS X patch for this board's Open Firmware 2.4 (the Rev C
// ROM): the Gossamer script of Mac OS X's `bless` data (hdbootdata, version
// 1.2.1, 1-30-2001), which the stub System of a Mac OS X disk's HFS wrapper
// writes on the first start.  Unpatched, the firmware cannot load BootX:
// `mac-io` has no decode-unit (no path with a unit address resolves), the
// partition loader claims the low memory the firmware holds, and there is
// no `bootr` to pass the kernel its arguments.  The script's last line is
// the factory nvramrc's own fix, kept.  g3.md section 2.8 walks through it.
// With `boot-device /AAPL,ROM` its `bootr` hands straight to the ROM's
// Mac OS boot, and a boot-device Open Firmware cannot boot from falls back
// to it, so Mac OS 8 and 9 start as on a factory store.
static const char gos_osx_nvramrc[] =
    "hex\n"
    ": $D find-device ;\n"
    ": $E device-end ;\n"
    ": $L BLpatch ; : $R BRpatch ;\n"
    ": $X execute ;\n"
    ": $p 0 to my-self property ;\n"
    ": $a \" /chosen\" $D $p $E ;\n"
    ": helpb ['] install-interrupt-vectors ['] noop $R\n"
    "0 4000 release-mem 8000 2000 release-mem ;\n"
    "10 buffer: km\n"
    "dev kbd\n"
    "get-key-map km swap move\n"
    "$E\n"
    ": ck 0 do swap dup 3 >> km + c@ 1 rot 7 and << and or loop ;\n"
    ": bootr 0d word count encode-string \" machargs\" $a\n"
    "0 0 1 ck if 0 and else dup 1 = if 3d 0 1 else f 3d 0 2 then ck if 40 or then then\n"
    "40 and if bye else helpb 1e 0 do ['] boot catch drop 1f4 ms loop then bye ;\n"
    ": myboot boot-command eval ;\n"
    "dev /packages/mac-parts\n"
    ": $M 7F00 - 4 ;\n"
    "' my-init-program 34 + ' $M $L\n"
    "' load-partition dup\n"
    "80 + ' 2drop $L\n"
    "104 + ' 0 $L\n"
    "' load 15C + ' 0 $L\n"
    "$E\n"
    "dev /packages/obp-tftp\n"
    ": $M dup 24 - HIS-ENET-HA 6 move 14 + ;\n"
    "' open 66C - ' $M $L\n"
    "$E\n"
    "dev mac-io\n"
    ": decode-unit parse-1hex ;\n"
    "$E\n"
    "ff000000 dup dup 400 28 do-map 4+ w@ 10 and 0=\n"
    "if 90b7 f3000032 w! then\n"
    "unselect-dev";

static const char *const gos_osx_patch[][2] = {
    {"use-nvramrc?", "true"         },
    {"load-base",    "600000"       },
    {"nvramrc",      gos_osx_nvramrc},
    {"boot-command", "0 bootr"      },
};

// The Open Firmware node of each ATA bus's controller, by storage bus id.
static const char *gos_ata_of_node(const char *bus) {
    if (strcmp(bus, "ata0") == 0)
        return "/pci@80000000/mac-io@10/ide@20000";
    if (strcmp(bus, "ata1") == 0)
        return "/pci@80000000/mac-io@10/ide@21000";
    return NULL;
}

// The Rev C ROM ($78F57389): the firmware the patch's addresses are for.
static bool gos_rom_is_rev_c(const config_t *cfg) {
    const rom_image_t *rom = &cfg->build_opts.rom;
    if (!rom->data)
        return false;
    rom_identity_t id;
    rom_identity_compute(rom->data, rom->size, &id);
    return strncmp(id.id, "78f57389", 8) == 0;
}

// The seeding step: Mac OS keeps its PRAM in the NVRAM's XPRAM partition;
// Open Firmware's partition gets the Mac OS X patch and, for a startup
// partition on ATA, the boot-device that names it -- what Startup Disk
// writes on a G3 that has run Mac OS X.
static void gossamer_seed(config_t *cfg) {
    gossamer_state_t *st = gos_st(cfg);
    if (!st)
        return;
    mac_seed_of_nvram(st->hr.nvram, cfg, &of_nvram_defaults_g3);
    if (gos_rom_is_rev_c(cfg)) {
        for (size_t i = 0; i < sizeof gos_osx_patch / sizeof gos_osx_patch[0]; i++) {
            const char *err = of_nvram_setenv(st->hr.nvram, gos_osx_patch[i][0], gos_osx_patch[i][1]);
            if (err)
                LOG(0, "Mac OS X NVRAM patch %s: %s", gos_osx_patch[i][0], err);
        }
        // An ATA startup partition: Open Firmware boots it, BootX when the
        // partition has one.  SCSI stays /AAPL,ROM -- the ROM's Mac OS boot
        // reads XPRAM's startup device -- as does a disk with no partition.
        const machine_startup_t *s = &cfg->build_opts.startup;
        const char *node = !s->none && s->partition > 0 ? gos_ata_of_node(s->bus) : NULL;
        if (node) {
            char dev[96];
            snprintf(dev, sizeof dev, "%s/@%d:%d", node, s->unit, s->partition);
            const char *err = of_nvram_setenv(st->hr.nvram, "boot-device", dev);
            if (err)
                LOG(0, "boot-device %s: %s", dev, err);
        }
    }
    mac_seed_of_config_vars(st->hr.nvram, cfg); // last: its boot-device wins
}

const machine_substrate_t gossamer_substrate = {
    .build = &gos_build,
    .bus_reset = gossamer_bus_reset,
    .power_on = gossamer_power_on,
    .teardown = gossamer_teardown,
    .seed = gossamer_seed,
    .pci_slot_irq = gossamer_pci_slot_irq,
    .trigger_vbl = gossamer_trigger_vbl,
    MAC_SUBSTRATE_HOST_IO,
    .media_attach = gos_media_attach,
    .media_present = gos_media_present,
    .media_eject = gos_media_eject,
    .media_image = gos_media_image,
};
