// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// adb_transceiver.c
// The VIA-side ADB transceiver (adb_transceiver.h): the chip of the SE, the
// SE/30, the Mac II family and the VIA Quadras that sits between VIA1 and the
// bus.  It hears each byte the OS shifts out (a command or Listen data) and
// each port-B write (the ST0/ST1 state lines, bits 5:4); it answers through
// the host link into VIA1's shift register and the vADBInt line on port B
// bit 3, and runs the bus (adb.h) as every other transceiver does.
//
// Its own file, not a family's: four machine families (glue, mdu, mcu, memc)
// and the BBU compacts carry the same chip, and it is a peripheral like
// Egret and Cuda, which have theirs.

#include "adb_transceiver.h"

#include "checkpoint.h"
#include "log.h"
#include "object.h"
#include "scheduler.h"

#include <stdlib.h>
#include <string.h>

LOG_CLASS(adb_transceiver);

// Delay (nanoseconds) before signalling shift-register completion after the OS
// writes a command or Listen byte.  On real hardware the ADB transceiver clocks
// 8 bits at ~38 µs each (~300 µs total).  We use a generous 800 µs to match the
// approximate ADB attention-plus-command duration, ensuring the ROM's VBL handler
// (which enables nested interrupts) has time to finish setting up ADB state
// machine callback pointers before the completion interrupt fires (BUG-003).
#define ADB_SHIFT_DELAY ((uint64_t)800 * 1000)

// Delay (nanoseconds) before delivering the next reply byte via the VIA shift
// register.  On real hardware the ADB transceiver completes a full command–
// response cycle in ~3 ms (800 µs attention + 800 µs command + stop-to-start
// time + 800 µs response data).  We use 2.64 ms to match the deferred-delivery
// timing in keyboard.c (RX_TO_TX_DELAY = 330 * 8 * 1000 ns).  The delay must
// be long enough for the ROM's VBL handler (which enables interrupts mid-flight)
// to finish setting up the ADB state machine callback pointers before the next
// SR interrupt fires.
#define ADB_BYTE_DELAY (330 * 8 * 1000)

// VIA1 port B bit assignments for ADB signalling
#define ADB_INT_PIN 3 // vADBInt: active-low SRQ/end-of-transfer (bit 3)
#define ADB_ST0_BIT 4 // ST0: ADB state bit 0 (bit 4)
#define ADB_ST1_BIT 5 // ST1: ADB state bit 1 (bit 5)

// ADB transaction state values (ST1:ST0)
#define ADB_STATE_CMD  0 // Command phase: OS writes command byte to SR
#define ADB_STATE_EVEN 1 // Even data byte
#define ADB_STATE_ODD  2 // Odd data byte
#define ADB_STATE_IDLE 3 // Idle; transceiver may auto-poll every ~11 ms

// ADB command type codes (bits 3-2 of command byte)
#define CMD_TYPE_SENDRESET 0x00
#define CMD_TYPE_LISTEN    0x02
#define CMD_TYPE_TALK      0x03

// The mouse's power-on address: where the transceiver's idle poll points
// after a bus reset
#define MOUSE_DEFAULT_ADDR 3

// The transceiver's state; plain data first, so the checkpoint boundary at
// offsetof(adb_xcvr_t, host) covers it
struct adb_xcvr {
    // === Plain data (checkpointed via memcpy up to the `host` link) ===

    // Current VIA transaction state (0-3), extracted from port B bits 5:4
    int state;

    // Reply buffer for the current Talk command (8 bytes: an ADB register's
    // most; the extended mouse sends 4, its Register 1 record 8)
    uint8_t reply_buf[8]; // bytes to deliver to the OS
    int reply_len; // valid bytes in reply_buf (0 = no device)
    int reply_index; // index of next byte to deliver

    // Listen accumulation: the OS shifts out data bytes for a Listen command
    bool listen_active; // true while expecting Listen data via the shift register
    uint8_t listen_buf[2]; // accumulated data bytes from the OS
    int listen_index; // how many Listen data bytes have been received
    uint8_t listen_cmd; // the Listen command the bytes are for

    // Set after the end-of-transfer dummy byte is delivered; cleared when
    // a new command is decoded.  Prevents the EVEN/ODD handler from scheduling
    // spurious deliveries during the ROM's data replay phase (BUG-006d).
    bool dummy_sent;

    // Address of the last Talk R0 target device; used by the auto-poll mechanism
    // to repeat the last command while in idle state, matching the real ADB
    // transceiver's behaviour.
    uint8_t last_poll_addr;

    // Whether the host's most recent command was a Talk R0.  Only then is
    // there a command for the idle transceiver to repeat: after a Listen (an
    // LED update, an address move), a Flush or a Talk R1-R3, a device with
    // data shows as a Service Request and the host polls for it.  Linux 2.2's
    // Mac II ADB driver files every idle-poll reply under the last command it
    // sent; a keyboard report delivered after its Listen R2 came back tagged
    // as register 2 and the key-down was dropped.
    bool last_cmd_talk_r0;

    // The VIA-side transceiver's idle Talk: when the last one started (paces
    // the next, adb_poll_wait_ns) and whether one is scheduled.
    double idle_talk_start_ns;
    bool idle_talk_pending;

    // Shadow of the last VIA1 port-B output, for the ST-transition filter in
    // adb_port_b_output.  It lived in four machine-state structs -- se30_t,
    // iicx/iix, iici and q700 -- each with its own copy of the filter and,
    // in three of the four, no comment saying what the filter was for.  None
    // of those copies was checkpointed: all three initialisers set it to
    // $30 at machine init and a restore simply got $30 back, whatever the
    // VIA's actual ORB was.  Here it rides in adb_t's plain-data block and
    // round-trips exactly.
    uint8_t last_port_b;

    // === Connections and pointers last (not checkpointed) ===
    // The link to VIA1's shift register (unconnected until the board connects
    // it) and the vADBInt line (PB3, driven on every phase).
    via_sr_link_t host;
    line_t int_line;
    adb_t *adb; // the bus it drives (not owned)
    struct scheduler *scheduler;
    sched_event_t ev_deliver, ev_shift_done, ev_idle_talk; // its event types (scheduler handles)
    struct object *object; // its node, once attached
};

static void adb_deliver_next_byte(adb_xcvr_t *x);
static void adb_deliver_next_byte_deferred(void *source, uint64_t data);
static void adb_shift_complete_deferred(void *source, uint64_t data);
static void adb_idle_talk_event(void *source, uint64_t data);

// Drives the vADBInt line on VIA1 port B bit 3: high = idle/continue, low = SRQ/done.
static void set_adb_int(adb_xcvr_t *x, bool high) {
    line_drive(&x->int_line, high);
}

// Extracts the ADB state (ST1:ST0) from a VIA1 port B output value
static int extract_state(uint8_t port_b_val) {
    // ST0 is bit 4, ST1 is bit 5; together they form a 2-bit state index
    return (port_b_val >> ADB_ST0_BIT) & 0x03;
}

// The host shifted a command byte out: put it on the bus, and keep what the
// transceiver itself needs of it -- the Talk R0 it repeats while idle, and
// where a Listen's data bytes go
static void xcvr_decode_command(adb_xcvr_t *x, uint8_t cmd) {
    uint8_t type = (cmd >> 2) & 0x03;
    uint8_t reg = cmd & 0x03;

    // Only a Talk R0 is repeated by the idle transceiver (see last_cmd_talk_r0)
    x->last_cmd_talk_r0 = (type == CMD_TYPE_TALK && reg == 0);

    // Clear any previous reply and listen state before processing the new command
    x->reply_len = 0;
    x->reply_index = 0;
    x->dummy_sent = false;

    if (type == CMD_TYPE_SENDRESET && reg != 1) {
        // SendReset ($X0, and the reserved $X2/$X3 the bus takes as one):
        // every device goes home, and the idle poll with them
        x->last_poll_addr = MOUSE_DEFAULT_ADDR;
    } else if (type == CMD_TYPE_LISTEN) {
        // Arm the Listen accumulator; the next shifted bytes fill listen_buf
        x->listen_active = true;
        x->listen_index = 0;
        x->listen_cmd = cmd;
    } else if (type == CMD_TYPE_TALK && reg == 0) {
        // Track the last Talk R0 target for auto-poll (the transceiver repeats it)
        x->last_poll_addr = (cmd >> 4) & 0x0F;
    }
    x->reply_len = adb_command(x->adb, cmd, x->reply_buf);
}

// Delivers the next byte from the reply buffer via the VIA shift register.
// Keeps vADBInt high while bytes remain; pulls it low on the final dummy cycle
// so the OS recognises end-of-transfer and exits its fetch loop.
static void adb_deliver_next_byte(adb_xcvr_t *x) {
    if (x->reply_index < x->reply_len) {
        // Real reply byte: keep vADBInt HIGH (deasserted) so the ROM's fetch
        // loop continues.  The ROM's FDBShiftInt entry does BTST #3 on port B
        // before jumping to the resume handler; bit3=HIGH (Z=0) means "no SRQ,
        // normal data", while bit3=LOW (Z=1) signals SRQ/end-of-transfer.
        uint8_t byte = x->reply_buf[x->reply_index++];
        adb_reply_taken(x->adb); // the host is fetching the reply: its device data is taken
        LOG_OBJ(x->object, 4, "adb_deliver_next_byte: byte[%d]=0x%02X (%d remaining)", x->reply_index - 1, byte,
                x->reply_len - x->reply_index);
        set_adb_int(x, true); // bit3=1 → continue fetching
        x->host.ops->shift_in(x->host.peer, byte);
    } else if (x->reply_len == 0 && x->state == ADB_STATE_ODD) {
        // Second byte of a no-reply Talk.  The ROM's SR handler reads vADBInt
        // per phase, not as one "done" line (universal ROM $40807002):
        //   - first EVEN byte low  = the device did not answer ($4080 70DA,
        //     fDBFlag bit 1); the byte is still read into the buffer
        //   - first ODD byte low   = Service Request from some device
        //     ($40807124: fDBFlag bit 2 + $15D bit 3 -> rescan every device)
        //   - a later EVEN byte low = end of data -> completion routine
        // So this byte must carry the bus's SRQ state, not "end of transfer":
        // pulled low here after every idle poll, the ROM set its SRQ-pending
        // bit each time and never left the scan loop ($408071F2) -- two
        // explicit Talk R0s every 12 ms for the life of the machine, and no
        // transceiver auto-poll at all.  The completion routine is never
        // reached on this path either way (no-reply exits via $4080719C /
        // $40807184), so the byte value is irrelevant.
        bool srq = adb_srq(x->adb, 0, 0xFF); // any device at all
        LOG_OBJ(x->object, 4, "adb_deliver_next_byte: no-reply second byte (SRQ=%d)", srq);
        x->dummy_sent = true;
        set_adb_int(x, !srq);
        x->host.ops->shift_in(x->host.peer, 0xFF);
    } else {
        // All reply bytes delivered (or reply_len=0 for "no device"):
        // Send a dummy byte with vADBInt LOW (asserted) to signal end-of-transfer.
        // The ROM sees bit3=LOW → BEQ at fetch exit → completion handler.
        //
        // After a reply's data the end of the packet is the byte $00 with
        // vADBInt asserted, and only that byte: a host that clocks one more
        // sees vADBInt released again (a logic-analyser trace of the Mac II
        // transceiver, as Linux/m68k's Mac II ADB driver records it).  The
        // Mac OS ROM goes by vADBInt on the first and stops there.  Linux
        // 2.2 ends its read on exactly ($00, asserted), takes one byte more,
        // and reads vADBInt still asserted then as a new packet starting.
        // With $FF it fell back on its "three $FF = SRQ tacked on" rule
        // instead, which ate the $FF pad of a one-transition keyboard report
        // ([0E FF]) and dropped the report as too short: a key whose down
        // and up came in separate reports never reached it.  After no reply
        // at all (a timeout) the bus reads $FF.
        bool first = !x->dummy_sent;
        uint8_t end = x->reply_len > 0 ? 0x00 : 0xFF;
        LOG_OBJ(x->object, 4, "adb_deliver_next_byte: dummy byte $%02X (end-of-transfer%s)", end,
                first ? "" : ", after the end");
        x->dummy_sent = true; // suppress further deliveries during replay
        set_adb_int(x, !(first || x->reply_len == 0)); // asserted on the end byte (every byte of a timeout)
        x->host.ops->shift_in(x->host.peer, end);
    }
}

// Scheduler callback that delivers the next ADB reply byte after a realistic delay.
// On real hardware the ADB transceiver takes ~200 µs to clock 8 bits via CB1.
// Deferring the delivery ensures the current interrupt handler has time to finish
// and RTE before the next SR interrupt fires; without this delay the ROM's ADB
// state machine sees uninitialised callback pointers (BUG-003).
static void adb_deliver_next_byte_deferred(void *source, uint64_t data) {
    (void)data;
    adb_xcvr_t *x = (adb_xcvr_t *)source;
    adb_deliver_next_byte(x);
}

// Scheduler callback that signals shift-register completion after the ADB
// transceiver finishes clocking a command or Listen byte.  On real hardware the
// transceiver drives CB1 to clock 8 bits through the VIA shift register;
// when complete, the resulting edge on CB1 sets IFR_SR.  We simulate this by
// feeding the byte back through via_input_sr() after ADB_SHIFT_DELAY ns.
static void adb_shift_complete_deferred(void *source, uint64_t data) {
    (void)data;
    adb_xcvr_t *x = (adb_xcvr_t *)source;
    LOG_OBJ(x->object, 4, "adb_shift_complete_deferred: state=%d reply_len=%d reply_idx=%d", x->state, x->reply_len,
            x->reply_index);
    // Feed back the current SR value to set IFR_SR; the VIA must be in shift-in
    // mode (ACR mode 3) by now — the ROM switches from mode 7 to mode 3
    // after writing SR.  The byte value does not matter; the ROM reads
    // the actual command from memory, not from the shift register.
    x->host.ops->shift_in(x->host.peer, x->host.ops->read_sr(x->host.peer));
}

// === The VIA-side transceiver's auto-poll ===================================
//
// In IDLE (state 3) the real transceiver repeats the last Talk R0 every ~11 ms
// and interrupts only when a device answers -- or, when another device is
// service-requesting, with SRQ.  The host sees only that interrupt, so the
// model runs the idle Talk when there is something to hear: when a device
// gets data while the bus is idle, and when the bus goes idle with data still
// waiting (the rest of a motion, or a reply the ROM walked away from).  The
// interrupt comes when that Talk would have finished on the bus.  A quiet bus
// runs nothing.
//
// (A fixed 11 ms poll used to stand in for this, and since the ROM goes idle
// after each Talk it issues to resume polling, it delayed every report by a
// full poll, and the first report after an SRQ scan by two: ~29 ms.)
static void xcvr_idle_talk(adb_xcvr_t *x) {
    if (!via_sr_link_connected(&x->host) || x->state != ADB_STATE_IDLE || x->idle_talk_pending || !adb_has_data(x->adb))
        return;
    // The polled device answers with its report; if it has nothing, the
    // Talk times out and the transceiver sees another device's SRQ.  The
    // Talk starts once a poll period is up since the last one (adb.h).
    uint8_t addr = x->last_poll_addr;
    int bytes = x->last_cmd_talk_r0 && adb_device_has_data(x->adb, addr) ? adb_report_bytes(x->adb, addr) : 0;
    adb_poll_schedule(x->scheduler, x->ev_idle_talk, &x->idle_talk_start_ns, &x->idle_talk_pending, ADB_POLL_PERIOD_NS,
                      adb_talk_ns(bytes));
}

// Cancel a scheduled idle Talk: the ROM started a transaction of its own.
static void xcvr_cancel_idle_talk(adb_xcvr_t *x) {
    remove_event(x->scheduler, x->ev_idle_talk);
    x->idle_talk_pending = false;
}

// A device has new data (adb_data): the transceiver pulls SRQ and runs its
// idle Talk.
void adb_xcvr_data_in(void *rx, uint32_t word) {
    (void)word;
    adb_xcvr_t *x = (adb_xcvr_t *)rx;
    if (via_sr_link_connected(&x->host) && x->state == ADB_STATE_IDLE) {
        set_adb_int(x, false);
        xcvr_idle_talk(x);
    }
}

// The idle Talk has finished: the polled device's report is ready, so fire
// IFR_SR with bit3=HIGH and let the ROM's FDBShiftInt handler fetch the bytes
// via EVEN/ODD transitions -- or bit3=LOW for another device's SRQ.
//
// Important: the real transceiver always repeats the LAST Talk R0 command
// issued by the ROM (tracked in last_poll_addr).  It does NOT choose which
// device to poll.  If a non-active device has data, the transceiver signals
// SRQ (bit3=LOW) during the idle response so the ROM's SRQ handler can
// discover and poll the correct device.  Overriding the poll address broke
// the SE/30 ROM's ADB state machine because the ROM's device-handler pointer
// at $134(ADBBase) was set for last_poll_addr, not for the device we chose.
//
// The SR byte written here serves only as a wake-up: the ROM's FDBShiftInt
// ISR uses IFR_SR to enter the handler but does not process the SR value as
// data.  Actual reply bytes are read via EVEN/ODD port-B state transitions,
// so reply_index must be 0 when the idle Talk completes.
static void adb_idle_talk_event(void *source, uint64_t data) {
    (void)data;
    adb_xcvr_t *x = (adb_xcvr_t *)source;
    x->idle_talk_pending = false;

    LOG_OBJ(x->object, 4, "idle talk: entry state=%d pending=%d mouse_pending=%d mouse_btn=%d", x->state,
            adb_has_data(x->adb), x->idle_talk_pending, x->last_cmd_talk_r0);

    // Only the VIA-side transceiver schedules this (xcvr_idle_talk); a
    // machine whose ADB is Egret, Cuda or the IOP has no VIA here.
    if (!via_sr_link_connected(&x->host))
        return;

    // Stale event: the ROM started a transaction meanwhile
    if (x->state != ADB_STATE_IDLE)
        return;

    // Always repeat the last Talk R0 target, matching real transceiver behaviour.
    uint8_t poll_addr = x->last_poll_addr;
    bool polled_device_has_data = x->last_cmd_talk_r0 && adb_device_has_data(x->adb, poll_addr);

    // There is something to do only if the polled device answers, or if some
    // other device is SERVICE-REQUESTING.  The second half is where Register
    // 3 bit 13 bites: a device the host has told to stop
    // service-requesting has data nobody has asked for, and the transceiver
    // stays quiet until that device is polled again.  Before bit 13 was real
    // state the test here was has_pending_data(), which could not tell the
    // difference.
    // With no Talk R0 to repeat, the last-polled device's own data is an SRQ
    // like anyone else's.
    uint8_t srq_except = x->last_cmd_talk_r0 ? poll_addr : 0xFF;
    if (!polled_device_has_data && !adb_srq(x->adb, 0, srq_except)) {
        // The real transceiver gets no response and stays quiet.  Don't fire
        // IFR_SR — the ROM remains waiting, and so does the model: new data
        // for the polled device schedules the next answer.
        LOG_OBJ(x->object, 4, "idle talk: nothing to report");
        return;
    }

    if (polled_device_has_data) {
        // Last-polled device has data: prepare reply and fire IFR_SR with
        // bit3=HIGH so the ROM's FDBShiftInt handler enters the data path.
        // The ROM's exit/idle handler calls the device handler at $134(ADBBase),
        // which was set up for last_poll_addr — so it matches correctly.
        // The SR byte (0xFF) is a wake-up only; actual data is delivered via
        // EVEN/ODD transitions starting from reply_index 0.
        x->reply_len = adb_command(x->adb, (uint8_t)((poll_addr << 4) | 0x0C), x->reply_buf); // Talk R0
        LOG_OBJ(x->object, 3, "idle talk: addr=%d has data, signalling ROM", poll_addr);
        x->reply_index = 0;
        x->dummy_sent = false;
        set_adb_int(x, true); // bit3=HIGH → data available
        x->host.ops->shift_in(x->host.peer, 0xFF); // wake-up byte fires IFR_SR
    } else {
        // Last-polled device has no data, but another device does (SRQ case).
        // Signal SRQ (bit3=LOW) to prompt the ROM's SRQ handler to poll other
        // devices and discover which one needs attention.
        LOG_OBJ(x->object, 3, "idle talk: addr=%d no data, SRQ for other device", poll_addr);
        x->reply_len = 0;
        x->reply_index = 0;
        set_adb_int(x, false); // bit3=LOW → SRQ from another device
        x->host.ops->shift_in(x->host.peer, 0xFF); // fire IFR_SR for the SRQ path
    }
}

// The host-side transceiver back to its power-on transport state: idle, no
// transfer in flight, no auto-poll armed.  Without it the auto-poll timer the
// running OS left armed keeps firing through the ROM's next start-up,
// shifting stale bytes into a VIA that was just powered up.  Only a power
// cycle calls it (adb_xcvr_power_on): nothing we hold puts the transceiver on the
// /RESET net.
static void adb_transceiver_reset(adb_xcvr_t *x) {
    if (!x)
        return;
    remove_event(x->scheduler, x->ev_deliver);
    remove_event(x->scheduler, x->ev_shift_done);
    xcvr_cancel_idle_talk(x);
    x->state = ADB_STATE_IDLE;
    x->listen_active = false;
    x->listen_index = 0;
    x->reply_len = 0;
    x->reply_index = 0;
    x->dummy_sent = false;
    x->last_port_b = 0x30; // ST1:ST0 idle, as adb_init leaves it
    set_adb_int(x, true); // vADBInt deasserted, as on a cold boot
}

// Called by the machine's VIA port-B output callback when the OS changes ST0/ST1.
//
// On the SE/30 the VIA shift register operates in mode 7 (shift-out under
// external clock driven by the ADB transceiver).  Rather than waiting for the
// VIA's internal sr_shift_complete callback (which fires for every SR write,
// even spurious ones during interrupt handling), we read VIA SR directly at
// each CMD and Listen-data transition.  This matches real hardware where the
// ADB transceiver controls shift timing via CB1 (BUG-004).
void adb_xcvr_port_b_output(adb_xcvr_t *x, uint8_t value) {
    // ST-transition filter.  The ROM bit-bangs the RTC on PB0-PB2 without
    // intending to touch ST1:ST0 on PB5:PB4, and on real hardware the
    // transceiver ignores writes where the ST lines do not change
    // electrically (BUG-004).  Four machines each carried this test in their
    // VIA1 port-B callback; only se30.c carried the reason.  It belongs
    // here, where the ST lines are what the module is about.
    const uint8_t st_mask = 0x30; // PB5:PB4 = ST1:ST0
    bool st_changed = ((value ^ x->last_port_b) & st_mask) != 0;
    x->last_port_b = value;
    if (!st_changed)
        return;

    int new_state = extract_state(value);
    x->state = new_state;

    LOG_OBJ(x->object, 4, "adb_port_b_output: port_b=0x%02X new_state=%d reply_len=%d reply_idx=%d", value, new_state,
            x->reply_len, x->reply_index);

    switch (new_state) {
    case ADB_STATE_CMD:
        // A new command is starting; abort any partially received Listen data.
        // Read the command byte directly from the VIA shift register.  The ROM
        // pre-loads SR (via adb_start_xfer) before writing port B to CMD, so
        // the byte is already available.  We read it here instead of relying
        // on the VIA's sr_shift_complete callback, because the ROM sometimes
        // writes SR while ACR is still in mode 7 during interrupt handling,
        // which would cause spurious sr_shift_complete firings (BUG-004).
        x->listen_active = false;
        x->listen_index = 0;
        // Cancel the VIA's generic shift-complete timer; ADB reads SR directly
        // and controls completion timing via adb_shift_complete_deferred.
        x->host.ops->cancel_shift(x->host.peer);
        // Deassert vADBInt (set HIGH) at the start of every new command.
        // The previous transaction's deliver_next_byte may have left vADBInt
        // LOW to signal end-of-transfer; the ROM checks bit 3 during the CMD
        // completion interrupt and takes different paths depending on its state.
        // On real hardware the ADB transceiver deasserts vADBInt when it sees
        // a new attention pulse from the host (BUG-004).
        set_adb_int(x, true);
        xcvr_decode_command(x, x->host.ops->read_sr(x->host.peer));
        // Cancel any stale reply delivery or auto-poll from a previous
        // transaction, then schedule a deferred completion event that fires
        // IFR_SR well after the VBL handler has finished setting up ADB state
        // machine callbacks.
        remove_event(x->scheduler, x->ev_deliver);
        remove_event(x->scheduler, x->ev_shift_done);
        xcvr_cancel_idle_talk(x);
        scheduler_new_cpu_event(x->scheduler, x->ev_shift_done, 0, 0, ADB_SHIFT_DELAY);
        break;

    case ADB_STATE_EVEN:
    case ADB_STATE_ODD:
        if (x->listen_active) {
            // Listen data phase: read the data byte directly from VIA SR
            // (same rationale as CMD — avoid spurious sr_shift_complete).
            x->host.ops->cancel_shift(x->host.peer);
            uint8_t byte = x->host.ops->read_sr(x->host.peer);
            if (x->listen_index < 2)
                x->listen_buf[x->listen_index++] = byte;
            if (x->listen_index == 2) {
                x->listen_active = false;
                adb_listen(x->adb, x->listen_cmd, x->listen_buf, 2);
            }
            remove_event(x->scheduler, x->ev_shift_done);
            scheduler_new_cpu_event(x->scheduler, x->ev_shift_done, 0, 0, ADB_SHIFT_DELAY);
        } else {
            // Reply phase: schedule delivery of the next reply byte after a
            // realistic ADB bus delay.  The delivery is deferred so the current
            // SR interrupt handler can finish and RTE before the next IFR_SR
            // fires.  Without this delay the ROM's ADB state machine reads
            // uninitialised callback pointers (BUG-003).
            remove_event(x->scheduler, x->ev_deliver);
            scheduler_new_cpu_event(x->scheduler, x->ev_deliver, 0, 0, ADB_BYTE_DELAY);
        }
        break;

    case ADB_STATE_IDLE:
        // Transaction complete: cancel any stale events from the previous
        // transaction and schedule a new auto-poll.  The real ADB transceiver
        // repeats the last Talk R0 command every ~11 ms while in IDLE state.
        //
        // Cancel stale shift-complete and byte-delivery events from a previous
        // CMD or EVEN/ODD phase.  If the ROM transitions CMD→IDLE without
        // fetching reply data (aborted Talk during SRQ scan), a pending
        // shift_complete_deferred would fire spuriously and confuse the ROM's
        // ADB state machine, preventing subsequent auto-polls from working.
        remove_event(x->scheduler, x->ev_shift_done);
        remove_event(x->scheduler, x->ev_deliver);
        //
        // Detect aborted Talk: if a reply was prepared (reply_len > 0) but no
        // bytes were fetched by the ROM (reply_index == 0 and no dummy sent),
        // the ROM went CMD→IDLE without reading the data.  This happens during
        // the SE/30 ROM's SRQ scan when timing doesn't match the ROM's
        // expectations.  Recover the un-fetched data so the next auto-poll can
        // re-present it; without this a transition is lost forever.
        if (x->reply_len > 0 && x->reply_index == 0 && !x->dummy_sent) {
            // The device data it carried goes back to its device, so the
            // next poll re-presents it; without this a transition is lost
            adb_reply_abandoned(x->adb);
        }
        xcvr_cancel_idle_talk(x);
        set_adb_int(x, !adb_has_data(x->adb));
        xcvr_idle_talk(x); // data still waiting: the idle Talk hears it
        break;
    }
}

// ============================================================================
// Lifecycle
// ============================================================================

// The checkpointed plain-data prefix, up to the first host pointer
CHECKPOINT_PREFIX(adb_xcvr_t, host);

// The host link's unconnected default (via.h): every operation a no-op
static void link_none_shift_in(void *peer, uint8_t byte) {
    (void)peer;
    (void)byte;
}
static uint8_t link_none_read_sr(void *peer) {
    (void)peer;
    return 0;
}
static void link_none_cancel_shift(void *peer) {
    (void)peer;
}
static const via_sr_link_ops_t link_none = {
    .shift_in = link_none_shift_in, .read_sr = link_none_read_sr, .cancel_shift = link_none_cancel_shift};

adb_xcvr_t *adb_xcvr_init(adb_t *adb, struct scheduler *scheduler) {
    adb_xcvr_t *x = (adb_xcvr_t *)calloc(1, sizeof(adb_xcvr_t));
    if (!x)
        return NULL;
    x->host = (via_sr_link_t){.ops = &link_none}; // unconnected until the board connects it
    x->adb = adb;
    x->scheduler = scheduler;

    // Register the deferred delivery event type for checkpoint save/restore
    x->ev_deliver = scheduler_new_event_type(scheduler, x, "deliver", &adb_deliver_next_byte_deferred);
    // Register the shift-complete event type (command/Listen byte completion)
    x->ev_shift_done = scheduler_new_event_type(scheduler, x, "shift_done", &adb_shift_complete_deferred);
    // Register the auto-poll event type (IDLE-state Talk R0 repetition)
    x->ev_idle_talk = scheduler_new_event_type(scheduler, x, "idle_talk", &adb_idle_talk_event);

    x->state = ADB_STATE_IDLE;
    x->last_poll_addr = MOUSE_DEFAULT_ADDR;
    x->last_port_b = 0x30; // ADB ST1:ST0 idle = 11 (a load overwrites it with the saved value)
    return x;
}

// Load a saved transceiver over one as built: its plain-data state (the
// pointers stay as built).  vADBInt was restored as part of the VIA's block.
void adb_xcvr_load(adb_xcvr_t *x, checkpoint_t *cp) {
    checkpoint_load_prefix(cp, x, adb_xcvr_t);
    // Indices into its buffers come from a file the user supplies
    if (x->reply_len < 0 || x->reply_len > (int)sizeof x->reply_buf)
        x->reply_len = 0;
    if (x->reply_index < 0 || x->reply_index > x->reply_len)
        x->reply_index = 0;
    if (x->listen_index < 0 || x->listen_index > (int)sizeof x->listen_buf)
        x->listen_index = 0;
}

void adb_xcvr_checkpoint(adb_xcvr_t *x, checkpoint_t *cp) {
    if (x && cp)
        checkpoint_save_prefix(cp, x, adb_xcvr_t);
}

// See the header: a power cycle; the bus powers its devices up itself
// (adb_power_on).
void adb_xcvr_power_on(adb_xcvr_t *x) {
    if (!x)
        return;
    adb_transceiver_reset(x);
    x->last_poll_addr = MOUSE_DEFAULT_ADDR;
}

void adb_xcvr_delete(adb_xcvr_t *x) {
    if (!x)
        return;
    // Three callbacks are scheduled with `x` as their source; drop them all
    // before the transceiver is freed.
    scheduler_forget_source(x->scheduler, x);
    adb_detach_bus(x->adb); // its node is a child of this one's
    object_destroy(&x->object);
    free(x);
}

adb_t *adb_xcvr_bus(adb_xcvr_t *x) {
    return x ? x->adb : NULL;
}

via_sr_link_t *adb_xcvr_host_link(adb_xcvr_t *x) {
    return &x->host;
}

line_t *adb_xcvr_int_line(adb_xcvr_t *x) {
    return &x->int_line;
}

// ============================================================================
// The transceiver as an object
// ============================================================================

// The transceiver's lifecycle: its block, and a fresh machine's transport.
static void xcvr_life_save(void *self, checkpoint_t *cp) {
    adb_xcvr_checkpoint((adb_xcvr_t *)self, cp);
}
static void xcvr_life_load(void *self, checkpoint_t *cp) {
    adb_xcvr_load((adb_xcvr_t *)self, cp);
}
static void xcvr_life_power_on(void *self) {
    adb_xcvr_power_on((adb_xcvr_t *)self);
}
static const object_life_t xcvr_life = {.save = xcvr_life_save, .load = xcvr_life_load, .power_on = xcvr_life_power_on};

// Its events: a reply's delivery, the idle auto-poll and a byte's shift (each saved)
static const event_decl_t xcvr_events[] = {
    {"deliver",    true },
    {"idle_talk",  true },
    {"shift_done", true },
    {NULL,         false}
};

const class_desc_t adb_transceiver_class = {
    .events = xcvr_events,
    .name = "adb_transceiver",
    .doc = "The discrete ADB transceiver, driven through VIA1's shift register and port B",
    .life = &xcvr_life,
};

// Attach the transceiver and its bus (see the header).
struct object *adb_xcvr_attach_object(struct object *node, adb_xcvr_t *x, struct object *parent, const char *name) {
    if (!x || !parent || x->object)
        return x ? x->object : NULL;
    x->object = object_claim(node, &adb_transceiver_class, x, name, parent);
    if (!x->object)
        return NULL;
    adb_attach_bus(x->adb, x->object);
    return x->object;
}
