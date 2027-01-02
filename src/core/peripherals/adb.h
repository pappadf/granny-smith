// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// adb.h
// The Apple Desktop Bus every ADB Macintosh shares: its keyboard and mouse,
// their registers, and the bus-level command dispatch (Talk, Listen, Flush,
// SendReset) that each machine's transceiver drives.  The transceivers are
// their own chips: the II family's VIA-side transceiver (adb_transceiver.h),
// Egret and Cuda (adb_mcu_link.h) and the IIfx's SWIM IOP (iop_swim.c).

#ifndef ADB_H
#define ADB_H

// === Includes ===

#include "checkpoint.h"
#include "common.h"
#include "keyboard.h"
#include "scheduler.h"

#include <stdbool.h>
#include <stdint.h>

// === Forward Declarations ===

struct adb;
struct object;

// === Type Definitions ===

// Opaque handle for the bus and the devices on it
typedef struct adb adb_t;

// === Lifecycle (Constructor / Destructor / Checkpoint) ===

// Creates the bus with its keyboard and mouse at their power-on addresses
adb_t *adb_init(struct scheduler *scheduler);
// Load a saved ADB over one as built (adb_checkpoint's block).
void adb_load(adb_t *adb, checkpoint_t *checkpoint);

// Frees all resources associated with the bus
void adb_delete(adb_t *adb);

// Power cycle: the ADB bus is powered by the machine, so every device on it
// comes back at its default address and handler with its buffers empty --
// what an ADB SendReset does.  Keys still physically held, a latched Caps
// Lock among them, stay held.
void adb_power_on(adb_t *adb);

// Saves the bus's state to a checkpoint
void adb_checkpoint(adb_t *restrict adb, checkpoint_t *checkpoint);

// === Host input ===

// Enqueues a host keyboard event in ADB Register 0 format
void adb_keyboard_event(adb_t *adb, key_event_t event, int key);

// The current bus addresses of the keyboard and mouse.  ADB devices MOVE:
// an OS's init may re-address them off their defaults (2 / 3) via Listen R3
// and leave them there — classic Mac OS moves them back, Copland does not —
// so an auto-polling transport must ask the model where its devices are
// now, never assume the power-on addresses.
uint8_t adb_keyboard_address(adb_t *adb);
uint8_t adb_mouse_address(adb_t *adb);

// Updates mouse movement and button state; accumulates deltas until next Talk R0
void adb_mouse_event(adb_t *adb, bool button, int dx, int dy);

// Injects mouse movement deltas without changing the current button state
void adb_mouse_move(adb_t *adb, int dx, int dy);
void adb_mouse_pending(const adb_t *adb, int *dx, int *dy);

// True while host mouse input waits for the guest: motion or a button change
// no Talk R0 has carried yet, or events queued behind an unreported change.
bool adb_mouse_input_pending(const adb_t *adb);

// True while key transitions wait in the keyboard's queue for a Talk R0.
bool adb_keyboard_input_pending(const adb_t *adb);
// True while a key transition waits for the host, a prepared but unfetched
// Talk R0 reply included
bool adb_keyboard_report_waiting(const adb_t *adb);

// True while the host holds any key down
bool adb_keyboard_key_held(const adb_t *adb);

// === Auto-poll, as the host sees it =======================================
//
// Every ADB transceiver -- the VIA-side one, Egret, Cuda, the IIfx's SWIM IOP
// -- auto-polls: while the host lets it, it repeats Talk R0 once a poll
// period and passes on the answer when a device has data.  What the host can
// see of that is two things, and the model keeps exactly those:
//
//   - data arriving, no earlier than one Talk after the device had it.  A
//     poll that finds nothing is invisible, and so is the poll's phase, so a
//     transceiver runs no poll clock: it starts a Talk when a device HAS data
//     (adb_data) and the data arrives when that Talk would have
//     finished on the bus (adb_talk_ns).
//   - the poll period, as the most often a busy device can report.  While a
//     device keeps having data, a report reaches the host once a period, and
//     the host's cursor code depends on it: the older Mac OS cursor task
//     takes one report per VBL and loses motion when several land in one
//     frame.  So a Talk starts no sooner than a period after the last one
//     (adb_poll_wait_ns).

// The auto-poll period: the VIA transceiver repeats its Talk "every ~11 ms";
// the IIfx's IOP firmware times its polls to ~10 ms; Egret and Cuda take the
// period from the host (SetAutoPollRate, in milliseconds -- Apple's own Cuda
// driver converts microseconds to it, MkLinux asks for 11) and default to it.
#define ADB_POLL_PERIOD_NS 11000000ULL

// How long before a transceiver may start its next auto-poll Talk: none if
// the last one started a period ago or more, else the rest of the period.
static inline uint64_t adb_poll_wait_ns(double now_ns, double last_start_ns, uint64_t period_ns) {
    double due = last_start_ns + (double)period_ns;
    return due <= now_ns ? 0 : (uint64_t)(due - now_ns);
}

// Schedule a transceiver's next auto-poll Talk on `ev`: it starts once the
// period is up since the last start (adb_poll_wait_ns), and the event fires
// when the Talk would have finished on the bus, `talk_ns` later.  Records the
// start in *start_ns and sets *pending.
static inline void adb_poll_schedule(struct scheduler *sched, sched_event_t ev, double *start_ns, bool *pending,
                                     uint64_t period_ns, uint64_t talk_ns) {
    double now = scheduler_time_ns(sched);
    uint64_t wait = adb_poll_wait_ns(now, *start_ns, period_ns);
    *start_ns = now + (double)wait;
    *pending = true;
    scheduler_new_cpu_event(sched, ev, 0, 0, wait + talk_ns);
}

// One Talk on the bus with `data_bytes` of reply, from the ADB timing
// specification (Guide to the Macintosh Family Hardware 2e, Table 8-14):
// Attention 800 us, Sync 65 us, eight 100 us command bit cells and a 70 us
// stop bit; the device's 200 us stop-to-start time, then its start bit, its
// data bit cells and its stop bit.  ~3.7 ms for a 2-byte reply.
#define ADB_BIT_NS           100000ULL
#define ADB_ATTENTION_NS     800000ULL
#define ADB_SYNC_NS          65000ULL
#define ADB_STOP_BIT_NS      70000ULL
#define ADB_STOP_TO_START_NS 200000ULL
static inline uint64_t adb_talk_ns(int data_bytes) {
    uint64_t command = ADB_ATTENTION_NS + ADB_SYNC_NS + 8 * ADB_BIT_NS + ADB_STOP_BIT_NS;
    if (data_bytes <= 0)
        return command + ADB_STOP_TO_START_NS; // no device answered
    return command + ADB_STOP_TO_START_NS + ADB_BIT_NS + (uint64_t)data_bytes * 8 * ADB_BIT_NS + ADB_STOP_BIT_NS;
}

// Fired whenever a device gets new data (a key transition, mouse motion or a
// button change): a pulse whose receiver, the machine's transceiver, starts
// its Talk from it.
pulse_t *adb_data(adb_t *adb);

// Whether any device has data a Talk R0 would return.
bool adb_has_data(const adb_t *adb);

// Whether the device at `addr` has data a Talk R0 would return.  On real
// hardware a device with no new data does not answer Talk R0 at all.
bool adb_device_has_data(const adb_t *adb, uint8_t addr);

// The address of the device holding the older of the user's waiting inputs,
// when a mouse button change and a key transition both wait for a report;
// ADB_NO_INPUT_ORDER when there is nothing to order (motion alone is not
// ordered against the keys).  A transceiver that picks the device to poll
// uses it, so that Command down, then a click, reaches the guest that way
// round.  The devices of a real bus know nothing of each other; what keeps
// the order there is that the host polls faster than a hand moves.
#define ADB_NO_INPUT_ORDER (-1)
int adb_next_input(const adb_t *adb);

// The bus's Service Request line, as the model stands it in: true if a
// device at an address other than `except` (any address when `except` is
// out of range, e.g. 0xFF) that `mask` allows (adb_device_mask's layout; 0:
// every address) has data AND has Register 3 bit 13, the Service Request
// enable, set.
bool adb_srq(const adb_t *adb, uint16_t mask, uint8_t except);

// Whether the device at `addr` alone would be pulling Service Request.
static inline bool adb_srq_from(const adb_t *adb, uint8_t addr) {
    return adb_srq(adb, (uint16_t)(1u << (addr & 0x0F)), 0xFF);
}

// How many bytes the Register 0 report of the device at `addr` has: the
// extended mouse's is 4, everything else's 2.
int adb_report_bytes(const adb_t *adb, uint8_t addr);

// Bit per ADB address (bit N = address N) of the devices the model actually
// has, at wherever Listen R3 has most recently moved them.  This is the shape
// every transport's device bitmap takes: the IOP ADB Driver ERS's SetPollEnables
// DevMap ("The most significant bit corresponds to device address 15, and the
// least significant bit corresponds to device address 0"), and Cuda's
// RdDevList.
uint16_t adb_device_mask(const adb_t *adb);

// === Bus transactions ======================================================
//
// A transceiver puts a command byte on the bus with adb_command.  A Talk's
// reply is prepared then; the transceiver says what became of it: delivered
// to the host (adb_reply_taken: the device data in it leaves the device), or
// never fetched (adb_reply_abandoned: the device keeps it and reports it
// again).  A Listen's data bytes follow with adb_listen.  Egret, Cuda and
// the SWIM IOP run each transaction to completion at once (adb_transact);
// the VIA-side transceiver clocks the bytes through the host's shift
// register in between.

// Run command byte `cmd` on the bus.  For a Talk, the device's reply goes
// into `reply` (8 bytes: the most an ADB register holds; the extended
// mouse's Register 0 is 4 and its Register 1 is 8) and its length is
// returned; 0 means no device answered (the timeout).  SendReset and Flush
// take effect here; a Listen waits for adb_listen.  Returns 0 for those.
int adb_command(adb_t *adb, uint8_t cmd, uint8_t reply[8]);

// The data bytes of the Listen command `cmd`, `n` of them.  A device takes
// a Register 2 or 3 write of two bytes; fewer is a Listen the host aborted.
void adb_listen(adb_t *adb, uint8_t cmd, const uint8_t *data, int n);

// The last Talk's reply reached the host: its device data is consumed.
void adb_reply_taken(adb_t *adb);

// The last Talk's reply was never fetched (the host walked away from it):
// the device keeps its data and reports it on the next Talk R0.
void adb_reply_abandoned(adb_t *adb);

// One transaction run to completion, as a transceiver that talks to the
// host in packets does it (Egret, Cuda, the SWIM IOP): `cmd`, with
// `in_data_len` bytes of Listen data, and the Talk reply into `out_data`
// (8 bytes, adb_command's contract; the IOP ADB Driver ERS puts the ADB data
// field at "zero, or in the range 2 to 8 bytes").  Returns false when no
// device answered a Talk (the NoReply flag), true otherwise.
bool adb_transact(adb_t *adb, uint8_t cmd, const uint8_t *in_data, int in_data_len, uint8_t *out_data,
                  int *out_data_len);

// === The bus as an object ===

// For a dry run (object_build_ops_t.made): the bus node, `adb`, that
// adb_attach_bus makes under its parent (the emitter).
struct object_emit;
void adb_bus_made(struct object_emit *e);

// The bus as `adb` under `parent` (the transceiver or companion that drives
// it); it carries the bus's block, a part keyed by its path.
struct object *adb_attach_bus(adb_t *adb, struct object *parent);
// Take the bus off its parent before the parent's node goes.
void adb_detach_bus(adb_t *adb);
// The bus's node, or NULL before it is attached.
struct object *adb_bus_object(adb_t *adb);

#endif // ADB_H
