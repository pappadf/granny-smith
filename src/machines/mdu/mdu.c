// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// mdu.c
// The one MDU+RBV-family substrate — see mdu.h.  IIci and IIsi share this; the
// reset/checkpoint/VBL lifecycle is the former per-machine clones, unified
// (the IIsi's Egret is the board's spec, rbv_board.h; the IIci has none).

#include "mdu.h"
#include "appletalk.h"
#include "log.h"

#include "config_seed.h"
#include "m68k_board.h" // shared core/finish/reset/irq/build_mmu + board desc
#include "mac_host_io.h" // mac_fd_*/mac_input_*
#include "mdu_io.h" // mdu_state_t + mdu_io_bind

#include "adb.h"
#include "asc.h"
#include "builtin_rbv_video.h"
#include "card_slots.h"
#include "checkpoint.h"
#include "cpu.h"
#include "debug.h"
#include "floppy.h"
#include "image.h"
#include "machine_build.h"
#include "machine_checkpoint.h"
#include "memory.h"
#include "mmu.h"
#include "nubus.h"
#include "rbv.h"
#include "rbv_board.h"
#include "rtc.h"
#include "scc.h"
#include "scsi.h"
#include "via.h"

#include <assert.h>
#include <stdlib.h>

// The machine-level category every family substrate logs under (915a7ea).
LOG_USE_CATEGORY_NAME("board");

static inline const mdu_board_t *mdu_board(config_t *cfg) {
    return (const mdu_board_t *)cfg->machine->board;
}

// The board's block: whether the ROM overlay is armed (the board holds it;
// a restore re-derives nothing from VIA1).
static void mdu_board_save(void *self, checkpoint_t *cp) {
    mdu_state_t *st = self;
    CP_FIELD(system_write_checkpoint_data, cp, st->overlay.armed);
}

// Load the board's block over the board as built: the overlay's decode is
// marked stale.
static void mdu_board_load(void *self, checkpoint_t *cp) {
    mdu_state_t *st = self;
    bool armed = true;
    CP_FIELD(system_read_checkpoint_data, cp, armed);
    m68k_board_overlay_loaded(&st->overlay, armed);
}

static const object_life_t mdu_board_life = {.save = mdu_board_save, .load = mdu_board_load};

// The board's own state (its RBV is its child, which the RBV boards' shared
// code places there, rbv_board.h).
static void *mdu_board_construct(struct object *self, const void *params, config_t *cfg) {
    (void)params;
    mdu_state_t *st = calloc(1, sizeof *st);
    if (!st) {
        LOG(0, "Error: out of memory allocating the machine state for %s", cfg->machine->name);
        return NULL;
    }
    st->board_object = self;
    st->cfg = cfg;
    return st;
}

mdu_state_t *mdu_board_of(config_t *cfg) {
    return machine_built_child(cfg, machine_object(), "board");
}

static void mdu_board_destroy(void *state, config_t *cfg) {
    (void)cfg;
    free(state);
}

static const object_build_ops_t mdu_board_build = {.construct = mdu_board_construct, .destroy = mdu_board_destroy};

static const class_desc_t mdu_board_class = {
    .build = &mdu_board_build,
    .name = "mdu_board",
    .doc = "The MDU: the address decoder, the RAM banks and the ROM overlay of the IIci and IIsi",
    .life = &mdu_board_life,
};

// The machine's objects, in the order they are built (machine_build.h): the
// 68k core with VIA1 alone -- the RBV stands where VIA2 would -- the board,
// and the devices the RBV boards share, the RBV under the board, the built-in
// port's monitor strapped on its sense lines (7, nothing connected, turns
// built-in video off).
static void mdu_children(const void *params, struct object_emit *e) {
    const machine_build_params_t *p = params;
    const mdu_board_t *board = (const mdu_board_t *)p->profile->board;
    // VIA1's timers run from the CPU clock exactly: the integer divisor
    // rounds, and on this substrate that rounding is not negligible -- the
    // IIsi lands 1.80% slow, the IIci 0.27% (via_set_exact_clock)
    m68k_board_core_children_vias(e, p, board->desc, 0,
                                  &(m68k_core_vias_t){
                                      .via1_strap_low = {board->via1_strap_low, 0},
                                        .exact_clock = true
    });
    object_emit_child(e, "board", &mdu_board_class, NULL);
    int drives = p->opts->n_floppies >= 0 ? p->opts->n_floppies : profile_floppy_count(p->profile);
    rbv_board_children(e, &board->spec, board->rbv_variant, p->opts->builtin_sense, drives);
    // The MDU decodes slot space: machine.nubus holds the slots and their cards
    object_emit_child(e, "nubus", &nubus_class, &(nubus_params_t){.slots = p->profile->nubus_slots, .opts = p->opts});
}

// The board's address decode once the machine's devices exist: the board's
// typed pointers to the core and the RBV boards' shared devices (the RBV
// moved under the board), and the machine-specific layout (the MMU's strap,
// the RAM banks, the ROM, the I/O island, the Mode-24 slot windows, the
// overlay), the first step of the root's connect: the family keeps no state
// of its own (the board's is the board object's).  The RTC is the machine's to wire: the IIci bit-bangs it
// on VIA1, the IIsi drives it through Egret.
static void mdu_setup(struct object *self, config_t *cfg) {
    const mdu_board_t *board = mdu_board(cfg);
    mdu_state_t *st = machine_built_child(cfg, self, "board");
    m68k_board_core_construct(cfg, self, &st->core);
    rbv_board_construct(cfg, self, &st->devs);
    board->memory_layout(st, machine_built_child(cfg, self, "nubus"));
    cfg->debugger = debug_init();
}

static void mdu_rbv_blank(void *context, bool video_off);
static void mdu_rbv_mode(void *context, uint32_t depth_code);

static void mdu_nubus_slot_irq(void *board, int slot, bool active);

// The 68k core's wiring with the board's VIA1 handlers, the devices the RBV
// boards share (the RTC is the machine's to wire: the IIci bit-bangs it on
// VIA1, the IIsi drives it through Egret), then the cold-boot IRQ/IPL state
// (a restore's devices re-assert their own).
static void mdu_connect(struct object *self, config_t *cfg) {
    mdu_setup(self, cfg); // the family root keeps no state of its own
    const mdu_board_t *board = mdu_board(cfg);
    mdu_state_t *st = machine_built_child(cfg, self, "board");
    // The built-in video is its pseudo-slot's card, the RBV its depth source;
    // the I/O island decodes the chips and the card's DAC
    st->video_card = nubus_slot_card(cfg, board->video_slot);
    assert(st->video_card != NULL);
    builtin_rbv_video_set_rbv(st->video_card, st->devs.rbv);
    mdu_io_bind(&st->mdu_io, cfg, board->desc, &st->core, &st->devs, st->video_card);
    board_io_validate(&st->mdu_io, cfg->machine->id);
    m68k_board_core_connect(cfg, &st->core,
                            &(m68k_board_wiring_t){.board = st, .via1_pa = board->via1_pa, .via1_pb = board->via1_pb});
    rbv_board_connect(cfg, &st->devs, st->core.via1, st->core.rtc);
    // The RBV's soft power-off, and its depth and blank outputs to the
    // built-in video card
    rbv_t *rbv = st->devs.rbv;
    pulse_connect(rbv_power_off(rbv), rbv_board_power_off, cfg);
    pulse_connect(rbv_mode(rbv), mdu_rbv_mode, st);
    line_connect(rbv_blank(rbv), mdu_rbv_blank, st, NULL);
    card_slots_connect_irq(cfg, mdu_nubus_slot_irq, st); // straight to the RBV's slot-interrupt register
    machine_irq_cold_reset(cfg);
}

static const object_build_ops_t mdu_build = {.children = mdu_children, .connect = mdu_connect};

// The MDU board's /RESET net: the overlay and the common devices (the
// shared GLUE-family half), plus the RBV, which stands where VIA2 does.
static void mdu_bus_reset(config_t *cfg) {
    mdu_state_t *st = mdu_board_of(cfg);
    m68k_board_bus_reset(cfg, &st->overlay);
    rbv_reset(st->devs.rbv);
}

// A power cycle's power-on-only half (machine_profile.h): the ASC's Power On
// Clear.
static void mdu_power_on(config_t *cfg) {
    asc_power_on(mdu_board_of(cfg)->devs.asc);
}

// The NuBus slots' /NMRQ lines (card_slots_connect_irq) — the RBV aggregates NuBus slot interrupts itself
// (RvSInt & RvSEnb -> RvAnySlot -> the chip's combined interrupt -> IPL 2), so a
// slot source has to go to the chip, not to a generic IPL setter.
//
// Worth keeping as history, because it is why the generic path no longer
// exists.  nubus.c once dispatched families like this one through a shared
// shim that passed `1 << (slot - 9)` as the machine's IRQ SOURCE mask -- but
// on this family every one of those bits is already spoken for:
// M68K_BOARD_IRQ_VIA1/VIA2/SCC/NMI are 1<<0 .. 1<<3.  So a card in slot $C asserted
// the NMI source and the machine took a level-7 autovector every few
// instructions forever -- which is what "a 24AC beside the live built-in RBV
// hangs the boot at Welcome" actually was.  Slot numbering only
// coincidentally matches a machine's interrupt-source numbering; every family
// now converts it itself.
//
// RvSInt numbering is logical: 0 is the built-in video (RvIRQ0, bit 6) and
// 1..6 are RvIRQ1..6, so NuBus $9..$E map to 1..6.
static void mdu_nubus_slot_irq(void *board, int slot, bool active) {
    if (slot < 0x9 || slot > 0xE)
        return;
    rbv_t *rbv = ((mdu_state_t *)board)->devs.rbv;
    int logical = slot - 0x8;
    if (active)
        rbv_assert_slot_irq(rbv, logical);
    else
        rbv_clear_slot_irq(rbv, logical);
}

// ============================================================
// RBV / SCSI / sound wiring (IIci and IIsi)
// ============================================================

// RBV video on/off (RvMonP bit 6) -> blank or unblank the raster.  Context:
// the board.
static void mdu_rbv_blank(void *context, bool video_off) {
    builtin_rbv_video_set_blank(((mdu_state_t *)context)->video_card, video_off);
}

// RBV depth change (RvMonP bits 0-2) -> reshape the built-in video display.
static void mdu_rbv_mode(void *context, uint32_t depth_code) {
    builtin_rbv_video_set_depth(((mdu_state_t *)context)->video_card, (int)depth_code);
}

// MDU VBL: single VIA1 CA1 pulse (no VIA2), then fan out to NuBus.
static void mdu_trigger_vbl(config_t *cfg) {
    via_pulse_c(mdu_board_of(cfg)->core.via1, 0, 0); // VBL: CA1 low then high
    nubus_tick_vbl(cfg);
}

// The RBV's built-in video as a display device: the BUILTIN pseudo-slot's
// card supplies its monitors.  Its startup modes are its pseudo-slot's PRAM
// record, as each ROM writes it -- BoardID ($001F IIci, $0028 IIsi),
// savedMode, the monitor's sResource ($86 for the 13" RGB, $81 for the 15"
// Portrait) -- and honours a seeded one at 1, 2, 4 and 8 bpp on the 13" RGB
// and 1, 2 and 4 on the Portrait, which has no 8 bpp mode (measured).  With
// no Portrait row the New Machine dialog offered no mode for it (S1018-15).
#define RBV_STARTUP(board)                                                                                             \
    {                                                                                                                  \
        {.monitor = "13in_rgb",                                                                                        \
         .width = 640,                                                                                                 \
         .height = 480,                                                                                                \
         .record = {0x00, (board), 0x80, 0x86, 0, 0, 0, 0},                                                            \
         .modes = {{1, 0x80}, {2, 0x81}, {4, 0x82}, {8, 0x83}}},                                                       \
        {.monitor = "15in_portrait",                                                                                   \
         .width = 640,                                                                                                 \
         .height = 870,                                                                                                \
         .record = {0x00, (board), 0x80, 0x81, 0, 0, 0, 0},                                                            \
         .modes = {{1, 0x80}, {2, 0x81}, {4, 0x82}}},                                                                  \
        {0},                                                                                                           \
    }
static const builtin_startup_t iici_startup[] = RBV_STARTUP(0x1F);
static const builtin_startup_t iisi_startup[] = RBV_STARTUP(0x28);

const builtin_video_desc_t mdu_builtin_video_iici = {
    .detail = "RBV",
    .slot_monitors = true,
    .startup_slot = 0xB,
    .startup = iici_startup,
};

const builtin_video_desc_t mdu_builtin_video_iisi = {
    .detail = "RBV",
    .slot_monitors = true,
    .startup_slot = 0xE,
    .startup = iisi_startup,
};

const machine_substrate_t mdu_substrate = {
    .build = &mdu_build,
    .bus_reset = mdu_bus_reset,
    .power_on = mdu_power_on,
    .seed = mac_seed_rtc_pram,
    .trigger_vbl = mdu_trigger_vbl,
    MAC_SUBSTRATE_HOST_IO,
};
