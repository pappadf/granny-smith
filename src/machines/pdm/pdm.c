// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// pdm.c
// The PDM family substrate (Power Macintosh 6100/7100/8100) — the first
// machines whose main CPU is the PowerPC 601 (config_t.cpu is NULL; the 68k
// world exists only as ROM bytes the 601 executes).  See pdm.h.
//
// Memory model (Developer Note Table 2-5, as exercised by the shipping
// ROM):
//   $00000000-$3FFFFFFF  DRAM bank windows, HMC-owned (hmc.c)
//   $40000000-$4FFFFFFF  the 4 MB ROM repeating every 4 MB (HWInit runs
//                        from the $40300000 alias, the OS from $40800000)
//   $50F00000-$50F4FFFF  the AMIC-decoded I/O island (amic.c + hmc port)
//   $5FFFF000            machine-ID page ($5FFFFFFC)
//   $90000000-$EFFFFFFF  NuBus super slot space, and
//   $F0000000-$FEFFFFFF  the BART register file + NuBus/PDS slot space
//                        (bart.c) — a window with no card behind it takes a
//                        recoverable transfer error
//   the rest of $60000000-$FEFFFFFF  decoded by nobody: reads $FF
//   $FF000000-$FFFFFFFF  ROM alias (601 reset vector fetches $FFF00100)

#include "pdm.h"

#include "cuda.h" // the shared behavioral Cuda model (core/peripherals/)

#include "adb.h"
#include "appletalk.h"
#include "checkpoint.h"
#include "chip_classes.h"
#include "config_seed.h"
#include "consistency.h"
#include "debug.h"
#include "floppy.h"
#include "image.h"
#include "log.h"
#include "mac_host_io.h"
#include "machine_build.h"
#include "machine_checkpoint.h"
#include "nubus.h"
#include "ppc.h"
#include "ppc_build.h"
#include "rtc.h"
#include "scc.h"
#include "scheduler.h"
#include "scsi.h"
#include "scsi_53c96.h"
#include "sound_surface.h"
#include "swim3.h"
#include "via.h"

#include <assert.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

LOG_USE_CATEGORY_NAME("board");

// ============================================================
// The family's NuBus topology (shared by the 7100 and the 8100)
// ============================================================

// Apple's own comparison table gives the family as 6100 = 1*, 7100 = 3,
// 8100 = 3 ("NuBus slots", Developer Note vol. 1), and its prose treats all
// four 7100/8100 variants as one: "The Power Macintosh 7100/66, 7100/66AV,
// 8100/80, and 8100/80AV contain three NuBus slots."  Hence one table.  The
// 6100's asterisk is the optional PDS adapter that carries the bridge itself
// -- see pm6100.c, which declares no slots AND no BART.
//
// The three NuBus connectors behind BART: $C/$D/$E.
//
// This is what the SOFTWARE uses, and it is the thing that matters — the
// slot number selects the address window a card answers in, the sResource
// the Slot Manager enumerates, and the pseudo-VIA2 interrupt bit the OS
// enables.  Measured on the shipping ROM: a booted 8100 enables slot-
// interrupt bits $38, i.e. bits 3/4/5, which under the Mac II bit = slot-9
// numbering are exactly $C/$D/$E — always those three, whichever connector
// holds a card — with bit 6 the built-in video VBL (it appears in the mask
// only when built-in video exists).  The ROM's own PDM slot-interrupt path
// masks the slot bits with $78, bits 3-6, agreeing.
//
// An earlier revision of this file declared $B/$C/$D from the schematic
// silkscreen (051-0333 rev A sheet 22, where the 96-pin connectors
// J11/J12/J13 are labelled NuBus Slot B, C and D).  That numbering is a
// board-level label, not the slot ID the software uses: a card seated in
// $B lands on interrupt bit 2, which nothing enables and nothing services,
// so its /NMRQ latched and stayed latched forever.  The Slot Manager then
// never ran that slot's VBL task queue — which, when the card is the main
// screen, is where the cursor task lives, so the mouse stopped moving.
// Each ships empty; the boot document names a card per slot.
//
// Apple's names for them are the silkscreen's -- NuBus slot B, C and D -- and
// those are what the configuration shows, with the slot ID the software uses
// as the detail.
const struct nubus_slot_decl pdm_nubus_slots_cde[] = {
    {.slot = 0xC, .kind = NUBUS_SLOT_SOCKET, .label = "NuBus slot B", .fill_order = 1},
    {.slot = 0xD, .kind = NUBUS_SLOT_SOCKET, .label = "NuBus slot C", .fill_order = 2},
    {.slot = 0xE, .kind = NUBUS_SLOT_SOCKET, .label = "NuBus slot D", .fill_order = 3},
    {0},
};

// ============================================================
// I/O island dispatch ($50F00000-$50F4FFFF)
// ============================================================
// All AMIC registers are byte-wide; wider accesses decompose into bytes,
// big-endian (MSB at the lowest address) — the convention every PDM driver
// programs multi-byte quantities with.  The board splits the island: the
// AMIC answers the first 256 KB, the HMC's serial port the rest.

static uint8_t pdm_io_read8(void *ctx, uint32_t offset) {
    pdm_board_t *b = ctx;
    if (offset >= PDM_AMIC_ISLAND_SIZE)
        return pdm_hmc_read(b->hmc, offset - PDM_AMIC_ISLAND_SIZE);
    return pdm_amic_read(b->amic, offset);
}

// An inspection: each chip's peek, nothing on the island changed.
static uint8_t pdm_io_peek8(void *ctx, uint32_t offset) {
    pdm_board_t *b = ctx;
    if (offset >= PDM_AMIC_ISLAND_SIZE)
        return pdm_hmc_peek(b->hmc, offset - PDM_AMIC_ISLAND_SIZE);
    return pdm_amic_peek(b->amic, offset);
}

static void pdm_io_write8(void *ctx, uint32_t offset, uint8_t value) {
    pdm_board_t *b = ctx;
    if (offset >= PDM_AMIC_ISLAND_SIZE)
        pdm_hmc_write(b->hmc, offset - PDM_AMIC_ISLAND_SIZE, value);
    else
        pdm_amic_write(b->amic, offset, value);
}

static uint16_t pdm_io_read16(void *ctx, uint32_t offset) {
    return (uint16_t)((pdm_io_read8(ctx, offset) << 8) | pdm_io_read8(ctx, offset + 1));
}

static uint32_t pdm_io_read32(void *ctx, uint32_t offset) {
    return ((uint32_t)pdm_io_read16(ctx, offset) << 16) | pdm_io_read16(ctx, offset + 2);
}

static void pdm_io_write16(void *ctx, uint32_t offset, uint16_t value) {
    pdm_io_write8(ctx, offset, (uint8_t)(value >> 8));
    pdm_io_write8(ctx, offset + 1, (uint8_t)value);
}

static void pdm_io_write32(void *ctx, uint32_t offset, uint32_t value) {
    pdm_io_write16(ctx, offset, (uint16_t)(value >> 16));
    pdm_io_write16(ctx, offset + 2, (uint16_t)value);
}

// ============================================================
// Memory layout
// ============================================================

// Map the 4 MB ROM image repeating across a window of direct read-only
// pages (offset = addr & $3FFFFF — the wrap HWInit's self-rebase, the
// $40800000 OS view, and the $FFF00100 reset fetch all rely on).
static void pdm_map_rom_window(config_t *cfg, uint32_t base, uint32_t window) {
    uint8_t *rom = ram_native_pointer(cfg->memory_map, cfg->ram_size);
    memory_claim_host(cfg->memory_map, base, window, rom, cfg->machine->rom_size, false, 1, "ROM");
}

// The board's own decode: the ROM windows, the I/O island and the machine-ID
// page; with no bridge (the 6100), BART's register page claimed empty.  The
// DRAM is the HMC's (hmc.c), slot space BART's (bart.c).
static void pdm_memory_layout(pdm_board_t *b, config_t *cfg) {
    // ROM: the whole $4xxxxxxx window plus the top-of-memory alias.
    pdm_map_rom_window(cfg, 0x40000000u, 0x10000000u);
    pdm_map_rom_window(cfg, 0xFF000000u, 0x01000000u);

    // The AMIC/HMC I/O island.
    b->io_interface.read_uint8 = pdm_io_read8;
    b->io_interface.read_uint16 = pdm_io_read16;
    b->io_interface.read_uint32 = pdm_io_read32;
    b->io_interface.write_uint8 = pdm_io_write8;
    b->io_interface.write_uint16 = pdm_io_write16;
    b->io_interface.write_uint32 = pdm_io_write32;
    b->io_interface.peek_uint8 = pdm_io_peek8; // wider peeks compose
    memory_map_add(cfg->memory_map, 0x50F00000u, 0x00050000u, "I/O", &b->io_interface, b);

    // Machine-ID page (hmc.md): byte reads deliver $A55A30xx; a 32-bit read
    // returns only the low half -- the ROM's long-probe must not find the
    // signature -- and the rest of the page reads 0.  Writes are ignored.
    cpuid_page_install(&b->cpuid, cfg->memory_map, 0xA55A0000u | b->desc->machine_id);
    b->cpuid.fill = 0x00; // nothing else in the page answers non-zero
    b->cpuid.long_low_half = true; // no $A55A signature on long reads

    // BART: with a bridge, its register file plus every window it claims --
    // slot space, super slot space and the PDS slot-$E window -- each of
    // them EMPTY, so an access no card answers takes the recoverable
    // transfer error the Slot Manager's probe expects (bart.c).
    //
    // Undecoded space outside those windows is not claimed by anything on
    // the board: AMIC's 40 us error there is documented as unrecoverable
    // ("forces restart"), so this model leaves such accesses reading $FF
    // rather than faulting — nothing in the ROM depends on that path, and a
    // fault would be the wrong KIND of failure.
    if (!b->bart)
        pdm_bart_claim_absent(&b->no_bridge, cfg->memory_map);
}

// ============================================================
// The board (machine_build.h)
// ============================================================
// machine.board: the decode of the CPU bus, with its chips as its children
// -- machine.board.memory_controller (the HMC), machine.board.amic (the AMIC
// with its cells) and BART (machine.board.nubus_bridge, holding the NuBus
// slots; none on the pm6100).

// The board's chips, in the order they are built.
static void pdm_board_children(const void *params, struct object_emit *e) {
    const machine_build_params_t *p = params;
    object_emit_child(e, "memory_controller", &pdm_hmc_class, NULL);
    object_emit_with(e, "amic", &pdm_amic_class, pdm_amic_class.build, sizeof(machine_build_params_t), p);
    if (p->profile->nubus_slots) { // BART decodes slot space and holds the slots
        object_emit_child(e, "nubus_bridge", &pdm_bart_class, NULL);
        nubus_emit_slots(e, "board.nubus_bridge", p->profile->nubus_slots, p->opts);
    }
}

// The board's typed pointers to its chips, and its own decode.
static void *pdm_board_construct(struct object *self, const void *params, config_t *cfg) {
    (void)params;
    pdm_board_t *b = calloc(1, sizeof *b);
    if (!b)
        return NULL;
    b->desc = pdm_board(cfg);
    b->hmc = machine_built_child(cfg, self, "memory_controller");
    b->amic = machine_built_child(cfg, self, "amic");
    b->bart = machine_built_child(cfg, self, "nubus_bridge");
    pdm_memory_layout(b, cfg);
    return b;
}

// The scan base is the HMC's configuration (bit 33): the scanout and the HMC
// see each other; the slots' /NMRQ lines run from BART's connectors to AMIC
// pins.
static void pdm_board_connect(struct object *self, config_t *cfg) {
    pdm_board_t *b = machine_built_state(cfg, self);
    b->hmc->video = b->amic->video;
    b->amic->video->hmc = b->hmc;
    if (b->bart)
        b->bart->amic = b->amic;
}

static void pdm_board_destroy(void *state, config_t *cfg) {
    (void)cfg;
    free(state);
}

static const object_build_ops_t pdm_board_build = {.children = pdm_board_children,
                                                   .construct = pdm_board_construct,
                                                   .connect = pdm_board_connect,
                                                   .destroy = pdm_board_destroy};
static const class_desc_t pdm_board_class = {
    .name = "pdm_board",
    .doc = "The PDM board: the I/O island dispatch, the ROM windows and the CPU-ID page",
};

// The board, from the family's hooks (machine_profile.h): the machine's
// `board` child.
static pdm_board_t *pdm_board_of(config_t *cfg) {
    return machine_built_child(cfg, machine_object(), "board");
}

// ============================================================
// The family
// ============================================================

// Core: memory map, the 601, the scheduler on the PPC seam.  CPI is 1.0 --
// the 601 is near-1-CPI on HWInit's measurement loop, and 1.0 makes the
// measured clock land exactly on the snap-table value.  The 601's RTC input:
// 7.8336 MHz on every PDM board.
static const ppc_core_opts_t pdm_core = {.cpi = 1, .tb_hz = 7833600u};

// The ESCC cell in Curio behind the AMIC island decode (single base
// $50F04000, +0 bCtl / +2 aCtl / +4 bData / +6 aData; PCLK 15.6672 MHz, RTxC
// 3.672 MHz synthesized by AMIC), the AppleTalk connection on its LocalTalk
// channel, and the AMIC pseudo-VIA1: a real 6522 core instance behind the
// island decode, its timers at 783.36 kHz on every model (checked at
// pdm-rom-ladder rung L17).  Both interrupts are AMIC ICR sources.
static const ppc_lowspeed_opts_t pdm_lowspeed = {
    .scc_irq = pdm_amic_scc_irq,
    .scc_rtxc_hz = 3672000,
    .via1_irq = pdm_amic_via1_irq,
};

// The machine's objects, in the order they are built (machine_build.h): the
// PowerPC core (its low-speed cells and Cuda end up under the AMIC), then
// the board with its chips.
static void pdm_children(const void *params, struct object_emit *e) {
    const machine_build_params_t *p = params;
    ppc_core_children(e, p, pdm_core.cpi, "board.amic");
    object_emit_with(e, "board", &pdm_board_class, &pdm_board_build, sizeof(machine_build_params_t), p);
}

// The core's straps, and its low-speed cells moved under the AMIC whose
// cells they are (Curio's ESCC, the pseudo-VIA1, Cuda and the RTC).  The
// family's state is its board.
static void *pdm_construct(struct object *self, const void *params, config_t *cfg) {
    (void)params;
    pdm_board_t *b = machine_built_child(cfg, self, "board");
    ppc_core_t core;
    ppc_core_construct(cfg, self, &pdm_core, &pdm_lowspeed, &core);
    struct object *amic = machine_built_node(cfg, machine_built_node(cfg, self, "board"), "amic");
    machine_node_move(via_object(core.via1), amic, NULL);
    machine_node_move(scc_object(core.scc), amic, NULL);
    machine_node_move(cuda_object(core.cuda), amic, NULL);
    machine_node_move(rtc_object(core.rtc), amic, NULL);
    cfg->debugger = debug_init();
    return b;
}

// The core's cells into the AMIC: its island rows for the VIA and the SCC,
// their interrupts as ICR sources, the Cuda on the pseudo-VIA1, and the
// serial side (AppleTalk, the printers).
static void pdm_connect(struct object *self, config_t *cfg) {
    pdm_amic_t *a = pdm_board_of(cfg)->amic;
    ppc_core_t core;
    ppc_core_cells(cfg, self, &core);
    pdm_amic_take_core(a, &core, cfg->machine->id);
    ppc_core_connect(cfg, &core, &pdm_lowspeed, a);
}

static const object_build_ops_t pdm_build = {
    .children = pdm_children, .construct = pdm_construct, .connect = pdm_connect};

// A power cycle's power-on-only half (machine_profile.h): Cuda stays
// powered, but the host side of its VIA1 handshake went down under it.
static void pdm_power_on(config_t *cfg) {
    cuda_host_power_cycle(pdm_board_of(cfg)->amic->core.cuda);
}

static void pdm_bus_reset(config_t *cfg) {
    pdm_board_t *b = pdm_board_of(cfg);
    pdm_amic_t *a = b->amic;
    // The chipset half only.  The 601 going back to its reset vector is the
    // CPU half and belongs to level 2 (system_machine_reset), not to the
    // board's /RESET net -- this used to call ppc_reset() from here, which is
    // why the Cuda path happened to work on PDM and TNT while leaving the AV
    // families' 68040 running.  (The 68k-RESET warm path re-enters HWInit
    // with MSR[IR] on and AMIC state SURVIVING — that path is guest-driven.)
    // The AMIC's reset clears its register file, its ICR sources with it;
    // its cells are their own objects, and its pointers to them survive.
    pdm_amic_reset(a);
    // BART's latches go back to power-on with it; the NuBus /RESET fan-out
    // to the cards themselves is the bus controller's (system_reset_devices).
    if (b->bart)
        pdm_bart_reset(b->bart);
    scc_reset(a->core.scc);
    // The floppy CONTROLLER: the drive and its media are reset by the shared
    // chain; the SWIM3 is this family's controller.
    swim3_reset(a->swim3);
    for (int i = 0; i < 2; i++)
        if (a->scsi96[i])
            scsi_53c96_reset(a->scsi96[i]);
    pdm_hmc_reset(b->hmc);
    pdm_video_update(a->video); // blanked power-on raster follows the reset regs
    system_reset_common_devices(cfg); // scsi, NuBus -- the same net
}

// The AMIC-internal 60.15 Hz tick: VIA1 CA1 pulse.
static void pdm_trigger_vbl(config_t *cfg) {
    via_pulse_c(pdm_board_of(cfg)->amic->core.via1, 0, 0); // VBL: CA1 low then high
    nubus_tick_vbl(cfg);
}

// A NuBus card's /NMRQ.  The umbrella edge is AMIC's own business (the
// pseudo-VIA2 "any slot" bit is recomputed from the slot levels on every
// read), so the bus controller's edge hint is not needed here.
static void pdm_nubus_slot_irq(config_t *cfg, int slot, bool active) {
    pdm_bart_slot_irq(pdm_board_of(cfg)->bart, slot, active);
}

// Primary display: the Ariel scanout over physical DRAM 0 (ariel.c).
static struct display *pdm_display(config_t *cfg) {
    return pdm_video_display(pdm_board_of(cfg)->amic->video);
}

// Floppy: the one internal SuperDrive behind SWIM3.  Drive 1 is the only
// bay the family has — there is no external port on any PDM — so the shared
// mac_fd_* (bounded by the profile's floppy_slots) refuse slot 1.

const machine_substrate_t pdm_substrate = {
    .build = &pdm_build,
    .bus_reset = pdm_bus_reset,
    .power_on = pdm_power_on,
    .seed = mac_seed_rtc_pram,
    .nubus_slot_irq = pdm_nubus_slot_irq,
    .trigger_vbl = pdm_trigger_vbl,
    MAC_SUBSTRATE_HOST_IO,
    MAC_SUBSTRATE_MEDIA_STD,
    .display = pdm_display,
};
