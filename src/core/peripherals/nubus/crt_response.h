// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// crt_response.h
// Monitor response curves (display_t::crt_response, display.h) that more than
// one display device needs.

#ifndef GS_PERIPHERALS_NUBUS_CRT_RESPONSE_H
#define GS_PERIPHERALS_NUBUS_CRT_RESPONSE_H

#include <stdint.h>

// The response of a monitor whose driver corrects for it with Apple's
// "Page-White Gamma": the inverse of that table, measured against "Mac Std
// Gamma", the neutral table every other monitor gets.
//
// It belongs to a (driver, monitor) pair, not to a monitor.  Which table a
// driver loads by default is its ROM's gamma directory's choice, and Apple's
// ROMs disagree about the same tube:
//   Page-White   the 8*24 on the 21" RGB; the 8*24 GC and the Quadra 700/900
//                ROM's DAFB on the 16" and 21" RGB
//   Mac Std      the 24AC, the Quadra 950 and the MEMC machines on those same
//                monitors
// Applying the curve where the driver loads Mac Std would turn a neutral
// picture blue, so a device names it for the monitors its own ROM corrects.
//
// The curve is fixed: a different gamma chosen in the Monitors control panel
// changes the CLUT and not the curve, so the choice shows.
extern const uint8_t crt_response_page_white[3][256];

#endif // GS_PERIPHERALS_NUBUS_CRT_RESPONSE_H
