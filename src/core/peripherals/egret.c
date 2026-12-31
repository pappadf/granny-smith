// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// egret.c
// Functional model of the Apple "Egret" companion chip (Macintosh IIsi / LC).
// See egret.h for the public contract and the host-side protocol.
//
// We do not emulate Egret's internal 65C02; we reproduce the byte-level wire
// protocol the host ROM/OS drives over VIA1's shift register plus the three
// port-B handshake pins.  The transfer is a simple byte pump:
//
//   Host -> Egret (a command packet): the host puts the VIA SR in output mode
//     (SRdir=1), asserts sysSes (PB5), and shifts out [pktType][cmd][data...].
//     Each shifted byte arrives via egret_via1_shift_input().  The host ends
//     the packet by negating sysSes (PB5 1->0); we take that falling edge as
//     "command complete", process it, and begin the response.
//
//   Egret -> Host (a response/unsolicited packet): we push bytes into the SR
//     with via_input_sr() (sets the host's ifSR) and drive xcvrSes (PB3,
//     active-LOW: held low while a packet is in flight, raised high on the
//     last byte).  The host paces us: after consuming a byte it pulses viaFull
//     (PB4) — the falling edge is our cue to push the next byte.  The very
//     first response byte ("attention") is pushed when the host signals it is
//     ready to receive (sysSes falling for a solicited response, or our own
//     initiation for an unsolicited tick/autopoll); the second byte follows the
//     host asserting sysSes (PB5 0->1), the rest on each viaFull falling edge.
//
// Response packet layout (RespHeader): [attn][pktType][flags][cmd]
// then any data bytes.  The host discards the attention byte.
//
// The transport itself -- buffers, the watchdog and re-presentation, the
// auto-poll packets, the tick and the pseudo-commands Egret shares with Cuda
// -- is the engine in adb_mcu_link.c; this file is Egret's pin handshake and
// its own pseudo-commands.

#include "egret.h"

#include "adb.h"
#include "adb_mcu_link.h"
#include "checkpoint.h"
#include "log.h"
#include "object.h"
#include "rtc.h"
#include "scheduler.h"
#include "system.h"
#include "via.h"

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

LOG_CLASS(egret);

// === VIA1 port-B handshake pins =============================================

#define PB_XCVRSES (1u << 3) // PB3 xcvrSes — Egret session (host input, active-low)
#define PB_VIAFULL (1u << 4) // PB4 viaFull — host "byte serviced" (host output)
#define PB_SYSSES  (1u << 5) // PB5 sysSes  — host "transaction in progress" (host output)

// Packet types, the ADB response flags and the pseudo-commands Egret shares
// with Cuda are adb_mcu_link.h's (ADB_MCU_*).

// === Egret's own pseudo-commands =============================================

#define CMD_EGRETDIAGS 0x0F // Egretdiags  — diagnostics (always succeed)
#define CMD_RESET      0x11 // ResetEgret  — cold reset
#define CMD_WR1SECMODE 0x1B // Wr1SecMode  — 1-second-interrupt mode

struct egret {
    // --- plain data (checkpointed up to the first pointer field) ---
    uint8_t last_pb; // last VIA1 port-B output seen (for edge detection)
    bool xcvr_high; // current level we drive on xcvrSes (PB3); true = idle/done

    // --- connections and pointers (not checkpointed) ---
    // To the host's VIA1: xcvrSes on PB3 (a computed line: xcvr_high) and
    // each byte clocked into its shift register.
    line_t xcvr;
    pulse_t sr_out;
    struct object *object; // machine.egret, once attached
    // The transport: buffers, auto-poll, tick, the clock and PRAM it keeps,
    // the soft-power-off request (its own block, after this one's)
    adb_mcu_t mcu;
};

// === xcvrSes / SR helpers ===================================================

// Drive the xcvrSes (PB3) input level the host sees.  Active-low: high = idle.
static void egret_set_xcvr(egret_t *eg, bool high) {
    eg->xcvr_high = high;
    line_notify(&eg->xcvr); // port B, pin 3
}

static bool xcvr_level(void *drv) {
    return ((egret_t *)drv)->xcvr_high;
}

// Push the tx byte at `idx` into the host's SR, dropping xcvrSes low while
// bytes remain and raising it on the final byte (so the host's per-byte
// "is Egret done?" check terminates the packet).
static void egret_push_byte(egret_t *eg, int idx) {
    bool last = (idx == eg->mcu.tx_len - 1);
    egret_set_xcvr(eg, last); // high on the last byte, low otherwise
    pulse_fire(&eg->sr_out, eg->mcu.tx[idx]);
}

// Finish a send: return to idle with xcvrSes released high.
static void egret_finish_tx(egret_t *eg) {
    adb_mcu_send_progress(&eg->mcu); // the only exit from SENDING
    eg->mcu.state = ADB_MCU_IDLE;
    egret_set_xcvr(eg, true);
    adb_mcu_service(&eg->mcu); // the link is free, unless the host has yet to drop sysSes
}

// Advance to and push the next response byte, or finish if none remain.
static void egret_advance_tx(egret_t *eg) {
    eg->mcu.tx_idx++;
    if (eg->mcu.tx_idx < eg->mcu.tx_len)
        egret_push_byte(eg, eg->mcu.tx_idx);
    else
        egret_finish_tx(eg);
}

// === The engine's hooks (adb_mcu_ops_t) ========================================

// Send an unsolicited packet (tick/autopoll) iff the bus is idle and the host
// has closed the last session.  A host may drop viaFull for the last byte
// before it drops sysSes, in two writes: an attention byte sent in between
// would be cut off by the sysSes edge that belongs to the packet before.
static bool egret_link_free(void *chip) {
    const egret_t *eg = (const egret_t *)chip;
    return eg->mcu.state == ADB_MCU_IDLE && !(eg->last_pb & PB_SYSSES);
}

// The attention byte goes out at once: the host's ifSR is Egret's to set.
static void egret_present(void *chip) {
    egret_push_byte((egret_t *)chip, 0);
}

// The host never took the attention byte: release xcvrSes.
static void egret_abandon(void *chip) {
    egret_set_xcvr((egret_t *)chip, true);
}

// Egret's own pseudo-commands (the engine answers the rest).
static int egret_pseudo(void *chip, uint8_t cmd, const uint8_t *data, int data_len, int n) {
    egret_t *eg = (egret_t *)chip;
    switch (cmd) {
    case CMD_WR1SECMODE:
        eg->mcu.onesec_enabled = (data_len >= 1) ? (data[0] != 0) : true;
        LOG_OBJ(eg->object, 2, "Wr1SecMode -> 1-sec tick %s", eg->mcu.onesec_enabled ? "on" : "off");
        return n;
    case CMD_EGRETDIAGS:
        eg->mcu.tx[n++] = 0x00; // diagnostics: success
        eg->mcu.tx[n++] = 0x00;
        return n;
    case CMD_RESET:
        eg->mcu.autopoll_enabled = false;
        eg->mcu.onesec_enabled = false;
        adb_mcu_autopoll_drop(&eg->mcu.ap); // a waiting auto-poll packet is asynchronous data: dropped
        return n;
    default:
        return ADB_MCU_NOT_MINE;
    }
}

static const adb_mcu_ops_t egret_mcu_ops = {
    .link_free = egret_link_free,
    .present = egret_present,
    .abandon = egret_abandon,
    .pseudo = egret_pseudo,
};

// === VIA1 transport hooks ===================================================

void egret_pb_in(void *rx, uint8_t level, uint8_t changed) {
    (void)changed;
    egret_via1_pb_input((egret_t *)rx, level);
}

void egret_sr_in(void *rx, uint32_t byte) {
    egret_via1_shift_input((egret_t *)rx, (uint8_t)byte);
}

void egret_via1_shift_input(egret_t *eg, uint8_t byte) {
    adb_mcu_t *m = &eg->mcu;
    if (m->state != ADB_MCU_RECEIVING) {
        // A shift-out while we believe the bus is idle means the host has begun
        // a command without our seeing the sysSes edge yet (early boot, before
        // DDRB is configured); start receiving from this byte.
        m->state = ADB_MCU_RECEIVING;
        m->rx_len = 0;
    }
    if (m->rx_len < ADB_MCU_RX_MAX)
        m->rx[m->rx_len++] = byte;
}

void egret_via1_pb_input(egret_t *eg, uint8_t port_b) {
    uint8_t old = eg->last_pb;
    eg->last_pb = port_b;

    bool sys_old = (old & PB_SYSSES) != 0;
    bool sys_new = (port_b & PB_SYSSES) != 0;
    bool full_old = (old & PB_VIAFULL) != 0;
    bool full_new = (port_b & PB_VIAFULL) != 0;

    bool sys_rise = !sys_old && sys_new;
    bool sys_fall = sys_old && !sys_new;
    bool full_fall = full_old && !full_new;

    switch (eg->mcu.state) {
    case ADB_MCU_IDLE:
        if (sys_rise) {
            // Host is starting a command packet.
            eg->mcu.state = ADB_MCU_RECEIVING;
            eg->mcu.rx_len = 0;
        } else if (sys_fall) {
            // The host closes the session of a packet already sent: the link is free.
            adb_mcu_service(&eg->mcu);
        }
        break;

    case ADB_MCU_RECEIVING:
        // The host negates sysSes to mark the end of the command packet.  This
        // may coincide with a viaFull falling edge (the host clears both bits
        // in one write); the command-complete action takes precedence.
        if (sys_fall)
            adb_mcu_process_command(&eg->mcu);
        break;

    case ADB_MCU_SENDING:
        if (sys_fall) {
            // Host terminated early (open-ended read) or finished the packet.
            egret_finish_tx(eg);
        } else if (sys_rise || full_fall) {
            // Host consumed a byte and is ready for the next one.
            adb_mcu_send_progress(&eg->mcu); // host engaged: cancel the watchdog
            egret_advance_tx(eg);
        }
        break;
    }
}

// A device has new data (adb_data).
void egret_adb_data_in(void *rx, uint32_t word) {
    (void)word;
    adb_mcu_service(&((egret_t *)rx)->mcu);
}

// === Lifecycle ==============================================================

// The checkpointed plain-data prefix, up to the first host pointer
CHECKPOINT_PREFIX(egret_t, xcvr);

egret_t *egret_init(struct adb *adb, struct scheduler *sched) {
    egret_t *eg = (egret_t *)calloc(1, sizeof(*eg));
    if (!eg)
        return NULL;
    // Unconnected until the board connects it (egret.h, Connections)
    eg->xcvr = (line_t){.compute = xcvr_level, .drv = eg};
    eg->xcvr_high = true; // xcvrSes idles high (no session)
    // The transport, its events and the RTC's (unconnected) store; auto-poll
    // and the tick start off.  The self-re-arming tick runs from power-on
    // (egret_life_power_on).
    adb_mcu_init(&eg->mcu, eg, &egret_mcu_ops, &log_gate_egret, adb, sched);

    LOG(2, "Egret init (firmware Egret8)");
    return eg;
}

// Load a saved Egret over one as built.
// The block only: the transceiver-session level is Egret's (`xcvr_high`),
// and VIA1 holds its own copy of the pin in its block.
void egret_load(egret_t *eg, checkpoint_t *cp) {
    checkpoint_load_prefix(cp, eg, egret_t);
    adb_mcu_load(&eg->mcu, cp);
}

void egret_delete(egret_t *eg) {
    if (!eg)
        return;
    adb_mcu_delete(&eg->mcu);
    scheduler_forget_source(eg->mcu.sched, eg);
    adb_detach_bus(eg->mcu.adb); // its node is a child of this one's
    object_destroy(&eg->object);
    free(eg);
}

void egret_checkpoint(egret_t *eg, checkpoint_t *cp) {
    if (!eg || !cp)
        return;
    checkpoint_save_prefix(cp, eg, egret_t);
    adb_mcu_checkpoint(&eg->mcu, cp);
}

// === Configuration / object-model helpers ===================================

line_t *egret_xcvr(egret_t *eg) {
    return &eg->xcvr;
}
pulse_t *egret_sr_out(egret_t *eg) {
    return &eg->sr_out;
}
rtc_store_t *egret_rtc_store(egret_t *eg) {
    return &eg->mcu.rtc;
}
pulse_t *egret_power_off(egret_t *eg) {
    return &eg->mcu.power_off;
}

// === The companion as an object ================================================

// See egret.h.
void egret_host_power_cycle(egret_t *eg) {
    if (!eg)
        return;
    adb_mcu_host_power_cycle(&eg->mcu);
    eg->last_pb = 0; // host idle: no session, no byte pending
    egret_set_xcvr(eg, true); // xcvrSes idles high (no session)
}

// Power-on: Egret stays powered, but the host side of its handshake went
// down (egret_host_power_cycle); the self-re-arming tick runs from power-on
static void egret_life_power_on(void *self) {
    egret_t *eg = self;
    egret_host_power_cycle(eg);
    adb_mcu_power_on(&eg->mcu);
}
// The egret's lifecycle: its block, saved and loaded over it as built.
OBJECT_LIFE_SAVE_LOAD(egret_life, egret_t, egret_checkpoint, egret_load, .power_on = egret_life_power_on);

// The microcontroller's timers (each saved; the engine's, adb_mcu_link.h)
static const event_decl_t egret_events[] = {
    {"adb_talk", true },
    {"resend",   true },
    {"sendto",   true },
    {"tick",     true },
    {NULL,       false}
};

const class_desc_t egret_object_class = {
    .events = egret_events,
    .name = "egret",
    .doc = "Egret (and the towers' Caboose): ADB, the clock, PRAM and soft power over VIA1's shift register",
    .life = &egret_life,
};

struct adb *egret_adb(egret_t *eg) {
    return eg ? eg->mcu.adb : NULL;
}

struct object *egret_attach_object(struct object *node, egret_t *self, struct object *parent) {
    if (!self || !parent || self->object)
        return self ? self->object : NULL;
    self->object = object_claim(node, &egret_object_class, self, "egret", parent);
    adb_mcu_attach(&self->mcu, self->object);
    return self->object;
}
