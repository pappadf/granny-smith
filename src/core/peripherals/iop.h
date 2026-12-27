// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// iop.h
// Public interface for the Macintosh IIfx I/O Processor (part 343S1021;
// host-side called PIC, software-side called IOP).
//
// This header exposes the names used by the System ROM's IOP Manager
// for mailbox geometry and message states, plus the public API our
// machine code uses (iop_init / iop_delete / iop_host_port /
// iop_checkpoint).
//
// The internal PIC register surface (host-side iopStatCtl bits, on-die
// $F0xx registers) lives in iop_regs.h and is consumed by iop.c and the
// per-IOP behavioural models (iop_scc.c, iop_swim.c).

#ifndef IOP_H
#define IOP_H

#include "checkpoint.h"
#include "line.h"
#include "memory.h"
#include "reg_port.h"

#include <stdbool.h>
#include <stdint.h>

struct scheduler;

// ============================================================================
//  IOP identifiers and mailbox geometry
//
// The IOP Manager supports up to 8 IOPs (MaxIopNum=7).  The IIfx ships
// with two: the SCC IOP fronting the Zilog Z8530 dual serial controller,
// and the SWIM IOP fronting the SWIM1 floppy controller + ADB.
// ============================================================================

typedef enum iop_kind {
    SccIopNum = 0, // Z8530 SCC dual-channel serial (modem + printer)
    SwimIopNum = 1, // SWIM1 floppy controller + ADB single-wire bus
} iop_kind_t;

// Mailbox geometry — canonical IOP Manager values.
#define MaxIOPRamAddr 0x7FFF // 32 KB shared RAM; last addressable byte
#define MaxIopMsgNum  7 // 7 transmit + 7 receive message slots
#define MaxIopMsgLen  32 // up to 32 bytes per message slot

// Shared-RAM symbol offsets used by the IOP firmware convention.
#define IOPXmtMsgBase 0x0200 // XmtMsg[0].state — host's transmit-side mailbox
#define IOPRcvMsgBase 0x0300 // RcvMsg[0].state — IOP's reply-side mailbox
#define IOPAliveAddr  0x031F // firmware writes $FF here; host polls

// Per-slot state byte offset within the XmtMsg / RcvMsg banks.
// XmtMsg[0].state ($0200) holds MaxIopMsgNum; XmtMsg[1..7].state lives at
// $0201..$0207.  The IOP Manager uses `(base | slot)` to compute the
// state address.
#define IOPMsgState(slot) (slot)

// Per-slot payload offset: `base + slot * 32`.
// Slot 1 message buffer = $0220, slot 2 = $0240, ..., slot 7 = $02E0.
#define IOPMsgPayload(base, slot) ((base) + (slot) * MaxIopMsgLen)

// Message-state encodings.
typedef enum iop_msg_state {
    MsgIdle = 0, // slot is unused
    NewMsgSent = 1, // posted by sender, awaiting processing
    MsgReceived = 2, // processor claimed the slot, in-flight
    MsgCompleted = 3, // reply available; receiver should drain it
} iop_msg_state_t;

// ============================================================================
//  Public API
// ============================================================================

typedef struct iop iop_t;

// Creates an IOP bridge for one of the two IIfx IOPs.
//
//   kind          - SccIopNum or SwimIopNum.  Selects the behavioural model
//                   (iop_scc.c vs iop_swim.c).
//   scheduler     - emulator scheduler.  Used by the per-IOP behavioural
//                   model to schedule autonomous events (e.g. the SWIM
//                   IOP's periodic ADB-poll Int1 notifications).  May
//                   be NULL for tests; periodic behaviour is then off.
// Its `hint` line to the host starts unconnected (iop_irq).
iop_t *iop_init(iop_kind_t kind, struct scheduler *scheduler);
// Load a saved IOP over one as built (iop_checkpoint's block).
void iop_load(iop_t *iop, checkpoint_t *checkpoint);

// The front-side chip, as a register port, which the firmware (or the host,
// in bypass mode) reaches through the front-side device map ($10-$1F):
// the SCC IOP decodes its few offsets onto the SCC's two select pins, the
// SWIM IOP its 2-byte centres onto the SWIM's four.
void iop_set_bypass_port(iop_t *iop, const reg_port8_t *port, void *chip);

// Frees one IOP bridge.
void iop_delete(iop_t *iop);
// Power-on state: the 65C02 held in reset with its RAM cleared and the
// mailbox seeded, exactly as iop_init constructs it, and nothing it had
// scheduled still pending.  A power cycle; the host ROM downloads the
// firmware again.
void iop_power_on(iop_t *iop);
// /RESET: "/RESET — This active low signal resets the internal PIC registers"
// and "/RSTPIC … is forced active by a system reset" (Macintosh IIfx F19
// theory of operation, vols 1 and 2).  The 65C02 is held in reset again and
// whatever it had pending is dropped; its RAM is left alone (the host ROM
// downloads the firmware again before it releases the reset).
void iop_reset(iop_t *iop);

// Saves IOP state to a checkpoint stream.
void iop_checkpoint(iop_t *iop, checkpoint_t *checkpoint);

// Give the SWIM IOP the ADB bus it drives (its child, made in its
// construct): it runs the bus's auto-poll.  The ADB model must outlive the
// IOP.  It is told when a device has data by the bus's adb_data pulse,
// whose receiver is iop_swim_adb_data_in.
struct adb;
void iop_swim_attach_adb(iop_t *iop, struct adb *adb);
// Give the SWIM IOP the floppy drives behind its SWIM (the board's connect,
// with iop_set_bypass_port): its block requests read, write and format the
// media in them.
struct floppy;
void iop_swim_attach_drives(iop_t *iop, struct floppy *drives);
void iop_swim_adb_data_in(void *rx, uint32_t word);

// The PIC's host side as a register port: `reg` is its five register-select
// pins ($10-$1F the front-side device map).  The board decodes the aperture
// (the IIfx and the Quadra 900 wire the pins to A1-A5).
extern const reg_port8_t iop_host_port;

struct object;
// The IOP's `hint` line to the host (OSS source 6/7 on the IIfx): a computed
// line whose receiver hears each change and the drop at a reset or a power
// cycle; its board connects it.
line_t *iop_irq(iop_t *iop);

// The front-side chip's interrupt output (the SCC's /INT on the SCC IOP).  The
// PIC routes it: in bypass mode the host sees it as status D6 (PINT) and on
// the IOP's `hint` line; otherwise it goes to the 65C02 and the host does not
// see it.  The board wires the chip's interrupt here, not to the host.
void iop_set_peripheral_irq(iop_t *iop, bool active);

// The ADB bus the SWIM IOP services (NULL: none).
struct adb *iop_adb(iop_t *iop);

// The IOPs as the build engine makes them (machine_build.h): `scc_iop` and
// `swim_iop`, built by machine_iop_build_ops (chip_classes.h).
struct class_desc;
extern const struct class_desc iop_scc_class;
extern const struct class_desc iop_swim_class;

// Put the IOP in the machine's tree under `parent`: scc_iop (class iop_scc)
// or swim_iop (iop_swim); its checkpoint part is keyed by the node's path.
struct object *iop_attach_object(struct object *node, iop_t *iop, struct object *parent);

#endif // IOP_H
