// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// mdu.h
// The one MDU+RBV-family substrate:
// the IIci and IIsi both bind `mdu_substrate`.  Their per-machine deltas live
// in a mdu_board_t (named via hw_profile_t.board) — the board's data
// descriptor, its VIA1 callbacks and straps, the built-in video's slot, and
// one memory_layout hook (the MMU's strap, the RAM banks, the ROM, the I/O
// island, the overlay).  The shared substrate supplies the common spine (the
// 68k core and the devices the RBV boards share, then memory_layout, then the
// connections) and the reset/checkpoint/VBL lifecycle.

#ifndef GS_MACHINES_MDU_MDU_H
#define GS_MACHINES_MDU_MDU_H

#include "checkpoint.h"
#include "machine_profile.h" // machine_substrate_t
#include "rbv_board.h"
#include "system_internal.h"

struct m68k_board_desc;
struct mdu_state;
struct nubus_decode;

// An MDU machine = its board descriptor (data) + VIA1 callbacks + a single
// address-decode hook.  (Unlike GLUE there is no VIA2; the RBV replaces it.
// The companion -- Egret on the IIsi -- is in the board's spec, and the
// 2-bank RAM is the machine-specific body of memory_layout.)
typedef struct mdu_board {
    const struct m68k_board_desc *desc; // rom window, io map, slots, bus-error

    // VIA1's port A receiver; port B and the shift register are the ADB
    // transceiver's and the RTC's (the IIci) or Egret's (the IIsi).  Their
    // context is the board.
    void (*via1_pa)(void *context, uint8_t level, uint8_t changed);
    void (*via1_pb)(void *context, uint8_t level, uint8_t changed);

    // The machine-ID straps on VIA1 (its parameters)
    uint8_t via1_strap_low;

    // The NuBus slot the built-in video's pseudo-card is seated in
    uint8_t video_slot;

    // The devices the board shares with the V8 boards (rbv_board.h): its
    // companion, and the RBV's variant.
    rbv_board_spec_t spec;
    rbv_variant_t rbv_variant;

    // The board's address decode once the engine built its devices: the
    // MMU's strap, the RAM banks, the ROM, the I/O island and the Mode-24
    // slot windows `slots` (machine.nubus) decodes, and the overlay.
    void (*memory_layout)(struct mdu_state *st, struct nubus_decode *slots);
} mdu_board_t;

// The one MDU+RBV-family substrate (IIci + IIsi).
extern const machine_substrate_t mdu_substrate;
// The RBV built-in video as a display device (IIci and IIsi).
extern const builtin_video_desc_t mdu_builtin_video_iici;
extern const builtin_video_desc_t mdu_builtin_video_iisi;

#endif // GS_MACHINES_MDU_MDU_H
