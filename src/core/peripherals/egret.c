// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// egret.c
// Functional model of the Apple "Egret" companion chip (Macintosh IIsi / LC).
// See egret.h for the public contract and OS/EgretMgr.a + OS/I2C/EgretEqu.h in
// the Apple source mirror for the authoritative host-side protocol.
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
// Response packet layout (RespHeader, EgretEqu.h): [attn][pktType][flags][cmd]
// then any data bytes.  The host discards the attention byte.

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

// === VIA1 port-B handshake pins (EgretEqu.h) ================================

#define PB_XCVRSES (1u << 3) // PB3 xcvrSes — Egret session (host input, active-low)
#define PB_VIAFULL (1u << 4) // PB4 viaFull — host "byte serviced" (host output)
#define PB_SYSSES  (1u << 5) // PB5 sysSes  — host "transaction in progress" (host output)

// Packet types and the ADB response flags are adb_mcu_link.h's (ADB_MCU_*).

// === Pseudo-command codes (EgretEqu.h) ======================================

#define CMD_NOP        0x00 // NopCmd
#define CMD_APOLL      0x01 // APoll       — start/stop ADB autopoll
#define CMD_RD6805     0x02 // Rd6805addr  — read 65C02 address space (open-ended)
#define CMD_RDTIME     0x03 // RdTime      — read RTC (4 data bytes)
#define CMD_RDPRAM     0x07 // RdPram      — read PRAM (open-ended)
#define CMD_WR6805     0x08 // Wr6805Addr  — write 65C02 address space
#define CMD_WRTIME     0x09 // WrTime      — write RTC (4 data bytes)
#define CMD_PWRDOWN    0x0A // PwrDown     — soft power off
#define CMD_WRPRAM     0x0C // WrPram      — write PRAM
#define CMD_WRDFAC     0x0E // WrDFAC      — write audio DFAC gain (accept-and-log)
#define CMD_EGRETDIAGS 0x0F // Egretdiags  — diagnostics (always succeed)
#define CMD_RESET      0x11 // ResetEgret  — cold reset
#define CMD_SETAUTOP   0x14 // SetAutopoll — set autopoll rate (ms)
#define CMD_RDAUTOP    0x16 // RdAutoRate  — read autopoll rate (ms)
#define CMD_WR1SECMODE 0x1B // Wr1SecMode  — 1-second-interrupt mode

// Auto-poll cadence (~11 ms matches the real Egret / VIA-path poll).
// 1-second tick cadence.
#define EGRET_TICK_NS 1000000000.0

// Give up on a host that never takes the attention byte.  Without this the
// transport sits in EG_SENDING for the rest of the run, and since
// egret_try_unsolicited is nothing but `state == EG_IDLE`, the 1-second tick
// and ADB autopoll both stop: no clock, no keyboard, no mouse.
//
// Cuda's equivalent is 20 ms, bounded from both sides by measurement on CUDA
// guests -- AIX's 5.4 ms Talk-R3 turnaround below, MkLinux's OF-to-68k
// hand-off above -- and neither of those hosts runs on an Egret machine, so
// neither bound transfers.  What matters here is the slowest legitimate
// attention-to-engagement latency an Egret guest produces.  Measured, by
// timing egret_begin_send to the first port-B edge in EG_SENDING across
// every row of suite-iisi and suite-quadra (2026-09-21):
//
//   IIsi   (6.0.8, 7.0.1, 7.1 + ADB keyboard, 7.5)   worst 969 us, mean 257 us
//   Q900   (7.5 HD, 7.6 floppy)                      worst 435 us, mean 328 us
//
// So 20 ms is 20x the worst observed turnaround, and there is no known
// Egret-side hand-off bounding it from above the way MkLinux bounds Cuda's.
// Keeping Cuda's number is therefore a measured choice here, not an
// inherited one -- and it keeps the two watchdogs identical for the
// consolidation that follows.
#define EGRET_SEND_ABANDON_NS 20000000.0

// Delay before re-presenting a reaped response, mirroring Cuda's: long
// enough to clear the host's driver-install window, so the watchdog above
// does not simply reap it a second time.
#define EGRET_RESEND_DELAY_NS 2000000.0

// Transfer state.
typedef enum {
    EG_IDLE = 0, // bus idle, ready to receive a command or initiate a packet
    EG_RECEIVING, // host is shifting a command packet to us
    EG_SENDING, // we are shifting a response/unsolicited packet to the host
} eg_state_t;

#define EG_RX_MAX 24 // command bytes the host can send in one packet
#define EG_TX_MAX 264 // response bytes (4 header + up to 256 PRAM/ADB data)

struct egret {
    // --- plain data (checkpointed up to the first pointer field) ---
    eg_state_t state;

    uint8_t rx_buf[EG_RX_MAX]; // command bytes accumulated from the host
    int rx_len;

    uint8_t tx_buf[EG_TX_MAX]; // response bytes queued for the host
    int tx_len;
    int tx_idx; // index of the byte most recently pushed to the SR

    uint8_t last_pb; // last VIA1 port-B output seen (for edge detection)
    bool xcvr_high; // current level we drive on xcvrSes (PB3); true = idle/done

    bool autopoll_enabled; // ADB auto-poll active
    bool onesec_enabled; // 1-second tick active

    // A response whose ATTENTION byte the host never takes is abandoned
    // after EGRET_SEND_ABANDON_NS.  Named as on the Cuda side, which runs
    // the same protocol behind the same Apple host driver (EgretMgr.a
    // serves both), so a future Egret/Cuda consolidation has two watchdogs
    // of one shape to merge rather than two designs to reconcile.
    bool send_timeout_pending;
    // A response the watchdog reaped unclaimed is RE-PRESENTED once the bus
    // settles.  The reap resets the TRANSPORT; the firmware's output queue
    // still holds the packet, and an autopoll reply's ADB data was consumed
    // from the device queue when the packet was built, so dropping it loses
    // real input.  Cuda's flag also serves its sync-abort path; Egret's
    // protocol has no sync, so that half does not carry over.
    bool resend_pending;
    // The auto-poll packet waiting for the link to the host, built when an
    // ADB Talk completes (egret_adb_service), and the Talk's state; then the
    // host's poll period in ms (0: default).
    adb_mcu_autopoll_t ap;
    uint8_t autopoll_ms;

    // --- connections and pointers (not checkpointed) ---
    // To the host's VIA1: xcvrSes on PB3 (a computed line: xcvr_high) and
    // each byte clocked into its shift register.  The clock and PRAM it keeps
    // (the RTC's store), and the soft-power-off request (a pulse).
    line_t xcvr;
    pulse_t sr_out;
    rtc_store_t rtc;
    pulse_t power_off;
    struct adb *adb;
    struct scheduler *sched;
    sched_event_t ev_tick, ev_adb_talk, ev_sendto, ev_resend; // its event types (scheduler handles)
    struct object *object; // machine.egret, once attached
};

// Forward declarations.
static void egret_tick_event(void *source, uint64_t data);
static void egret_adb_talk_event(void *source, uint64_t data);
static void egret_adb_service(struct egret *eg);
static void egret_send_timeout_event(void *source, uint64_t data);
static void egret_resend_event(void *source, uint64_t data);
static bool egret_present_parked_autopoll(egret_t *eg);
static bool egret_try_unsolicited(egret_t *eg);

// === xcvrSes / SR helpers ===================================================

// Drive the xcvrSes (PB3) input level the host sees.  Active-low: high = idle.
static void egret_set_xcvr(egret_t *eg, bool high) {
    eg->xcvr_high = high;
    line_notify(&eg->xcvr); // port B, pin 3
}

static bool xcvr_level(void *drv) {
    return ((egret_t *)drv)->xcvr_high;
}

// Push the tx_buf byte at `idx` into the host's SR, dropping xcvrSes low while
// bytes remain and raising it on the final byte (so the host's per-byte
// "is Egret done?" check terminates the packet).
static void egret_push_byte(egret_t *eg, int idx) {
    bool last = (idx == eg->tx_len - 1);
    egret_set_xcvr(eg, last); // high on the last byte, low otherwise
    pulse_fire(&eg->sr_out, eg->tx_buf[idx]);
}

// Cancel the abandonment watchdog: the host engaged with the response.
static void egret_send_progress(egret_t *eg) {
    if (!eg->send_timeout_pending)
        return;
    eg->send_timeout_pending = false;
    remove_event(eg->sched, eg->ev_sendto);
}

// Finish a send: return to idle with xcvrSes released high.
static void egret_finish_tx(egret_t *eg) {
    egret_send_progress(eg); // the only exit from EG_SENDING
    eg->state = EG_IDLE;
    egret_set_xcvr(eg, true);
    egret_adb_service(eg); // the link to the host is free
}

// Advance to and push the next response byte, or finish if none remain.
static void egret_advance_tx(egret_t *eg) {
    eg->tx_idx++;
    if (eg->tx_idx < eg->tx_len)
        egret_push_byte(eg, eg->tx_idx);
    else
        egret_finish_tx(eg);
}

// === Response construction ==================================================

// Begin sending a freshly-built response (tx_buf/tx_len already populated):
// push the attention byte and enter the SENDING state.
static void egret_begin_send(egret_t *eg) {
    eg->state = EG_SENDING;
    eg->tx_idx = 0;
    egret_push_byte(eg, 0);
    // See EGRET_SEND_ABANDON_NS; any transport progress cancels this.
    eg->send_timeout_pending = true;
    remove_event(eg->sched, eg->ev_sendto);
    scheduler_new_cpu_event(eg->sched, eg->ev_sendto, 0, 0, (uint64_t)EGRET_SEND_ABANDON_NS);
}

// The host never took the attention byte: return the transport to idle, as
// the firmware's own transaction timeout does.  The response itself is NOT
// thrown away -- a tick aside.  A host that is merely busy must still get
// its data, and an autopoll packet's ADB data left the device queue when
// the packet was built, so dropping it loses a keystroke or a mouse move
// outright.  So: reap the transport, park the packet, re-present it once
// the bus settles.
static void egret_send_timeout_event(void *source, uint64_t data) {
    (void)data;
    egret_t *eg = (egret_t *)source;
    if (!eg->send_timeout_pending)
        return;
    eg->send_timeout_pending = false;
    if (eg->state != EG_SENDING || eg->tx_idx != 0)
        return;
    eg->state = EG_IDLE;
    egret_set_xcvr(eg, true);
    if (eg->tx_buf[1] == ADB_MCU_PKT_TICK) {
        LOG_OBJ(eg->object, 1, "tick unclaimed by host - transport reset to idle, tick dropped");
        return;
    }
    if (eg->tx_buf[1] == ADB_MCU_PKT_ADB && (eg->tx_buf[2] & ADB_MCU_FLAG_AUTOPOLL) &&
        eg->tx_len <= (int)sizeof(eg->ap.pkt)) {
        // An auto-poll packet goes back to `ap`, out of tx_buf: left there,
        // the next packet built in tx_buf -- a command reply, a tick -- would
        // overwrite it and the ADB data in it would be lost
        LOG_OBJ(eg->object, 1, "autopoll packet unclaimed by host - transport reset to idle, parked ahead of new data");
        memcpy(eg->ap.pkt, eg->tx_buf, (size_t)eg->tx_len);
        eg->ap.len = eg->tx_len;
    } else {
        LOG_OBJ(eg->object, 1, "response unclaimed by host - transport reset to idle, parked for re-presentation");
        eg->resend_pending = true;
    }
    remove_event(eg->sched, eg->ev_resend);
    scheduler_new_cpu_event(eg->sched, eg->ev_resend, 0, 0, (uint64_t)EGRET_RESEND_DELAY_NS);
}

// Re-present a reaped response once the bus has settled: raise xcvrSes and
// clock the attention byte again.  A command the host started in the
// meantime supersedes the stale reply (egret_process_command clears the
// flag), and so does a later reap of a different packet.
static void egret_resend_event(void *source, uint64_t data) {
    (void)data;
    egret_t *eg = (egret_t *)source;
    if (!eg->resend_pending) {
        if (egret_try_unsolicited(eg))
            egret_present_parked_autopoll(eg);
        return;
    }
    eg->resend_pending = false;
    // Every parkable packet carries the 4-byte RespHeader; the 2-byte tick
    // is the one packet that is dropped rather than parked.  Same guard as
    // Cuda's, for the same reason.
    if (eg->state != EG_IDLE || eg->tx_len < 4)
        return; // the host moved on
    LOG_OBJ(eg->object, 2, "re-presenting the parked response (%d bytes)", eg->tx_len);
    egret_begin_send(eg);
    // No abandonment watchdog on a re-presented reply: the host is
    // mid-driver-install with interrupts masked -- which is WHY it missed
    // the first presentation -- and the reply must survive until the
    // unmask.  A later command still clears it.
    egret_send_progress(eg);
}

// Process a completed ADB command packet (rx = [adbPkt, adbCmd, listen...]):
// run it against the ADB device state machine and build the reply packet.
static void egret_process_adb(egret_t *eg) {
    bool replied;
    int out_len;
    eg->tx_len = adb_mcu_adb_reply(eg->adb, eg->rx_buf, eg->rx_len, eg->tx_buf, EG_TX_MAX, &replied, &out_len);
    LOG_OBJ(eg->object, 3, "ADB cmd $%02X -> %d bytes%s", eg->tx_buf[3], out_len, replied ? "" : " (no device)");
    egret_begin_send(eg);
}

// Process a completed pseudo-command packet (rx = [pseudoPkt, cmd, data...]).
static void egret_process_pseudo(egret_t *eg) {
    uint8_t cmd = (eg->rx_len >= 2) ? eg->rx_buf[1] : CMD_NOP;
    const uint8_t *data = &eg->rx_buf[2];
    int data_len = eg->rx_len - 2;
    if (data_len < 0)
        data_len = 0;

    int n = adb_mcu_put_header(eg->tx_buf, ADB_MCU_PKT_PSEUDO, 0, cmd);

    switch (cmd) {
    case CMD_RDTIME: {
        uint32_t secs = eg->rtc.ops->get_seconds(eg->rtc.peer);
        eg->tx_buf[n++] = (uint8_t)(secs >> 24);
        eg->tx_buf[n++] = (uint8_t)(secs >> 16);
        eg->tx_buf[n++] = (uint8_t)(secs >> 8);
        eg->tx_buf[n++] = (uint8_t)secs;
        break;
    }
    case CMD_WRTIME:
        if (data_len >= 4) {
            uint32_t secs = RD_BE32(data);
            eg->rtc.ops->set_seconds(eg->rtc.peer, secs);
        }
        break;
    case CMD_RD6805: {
        // Rd6805addr addr.W: read the Egret companion's 65C02 address space.
        // Erickson/Elsie (IIsi/LC) keep the 256 bytes of parameter RAM inside
        // the 65C02 at addresses $100-$1FF rather than in a separate RTC chip,
        // so the ROM's _ReadXPRam issues Read6805 (not ReadPRAM): a read of
        // $1xx returns PRAM byte $xx.  Open-ended, like RdPram — the host stops
        // us via the sysSes handshake once it has enough bytes.
        uint16_t addr = (data_len >= 2) ? RD_BE16(data) : 0;
        for (int i = 0; i < 256 && n < EG_TX_MAX; i++) {
            uint16_t a = (uint16_t)(addr + i);
            eg->tx_buf[n++] = (a >= 0x100 && a <= 0x1FF) ? eg->rtc.ops->pram_read(eg->rtc.peer, (uint8_t)a) : 0;
        }
        break;
    }
    case CMD_RDPRAM: {
        // RdPram addr.W: stream PRAM bytes from `addr`; the host stops us via
        // the open-ended handshake (sysSes falling) once it has enough.
        uint16_t addr = (data_len >= 2) ? RD_BE16(data) : 0;
        for (int i = 0; i < 256 && n < EG_TX_MAX; i++)
            eg->tx_buf[n++] = eg->rtc.ops->pram_read(eg->rtc.peer, (uint8_t)(addr + i));
        break;
    }
    case CMD_WR6805: {
        // Wr6805Addr addr.W data...: write the 65C02 address space; only the
        // PRAM window ($100-$1FF) is backed by storage (see CMD_RD6805).
        if (data_len >= 2) {
            uint16_t addr = RD_BE16(data);
            for (int i = 2; i < data_len; i++) {
                uint16_t a = (uint16_t)(addr + (i - 2));
                if (a >= 0x100 && a <= 0x1FF)
                    eg->rtc.ops->pram_write(eg->rtc.peer, (uint8_t)a, data[i]);
            }
        }
        break;
    }
    case CMD_WRPRAM: {
        // WrPram addr.W data...: write the supplied bytes into PRAM.
        if (data_len >= 2) {
            uint16_t addr = RD_BE16(data);
            for (int i = 2; i < data_len; i++)
                eg->rtc.ops->pram_write(eg->rtc.peer, (uint8_t)(addr + (i - 2)), data[i]);
        }
        break;
    }
    case CMD_APOLL:
        eg->autopoll_enabled = (data_len >= 1) ? (data[0] != 0) : true;
        LOG_OBJ(eg->object, 2, "APoll -> autopoll %s", eg->autopoll_enabled ? "on" : "off");
        egret_adb_service(eg); // data that arrived while it was off
        break;
    case CMD_SETAUTOP:
        // Setting an autopoll rate implies autopoll is wanted.
        eg->autopoll_enabled = true;
        if (data_len >= 1)
            eg->autopoll_ms = data[0];
        egret_adb_service(eg);
        break;
    case CMD_RDAUTOP:
        eg->tx_buf[n++] = eg->autopoll_ms ? eg->autopoll_ms : (uint8_t)(ADB_POLL_PERIOD_NS / 1000000);
        break;
    case CMD_WR1SECMODE:
        eg->onesec_enabled = (data_len >= 1) ? (data[0] != 0) : true;
        LOG_OBJ(eg->object, 2, "Wr1SecMode -> 1-sec tick %s", eg->onesec_enabled ? "on" : "off");
        break;
    case CMD_PWRDOWN:
        LOG_OBJ(eg->object, 2, "Egret PwrDown");
        pulse_fire(&eg->power_off, 0);
        break;
    case CMD_EGRETDIAGS:
        eg->tx_buf[n++] = 0x00; // diagnostics: success
        eg->tx_buf[n++] = 0x00;
        break;
    case CMD_RESET:
        eg->autopoll_enabled = false;
        eg->onesec_enabled = false;
        eg->ap.len = 0; // a waiting auto-poll packet is asynchronous data: dropped
        break;
    case CMD_WRDFAC:
    case CMD_NOP:
    default:
        // Accept-and-log: header-only acknowledgement.
        break;
    }
    eg->tx_len = n;
    egret_begin_send(eg);
}

// Dispatch a completed command packet by its packet-type byte.
static void egret_process_command(egret_t *eg) {
    eg->resend_pending = false; // a new command supersedes a stale reply
    uint8_t pkt_type = (eg->rx_len >= 1) ? eg->rx_buf[0] : ADB_MCU_PKT_PSEUDO;
    LOG_OBJ(eg->object, 3, "command pkt type=$%02X len=%d", pkt_type, eg->rx_len);
    switch (pkt_type) {
    case ADB_MCU_PKT_ADB:
        egret_process_adb(eg);
        break;
    case ADB_MCU_PKT_PSEUDO:
        egret_process_pseudo(eg);
        break;
    default:
        // Unknown packet type: acknowledge with a header-only pseudo response
        // so the host's reader does not hang.
        eg->tx_len = adb_mcu_put_header(eg->tx_buf, ADB_MCU_PKT_PSEUDO, 0, (eg->rx_len >= 2) ? eg->rx_buf[1] : 0);
        egret_begin_send(eg);
        break;
    }
}

// === VIA1 transport hooks ===================================================

void egret_pb_in(void *rx, uint8_t level, uint8_t changed) {
    (void)changed;
    egret_via1_pb_input((egret_t *)rx, level);
}

void egret_sr_in(void *rx, uint32_t byte) {
    egret_via1_shift_input((egret_t *)rx, (uint8_t)byte);
}

void egret_via1_shift_input(egret_t *eg, uint8_t byte) {
    if (eg->state != EG_RECEIVING) {
        // A shift-out while we believe the bus is idle means the host has begun
        // a command without our seeing the sysSes edge yet (early boot, before
        // DDRB is configured); start receiving from this byte.
        eg->state = EG_RECEIVING;
        eg->rx_len = 0;
    }
    if (eg->rx_len < EG_RX_MAX)
        eg->rx_buf[eg->rx_len++] = byte;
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

    switch (eg->state) {
    case EG_IDLE:
        if (sys_rise) {
            // Host is starting a command packet.
            eg->state = EG_RECEIVING;
            eg->rx_len = 0;
        }
        break;

    case EG_RECEIVING:
        // The host negates sysSes to mark the end of the command packet.  This
        // may coincide with a viaFull falling edge (the host clears both bits
        // in one write); the command-complete action takes precedence.
        if (sys_fall)
            egret_process_command(eg);
        break;

    case EG_SENDING:
        if (sys_fall) {
            // Host terminated early (open-ended read) or finished the packet.
            egret_finish_tx(eg);
        } else if (sys_rise || full_fall) {
            // Host consumed a byte and is ready for the next one.
            egret_send_progress(eg); // host engaged: cancel the watchdog
            egret_advance_tx(eg);
        }
        break;
    }
}

// === Autonomous tick + autopoll =============================================

// Send an unsolicited packet (tick/autopoll) iff the bus is idle.  Returns
// false if Egret is mid-transfer and the caller should retry next cycle.
static bool egret_try_unsolicited(egret_t *eg) {
    return eg->state == EG_IDLE;
}

// Send the auto-poll packet waiting in `ap` (see egret_adb_service).
static bool egret_present_parked_autopoll(egret_t *eg) {
    if (!eg->ap.len)
        return false;
    memcpy(eg->tx_buf, eg->ap.pkt, (size_t)eg->ap.len);
    eg->tx_len = eg->ap.len;
    eg->ap.len = 0;
    LOG_OBJ(eg->object, 3, "sending the auto-poll packet (%d bytes)", eg->tx_len);
    egret_begin_send(eg);
    return true;
}

// 1-second tick: deliver a 2-byte [attn, tickPkt] packet that drives the OS
// one-second timer (the job VIA1 CA2 does on classic-ADB machines).  It
// yields to a parked auto-poll packet, and to a reaped reply waiting for its
// re-presentation (which tx_buf still holds).
static void egret_tick_event(void *source, uint64_t data) {
    (void)data;
    egret_t *eg = (egret_t *)source;
    if (eg->onesec_enabled && egret_try_unsolicited(eg) && !eg->resend_pending && !egret_present_parked_autopoll(eg)) {
        eg->tx_buf[0] = 0x00; // attention
        eg->tx_buf[1] = ADB_MCU_PKT_TICK;
        eg->tx_len = 2;
        egret_begin_send(eg);
    }
    scheduler_new_cpu_event(eg->sched, eg->ev_tick, 0, 0, (uint64_t)EGRET_TICK_NS);
}

// ADB auto-poll, as the host sees it (adb.h, and Cuda's cuda_adb_service):
// while auto-poll is on and a device has data, Egret runs a Talk R0 -- at
// once on a quiet bus, else a poll period after the last -- and when it
// completes, the reply becomes an unsolicited adbPkt with the EgAutoPoll flag
// set, which waits in `ap` until the link to the host is free.  One packet
// at a time; nothing runs on a quiet bus.
//
// Called whenever one of those conditions may have changed: a device got
// data (egret_adb_data), the host turned auto-poll on, a Talk completed, or
// the link went free (egret_finish_tx).
static void egret_adb_service(egret_t *eg) {
    if (eg->ap.len) {
        // A reaped reply waiting to be re-presented goes first; a busy link
        // leaves the packet waiting for the next call (Egret retries).
        if (egret_try_unsolicited(eg) && !eg->resend_pending)
            egret_present_parked_autopoll(eg);
        return;
    }
    adb_mcu_autopoll_arm(&eg->ap, eg->autopoll_enabled, eg->adb, eg->sched, eg->autopoll_ms, eg->ev_adb_talk);
}

// The auto-poll Talk has completed: the reply is Egret's to pass on.
static void egret_adb_talk_event(void *source, uint64_t data) {
    (void)data;
    egret_t *eg = (egret_t *)source;
    if (adb_mcu_autopoll_collect(&eg->ap, eg->autopoll_enabled, eg->adb))
        egret_adb_service(eg);
}

// A device has new data (adb_data).
void egret_adb_data_in(void *rx, uint32_t word) {
    (void)word;
    egret_adb_service((egret_t *)rx);
}

// === Lifecycle ==============================================================

// The checkpointed plain-data prefix, up to the first host pointer
CHECKPOINT_PREFIX(egret_t, xcvr);

// The clock store's unconnected default (rtc.h): zero, writes dropped
static uint32_t none_get_seconds(void *peer) {
    (void)peer;
    return 0;
}
static void none_set_seconds(void *peer, uint32_t s) {
    (void)peer;
    (void)s;
}
static uint8_t none_pram_read(void *peer, uint8_t addr) {
    (void)peer;
    (void)addr;
    return 0;
}
static void none_pram_write(void *peer, uint8_t addr, uint8_t value) {
    (void)peer;
    (void)addr;
    (void)value;
}
static const rtc_store_ops_t rtc_store_none = {.get_seconds = none_get_seconds,
                                               .set_seconds = none_set_seconds,
                                               .pram_read = none_pram_read,
                                               .pram_write = none_pram_write};

egret_t *egret_init(struct adb *adb, struct scheduler *sched) {
    egret_t *eg = (egret_t *)calloc(1, sizeof(*eg));
    if (!eg)
        return NULL;
    // Unconnected until the board connects it (egret.h, Connections)
    eg->xcvr = (line_t){.compute = xcvr_level, .drv = eg};
    eg->rtc = (rtc_store_t){.ops = &rtc_store_none};
    eg->adb = adb;
    eg->sched = sched;
    eg->state = EG_IDLE;
    eg->xcvr_high = true; // xcvrSes idles high (no session)
    // Auto-poll and the 1-second tick both start OFF: a real Egret does not
    // generate unsolicited traffic until the host's ADB manager / 1-sec setup
    // enables it (via the APoll / Wr1SecMode pseudo-commands).  Generating SR
    // interrupts before the OS has installed its interrupt vectors — e.g.
    // during the ROM's destructive RAM test, which transiently XORs the vector
    // table — would derail the CPU through a corrupted Level-1 vector.
    eg->autopoll_enabled = false;

    // Register checkpointable event types, then arm the tick timer.
    if (eg->sched) {
        eg->ev_tick = scheduler_new_event_type(eg->sched, eg, "tick", &egret_tick_event);
        eg->ev_adb_talk = scheduler_new_event_type(eg->sched, eg, "adb_talk", &egret_adb_talk_event);
        eg->ev_sendto = scheduler_new_event_type(eg->sched, eg, "sendto", &egret_send_timeout_event);
        eg->ev_resend = scheduler_new_event_type(eg->sched, eg, "resend", &egret_resend_event);
        // The self-re-arming tick runs from power-on (egret_life_power_on)
    }

    LOG(2, "Egret init (firmware Egret8)");
    return eg;
}

// Load a saved Egret over one as built.
// The block only: the transceiver-session level is Egret's (`xcvr_high`),
// and VIA1 holds its own copy of the pin in its block.
void egret_load(egret_t *eg, checkpoint_t *cp) {
    checkpoint_load_prefix(cp, eg, egret_t);
}

void egret_delete(egret_t *eg) {
    if (!eg)
        return;
    scheduler_forget_source(eg->sched, eg);
    adb_detach_bus(eg->adb); // its node is a child of this one's
    object_destroy(&eg->object);
    free(eg);
}

void egret_checkpoint(egret_t *eg, checkpoint_t *cp) {
    if (!eg || !cp)
        return;
    checkpoint_save_prefix(cp, eg, egret_t);
}

// === Configuration / object-model helpers ===================================

line_t *egret_xcvr(egret_t *eg) {
    return &eg->xcvr;
}
pulse_t *egret_sr_out(egret_t *eg) {
    return &eg->sr_out;
}
rtc_store_t *egret_rtc_store(egret_t *eg) {
    return &eg->rtc;
}
pulse_t *egret_power_off(egret_t *eg) {
    return &eg->power_off;
}

// === The companion as an object ================================================

// The egret's lifecycle: its block, saved and loaded over it as built.
static void egret_life_save(void *self, checkpoint_t *cp) {
    egret_checkpoint((egret_t *)self, cp);
}
static void egret_life_load(void *self, checkpoint_t *cp) {
    egret_load((egret_t *)self, cp);
}
// See egret.h.  The periodic tick and autopoll events stay armed: they test
// the enable flags cleared here, exactly as after egret_init.
void egret_host_power_cycle(egret_t *eg) {
    if (!eg)
        return;
    if (eg->sched) {
        remove_event(eg->sched, eg->ev_sendto);
        remove_event(eg->sched, eg->ev_resend);
        remove_event(eg->sched, eg->ev_adb_talk);
    }
    eg->ap.talk_pending = false;
    eg->ap.len = 0;
    eg->state = EG_IDLE;
    eg->rx_len = 0;
    eg->tx_len = 0;
    eg->tx_idx = 0;
    eg->send_timeout_pending = false;
    eg->resend_pending = false;
    eg->autopoll_enabled = false;
    eg->onesec_enabled = false;
    eg->last_pb = 0; // host idle: no session, no byte pending
    egret_set_xcvr(eg, true); // xcvrSes idles high (no session)
}

// Power-on: Egret stays powered, but the host side of its handshake went
// down (egret_host_power_cycle); the self-re-arming tick runs from power-on,
// and a power cycle leaves the running one alone (a restored machine's is the
// checkpoint's)
static void egret_life_power_on(void *self) {
    egret_t *eg = self;
    egret_host_power_cycle(eg);
    if (eg->sched && !has_event(eg->sched, eg->ev_tick))
        scheduler_new_cpu_event(eg->sched, eg->ev_tick, 0, 0, (uint64_t)EGRET_TICK_NS);
}
static const object_life_t egret_life = {
    .save = egret_life_save, .load = egret_life_load, .power_on = egret_life_power_on};

// The microcontroller's timers (each saved)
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
    return eg ? eg->adb : NULL;
}

struct object *egret_attach_object(egret_t *self, struct object *parent) {
    if (!self || !parent || self->object)
        return self ? self->object : NULL;
    self->object = object_claim(&egret_object_class, self, "egret", parent);
    return self->object;
}
