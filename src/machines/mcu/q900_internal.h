// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// q900_internal.h
// Shared tower (Quadra 900/950) board hooks, defined in q900.c and reused
// by q950.c — the Q950 is the same Eclipse board architecture at 33 MHz
// with the DAFB 3 / AC842a video revision and its own ROM + model sense.
// Per-machine facts flow through mcu_board_desc_t (via1_pa_model,
// dafb_version, has_ac842a) and hw_profile_t.freq (the VIA2 PB5 speed
// sense strap: 0 = 25 MHz, 1 = 33 MHz — HardwarePrivateEqu.a v2Speed).

#ifndef GS_MACHINES_MCU_Q900_INTERNAL_H
#define GS_MACHINES_MCU_Q900_INTERNAL_H

#include "checkpoint.h"
#include "mcu.h"
#include "nubus.h" // nubus_slot_decl_t, for the shared socket table below

// VIA1 hooks (the Caboose handshake on PB + SR); VIA2 is quadra040_via2_output.
void q900_via1_output(void *context, uint8_t port, uint8_t output);
void q900_via1_shift_out(void *context, uint8_t byte);

// SCC chip INT (ORs with the SCC IOP host INT onto the level-4 source).
void q900_scc_irq(void *context, bool active);

// The internal 53C96's INT (wire-ORs with the external one onto VIA2 CB2).
void q900_scsi96_irq(void *context, bool active);

// The tower's straps and idle lines (mcu_board_t.straps) and its own
// connections (mcu_board_t.wire): the external 53C96, Caboose, the IOPs.
void q900_straps(config_t *cfg);
void q900_wire(config_t *cfg);

// The tower's five NuBus '90 sockets $A-$E (q900.c).  Keeps the q900_ prefix
// this header already uses for every shared tower fact; it is the Q950's
// table too.  The Q700's two sockets are its own, in q700.c.
extern const nubus_slot_decl_t q900_nubus_slots[];
// The board's RAM totals, 4 MB to 256 MB (shared with the Q950).
extern const uint32_t q900_ram_options_kb[];
// The towers' internal and external SCSI buses (shared with the Q950).
extern const storage_bus_decl_t q900_storage[];

#endif // GS_MACHINES_MCU_Q900_INTERNAL_H
