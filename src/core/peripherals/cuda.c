// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// cuda.c
// Behavioral Cuda 2.37 model — see cuda.h for the transport contract.
// Forked from egret.c and diverged to the Cuda wire protocol:
//
//   Host -> Cuda (a command packet): the host puts the VIA SR in output
//     mode, writes the first byte, then asserts TIP (low).  Each further
//     byte is written to the SR and announced with a BYTEACK toggle; the
//     bytes reach us via the VIA's shift-out callback.  The host ends the
//     packet by negating TIP (low->high); we process the command then.
//
//   Cuda -> Host (response/unsolicited): we assert TREQ (low) and clock the
//     attention byte into the SR (via_input_sr).  The host answers by
//     asserting TIP; every BYTEACK toggle clocks the next byte.  TREQ rises
//     with the LAST byte (the host's per-byte "last?" check).  When the
//     host terminates the transaction (TIP high) we clock one extra "idle
//     acknowledge" byte — CudaMgr's @waitIdleAck spins on it.
//
//   Sync cycle (CudaInit): with the bus idle (TIP high) the host asserts
//     BYTEACK alone; we assert TREQ and clock a byte.  When BYTEACK rises
//     we negate TREQ and, ~25 us later, clock the idle acknowledge.  The
//     delay is mandatory: the host clears the SR interrupt after seeing
//     TREQ rise, so a synchronous push would be consumed early and the ROM
//     would reach DeadCuda.  Sync also silences all asynchronous sources.
//
// Response packet layout matches Egret's:
// [attn][pktType][flags][cmd] then data.  Error packets carry a 5-byte
// header [attn][errorPkt][code][pktType][cmd] (the host reads the fifth
// byte only for errorPkt).

#include "cuda.h"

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

LOG_CLASS(cuda);

// === VIA1 port-B handshake pins =============================================

#define PB_TREQ    (1u << 3) // PB3 vCudaTREQ — Cuda transaction request (host input, active-low)
#define PB_BYTEACK (1u << 4) // PB4 vCudaBYTEACK — per-byte level toggle (host output)
#define PB_TIP     (1u << 5) // PB5 vCudaTIP — transaction in progress (host output, active-low)

// Packet types, the ADB response flags and the pseudo-commands Cuda shares
// with Egret are adb_mcu_link.h's (ADB_MCU_*).

// === Cuda's own pseudo-commands ===============================================

#define CMD_RDPRAM     ADB_MCU_CMD_RDPRAM // checked here for its page, then the engine's
#define CMD_WRPRAM     ADB_MCU_CMD_WRPRAM
#define CMD_RDTIME     ADB_MCU_CMD_RDTIME // the Mode3Clock tick's form
#define CMD_RDWRIIC    0x22 // I2C master transaction (DMSD/VDC)
#define CMD_COMBIIC    0x25 // I2C combined format: subaddress write, repeated-start read (2.40)
#define CMD_26         0x26 // present in the 2.40 dispatch; the Gossamer boot program sends 1,1,1
#define CMD_RESET      0x11 // cold reset
#define CMD_RDDEVLIST  0x1A // read the ADB device list (16-bit address bitmap)
#define CMD_WR1SECMODE 0x1B // 1-second-interrupt mode

// Error codes returned in an errorPkt (firmware: $12C4 dispatch).
#define CUDA_ERR_INVPSEUDO 2 // rejected / out-of-range pseudo-command
#define CUDA_ERR_PRAMADDR  4 // PRAM address out of the $100-$1FF page

// The twelve pseudo-commands Cuda 2.37's dispatch table REJECTS (their
// slots jump to the invalid-command path).  A model must
// reject them, not implement them.
static const uint8_t cuda_rejected_cmds[] = {0x04, 0x05, 0x06, 0x0F, 0x15, 0x17, 0x18, 0x1C, 0x1D, 0x1E, 0x1F, 0x20};
#define CUDA_MAX_PSEUDO 0x24 // MaxPseudoCmd; >= $25 rejected
// Cuda 2.40 (341S0060, the Gossamer part) extends the table to $26
// (AppleCudaCommands.h COMBINED_FORMAT_IIC $25; the boot program's own $26).
#define CUDA_MAX_PSEUDO_240 0x26

// Delay before a Cuda-initiated SR byte lands (the firmware's ~25 us).
#define CUDA_PUSH_DELAY_NS 25000.0
// How long Cuda takes to clock each further response byte after the host
// acknowledges the previous one: the firmware notices the ByteAck edge and
// shifts 8 bits out on CB1 -- a nominal ~65 us per byte, handshake
// included.  A RdTime round trip is about ten
// byte times, which is what code timing the Cuda by iteration count assumes:
// MacTest Pro's Keyboard Controller test polls RdTime for two clock ticks
// (up to two seconds) out of one 4096-call budget, so it needs every call to
// take at least half a millisecond, as on the real part.
#define CUDA_BYTE_NS 65000.0
// How long after the host negates ByteAck at the end of a sync cycle Cuda
// takes to negate TREQ.  The firmware is a microcontroller reacting to a
// pin, not a combinational path: a host that polls TREQ the instant after
// raising ByteAck sees it still asserted.  AIX's cuda_sync leans on
// exactly that -- after raising ByteAck it waits for TREQ LOW, then for
// the idle-acknowledge byte -- and a model that negated TREQ inside the
// host's own store failed every sync, so cuda_reset gave up before
// enable_via_intr and the keyboard never interrupted.  The Macintosh
// CudaInit waits for TREQ HIGH here with a 10 ms timeout, so a few
// microseconds of latency is invisible to it.
#define CUDA_SYNC_TREQ_NS 8000.0
// How long Cuda leaves the link alone after an idle acknowledge before it
// presents a waiting packet.  The CudaMgr spins for that byte's SR interrupt
// at the end of its handler; an attention byte clocked on its heels lands in
// the same interrupt, is read as the acknowledge, and both sides then wait
// for each other.  A packet waits like that when the host was masked for
// longer than a poll period: Mac OS 8.1 sending a LocalTalk frame.
#define CUDA_IDLE_GAP_NS 500000.0
// How long after a RESET SYSTEM command the reset line is asserted.  A real
// Cuda takes milliseconds; what matters here is only that it is not zero,
// so the guest instruction that asked for it has retired first (see
// CMD_RESET).
#define CUDA_RESET_DELAY_NS 100000.0

// (The send watchdog's bounds, which were measured on Cuda guests, are
// adb_mcu_link.c's ADB_MCU_SEND_ABANDON_NS: one watchdog for both chips.)

// Cuda's transport state beyond the engine's: the CudaInit sync cycle in
// progress (sync ack sent)
#define CUDA_SYNC ADB_MCU_CHIP_STATE

struct cuda {
    // --- plain data (checkpointed up to the first pointer field) ---
    uint8_t last_pb; // last VIA1 port-B output seen (for edge detection)
    bool treq_high; // level we drive on TREQ (PB3); true = idle
    bool push_pending; // a delayed SR push is scheduled
    uint8_t push_byte; // byte the delayed push will deliver
    bool push_last; // ...and it is the last byte of a response (TREQ negates with it)

    uint8_t onesec_mode; // Wr1SecMode value; 3 = Mode3Clock (tick carries RTC)
    // TREQ negation owed at the end of a sync cycle (see CUDA_SYNC_TREQ_NS).
    bool treq_release_pending;
    bool idle_gap; // an idle acknowledge just went out (see CUDA_IDLE_GAP_NS)

    // --- connections and pointers (not checkpointed) ---
    // To the host's VIA1: TREQ on PB3 (a computed line: treq_high) and each
    // byte clocked into its shift register.
    line_t treq;
    pulse_t sr_out;
    sched_event_t ev_push, ev_reset, ev_treqrel, ev_gap; // its own event types (scheduler handles)
    // The I2C bus behind $22/$25 (cuda_connect_i2c): a slave it does not
    // answer for gets the error packet a real Cuda returns for a NAK.
    cuda_i2c_ops_t i2c;
    void *i2c_ctx;
    // Firmware 2.40's wider pseudo-command table (cuda_set_firmware_240).
    bool fw240;

    // Fixed machine property (config, not guest state): whether the one-second
    // tick may carry the RTC in the Mode3Clock RdTime form.  Enabled on every
    // machine: the AV Quadras' System 7.1 sends no RdTime at boot, only
    // Wr1SecMode mode 3, and seeds lowmem Time from the ticks.
    bool mode3_clock;
    struct object *object; // machine.cuda, once attached
    // The transport: buffers, auto-poll, tick, the clock and PRAM it keeps,
    // the soft-power-off request (its own block, after this one's).  A
    // response the host sync-aborted mid-flight -- or one the send watchdog
    // reaped unclaimed -- is re-presented once the bus settles
    // (mcu.resend_pending): the abort resets the TRANSPORT, not the
    // firmware's output queue.  Load-bearing on TNT -- its ROM sends the ADB
    // SendReset through the early polled driver, then installs the interrupt
    // driver (VIA reinit + CudaInit sync) with the reply still in flight; the
    // ADB Manager's command stays outstanding forever unless the reply
    // re-arrives for the new driver.  The packet on the wire being such a
    // re-presentation (mcu.represented) matters at a sync: a host that syncs
    // instead of taking it is a different driver generation (MkLinux's Cuda
    // driver syncing over Mac OS's leftover RdTime reply), and the packet is
    // dropped rather than re-presented yet again.
    adb_mcu_t mcu;
};

static void cuda_reset_event(void *source, uint64_t data);
static void cuda_push_event(void *source, uint64_t data);
static void cuda_treq_release_event(void *source, uint64_t data);

// === TREQ / SR helpers ======================================================

// Drive the TREQ (PB3) input level the host sees.  Active-low: high = idle.
static void cuda_set_treq(cuda_t *cuda, bool high) {
    cuda->treq_high = high;
    line_notify(&cuda->treq);
}

static bool treq_level(void *drv) {
    return ((cuda_t *)drv)->treq_high;
}

// Clock a byte into the host's SR after the firmware's ~25 us think time.
static void cuda_push_after(cuda_t *cuda, uint8_t byte, double delay_ns) {
    cuda->push_pending = true;
    cuda->push_byte = byte;
    cuda->push_last = false;
    remove_event(cuda->mcu.sched, cuda->ev_push);
    scheduler_new_cpu_event(cuda->mcu.sched, cuda->ev_push, 0, 0, (uint64_t)delay_ns);
}

static void cuda_push_delayed(cuda_t *cuda, uint8_t byte) {
    cuda_push_after(cuda, byte, CUDA_PUSH_DELAY_NS);
}

// Cancel a stale delayed push.  The host is allowed to consume an in-flight
// byte as the idle acknowledge and move straight on (the polled RdXByte
// path does); a delayed push landing inside the NEXT transaction would set
// the SR interrupt out of phase and garble the byte stream, so any new bus
// activity invalidates whatever is still pending.
static void cuda_cancel_push(cuda_t *cuda) {
    if (!cuda->push_pending)
        return;
    cuda->push_pending = false;
    remove_event(cuda->mcu.sched, cuda->ev_push);
}

static void cuda_push_event(void *source, uint64_t data) {
    (void)data;
    cuda_t *cuda = (cuda_t *)source;
    if (!cuda->push_pending)
        return;
    cuda->push_pending = false;
    if (cuda->push_last)
        cuda_set_treq(cuda, true); // the last response byte carries TREQ negated
    cuda->push_last = false;
    pulse_fire(&cuda->sr_out, cuda->push_byte);
    // The idle acknowledge has gone out: the link to the host is free once
    // the host has had time to read it.
    if (cuda->mcu.state == ADB_MCU_IDLE) {
        cuda->idle_gap = true;
        remove_event(cuda->mcu.sched, cuda->ev_gap);
        scheduler_new_cpu_event(cuda->mcu.sched, cuda->ev_gap, 0, 0, (uint64_t)CUDA_IDLE_GAP_NS);
    }
}

// The gap after an idle acknowledge is over: a waiting packet goes out.
static void cuda_gap_event(void *source, uint64_t data) {
    (void)data;
    cuda_t *cuda = (cuda_t *)source;
    cuda->idle_gap = false;
    adb_mcu_service(&cuda->mcu);
}

// Push the tx_buf byte at `idx`, raising TREQ with the last byte (the
// host's per-byte "was this the last?" check reads TREQ after the byte).
static void cuda_push_byte(cuda_t *cuda, int idx) {
    bool last = (idx == cuda->mcu.tx_len - 1);
    cuda_set_treq(cuda, last);
    pulse_fire(&cuda->sr_out, cuda->mcu.tx[idx]);
}

// Advance to the next response byte and clock it one byte time later (see
// CUDA_BYTE_NS), or ignore if none remain (the trailing idle acknowledge is
// produced on the TIP rising edge).  TREQ negates with the last byte.
static void cuda_advance_tx(cuda_t *cuda) {
    if (cuda->mcu.tx_idx + 1 < cuda->mcu.tx_len) {
        cuda->mcu.tx_idx++;
        cuda_push_after(cuda, cuda->mcu.tx[cuda->mcu.tx_idx], CUDA_BYTE_NS);
        cuda->push_last = (cuda->mcu.tx_idx == cuda->mcu.tx_len - 1);
    }
}

// End of a sync cycle: Cuda negates TREQ a few microseconds after the host
// negated ByteAck (the idle acknowledge byte follows separately).
static void cuda_treq_release_event(void *source, uint64_t data) {
    (void)data;
    cuda_t *cuda = (cuda_t *)source;
    if (!cuda->treq_release_pending)
        return;
    cuda->treq_release_pending = false;
    cuda_set_treq(cuda, true);
}

// Build the 5-byte error packet [attn, errorPkt, code, pktType, cmd].
static void cuda_send_error(cuda_t *cuda, uint8_t code, uint8_t pkt_type, uint8_t cmd) {
    cuda->mcu.tx[0] = 0x00;
    cuda->mcu.tx[1] = ADB_MCU_PKT_ERROR;
    cuda->mcu.tx[2] = code;
    cuda->mcu.tx[3] = pkt_type;
    cuda->mcu.tx[4] = cmd;
    cuda->mcu.tx_len = 5;
    LOG_OBJ(cuda->object, 1, "error packet: code=%d for pkt=$%02X cmd=$%02X", code, pkt_type, cmd);
    adb_mcu_send(&cuda->mcu);
}

// True if the firmware's dispatch rejects this pseudo-command (2.37's
// table, or 2.40's two extra slots when that part is fitted).
static bool cuda_cmd_rejected(const cuda_t *cuda, uint8_t cmd) {
    if (cmd > (cuda->fw240 ? CUDA_MAX_PSEUDO_240 : CUDA_MAX_PSEUDO))
        return true;
    for (size_t i = 0; i < sizeof(cuda_rejected_cmds); i++)
        if (cuda_rejected_cmds[i] == cmd)
            return true;
    return false;
}
// Cuda's own pseudo-commands, and its checks on the common ones: its
// rejection table and the PRAM page (the engine answers the rest).
static int cuda_pseudo(void *chip, uint8_t cmd, const uint8_t *data, int data_len, int n) {
    cuda_t *cuda = (cuda_t *)chip;
    if (cuda_cmd_rejected(cuda, cmd)) {
        cuda_send_error(cuda, CUDA_ERR_INVPSEUDO, ADB_MCU_PKT_PSEUDO, cmd);
        return ADB_MCU_SENT;
    }
    switch (cmd) {
    case CMD_RDPRAM:
    case CMD_WRPRAM:
        // PRAM is one 256-byte page (firmware rejects a nonzero address
        // high byte with error 4)
        if (data_len >= 2 && data[0] != 0) {
            LOG_OBJ(cuda->object, 1, "%s rejected addr=$%02X%02X", cmd == CMD_RDPRAM ? "RdPram" : "WrPram", data[0],
                    data[1]);
            cuda_send_error(cuda, CUDA_ERR_PRAMADDR, ADB_MCU_PKT_PSEUDO, cmd);
            return ADB_MCU_SENT;
        }
        return ADB_MCU_NOT_MINE;
    case CMD_RDDEVLIST: {
        // The firmware's autopoll list: one bit per ADB address that answered
        // during its bus scan, high byte first.  Mac OS never asks; AIX's
        // cfgcuda does, and defines its keyboard and mouse adapters from the
        // bits (address 2 -> cudaka0, address 3 -> cudama0) -- a zero list is
        // a machine without a keyboard, and its graphics console configures
        // without one.  Report the devices where they live now (see the
        // autopoll event for why the model is asked rather than shadowed).
        uint16_t list = adb_device_mask(cuda->mcu.adb);
        cuda->mcu.tx[n++] = (uint8_t)(list >> 8);
        cuda->mcu.tx[n++] = (uint8_t)list;
        LOG_OBJ(cuda->object, 3, "RdDevList -> $%04X", list);
        return n;
    }
    case CMD_WR1SECMODE:
        cuda->onesec_mode = (data_len >= 1) ? data[0] : 0;
        cuda->mcu.onesec_enabled = cuda->onesec_mode != 0;
        LOG_OBJ(cuda->object, 2, "Wr1SecMode -> mode %u (tick %s)", cuda->onesec_mode,
                cuda->mcu.onesec_enabled ? "on" : "off");
        return n;
    case CMD_RESET:
        // RESET SYSTEM.  Cuda's own state goes back to power-on, and then
        // it ASSERTS THE SYSTEM RESET LINE — that is the whole point of the
        // command, and until this was here the model quietly reset only
        // itself.  Open Firmware's `reset-all` is the caller that made it
        // matter: on an Apple Network Server the Service-keyswitch install
        // path ends `cd RESETing to change Configuration!` and then waits
        // for the machine to come back, so a Cuda that accepted the command
        // and did nothing left the firmware spinning forever, reporting
        // `Can't reset-all` on its diagnostic port.  A Macintosh Restart
        // takes the same path.
        //
        // The reset is DEFERRED by one scheduler event rather than driven
        // from here: this runs inside the guest's own store to the VIA shift
        // register, and resetting the CPU mid-instruction would have the
        // dispatch loop advance the program counter afterwards, landing four
        // bytes past the reset vector.  A scheduler event fires between
        // instructions.  The delay is nominal — a real Cuda takes
        // milliseconds to pull the line — and nothing observes it.
        cuda->mcu.autopoll_enabled = false;
        cuda->mcu.onesec_enabled = false;
        cuda->onesec_mode = 0;
        LOG_OBJ(cuda->object, 2, "Cuda Reset: asserting the system reset line");
        remove_event(cuda->mcu.sched, cuda->ev_reset);
        scheduler_new_cpu_event(cuda->mcu.sched, cuda->ev_reset, 0, 0, (uint64_t)CUDA_RESET_DELAY_NS);
        return n;
    case CMD_RDWRIIC: {
        // I2C master transaction (the host driver's SetTransferParams wire
        // format): data[0] = slave address, direction =
        // its bit 0 (even = write, odd = read); the remaining bytes are
        // what goes on the I2C wire — for these Philips parts the first is
        // the subaddress.  Reads append the data bytes to the header; the
        // host terminates when it has its count (open-ended, like RdPRAM).
        if (data_len < 1)
            return n; // no slave byte: header-only acknowledgement
        uint8_t slave = data[0];
        LOG_OBJ(cuda->object, 3, "RdWrIIC slave=$%02X %s len=%d sub=$%02X val=$%02X", slave,
                (slave & 1) ? "read" : "write", data_len - 1, (data_len >= 2) ? data[1] : 0u,
                (data_len >= 3) ? data[2] : 0u);
        // The bus answers for every slave: reads carry an optional
        // subaddress byte (the Gossamer boot program's [addr|1][sub] form),
        // writes the bytes after the address.  A slave nobody answers for is
        // a NAK, which Cuda reports as an error packet -- the only way the
        // ROM learns a DIMM slot is empty, and how System 7.5's TV patch
        // (System 'gpch' 750) finds no TV-tuner parts on a 7500 or 6100: with
        // its probes of $41/$4F/$80/$C1 acknowledged it built Gestalt 'tv  '
        // and the 'jbtv' digitizer's open hit an unmapped address.
        int got = -1;
        if (slave & 1)
            got = cuda->i2c.read(cuda->i2c_ctx, slave, data_len >= 2, (data_len >= 2) ? data[1] : 0, &cuda->mcu.tx[n],
                                 ADB_MCU_TX_MAX - n);
        else if (cuda->i2c.write(cuda->i2c_ctx, slave, &data[1], data_len - 1))
            got = 0;
        if (got < 0) {
            LOG_OBJ(cuda->object, 1, "RdWrIIC slave=$%02X NAK", slave);
            cuda_send_error(cuda, CUDA_ERR_INVPSEUDO, ADB_MCU_PKT_PSEUDO, cmd);
            return ADB_MCU_SENT;
        }
        n += got;
        return n;
    }
    case CMD_COMBIIC: {
        // Combined format (2.40): [write address][subaddress][read address]
        // — a subaddress write then a repeated-start read, the Gossamer
        // boot program's SPD access (ROM $FFF05554).  Open-ended like $22.
        if (data_len < 3) {
            LOG_OBJ(cuda->object, 1, "CombIIC len=%d: NAK", data_len);
            cuda_send_error(cuda, CUDA_ERR_INVPSEUDO, ADB_MCU_PKT_PSEUDO, cmd);
            return ADB_MCU_SENT;
        }
        int got = cuda->i2c.read(cuda->i2c_ctx, data[2], true, data[1], &cuda->mcu.tx[n], ADB_MCU_TX_MAX - n);
        LOG_OBJ(cuda->object, 3, "CombIIC wr=$%02X sub=$%02X rd=$%02X -> %d", data[0], data[1], data[2], got);
        if (got < 0) {
            cuda_send_error(cuda, CUDA_ERR_INVPSEUDO, ADB_MCU_PKT_PSEUDO, cmd);
            return ADB_MCU_SENT;
        }
        n += got;
        return n;
    }
    case CMD_26:
        // Undocumented; the boot program sends parameters 1,1,1 once
        // (ROM $FFF0336C) and reads nothing back.  Accept and log.
        LOG_OBJ(cuda->object, 1, "pseudo $26 (%d bytes: $%02X $%02X $%02X)", data_len, data_len > 0 ? data[0] : 0u,
                data_len > 1 ? data[1] : 0u, data_len > 2 ? data[2] : 0u);
        return n;
    default:
        return ADB_MCU_NOT_MINE;
    }
}

// === The engine's hooks (adb_mcu_ops_t) ========================================

// Begin sending a freshly-built response: assert TREQ and clock the
// attention byte; the host asserts TIP to accept.
static void cuda_present(void *chip) {
    cuda_t *cuda = (cuda_t *)chip;
    cuda_cancel_push(cuda); // a stale idle-ack must not fire mid-response
    LOG_OBJ(cuda->object, 3, "send %d bytes: type=$%02X flags=$%02X cmd=$%02X", cuda->mcu.tx_len, cuda->mcu.tx[1],
            cuda->mcu.tx[2], cuda->mcu.tx[3]);
    cuda_push_byte(cuda, 0);
}

// The host never took the attention byte: release TREQ.  Real Cuda simply
// keeps TREQ asserted until the host engages; the reap exists for the
// hand-off case (the TNT ROM's Open Firmware hands off to the 68k with its
// last ADB response unread, and the 68k's CudaInit sync then needs an IDLE
// transport, exactly as real Cuda's own transaction timeout provides).
static void cuda_abandon(void *chip) {
    cuda_t *cuda = (cuda_t *)chip;
    cuda_cancel_push(cuda);
    cuda_set_treq(cuda, true);
}

static bool cuda_bus_idle(cuda_t *cuda);

static bool cuda_link_free(void *chip) {
    return cuda_bus_idle((cuda_t *)chip);
}

// 1-second tick: [attn, tickPkt] -- or, in Mode3Clock, an RdTime response
// carrying the 32-bit BE seconds, so the OS's CudaTickHandler seeds lowmem
// Time from the real clock every second instead of merely incrementing a
// counter that began at zero (always the RdTime form; the handler accepts
// both).
static int cuda_tick(void *chip, uint8_t *tx) {
    cuda_t *cuda = (cuda_t *)chip;
    if (cuda->onesec_mode == 3 && cuda->mode3_clock) {
        uint32_t secs = cuda->mcu.rtc.ops->get_seconds(cuda->mcu.rtc.peer);
        int n = adb_mcu_put_header(tx, ADB_MCU_PKT_PSEUDO, 0, CMD_RDTIME);
        LOG_OBJ(cuda->object, 3, "tick pkt (Mode3Clock, secs=$%08X)", secs);
        return adb_mcu_put_seconds(tx, n, secs);
    }
    LOG_OBJ(cuda->object, 3, "tick pkt (bare)");
    tx[0] = 0x00;
    tx[1] = ADB_MCU_PKT_TICK;
    return 2;
}

static const adb_mcu_ops_t cuda_mcu_ops = {
    .link_free = cuda_link_free,
    .present = cuda_present,
    .abandon = cuda_abandon,
    .pseudo = cuda_pseudo,
    .tick = cuda_tick,
    .echo_unknown_type = true,
};

// === VIA1 transport hooks ===================================================

void cuda_pb_in(void *rx, uint8_t level, uint8_t changed) {
    (void)changed;
    cuda_via1_pb_input((cuda_t *)rx, level);
}

void cuda_sr_in(void *rx, uint32_t byte) {
    cuda_via1_shift_input((cuda_t *)rx, (uint8_t)byte);
}

void cuda_via1_shift_input(cuda_t *cuda, uint8_t byte) {
    cuda_cancel_push(cuda); // the host moved on — drop any stale idle-ack
    switch (cuda->mcu.state) {
    case ADB_MCU_SENDING:
        if (cuda->mcu.tx_idx == 0) {
            // Collision: the host wrote a command byte while our attention
            // byte was in flight.  The host's abort path clears the SR
            // interrupt and waits for it again — re-clock the attention.
            LOG_OBJ(cuda->object, 3, "collision with attention byte — re-clocking");
            cuda_push_delayed(cuda, cuda->mcu.tx[0]);
            return;
        }
        if (cuda->mcu.tx_idx == 1 && cuda->mcu.tx_len >= 3 && cuda->mcu.tx[1] == ADB_MCU_PKT_ADB &&
            (cuda->mcu.tx[2] & ADB_MCU_FLAG_AUTOPOLL) && cuda->mcu.tx_len <= ADB_MCU_AP_MAX) {
            // Collision on an auto-poll packet: the host asserted TIP to
            // start a command of its own (which took our attention byte)
            // and is now clocking out its first command byte.  Cuda yields
            // an unsolicited packet to the host: the packet goes back to
            // the head of the queue and is sent once the command is done
            // (cuda_adb_service, after its idle acknowledge), and the byte
            // is the start of the host's command.  Dropping the byte would
            // leave the host waiting for a reply to a command Cuda never
            // saw -- Copland's boot with a latched Caps Lock
            // (pm7100-copland-boot).
            LOG_OBJ(cuda->object, 3, "collision: host command over an auto-poll packet — yielding it");
            adb_mcu_autopoll_requeue(&cuda->mcu.ap, cuda->mcu.tx, cuda->mcu.tx_len);
            cuda->mcu.tx_len = 0;
            cuda->mcu.tx_idx = 0;
            adb_mcu_send_progress(&cuda->mcu);
            cuda_set_treq(cuda, true);
            cuda->mcu.state = ADB_MCU_RECEIVING;
            cuda->mcu.rx_len = 0;
            break;
        }
        LOG_OBJ(cuda->object, 1, "host byte $%02X dropped mid-send (tx_idx=%d/%d)", byte, cuda->mcu.tx_idx,
                cuda->mcu.tx_len);
        return;
    case ADB_MCU_IDLE:
        cuda->mcu.state = ADB_MCU_RECEIVING;
        cuda->mcu.rx_len = 0;
        break;
    case ADB_MCU_RECEIVING:
        break;
    case CUDA_SYNC:
        return; // no data during the sync cycle
    }
    if (cuda->mcu.rx_len < ADB_MCU_RX_MAX)
        cuda->mcu.rx[cuda->mcu.rx_len++] = byte;
}

void cuda_via1_pb_input(cuda_t *cuda, uint8_t port_b) {
    uint8_t old = cuda->last_pb;
    cuda->last_pb = port_b;

    bool tip_old = (old & PB_TIP) != 0;
    bool tip_new = (port_b & PB_TIP) != 0;
    bool ba_old = (old & PB_BYTEACK) != 0;
    bool ba_new = (port_b & PB_BYTEACK) != 0;

    bool tip_fall = tip_old && !tip_new; // host asserts TIP
    bool tip_rise = !tip_old && tip_new; // host terminates transaction
    bool ba_toggle = ba_old != ba_new;

    // Abort/Sync: ByteAck asserted (falling) while TIP stays negated.  This is
    // recognised from ANY state, which is the whole point of it — the host-side
    // line-state table lists TIP=1/ByteAck=0 as
    // Abort/Sync for TREQ low *and* TREQ high, i.e. whatever Cuda happens to
    // be doing.  CudaInit's sync
    // explicitly expects to run while we are mid-transaction: its step 2 is "if
    // TREQ is already low, Cuda is mid-transaction: wait for its SR interrupt",
    // and only then does it assert ByteAck.
    //
    // Honouring it only from ADB_MCU_IDLE deadlocks any host that syncs while an
    // unsolicited packet is in flight, because nothing ever releases TREQ.
    // Copland does exactly that: it enables autopoll, our keyboard has a
    // latched Caps Lock to report, the autopoll packet asserts TREQ, and its
    // CudaInit then hangs at step 5 ("raise ByteAck, wait TREQ high") forever.
    // The ROM never noticed because it syncs before enabling anything async.
    if (tip_new && ba_old && !ba_new) {
        LOG_OBJ(cuda->object, 2, "sync cycle: acknowledged (state=%d, aborting %d tx byte(s))", cuda->mcu.state,
                cuda->mcu.state == ADB_MCU_SENDING ? cuda->mcu.tx_len - cuda->mcu.tx_idx : 0);
        cuda_cancel_push(cuda); // an in-flight byte must not land mid-sync
        // A SOLICITED response whose attention byte the host never took is
        // requeued: the sync resets the transport, not the output queue,
        // and it re-presents after the sync (adb_mcu_link.c, resend_event).  The
        // asynchronous sources (ticks, autopoll data) stay silenced — that
        // is half the point of the sync.
        if (cuda->mcu.state == ADB_MCU_SENDING && cuda->mcu.tx_idx == 0 && cuda->mcu.tx[1] != ADB_MCU_PKT_TICK &&
            !(cuda->mcu.tx[2] & ADB_MCU_FLAG_AUTOPOLL) && !cuda->mcu.represented) {
            cuda->mcu.resend_pending = true; // tx_buf/tx_len kept for the resend
        } else {
            cuda->mcu.tx_len = 0;
            cuda->mcu.tx_idx = 0;
            cuda->mcu.resend_pending = false; // an idle-bus sync flushes the queue
        }
        adb_mcu_autopoll_drop(&cuda->mcu.ap); // parked autopoll data is asynchronous: the sync drops it
        cuda->mcu.rx_len = 0;
        cuda->mcu.state = CUDA_SYNC;
        // The sync silences EVERY asynchronous source, autopoll included.
        // That is the protocol's contract, not an inference: the sync that
        // CudaInit runs synchronizes Cuda to the system and disables every
        // asynchronous message source (auto-poll, RTC, power messages), and
        // the host re-enables what it wants by command afterwards -- the
        // Macintosh ROM's ADB Manager with APoll $FF at start-up, and AIX
        // too: ans-aix-installed-boot types its root login through Cuda
        // autopoll on this model, so the older "autopoll must survive the
        // sync for AIX" exception was never needed.  Copland depends on it: its Cuda
        // driver syncs, reads PRAM, registers its ADB client, and only THEN
        // sends APoll on.  Leaving autopoll running across the sync let the
        // next 11 ms tick hand it a keyboard packet (a latched Caps Lock)
        // before that client existed; NotifyNewCudaEvent called a null
        // handler, the exception went to the kernel debugger nub, and the
        // machine spun forever with interrupts masked (pm7100-copland-boot).
        cuda->mcu.onesec_enabled = false;
        cuda->mcu.autopoll_enabled = false;
        cuda->onesec_mode = 0;
        cuda_set_treq(cuda, false);
        cuda_push_delayed(cuda, 0x00); // sync acknowledge byte
        return;
    }

    switch (cuda->mcu.state) {
    case ADB_MCU_IDLE:
        break;

    case ADB_MCU_RECEIVING:
        // TIP negation marks the end of the command packet.
        if (tip_rise)
            adb_mcu_process_command(&cuda->mcu);
        break;

    case ADB_MCU_SENDING:
        if (tip_rise || tip_fall || ba_toggle)
            adb_mcu_send_progress(&cuda->mcu); // host engaged: cancel the watchdog
        if (tip_rise) {
            // Host terminated the response (normal end or open-ended cut):
            // release TREQ and clock the idle acknowledge byte.
            cuda->mcu.state = ADB_MCU_IDLE;
            cuda_set_treq(cuda, true);
            cuda_push_delayed(cuda, 0x00);
        } else if (tip_fall && cuda->mcu.tx_idx == 0) {
            // Host accepted the attention byte.  The first real byte
            // follows after Cuda's think time, NOT inside this store: AIX's
            // handler asserts TIP first and reads the attention byte from
            // the SR afterwards, and a byte clocked synchronously here
            // would overwrite it -- the handler then waits for a byte that
            // has already been and gone, with TIP held low, forever.
            if (cuda->mcu.tx_idx + 1 < cuda->mcu.tx_len) {
                cuda->mcu.tx_idx++;
                cuda_push_delayed(cuda, cuda->mcu.tx[cuda->mcu.tx_idx]);
                cuda->push_last = (cuda->mcu.tx_idx == cuda->mcu.tx_len - 1);
            }
        } else if (ba_toggle) {
            if (cuda->mcu.tx_idx == cuda->mcu.tx_len - 1 && tip_new) {
                // Polled no-TIP read (the TNT ROM's early-boot driver):
                // the host clocks the whole response with ByteAck toggles
                // alone, TIP never asserted, so the final byte's
                // acknowledge IS the termination — go idle and clock the
                // idle acknowledge it then spin-waits on.  With TIP
                // asserted (every other host driver) the tip_rise branch
                // above stays the terminator.
                cuda->mcu.state = ADB_MCU_IDLE;
                cuda_set_treq(cuda, true);
                cuda_push_delayed(cuda, 0x00);
            } else {
                cuda_advance_tx(cuda); // host consumed a byte
            }
        }
        break;

    case CUDA_SYNC:
        // ByteAck negated terminates the sync cycle: negate TREQ, then the
        // idle acknowledge arrives after Cuda's documented ~25 us delay
        // (the host clears the SR interrupt first — a synchronous push
        // would be eaten and CudaInit would reach DeadCuda).
        if (!ba_old && ba_new) {
            cuda->treq_release_pending = true;
            remove_event(cuda->mcu.sched, cuda->ev_treqrel);
            scheduler_new_cpu_event(cuda->mcu.sched, cuda->ev_treqrel, 0, 0, (uint64_t)CUDA_SYNC_TREQ_NS);
            cuda_push_delayed(cuda, 0x00);
            cuda->mcu.state = ADB_MCU_IDLE;
            LOG_OBJ(cuda->object, 2, "sync cycle: terminated");
            if (cuda->mcu.resend_pending) {
                // A sync-aborted solicited response re-presents once the
                // bus settles (after the idle acknowledge above).
                adb_mcu_schedule_resend(&cuda->mcu);
            }
        }
        break;
    }
}

// === Autonomous tick + autopoll =============================================

static bool cuda_bus_idle(cuda_t *cuda) {
    // Only initiate unsolicited traffic when both we and the host are idle
    // AND the previous transaction's idle acknowledge has actually been
    // clocked out and read (CUDA_IDLE_GAP_NS).  A pending push means CudaMgr's
    // @waitIdleAck is still spinning on that byte; cuda_present() cancels it,
    // so the host would consume our attention byte as the acknowledge, finish the old
    // transaction and go idle — while we sit in ADB_MCU_SENDING with TREQ
    // asserted, waiting for a TIP that never comes.  Both sides then wait
    // for each other forever.
    //
    // A response parked for re-presentation does NOT gate the bus.  It is
    // tempting to treat it as the head of the firmware's output queue and
    // hold autopoll/tick behind it, but the host is by definition not
    // listening (that is why the packet was reaped), so the gate stalls all
    // unsolicited traffic for as long as the guest stays away — and Copland's
    // boot, which leans on the tick, crawls to a halt (pm7100-copland-boot).
    // Reaps that pile up are a symptom of something starving VIA1 service
    // (a DMA charging a frame's wire time twice, say); the 8.1 AFP copy runs
    // with zero packets reaped.
    return cuda->mcu.state == ADB_MCU_IDLE && !cuda->push_pending && !cuda->idle_gap && (cuda->last_pb & PB_TIP) != 0;
}

// The deferred half of CMD_RESET (see there): assert the system reset line
// now that the guest instruction that asked for it has retired.
static void cuda_reset_event(void *source, uint64_t data) {
    (void)source;
    (void)data;
    // Level 2: the bus AND the CPU.  The bus half alone would leave the CPU
    // executing from wherever it was while the ROM overlay came back under
    // it -- RAM yanked out from beneath $00000000 with the machine still
    // running.  The board reset handlers do not reset the CPU themselves.
    system_machine_reset();
}

// A device has new data (adb_data).
void cuda_adb_data_in(void *rx, uint32_t word) {
    (void)word;
    adb_mcu_service(&((cuda_t *)rx)->mcu);
}

// === Lifecycle ==============================================================

// The checkpointed plain-data prefix, up to the first host pointer
CHECKPOINT_PREFIX(cuda_t, treq);

cuda_t *cuda_init(struct adb *adb, struct scheduler *sched, bool mode3_clock) {
    cuda_t *cuda = (cuda_t *)calloc(1, sizeof(*cuda));
    if (!cuda)
        return NULL;
    // Unconnected until the board connects it (cuda.h, Connections)
    cuda->treq = (line_t){.compute = treq_level, .drv = cuda};
    cuda_connect_i2c(cuda, NULL, NULL); // no slave answers
    cuda->mode3_clock = mode3_clock; // config; lives outside the checkpointed region
    cuda->treq_high = true; // TREQ idles high (no request)
    cuda->last_pb = PB_TIP | PB_BYTEACK; // host idle state
    // The transport, its events and the RTC's (unconnected) store.  Async
    // sources start OFF: real Cuda sends nothing until the host's sync +
    // enable commands.  The self-re-arming tick runs from power-on
    // (cuda_life_power_on).
    adb_mcu_init(&cuda->mcu, cuda, &cuda_mcu_ops, &log_gate_cuda, adb, sched);
    if (sched) {
        cuda->ev_push = scheduler_new_event_type(sched, cuda, "push", &cuda_push_event);
        cuda->ev_reset = scheduler_new_event_type(sched, cuda, "reset", &cuda_reset_event);
        cuda->ev_treqrel = scheduler_new_event_type(sched, cuda, "treqrel", &cuda_treq_release_event);
        cuda->ev_gap = scheduler_new_event_type(sched, cuda, "gap", &cuda_gap_event);
    }

    LOG(2, "Cuda init (firmware 2.37 unless cuda_set_firmware_240 follows)");
    return cuda;
}

// Load a saved Cuda over one as built.
// The block only: TREQ's level is Cuda's (`treq_high`), and VIA1 holds its
// own copy of the pin in its block.
void cuda_load(cuda_t *cuda, checkpoint_t *cp) {
    checkpoint_load_prefix(cp, cuda, cuda_t);
    adb_mcu_load(&cuda->mcu, cp);
}

// See cuda.h.  The periodic tick and autopoll events stay armed: they test
// the enable flags cleared here, exactly as after cuda_init.
void cuda_host_power_cycle(cuda_t *cuda) {
    if (!cuda)
        return;
    remove_event(cuda->mcu.sched, cuda->ev_push);
    remove_event(cuda->mcu.sched, cuda->ev_reset);
    remove_event(cuda->mcu.sched, cuda->ev_treqrel);
    remove_event(cuda->mcu.sched, cuda->ev_gap);
    adb_mcu_host_power_cycle(&cuda->mcu);
    cuda->push_pending = false;
    cuda->idle_gap = false;
    cuda->treq_release_pending = false;
    cuda->onesec_mode = 0;
    cuda->last_pb = PB_TIP | PB_BYTEACK; // host idle state
    cuda_set_treq(cuda, true); // TREQ idles high (no request)
}

void cuda_delete(cuda_t *cuda) {
    if (!cuda)
        return;
    // Its event types and the engine's, removed with whatever is queued
    adb_mcu_delete(&cuda->mcu);
    scheduler_forget_source(cuda->mcu.sched, cuda);
    adb_detach_bus(cuda->mcu.adb); // its node is a child of this one's
    object_destroy(&cuda->object);
    free(cuda);
}

void cuda_checkpoint(cuda_t *cuda, checkpoint_t *cp) {
    if (!cuda || !cp)
        return;
    checkpoint_save_prefix(cp, cuda, cuda_t);
    adb_mcu_checkpoint(&cuda->mcu, cp);
}
// The unconnected bus: no slave answers
static int i2c_no_read(void *ctx, uint8_t addr8, bool has_sub, uint8_t sub, uint8_t *out, int max) {
    (void)ctx, (void)addr8, (void)has_sub, (void)sub, (void)out, (void)max;
    return -EINVAL;
}
static bool i2c_no_write(void *ctx, uint8_t addr8, const uint8_t *data, int len) {
    (void)ctx, (void)addr8, (void)data, (void)len;
    return false;
}

void cuda_connect_i2c(cuda_t *cuda, const cuda_i2c_ops_t *ops, void *ctx) {
    cuda->i2c = ops ? *ops : (cuda_i2c_ops_t){0};
    if (!cuda->i2c.read)
        cuda->i2c.read = i2c_no_read;
    if (!cuda->i2c.write)
        cuda->i2c.write = i2c_no_write;
    cuda->i2c_ctx = ctx;
}

void cuda_set_firmware_240(cuda_t *cuda) {
    if (cuda) {
        cuda->fw240 = true;
        LOG(2, "Cuda firmware 2.40 (341S0060)");
    }
}

// === The companion as an object ================================================

// Power-on: the Cuda stays powered from the battery, but the host side of its
// handshake went down (cuda_host_power_cycle); the self-re-arming tick runs
// from power-on, and a power cycle leaves the running one alone (a restored
// machine's is the checkpoint's).
static void cuda_life_power_on(void *self) {
    cuda_t *cuda = self;
    cuda_host_power_cycle(cuda);
    adb_mcu_power_on(&cuda->mcu);
}
// The cuda's lifecycle: its block, saved and loaded over it as built.
OBJECT_LIFE_SAVE_LOAD(cuda_life, cuda_t, cuda_checkpoint, cuda_load, .power_on = cuda_life_power_on);

// The microcontroller's timers (each saved; adb_talk, resend, sendto and tick
// are the engine's, adb_mcu_link.h)
static const event_decl_t cuda_events[] = {
    {"adb_talk", true },
    {"gap",      true },
    {"push",     true },
    {"resend",   true },
    {"reset",    true },
    {"sendto",   true },
    {"tick",     true },
    {"treqrel",  true },
    {NULL,       false}
};

const class_desc_t cuda_object_class = {
    .events = cuda_events,
    .name = "cuda",
    .doc = "Cuda: ADB, the clock, PRAM, soft power and on some boards an I2C bus, over VIA1's shift register",
    .life = &cuda_life,
};

// Its connections (see the header).
line_t *cuda_treq(cuda_t *cuda) {
    return &cuda->treq;
}
pulse_t *cuda_sr_out(cuda_t *cuda) {
    return &cuda->sr_out;
}
pulse_t *cuda_power_off(cuda_t *cuda) {
    return &cuda->mcu.power_off;
}
rtc_store_t *cuda_rtc_store(cuda_t *cuda) {
    return &cuda->mcu.rtc;
}

struct adb *cuda_adb(cuda_t *cuda) {
    return cuda ? cuda->mcu.adb : NULL;
}

struct object *cuda_attach_object(struct object *node, cuda_t *self, struct object *parent) {
    if (!self || !parent || self->object)
        return self ? self->object : NULL;
    self->object = object_claim(node, &cuda_object_class, self, "cuda", parent);
    adb_mcu_attach(&self->mcu, self->object);
    return self->object;
}

// The node, or NULL (see the header).
struct object *cuda_object(cuda_t *self) {
    return self ? self->object : NULL;
}
