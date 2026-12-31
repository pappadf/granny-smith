// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// via.h
// Public interface for Versatile Interface Adapter (VIA) emulation.

#ifndef VIA_H
#define VIA_H

// === Includes ===
#include "checkpoint.h"
#include "common.h"
#include "line.h"
#include "reg_port.h"
#include "scheduler.h"

#include <stdbool.h>
#include <stdint.h>

// === Type Definitions ===
struct via;
typedef struct via via_t;

// Port A as a strobed parallel port (the Lisa's ProFile, whose controller
// clocks a byte over port A on every access).  `handshake` is true for
// register 1 (ORA/IRA -- the access pulses CA2/PSTRB, so the device advances
// its data pointer) and false for register 15 (the no-handshake port -- a
// plain level read/write of the state/reply byte).
//  - read: the byte the device drives onto the port-A input pins (`pins`:
//    what they show now; the unconnected default returns it).
//  - write: the byte the host drove onto the port-A output pins.
typedef struct via_strobed_port_ops {
    uint8_t (*read)(void *peer, bool handshake, uint8_t pins);
    void (*write)(void *peer, uint8_t value, bool handshake);
} via_strobed_port_ops_t;
typedef struct via_strobed_port {
    const via_strobed_port_ops_t *ops;
    void *peer;
} via_strobed_port_t;

// The shift-register link as a VIA-side transceiver sees it (the ADB
// transceiver of the II family): bytes clocked into the shift register
// (with CB1's edges), the shift register read back, and the VIA's own
// shift-out completion cancelled when the transceiver times it instead.
// via_sr_link_ops is the VIA's (peer: the via_t); unconnected, the peer is
// NULL and the holder's own no-op table reads zero.
typedef struct via_sr_link_ops {
    void (*shift_in)(void *peer, uint8_t byte);
    uint8_t (*read_sr)(void *peer);
    void (*cancel_shift)(void *peer);
} via_sr_link_ops_t;
typedef struct via_sr_link {
    const via_sr_link_ops_t *ops;
    void *peer;
} via_sr_link_t;
extern const via_sr_link_ops_t via_sr_link_ops;
static inline bool via_sr_link_connected(const via_sr_link_t *l) {
    return l->peer != NULL;
}

// An input pin or control line as a line's receiver (via_pin, via_ctl)
typedef struct via_pin_rx {
    struct via *via;
    uint8_t port, pin;
} via_pin_rx_t;

// === Lifecycle (Constructor / Destructor / Checkpoint) ===

// Create a VIA.  freq_factor: CPU-to-VIA clock divisor (e.g. 10 for Plus at
// 7.8 MHz, 20 for SE/30 at 15.7 MHz).  `name` ("via1" / "via2") tags
// scheduler events for checkpointing and is used as the object-tree node
// name; it must be a string literal or otherwise outlive the via_t.  Every
// connection starts unconnected: the board connects them (Connections).
// The 6522's φ2 clock on every Macintosh that has one: 783,360 Hz (the Plus's
// 7.8336 MHz CPU clock divided by 10).  Timer periods are specified in φ2
// cycles, so a machine's `freq_factor` — the CPU-cycles-per-φ2-cycle divisor
// the scheduler works in — is its CPU clock divided by this.
#define VIA_PHI2_HZ 783360u

// Derive the freq_factor for a CPU clock, rounded to nearest and clamped to the
// uint8_t the constructor takes.  Use this rather than hardcoding a divisor:
// a literal that is right for one member of a machine family is wrong for any
// sibling with a different clock, and the symptom is timers running fast or
// slow by exactly that ratio.
static inline uint8_t via_freq_factor_for_clock(uint32_t cpu_hz) {
    uint32_t f = (cpu_hz + VIA_PHI2_HZ / 2) / VIA_PHI2_HZ;
    if (f < 1)
        f = 1;
    if (f > 255)
        f = 255;
    return (uint8_t)f;
}

struct object; // `node`: the one the build engine made, or NULL (object_claim)
via_t *via_init(struct object *node, struct scheduler *scheduler, uint8_t freq_factor, const char *name);

// Load a saved VIA over one as built (via_checkpoint's block).
void via_load(via_t *via, checkpoint_t *checkpoint);

// Bus /RESET.  Clears the direction, output, control and interrupt registers;
// keeps the timer counters, timer latches and SR per the R6522 datasheet, but
// stops the timers running.  Does not disturb what the board is driving onto
// the pins.
void via_reset(via_t *restrict via);

void via_delete(via_t *via);

void via_checkpoint(via_t *restrict via, checkpoint_t *checkpoint);

// === Operations ===

// Input signals to the VIA
void via_input(via_t *via, int port, int pin, bool value);

// Shift-register input from an external-clock device.  Mode 3 (shift-in):
// `byte` is latched into SR and IFR_SR set.  Mode 7 (shift-out, external
// clock): the call only signals that the device clocked all 8 bits out --
// any pending byte is delivered to shift_cb and IFR_SR set; `byte` itself
// is ignored (logged only).  Other modes drop the call.
void via_input_sr(via_t *via, uint8_t byte);

void via_input_c(via_t *via, int port, int c, bool value);

// Pulse a control line low then high: one falling-then-rising edge, as the
// machines' VBL tick drives VIA1 CA1.
static inline void via_pulse_c(via_t *via, int port, int c) {
    via_input_c(via, port, c, false); // assert (active low)
    via_input_c(via, port, c, true); // release
}

// The 6522 set/clear write convention (IER and its look-alikes in RBV, AMIC
// and PSC): bit 7 of `value` set sets, clear clears, the bits of
// `value & mask` in `reg`; returns the new register value.
static inline uint8_t via_setclr(uint8_t reg, uint8_t value, uint8_t mask) {
    uint8_t bits = value & mask; // the bits the write names
    return (value & 0x80) ? (uint8_t)(reg | bits) : (uint8_t)(reg & ~bits);
}

// === Connections (line.h) ===================================================
//
// What the VIA offers the board, connected in the board's connect step:
//   via_port      each port's pins (a port8: the board's pulls, the level
//                 published on a change, an optional written pulse);
//   via_irq       the IRQ output (a computed line: IFR bit 7);
//   via_sr_out    each byte the shift register shifts out (a pulse);
//   via_strobed_port  port A as a strobed parallel port (an interface);
// and its inputs as receivers: a line into an input pin (via_pin_in with
// via_pin) or a control line (via_ctl_in / via_ctl_in_low with via_ctl), a
// pulse into a control line (one falling-then-rising edge, via_ctl_pulse_in)
// or into the shift register (via_sr_in, the VIA as rx).
port8_t *via_port(via_t *via, unsigned port);
line_t *via_irq(via_t *via);
pulse_t *via_sr_out(via_t *via);
// CB2 in SR mode 4 (shift out free-running at the T2 rate): each bit (0 or
// 1) as it goes out, a pulse to the device CB1 clocks (the Lisa's speaker),
// and VIA_SR_CB2_STOP when the ACR leaves the mode and the clock stops.
#define VIA_SR_CB2_STOP 2u
pulse_t *via_sr_cb2(via_t *via);
via_strobed_port_t *via_strobed_port(via_t *via);
void *via_pin(via_t *via, int port, int pin);
void *via_ctl(via_t *via, int port, int c);
void via_pin_in(void *rx, bool level);
void via_ctl_in(void *rx, bool level);
void via_ctl_in_low(void *rx, bool level); // an active-high source on an active-low input
void via_ctl_pulse_in(void *rx, uint32_t word);
void via_sr_in(void *rx, uint32_t byte);

// Connect a line to an input pin / a control line.
static inline void via_connect_pin(line_t *l, via_t *via, int port, int pin) {
    line_connect(l, via_pin_in, via_pin(via, port, pin), NULL);
}
static inline void via_connect_ctl(line_t *l, via_t *via, int port, int c) {
    line_connect(l, via_ctl_in, via_ctl(via, port, c), NULL);
}

// Read the current shift register value (used by ADB to capture command bytes)
uint8_t via_read_sr(via_t *via);

// Cancel any pending shift-out completion callback.  Called by the ADB module
// when it reads VIA SR directly (CMD/Listen transitions), so the generic
// sr_shift_complete timer does not fire a spurious IFR_SR interrupt.
void via_cancel_pending_shift(via_t *via);

// The chip's registers in its own terms: `rs` is the register select RS3..RS0
// (0..15).  The VIA knows no address, byte lane or board -- the object that
// decodes it owns all of that (which address bits carry RS, the lane, wide
// accesses, mirroring, bus penalties and E-clock synchronisation).  A read
// with `peek` reports the value without clearing a flag or pulsing a
// handshake.
uint8_t via_reg_read(via_t *via, unsigned rs, bool peek);
void via_reg_write(via_t *via, unsigned rs, uint8_t value);
extern const reg_port8_t via_reg_port; // the same two, as a register port

// === Object-model accessors =================================================
//
// Read-only views over the VIA register file used by the `via1` /
// `via2` object classes. Port `which` is 0 (A) or 1 (B); timer
// `which` is 0 (T1) or 1 (T2). All accessors return 0 / false when
// `via` is NULL or the index is out of range, so the object getters
// can ignore those edge cases.

uint8_t via_get_ifr(const via_t *via);
uint8_t via_get_ier(const via_t *via);
uint8_t via_get_acr(const via_t *via);
uint8_t via_get_pcr(const via_t *via);
uint8_t via_get_sr(const via_t *via);

uint8_t via_port_output(const via_t *via, unsigned which);
uint8_t via_port_input(const via_t *via, unsigned which);
uint8_t via_port_direction(const via_t *via, unsigned which);

uint16_t via_timer_counter(const via_t *via, unsigned which);
uint16_t via_timer_latch(const via_t *via, unsigned which);

uint8_t via_get_freq_factor(const via_t *via);

// Install exact-rational φ2 timing (ticks = cycles × 783360/cpu_hz, reduced)
// for machines whose CPU clock is not an integer multiple of VIA_PHI2_HZ —
// the rounded via_freq_factor_for_clock divisor would run their timers
// measurably fast or slow (PDM at 60 MHz: 0.54% slow).  Call after
// via_init; the integer-divisor machines keep the historical arithmetic.
void via_set_exact_clock(via_t *via, uint32_t cpu_hz);

// The VIA's node in the machine's tree (its checkpoint block is keyed by
// the node's path, checkpoint_blocks.h).
struct object *via_object(via_t *self);

// A VIA as the build engine makes it (machine_build.h): its timers' clock
// divisor; its node's name (via1, via2) names its events.  The board connects
// its ports, shift register and interrupt (Connections).  Two board facts are
// parameters too: the pins the board straps low (machine-ID bits and other
// tied inputs; every other input pin idles high on the pull-ups), and the CPU
// clock to derive the timers' rate from exactly (via_set_exact_clock; 0: the
// integer divisor).
typedef struct via_params {
    uint8_t freq_factor;
    uint8_t strap_low[2]; // port A, port B: input pins tied low
    uint32_t exact_clock_hz;
} via_params_t;
struct class_desc;
extern const struct class_desc via_class;

#endif // VIA_H
