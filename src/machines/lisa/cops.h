// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// cops.h
// Apple Lisa COPS microcontroller (National COP421-class) — keyboard, mouse,
// real-time clock, and soft-power, reached through VIA1 port A.  See
// docs/reference/machines/lisa/lisa.md §11 and docs/internals/machines/lisa/cops.md.
//
// Host interface (verified against the rev-H boot ROM, RM248.K.TEXT):
//  * Command path (COPSCMD): the host writes a command byte to VIA1 port A,
//    polls VIA1 PB6 = CRDY for a ready→took-data toggle, and drives DDRA=$FF to
//    jam the byte.  The COPS holds CRDY low (ready) at idle and raises it when
//    it accepts the jammed byte.
//  * Response path (GETDATA): the COPS drives port A with a response byte and
//    pulses CA1 (sets VIA1 IFR bit 1); the host polls IFR bit 1 then reads ORA.
//  * Reset: the host pulses VIA1 PB0 low (RSTKBD) then high (CLRRST); the
//    low→high edge makes the COPS emit its $80-lead-in reset/id codes.

#ifndef COPS_H
#define COPS_H

#include "checkpoint.h"
#include "common.h"

#include <stdbool.h>
#include <stdint.h>

struct via;
struct scheduler;
typedef struct cops cops_t;

// === Lifecycle =============================================================

// Create the COPS attached to VIA1 (NULL: connected later, cops_set_via).
cops_t *cops_init(struct via *via1, struct scheduler *scheduler);
// Connect the COPS to VIA1, whose port A and B it talks through.
void cops_set_via(cops_t *c, struct via *via1);
// A fresh machine's COPS: CRDY ready and toggling.
void cops_power_on(cops_t *c);
// Load a saved COPS over one as built (cops_checkpoint's block).
void cops_load(cops_t *c, checkpoint_t *cp);
void cops_delete(cops_t *cops);
void cops_checkpoint(cops_t *cops, checkpoint_t *cp);

// === VIA1 hookup ============================================================

// Called from VIA1's output callback on a port change: port 1 = B (PB0 reset
// line); value is the port's level.  Port A's command jam is a write, not a
// level change (cops_via_written).
void cops_via_output(cops_t *cops, uint8_t port, uint8_t value);
// VIA1 port A's written pulse (via_set_port_written): the command jam.
void cops_via_written(void *cops, uint8_t out, uint8_t ddr);

// === Host input injection ===================================================

// Deliver a raw COPS code to the host (a keyboard scancode or the mouse-button
// keycode).  Queued and delivered through the normal response path (CA1 + port
// A), exactly like a key the COPS itself would report.
void cops_inject_key(cops_t *cops, uint8_t code);

// Inject host mouse movement: accumulate `dx`/`dy` (reported on the next mouse
// tick, like the real COPS counting pulse edges) and, if `button` (-1 = no
// change, 0 = up, 1 = down) differs from the current state, deliver the
// mouse-button keycode.  Movement is only reported while the guest has enabled
// mouse interrupts (command #111 ennn), as on real hardware.
void cops_inject_mouse(cops_t *cops, int dx, int dy, int button);

// Absolute cursor positioning for `mouse.move x y "global"`: steer the OS cursor
// to screen pixel (x,y) by closed-loop corrective deltas on each mouse report
// (reads the OS cursor globals $486/$488).  Converges over several reports, so
// follow with scheduler.run.  A subsequent relative cops_inject_mouse cancels it.
void cops_set_warp(cops_t *cops, int x, int y);

// Report a press of the Lisa's soft power-off switch.  The COPS delivers it as
// the $80 lead-in + $FB status code (docs/reference/machines/lisa/lisa.md §11.2); LOS
// catches $FB and runs its orderly shutdown (FS_Shutdown → the boot volume's
// MDDF mountinfo := unmounted), so a saved image boots clean afterwards.
void cops_soft_power_off(cops_t *cops);

// The machine's handler for the host's power-off request: a `0010 spmm`
// command with p = 0 ($20, $21, $23 -- what the OS's PowerDown and the boot
// ROM's PowerOff send), on which the COPS drops the ON line.
void cops_set_power_off_handler(cops_t *cops, void (*fn)(void *ctx), void *ctx);

// True once the host has asked for power off (checkpointed with the COPS);
// cops_power_restored clears it when the machine is power-cycled.
bool cops_powered_off(const cops_t *cops);
void cops_power_restored(cops_t *cops);

#endif // COPS_H
