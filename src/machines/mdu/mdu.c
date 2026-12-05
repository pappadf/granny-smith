// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// mdu.c
// The one MDU+RBV-family substrate — see mdu.h.  IIci and IIsi share this; the
// reset/teardown/checkpoint/VBL lifecycle is the former per-machine clones,
// unified (the only IIci/IIsi delta is the IIsi's Egret, handled by an
// `if (st->egret)` — IIci leaves egret NULL in the unified mdu_state_t).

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
#include "checkpoint.h"
#include "cpu.h"
#include "debug.h"
#include "floppy.h"
#include "image.h"
#include "machine_build.h"
#include "machine_checkpoint.h"
#include "machine_teardown.h"
#include "memory.h"
#include "mmu.h"
#include "mmu_checkpoint.h"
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

// Load the board's block over the board as built, applying the overlay.
static void mdu_board_load(void *self, checkpoint_t *cp) {
    mdu_state_t *st = self;
    bool armed = true;
    CP_FIELD(system_read_checkpoint_data, cp, armed);
    if (armed)
        m68k_board_overlay_arm(&st->overlay);
    else
        m68k_board_overlay_drop(&st->overlay);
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
    return st;
}

static void mdu_board_destroy(void *state, config_t *cfg) {
    (void)cfg;
    mdu_state_t *st = state;
    if (st->mmu)
        mmu_delete(st->mmu);
    free(st);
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
    m68k_board_core_children(e, p, board->desc, 0);
    object_emit_child(e, "board", &mdu_board_class, NULL);
    int drives = p->opts->n_floppies >= 0 ? p->opts->n_floppies : profile_floppy_count(p->profile);
    rbv_board_children(e, &board->spec, board->rbv_variant, p->opts->builtin_sense, drives);
}

// The board's own work once the core exists: the machine-specific devices
// (straps, ADB/Egret, SCSI, ASC, SWIM, RBV, MMU, NuBus video, the I/O
// binding, the memory layout).  The RTC is the machine's to wire: the IIci
// bit-bangs it on VIA1, the IIsi drives it through Egret.
static void *mdu_construct(struct object *self, const void *params, config_t *cfg) {
    (void)params;
    const mdu_board_t *board = mdu_board(cfg);
    mdu_t *m = calloc(1, sizeof *m);
    if (!m)
        return NULL;
    cfg->machine_context = m;
    m->board = machine_built_child(cfg, self, "board");
    mdu_state_t *st = m->board;
    if (!st)
        return NULL;
    m68k_board_core_construct(cfg, self, &m->core);
    rbv_board_construct(cfg, self, &m->devs);
    // Exact-rational phi2: the integer divisor rounds, and on this substrate
    // that rounding is not negligible -- the IIsi lands 1.80% slow, the IIci
    // 0.27%.  via_set_exact_clock installs ticks = cycles x 783360/cpu_hz
    // reduced, which is what the PowerPC families already do.
    via_set_exact_clock(m->core.via1, cfg->machine->freq);
    mdu_wire_rbv(cfg);
    if (board->build_devices(cfg, machine_build_checkpoint()) != 0)
        return NULL;
    board_io_validate(&st->mdu_io, cfg->machine->id);
    cfg->debugger = debug_init();
    return m;
}

// The 68k core's wiring with the board's VIA1 handlers, the devices the RBV
// boards share (the RTC is the machine's to wire: the IIci bit-bangs it on
// VIA1, the IIsi drives it through Egret), then the cold-boot IRQ/IPL state
// (a restore's devices re-assert their own).
static void mdu_connect(struct object *self, config_t *cfg) {
    (void)self;
    const mdu_board_t *board = mdu_board(cfg);
    mdu_t *m = mdu(cfg);
    m68k_board_core_connect(
        cfg, &(m68k_board_wiring_t){.via1_output = board->via1_output, .via1_shift_out = board->via1_shift_out});
    rbv_board_connect(cfg, &m->devs, m->core.via1, m->core.rtc);
    machine_irq_cold_reset(cfg, machine_build_checkpoint());
}

// The family's part of the machine node goes before the devices it points at
static void mdu_destroy(void *state, config_t *cfg) {
    if (cfg->machine_context == state)
        cfg->machine_context = NULL;
    free(state);
}

static const object_build_ops_t mdu_build = {
    .children = mdu_children, .construct = mdu_construct, .connect = mdu_connect, .destroy = mdu_destroy};

// The MDU board's /RESET net: the overlay and the common devices (the
// shared GLUE-family half), plus the RBV, which stands where VIA2 does.
static void mdu_bus_reset(config_t *cfg) {
    mdu_state_t *st = mdu_st(cfg);
    m68k_board_bus_reset(cfg, &st->overlay);
    rbv_reset(mdu(cfg)->devs.rbv);
}

// A power cycle's power-on-only half (machine_profile.h): the ASC's Power On
// Clear.
static void mdu_power_on(config_t *cfg) {
    asc_power_on(mdu(cfg)->devs.asc);
}

// What the engine does not destroy: the connections the core made on the
// SCC.  The board's destroy frees the PMMU; the engine destroys the devices.
static void mdu_teardown(config_t *cfg) {
    m68k_board_core_teardown(cfg);
    machine_teardown_config_devices(cfg); // the debugger
}

// substrate.nubus_slot_irq — the RBV aggregates NuBus slot interrupts itself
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
static void mdu_nubus_slot_irq(config_t *cfg, int slot, bool active) {
    mdu_state_t *st = mdu_st(cfg);
    if (!st || !mdu(cfg)->devs.rbv || slot < 0x9 || slot > 0xE)
        return;
    int logical = slot - 0x8;
    if (active)
        rbv_assert_slot_irq(mdu(cfg)->devs.rbv, logical);
    else
        rbv_clear_slot_irq(mdu(cfg)->devs.rbv, logical);
}

// ============================================================
// RBV / SCSI / sound wiring (IIci and IIsi)
// ============================================================

// RBV video on/off (RvMonP bit 6) -> blank or unblank the raster.
static void mdu_rbv_blank(void *context, bool video_off) {
    builtin_rbv_video_set_blank(mdu_st((config_t *)context)->video_card, video_off);
}

// RBV depth change (RvMonP bits 0-2) -> reshape the built-in video display.
static void mdu_rbv_mode(void *context, int depth_code) {
    builtin_rbv_video_set_depth(mdu_st((config_t *)context)->video_card, depth_code);
}

void mdu_wire_rbv(config_t *cfg) {
    rbv_t *rbv = mdu(cfg)->devs.rbv;
    rbv_set_power_off_callback(rbv, rbv_board_power_off, cfg);
    rbv_set_mode_callback(rbv, mdu_rbv_mode, cfg);
    rbv_set_blank_callback(rbv, mdu_rbv_blank, cfg);
}

// MDU VBL: single VIA1 CA1 pulse (no VIA2), then fan out to NuBus.
static void mdu_trigger_vbl(config_t *cfg) {
    via_pulse_c(mdu(cfg)->core.via1, 0, 0); // VBL: CA1 low then high
    nubus_tick_vbl(cfg->nubus);
    image_tick_all(cfg);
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
    .teardown = mdu_teardown,
    .seed = mac_seed_rtc_pram,
    .trigger_vbl = mdu_trigger_vbl,
    .nubus_slot_irq = mdu_nubus_slot_irq, // straight to the RBV's slot-interrupt register
    MAC_SUBSTRATE_HOST_IO,
    MAC_SUBSTRATE_MEDIA_STD,
};
