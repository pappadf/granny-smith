// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// adb_mcu_link.h
// The engine of the ADB microcontrollers: the transport Egret and Cuda share,
// and the auto-poll every microcontroller that polls the bus on its own runs
// (Egret, Cuda and the IIfx's SWIM IOP).
//
// Egret and Cuda run the same host protocol (the Egret Manager drives both):
// a command packet in, a response packet out, unsolicited packets (an ADB
// auto-poll's data, the 1-second tick) when the link is free.  This engine
// owns all of that: the receive and send buffers, the transport state, the
// two auto-poll packets that may wait (adb_mcu_autopoll_t), the watchdog that
// gives up on a host that never takes a response and the re-presentation of
// what it reaped, the tick, and the pseudo-commands both chips answer alike
// (the clock, PRAM, auto-poll, power-down).
//
// What stays per chip (egret.c, cuda.c) is its pin handshake on VIA1's port
// B -- how it puts a byte on the wire, which edges mean what, Cuda's sync
// cycle and idle acknowledge -- and its own pseudo-commands (I2C, reset,
// diagnostics, its rejection table), through adb_mcu_ops_t.

#ifndef ADB_MCU_LINK_H
#define ADB_MCU_LINK_H

#include "adb.h"
#include "checkpoint.h"
#include "common.h"
#include "rtc.h"
#include "scheduler.h"

#include <stdbool.h>
#include <stdint.h>

struct log_gate;
struct object;

// Packet types (the same values on both parts).
#define ADB_MCU_PKT_ADB    0x00 // adbPkt
#define ADB_MCU_PKT_PSEUDO 0x01 // pseudoPkt
#define ADB_MCU_PKT_ERROR  0x02 // errorPkt
#define ADB_MCU_PKT_TICK   0x03 // tickPkt — 1-second tick

// ADB response status flags.
#define ADB_MCU_FLAG_TIMEOUT  (1u << 1) // the addressed device had no data
#define ADB_MCU_FLAG_AUTOPOLL (1u << 6) // the data came from an auto-poll

// The pseudo-commands both chips answer the same way
#define ADB_MCU_CMD_NOP     0x00 // NopCmd
#define ADB_MCU_CMD_APOLL   0x01 // APoll       — start/stop ADB autopoll
#define ADB_MCU_CMD_RD6805  0x02 // Rd6805addr  — read the MCU's address space (open-ended)
#define ADB_MCU_CMD_RDTIME  0x03 // RdTime      — read RTC (4 data bytes)
#define ADB_MCU_CMD_RDPRAM  0x07 // RdPram      — read PRAM (open-ended)
#define ADB_MCU_CMD_WR6805  0x08 // Wr6805Addr  — write the MCU's address space
#define ADB_MCU_CMD_WRTIME  0x09 // WrTime      — write RTC (4 data bytes)
#define ADB_MCU_CMD_PWRDOWN 0x0A // PwrDown     — soft power off
#define ADB_MCU_CMD_WRPRAM  0x0C // WrPram      — write PRAM
#define ADB_MCU_CMD_WRDFAC  0x0E // WrDFAC      — write audio DFAC gain (accept-and-log)
#define ADB_MCU_CMD_SETAUTO 0x14 // SetAutopoll — set autopoll rate (ms)
#define ADB_MCU_CMD_RDAUTO  0x16 // RdAutoRate  — read autopoll rate (ms)

// Command bytes the host can send in one packet; response bytes (4 header +
// up to 256 PRAM/ADB data).
#define ADB_MCU_RX_MAX 24
#define ADB_MCU_TX_MAX 264

// The auto-poll packet: the 4-byte response header plus at most 8 data bytes.
#define ADB_MCU_AP_MAX 16

// The transport's states.  A chip may use values from ADB_MCU_CHIP_STATE on
// for states of its own (Cuda's sync cycle); the engine treats them as busy.
enum {
    ADB_MCU_IDLE = 0, // bus idle, ready to receive a command or initiate a packet
    ADB_MCU_RECEIVING, // the host is shifting a command packet to us
    ADB_MCU_SENDING, // we are shifting a response/unsolicited packet to the host
    ADB_MCU_CHIP_STATE,
};

// Auto-poll state.  Plain data.  Two packets can wait: the one an auto-poll
// Talk just built, and ahead of it one the host left unclaimed after it had
// been taken out to be sent (adb_mcu_autopoll_requeue).  Each holds key
// transitions already taken from the device, so neither may be overwritten.
typedef struct adb_mcu_autopoll {
    uint8_t pkt[ADB_MCU_AP_MAX]; // the packet waiting for the link to the host (sent next)
    int len; // its length; 0 = none waiting
    uint8_t behind[ADB_MCU_AP_MAX]; // a second one waiting behind it
    int behind_len; // its length; 0 = none (never set while len is 0)
    bool talk_pending; // a Talk is running on the bus
    double talk_start_ns; // when the last one started
    uint8_t mru; // the most recently used address (adb_autopoll_next)
} adb_mcu_autopoll_t;

// What a chip gives the engine.  `chip` is passed back to each.
typedef struct adb_mcu_ops {
    // The link to the host is free for an unsolicited packet
    bool (*link_free)(void *chip);
    // Put the packet in the engine's tx on the wire: the attention byte
    // first, by the chip's handshake (the engine has set state SENDING and
    // tx_idx 0)
    void (*present)(void *chip);
    // The host never took the attention byte: release the handshake (the
    // engine has set state IDLE)
    void (*abandon)(void *chip);
    // The chip's own pseudo-commands, tried first: the reply's length with
    // its data after the `n`-byte header in tx, ADB_MCU_NOT_MINE for one the
    // engine answers, or ADB_MCU_SENT when the chip has sent a packet of its
    // own (an error packet)
    int (*pseudo)(void *chip, uint8_t cmd, const uint8_t *data, int len, int n);
    // Build the 1-second tick into tx and return its length (NULL: the bare
    // 2-byte tickPkt)
    int (*tick)(void *chip, uint8_t *tx);
    // The reply to an unknown packet type echoes the type (Cuda) rather
    // than answering as a pseudoPkt (Egret)
    bool echo_unknown_type;
} adb_mcu_ops_t;

#define ADB_MCU_NOT_MINE (-1)
#define ADB_MCU_SENT     (-2)

// The engine; a chip embeds one.  Its plain data is checkpointed as its own
// block (adb_mcu_checkpoint), after the chip's.
typedef struct adb_mcu {
    // --- plain data (checkpointed up to `ops`) ---
    int state; // ADB_MCU_IDLE, _RECEIVING, _SENDING, or a chip's own

    uint8_t rx[ADB_MCU_RX_MAX]; // command bytes accumulated from the host
    int rx_len;

    uint8_t tx[ADB_MCU_TX_MAX]; // response bytes queued for the host
    int tx_len;
    int tx_idx; // index of the byte most recently pushed to the SR

    bool autopoll_enabled; // ADB auto-poll active
    bool onesec_enabled; // 1-second tick active
    uint8_t autopoll_ms; // the host's poll period in ms (0: the default)

    // A response whose ATTENTION byte the host never takes is abandoned after
    // ADB_MCU_SEND_ABANDON_NS (the watchdog)
    bool send_timeout_pending;
    // A response the watchdog reaped unclaimed -- or one a Cuda sync aborted
    // -- is RE-PRESENTED once the bus settles: the reap resets the
    // TRANSPORT, not the firmware's output queue (tx still holds it)
    bool resend_pending;
    // The packet on the wire is such a re-presentation
    bool represented;
    // The auto-poll packets waiting for the link, and the Talk's state
    adb_mcu_autopoll_t ap;

    // --- connections and pointers (not checkpointed) ---
    const adb_mcu_ops_t *ops;
    void *chip;
    adb_t *adb; // the bus it services (NULL: none)
    struct scheduler *sched;
    rtc_store_t rtc; // the clock and PRAM it keeps (the RTC's store)
    pulse_t power_off; // PwrDown: the board's soft power-off, where it has one
    sched_event_t ev_tick, ev_adb_talk, ev_sendto, ev_resend; // its event types (scheduler handles)
    struct log_gate *log; // the chip's log gate: the engine's lines are the chip's
    struct object *object; // the chip's node, once attached (logging)
} adb_mcu_t;

// === Lifecycle ===

// Set up the engine of `chip`, which logs through the chip's gate `log`: its
// event types ("tick", "adb_talk", "sendto", "resend") are registered with
// the engine as their source, named by the chip's node once adb_mcu_attach
// says which.
void adb_mcu_init(adb_mcu_t *m, void *chip, const adb_mcu_ops_t *ops, struct log_gate *log, adb_t *adb,
                  struct scheduler *sched);
// The chip's node: what its events are saved under and its lines logged by
void adb_mcu_attach(adb_mcu_t *m, struct object *object);
// The chip is going: drop the event types registered by the engine and by the
// chip itself, with whatever is queued, and take the ADB bus's node, a child
// of the chip's, off it
void adb_mcu_delete(adb_mcu_t *m);
void adb_mcu_checkpoint(adb_mcu_t *m, checkpoint_t *cp);
void adb_mcu_load(adb_mcu_t *m, checkpoint_t *cp);
// The machine was power-cycled: the chip stays powered, but the host side of
// the handshake lost power under it.  The transport returns to idle with no
// transaction or response in flight, and auto-poll and the 1-second tick go
// off until the host enables them again.
void adb_mcu_host_power_cycle(adb_mcu_t *m);
// Power-on, after the chip's host power cycle: the self-re-arming tick runs
// from it (a power cycle leaves a running one alone; a restored machine's is
// the checkpoint's)
void adb_mcu_power_on(adb_mcu_t *m);

// === The transport ===

// Begin sending the packet built in tx (tx_len set): present its attention
// byte and arm the watchdog
void adb_mcu_send(adb_mcu_t *m);
// The host engaged with the response: cancel the watchdog
void adb_mcu_send_progress(adb_mcu_t *m);
// The host has sent a whole command packet (rx): answer it
void adb_mcu_process_command(adb_mcu_t *m);
// Send the auto-poll packet that waits, if one does (true: sent)
bool adb_mcu_present_parked(adb_mcu_t *m);
// Called whenever the auto-poll's conditions may have changed: a device got
// data, the host turned auto-poll on, a Talk completed, or the link went
// free.  Sends a waiting packet if the link allows, else starts the next
// Talk if one is due.
void adb_mcu_service(adb_mcu_t *m);
// Schedule the re-presentation of a reaped or aborted response
void adb_mcu_schedule_resend(adb_mcu_t *m);

// === Packet helpers ===

// Lay down the 4-byte response header [attn, pktType, flags, cmd]; returns 4.
int adb_mcu_put_header(uint8_t *tx, uint8_t pkt_type, uint8_t flags, uint8_t cmd);
// Append 32-bit big-endian seconds at tx[n]; returns n + 4.
int adb_mcu_put_seconds(uint8_t *tx, int n, uint32_t secs);

// === The auto-poll queue ===

// Take the packet that goes next into `tx` (room for ADB_MCU_AP_MAX bytes);
// returns its length, 0 when none waits.  The one behind it moves up.
int adb_mcu_autopoll_take(adb_mcu_autopoll_t *ap, uint8_t *tx);

// Put an auto-poll packet the host left unclaimed back at the head of the
// queue, ahead of any packet built since (which then waits behind it).
void adb_mcu_autopoll_requeue(adb_mcu_autopoll_t *ap, const uint8_t *pkt, int len);

// Drop every waiting packet (a sync or reset silences asynchronous data).
void adb_mcu_autopoll_drop(adb_mcu_autopoll_t *ap);

// === The microcontrollers' auto-poll (Egret, Cuda, the SWIM IOP) ===
//
// One autonomous auto-poll step, shared by every transceiver that polls the
// bus on its own.  (The VIA-side transceiver is deliberately NOT one of them
// -- it repeats the last active device and leaves the SRQ scan to the 68k
// ADB Manager, which is what Guide 2e pp. 325-326 describes and what the
// hardware does.)
//
// `enable_mask` is the host's polling-enable bitmap in adb_device_mask's
// layout; 0 means the host has installed none, so every address is eligible.
// `*mru` is the poller's most recently used address: the scan is anchored
// there, and the answering address becomes it.

// How long the Talk that adb_autopoll_next would run now takes on the bus
// (its reply length through adb_talk_ns), or 0 if no device would answer.
uint64_t adb_autopoll_talk_ns(const adb_t *adb, uint16_t enable_mask, uint8_t mru);

// Run it: true and the Talk R0 that was issued (*cmd_out, so the transport
// can tell the host which device answered), its data (out_data, 8 bytes, the
// same contract as adb_transact's) and *len_out; false when no device answered.
bool adb_autopoll_next(adb_t *adb, uint16_t enable_mask, uint8_t *mru, uint8_t *cmd_out, uint8_t *out_data,
                       int *len_out);

#endif // ADB_MCU_LINK_H
