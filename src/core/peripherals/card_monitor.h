// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// card_monitor.h
// One monitor row of a display card kind, shared by NuBus and PCI cards
// (card_registry.h checks and looks up a slot's monitor in a kind's rows).

#ifndef CARD_MONITOR_H
#define CARD_MONITOR_H

#include <stdbool.h>
#include <stdint.h>

// One monitor a card advertises (resolution + supported depths).  Used
// by the card-kind registry so the dialog can populate a monitor / depth
// dropdown without knowing about the card driver.  Sentinel-terminated
// arrays end at the entry whose `id` is NULL.
//
// `sense_code` is the value the card's sense lines report when this
// monitor is plugged in: the bus gives a seat the row of the monitor the
// document plugs into the card (slot_opts_t.monitor) and its code, and the
// card models that monitor.  `srsrc_sister` is the top-level "Ax" sister
// sResource ID that the card's driver picks up from its slot PRAM record for
// this monitor, which the seeding step writes from a chosen video mode
// (nubus_card_kind_t.startup_record).
//
// The same rows serve a PCI display card (pci_card_kind_t.monitors) and the
// built-in video of a PCI machine: one row per monitor the card drives, its
// id the monitor_catalog id, carrying what the card's sense hardware needs
// (`ext_sense`, `ddc`).  slot_opts_t.monitor names a row (or "none"), and
// card_monitor_check (card_registry.h) is the one check of it for both buses.
// (The struct tag keeps its NuBus name: card sources declare their tables
// as `struct nubus_monitor`.)
typedef struct nubus_monitor {
    const char *id; // "13in_rgb" -- the card's own token, what a mode id names
    const char *monitor; // the shared catalogue id (monitor_catalog.h)
    uint32_t width; // pixels
    uint32_t height; // pixels
    const int *depths; // 0-terminated array of supported bpp values
    // 0..7 — the 3-bit code the card's monitor-sense lines read for this
    // monitor (Apple's standard sense codes).  7 (all lines high) is the
    // "nothing attached / extended sense" code, so no real monitor row uses
    // it; uint8_t because only the low three bits exist.
    uint8_t sense_code;
    uint8_t srsrc_sister; // top-level Ax sister sResource ID (savedSRsrcID)
    // Apple's 6-bit extended sense code, for a card that walks the extended
    // probe (drive one line, read the other two): (pin1,pin0) << 4 |
    // (pin2,pin0) << 2 | (pin2,pin1).  0 means the monitor has no tie
    // resistors and answers with its strap alone (card_monitor_ext_sense
    // derives it -- for sense code 0 that is $00 too).
    uint8_t ext_sense;
    // The monitor answers DDC with an EDID, which a VGA-cable card publishes.
    bool ddc;
    // The raster's vertical refresh in millihertz and its total lines, where
    // its sense code's standard timing (display_timing.h) does not give them:
    // an extended-sense monitor.  0: the sense code's (card_monitor_frame_ns,
    // card_monitor_vtotal).
    uint32_t refresh_mhz;
    uint32_t vtotal;
    // CRT response curve (physical phosphor / gamma response) that the
    // monitor on the far end of the cable would apply.  Mac System 7's
    // video driver gamma-pre-corrects CLUT writes for THIS specific
    // monitor; on real hardware the CRT's response cancels the
    // pre-correction, so the user sees a neutral image.  In software
    // we apply the response ourselves at display time.  NULL means
    // "identity" (display the card's CLUT output directly — fine for
    // monitors whose gamma table happens to be near-identity, like
    // the 13" and 12" RGB Apple-Color displays).  Non-NULL is a
    // pointer to a 3 × 256 byte table, R/G/B order; see display_t::
    // crt_response for the on-display contract.
    const uint8_t (*crt_response)[256];
} card_monitor_t;

#endif // CARD_MONITOR_H
