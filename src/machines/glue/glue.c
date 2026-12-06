// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// glue.c
// The GLUE family's init, peripherals, memory layout and substrate — see
// glue.h.

#include "glue.h"

#include "amu.h"

#include "config_seed.h"
#include "machine_build.h"

#include "mac_host_io.h" // mac_fd_*/mac_input_* substrate methods (shared by all Macs)
#include "machine_profile.h" // machine_substrate_t

#include "adb.h"
#include "asc.h"
#include "checkpoint.h"
#include "debug.h"
#include "floppy.h"
#include "image.h"
#include "log.h"
#include "machine_checkpoint.h"
#include "memory.h"
#include "mmu.h"
#include "nubus.h"
#include "rtc.h"
#include "scsi.h"
#include "slot_irq.h"
#include "sound_surface.h"
#include "via.h"

#include <stdlib.h>

LOG_USE_CATEGORY_NAME("system");

// The 5380's IRQ and DRQ: VIA2's CB2 and CA2, active low.
static void glue_scsi_irq(void *rx, bool level) {
    via_input_c(glue((config_t *)rx)->core.via2, 1, 1, !level);
}
static void glue_scsi_drq(void *rx, bool level) {
    via_input_c(glue((config_t *)rx)->core.via2, 0, 1, !level);
}

// The GLUE family's memory layout — RAM, ROM and the I/O dispatcher.
//
// The SE/30, IIcx and IIx are one motherboard design with one GLUE, so this
// was three copies of the same function differing only in the constant NAMES
// (SE30_ROM_START vs IICX_ROM_START, both $40000000) and in a short tail.
// The tail is what actually differs and stays per-board (memory_layout_tail):
// the SE/30 maps its built-in video's VRAM/VROM; the IIcx and IIx fill page
// entries for NuBus cards' host-backed regions.  Both then arm the overlay.
//
// The ROM window comes from the board descriptor, which already carried it
// for m68k_board_build_mmu — so the duplicated per-machine #defines are gone.
// I/O is the $10000000 window immediately above the ROM window on all three.
void glue_memory_layout(config_t *cfg, const m68k_board_desc_t *desc) {
    glue_state_t *st = glue_st(cfg);

    uint32_t ram_size = cfg->ram_size;
    uint32_t rom_size = cfg->machine->rom_size;
    uint8_t *ram_base = ram_native_pointer(cfg->memory_map, 0);
    uint8_t *rom_data = ram_native_pointer(cfg->memory_map, ram_size); // ROM follows RAM in the flat buffer

    // --- RAM, with the SIMM address-line wrap the ROM's test depends on ---
    //
    // SIMMs ignore address bits above their capacity, so the byte at
    // <ram_size> is the same cell as the byte at 0.  The ROM's
    // ram_address_test writes to the top-of-RAM address and checks whether the
    // pattern appears at a lower alias; without the mirror the write falls
    // into unmapped space and the test reports a spurious address-bus error.
    //
    // Its table has two kinds of row: "BMI" rows (alias = $FFFFFFFF) that
    // expect NO aliasing, and non-BMI rows that expect the wrap.  BMI rows are
    // 1, 4 and 16 MB; every other total (2, 5, 8, 32, 64 …) expects the wrap,
    // so those get one extra mirror.
    bool standard_bank = (ram_size == 1 * 1024 * 1024 || ram_size == 4 * 1024 * 1024 || ram_size == 16 * 1024 * 1024);
    memory_claim_host(cfg->memory_map, 0, standard_bank ? ram_size : 2 * ram_size, ram_base, ram_size, true, 1, "RAM");

    // --- ROM, mirrored across the board's window (read-only) ---
    if (rom_size > 0)
        memory_claim_host(cfg->memory_map, desc->rom_base, desc->rom_end - desc->rom_base, rom_data, rom_size, false, 1,
                          "ROM");

    // --- I/O dispatcher, the window directly above the ROM window ---
    board_io_fill_interface(&st->io_interface);
    memory_map_add(cfg->memory_map, desc->rom_end, GLUE_IO_SIZE, "I/O", &st->io_interface, &st->glue_io);
}

// === The board: machine.board ==================================================

// The board's block: the overlay, the /SLOTIRQ aggregate it drives onto
// VIA2 CA1 and the IIcx's soft-power latch.  The board holds them, so a
// restore re-derives none of them from a VIA.
#define GLUE_BOARD_CP_FIELDS(OP, cp, st)                                                                               \
    CP_FIELD(OP, cp, (st)->overlay.armed);                                                                             \
    CP_FIELD(OP, cp, (st)->slot_pa_mask);                                                                              \
    CP_FIELD(OP, cp, (st)->soft_power_armed)

// Save the board's block (glue_board_load reads the same fields).
static void glue_board_save(void *self, checkpoint_t *cp) {
    glue_state_t *st = self;
    GLUE_BOARD_CP_FIELDS(system_write_checkpoint_data, cp, st);
}

// Load the board's block over the board as built, applying the overlay to
// its own decode.
static void glue_board_load(void *self, checkpoint_t *cp) {
    glue_state_t *st = self;
    bool armed = true;
    CP_FIELD(system_read_checkpoint_data, cp, armed);
    CP_FIELD(system_read_checkpoint_data, cp, st->slot_pa_mask);
    CP_FIELD(system_read_checkpoint_data, cp, st->soft_power_armed);
    if (armed)
        m68k_board_overlay_arm(&st->overlay);
    else
        m68k_board_overlay_drop(&st->overlay);
}

static const object_life_t glue_board_life = {.save = glue_board_save, .load = glue_board_load};

// The AMU's block: the level of vFC3 it last saw (its 24-bit map follows it).
static void glue_amu_save(void *self, checkpoint_t *cp) {
    glue_amu_t *amu = self;
    CP_FIELD(system_write_checkpoint_data, cp, amu->line_high);
}

// Load the AMU's block over the AMU as built: the map follows the level.
static void glue_amu_load(void *self, checkpoint_t *cp) {
    glue_amu_t *amu = self;
    bool high = true;
    CP_FIELD(system_read_checkpoint_data, cp, high);
    amu_set_line(amu, high);
}

static const object_life_t glue_amu_life = {.save = glue_amu_save, .load = glue_amu_load};

// Built by the engine (machine_build.h): the AMU over the board's decode; the
// board arms it once its 32-bit map is complete (amu_arm).
static void *glue_amu_construct(struct object *self, const void *params, config_t *cfg) {
    (void)self;
    (void)params;
    glue_amu_t *amu = amu_new(cfg, ((const glue_board_t *)cfg->machine->board)->desc);
    if (!amu)
        LOG(0, "Error: out of memory allocating the AMU for %s", cfg->machine->name);
    return amu;
}
static void glue_amu_destroy(void *state, config_t *cfg) {
    (void)cfg;
    amu_delete(state);
}
static const object_build_ops_t glue_amu_build = {.construct = glue_amu_construct, .destroy = glue_amu_destroy};

static const class_desc_t glue_amu_class = {
    .build = &glue_amu_build,
    .name = "glue_amu",
    .doc = "The Macintosh II's Address Management Unit: the 24-bit map in the PMMU socket",
    .life = &glue_amu_life,
};

// The board's own children: the Macintosh II's AMU, where a 68020 board has
// no MC68851 in its PMMU socket.
static void glue_board_children(const void *params, struct object_emit *e) {
    const hw_profile_t *m = *(const hw_profile_t *const *)params;
    if (m->cpu_model == CPU_MODEL_68020 && m->mmu_kind != MMU_68851)
        object_emit_child(e, "amu", &glue_amu_class, NULL);
}

// The board's own state, with a typed pointer to its child.
static void *glue_board_construct(struct object *self, const void *params, config_t *cfg) {
    (void)params;
    glue_state_t *st = calloc(1, sizeof *st);
    if (!st) {
        LOG(0, "Error: out of memory allocating the machine state for %s", cfg->machine->name);
        return NULL;
    }
    st->cfg = cfg;
    st->board_object = self;
    st->amu = machine_built_child(cfg, self, "amu");
    return st;
}

static void glue_board_destroy(void *state, config_t *cfg) {
    (void)cfg;
    glue_state_t *st = state;
    if (st->mmu)
        mmu_delete(st->mmu); // also clears g_mmu if it matches
    free(st);
}

static const object_build_ops_t glue_board_build = {
    .children = glue_board_children, .construct = glue_board_construct, .destroy = glue_board_destroy};

static const class_desc_t glue_board_class = {
    .build = &glue_board_build,
    .params_size = sizeof(const hw_profile_t *),
    .name = "glue_board",
    .doc = "The GLUE: the address decoder, the ROM overlay, the /SLOTIRQ aggregate and the IIcx's soft power",
    .life = &glue_board_life,
};

// The machine's objects, in the order they are built (machine_build.h): the
// 68k core with both VIAs, the board, then the ADB transceiver, the SCSI bus
// with its 5380 and the floppy chip -- the II's IWM, the others' SWIM.
static void glue_children(const void *params, struct object_emit *e) {
    const machine_build_params_t *p = params;
    const glue_board_t *board = (const glue_board_t *)p->profile->board;
    m68k_board_core_children(e, p, board->desc, M68K_CORE_VIA2);
    object_emit_child(e, "board", &glue_board_class, &p->profile);
    object_emit_with(e, "adb_transceiver", &adb_transceiver_class, &machine_adb_build_ops, 0, NULL);
    // SE/30, IIcx and IIx: an NCR 5380 behind the glue's own decode.
    object_emit_with(e, "scsi", &scsi_class, &machine_scsi_build_ops, sizeof(machine_scsi_params_t),
                     &(machine_scsi_params_t){.ncr5380 = true});
    int drives = p->opts->n_floppies >= 0 ? p->opts->n_floppies : profile_floppy_count(p->profile);
    floppy_type_t chip = board->iwm ? FLOPPY_TYPE_IWM : FLOPPY_TYPE_SWIM;
    object_emit_child(e, "floppy", floppy_class_for(chip), &(floppy_params_t){.type = chip, .n_drives = drives});
    object_emit_with(e, "sound", sound_class_named("asc"), &machine_asc_build_ops, sizeof(asc_params_t),
                     &(asc_params_t){.mix = board->desc->asc_mix}); // the board's speaker fold
    // The GLUE decodes slot space: machine.nubus holds the slots and their cards
    object_emit_child(e, "nubus", &nubus_class, &(nubus_params_t){.slots = p->profile->nubus_slots, .opts = p->opts});
}

// The board's own work once its devices exist -- the canonical
// se30/iicx/iix construction spine, per-machine deltas from the board's data
// and hooks.  TT1 is uniform across the GLUE family ($F0..$FF supervisor
// identity); it is set right after the PMMU is built (no MMU walk happens
// during construction, so the exact moment is immaterial).
static void *glue_construct(struct object *self, const void *params, config_t *cfg) {
    (void)params;
    const glue_board_t *board = (const glue_board_t *)cfg->machine->board;
    glue_t *g = calloc(1, sizeof *g);
    if (!g)
        return NULL;
    cfg->machine_context = g;
    g->board = machine_built_child(cfg, self, "board");
    glue_state_t *st = g->board;
    if (!st)
        return NULL;
    m68k_board_core_construct(cfg, self, &g->core);
    g->adb = machine_built_child(cfg, self, "adb_transceiver");
    g->scsi = machine_built_child(cfg, self, "scsi");
    g->floppy = machine_built_child(cfg, self, "floppy");
    g->asc = machine_built_child(cfg, self, "sound");

    if (board->pre_devices)
        board->pre_devices(cfg);
    board->setup_id(cfg);
    glue_io_bind(&st->glue_io, cfg, board->desc, g->asc, g->floppy);

    st->mmu = m68k_board_build_mmu(cfg, board->desc->rom_base, board->desc->rom_end);
    if (!st->mmu)
        return NULL; // m68k_board_build_mmu reported the reason
    // TT1 is a 68030 PMMU register: the Macintosh II's MC68851 has none, and
    // an AMU (or an empty socket) has no translation unit at all.
    if (st->mmu->pmmu_model == MMU_PMMU_68030)
        st->mmu->tt1 = st->mmu->tt1_board = M68K_BOARD_TT1_NUBUS_SUPER;

    // Slot space: the cards' windows, once the PMMU that resolves them exists
    nubus_map_slots(cfg);
    if (board->post_nubus)
        board->post_nubus(cfg);

    glue_memory_layout(cfg, board->desc);
    if (board->memory_layout_tail)
        board->memory_layout_tail(cfg);
    amu_arm(st->amu); // the 32-bit map is complete: the AMU may now remap it
    board_io_validate(&st->glue_io, cfg->machine->id);
    cfg->debugger = debug_init();
    return g;
}

// The board's wiring: the 68k core's (the VIAs' ports and interrupts, the
// SCC's, the RTC on VIA1, AppleTalk and the ImageWriter), the ADB
// transceiver on VIA1, and -- VIA2 drives GLUE outputs too -- the PMMU bound
// and both VIAs re-driven once a restore has loaded them.
static void glue_connect(struct object *self, config_t *cfg) {
    (void)self;
    const glue_board_t *board = (const glue_board_t *)cfg->machine->board;
    glue_state_t *st = glue_st(cfg);
    checkpoint_t *cp = machine_build_checkpoint();
    m68k_board_core_connect(cfg, &glue(cfg)->core,
                            &(m68k_board_wiring_t){.via1_output = board->via1_output,
                                                   .via1_shift_out = board->via1_shift_out,
                                                   .via2_output = board->via2_output,
                                                   .via2_shift_out = board->via2_shift_out});
    glue_t *g = glue(cfg);
    // The 5380's /IRQ and /DRQ are VIA2's CB2 and CA2, active low
    line_connect(ncr5380_irq_line(g->scsi), glue_scsi_irq, cfg, NULL);
    line_connect(ncr5380_drq_line(g->scsi), glue_scsi_drq, cfg, NULL);
    asc_set_via(g->asc, g->core.via2);
    rtc_set_via(g->core.rtc, g->core.via1);
    adb_set_via(g->adb, g->core.via1);
    machine_part_pmmu(cfg, cp, st->mmu, g->core.via1, g->core.via2);
    // Initialise IRQ/IPL only for cold boot; on restore, devices re-assert
    machine_irq_cold_reset(cfg, cp);
}

// A VIA output the board does not observe.
void glue_via_output_ignored(void *context, uint8_t port, uint8_t output) {
    (void)context;
    (void)port;
    (void)output;
}

// A VIA shift-out the board does not observe.
void glue_via_shift_out_ignored(void *context, uint8_t byte) {
    (void)context;
    (void)byte;
}

// substrate.nubus_slot_irq (GLUE): each NuBus slot's /NMRQ line maps to a VIA2
// port-A bit (active-low; slot $9→PA0 .. $E→PA5); the umbrella OR-line edge
// (no slot asserted ↔ any slot asserted) pulses CA1.  Verbatim from the former
// nubus.c VIA2 fast-path — now reached uniformly through the substrate so
// nubus.c carries no VIA2 of its own.
// One source of the family's /SLOTIRQ aggregate changes state.
//
// The chipset keeps the OR, not the bus.  GLUE used to pulse CA1 only when
// the NuBus controller reported an `umbrella_edge` computed from its own
// slot bitmap; the MCU ignored that flag and re-drove CA1 from its own
// mask, and the MCU was right -- its aggregate includes DAFB on PA6 and SONIC
// on PA0, sources the NuBus controller knows nothing about.  The SE/30's
// built-in video is the same shape.  A bus that cannot see every contributor
// cannot compute the edge.  The OR itself is shared with the MCU (slot_irq.h).
void glue_slot_irq_source(config_t *cfg, int pa_bit, bool active) {
    glue_state_t *st = glue_st(cfg);
    if (!st)
        return;
    // VIA1's restore re-drives its port B before VIA2 is built (the SE/30
    // withdraws the slot-$E request on PB6).  There is no VIA2 to drive yet,
    // and the mask is derived from VIA2's restored pins once it exists.
    if (!glue(cfg)->core.via2)
        return;
    slot_irq_source(glue(cfg)->core.via2, &st->slot_pa_mask, pa_bit, active);
}

void glue_nubus_slot_irq(config_t *cfg, int slot, bool active) {
    int pa_bit = slot - 0x9;
    if (pa_bit < 0 || pa_bit > 5)
        return;
    glue_slot_irq_source(cfg, pa_bit, active);
}

// ============================================================
// The shared GLUE-family substrate
// ============================================================
//
// SE/30, IIcx and IIx all bind this one substrate.  Each machine's deltas live
// in its glue_board_t (reached via cfg->machine->board) + its profile;
// the per-machine init/reset/teardown/checkpoint clones are gone.

static inline const glue_board_t *glue_board(config_t *cfg) {
    return (const glue_board_t *)cfg->machine->board;
}

// The board's /RESET net: VIA1 goes back to power-on and pulls Overlay high,
// so the GLUE uses the ROM overlay map again (Guide p.256), plus the devices
// every board shares (m68k_board_bus_reset).
static void glue_bus_reset(config_t *cfg) {
    glue_state_t *st = glue_st(cfg);
    m68k_board_bus_reset(cfg, &st->overlay);
}

// What the engine does not destroy: the NuBus cards and the debugger go
// first, then the connections the 68k core made.  The board's destroy frees
// the PMMU, the ASC and the AMU with its state; the engine destroys the
// devices.
static void glue_teardown(config_t *cfg) {
    if (cfg->debugger) {
        debug_cleanup(cfg->debugger);
        cfg->debugger = NULL;
    }
}

// The family's part of the machine node goes before the devices it points at
static void glue_destroy(void *state, config_t *cfg) {
    if (cfg->machine_context == state)
        cfg->machine_context = NULL;
    free(state);
}

static const object_build_ops_t glue_build = {
    .children = glue_children, .construct = glue_construct, .connect = glue_connect, .destroy = glue_destroy};

// One 60.15 Hz VBL pulse on a VIA's CA1.  The lines idle high (via_init parks
// them there), so the active transition is the falling edge and the line is
// left back at rest.
void mac_vbl_pulse(struct via *via) {
    via_input_c(via, /*port A*/ 0, /*CA1*/ 0, false);
    via_input_c(via, 0, 0, true);
}

static void glue_trigger_vbl(config_t *cfg) {
    const glue_board_t *board = glue_board(cfg);
    if (board->trigger_vbl) {
        board->trigger_vbl(cfg); // SE/30: built-in slot-$E video VBL
        return;
    }
    // Default GLUE VBL (IIcx/IIx, NuBus video): the 60.15 Hz interrupt on
    // VIA1 CA1, then fan the VBL out to the NuBus cards.
    //
    // VIA1 ONLY.  This used to pulse VIA2's CA1 too, "as the GLUE chip does"
    // -- but VIA2 CA1 is /SLOTIRQ, the slot-interrupt aggregate, so every
    // frame forged a slot interrupt and desynchronised the umbrella level a
    // real card may be holding.  Guide to the Macintosh Family Hardware 2e,
    // p.211: the vSync slot interrupt "is distinct from the 60.15 Hz
    // interrupt (VBL) request, WHICH IS SENT BY VIA2 TO VIA1."  Two different
    // interrupts; only one of them lands on a CA1 pin here.
    mac_vbl_pulse(glue(cfg)->core.via1);
    nubus_tick_vbl(cfg);
    image_tick_all(cfg);
}

const machine_substrate_t glue_substrate = {
    .build = &glue_build,
    .bus_reset = glue_bus_reset,
    .teardown = glue_teardown,
    .seed = mac_seed_rtc_pram,
    .trigger_vbl = glue_trigger_vbl,
    .nubus_slot_irq = glue_nubus_slot_irq,
    MAC_SUBSTRATE_HOST_IO,
    MAC_SUBSTRATE_MEDIA_STD,
};
