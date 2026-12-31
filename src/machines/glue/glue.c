// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// glue.c
// The GLUE family's init, peripherals, memory layout and build — see
// glue.h.

#include "glue.h"

#include "amu.h"

#include "config_seed.h"
#include "machine_build.h"

#include "machine_profile.h"

#include "adb_transceiver.h"
#include "asc.h"
#include "card_slots.h"
#include "checkpoint.h"
#include "chip_classes.h"
#include "consistency.h"
#include "debug.h"
#include "floppy.h"
#include "image.h"
#include "log.h"
#include "machine_build.h"
#include "machine_irq.h"
#include "memory.h"
#include "mmu.h"
#include "nubus.h"
#include "rtc.h"
#include "scsi.h"
#include "slot_irq.h"
#include "sound_surface.h"
#include "via.h"

#include <stdlib.h>

LOG_CLASS(glue_board);

// The 5380's IRQ and DRQ: VIA2's CB2 and CA2, active low.  Context: VIA2.
static void glue_scsi_irq(void *rx, bool level) {
    via_input_c((via_t *)rx, 1, 1, !level);
}
static void glue_scsi_drq(void *rx, bool level) {
    via_input_c((via_t *)rx, 0, 1, !level);
}

// Split an installed RAM total into the GLUE's two SIMM banks: each holds 1,
// 4, 16 or 64 MB (four equal SIMMs), and bank A the larger.  A total that is
// no such pair is presented as one bank.
static void glue_split_ram_banks(uint32_t total, uint32_t *bank_a, uint32_t *bank_b) {
    static const uint32_t legal[] = {64u << 20, 16u << 20, 4u << 20, 1u << 20}; // descending
    for (size_t i = 0; i < sizeof legal / sizeof legal[0]; i++) {
        if (legal[i] > total)
            continue;
        uint32_t rem = total - legal[i];
        for (size_t j = i; j < sizeof legal / sizeof legal[0]; j++)
            if (rem == 0 || rem == legal[j]) {
                *bank_a = legal[i];
                *bank_b = rem;
                return;
            }
    }
    *bank_a = total;
    *bank_b = 0;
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
// for the MMU strap (m68k_board_strap_mmu) — so the duplicated per-machine
// #defines are gone.
// I/O is the $10000000 window immediately above the ROM window on all three.
void glue_memory_layout(glue_state_t *st, const m68k_board_desc_t *desc) {
    config_t *cfg = st->cfg;

    uint32_t ram_size = memory_ram_size(cfg->memory_map);
    uint32_t rom_size = cfg->machine->rom_size;
    uint8_t *ram_base = ram_native_pointer(cfg->memory_map, 0);
    uint8_t *rom_data = ram_native_pointer(cfg->memory_map, ram_size); // ROM follows RAM in the flat buffer

    // --- RAM: the two SIMM banks as the GLUE decodes them ---
    //
    // A bank is four SIMMs of one size, so a populated bank holds 1, 4, 16
    // or 64 MB, and the larger SIMMs go in bank A (Guide 2e, ch. 5).  The
    // RAM-size bits the ROM programs into VIA2 PA6-PA7 give bank A's size,
    // and "determine the physical address at which the GLUE IC stops
    // selecting bank A and starts selecting bank B" (ch. 4, Table 4-10): bank
    // A decodes [0, A) and bank B [A, 2A), each mirroring its own SIMMs
    // within its window.  The model fixes that window at bank A's installed
    // size, the value the ROM programs once it has sized the RAM; it does
    // not follow the bits while the ROM sizes.  With bank B populated the
    // two-bank pattern repeats once more above 2A -- the wrap the ROM's
    // address test expects of every two-bank total (2, 5, 8, 32, 128 MB);
    // with bank B empty nothing answers above bank A, as that test expects
    // of 1, 4 and 16 MB.  A 64 MB bank A does repeat above its top: the ROM's
    // table of totals ($3A00 in the IIx ROM) has 64 MB with the wrapping ones.
    uint32_t bank_a, bank_b;
    glue_split_ram_banks(ram_size, &bank_a, &bank_b);
    ram_window_t w[4];
    int n = 0;
    uint32_t reach = bank_b ? 4 * bank_a : bank_a == (64u << 20) ? 2 * bank_a : bank_a;
    for (uint32_t base = 0; base < reach; base += bank_b ? 2 * bank_a : bank_a) {
        w[n++] = (ram_window_t){base, bank_a, ram_base, bank_a};
        if (bank_b)
            w[n++] = (ram_window_t){base + bank_a, bank_a, ram_base + bank_a, bank_b};
    }
    ram_banks_claim(cfg->memory_map, &st->ram, 0, reach, "RAM");
    ram_banks_decode(&st->ram, w, n); // the strapped decode, once

    // --- ROM, mirrored across the board's window (read-only) ---
    if (rom_size > 0)
        memory_claim_host(cfg->memory_map, desc->rom_base, desc->rom_end - desc->rom_base, rom_data, rom_size, false, 1,
                          "ROM");

    // --- I/O dispatcher, the window directly above the ROM window ---
    board_io_fill_interface(&st->io_interface);
    memory_map_add(cfg->memory_map, desc->rom_end, GLUE_IO_SIZE, "I/O", &st->io_interface, &st->glue_io);
}

// VIA2 port B on the II, IIx and IIcx: PB2 is v2PowerOff.  "When the
// v2PowerOff bit is set to 0, the power supply is shut off in the Macintosh
// II-family computers" (Guide 2e, Table 4-15).  Two independent
// transitions: PB2 driven high arms the detector (the OS has taken the
// line), and PB2 low while armed is the power-off request.  One write can
// only do one of them -- the output is a level.  Firing disarms it: the
// request is the high-to-low edge, so a later callback with PB2 still low
// (another port-B bit, such as the timer's PB7, changing) must not stop a
// resumed machine again.  The SE/30 has no such pin.
void glue_via2_soft_power(glue_state_t *st, uint8_t level) {
    bool pb2 = (level & 0x04) != 0;
    if (pb2)
        st->soft_power_armed = true;
    if (st->soft_power_armed && !pb2) {
        st->soft_power_armed = false;
        m68k_board_power_off(st->cfg, 0);
    }
}

void glue_via2_pb_power(void *context, uint8_t level, uint8_t changed) {
    (void)changed;
    glue_via2_soft_power(context, level);
}

// === The board: machine.board ==================================================

// The board's block: the overlay, the /SLOTIRQ aggregate it drives onto
// VIA2 CA1 and the IIcx's soft-power latch.  The board holds them, so a
// restore re-derives none of them from a VIA.
#define GLUE_BOARD_CP_FIELDS(OP, cp, st)                                                                               \
    CP_FIELD(OP, cp, (st)->overlay.armed);                                                                             \
    CP_FIELD(OP, cp, (st)->slot.mask);                                                                                 \
    CP_FIELD(OP, cp, (st)->soft_power_armed)

// Save the board's block (glue_board_load reads the same fields).
static void glue_board_save(void *self, checkpoint_t *cp) {
    glue_state_t *st = self;
    GLUE_BOARD_CP_FIELDS(system_write_checkpoint_data, cp, st);
}

// Load the board's block over the board as built: the overlay's decode is
// marked stale.
static void glue_board_load(void *self, checkpoint_t *cp) {
    glue_state_t *st = self;
    bool armed = true;
    CP_FIELD(system_read_checkpoint_data, cp, armed);
    CP_FIELD(system_read_checkpoint_data, cp, st->slot.mask);
    CP_FIELD(system_read_checkpoint_data, cp, st->soft_power_armed);
    m68k_board_overlay_loaded(&st->overlay, armed);
    slot_irq_loaded(&st->slot);
}

// The board's share of its /RESET net: VIA1 goes back to power-on and pulls
// Overlay high, so the GLUE uses the ROM overlay map again (Guide p.256);
// VIA2's PB2 is an input again, so the soft-power detector waits for the OS
// to take the line before it can fire.  The other devices on the net are
// reset by their own classes.
static void glue_board_reset(void *self) {
    glue_state_t *st = self;
    st->soft_power_armed = false;
    m68k_board_overlay_arm(&st->overlay); // unconditionally: the pages may have changed
}

static const object_life_t glue_board_life = {
    .save = glue_board_save, .load = glue_board_load, .reset = glue_board_reset};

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

// /RESET turns VIA2's PB3 back into an input, and its pull-up puts vFC3 high:
// 32-bit mode, in which the ROM sizes the RAM.  The VIA's own reset does not
// report its released pins (via_reset).
static void glue_amu_reset(void *self) {
    amu_set_line(self, true);
}

static const object_life_t glue_amu_life = {.save = glue_amu_save, .load = glue_amu_load, .reset = glue_amu_reset};

// Built by the engine (machine_build.h): the AMU over the board's decode; the
// board arms it once its 32-bit map is complete (amu_arm).
static void *glue_amu_construct(struct object *self, const void *params, config_t *cfg) {
    (void)self;
    (void)params;
    glue_amu_t *amu = amu_new(cfg);
    if (!amu)
        LOG(0, "Error: out of memory allocating the AMU for %s", cfg->machine->name);
    return amu;
}
OBJECT_DESTROY_WITH(glue_amu_destroy, glue_amu_t, amu_delete)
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

// The board's own state, with a typed pointer to its child, and its own
// event types.
static void *glue_board_construct(struct object *self, const void *params, config_t *cfg) {
    const hw_profile_t *m = *(const hw_profile_t *const *)params;
    const glue_board_t *board = (const glue_board_t *)m->board;
    glue_state_t *st = calloc(1, sizeof *st);
    if (!st) {
        LOG(0, "Error: out of memory allocating the machine state for %s", cfg->machine->name);
        return NULL;
    }
    slot_irq_init(&st->slot);
    st->cfg = cfg;
    st->board_object = self;
    st->amu = machine_built_child(cfg, self, "amu");
    if (board->events)
        board->events(st);
    return st;
}

OBJECT_DESTROY_WITH(glue_board_destroy, void, free)

static const object_build_ops_t glue_board_build = {
    .children = glue_board_children, .construct = glue_board_construct, .destroy = glue_board_destroy};

// The built-in video's slot VBL release, on the boards that have one (saved)
static const event_decl_t glue_board_events[] = {
    {"vbl_slot_deassert", true },
    {NULL,                false}
};

static const class_desc_t glue_board_class = {
    .events = glue_board_events,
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
    m68k_board_core_children_vias(e, p, board->desc, M68K_CORE_VIA2 | M68K_CORE_SCC_PCLK_3672, &board->straps);
    object_emit_child(e, "board", &glue_board_class, &p->profile);
    object_emit_with(e, "adb_transceiver", &adb_transceiver_class, &machine_adb_build_ops, 0, NULL);
    // SE/30, IIcx and IIx: an NCR 5380 behind the glue's own decode.
    object_emit_with(e, "scsi", &scsi_class, &machine_scsi_build_ops, sizeof(machine_scsi_params_t),
                     &(machine_scsi_params_t){.ncr5380 = true});
    int drives = p->floppies;
    floppy_type_t chip = board->iwm ? FLOPPY_TYPE_IWM : FLOPPY_TYPE_SWIM;
    object_emit_child(e, "floppy", floppy_class_for(chip), &(floppy_params_t){.type = chip, .n_drives = drives});
    object_emit_with(e, "sound", sound_class_named("asc"), &machine_asc_build_ops, sizeof(asc_params_t),
                     &(asc_params_t){.mix = board->desc->asc_mix}); // the board's speaker fold
    // The GLUE decodes slot space: machine.nubus holds the slots and their cards
    object_emit_child(e, "nubus", &nubus_class, &(nubus_params_t){.slots = p->profile->nubus_slots, .opts = p->slots});
}

// The board's address decode once the machine's devices exist -- the
// canonical se30/iicx/iix construction spine, per-machine deltas from the
// board's data and hooks.  TT1 is uniform across the GLUE family ($F0..$FF
// supervisor identity); it is set right after the PMMU is built (no MMU walk
// happens during construction, so the exact moment is immaterial).  The
// first step of the root's connect: the family keeps no state of its own --
// the board holds the decode, and reaches its peers through the pointers the
// family's connect names.
static void glue_setup(struct object *self, config_t *cfg) {
    const glue_board_t *board = (const glue_board_t *)cfg->machine->board;
    glue_state_t *st = machine_built_child(cfg, self, "board");
    m68k_board_core_construct(cfg, self, &st->core);

    // The CPU's MMU, strapped by the board with its bus-timeout window.  No
    // TT register is preset: reset clears TT0/TT1.E and this ROM never loads
    // them, so the ROM's tables govern slot space.
    m68k_board_strap_mmu(cfg, cfg->machine->ram_max, board->desc->rom_base);

    // Slot space is machine.nubus's claim (nubus_decode_claim)
    glue_memory_layout(st, board->desc);
    board->memory_layout_tail(st, machine_built_child(cfg, self, "nubus"));
    amu_arm(st->amu); // the 32-bit map is complete: the AMU may now remap it
    cfg->debugger = debug_init();
}

// The receiver of the NuBus slots' /NMRQ lines (card_slots_connect_irq): each
// maps to a VIA2 port-A bit (active-low; slot $9→PA0 .. $E→PA5), and the OR
// of the sources drives CA1.
static void glue_nubus_slot_irq(void *board, int slot, bool active) {
    int pa_bit = slot - 0x9;
    if (pa_bit < 0 || pa_bit > 5)
        return;
    glue_slot_irq_source(board, pa_bit, active);
}

// The board's wiring: its peers and the chips its I/O island decodes, the
// 68k core's connections (the VIAs' ports and interrupts, the SCC's, the RTC
// on VIA1, AppleTalk and the ImageWriter) and the ADB transceiver on VIA1.
// Every receiver of the VIAs' ports latches what it acts on in its own
// block, so a restore re-drives nothing.
static void glue_vbl(void *rx, uint32_t word);

static void glue_connect(struct object *self, config_t *cfg) {
    glue_setup(self, cfg); // the family root keeps no state of its own
    const glue_board_t *board = (const glue_board_t *)cfg->machine->board;
    glue_state_t *st = machine_built_child(cfg, self, "board");
    st->adb = machine_built_child(cfg, self, "adb_transceiver");
    st->scsi = machine_built_child(cfg, self, "scsi");
    st->floppy = machine_built_child(cfg, self, "floppy");
    st->asc = machine_built_child(cfg, self, "sound");
    glue_io_bind(&st->glue_io, cfg, board->desc, &st->core, st->scsi, st->asc, st->floppy);
    board_io_validate(&st->glue_io, cfg->machine->id);
    if (board->connect_video)
        board->connect_video(st);
    m68k_board_core_connect(cfg, &st->core,
                            &(m68k_board_wiring_t){.board = st,
                                                   .via1_pa = board->via1_pa,
                                                   .via1_pb = board->via1_pb,
                                                   .via2_pa = board->via2_pa,
                                                   .via2_pb = board->via2_pb,
                                                   .via2_sr = m68k_board_sr_ignored});
    // The 5380's /IRQ and /DRQ are VIA2's CB2 and CA2, active low
    line_connect(ncr5380_irq_line(st->scsi), glue_scsi_irq, st->core.via2, NULL);
    line_connect(ncr5380_drq_line(st->scsi), glue_scsi_drq, st->core.via2, NULL);
    // The ASC's interrupt is VIA2's CB1, active low
    line_connect(asc_irq(st->asc), via_ctl_in_low, via_ctl(st->core.via2, 1, 0), NULL);
    machine_connect_rtc_via1(st->core.rtc, st->core.via1);
    machine_connect_adb_via1(st->adb, st->core.via1);
    slot_irq_connect(&st->slot, st->core.via2);
    st->slot_check = (slot_irq_check_t){.via2 = &st->core.via2, .mask = &st->slot.mask};
    consistency_add_check(cfg, slot_irq_consistent, &st->slot_check, "GLUE /SLOTIRQ mask vs VIA2 port A");
    card_slots_connect_irq(cfg, glue_nubus_slot_irq, st); // the slots' /NMRQ lines
    pulse_connect(scheduler_frame(cfg->scheduler), glue_vbl, st); // the frame tick
    // Initialise IRQ/IPL only for cold boot; on restore, devices re-assert
    machine_irq_cold_reset(cfg);
}

// One source of the family's /SLOTIRQ aggregate changes state.
//
// The chipset keeps the OR, not the bus: the MCU's aggregate includes DAFB
// on PA6 and SONIC on PA0, sources the NuBus controller knows nothing about,
// and the SE/30's built-in video is the same shape.  A bus that cannot see
// every contributor cannot compute the edge.  The OR itself is shared with
// the MCU (slot_irq.h).
void glue_slot_irq_source(glue_state_t *st, int pa_bit, bool active) {
    slot_irq_source(&st->slot, pa_bit, active);
}

static inline const glue_board_t *glue_board(config_t *cfg) {
    return (const glue_board_t *)cfg->machine->board;
}

// The family: SE/30, IIcx and IIx all build with it.  Each machine's deltas
// live in its glue_board_t (reached via cfg->machine->board) + its profile.
const object_build_ops_t glue_family = {.children = glue_children, .connect = glue_connect};

// One 60.15 Hz VBL pulse on a VIA's CA1.  The lines idle high (via_init parks
// them there), so the active transition is the falling edge and the line is
// left back at rest.
void mac_vbl_pulse(struct via *via) {
    via_input_c(via, /*port A*/ 0, /*CA1*/ 0, false);
    via_input_c(via, 0, 0, true);
}

// The frame tick (scheduler_frame), connected to the board.
static void glue_vbl(void *rx, uint32_t word) {
    (void)word;
    glue_state_t *st = rx;
    const glue_board_t *board = glue_board(st->cfg);
    if (board->trigger_vbl) {
        board->trigger_vbl(st); // SE/30: built-in slot-$E video VBL
        return;
    }
    // Default GLUE VBL (IIcx/IIx, NuBus video): the 60.15 Hz interrupt on
    // VIA1 CA1.  The cards' own VBLs run at their monitors' rates, each on
    // its own frame event (nubus.c).
    //
    // VIA1 ONLY.  VIA2 CA1 is /SLOTIRQ, the slot-interrupt aggregate, so
    // pulsing it too would forge a slot interrupt every frame and
    // desynchronise the umbrella level a real card may be holding.  Guide to
    // the Macintosh Family Hardware 2e,
    // p.211: the vSync slot interrupt "is distinct from the 60.15 Hz
    // interrupt (VBL) request, WHICH IS SENT BY VIA2 TO VIA1."  Two different
    // interrupts; only one of them lands on a CA1 pin here.
    mac_vbl_pulse(st->core.via1);
}
