// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// crt_response.h
// The response curves of the catalogue's monitors (monitor_catalog.h,
// monitor_catalog_entry_t::response; display.h, display_t::crt_response).
//
// A monitor's response is a property of the monitor alone, whatever machine,
// card or ROM drives it.  What the driver's gamma table does to the picture is
// then what it does on that monitor: two machines that load different tables
// show the same monitor in different whites, and a gamma chosen in the
// Monitors control panel shows.
//
// INFERRED, NOT MEASURED.  No measurement of these tubes is at hand.  What is
// known is the gamma table Apple's ROMs load for each monitor by default.  The
// curves assume that Apple chose it to make the picture neutral on that
// monitor, and are its inverse.  "Neutral" is defined by "Mac Std Gamma", the
// 1.8 table Apple pairs with the 13" RGB and most other monitors: a monitor
// driven with its own table shows what the 13" RGB shows with Mac Std, and the
// 13" RGB's response -- and that of every monitor whose default is Mac Std --
// is the identity (a NULL response).
//
// The default tables of every monitor, by ROM, are in
// docs/reference/hardware/monitor-gamma.md.

#ifndef GS_PERIPHERALS_CRT_RESPONSE_H
#define GS_PERIPHERALS_CRT_RESPONSE_H

#include <stdint.h>

// The inverse of "Page-White Gamma": the 16" and 21" colour displays.  Apple's
// ROMs disagree about these two: the 8*24, the 8*24 GC and the Quadra 700/900
// load Page-White, the later ones Mac Std with Page-White as the alternative.
// Page-White is the reference; under Mac Std they are bluish.
//
// Saturated above Page-White's own white (255, 247, 214): the byte beyond which
// the tube is brighter than the neutral white has no room in an 8-bit picture
// whose neutral white is 255, so full white (255, 255, 255) stays white and the
// tint shows in the grays below it.
extern const uint8_t crt_response_page_white[3][256];

// The inverse of "Mac RGB Gamma": the built-in 10" colour screen and the 12" RGB
// display.  The IIci's, IIfx's and IIsi's ROMs load Mac Std for the 12" RGB; on
// those it is a little dark in the midtones.
extern const uint8_t crt_response_mac_rgb[3][256];

// The inverse of "Mac Gray Gamma": the 15" Portrait and the 21" two-page
// monochrome displays.  The PCI Power Macintosh ROMs load a table of that name
// that holds Mac RGB's bytes; on those the midtones are darker.
extern const uint8_t crt_response_mac_gray[3][256];

#endif // GS_PERIPHERALS_CRT_RESPONSE_H
