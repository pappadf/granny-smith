// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// adb_mcu_link.c
// The engine of the ADB microcontrollers.  See adb_mcu_link.h.

#include "adb_mcu_link.h"

#include "log.h"
#include "object.h"

#include <string.h>

// Give up on a host that never takes the attention byte.  Without this the
// transport sits in SENDING for the rest of the run, and since unsolicited
// traffic waits for an idle link, the 1-second tick and ADB auto-poll both
// stop: no clock, no keyboard, no mouse.  Bounded from both sides by real
// guests:
//   * AIX's Cuda transport on the Network Server sends a Talk R3 from its
//     keyboard configuration and comes back for the reply 5.4 ms later;
//     a 5 ms watchdog reaped it first, the driver synced three times to
//     recover and the keyboard never spoke.  So: longer than that.
//   * MkLinux DR3 on the TNT Macintoshes inherits the Booter's last
//     unread response at the hand-off; a watchdog long enough for that
//     response to outlive the hand-off (1 s certainly does) delivers it
//     to the kernel's driver, whose keyboard then never works
//     (mklinux-boot, pm7500).  So: shorter than the hand-off.
// On Egret, measured by timing a send to the first port-B edge across every
// row of suite-iisi and suite-quadra, the slowest attention-to-engagement
// latency is under 1 ms (IIsi worst 969 us, Q900 435 us), 20x inside it.
#define ADB_MCU_SEND_ABANDON_NS 20000000.0

// The same bound for a packet nobody asked for, an auto-poll's data or the
// 1-second tick.  The firmware holds TREQ until the host engages, and the
// hand-offs above do not apply: only a driver that turned the source on gets
// one.  Mac OS 8.1's LocalTalk driver sits at IPL 1 for the wire time of each
// frame it sends (21 ms for 592 bytes); a packet withdrawn from under its
// pending SR interrupt leaves the CudaMgr a session with TREQ high, and it
// never serves the chip again.  So: longer than any masked stretch, a safety
// net for a driver that is gone.
#define ADB_MCU_UNSOLICITED_ABANDON_NS 1000000000.0

// Delay before re-presenting a reaped or sync-aborted response: long enough
// to clear the host's driver-install window (the TNT ROM enables its SR
// interrupt ~5.7 ms after its sync; re-presenting inside that window would
// let the watchdog reap the reply again).
#define ADB_MCU_RESEND_DELAY_NS 2000000.0

// The 1-second tick
#define ADB_MCU_TICK_NS 1000000000.0

static void autopoll_arm(adb_mcu_t *m);
static bool autopoll_collect(adb_mcu_t *m);

// === Packet helpers ==========================================================

int adb_mcu_put_header(uint8_t *tx, uint8_t pkt_type, uint8_t flags, uint8_t cmd) {
    tx[0] = 0x00; // attention byte (discarded by the host)
    tx[1] = pkt_type;
    tx[2] = flags;
    tx[3] = cmd;
    return 4;
}

int adb_mcu_put_seconds(uint8_t *tx, int n, uint32_t secs) {
    tx[n++] = (uint8_t)(secs >> 24);
    tx[n++] = (uint8_t)(secs >> 16);
    tx[n++] = (uint8_t)(secs >> 8);
    tx[n++] = (uint8_t)secs;
    return n;
}

// === The transport ===========================================================

// Send the packet in tx, giving up after `bound_ns` on a host that never
// takes the attention byte; any transport progress cancels the watchdog.
static void send_bounded(adb_mcu_t *m, double bound_ns) {
    m->represented = false; // a fresh presentation (the resend path re-flags)
    m->state = ADB_MCU_SENDING;
    m->tx_idx = 0;
    m->ops->present(m->chip);
    m->send_timeout_pending = true;
    remove_event(m->sched, m->ev_sendto);
    scheduler_new_cpu_event(m->sched, m->ev_sendto, 0, 0, (uint64_t)bound_ns);
}

void adb_mcu_send(adb_mcu_t *m) {
    send_bounded(m, ADB_MCU_SEND_ABANDON_NS);
}

void adb_mcu_send_progress(adb_mcu_t *m) {
    if (!m->send_timeout_pending)
        return;
    m->send_timeout_pending = false;
    remove_event(m->sched, m->ev_sendto);
}

void adb_mcu_schedule_resend(adb_mcu_t *m) {
    remove_event(m->sched, m->ev_resend);
    scheduler_new_cpu_event(m->sched, m->ev_resend, 0, 0, (uint64_t)ADB_MCU_RESEND_DELAY_NS);
}

// The host never took the attention byte: return the transport to idle, as
// the firmware's own transaction timeout does.  The response itself is NOT
// thrown away (a tick aside): a host that is merely busy -- Mac OS 8.1
// legitimately sits at IPL 1 for >100 ms spin-waiting on serial DMA -- must
// still get its data.  An auto-poll packet's ADB data was consumed from the
// device queue when the packet was built, so dropping it loses real input;
// worse, the attention byte already reached the VIA SR, and 8.1's CudaMgr
// folds that orphan byte into its next receive session, desynchronizing the
// ADB stream.  So: reap the transport, park the packet, re-present it once
// the bus settles.
static void sendto_event(void *source, uint64_t data) {
    (void)data;
    adb_mcu_t *m = (adb_mcu_t *)source;
    if (!m->send_timeout_pending)
        return;
    m->send_timeout_pending = false;
    if (m->state != ADB_MCU_SENDING || m->tx_idx != 0)
        return;
    m->state = ADB_MCU_IDLE;
    m->ops->abandon(m->chip);
    if (m->tx[1] == ADB_MCU_PKT_TICK) {
        LOG_WITH_OBJ(m->log, m->object, 1, "tick unclaimed by host - transport reset to idle, tick dropped");
        return;
    }
    if (m->tx[1] == ADB_MCU_PKT_ADB && (m->tx[2] & ADB_MCU_FLAG_AUTOPOLL) && m->tx_len <= (int)sizeof(m->ap.pkt)) {
        // An auto-poll packet goes back to `ap`, out of tx, ahead of a packet
        // the next auto-poll Talk built meanwhile: left in tx, the next
        // packet built there -- a command reply, a tick -- would overwrite it
        // and the key transitions in it would be lost
        LOG_WITH_OBJ(m->log, m->object, 1,
                     "autopoll packet unclaimed by host - transport reset to idle, parked ahead of new data");
        adb_mcu_autopoll_requeue(&m->ap, m->tx, m->tx_len);
    } else {
        LOG_WITH_OBJ(m->log, m->object, 1,
                     "response unclaimed by host - transport reset to idle, parked for re-presentation");
        m->resend_pending = true;
    }
    adb_mcu_schedule_resend(m);
}

// Re-present a reaped (or sync-aborted) response once the bus has settled:
// the attention byte goes out again.  A command the host started in the
// meantime supersedes the stale reply (adb_mcu_process_command clears the
// flag), and so does a later reap of a different packet.
static void resend_event(void *source, uint64_t data) {
    (void)data;
    adb_mcu_t *m = (adb_mcu_t *)source;
    if (!m->resend_pending) {
        if (m->ops->link_free(m->chip))
            adb_mcu_present_parked(m);
        return;
    }
    m->resend_pending = false;
    // Every parkable packet carries the 4-byte RespHeader; the 2-byte tick is
    // the one packet that is dropped rather than parked
    if (m->state != ADB_MCU_IDLE || m->tx_len < 4)
        return; // the host moved on (or a later sync flushed the queue)
    LOG_WITH_OBJ(m->log, m->object, 2, "re-presenting the parked response (%d bytes)", m->tx_len);
    adb_mcu_send(m);
    m->represented = true;
    // No watchdog on a re-presented reply: the host is mid-driver-install
    // with interrupts masked -- which is WHY it missed the first presentation
    // -- and the reply must survive until the unmask.  A later command (or a
    // Cuda sync) still clears it.
    adb_mcu_send_progress(m);
}

// A completed ADB command packet (rx = [adbPkt, adbCmd, listen...]): run it
// on the bus and send the reply packet.
static void process_adb(adb_mcu_t *m) {
    uint8_t cmd = (m->rx_len >= 2) ? m->rx[1] : 0;
    uint8_t out[8];
    int n_out = 0;
    bool ok = false;
    // A truncated packet (rx_len 0 or 1) has no Listen data
    int data_len = m->rx_len - 2;
    if (data_len < 0)
        data_len = 0;
    if (m->adb)
        ok = adb_transact(m->adb, cmd, &m->rx[2], data_len, out, &n_out);
    int n = adb_mcu_put_header(m->tx, ADB_MCU_PKT_ADB, ok ? 0 : ADB_MCU_FLAG_TIMEOUT, cmd);
    for (int i = 0; i < n_out && n < ADB_MCU_TX_MAX; i++)
        m->tx[n++] = out[i];
    m->tx_len = n;
    LOG_WITH_OBJ(m->log, m->object, 3, "ADB cmd $%02X -> %d bytes%s", cmd, n_out, ok ? "" : " (no device)");
    adb_mcu_send(m);
}

// The pseudo-commands both chips answer alike; the reply's length.
static int common_pseudo(adb_mcu_t *m, uint8_t cmd, const uint8_t *data, int data_len, int n) {
    switch (cmd) {
    case ADB_MCU_CMD_RDTIME: {
        uint32_t secs = m->rtc.ops->get_seconds(m->rtc.peer);
        LOG_WITH_OBJ(m->log, m->object, 3, "RdTime -> $%08X", secs);
        n = adb_mcu_put_seconds(m->tx, n, secs);
        break;
    }
    case ADB_MCU_CMD_WRTIME:
        if (data_len >= 4)
            m->rtc.ops->set_seconds(m->rtc.peer, RD_BE32(data));
        break;
    case ADB_MCU_CMD_RD6805: {
        // Rd6805addr addr.W: read the MCU's address space.  Both parts keep
        // the 256 bytes of parameter RAM inside the MCU at $100-$1FF rather
        // than in a separate RTC chip, so the ROM's _ReadXPRam issues Read6805
        // (not ReadPRAM): a read of $1xx returns PRAM byte $xx.  Open-ended,
        // like RdPram -- the host stops it once it has enough bytes.
        uint16_t addr = (data_len >= 2) ? RD_BE16(data) : 0;
        LOG_WITH_OBJ(m->log, m->object, 4, "Rd6805 addr=$%04X", addr);
        for (int i = 0; i < 256 && n < ADB_MCU_TX_MAX; i++) {
            uint16_t a = (uint16_t)(addr + i);
            m->tx[n++] = (a >= 0x100 && a <= 0x1FF) ? m->rtc.ops->pram_read(m->rtc.peer, (uint8_t)a) : 0;
        }
        break;
    }
    case ADB_MCU_CMD_RDPRAM: {
        // RdPram addr.W: stream PRAM bytes from `addr`; the host stops it
        // once it has enough (open-ended).
        uint16_t addr = (data_len >= 2) ? RD_BE16(data) : 0;
        for (int i = 0; i < 256 && n < ADB_MCU_TX_MAX; i++)
            m->tx[n++] = m->rtc.ops->pram_read(m->rtc.peer, (uint8_t)(addr + i));
        break;
    }
    case ADB_MCU_CMD_WR6805:
        // Wr6805Addr addr.W data...: only the PRAM window ($100-$1FF) is
        // backed by storage (see Rd6805)
        if (data_len >= 2) {
            uint16_t addr = RD_BE16(data);
            for (int i = 2; i < data_len; i++) {
                uint16_t a = (uint16_t)(addr + (i - 2));
                if (a >= 0x100 && a <= 0x1FF)
                    m->rtc.ops->pram_write(m->rtc.peer, (uint8_t)a, data[i]);
            }
        }
        break;
    case ADB_MCU_CMD_WRPRAM:
        // WrPram addr.W data...: the bytes into PRAM
        if (data_len >= 2) {
            uint16_t addr = RD_BE16(data);
            for (int i = 2; i < data_len; i++)
                m->rtc.ops->pram_write(m->rtc.peer, (uint8_t)(addr + (i - 2)), data[i]);
        }
        break;
    case ADB_MCU_CMD_APOLL:
        m->autopoll_enabled = (data_len >= 1) ? (data[0] != 0) : true;
        LOG_WITH_OBJ(m->log, m->object, 2, "APoll -> autopoll %s", m->autopoll_enabled ? "on" : "off");
        adb_mcu_service(m); // data that arrived while it was off
        break;
    case ADB_MCU_CMD_SETAUTO:
        // Setting an autopoll rate implies autopoll is wanted.
        m->autopoll_enabled = true;
        if (data_len >= 1)
            m->autopoll_ms = data[0];
        adb_mcu_service(m);
        break;
    case ADB_MCU_CMD_RDAUTO:
        m->tx[n++] = m->autopoll_ms ? m->autopoll_ms : (uint8_t)(ADB_POLL_PERIOD_NS / 1000000);
        break;
    case ADB_MCU_CMD_PWRDOWN:
        // The supply switches off where the board connects the output (a
        // soft-power machine); elsewhere the OS goes on to its "It is now
        // safe to switch off" box
        LOG_WITH_OBJ(m->log, m->object, 2, "PwrDown");
        pulse_fire(&m->power_off, 0);
        break;
    case ADB_MCU_CMD_WRDFAC:
    case ADB_MCU_CMD_NOP:
    default:
        // Accepted commands with no modelled behaviour: header-only
        // acknowledgement.
        break;
    }
    return n;
}

// A completed pseudo-command packet (rx = [pseudoPkt, cmd, data...]): the
// chip's own commands first, then the common ones.
static void process_pseudo(adb_mcu_t *m) {
    uint8_t cmd = (m->rx_len >= 2) ? m->rx[1] : ADB_MCU_CMD_NOP;
    const uint8_t *data = &m->rx[2];
    int data_len = m->rx_len - 2;
    if (data_len < 0)
        data_len = 0;
    LOG_WITH_OBJ(m->log, m->object, 4, "pseudo cmd=$%02X data_len=%d", cmd, data_len);

    int n = adb_mcu_put_header(m->tx, ADB_MCU_PKT_PSEUDO, 0, cmd);
    int r = m->ops->pseudo ? m->ops->pseudo(m->chip, cmd, data, data_len, n) : ADB_MCU_NOT_MINE;
    if (r == ADB_MCU_SENT)
        return; // the chip sent a packet of its own (an error packet)
    if (r == ADB_MCU_NOT_MINE)
        r = common_pseudo(m, cmd, data, data_len, n);
    m->tx_len = r;
    adb_mcu_send(m);
}

void adb_mcu_process_command(adb_mcu_t *m) {
    m->resend_pending = false; // a new command supersedes a stale reply
    uint8_t pkt_type = (m->rx_len >= 1) ? m->rx[0] : ADB_MCU_PKT_PSEUDO;
    LOG_WITH_OBJ(m->log, m->object, 3, "command pkt type=$%02X len=%d", pkt_type, m->rx_len);
    switch (pkt_type) {
    case ADB_MCU_PKT_ADB:
        process_adb(m);
        break;
    case ADB_MCU_PKT_PSEUDO:
        process_pseudo(m);
        break;
    default:
        // Unknown packet type: a header-only acknowledgement, so the host's
        // reader does not hang
        m->tx_len = adb_mcu_put_header(m->tx, m->ops->echo_unknown_type ? pkt_type : ADB_MCU_PKT_PSEUDO, 0,
                                       (m->rx_len >= 2) ? m->rx[1] : 0);
        adb_mcu_send(m);
        break;
    }
}

// === Unsolicited packets ======================================================

// The auto-poll packet waiting in `ap`.  It waits there from the end of its
// ADB Talk until the link is free (adb_mcu_service), and goes back there if
// the host leaves it unclaimed: it holds ADB data already taken from the
// device queue, and left in tx it would be overwritten by the next packet
// built there -- a command reply, a tick -- and the keystrokes in it lost.
// The firmware's output queue does not work that way: the undelivered packet
// is still at its head, behind any command the host runs meanwhile.  No new
// Talk starts while it waits, and the tick yields to it.
bool adb_mcu_present_parked(adb_mcu_t *m) {
    if (!m->ap.len)
        return false;
    m->tx_len = adb_mcu_autopoll_take(&m->ap, m->tx);
    LOG_WITH_OBJ(m->log, m->object, 3, "sending the auto-poll packet (%d bytes)", m->tx_len);
    send_bounded(m, ADB_MCU_UNSOLICITED_ABANDON_NS);
    return true;
}

// The 1-second tick: it drives the OS one-second timer (the job VIA1 CA2 does
// on the VIA-ADB machines).  It yields to a parked auto-poll packet, and to a
// reaped reply waiting in tx for its re-presentation.
static void tick_event(void *source, uint64_t data) {
    (void)data;
    adb_mcu_t *m = (adb_mcu_t *)source;
    if (m->onesec_enabled && m->ops->link_free(m->chip) && !m->resend_pending && !adb_mcu_present_parked(m)) {
        if (m->ops->tick) {
            m->tx_len = m->ops->tick(m->chip, m->tx);
        } else {
            m->tx[0] = 0x00; // attention
            m->tx[1] = ADB_MCU_PKT_TICK;
            m->tx_len = 2;
        }
        send_bounded(m, ADB_MCU_UNSOLICITED_ABANDON_NS);
    }
    scheduler_new_cpu_event(m->sched, m->ev_tick, 0, 0, (uint64_t)ADB_MCU_TICK_NS);
}

// ADB auto-poll, as the host sees it (adb.h): while auto-poll is on and a
// device has data, the chip runs a Talk R0 -- at once on a quiet bus, else a
// poll period after the last -- and when it completes, the reply becomes an
// unsolicited adbPkt with the auto-poll flag set, which waits in `ap` until
// the link to the host is free.  Nothing runs on a quiet bus.
void adb_mcu_service(adb_mcu_t *m) {
    if (m->ap.len) {
        // A reaped reply waiting to be re-presented goes first; a busy link
        // leaves the packet waiting for the next call
        if (m->ops->link_free(m->chip) && !m->resend_pending)
            adb_mcu_present_parked(m);
        return;
    }
    autopoll_arm(m);
}

// The auto-poll Talk has completed: the reply is the chip's to pass on
// (unless auto-poll was turned off meanwhile: the data stays in the device).
static void adb_talk_event(void *source, uint64_t data) {
    (void)data;
    adb_mcu_t *m = (adb_mcu_t *)source;
    if (autopoll_collect(m))
        adb_mcu_service(m);
}

// === Auto-poll: the Talk ======================================================

// Start the next auto-poll Talk if auto-poll is on, no Talk is running and a
// device has data: once the host's poll period is up since the last one,
// plus the Talk's own bus time.
static void autopoll_arm(adb_mcu_t *m) {
    adb_mcu_autopoll_t *ap = &m->ap;
    if (!m->autopoll_enabled || !m->adb || ap->talk_pending)
        return;
    // Neither chip models a host-set polling mask (Egret has no WrDevList;
    // Cuda's host can read the device list but not set one), so 0 means
    // every address is eligible, and the scan finds the devices wherever
    // Listen R3 has most recently moved them.
    uint64_t talk_ns = adb_autopoll_talk_ns(m->adb, 0, ap->mru);
    if (!talk_ns)
        return; // no device has data
    // The Talk starts once the host's poll period is up since the last one.
    uint64_t period = m->autopoll_ms ? (uint64_t)m->autopoll_ms * 1000000ULL : ADB_POLL_PERIOD_NS;
    adb_poll_schedule(m->sched, m->ev_adb_talk, &ap->talk_start_ns, &ap->talk_pending, period, talk_ns);
}

// The Talk has completed: build the unsolicited adbPkt from the device's
// reply.  False when auto-poll was turned off meanwhile or a packet is
// already waiting -- the data stays in the device and the chip has nothing
// to service; true otherwise (even when no device answered).
static bool autopoll_collect(adb_mcu_t *m) {
    adb_mcu_autopoll_t *ap = &m->ap;
    ap->talk_pending = false;
    if (!m->autopoll_enabled || !m->adb || ap->len)
        return false;
    uint8_t cmd;
    uint8_t out[8];
    int out_len = 0;
    if (adb_autopoll_next(m->adb, 0, &ap->mru, &cmd, out, &out_len)) {
        int n = adb_mcu_put_header(ap->pkt, ADB_MCU_PKT_ADB, ADB_MCU_FLAG_AUTOPOLL, cmd);
        for (int i = 0; i < out_len && n < ADB_MCU_AP_MAX; i++)
            ap->pkt[n++] = out[i];
        ap->len = n;
    }
    return true;
}

// === The auto-poll queue ======================================================

int adb_mcu_autopoll_take(adb_mcu_autopoll_t *ap, uint8_t *tx) {
    int n = ap->len;
    if (!n)
        return 0;
    memcpy(tx, ap->pkt, (size_t)n);
    memcpy(ap->pkt, ap->behind, (size_t)ap->behind_len);
    ap->len = ap->behind_len;
    ap->behind_len = 0;
    return n;
}

void adb_mcu_autopoll_requeue(adb_mcu_autopoll_t *ap, const uint8_t *pkt, int len) {
    if (len <= 0 || len > ADB_MCU_AP_MAX)
        return;
    // At most one was built while the unclaimed one was out: collect
    // builds none while a packet waits.  It keeps its place behind.
    if (ap->len) {
        memcpy(ap->behind, ap->pkt, (size_t)ap->len);
        ap->behind_len = ap->len;
    }
    memcpy(ap->pkt, pkt, (size_t)len);
    ap->len = len;
}

void adb_mcu_autopoll_drop(adb_mcu_autopoll_t *ap) {
    ap->len = 0;
    ap->behind_len = 0;
}

// === The microcontrollers' device selection ==================================

// True if this address may be polled under `mask`.  A zero mask means the
// host has not installed one, so nothing is excluded.
static bool autopoll_addr_enabled(uint16_t mask, uint8_t addr) {
    return mask == 0 || (mask & (1u << addr)) != 0;
}

// What autopoll_first_with_data returns when no address has data.
#define ADB_ADDR_NONE (-1)

// The first address from `first` round that may be polled under `mask` and
// has data, or -1.
static int autopoll_first_with_data(const adb_t *adb, uint16_t mask, uint8_t first) {
    for (int step = 0; step < 16; step++) {
        uint8_t addr = (uint8_t)((first + step) & 0x0F);
        if (autopoll_addr_enabled(mask, addr) && adb_device_has_data(adb, addr))
            return addr;
    }
    return ADB_ADDR_NONE;
}

// Which address an auto-poll would hear from now, or -1.
static int autopoll_pick(const adb_t *adb, uint16_t enable_mask, uint8_t mru_in) {
    uint8_t mru = (uint8_t)(mru_in & 0x0F);

    // The Apple IOP ADB Driver ERS:
    // "it will poll the most recently used device (which has its polling
    // enable bit set) until it receives data, or until another device asserts
    // Service Request.  To handle a service request, it will start polling
    // all of the other devices ... in most recently used order until it hits
    // one that returns data.  If after polling all of the enabled devices,
    // SRQ is active, and no data was received from any of the devices, SRQ
    // polling will continue, polling ALL device addresses, ignoring the
    // enable mask."
    //
    // Three clauses, three scans.  The only liberty taken is that the ERS's
    // per-address MRU CHAIN collapses to "start at the MRU address and go
    // round": the chain is permuted only by which device replied, and with
    // no SRQ line to make the intermediate hops observable, the order in
    // which empty addresses are visited cannot be seen by any guest.  What
    // IS observable -- who is re-polled, and who wins when two devices have
    // data at once -- is exactly what the clauses below decide.
    //
    // Honouring the SRQ clause matters, and is not pedantry: without it the
    // rule is "re-poll the MRU device", and a mouse in continuous motion
    // always has data, so typing while dragging would never be delivered.
    // A key and a button change waiting together, both free to be heard: the
    // one the user made first (adb_next_input).  On a real bus they hardly
    // ever wait together, and the clauses below would then tell them in an
    // order that has nothing to do with the user's.
    int next = adb_next_input(adb);
    if (next >= 0 && autopoll_addr_enabled(enable_mask, (uint8_t)next) &&
        (next == mru || !adb_device_has_data(adb, mru) || adb_srq_from(adb, (uint8_t)next)))
        return next;

    if (autopoll_addr_enabled(enable_mask, mru) && adb_device_has_data(adb, mru) && !adb_srq(adb, enable_mask, mru))
        return mru; // Clause 1: the MRU device, and nobody else is asking.

    // Clause 2: somebody else is asking (or the MRU has nothing) -- walk the
    // others, MRU-relative, starting past the MRU address.
    int answered = autopoll_first_with_data(adb, enable_mask, (uint8_t)((mru + 1) & 0x0F));

    // Clause 3: nothing enabled answered.  If an address outside the mask has
    // data, SRQ is still asserted as far as the bus is concerned, so poll
    // everything.  (Skipped when there is no mask: that scan just ran.)
    if (answered < 0 && enable_mask != 0)
        answered = autopoll_first_with_data(adb, 0, (uint8_t)((mru + 1) & 0x0F));
    return answered;
}

uint64_t adb_autopoll_talk_ns(const adb_t *adb, uint16_t enable_mask, uint8_t mru) {
    int addr = adb ? autopoll_pick(adb, enable_mask, mru) : -1;
    return addr < 0 ? 0 : adb_talk_ns(adb_report_bytes(adb, (uint8_t)addr));
}

bool adb_autopoll_next(adb_t *adb, uint16_t enable_mask, uint8_t *mru, uint8_t *cmd_out, uint8_t *out_data,
                       int *len_out) {
    if (!adb || !mru || !cmd_out || !out_data || !len_out)
        return false;
    int addr = autopoll_pick(adb, enable_mask, *mru);
    if (addr < 0)
        return false;
    uint8_t cmd = (uint8_t)((addr << 4) | 0x0C); // Talk register 0
    int n = 0;
    if (!adb_transact(adb, cmd, NULL, 0, out_data, &n) || n <= 0)
        return false;
    *cmd_out = cmd;
    *len_out = n;
    *mru = (uint8_t)addr;
    return true;
}

// === Lifecycle =================================================================

// The checkpointed plain-data prefix, up to the first pointer
CHECKPOINT_PREFIX(adb_mcu_t, ops);

void adb_mcu_init(adb_mcu_t *m, void *chip, const adb_mcu_ops_t *ops, struct log_gate *log, adb_t *adb,
                  struct scheduler *sched) {
    memset(m, 0, sizeof *m);
    m->log = log;
    m->ops = ops;
    m->chip = chip;
    m->adb = adb;
    m->sched = sched;
    m->rtc = (rtc_store_t){.ops = &rtc_store_none}; // unconnected until the board connects it
    m->state = ADB_MCU_IDLE;
    // Auto-poll and the 1-second tick both start OFF: a real Egret or Cuda
    // sends nothing unsolicited until the host enables it.  SR interrupts
    // before the OS has installed its vectors -- e.g. during the ROM's
    // destructive RAM test, which transiently XORs the vector table -- would
    // derail the CPU through a corrupted Level-1 vector.
    if (sched) {
        m->ev_tick = scheduler_new_event_type(sched, m, "tick", &tick_event);
        m->ev_adb_talk = scheduler_new_event_type(sched, m, "adb_talk", &adb_talk_event);
        m->ev_sendto = scheduler_new_event_type(sched, m, "sendto", &sendto_event);
        m->ev_resend = scheduler_new_event_type(sched, m, "resend", &resend_event);
    }
}

void adb_mcu_attach(adb_mcu_t *m, struct object *object) {
    m->object = object;
    // The engine's events are the chip's: saved under its node's path
    if (m->sched && object)
        scheduler_set_source_object(m->sched, m, object);
}

void adb_mcu_delete(adb_mcu_t *m) {
    if (m->sched) {
        scheduler_forget_source(m->sched, m);
        scheduler_forget_source(m->sched, m->chip);
    }
    adb_detach_bus(m->adb);
}

void adb_mcu_checkpoint(adb_mcu_t *m, checkpoint_t *cp) {
    checkpoint_save_prefix(cp, m, adb_mcu_t);
}

void adb_mcu_load(adb_mcu_t *m, checkpoint_t *cp) {
    checkpoint_load_prefix(cp, m, adb_mcu_t);
    // Lengths and indices come from a file the user supplies
    if (m->rx_len < 0 || m->rx_len > ADB_MCU_RX_MAX)
        m->rx_len = 0;
    if (m->tx_len < 0 || m->tx_len > ADB_MCU_TX_MAX)
        m->tx_len = 0;
    if (m->tx_idx < 0 || m->tx_idx > m->tx_len)
        m->tx_idx = 0;
    if (m->ap.len < 0 || m->ap.len > ADB_MCU_AP_MAX || m->ap.behind_len < 0 || m->ap.behind_len > ADB_MCU_AP_MAX)
        adb_mcu_autopoll_drop(&m->ap);
}

void adb_mcu_host_power_cycle(adb_mcu_t *m) {
    // The periodic tick stays armed: it tests the enable flags cleared here
    if (m->sched) {
        remove_event(m->sched, m->ev_sendto);
        remove_event(m->sched, m->ev_resend);
        remove_event(m->sched, m->ev_adb_talk);
    }
    m->ap.talk_pending = false;
    m->ap.mru = 0;
    adb_mcu_autopoll_drop(&m->ap);
    m->state = ADB_MCU_IDLE;
    m->rx_len = 0;
    m->tx_len = 0;
    m->tx_idx = 0;
    m->send_timeout_pending = false;
    m->resend_pending = false;
    m->represented = false;
    m->autopoll_enabled = false;
    m->onesec_enabled = false;
}

void adb_mcu_power_on(adb_mcu_t *m) {
    if (m->sched && !has_event(m->sched, m->ev_tick))
        scheduler_new_cpu_event(m->sched, m->ev_tick, 0, 0, (uint64_t)ADB_MCU_TICK_NS);
}
