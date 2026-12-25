// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// egret.h
// Public interface for the Apple "Egret" companion chip used by the Macintosh
// IIsi (and the LC family).  Egret is a 65C02-based microcontroller that owns
// ADB, the real-time clock, parameter RAM, the 1-second tick, soft power-off,
// and the audio DFAC gain.  We model it functionally — not the 65C02 core —
// reproducing only the host-visible wire protocol.
//
// Egret talks to the host over VIA1's 8-bit shift register, clocked by Egret,
// plus three port-B handshake pins (Apple names, verbatim from EgretEqu.h):
//   * xcvrSes (PB3, host input)  — Egret session line, active-LOW: Egret pulls
//                                  it low while it owns the bus / has bytes to
//                                  send, raises it high on its last byte.
//   * viaFull (PB4, host output) — host "byte serviced, send the next".
//   * sysSes  (PB5, host output) — host "I am running a transaction".
// vACR bit 4 (SRdir) selects shift-in (0, receiving from Egret) vs shift-out
// (1, transmitting to Egret); vIFR bit 2 (ifSR) fires once per byte.
//
// The machine wires Egret in by: routing VIA1's shift-out callback to
// egret_via1_shift_input(), routing VIA1's port-B output callback to
// egret_via1_pb_input(), and letting Egret drive PB3 (via_input) and push
// bytes back (via_input_sr) on the supplied via1 handle.  ADB transactions are
// delegated to adb.c (adb_iop_transact), and clock/PRAM to rtc.c.
//
// Protocol reference: OS/EgretMgr.a (EgretInit / SendEgretCmd / EgretDispatch /
// ShiftRegIRQ) and OS/I2C/EgretEqu.h in the local Apple source mirror.

#ifndef EGRET_H
#define EGRET_H

#include "checkpoint.h"
#include "common.h"
#include "line.h"
#include "rtc.h"

#include <stdbool.h>
#include <stdint.h>

struct adb;
struct scheduler;

struct egret;
typedef struct egret egret_t;

// === Lifecycle ==============================================================

// Create an Egret instance.  `adb` backs ADB packet transactions; `sched`
// drives the autonomous 1-second tick and ADB autopoll timers.  Its VIA1
// transport, the RTC's store and the power-off request start unconnected
// (Connections, below).
egret_t *egret_init(struct adb *adb, struct scheduler *sched);
// Load a saved Egret over one as built (egret_checkpoint's block).
void egret_load(egret_t *eg, checkpoint_t *cp);
void egret_delete(egret_t *eg);

// The machine was power-cycled.  Egret itself stays powered (it keeps the
// clock and PRAM), but the host side of the VIA1 handshake lost power under
// it: the transport returns to idle with no transaction or response in
// flight, and auto-poll and the 1-second tick go off until the host enables
// them again -- the state egret_init leaves.
void egret_host_power_cycle(egret_t *eg);
void egret_checkpoint(egret_t *eg, checkpoint_t *cp);

// === Connections (line.h) ===================================================
//
// The VIA1 transport, connected by the board: the host's port B (sysSes and
// viaFull edges) into egret_pb_in (a port8 receiver), its shift register's
// output into egret_sr_in (a pulse receiver), and back xcvrSes
// (egret_xcvr, PB3: a computed line whose receiver hears every drive) and
// each byte Egret clocks into the host's shift register (egret_sr_out, a
// pulse).  The clock and PRAM are the RTC's store (egret_rtc_store, rtc.h);
// the PwrDown ($0A) pseudo-command fires egret_power_off.  New data on its
// ADB bus arrives as adb_data's pulse (egret_adb_data_in).
void egret_pb_in(void *rx, uint8_t level, uint8_t changed);
void egret_sr_in(void *rx, uint32_t byte);
void egret_adb_data_in(void *rx, uint32_t word);
line_t *egret_xcvr(egret_t *eg);
pulse_t *egret_sr_out(egret_t *eg);
rtc_store_t *egret_rtc_store(egret_t *eg);
pulse_t *egret_power_off(egret_t *eg);

// The host shifted a byte OUT to Egret; the host's port B changed (the
// masked output: only output pins are meaningful).  The receivers above,
// typed.
void egret_via1_shift_input(egret_t *eg, uint8_t byte);
void egret_via1_pb_input(egret_t *eg, uint8_t port_b);

// === Object-model / test helpers ============================================

// Firmware identity string ("Egret8").

// Force a 1-second tick packet now (test helper; normally autonomous).

struct object;
// The companion as the build engine makes it (machine_build.h): a node of
// this class, built by machine_companion_build_ops (machine_checkpoint.h).
struct class_desc;
extern const struct class_desc egret_object_class;

// The ADB bus the companion services (NULL: none).
struct adb *egret_adb(egret_t *eg);

// Put the companion in the machine's tree as `egret` under `parent`; its
// checkpoint part is keyed by the node's path.
struct object *egret_attach_object(egret_t *self, struct object *parent);

#endif // EGRET_H
