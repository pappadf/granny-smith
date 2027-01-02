// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// iici_internal.h
// Private state and equates for the Macintosh IIci ("Aurora") machine.
// The IIci runs the MDU-decoded I/O island at the same canonical
// $50F0xxxx addresses as the IIcx GLUE, but replaces VIA2 with the RBV
// chip ($50F26000) and drives built-in video (framebuffer in the slot-$B
// aperture) via a Bt450 VDAC at $50F24000.  The address map and the state
// struct are the MDU family's (mdu_io.h).

#ifndef IICI_INTERNAL_H
#define IICI_INTERNAL_H

#include "common.h"
#include "mdu_io.h"
#include "memory.h"
#include "mmu.h"
#include "system_internal.h"
#include <stdbool.h>
#include <stdint.h>

struct adb;
struct asc;
struct floppy;
struct rbv;
struct nubus_card;

// IIci state is the unified MDU+RBV state struct (mdu_io.h).  The IIci leaves
// the egret member NULL.
typedef mdu_state_t iici_state_t;

#endif // IICI_INTERNAL_H
