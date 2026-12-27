// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// adb_transceiver.h
// The VIA-side ADB transceiver of the VIA-ADB machines (the SE, SE/30, Mac II,
// IIx, IIcx, IIci, the Quadra 700 and the VIA Quadras/Centrises): the chip
// between VIA1 and the bus.  The host shifts each command or Listen byte out
// through VIA1's shift register and sets the ST1:ST0 state lines on port B
// (PB5:PB4); the transceiver answers through the shift register and the
// vADBInt line on PB3, and auto-polls the bus on its own while idle.  It
// drives the bus (adb.h) as every other transceiver does.

#ifndef ADB_TRANSCEIVER_H
#define ADB_TRANSCEIVER_H

#include "adb.h"
#include "checkpoint.h"
#include "via.h"

#include <stdbool.h>
#include <stdint.h>

struct object;
struct scheduler;

// The transceiver and the bus it drives
typedef struct adb_xcvr adb_xcvr_t;

// === Lifecycle ===

// A transceiver driving `adb` (it does not own the bus).  Its connections
// start unconnected (adb_xcvr_host_link, adb_xcvr_int_line).
adb_xcvr_t *adb_xcvr_init(adb_t *adb, struct scheduler *scheduler);
void adb_xcvr_delete(adb_xcvr_t *x);
// Load a saved transceiver over one as built (adb_xcvr_checkpoint's block).
void adb_xcvr_load(adb_xcvr_t *x, checkpoint_t *cp);
void adb_xcvr_checkpoint(adb_xcvr_t *x, checkpoint_t *cp);
// Power cycle: idle, no transfer in flight, no auto-poll armed.
void adb_xcvr_power_on(adb_xcvr_t *x);

// The bus it drives
adb_t *adb_xcvr_bus(adb_xcvr_t *x);

// === Connections ===

// Its link to VIA1's shift register (via_sr_link_t) and its vADBInt output
// (VIA1 PB3, driven on every phase).
via_sr_link_t *adb_xcvr_host_link(adb_xcvr_t *x);
line_t *adb_xcvr_int_line(adb_xcvr_t *x);

// The bus's data pulse's receiver (adb_data): a device has new data.
void adb_xcvr_data_in(void *rx, uint32_t word);

// Called by the machine's VIA port-B output callback with VIA1's port B
// output; the transceiver acts when the ST0/ST1 state lines change.
void adb_xcvr_port_b_output(adb_xcvr_t *x, uint8_t value);

// === The transceiver as an object ===

// Put the transceiver in the machine's tree as `name` under `parent` (class
// adb_transceiver), with its bus `adb` (adb_bus) under it.  Returns the
// transceiver's node.
struct object *adb_xcvr_attach_object(struct object *node, adb_xcvr_t *x, struct object *parent, const char *name);

// The transceiver's class (the BBU boards' and the II family's
// machine.adb_transceiver), what a family emits it as
// (machine_adb_build_ops); the board connects it to VIA1.
struct class_desc;
extern const struct class_desc adb_transceiver_class;

#endif // ADB_TRANSCEIVER_H
