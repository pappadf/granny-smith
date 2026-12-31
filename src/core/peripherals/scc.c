// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// scc.c
// Zilog Z8530 SCC (Serial Communications Controller) emulation.

#include "scc.h"
#include "description.h"

#include "checkpoint.h"
#include "cpu.h"
#include "gs_assert.h"
#include "log.h"
#include "object.h"
#include "object_order.h"
#include "platform.h"
#include "scheduler.h"
#include "system.h"
#include "system_internal.h"
#include "value.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SDLC_MAX_FRAME 1024
// Room for the largest SDLC frame plus its CRC trailer (SCC_RX_TRAILER_BYTES)
#define RX_BUF_SIZE            (SDLC_MAX_FRAME + 2)
#define TX_BUF_SIZE            1024
#define RX_PENDING_QUEUE_DEPTH 8
// Host-side transmit capture: one boot's worth of console text per channel.
// A guest that prints faster than the driving script drains loses the tail,
// which `sent_dropped` reports rather than hiding.
#define SENT_BUF_SIZE 65536
// Host-side receive queue: text a script sends (`receive`) waits here and
// goes onto the line one character time apart, as a terminal would send it.
#define LINE_IN_SIZE 4096

LOG_CLASS(z8530, .role = "serial");

// Forward declarations — class descriptors are at the bottom of the file but
// scc_init / scc_delete reference them.
extern const class_desc_t scc_class;
static const class_desc_t scc_channel_class;

static inline bool scc_should_log(int level) {
    return LOG_ENABLED(level);
}

// Emit a short hexdump preview for SDLC frames so AppleTalk traces stay readable
static void log_frame_preview(int level, const char *label, const uint8_t *data, size_t len) {
    if (!scc_should_log(level))
        return;

    if (!data || len == 0) {
        LOG(level, "%s len=%zu (no data)", label ? label : "frame", len);
        return;
    }

    size_t preview = len < 12 ? len : 12;
    char hex[3 * 12 + 1];
    size_t offset = 0;
    for (size_t i = 0; i < preview && offset < sizeof(hex); ++i) {
        int written = snprintf(hex + offset, sizeof(hex) - offset, "%02X%s", data[i], (i + 1 < preview) ? " " : "");
        if (written <= 0)
            break;
        offset += (size_t)written;
    }
    if (offset >= sizeof(hex))
        hex[sizeof(hex) - 1] = '\0';
    else
        hex[offset] = '\0';

    LOG(level, "%s len=%zu bytes=%s%s", label ? label : "frame", len, hex, (len > preview) ? " ..." : "");
}

struct scc_channel;
typedef struct scc_channel scc_channel_t;

struct scc_channel {

    int pointer;
    int index;

    uint8_t wr[16];
    uint8_t rr[16];

    // transmit buffer
    struct {
        uint8_t buf[TX_BUF_SIZE];
        int len;
    } tx;

    // receive buffer
    struct {
        uint8_t buf[RX_BUF_SIZE];
        size_t head, tail;
    } rx;

    // incoming sdlc frame
    struct {
        uint8_t buf[SDLC_MAX_FRAME];
        size_t len;
    } sdlc_in;

    struct {
        struct {
            size_t len;
            uint8_t buf[SDLC_MAX_FRAME];
        } frames[RX_PENDING_QUEUE_DEPTH];
        int head;
        int tail;
        int count;
    } pending_rx;

    // Baud Rate Generator state
    struct {
        uint16_t time_constant; // WR13:WR12
        uint16_t counter; // Current count
        bool enabled; // WR14 bit 0
        bool pclk_source; // WR14 bit 1 (0=RTxC, 1=PCLK)
    } brg;

    // previous DTR state for same-port CTS mirroring (loopback cable)
    bool loopback_prev_dtr;

    // A Special Receive Condition (SDLC end-of-frame) is latched: it raises
    // its own interrupt even in WR1 mode 1 ("first character or special")
    // and selects the "special" status code in RR2B until the Error Reset
    // command clears it.  Without this second interrupt a driver that got
    // its first-character interrupt and drained the FIFO never learns the
    // frame COMPLETED (the PDM native LocalTalk driver waits on exactly
    // this; the classic 68k .MPP polls and never needs it).
    bool rx_special;

    // The transmit buffer has become empty since the last Reset Tx Int
    // Pending (WR0 command 5): what a Tx interrupt reports.  The command
    // clears it and it stays clear until another character is written and
    // leaves the buffer, so a driver that resets the pending Tx interrupt
    // and later re-enables Tx interrupts with nothing to send gets none
    // (the Lisa OS RS-232 driver does exactly this in its interrupt path).
    // Set at reset: enabling Tx interrupts on a freshly reset, empty channel
    // interrupts once, which the Mac drivers use to prime their output.
    bool tx_ip_armed;

    // Receive interrupt on first character (WR1 mode 1): armed when the mode
    // is selected, by WR0 "Enable Int on Next Rx Character" and by a reset;
    // the first character received (or already in the FIFO) then raises the
    // receive IP, and removing that character disarms it (Z8530 UM 2.4.7.3).
    bool rx_first_armed;

    // The receive FIFO holds only the CRC trailer of an SDLC frame whose
    // end-of-frame character has been read (rx_in_trailer).  Set by rr8 at
    // End of Frame, cleared when the FIFO drains or the next frame arrives;
    // Error Reset does not clear it.
    bool rx_trailer;

    scc_t *scc;
};

// The far end's sender for `receive`: a ring of bytes still to go down the
// line, and whether the next one's character time is already scheduled.
typedef struct {
    uint8_t buf[LINE_IN_SIZE];
    uint32_t head, len;
    bool armed;
} line_in_t;

struct scc {

    scc_channel_t ch[2];

    struct scheduler *scheduler;
    sched_event_t ev_brg, ev_tx, ev_line_in, ev_tx_eom, ev_rx_abort; // its event types (scheduler handles)

    // The interrupt output (scc_irq): a computed line, its level the
    // enabled RR3 sources with WR9 MIE
    line_t irq;
    // A received byte or frame landed (scc_rx_arrived): the word is the
    // channel index, 0 = A
    pulse_t rx_arrived;

    // Where the guest's LocalTalk frames go (scc_set_frame_sink)
    scc_frame_fn frame_sink;
    void *frame_ctx;

    // A front end that runs channel B's LocalTalk link (scc_set_sdlc_divert)
    const scc_sdlc_divert_t *divert;
    void *divert_ctx;

    // BRG source clock frequencies (Hz); 0 = use CPU cycles directly
    uint32_t pclk_hz;
    uint32_t rtxc_hz;

    // External loopback: port A TX → port B RX, port B TX → port A RX
    bool external_loopback;

    // The far end of each port's cable.  Outside scc_channel_t so a channel
    // reset keeps it -- it is the cable's, not the chip's.
    //   - The host file its transmitted bytes go to (scc_set_output): host
    //     state, not checkpointed.
    //   - The input pins the cable drives (scc_set_input_pin): the chip's
    //     saved copy of its inputs.  `pins_driven` is a mask of
    //     (1 << scc_pin_t); `pins_level` the asserted ones.
    //   - The port peer's two lines into this port, present and ready
    //     (scc_port_present_in, scc_port_ready_in): the chip's saved copies.
    //   - How the board wires the port's ready input (scc_wire_port_ready):
    //     static wiring, set when the machine is built.
    struct {
        FILE *out;
        char *out_path;
        uint8_t pins_driven;
        uint8_t pins_level;
        bool peer_present;
        bool peer_ready;
        struct {
            bool wired;
            scc_pin_t pin;
            bool level; // the pin's level when the port's device is ready
            bool driven_empty; // driven (not ready) with nothing on the cable
        } ready_in;
        scc_port_rx_t rx; // the receiver context of the peer's lines
        // The far end's sender (`receive`).  Checkpointed with the chip
        // (scc_checkpoint): a restore mid-line goes on sending where the save
        // left off.
        line_in_t line_in;
    } port[2];

    // The device at the far end of both ports' cables (scc_set_port_peer):
    // static wiring; which port it is on is its own state, told by its lines.
    const scc_port_peer_t *peer;
    void *peer_ctx;

    // Host-side transmit capture, one per channel: every byte the guest hands
    // to WR8, kept until a driving script drains it with `scc.<ch>.sent()`.
    // Not part of the chip and not checkpointed — it is a wire tap, so a guest
    // reset leaves what was already printed alone.
    struct {
        uint8_t buf[SENT_BUF_SIZE];
        size_t len;
        uint64_t dropped; // bytes lost because nobody drained in time
    } sent[2];

    // Bytes wr8 dropped because the synchronous framing buffer (tx.buf) was full;
    // the first drop per channel is logged at level 1.  Not checkpointed.
    uint64_t tx_dropped[2];

    // Object-tree nodes — lifetime tied to scc_init / scc_delete.
    struct object *object; // top-level scc node
    struct object *channel_a; // scc.a child
    struct object *channel_b; // scc.b child
};

#define SDLC_MODE(ch) ((ch->wr[4] >> 4 & 3) == 2)
// WR4 bits 3:2 (stop bits) non-zero select asynchronous mode
#define ASYNC_MODE(ch) (((ch)->wr[4] >> 2 & 3) != 0)
#define TX_EMPTY(ch)   (ch->tx.len == 0)
// The receive buffer is linear, not a ring: bytes occupy buf[tail..head),
// with 0 <= tail <= head <= RX_BUF_SIZE always.  Readers consume only when
// non-empty (so RX_LEN cannot underflow), both indices drop back to 0 when it
// drains, and rx_push() slides the live bytes down when the end is reached.
#define RX_EMPTY(ch) (ch->rx.head == ch->rx.tail)
#define RX_LEN(ch)   (ch->rx.head - ch->rx.tail)
// A delivered SDLC frame occupies data + this many CRC trailer bytes in the FIFO.
#define SCC_RX_TRAILER_BYTES 2
#define RX_ENABLED(ch)       (ch->wr[3] & 1)

// transmit/receive buffer status and external status
#define RR0_BREAK_ABORT       0x80
#define RR0_TX_UNDERRUN_EOM   0x40
#define RR0_CTS               0x20
#define RR0_SYNC_HUNT         0x10
#define RR0_DCD               0x08
#define RR0_TX_BUFFER_EMPTY   0x04
#define RR0_ZERO_COUNT        0x02
#define RR0_RX_CHAR_AVAILABLE 0x01

// special receive condition status
#define RR1_END_OF_FRAME 0x80
#define RR1_RX_OVERRUN   0x20
// SDLC residue code for 8 bits per character, no residue (the I-field ends
// on a character boundary): bits 3/2/1 = 0/1/1 (Z8530 UM Table 5-12).  A
// good frame's EOF status therefore reads $87 (EOF | residue | All Sent),
// CRC clear.  Strict LocalTalk drivers (the PDM native port driver)
// validate the full status byte and discard frames whose residue says the
// I-field ended mid-character; the classic 68k .MPP only checks CRC.
#define RR1_RESIDUE_8BIT 0x06

// interrupt pending register (only in ch a - always 0 in ch b)
#define RR3_CHANNEL_B_EXT 0x01
#define RR3_CHANNEL_B_TX  0x02
#define RR3_CHANNEL_B_RX  0x04
#define RR3_CHANNEL_A_EXT 0x08
#define RR3_CHANNEL_A_TX  0x10
#define RR3_CHANNEL_A_RX  0x20

// transmit/receive interrupt and data transfer mode definition
#define WR1_EXT_STAT_INT 0x01 // External/Status Interrupt Enable (Zilog name)

// receive parameters and control
#define WR3_ENTER_HUNT_MODE 0x10
#define WR3_ADDRESS_SEARCH  0x04
#define WR3_RX_ENABLE       0x01

#define WR9_MIE         0x08
#define WR9_STATUS_HIGH 0x10

#define WR15_DCD           0x08
#define WR15_SYNC_HUNT     0x10
#define WR15_CTS           0x20
#define WR15_ZERO_COUNT_IE 0x02
#define WR15_TX_UNDERRUN   0x40
#define WR15_BREAK_ABORT   0x80

// One SDLC byte on a LocalTalk line (230.4 kbit/s)
#define SDLC_BYTE_NS 34722u

// forward declarations
static void reset_ch(scc_t *restrict scc, int ch);
static void update_irqs(scc_t *scc);
static void apply_input_pins(scc_t *restrict scc, int ch);
static void update_loopback_signals(scc_t *scc, int ch);
static void brg_start(scc_channel_t *ch);
static void brg_stop(scc_channel_t *ch);
static void rx_abort_schedule(scc_channel_t *ch);
static void rx_abort_cancel(scc_channel_t *ch);

// The RR0 bit each input pin reports in
static const uint8_t pin_rr0_bit[3] = {
    [SCC_PIN_DCD] = RR0_DCD, [SCC_PIN_SYNC] = RR0_SYNC_HUNT, [SCC_PIN_CTS] = RR0_CTS};

// The three interrupt sources of a channel, in RR3 order (lowest first):
// channel B's bits are 0-2, channel A's 3-5.
enum { IP_EXT = 0, IP_TX = 1, IP_RX = 2 };

static inline uint8_t ip_bit(const scc_channel_t *ch, int kind) {
    return (uint8_t)((ch->index ? 0x01u : 0x08u) << kind);
}

// Set or clear one of the channel's RR3 pending bits and recompute INT
static void ip_set(scc_channel_t *ch, int kind) {
    ch->scc->ch[0].rr[3] |= ip_bit(ch, kind);
    update_irqs(ch->scc);
}

static void ip_clear(scc_channel_t *ch, int kind) {
    ch->scc->ch[0].rr[3] &= (uint8_t)~ip_bit(ch, kind);
    update_irqs(ch->scc);
}

// An External/Status source changed: it becomes pending when its WR15 enable
// and the channel's External/Status master enable (WR1 bit 0) are both set.
static void ext_status_change(scc_channel_t *ch, uint8_t wr15_bit) {
    if ((ch->wr[15] & wr15_bit) && (ch->wr[1] & WR1_EXT_STAT_INT))
        ip_set(ch, IP_EXT);
}

// True while the receive FIFO holds only what follows a received SDLC
// frame's end-of-frame character: the CRC trailer the model leaves for the
// guest to read after it (check_rx).  On the chip End of Frame comes with the
// frame's last character, so nothing of the ended frame is left to be the
// "first character" of the next block; here the trailer still is.  Its bytes
// neither raise nor use up the first-character interrupt (rx_ip_update,
// rx_popped): the LocalTalk driver issues Enable Int on Next Rx Character
// after the end-of-frame Error Reset, and the next frame must interrupt.
static bool rx_in_trailer(const scc_channel_t *ch) {
    return ch->rx_trailer && !RX_EMPTY(ch);
}

// The receive IP, computed from the receive interrupt mode (WR1 bits 4:3,
// Z8530 UM 2.4.7): a latched Special Receive Condition in every mode but 0;
// in mode 2 (all characters) whenever a character is available; in mode 1
// (first character) when a character is available and the first-character
// latch is armed, the trailer of an ended SDLC frame excepted; in mode 3
// (special condition only) nothing else.
static void rx_ip_update(scc_channel_t *ch) {
    unsigned mode = ch->wr[1] >> 3 & 3;
    bool avail = (ch->rr[0] & RR0_RX_CHAR_AVAILABLE) != 0;
    bool first = mode == 1 && ch->rx_first_armed && avail && !rx_in_trailer(ch);
    bool ip = mode != 0 && (ch->rx_special || (mode == 2 && avail) || first);
    if (ip)
        ip_set(ch, IP_RX);
    else
        ip_clear(ch, IP_RX);
}

// True when BRG zero-count scheduler events are needed: BRG enabled AND
// zero-count interrupt enabled (WR15 bit 1 + WR1 bit 0).  The BRG is a
// hardware clock generator — we only need scheduler overhead when software
// is actually waiting for zero-count interrupts.
static inline bool brg_needs_event(scc_channel_t *ch) {
    return ch->brg.enabled && (ch->wr[15] & WR15_ZERO_COUNT_IE) && (ch->wr[1] & WR1_EXT_STAT_INT);
}

// Compute the BRG period in nanoseconds for a given channel.
// Returns 0 if source clock is not configured (fall back to CPU cycles).
static uint64_t brg_period_ns(scc_t *scc, scc_channel_t *ch) {
    uint32_t src_hz = ch->brg.pclk_source ? scc->pclk_hz : scc->rtxc_hz;
    if (src_hz == 0)
        return 0;
    // The counter counts the time constant down to zero and reloads, which
    // takes (time_constant + 2) source clocks; the BRG output toggles at each
    // zero count, so one output period is twice this (Z8530 UM, WR12/WR13:
    // Time Constant = Clock / (2 x Rate x Clock Mode) - 2).
    return (uint64_t)(ch->brg.time_constant + 2) * 1000000000ULL / src_hz;
}

// One asynchronous character's time on the line (start, 8 data, stop bits)
// at the channel's programmed rate, for a channel with a device on the
// cable; 9600 baud when the clocks are not known.
static uint64_t async_char_ns(scc_t *scc, scc_channel_t *ch) {
    static const uint32_t clock_mode[4] = {1, 16, 32, 64}; // WR4 bits 7-6
    uint64_t period = brg_period_ns(scc, ch);
    uint64_t ns = period ? 2 * period * clock_mode[ch->wr[4] >> 6 & 3] * 10 : 0;
    if (ns < 100000 || ns > 50000000)
        ns = 1041667; // outside 200..100k baud: assume 9600
    return ns;
}

// The character handed to a port device has left the transmitter: the
// buffer is empty again (source=scc, data=channel index)
static void tx_paced_callback(void *source, uint64_t data) {
    scc_t *scc = (scc_t *)source;
    scc_channel_t *c = &scc->ch[data & 1];
    c->rr[0] |= RR0_TX_BUFFER_EMPTY;
    c->rr[1] |= 0x01; // All Sent
    c->tx_ip_armed = true;
    if (c->wr[1] & 0x02)
        ip_set(c, IP_TX);
}

// One character time has passed on a line the host is sending on: the next
// queued byte arrives at the receiver, and the one after it is due one
// character time later (source=scc, data=channel index).
//
// Pacing is the point.  A real terminal's characters reach the chip one
// character time apart, and guest input loops are written for that: Open
// Firmware drains every available byte before it echoes, so a whole command
// handed over at once overflows its line buffer and loses all but the last
// few characters.  The character time follows the channel's programmed rate
// (async_char_ns), so a guest that has set 38,400 baud gets 38,400 baud.
static void line_in_callback(void *source, uint64_t data) {
    scc_t *scc = (scc_t *)source;
    unsigned ch = (unsigned)(data & 1);
    line_in_t *q = &scc->port[ch].line_in;
    q->armed = false;
    if (q->len == 0)
        return;
    // A full FIFO latches Rx Overrun and drops the byte, as on the wire
    scc_port_rx_byte(scc, ch, q->buf[q->head]);
    q->head = (q->head + 1) % LINE_IN_SIZE;
    q->len--;
    if (q->len) {
        q->armed = true;
        scheduler_new_cpu_event(scc->scheduler, scc->ev_line_in, (uint64_t)ch, 0, async_char_ns(scc, &scc->ch[ch]));
    }
}

// Queue `len` bytes for the host side of channel `ch` to send, one character
// time apart; the first arrives one character time from now.  Returns how
// many fit in the queue.  Without a scheduler (nothing to pace against) the
// bytes arrive at once.
size_t scc_line_send(scc_t *scc, unsigned int ch, const uint8_t *bytes, size_t len) {
    if (!scc || ch > 1 || !bytes)
        return 0;
    if (!scc->scheduler) {
        size_t n = 0;
        while (n < len && scc_port_rx_byte(scc, ch, bytes[n]))
            n++;
        return n;
    }
    line_in_t *q = &scc->port[ch].line_in;
    size_t n = 0;
    for (; n < len && q->len < LINE_IN_SIZE; n++)
        q->buf[(q->head + q->len++) % LINE_IN_SIZE] = bytes[n];
    if (q->len && !q->armed) {
        q->armed = true;
        scheduler_new_cpu_event(scc->scheduler, scc->ev_line_in, (uint64_t)ch, 0, async_char_ns(scc, &scc->ch[ch]));
    }
    return n;
}

// BRG zero-count callback (source=scc, data=channel index)
static void brg_zero_count_callback(void *source, uint64_t data) {
    scc_t *scc = (scc_t *)source;
    scc_channel_t *ch = &scc->ch[data];

    LOG_OBJ(scc->object, 4, "brg_zero_count: ch=%d counter reached 0", ch->index);

    // Reload counter from time constant
    ch->brg.counter = ch->brg.time_constant;

    // With its WR15 enable, the zero count shows in RR0 bit 1 (until Reset
    // Ext/Status Interrupts reopens the latches) and is an External/Status
    // source
    if (ch->wr[15] & WR15_ZERO_COUNT_IE)
        ch->rr[0] |= RR0_ZERO_COUNT;
    ext_status_change(ch, WR15_ZERO_COUNT_IE);

    // Reschedule next BRG event if zero-count interrupts are still wanted
    if (brg_needs_event(ch) && scc->scheduler) {
        uint64_t ns = brg_period_ns(scc, ch);
        if (ns > 0)
            scheduler_new_cpu_event(scc->scheduler, scc->ev_brg, (uint64_t)ch->index, 0, ns);
        else
            scheduler_new_cpu_event(scc->scheduler, scc->ev_brg, (uint64_t)ch->index, (ch->brg.time_constant + 2), 0);
    }
}

// Start or restart the baud rate generator for a channel.
// Only schedules a scheduler event if zero-count interrupts are enabled.
static void brg_start(scc_channel_t *ch) {
    if (!ch->scc->scheduler) {
        LOG_OBJ(ch->scc->object, 1, "brg_start: ch=%d - no scheduler available", ch->index);
        return;
    }

    // Cancel any existing BRG event for this channel (matched by data=index)
    remove_event_by_data(ch->scc->scheduler, ch->scc->ev_brg, (uint64_t)ch->index);

    if (!brg_needs_event(ch)) {
        LOG_OBJ(ch->scc->object, 4, "brg_start: ch=%d - BRG event not needed (enabled=%d, ZC_IE=%d, EXT_INT=%d)",
                ch->index, ch->brg.enabled, !!(ch->wr[15] & WR15_ZERO_COUNT_IE), !!(ch->wr[1] & WR1_EXT_STAT_INT));
        return;
    }

    LOG_OBJ(ch->scc->object, 4, "brg_start: ch=%d time_constant=0x%04X counter=0x%04X", ch->index,
            ch->brg.time_constant, ch->brg.counter);

    // Schedule BRG zero-count event using nanoseconds if clock is configured
    uint64_t ns = brg_period_ns(ch->scc, ch);
    if (ns > 0)
        scheduler_new_cpu_event(ch->scc->scheduler, ch->scc->ev_brg, (uint64_t)ch->index, 0, ns);
    else
        scheduler_new_cpu_event(ch->scc->scheduler, ch->scc->ev_brg, (uint64_t)ch->index, (ch->brg.counter + 2), 0);
}

// Stop the baud rate generator for a channel
static void brg_stop(scc_channel_t *ch) {
    if (!ch->scc->scheduler) {
        return;
    }

    LOG_OBJ(ch->scc->object, 4, "brg_stop: ch=%d", ch->index);
    remove_event_by_data(ch->scc->scheduler, ch->scc->ev_brg, (uint64_t)ch->index);
}

// The RR3 pending bits of channel `ch` that its WR1 enables let through to
// the INT pin: External/Status (WR1 bit 0), Transmit (bit 1), Receive
// (bits 4:3 non-zero).  A pending bit whose enable is off stays pending in
// RR3 but requests nothing -- the Lisa OS RS-232 driver writes WR1 = 0
// ("no more ints this port") and lowers the CPU's mask with a pending
// External/Status bit still latched, and re-entered its own handler until
// the stack overflowed when the latch alone drove INT.
static uint8_t rr3_enabled(const scc_t *scc, int ch) {
    uint8_t wr1 = scc->ch[ch].wr[1];
    uint8_t mask = 0;
    if (wr1 & WR1_EXT_STAT_INT)
        mask |= ch ? RR3_CHANNEL_B_EXT : RR3_CHANNEL_A_EXT;
    if (wr1 & 0x02)
        mask |= ch ? RR3_CHANNEL_B_TX : RR3_CHANNEL_A_TX;
    if (wr1 & 0x18)
        mask |= ch ? RR3_CHANNEL_B_RX : RR3_CHANNEL_A_RX;
    return (uint8_t)(scc->ch[0].rr[3] & mask);
}

unsigned scc_irq_channels(const scc_t *scc) {
    if (!scc || !(scc->ch[0].wr[9] & WR9_MIE))
        return 0;
    uint8_t req = (uint8_t)(rr3_enabled(scc, 0) | rr3_enabled(scc, 1));
    return (req & (RR3_CHANNEL_A_EXT | RR3_CHANNEL_A_TX | RR3_CHANNEL_A_RX) ? 1u : 0u) |
           (req & (RR3_CHANNEL_B_EXT | RR3_CHANNEL_B_TX | RR3_CHANNEL_B_RX) ? 2u : 0u);
}

// The interrupt line's level: an enabled RR3 source with WR9 MIE set
static bool irq_level(void *drv) {
    scc_t *scc = drv;
    uint8_t requesting = (uint8_t)(rr3_enabled(scc, 0) | rr3_enabled(scc, 1));
    return requesting && (scc->ch[0].wr[9] & WR9_MIE);
}

// Update the interrupt request lines based on pending SCC interrupts
static void update_irqs(scc_t *scc) {
    LOG_OBJ(scc->object, 4, "update_irqs: rr3=0x%02X wr9=0x%02X MIE=%d -> %s", scc->ch[0].rr[3], scc->ch[0].wr[9],
            !!(scc->ch[0].wr[9] & WR9_MIE), irq_level(scc) ? "FIRE" : "clear");
    // The receiver hears every recompute, not only a change: the boards fold
    // the level into shared IPL bookkeeping, and a repeat is what keeps them
    // in step.  Each call is a couple of bit tests on our side.
    line_notify(&scc->irq);
}

// Check for incoming SDLC frames and move them to the receive buffer
static void check_rx(scc_channel_t *ch) {
    // Both are the sole caller's entry conditions: scc_schedule_rx_if_ready
    // returns early on !RX_ENABLED and again on !SDLC_MODE before it ever
    // gets here, on both of its call paths.  Guest-unreachable.
    GS_ASSERT(SDLC_MODE(ch));
    GS_ASSERT(RX_ENABLED(ch));

    // if the receiver is not in hunt mode, no data is received
    if (!(ch->rr[0] & 0x10))
        return;

    if (ch->sdlc_in.len == 0)
        return;

    // Never overwrite a frame the driver is still reading (see
    // scc_schedule_rx_if_ready); the drain re-offers this one.
    if (RX_LEN(ch) > SCC_RX_TRAILER_BYTES)
        return;

    // in address search mode - only report frames that matches (or broadcasts)
    if (ch->wr[3] & WR3_ADDRESS_SEARCH) {
        if (ch->sdlc_in.buf[0] != 0xFF && ch->sdlc_in.buf[0] != ch->wr[6]) {
            // Addressed to somebody else.  Drop it: a real receiver simply
            // never latches such a frame, whereas holding it here would block
            // every frame queued behind it forever.
            LOG_OBJ(ch->scc->object, 6, "scc:rx frame for node 0x%02X discarded (we are 0x%02X)", ch->sdlc_in.buf[0],
                    ch->wr[6]);
            ch->sdlc_in.len = 0;
            return;
        }
    }

    rx_abort_cancel(ch); // this frame's flags take the line
    ch->rr[0] &= ~RR0_SYNC_HUNT;
    ch->rr[0] |= RR0_RX_CHAR_AVAILABLE;
    ch->rr[1] &= (uint8_t) ~(RR1_END_OF_FRAME | RR1_RESIDUE_8BIT);
    ch->rx_special = false; // a new frame supersedes the last one's EOF latch
    ch->rx_trailer = false;

    size_t frame_len = ch->sdlc_in.len;
    uint8_t dest = ch->sdlc_in.buf[0];

    // Frame bytes, then the CRC trailer the guest reads after them.  The
    // trailer's value is not modelled; zero it rather than expose stale
    // buffer contents.  RX_BUF_SIZE leaves room for both at SDLC_MAX_FRAME.
    ch->rx.tail = 0;
    ch->rx.head = ch->sdlc_in.len + SCC_RX_TRAILER_BYTES;
    memcpy(ch->rx.buf, ch->sdlc_in.buf, ch->sdlc_in.len);
    memset(ch->rx.buf + ch->sdlc_in.len, 0, SCC_RX_TRAILER_BYTES);

    ch->sdlc_in.len = 0;

    uint8_t irq_mode = ch->wr[1] >> 3 & 3;
    rx_ip_update(ch);

    LOG_OBJ(ch->scc->object, 3, "scc:rx deliver len=%zu dest=0x%02X irq_mode=%u rr3=0x%02X pending=%d", frame_len, dest,
            irq_mode, ch->scc->ch[0].rr[3], ch->pending_rx.count);
    log_frame_preview(7, "scc:rx bytes", ch->rx.buf, frame_len);

    // Last, with the frame in the FIFO: a waiting receive DMA program takes its
    // bytes from inside this call
    pulse_fire(&ch->scc->rx_arrived, (uint32_t)ch->index);
}

// Reset the receive queue for a channel
static void rx_queue_reset(scc_channel_t *ch) {
    if (!ch)
        return;
    ch->pending_rx.head = 0;
    ch->pending_rx.tail = 0;
    ch->pending_rx.count = 0;
}

// Append one received byte.  When the write index has reached the end but
// the reader has consumed from the front, the live bytes are moved down
// first, so the full RX_BUF_SIZE is usable by a stream that never drains
// completely.  Returns false (buffer genuinely full) without storing.
static bool rx_push(scc_channel_t *ch, uint8_t value) {
    if (ch->rx.head >= RX_BUF_SIZE && ch->rx.tail > 0) {
        memmove(ch->rx.buf, ch->rx.buf + ch->rx.tail, ch->rx.head - ch->rx.tail);
        ch->rx.head -= ch->rx.tail;
        ch->rx.tail = 0;
    }
    if (ch->rx.head >= RX_BUF_SIZE)
        return false;
    ch->rx.buf[ch->rx.head++] = value;
    return true;
}

// Enqueue a frame into the pending receive queue
static int rx_queue_enqueue(scc_channel_t *ch, const uint8_t *buf, size_t len) {
    if (!ch || !buf || len == 0 || len > SDLC_MAX_FRAME)
        return -EINVAL;
    if (ch->pending_rx.count >= RX_PENDING_QUEUE_DEPTH)
        return -EINVAL;
    int slot = ch->pending_rx.head;
    memcpy(ch->pending_rx.frames[slot].buf, buf, len);
    ch->pending_rx.frames[slot].len = len;
    ch->pending_rx.head = (slot + 1) % RX_PENDING_QUEUE_DEPTH;
    ch->pending_rx.count++;
    return 0;
}

// Schedule the next pending receive frame if the channel is ready
static void scc_schedule_rx_if_ready(scc_channel_t *ch) {
    if (!ch)
        return;
    if (!RX_ENABLED(ch))
        return;
    if (!SDLC_MODE(ch))
        return;
    if (ch->sdlc_in.len != 0) {
        // A frame is already in flight.  It may only be sitting there because
        // it arrived while the receiver was out of hunt mode, so offer it now
        // that the caller has (re-)entered hunt; without this the frame — and
        // every frame queued behind it — is stuck for good.  This is the path
        // an unsolicited frame takes: the guest is mid-hunt when we enqueue,
        // and nothing else ever retries the delivery.
        check_rx(ch);
        if (ch->sdlc_in.len != 0)
            return;
    }
    if (ch->pending_rx.count == 0)
        return;
    // The FIFO still holds the previous frame's DATA: hold the next one back
    // until the driver has read it (the drain path re-schedules).
    // Dispatching on top of unread bytes replaced them — a directed LLAP
    // burst (ATP response, 8 frames) lost every frame whose successor's RTS
    // arrived before the driver had read it, and the AFP copy crawled on
    // retries.  Only the data counts: a driver may leave the CRC trailer of
    // a control frame unread (the .MPP answers lapRTS with lapCTS and then
    // waits, at interrupt level, for the data frame that must follow) — a
    // gate on those trailer bytes deadlocks it, freezing the guest.
    if (RX_LEN(ch) > SCC_RX_TRAILER_BYTES)
        return;
    // Real SCC re-enters hunt automatically once ready; mirror that here so queued frames flow
    bool hunt_before = (ch->rr[0] & RR0_SYNC_HUNT) != 0;
    if (!hunt_before)
        ch->rr[0] |= RR0_SYNC_HUNT;

    int slot = ch->pending_rx.tail;
    size_t len = ch->pending_rx.frames[slot].len;
    memcpy(ch->sdlc_in.buf, ch->pending_rx.frames[slot].buf, len);
    ch->sdlc_in.len = len;
    ch->pending_rx.tail = (slot + 1) % RX_PENDING_QUEUE_DEPTH;
    ch->pending_rx.count--;
    if (scc_should_log(3)) {
        LOG_OBJ(ch->scc->object, 3, "scc:rx dispatch len=%zu pending=%d hunt_prev=%d rr0=0x%02X", len,
                ch->pending_rx.count, hunt_before, ch->rr[0]);
    }
    check_rx(ch);
}

// The vector with a status code (V3..V1 form, bits 3..1) merged in: in
// V3..V1, or with Status High mirrored into V4..V6.
static uint8_t merge_status(uint8_t vec, uint8_t v, bool high) {
    if (!high)
        return (uint8_t)((vec & ~0x0E) | v);
    uint8_t hi = (uint8_t)(((v >> 3 & 1) << 4) | ((v >> 2 & 1) << 5) | ((v >> 1 & 1) << 6));
    return (uint8_t)((vec & ~0x70) | hi);
}

// interrupt vector
static uint8_t rr2(scc_t *scc, int ch) {
    // there should only be 1 shared wr9
    // WR9 is one physical register.  It has exactly one writer, which sets
    // both copies; reset_ch saves and restores each channel's own copy, so
    // equality survives a reset; and a checkpoint is written from an already
    // equal state.  Guest-unbreakable.
    GS_ASSERT(scc->ch[0].wr[9] == scc->ch[1].wr[9]);

    // channel a returns unmodified vector; channel b returns modified vector with status
    if (ch == 0) {
        // channel a: return the unmodified interrupt vector from wr2
        return scc->ch[0].wr[2];
    }

    // Channel B: the vector always includes status, in V3..V1 or, with
    // WR9 Status High (bit 4), in V4..V6 (Table 5-6: V4 takes V3's bit, V5
    // V2's, V6 V1's).
    bool status_high = (scc->ch[0].wr[9] & WR9_STATUS_HIGH) != 0;

    // The vector the guest programmed into WR2, with ONLY the status field
    // replaced.  Z8530 UM §5.3.3: "RR2 contains the interrupt vector written
    // into WR2 ... When this register is accessed in Channel B, the vector
    // returned includes status information in bits 1, 2 and 3 or in bits 6, 5
    // and 4."  Figure 5-21 shows D7..D0 as V7..V0 -- ordinary vector bits.
    uint8_t vec = scc->ch[0].wr[2];

    // RR3 has exactly six defined bits, the RR3_CHANNEL_* masks above; D7 and
    // D6 are unused and this model never sets them.  Masking rather than
    // trusting that is what keeps the index below in range: GS_ASSERT reports
    // and RETURNS, so it is a diagnostic, not a guard, and a stray high bit
    // would otherwise walk off the end of irq_status[].
    uint8_t pending = (uint8_t)(scc->ch[0].rr[3] & 0x3F);

    if (pending) { // if interrupts are pending...
        // [x] table 4-1: interrupt priority
        // same order as the bits in rr3 (msb to lsb)
        int irq = bsr32(pending);

        GS_ASSERT(irq >= 0 && irq < 6);

        // [x] table 4-2 or 7-4: status encoded in the vector
        static const uint8_t irq_status[6] = {0x02, 0x00, 0x04, 0x0A, 0x08, 0x0C};

        uint8_t v = irq_status[irq];
        // A latched Special Receive Condition upgrades the rx status code
        // (Ch B 010 -> 011, Ch A 110 -> 111; Z8530 UM Table 5-6) — this is
        // how an RR2B-dispatching driver reaches its end-of-frame handler.
        if (irq == 2 && scc->ch[1].rx_special)
            v = 0x06;
        else if (irq == 5 && scc->ch[0].rx_special)
            v = 0x0E;
        return merge_status(vec, v, status_high);
    }
    // No interrupts pending: V3,V2,V1 = 011 (UM §5.3.3).  The vector is merged
    // here too -- this branch discarded it as well.
    return merge_status(vec, 0x06, status_high);
}

// A character leaves the receive FIFO: in mode 1 it is the one that raised
// the first-character IP, which stays off until the next Enable Int on Next
// Rx Character.  The receive IP is then recomputed (rx_ip_update): reading
// a character never clears a latched Special Receive Condition, which holds
// until Error Reset (Z8530 UM §4.4.3) -- a DMA engine that drains the CRC
// bytes after the end-of-frame byte (Heathrow's DBDMA under the Open
// Transport LocalTalk driver) must leave the end-of-frame interrupt standing
// for the driver to take.
static void rx_popped(scc_channel_t *ch, bool trailer) {
    if ((ch->wr[1] >> 3 & 3) == 1 && !trailer)
        ch->rx_first_armed = false;
    rx_ip_update(ch);
}

static uint8_t rr8(scc_channel_t *ch) {
    // if rx fifo is empty - do nothing
    if (RX_EMPTY(ch)) {
        rx_ip_update(ch);
        return 0xFF;
    }

    // Check if local loopback mode is enabled (WR14 bit 4)
    bool loopback_mode = (ch->wr[14] & 0x10) != 0;

    // Frame assembly is modelled on channel B, the Mac's LocalTalk channel.
    // Channel A in SDLC is perfectly legal -- Z8530 UM §1, "two independent
    // full-duplex channels" -- and a bare guest can put bytes in channel A's
    // receive buffer in four register writes: WR14 |= $10 for internal
    // loopback, write WR8 (the byte lands in ch[0].rx.buf), WR14 &= ~$10,
    // then WR4 to select SDLC.  A script's scc.a.receive() does the same, so
    // channel A here is not an assertion.
    //
    // Whatever is in that buffer arrived as plain bytes, so reading it as
    // async is the right answer for it; only the framing is missing.  That
    // makes this the LOG-and-fall-back case, not GS_UNIMPLEMENTED, which
    // would stop the scheduler over a read the model can honestly serve.
    if (SDLC_MODE(ch) && ch->index != 1)
        LOG_OBJ(ch->scc->object, 1, "rr8: SDLC receive is not modelled on channel A; reading the byte as async");

    // In loopback or non-SDLC mode, use simple async byte read
    if (loopback_mode || !SDLC_MODE(ch) || ch->index != 1) {
        // Simple byte read from circular buffer
        uint8_t value = ch->rx.buf[ch->rx.tail++];

        // If buffer is now empty, clear the RX available flag
        if (RX_EMPTY(ch)) {
            ch->rx.head = ch->rx.tail = 0;
            ch->rr[0] &= ~RR0_RX_CHAR_AVAILABLE;
        }

        LOG_OBJ(ch->scc->object, 4, "rr8: async/loopback mode, read byte=0x%02X, remaining=%zu", value, RX_LEN(ch));
        rx_popped(ch, false);
        return value;
    }

    // SDLC mode handling.  A byte read after the end-of-frame character is
    // the ended frame's CRC trailer (rx_in_trailer).
    bool trailer = rx_in_trailer(ch);
    if (RX_LEN(ch) < 3) {
        bool was_eof = (ch->rr[1] & RR1_END_OF_FRAME) != 0;
        ch->rr[1] |= RR1_END_OF_FRAME | RR1_RESIDUE_8BIT;
        if (!trailer)
            rx_abort_schedule(ch);
        if (!was_eof && ((ch->wr[1] >> 3) & 3) != 0) {
            // End of frame reached: latch the Special Receive Condition,
            // whose interrupt fires in every rx interrupt mode but 0
            // (raised by rx_popped below).
            ch->rx_special = true;
        }
    }

    if (RX_LEN(ch) < 2)
        ch->rr[0] &= ~RR0_RX_CHAR_AVAILABLE;

    uint8_t value = ch->rx.buf[ch->rx.tail++];
    // What is left after the end-of-frame character is the frame's trailer
    if (ch->rr[1] & RR1_END_OF_FRAME)
        ch->rx_trailer = true;
    rx_popped(ch, trailer);

    if (RX_EMPTY(ch)) {
        ch->rx.head = ch->rx.tail = 0;
        ch->rx_trailer = false;
        ch->rr[0] |= RR0_SYNC_HUNT;
        if (scc_should_log(3)) {
            LOG_OBJ(ch->scc->object, 3, "scc:rx fifo drained pending=%d", ch->pending_rx.count);
        }
        scc_schedule_rx_if_ready(ch);
    }

    return value;
}

// The host-side capture of what the channel transmitted (`sent`).
static void sent_capture(scc_t *scc, unsigned int ch, uint8_t value) {
    if (scc->sent[ch].len < SENT_BUF_SIZE)
        scc->sent[ch].buf[scc->sent[ch].len++] = value;
    else
        scc->sent[ch].dropped++;
}

// An asynchronous byte leaves channel `ch`: into the capture, down the
// cable to the port's output file -- flushed at once so a reader of the
// file sees it (serial rates are low; a byte per flush is cheap) -- and to
// a device on the cable, which may also have a file beside it.
static void port_tx_byte(scc_t *scc, unsigned int ch, uint8_t value) {
    sent_capture(scc, ch, value);
    if (scc->port[ch].out) {
        fputc(value, scc->port[ch].out);
        fflush(scc->port[ch].out);
    }
    if (scc->peer && scc->port[ch].peer_present)
        scc->peer->tx_byte(scc->peer_ctx, ch, value);
}

// The Tx Underrun/EOM latch goes to 1: an External/Status source when WR15
// bit 6 and WR1 bit 0 enable it.
static void tx_eom_latch(scc_channel_t *ch) {
    ch->rr[0] |= RR0_TX_UNDERRUN_EOM;
    ext_status_change(ch, WR15_TX_UNDERRUN);
}

// The frame's last bytes have left the Tx FIFO (source=scc, data=channel)
static void tx_eom_callback(void *source, uint64_t data) {
    scc_t *scc = (scc_t *)source;
    tx_eom_latch(&scc->ch[data & 1]);
}

// An LLAP sender ends every frame, after the closing flag, with an abort
// sequence of 12 to 18 ones, so that every receiver knows the line is free
// (Inside AppleTalk ch. 1).  The receiver detects it after 7 ones: it goes
// back into hunt whether or not the CRC bytes have been read, and reports
// Break/Abort.  The System 7 .MPP does not transmit while RR0 says a frame is
// on the line; it enables the Break/Abort interrupt and waits.
static void rx_abort_begin(scc_channel_t *ch) {
    ch->rr[0] |= RR0_SYNC_HUNT | RR0_BREAK_ABORT;
    ext_status_change(ch, WR15_BREAK_ABORT);
}

// The line goes idle: Break/Abort reports its end too
static void rx_abort_end(scc_channel_t *ch) {
    ch->rr[0] &= (uint8_t)~RR0_BREAK_ABORT;
    ext_status_change(ch, WR15_BREAK_ABORT);
}

// A step of the abort sequence (source=scc, data=channel)
static void rx_abort_callback(void *source, uint64_t data) {
    scc_t *scc = (scc_t *)source;
    scc_channel_t *ch = &scc->ch[data & 1];
    if (ch->rr[0] & RR0_BREAK_ABORT) {
        rx_abort_end(ch);
        return;
    }
    rx_abort_begin(ch);
    scheduler_new_cpu_event(scc->scheduler, scc->ev_rx_abort, data, 0, SDLC_BYTE_NS);
}

// The guest has reached a frame's end: its sender's abort follows
static void rx_abort_schedule(scc_channel_t *ch) {
    if (ch->scc->scheduler) {
        rx_abort_cancel(ch);
        scheduler_new_cpu_event(ch->scc->scheduler, ch->scc->ev_rx_abort, (uint64_t)ch->index, 0, SDLC_BYTE_NS);
    }
}

// Another frame begins, or the channel is reset
static void rx_abort_cancel(scc_channel_t *ch) {
    if (ch->scc->scheduler)
        remove_event_by_data(ch->scc->scheduler, ch->scc->ev_rx_abort, (uint64_t)ch->index);
    ch->rr[0] &= (uint8_t)~RR0_BREAK_ABORT;
}

static void tx_underrun(scc_channel_t *ch) {
    scc_t *scc = ch->scc;
    size_t len = (size_t)ch->tx.len;

    if (!TX_EMPTY(ch)) {
        LOG_OBJ(scc->object, 3, "scc:tx underrun len=%d", ch->tx.len);
        log_frame_preview(7, "scc:tx bytes", ch->tx.buf, (size_t)ch->tx.len);
        if (ch->index == 1 && SDLC_MODE(ch) && scc->frame_sink)
            scc->frame_sink(scc->frame_ctx, ch->tx.buf, (size_t)ch->tx.len);
        ch->tx.len = 0;
    }

    // A driver that asks for the Tx Underrun/EOM interrupt (WR15 bit 6)
    // gets it when the frame has drained from the 4-byte Tx FIFO, as on
    // the wire, not inside its own WR0 "reset Tx underrun/EOM" write.  The
    // Open Transport LocalTalk driver on the Heathrow Macs ends each DBDMA
    // frame with that command and only then sets the flag its handler
    // checks with RR0 bit 6: an interrupt taken inside the write is
    // ignored, the driver's watchdog calls the send failed, resets the
    // channel and sends the lapRTS again, never the data frame.  Anything
    // else (the classic .MPP polls the latch right after the command) sees
    // the latch at once.
    if ((ch->wr[15] & WR15_TX_UNDERRUN) && scc->scheduler) {
        size_t queued = len < 4 ? len : 4;
        ch->rr[0] &= ~RR0_TX_UNDERRUN_EOM;
        remove_event_by_data(scc->scheduler, scc->ev_tx_eom, (uint64_t)ch->index);
        scheduler_new_cpu_event(scc->scheduler, scc->ev_tx_eom, (uint64_t)ch->index, 0,
                                (uint64_t)(queued ? queued : 1) * SDLC_BYTE_NS);
        return;
    }
    tx_eom_latch(ch);
}

// A DMA engine reached terminal count on a transmit: the Tx FIFO runs dry
// and the closing CRC/flag goes out — the same underrun/EOM event the WR0
// "reset Tx underrun" command fakes for CPU-driven transmits.
void scc_dma_tx_complete(scc_t *restrict scc, unsigned int ch) {
    if (!scc || ch > 1)
        return;
    tx_underrun(&scc->ch[ch]);
}

// A DMA engine reading the receive FIFO: each byte goes through the same
// path as an RR8 read, so Rx Available, hunt, end-of-frame and the Special
// Receive Condition all track exactly as for CPU-driven reads.  A LocalTalk
// driver programs the DMA for the frame's remaining DATA bytes only and
// then finishes the frame BY HAND — it waits for Rx Character Available,
// reads RR1 for the end-of-frame status and pops the CRC bytes itself (the
// PDM .MPP's post-ReadRest sequence) — so the transfer must leave those
// trailing bytes in the FIFO.
size_t scc_dma_rx(scc_t *restrict scc, unsigned int ch, uint8_t *dst, size_t n) {
    if (!scc || ch > 1)
        return 0;
    scc_channel_t *c = &scc->ch[ch];
    size_t moved = 0;
    while (moved < n && !RX_EMPTY(c))
        dst[moved++] = rr8(c);
    return moved;
}

// command register
static void wr0(scc_channel_t *ch, uint8_t value) {
    ch->pointer = value & 7;

    // decode bit 7 and 6
    switch (value >> 6 & 3) {

    case 0: // null code
        break;

    case 1: // reset rx CRC checker
    case 2: // reset tx CRC generator
        break;

    case 3: // reset tx underrrun
        // The mpp driver will set the tx underrrun/eom latch after every sdlc packet.
        // Instead simulating an underrun a little later, we can simply fake it here and now.
        tx_underrun(ch);
        break;
    }

    // decode bit 5 to 3
    switch (value >> 3 & 7) {
    case 0: // null code
        break;

    case 1: // point high
        ch->pointer += 8;
        break;

    case 2: // reset ext/status interrupts
        ch->rr[0] &= (uint8_t)~RR0_ZERO_COUNT; // not latched: re-read the counter
        ip_clear(ch, IP_EXT);
        break;

    case 3: // channel reset
        reset_ch(ch->scc, ch->index);
        break;

    case 4: // enable int on next rx char: re-arm the first-character IP
        ch->rx_first_armed = true;
        rx_ip_update(ch);
        break;

    case 5: // reset tx int pending
        ch->tx_ip_armed = false; // until another character leaves the buffer
        ip_clear(ch, IP_TX);
        break;

    case 6: // error reset
        ch->rr[1] &= 0x0F;
        // Error Reset also clears a latched Special Receive Condition and
        // the rx interrupt it raised, unlocking the dispatcher.
        if (ch->rx_special) {
            ch->rx_special = false;
            rx_ip_update(ch);
        }
        break;

    case 7: // reset highest IUS (interrupt under service)
        // Clears the highest-priority interrupt under service, allowing
        // lower-priority interrupts to be acknowledged.  Used by A/UX
        // for proper interrupt daisy-chain handling on the Z8530.
        update_irqs(ch->scc);
        break;
    }
}

// receive parameters and control
static void wr3(scc_channel_t *ch, uint8_t value) {
    uint8_t prev_wr3 = ch->wr[3];
    bool enter_hunt_cmd = (value & WR3_ENTER_HUNT_MODE) != 0;
    uint8_t new_wr3 = value & ~WR3_ENTER_HUNT_MODE; // hunt bit is a command, not latched
    uint8_t bits_set = new_wr3 & (new_wr3 ^ prev_wr3);
    uint8_t bits_cleared = (~new_wr3) & (new_wr3 ^ prev_wr3);

    ch->wr[3] = new_wr3;

    if (bits_cleared & WR3_RX_ENABLE) {
        ch->rr[0] &= ~RR0_RX_CHAR_AVAILABLE;
        ch->rx_special = false;
        rx_ip_update(ch); // nothing available, nothing pending
    }

    // Sync/Hunt only applies in sync and SDLC modes (WR4 bits 5:4 != 0)
    bool sync_mode = (ch->wr[4] >> 4 & 3) != 0;

    bool hunt_requested = false;
    if (enter_hunt_cmd && (ch->wr[3] & WR3_RX_ENABLE) && sync_mode) {
        ch->rr[0] |= RR0_SYNC_HUNT;
        // Enter Hunt re-arms the receiver's sync search; it does NOT touch
        // the FIFO.  The .MPP writes WR3 $DD right after answering lapRTS
        // with lapCTS — by which time our data frame (delivered the instant
        // the CTS went out) is already sitting in the FIFO.  Flushing here
        // threw that frame away and left the driver spinning on RR0 for it.
        hunt_requested = true;
    }

    if (bits_set & WR3_RX_ENABLE) {
        if (sync_mode)
            ch->rr[0] |= RR0_SYNC_HUNT;
        ch->rx.head = ch->rx.tail = 0;
        hunt_requested = true;
    }

    if (hunt_requested)
        scc_schedule_rx_if_ready(ch);
}

// A byte lands in channel `c`'s receive FIFO -- from the line, local
// loopback or the external loopback cable.  A full FIFO latches Rx Overrun
// and drops the byte, keeping what is already buffered (Z8530).
static bool rx_byte_arrives(scc_channel_t *c, uint8_t value) {
    if (!rx_push(c, value)) {
        c->rr[1] |= RR1_RX_OVERRUN;
        return false;
    }
    c->rr[0] |= RR0_RX_CHAR_AVAILABLE;
    pulse_fire(&c->scc->rx_arrived, (uint32_t)c->index);
    rx_ip_update(c);
    return true;
}

// transmit buffer
static void wr8(scc_channel_t *c, uint8_t value) {
    c->rr[0] &= ~RR0_TX_UNDERRUN_EOM;

    // clear tx irq
    ip_clear(c, IP_TX);

    // A character to a device on the cable takes its time on the line, so
    // the host's handshake (CTS, an external/status interrupt) is seen
    // between characters as on the real line; anywhere else the character
    // is transmitted instantly and the buffer is empty at once
    bool paced = c->scc->port[c->index].peer_present && ASYNC_MODE(c) && c->scc->scheduler && !(c->wr[14] & 0x10);
    if (paced) {
        c->rr[0] &= ~RR0_TX_BUFFER_EMPTY;
        c->rr[1] &= ~0x01;
        remove_event_by_data(c->scc->scheduler, c->scc->ev_tx, (uint64_t)c->index);
        scheduler_new_cpu_event(c->scc->scheduler, c->scc->ev_tx, (uint64_t)c->index, 0, async_char_ns(c->scc, c));
    } else {
        c->rr[0] |= RR0_TX_BUFFER_EMPTY;
        c->rr[1] |= 0x01; // RR1 bit 0 = All Sent
    }
    LOG_OBJ(c->scc->object, 4, "wr8 ch=%d value=0x%02X, wr1=0x%02X (TX int enable=%d), wr14=0x%02X (loopback=%d)",
            c->index, value, c->wr[1], !!(c->wr[1] & 0x02), c->wr[14], !!(c->wr[14] & 0x10));

    // Local loopback (WR14 bit 4): the transmitted byte is received on the
    // same channel at once
    if (c->wr[14] & 0x10) {
        LOG_OBJ(c->scc->object, 4, "wr8: Local loopback enabled, routing TX to RX");
        rx_byte_arrives(c, value);
    }

    // External loopback: route TX to the other channel's RX
    // Only when internal loopback is OFF — internal loopback keeps data on-chip
    if (c->scc->external_loopback && !(c->wr[14] & 0x10)) {
        scc_channel_t *other = &c->scc->ch[c->index ? 0 : 1];
        LOG_OBJ(c->scc->object, 4, "wr8: external loopback, routing ch%d TX to ch%d RX", c->index, other->index);
        rx_byte_arrives(other, value);
    }

    // The character leaves the buffer at once: it has become empty again
    c->tx_ip_armed = !paced;
    // if tx interrupts are enabled (wr1 bit 1) and buffer is empty, raise the interrupt
    if (!paced && (c->wr[1] & 0x02))
        ip_set(c, IP_TX);
    // Tap the byte for the host-side capture: in async mode the capture is
    // the only place an emulated serial console's text survives.  A byte sent in
    // local loopback stays on the chip: the IIci ROM's start-up self-test
    // sends 255 bytes that way, and a printer on the port printed them as two
    // pages of garbage at every boot.
    bool on_line = !(c->wr[14] & 0x10);
    if (on_line && ASYNC_MODE(c))
        port_tx_byte(c->scc, c->index, value);
    else if (on_line)
        sent_capture(c->scc, c->index, value);

    // Only the synchronous modes assemble a frame in tx.buf (drained at the
    // underrun that ends it); an asynchronous byte has already gone.
    if (ASYNC_MODE(c))
        return;

    int prev_len = c->tx.len;
    // Drop on overflow rather than asserting -- a frame longer than the
    // buffer would otherwise crash the emulator.
    if (c->tx.len >= TX_BUF_SIZE) {
        if (c->scc->tx_dropped[c->index]++ == 0)
            LOG_OBJ(c->scc->object, 1,
                    "wr8 ch=%d: transmit buffer full (%d bytes), dropping bytes (further drops counted silently)",
                    c->index, TX_BUF_SIZE);
        return;
    }
    c->tx.buf[c->tx.len++] = value;
    if (prev_len == 0)
        LOG_OBJ(c->scc->object, 6, "scc:tx start first=0x%02X", value);
}

// master interrupt control
static void wr9(scc_t *scc, uint8_t value) {
    // there should only be 1 shared wr9
    // WR9 is one physical register.  It has exactly one writer, which sets
    // both copies; reset_ch saves and restores each channel's own copy, so
    // equality survives a reset; and a checkpoint is written from an already
    // equal state.  Guest-unbreakable.
    GS_ASSERT(scc->ch[0].wr[9] == scc->ch[1].wr[9]);

    LOG_OBJ(scc->object, 4, "wr9: value=0x%02X (MIE=%d, reset_cmd=%d)", value, !!(value & WR9_MIE), (value >> 6) & 3);

    // check for hardware reset command (bits 7 & 6)
    uint8_t reset_cmd = (value >> 6) & 3;

    switch (reset_cmd) {
    case 0: // null command
        break;
    case 1: // channel reset b
        reset_ch(scc, 1);
        break;
    case 2: // channel reset a
        reset_ch(scc, 0);
        break;
    case 3: // force hardware reset
        scc_reset(scc);
        break;
    }

    // set wr9 in both channels
    scc->ch[0].wr[9] = scc->ch[1].wr[9] = value;

    // always update irqs after writing wr9, as mie or reset state may have changed
    update_irqs(scc);
}

// A register read from the CPU bus, or an inspection (`peek`): the same value,
// but the register pointer stays where WR0 left it and a data read pops
// nothing off the receive FIFO (nor clears the receive interrupt).
uint8_t scc_reg_read(scc_t *scc, unsigned channel, bool data, bool peek) {
    int ch = channel ? 1 : 0; // 0 = A, 1 = B
    int dc = data;
    // wr0 sets `pointer` to (value & 7) and the "point high" command adds 8,
    // so it is structurally in [0, 15]; only a corrupted checkpoint can put
    // it outside.  GS_ASSERT reports and RETURNS, and the default arm below
    // indexes rr[reg], so the mask -- not the assertion -- is what keeps the
    // access in bounds.
    GS_ASSERT(scc->ch[ch].pointer >= 0 && scc->ch[ch].pointer < 16);
    int reg = dc ? 8 : (scc->ch[ch].pointer & 0x0F);

    if (peek) {
        const scc_channel_t *c = &scc->ch[ch];
        if (reg == 0x08) // the byte the next data read would return
            return RX_EMPTY(c) ? 0xFF : c->rx.buf[c->rx.tail];
    } else {
        LOG_OBJ(scc->object, 4, "scc_read: ch=%d dc=%d reg=%d", ch, dc, reg);
        scc->ch[ch].pointer = 0;
    }

    switch (reg) {

    // On the NMOS Z8530 the Macs fit, RR4-RR7 are images of RR0-RR3, RR9 of
    // RR13, RR11 of RR15 and RR14 of RR10 (Z8530 UM 5.3)
    case 0x02:
    case 0x06:
        return rr2(scc, ch);

    case 0x03:
    case 0x07:
        // only exist in ch a - always read as 0 in ch b
        return ch ? 0 : scc->ch[ch].rr[3];

    case 0x04:
    case 0x05:
        return scc->ch[ch].rr[reg - 4];

    case 0x09:
        return scc->ch[ch].wr[13];

    case 0x0B:
        return scc->ch[ch].wr[15];

    case 0x0E:
        return scc->ch[ch].rr[10];

    case 0x08:
        return rr8(&scc->ch[ch]);

    case 12: // rr12 returns the value stored in wr12
    case 13: // rr13 returns the value stored in wr13
    case 15: // rr15 returns the value stored in wr15
        return scc->ch[ch].wr[reg];

    default: {
        uint8_t val = scc->ch[ch].rr[reg];
        if (reg == 0 && !peek)
            LOG_OBJ(scc->object, 4, "rr0 ch=%d value=0x%02X", ch, val);
        return val;
    }
    }
}

// A register write: channel `channel` (0 = A), the data register when `data`
// (D/C high), else the register WR0's pointer selects.
void scc_reg_write(scc_t *scc, unsigned channel, bool data, uint8_t value) {
    int ch = channel ? 1 : 0;
    int dc = data;
    // Same bound, same reason as scc_read's: the default arm writes wr[reg].
    GS_ASSERT(scc->ch[ch].pointer >= 0 && scc->ch[ch].pointer < 16);
    int reg = dc ? 8 : (scc->ch[ch].pointer & 0x0F);

    LOG_OBJ(scc->object, 4, "scc_write: ch=%d dc=%d reg=%d value=0x%02X", ch, dc, reg, value);

    scc->ch[ch].pointer = 0;

    switch (reg) {
    case 0x00:
        wr0(&scc->ch[ch], value);
        break;

    case 0x01:
        // write register 1 - interrupt enables
        LOG_OBJ(scc->object, 4, "wr1 ch=%d: value=0x%02X (TX int enable=%d, RX int=%d)", ch, value, !!(value & 0x02),
                (value >> 3) & 3);
        {
            bool prev_ext = !!(scc->ch[ch].wr[1] & WR1_EXT_STAT_INT);
            unsigned prev_rx_mode = scc->ch[ch].wr[1] >> 3 & 3;
            scc->ch[ch].wr[1] = value;
            // Selecting receive mode 1 arms the first-character interrupt
            if ((value >> 3 & 3) == 1 && prev_rx_mode != 1)
                scc->ch[ch].rx_first_armed = true;
            bool now_ext = !!(value & WR1_EXT_STAT_INT);
            // Start/stop BRG events if external interrupt enable changed
            if (now_ext != prev_ext && scc->ch[ch].brg.enabled) {
                if (now_ext)
                    brg_start(&scc->ch[ch]);
                else
                    brg_stop(&scc->ch[ch]);
            }
        }
        // if tx int enabled (bit 1) and the buffer has emptied since the last
        // Reset Tx Int Pending, the pending Tx interrupt is raised now
        if ((value & 0x02) && (scc->ch[ch].rr[0] & RR0_TX_BUFFER_EMPTY) && scc->ch[ch].tx_ip_armed)
            scc->ch[0].rr[3] |= ip_bit(&scc->ch[ch], IP_TX);
        // The receive IP follows the new mode; the enables gate the INT pin,
        // so a pending interrupt appears or goes away (rx_ip_update recomputes)
        rx_ip_update(&scc->ch[ch]);
        break;

    case 0x02:
        scc->ch[0].wr[2] = scc->ch[1].wr[2] = value;
        break;

    case 0x03:
        wr3(&scc->ch[ch], value);
        break;

    case 0x05: {
        // WR5 - Tx parameters/control.  Clearing Tx Enable (bit 3) mid-SDLC
        // is a frame boundary: on real silicon the Tx FIFO drains at wire
        // speed and the closing CRC/flag goes out.  Mac OS 8.1's LLAP driver
        // ends every PIO frame this way (it never issues the WR0
        // underrun-reset command the classic mpp driver uses), so without
        // this flush its ENQ/RTS probes glue together in tx.buf.
        scc_channel_t *c = &scc->ch[ch];
        if (SDLC_MODE(c) && (c->wr[5] & 0x08) && !(value & 0x08))
            tx_underrun(c);
        c->wr[5] = value;
        // DTR/RTS live in WR5 too: keep the loopback-cable mirroring the
        // generic path does (MacTest's SCC handshake test reads them back).
        update_loopback_signals(scc, ch);
        break;
    }

    case 0x08:
        wr8(&scc->ch[ch], value);
        break;

    case 0x09:
        wr9(scc, value);
        break;

    case 0x0C:
        // WR12 - BRG time constant low byte
        scc->ch[ch].wr[12] = value;
        scc->ch[ch].brg.time_constant = (scc->ch[ch].wr[13] << 8) | value;
        LOG_OBJ(scc->object, 4, "wr12 ch=%d: time_constant=0x%04X", ch, scc->ch[ch].brg.time_constant);
        // Reload counter if BRG is enabled
        if (scc->ch[ch].brg.enabled) {
            scc->ch[ch].brg.counter = scc->ch[ch].brg.time_constant;
            brg_start(&scc->ch[ch]);
        }
        break;

    case 0x0D:
        // WR13 - BRG time constant high byte
        scc->ch[ch].wr[13] = value;
        scc->ch[ch].brg.time_constant = (value << 8) | scc->ch[ch].wr[12];
        LOG_OBJ(scc->object, 4, "wr13 ch=%d: time_constant=0x%04X", ch, scc->ch[ch].brg.time_constant);
        // Reload counter if BRG is enabled
        if (scc->ch[ch].brg.enabled) {
            scc->ch[ch].brg.counter = scc->ch[ch].brg.time_constant;
            brg_start(&scc->ch[ch]);
        }
        break;

    case 0x0E:
        // WR14 - Miscellaneous control bits
        scc->ch[ch].wr[14] = value;

        // Handle Local Loopback mode (bit 4)
        // When enabled, TX output is routed to RX input
        bool loopback = !!(value & 0x10);

        // Handle BRG configuration
        scc->ch[ch].brg.pclk_source = !!(value & 0x02);
        bool prev_enabled = scc->ch[ch].brg.enabled;
        scc->ch[ch].brg.enabled = !!(value & 0x01);
        LOG_OBJ(scc->object, 4, "wr14 ch=%d: value=0x%02X (BRG enable=%d, source=%s, loopback=%d)", ch, value,
                scc->ch[ch].brg.enabled, scc->ch[ch].brg.pclk_source ? "PCLK" : "RTxC", loopback);

        // Start or stop BRG based on enable bit
        if (scc->ch[ch].brg.enabled && !prev_enabled) {
            // BRG was just enabled - reload counter and start
            scc->ch[ch].brg.counter = scc->ch[ch].brg.time_constant;
            brg_start(&scc->ch[ch]);
        } else if (!scc->ch[ch].brg.enabled && prev_enabled) {
            // BRG was just disabled
            brg_stop(&scc->ch[ch]);
        }
        break;

    default: {
        // Special handling for WR15: start/stop BRG events on ZC_IE change
        bool was_zc = (reg == 0x0F) && (scc->ch[ch].wr[15] & WR15_ZERO_COUNT_IE);
        bool was_async = (reg == 0x04) && ASYNC_MODE(&scc->ch[ch]);
        scc->ch[ch].wr[reg] = value;
        if (reg == 0x0F) {
            bool now_zc = !!(value & WR15_ZERO_COUNT_IE);
            if (now_zc != was_zc && scc->ch[ch].brg.enabled) {
                if (now_zc)
                    brg_start(&scc->ch[ch]);
                else
                    brg_stop(&scc->ch[ch]);
            }
        }
        // WR4 picks the mode, which decides what RR0 bit 4 reports: leaving
        // asynchronous mode hands it back to the receiver's hunt logic
        if (reg == 0x04) {
            if (was_async && !ASYNC_MODE(&scc->ch[ch]) && (scc->port[ch].pins_driven & (1u << SCC_PIN_SYNC)))
                scc->ch[ch].rr[0] &= ~RR0_SYNC_HUNT;
            apply_input_pins(scc, ch);
        }
    } break;
    }
}

// A front end runs channel B's link now (scc_set_sdlc_divert).
static bool diverted(const scc_t *scc) {
    return scc->divert && (!scc->divert->active || scc->divert->active(scc->divert_ctx));
}

// True once the guest has put channel B into SDLC mode, i.e. once its
// AppleTalk driver is listening.  Callers that originate traffic rather than
// answering it (the ADSP endpoint's open dialog, NBP lookups) must check
// this: before the driver loads there is nobody on the wire.
bool scc_sdlc_ready(const scc_t *restrict scc) {
    if (!scc)
        return false;
    if (diverted(scc))
        return scc->divert->ready(scc->divert_ctx);
    const scc_channel_t *ch = &scc->ch[1];
    return SDLC_MODE(ch);
}

void scc_set_sdlc_divert(scc_t *scc, const scc_sdlc_divert_t *divert, void *ctx) {
    if (!scc)
        return;
    scc->divert = divert;
    scc->divert_ctx = divert ? ctx : NULL;
}

void scc_sdlc_divert_tx(scc_t *scc, const uint8_t *frame, size_t len) {
    if (scc && scc->frame_sink)
        scc->frame_sink(scc->frame_ctx, frame, len);
}

void scc_port_tx_bytes(scc_t *scc, unsigned int ch, const uint8_t *buf, size_t len) {
    if (!scc || ch > 1)
        return;
    for (size_t i = 0; i < len; i++)
        port_tx_byte(scc, ch, buf[i]);
}

void scc_set_frame_sink(scc_t *scc, scc_frame_fn fn, void *context) {
    if (!scc)
        return;
    scc->frame_sink = fn;
    scc->frame_ctx = fn ? context : NULL;
}

// Drive channel `ch`'s wired ready input from what is on the cable: ready
// while an output file is open or the peer on the port is ready.  With
// nothing on the cable the input is not driven (reads as not asserted),
// unless the board drives it not-ready then (the Lisa's DSR).
static void update_ready_line(scc_t *scc, unsigned int ch) {
    typeof(scc->port[ch].ready_in) *w = &scc->port[ch].ready_in;
    if (!w->wired)
        return;
    bool there = scc->port[ch].out != NULL || scc->port[ch].peer_present;
    bool ready = scc->port[ch].out != NULL || (scc->port[ch].peer_present && scc->port[ch].peer_ready);
    scc_pin_t pin = w->pin;
    if (there || w->driven_empty) {
        scc_set_input_pin(scc, ch, pin, ready ? w->level : !w->level);
        return;
    }
    if (!(scc->port[ch].pins_driven & (1u << pin)))
        return; // not driven already
    // The device left: the line goes not-ready, then nothing drives it
    scc_set_input_pin(scc, ch, pin, !w->level);
    scc->port[ch].pins_driven &= (uint8_t) ~(1u << pin);
    scc->port[ch].pins_level &= (uint8_t) ~(1u << pin);
    // An undriven input reads as not asserted (SYNC only means that in async mode)
    if (pin != SCC_PIN_SYNC || ASYNC_MODE(&scc->ch[ch]))
        scc->ch[ch].rr[0] &= (uint8_t)~pin_rr0_bit[pin];
}

void scc_set_port_peer(scc_t *scc, const scc_port_peer_t *peer, void *ctx) {
    if (!scc)
        return;
    scc->peer = peer;
    scc->peer_ctx = peer ? ctx : NULL;
}

void *scc_port_rx(scc_t *scc, unsigned int ch) {
    return scc && ch < 2 ? &scc->port[ch].rx : NULL;
}

const bool *scc_port_present_copy(const scc_t *scc, unsigned int ch) {
    return scc && ch < 2 ? &scc->port[ch].peer_present : NULL;
}

const bool *scc_port_ready_copy(const scc_t *scc, unsigned int ch) {
    return scc && ch < 2 ? &scc->port[ch].peer_ready : NULL;
}

void scc_port_present_in(void *rx, bool present) {
    scc_port_rx_t *r = rx;
    scc_t *scc = r->scc;
    scc->port[r->ch].peer_present = present;
    LOG_OBJ(scc->object, 2, "scc: channel %c device %s", r->ch ? 'B' : 'A', present ? "plugged" : "unplugged");
    update_ready_line(scc, r->ch);
}

void scc_port_ready_in(void *rx, bool ready) {
    scc_port_rx_t *r = rx;
    r->scc->port[r->ch].peer_ready = ready;
    update_ready_line(r->scc, r->ch);
}

bool scc_port_rx_byte(scc_t *scc, unsigned int ch, uint8_t byte) {
    if (!scc || ch > 1)
        return false;
    return rx_byte_arrives(&scc->ch[ch], byte);
}

bool scc_set_output(scc_t *scc, unsigned int ch, const char *path) {
    if (!scc || ch > 1)
        return false;
    FILE *f = NULL;
    char *copy = NULL;
    if (path) {
        f = fopen(path, "wb");
        if (!f) {
            LOG_OBJ(scc->object, 0, "scc: cannot open output %s for channel %c", path, ch ? 'B' : 'A');
            return false;
        }
        copy = strdup(path);
        if (!copy) {
            fclose(f);
            return false;
        }
    }
    if (scc->port[ch].out)
        fclose(scc->port[ch].out);
    free(scc->port[ch].out_path);
    scc->port[ch].out = f;
    scc->port[ch].out_path = copy;
    LOG_OBJ(scc->object, 2, "scc: channel %c output %s", ch ? 'B' : 'A', path ? path : "closed");
    // An output is a device on the cable: the wired ready line follows it
    update_ready_line(scc, ch);
    return true;
}

const char *scc_get_output(const scc_t *scc, unsigned int ch) {
    if (!scc || ch > 1)
        return NULL;
    return scc->port[ch].out_path;
}

void scc_wire_port_ready(scc_t *scc, unsigned int ch, scc_pin_t pin, bool ready_level, bool driven_empty) {
    if (!scc || ch > 1 || pin > SCC_PIN_CTS)
        return;
    scc->port[ch].ready_in.wired = true;
    scc->port[ch].ready_in.pin = pin;
    scc->port[ch].ready_in.level = ready_level;
    scc->port[ch].ready_in.driven_empty = driven_empty;
    update_ready_line(scc, ch);
}

void scc_set_input_pin(scc_t *scc, unsigned int ch, scc_pin_t pin, bool asserted) {
    if (!scc || ch > 1 || pin > SCC_PIN_CTS)
        return;
    scc->port[ch].pins_driven |= (uint8_t)(1u << pin);
    if (asserted)
        scc->port[ch].pins_level |= (uint8_t)(1u << pin);
    else
        scc->port[ch].pins_level &= (uint8_t) ~(1u << pin);
    apply_input_pins(scc, (int)ch);
}

int scc_sdlc_send(scc_t *restrict scc, uint8_t *buf, size_t len) {
    scc_channel_t *ch = &scc->ch[1];

    // An I/O processor runs the link: the frame is its to receive.
    if (diverted(scc)) {
        if (len < 3 || len > SDLC_MAX_FRAME) {
            LOG_OBJ(scc->object, 1, "scc_sdlc_send: frame length %zu outside [3, %d]; dropping", len, SDLC_MAX_FRAME);
            return -EINVAL;
        }
        scc->divert->rx_frame(scc->divert_ctx, buf, len);
        return 0;
    }

    // Every one of these three was an assert.  None of them could be.
    //
    // SDLC_MODE: appletalk.c reaches here from its RTS retry timer and its
    // CTS handler, neither of which repeats llap_send's scc_sdlc_ready
    // check.  The frame was queued while the channel was in SDLC, so the
    // guest has to leave SDLC between the enqueue and the retry -- inside a
    // 2 ms RTS timeout, or between an RTS and its CTS.  An AppleTalk
    // shutdown or a WR4 rewrite does exactly that.
    //
    // The length bounds are a host-stack contract, but SDLC_MAX_FRAME is a
    // BUFFER BOUND: rx_queue_enqueue memcpys len bytes into a slot that
    // size.  gs_assert_fail RETURNS, so even a live GS_ASSERT would report
    // and then overflow; and the release profile (-DGS_FAST -DNDEBUG)
    // strips assert and GS_ASSERT alike.  A bounds check has to be a
    // runtime check in every build or it is not a check.
    if (!SDLC_MODE(ch)) {
        LOG_OBJ(scc->object, 1, "scc_sdlc_send: channel B left SDLC mode before the frame went out; dropping len=%zu",
                len);
        return -EINVAL;
    }
    if (len < 3 || len > SDLC_MAX_FRAME) {
        LOG_OBJ(scc->object, 1, "scc_sdlc_send: frame length %zu outside [3, %d]; dropping", len, SDLC_MAX_FRAME);
        return -EINVAL;
    }

    if (rx_queue_enqueue(ch, buf, len) != 0) {
        LOG_OBJ(scc->object, 1, "scc:rx queue full dropping len=%zu", len);
        return -ENOSPC;
    }

    if (scc_should_log(3)) {
        LOG_OBJ(scc->object, 3, "scc:rx queue+ len=%zu dest=0x%02X pending=%d inflight=%zu hunt=%d", len, buf[0],
                ch->pending_rx.count, ch->sdlc_in.len, !!(ch->rr[0] & RR0_SYNC_HUNT));
    }
    log_frame_preview(7, "scc:rx enqueue", buf, len);

    scc_schedule_rx_if_ready(ch);

    return 0;
}

// update RR0 CTS/DCD from WR5 DTR through loopback cable
// Mac serial hardware inverts signals through the 26LS30 line driver:
//   SCC /DTR (active low) → inverted by driver → HSKo pin
// The external loopback cable connects Port A ↔ Port B:
//   cross-port: HSKo → HSKi (DTR → CTS on other port)
//   cross-port: HSKo → GPi  (DTR → DCD on other port)
// The 26LS32 receiver is non-inverting, so the net register-level
// effect is inverted: CTS_bit = !DTR_bit, DCD_bit = !DTR_bit
static void update_loopback_signals(scc_t *scc, int ch) {
    if (!scc->external_loopback)
        return;

    int other = ch ? 0 : 1;
    bool dtr = !!(scc->ch[ch].wr[5] & 0x80); // WR5 bit 7 = DTR
    // signal is inverted by Mac line driver on the cable path
    bool cable_level = !dtr;

    // cross-port: DTR → DCD (via cable HSKo → GPi on other port)
    bool old_dcd = !!(scc->ch[other].rr[0] & RR0_DCD);
    if (cable_level != old_dcd) {
        scc->ch[other].rr[0] ^= RR0_DCD;
        LOG_OBJ(scc->object, 4, "loopback: ch%d DTR=%d → ch%d DCD=%d", ch, dtr, other, cable_level);
        // fire DCD interrupt if enabled on receiving channel
        ext_status_change(&scc->ch[other], WR15_DCD);
    }

    // cross-port: DTR → CTS (via cable HSKo → HSKi on other port)
    // Only update CTS when DTR actually changes from its previous value.
    // After a hardware reset both DTR and CTS are 0; the MacTest init table
    // writes WR5=$6A (DTR=0, same as reset), so the other port's CTS stays
    // 0 and the cross-channel data test at $2CB1E passes AND #$70 on RR0.
    // When the CTS signal test at $2CCC0 toggles DTR (0→1→0), the change
    // is detected and the OTHER port's CTS mirrors correctly.
    if (dtr != scc->ch[ch].loopback_prev_dtr) {
        scc->ch[ch].loopback_prev_dtr = dtr;
        bool old_cts = !!(scc->ch[other].rr[0] & RR0_CTS);
        if (cable_level != old_cts) {
            scc->ch[other].rr[0] ^= RR0_CTS;
            LOG_OBJ(scc->object, 4, "loopback: ch%d DTR=%d → ch%d CTS=%d", ch, dtr, other, cable_level);
            // fire CTS interrupt if enabled on receiving channel
            ext_status_change(&scc->ch[other], WR15_CTS);
        }
    }
}

void scc_dcd_in(void *rx, bool level) {
    scc_port_rx_t *r = rx;
    scc_dcd(r->scc, r->ch, level);
}

void scc_dcd(scc_t *restrict scc, unsigned int ch, unsigned int dcd) {
    // `ch` indexes scc->ch[2] from machine glue, so it is checked the way
    // scc_dma_tx_complete checks the same parameter, not asserted.
    if (!scc || ch > 1) {
        LOG(1, "scc_dcd: channel %u does not exist", ch);
        return;
    }
    // `dcd` is the level of the active-low /DCD pin; RR0 bit 3 reads 1 while
    // the pin is low (asserted).  The level goes through the same input-pin
    // store as scc_set_input_pin, so a channel reset re-applies it.
    LOG_OBJ(scc->object, 11, "scc:dcd ch=%u pin=%u", ch, !!dcd);
    scc_set_input_pin(scc, ch, SCC_PIN_DCD, !dcd);
}

// Reflects the input pins a device drives on channel `ch` into RR0 (SYNC
// only in asynchronous mode, where RR0 bit 4 is the /SYNC pin) and raises
// the external/status interrupt for a change the guest enabled in WR15.
static void apply_input_pins(scc_t *restrict scc, int ch) {
    static const uint8_t ie_bit[3] = {
        [SCC_PIN_DCD] = WR15_DCD, [SCC_PIN_SYNC] = WR15_SYNC_HUNT, [SCC_PIN_CTS] = WR15_CTS};
    scc_channel_t *c = &scc->ch[ch];
    uint8_t driven = scc->port[ch].pins_driven;
    if (!driven)
        return;
    uint8_t rr0 = c->rr[0];
    bool fire = false;
    for (int pin = SCC_PIN_DCD; pin <= SCC_PIN_CTS; pin++) {
        if (!(driven & (1u << pin)))
            continue;
        if (pin == SCC_PIN_SYNC && !ASYNC_MODE(c))
            continue; // in the synchronous modes bit 4 is the receiver's hunt state
        bool asserted = (scc->port[ch].pins_level >> pin) & 1;
        uint8_t now = asserted ? (uint8_t)(rr0 | pin_rr0_bit[pin]) : (uint8_t)(rr0 & ~pin_rr0_bit[pin]);
        if (now != rr0 && (c->wr[15] & ie_bit[pin]))
            fire = true;
        rr0 = now;
    }
    c->rr[0] = rr0;
    if (fire && (c->wr[1] & WR1_EXT_STAT_INT))
        ip_set(c, IP_EXT);
}

static void reset_ch(scc_t *restrict scc, int ch) {
    // save registers that must survive a channel reset
    // wr9: master interrupt enable (global)
    // wr2: interrupt vector (shared/global logic)
    uint8_t save_wr9 = scc->ch[ch].wr[9];
    uint8_t save_wr2 = scc->ch[ch].wr[2];
    // RR3 holds both channels' pending bits and lives in channel A: a reset
    // clears only the three bits of the channel being reset (Z8530 UM
    // Table 2-4), whichever channel's structure is wiped below.
    uint8_t own_ip = ch ? (RR3_CHANNEL_B_EXT | RR3_CHANNEL_B_TX | RR3_CHANNEL_B_RX)
                        : (RR3_CHANNEL_A_EXT | RR3_CHANNEL_A_TX | RR3_CHANNEL_A_RX);
    uint8_t save_rr3 = (uint8_t)(scc->ch[0].rr[3] & ~own_ip);

    // clear the channel structure
    memset(&scc->ch[ch], 0, sizeof(scc_channel_t));
    scc->ch[0].rr[3] = save_rr3;

    // restore the pointers and index
    scc->ch[ch].index = ch;
    scc->ch[ch].scc = scc;

    // restore the preserved registers
    scc->ch[ch].wr[9] = save_wr9;
    scc->ch[ch].wr[2] = save_wr2;

    // initialize BRG state
    scc->ch[ch].brg.time_constant = 0;
    scc->ch[ch].brg.counter = 0;
    scc->ch[ch].brg.enabled = false;
    scc->ch[ch].brg.pclk_source = false;

    rx_queue_reset(&scc->ch[ch]);

    // The channel's pending events go with the reset: a frame still draining
    // from the Tx FIFO, a paced character, the BRG's zero count
    if (scc->scheduler) {
        remove_event_by_data(scc->scheduler, scc->ev_tx_eom, (uint64_t)ch);
        remove_event_by_data(scc->scheduler, scc->ev_rx_abort, (uint64_t)ch);
        remove_event_by_data(scc->scheduler, scc->ev_tx, (uint64_t)ch);
        remove_event_by_data(scc->scheduler, scc->ev_brg, (uint64_t)ch);
    }

    // Reset values (Z8530 UM Table 2-4, the same for a hardware and a
    // channel reset in the bits modelled here):
    //   WR4  bit 2 set (one stop bit: asynchronous mode);
    //   WR15 $F8 (every External/Status source enabled; WR1 still gates
    //        them off, so nothing interrupts until the guest asks);
    //   RR0  Tx Buffer Empty (bit 2) set;
    //   RR1  residue code 011 and All Sent.
    // The table also sets RR0 bit 6 (Tx Underrun/EOM), which the chip
    // clears only with WR0 command 3; this model clears that latch on
    // every WR8 instead, and setting it here alone fails MacTest SE/30's
    // serial loopback test, so it stays clear until the two agree.
    scc->ch[ch].wr[4] = 0x04;
    scc->ch[ch].wr[15] = 0xF8;
    scc->ch[ch].rr[0] = RR0_TX_BUFFER_EMPTY;
    scc->ch[ch].rr[1] = 0x07;
    scc->ch[ch].tx_ip_armed = true;
    scc->ch[ch].rx_first_armed = true;

    // A device's input pins are the cable's: the reset does not move them
    apply_input_pins(scc, ch);
}

// reset both channels then apply loopback signals
// must reset both channels before loopback updates so that
// neither channel reads stale state from the other
void scc_reset(scc_t *restrict scc) {
    reset_ch(scc, 0);
    reset_ch(scc, 1);

    // apply loopback signals after both channels are in clean state
    update_loopback_signals(scc, 0);
    update_loopback_signals(scc, 1);

    update_irqs(scc);
}

// The checkpointed plain-data prefix, up to the first host pointer
CHECKPOINT_PREFIX(scc_channel_t, scc);

// The SCC's register window; every instance shares it (the chip rides
// beside it at the mapping)
// The register port's entries (reg_port.h): `reg` is the two select pins,
// bit 0 A/B (1 = channel A) and bit 1 D/C (1 = data).
static uint8_t scc_port_read(void *chip, unsigned reg, bool peek) {
    return scc_reg_read((scc_t *)chip, (reg & 1) ? 0 : 1, (reg & 2) != 0, peek);
}
static void scc_port_write(void *chip, unsigned reg, uint8_t value) {
    scc_reg_write((scc_t *)chip, (reg & 1) ? 0 : 1, (reg & 2) != 0, value);
}
const reg_port8_t scc_reg_port = {.read = scc_port_read, .write = scc_port_write};

scc_t *scc_init(struct object *node, struct scheduler *scheduler, uint32_t pclk_hz, uint32_t rtxc_hz) {
    scc_t *scc = (scc_t *)malloc(sizeof(scc_t));

    if (scc == NULL)
        return NULL;

    memset(scc, 0, sizeof(scc_t));

    scc->scheduler = scheduler;
    scc->irq = (line_t){.compute = irq_level, .drv = scc}; // unconnected until the board connects it

    scc->pclk_hz = pclk_hz;
    scc->rtxc_hz = rtxc_hz;
    for (unsigned i = 0; i < 2; i++)
        scc->port[i].rx = (scc_port_rx_t){.scc = scc, .ch = i};

    scc_reset(scc);

    // Register BRG event type for checkpoint save/restore
    if (scheduler) {
        scc->ev_brg = scheduler_new_event_type(scheduler, scc, "brg", &brg_zero_count_callback);
        scc->ev_tx = scheduler_new_event_type(scheduler, scc, "tx", &tx_paced_callback);
        scc->ev_line_in = scheduler_new_event_type(scheduler, scc, "line_in", &line_in_callback);
        scc->ev_tx_eom = scheduler_new_event_type(scheduler, scc, "tx_eom", &tx_eom_callback);
        scc->ev_rx_abort = scheduler_new_event_type(scheduler, scc, "rx_abort", &rx_abort_callback);
    }

    // Object-tree binding — instance_data is the scc itself.
    scc->object = object_claim(node, &scc_class, scc, "serial", machine_object());
    if (scc->object) {
        object_set_label(scc->object, "SCC");
        object_set_order(scc->object, OBJ_ORDER_SCC);
        // instance_data is the CHANNEL, not the chip: that is what lets one
        // member table serve both children.  No free hazard from handing out
        // an interior pointer -- class_desc_t has no destructor, and the
        // channels live and die with the scc_t that contains them.
        scc->channel_a = object_new(&scc_channel_class, &scc->ch[0], "a");
        if (scc->channel_a)
            object_attach(scc->object, scc->channel_a);
        scc->channel_b = object_new(&scc_channel_class, &scc->ch[1], "b");
        if (scc->channel_b)
            object_attach(scc->object, scc->channel_b);
    }

    return scc;
}

// Load a saved scc over one as built (scc_init without its checkpoint).
void scc_load(scc_t *scc, checkpoint_t *checkpoint) {
    // One block per channel, mirroring the save (see scc_checkpoint for
    // why this is not a single two-channel read).
    for (int i = 0; i < 2; i++)
        checkpoint_load_prefix(checkpoint, &scc->ch[i], scc_channel_t);

    uint8_t loopback = 0;
    system_read_checkpoint_data(checkpoint, &loopback, sizeof(loopback));
    scc->external_loopback = loopback != 0;

    // What the host side was still sending (see scc_checkpoint).  The
    // cursors come from a file the user supplies and index the ring, so a
    // value out of range empties the queue rather than read past it.
    for (int i = 0; i < 2; i++) {
        line_in_t *q = &scc->port[i].line_in;
        system_read_checkpoint_data(checkpoint, q, sizeof(*q));
        if (q->head >= LINE_IN_SIZE || q->len > LINE_IN_SIZE) {
            LOG_OBJ(scc->object, 0, "SCC restore: channel %c's line-in queue (head %u, %u bytes) is not valid",
                    i ? 'B' : 'A', q->head, q->len);
            checkpoint_set_error(checkpoint);
            q->head = q->len = 0; // never index past the ring, though the restore fails
        }
    }

    // The chip's copies of its inputs: the pins the cable drives and the
    // port peer's lines (scc_checkpoint).  Nothing is re-driven or recomputed:
    // RR0 is in the channel blocks, and the IRQ output's receiver holds its
    // own copy.
    for (int i = 0; i < 2; i++) {
        uint8_t in[4] = {0};
        system_read_checkpoint_data(checkpoint, in, sizeof in);
        scc->port[i].pins_driven = in[0];
        scc->port[i].pins_level = in[1];
        scc->port[i].peer_present = in[2] != 0;
        scc->port[i].peer_ready = in[3] != 0;
    }

    // Re-link channel back-pointers and ensure index is correct
    for (int i = 0; i < 2; i++) {
        scc->ch[i].scc = scc;
        scc->ch[i].index = i;
    }
}

// Enable or disable external loopback (cable between port A and port B)
void scc_set_external_loopback(scc_t *scc, bool enabled) {
    if (!scc)
        return;
    scc->external_loopback = enabled;
    LOG_OBJ(scc->object, 2, "external loopback %s", enabled ? "enabled" : "disabled");
    // snapshot current DTR so CTS mirroring waits for first real change
    for (int i = 0; i < 2; i++)
        scc->ch[i].loopback_prev_dtr = !!(scc->ch[i].wr[5] & 0x80);
    // apply current signal line state from both channels
    update_loopback_signals(scc, 0);
    update_loopback_signals(scc, 1);
}

// Query external loopback state
bool scc_get_external_loopback(scc_t *scc) {
    return scc ? scc->external_loopback : false;
}

// === Read-only views for the object model ===================================

uint32_t scc_get_pclk_hz(const scc_t *scc) {
    return scc ? scc->pclk_hz : 0;
}
uint32_t scc_get_rtxc_hz(const scc_t *scc) {
    return scc ? scc->rtxc_hz : 0;
}

bool scc_channel_dcd(const scc_t *scc, unsigned int ch) {
    if (!scc || ch > 1)
        return false;
    return (scc->ch[ch].rr[0] & RR0_DCD) != 0;
}

bool scc_channel_tx_empty(const scc_t *scc, unsigned int ch) {
    if (!scc || ch > 1)
        return true;
    // Transmit Buffer Empty (RR0 bit 2), and no synchronous frame waiting
    // in the framing buffer
    return (scc->ch[ch].rr[0] & RR0_TX_BUFFER_EMPTY) && scc->ch[ch].tx.len == 0;
}

unsigned scc_channel_rx_pending(const scc_t *scc, unsigned int ch) {
    if (!scc || ch > 1)
        return 0;
    const scc_channel_t *c = &scc->ch[ch];
    return (unsigned)(c->rx.head - c->rx.tail);
}

// Bytes the host side is still to send on channel `ch` (`receive`), not yet
// in the receive FIFO.
unsigned scc_channel_line_in_pending(const scc_t *scc, unsigned int ch) {
    if (!scc || ch > 1)
        return 0;
    return scc->port[ch].line_in.len;
}

// Bytes waiting in a channel's host-side transmit capture.
size_t scc_channel_sent_pending(const scc_t *scc, unsigned int ch) {
    if (!scc || ch > 1)
        return 0;
    return scc->sent[ch].len;
}

// Bytes the capture had to drop because it filled up before anyone drained it.
uint64_t scc_channel_sent_dropped(const scc_t *scc, unsigned int ch) {
    if (!scc || ch > 1)
        return 0;
    return scc->sent[ch].dropped;
}

// Copy up to `max` captured transmit bytes into `out` and forget them; a
// partial drain keeps the remainder in order for the next call.
size_t scc_channel_take_sent(scc_t *scc, unsigned int ch, uint8_t *out, size_t max) {
    if (!scc || ch > 1 || !out || max == 0)
        return 0;
    size_t take = scc->sent[ch].len < max ? scc->sent[ch].len : max;
    memcpy(out, scc->sent[ch].buf, take);
    // Shuffle any tail down rather than dropping it: the drain is a queue.
    size_t left = scc->sent[ch].len - take;
    if (left)
        memmove(scc->sent[ch].buf, scc->sent[ch].buf + take, left);
    scc->sent[ch].len = left;
    return take;
}

void scc_delete(scc_t *scc) {
    if (!scc)
        return;
    // Drop everything the scheduler still holds for this object before any
    // of it is torn down.
    scheduler_forget_source(scc->scheduler, scc);
    // Tear down object-tree nodes in reverse order (children first).
    object_destroy(&scc->channel_b);
    object_destroy(&scc->channel_a);
    object_destroy(&scc->object);
    // Close the ports' output files
    for (int ch = 0; ch < 2; ch++) {
        if (scc->port[ch].out)
            fclose(scc->port[ch].out);
        free(scc->port[ch].out_path);
    }
    free(scc);
}

void scc_checkpoint(scc_t *restrict scc, checkpoint_t *checkpoint) {
    if (!scc || !checkpoint)
        return;

    // Each channel's plain data, up to its embedded scc back-pointer, as its
    // OWN block.
    //
    // This was one block of `offsetof(scc_channel_t, scc) * 2` bytes starting at
    // ch[0], which assumed the channels are packed at the PREFIX size.  They
    // are not: the stride is sizeof(scc_channel_t), eight bytes larger because of the
    // back-pointer.  So the single block ran off the end of ch[0]'s prefix
    // and covered ch[0]'s `scc` pointer -- a host heap address, in the save
    // file -- and then stopped eight bytes short of the end of ch[1]'s,
    // silently dropping channel B's `brg` (baud rate generator: time
    // constant, counter, enable, clock source), `loopback_prev_dtr` and
    // `rx_special` from every checkpoint.
    // Channel B is the LocalTalk channel on a Mac, and rx_special is the
    // SDLC end-of-frame latch the PDM native LocalTalk driver waits on.
    //
    // Per channel, the two are the same number only when the prefix happens
    // to fill the struct, so the loop is the form that cannot drift.
    for (int i = 0; i < 2; i++)
        checkpoint_save_prefix(checkpoint, &scc->ch[i], scc_channel_t);

    // The external loopback cable.  It sits outside the per-channel
    // blocks because it is a property of the two ports TOGETHER, and it was
    // left out of the stream entirely -- so a restore quietly unplugged the
    // cable, and a serial loopback row that saved and resumed found port A
    // talking to nobody.  It is host-side wiring rather than guest state,
    // which is exactly why the guest cannot put it back.
    uint8_t loopback = scc->external_loopback ? 1 : 0;
    system_write_checkpoint_data(checkpoint, &loopback, sizeof(loopback));

    // Text the host side was still sending (`receive`), with its pending
    // character-time event: the scheduler restores the event, and the event
    // needs the bytes.  Cable state like `loopback`, so outside the channel
    // blocks.
    for (int i = 0; i < 2; i++)
        system_write_checkpoint_data(checkpoint, &scc->port[i].line_in, sizeof(scc->port[i].line_in));

    // The chip's copies of its inputs (scc_load)
    for (int i = 0; i < 2; i++) {
        uint8_t in[4] = {scc->port[i].pins_driven, scc->port[i].pins_level, scc->port[i].peer_present,
                         scc->port[i].peer_ready};
        system_write_checkpoint_data(checkpoint, in, sizeof in);
    }

    // Note: we intentionally do not save the scc back-pointer, nor the memory_interface
    // function pointers or the mapping pointer. Those are runtime-specific and re-initialized
    // on startup.
}

// === Object-model class descriptors =========================================
//
// The `scc` root object has a writable `loopback` attribute, an immutable
// view of the BRG source clocks, a `reset()` method, and per-channel
// children `a` / `b`.
//
// The root object's instance_data is the scc_t* (lifetime is tied to
// scc_init / scc_delete).  Each CHANNEL object's instance_data is its own
// `&scc->ch[i]`, which carries both `index` and a back-pointer to the chip,
// so one shared member table serves both children: per-OBJECT instance_data
// -- the second argument to object_new -- is the right place for "which
// instance am I", not a per-member `user_data` and a table per instance.
// `user_data` is per-MEMBER, which is why using it forced a second table and
// a pair of thunks per method, and why the two tables could silently drift
// apart.

static scc_t *scc_from(struct object *self) {
    return (scc_t *)object_data(self);
}

// ...and for a channel node, whose instance_data is the scc_channel_t.
static scc_channel_t *ch_from(struct object *self) {
    return (scc_channel_t *)object_data(self);
}

// `loopback` is the writable head attribute — get/set wrap the C API.
static DEF_GETTER(scc_attr_loopback_get) {
    scc_t *scc = scc_from(self);
    return val_bool(scc ? scc_get_external_loopback(scc) : false);
}

static DEF_SETTER(scc_attr_loopback_set) {
    scc_t *scc = scc_from(self);
    if (!scc)
        return val_err("scc not available");
    scc_set_external_loopback(scc, in.b);
    return val_none();
}

static DEF_GETTER(scc_attr_pclk_hz) {
    scc_t *scc = scc_from(self);
    return val_uint(4, scc ? scc_get_pclk_hz(scc) : 0);
}

static DEF_GETTER(scc_attr_rtxc_hz) {
    scc_t *scc = scc_from(self);
    return val_uint(4, scc ? scc_get_rtxc_hz(scc) : 0);
}

static DEF_METHOD(scc_method_reset) {
    scc_t *scc = scc_from(self);
    if (!scc)
        return val_err("scc not available");
    scc_reset(scc);
    return val_none();
}

// --- Channel attributes -----------------------------------------------------
//
// One getter per logical attribute; the channel comes from the node's
// instance data (ch_from, see the block comment above). Three small channel attrs
// exposed for now — the three things existing code already encapsulates
// (`scc_channel_*`). Heavier per-channel views (BRG, baud, sync mode) can land
// later once a real consumer needs them.

static DEF_GETTER(scc_ch_attr_dcd) {
    scc_channel_t *c = ch_from(self);
    if (!c)
        return val_err("scc not available");
    return val_bool(scc_channel_dcd(c->scc, (unsigned)c->index));
}

static DEF_GETTER(scc_ch_attr_tx_empty) {
    scc_channel_t *c = ch_from(self);
    if (!c)
        return val_err("scc not available");
    return val_bool(scc_channel_tx_empty(c->scc, (unsigned)c->index));
}

// Bytes waiting in this channel's host-side transmit capture, and the count
// lost to overflow — a nonzero `sent_dropped` says the script drained too
// late, so an assertion on the text is missing bytes rather than merely failing.
static DEF_GETTER(scc_ch_attr_sent_pending) {
    scc_channel_t *c = ch_from(self);
    if (!c)
        return val_err("scc not available");
    return val_uint(8, scc_channel_sent_pending(c->scc, (unsigned)c->index));
}

static DEF_GETTER(scc_ch_attr_sent_dropped) {
    scc_channel_t *c = ch_from(self);
    if (!c)
        return val_err("scc not available");
    return val_uint(8, scc_channel_sent_dropped(c->scc, (unsigned)c->index));
}

static DEF_GETTER(scc_ch_attr_rx_pending) {
    scc_channel_t *c = ch_from(self);
    if (!c)
        return val_err("scc not available");
    // Still on the line plus waiting in the FIFO: zero means the guest has
    // read everything `receive` sent
    unsigned ch = (unsigned)c->index;
    return val_uint(4, scc_channel_line_in_pending(c->scc, ch) + scc_channel_rx_pending(c->scc, ch));
}

// `output`: the host file this channel's transmitted bytes go to, or none.
static DEF_GETTER(scc_ch_attr_output) {
    scc_channel_t *c = ch_from(self);
    if (!c)
        return val_err("scc not available");
    const char *path = scc_get_output(c->scc, (unsigned)c->index);
    return path ? val_str(path) : val_none();
}

// `output = "path"` opens (creating or truncating) the file and streams
// every asynchronous byte the guest transmits into it; `output = none`
// closes it.  Either way the port's wired ready line follows.
static DEF_SETTER(scc_ch_attr_output_set) {
    scc_channel_t *c = ch_from(self);
    if (!c)
        return val_err("scc not available");
    if (in.kind == VK_NONE) {
        scc_set_output(c->scc, (unsigned)c->index, NULL);
        return val_none();
    }
    if (!in.s || !*in.s)
        return val_err("output: expected a file path or none");
    if (!scc_set_output(c->scc, (unsigned)c->index, in.s))
        return val_err("output: cannot open '%s' for writing", in.s);
    return val_none();
}

// `device`: the name of the device plugged into this channel, or none.
static DEF_GETTER(scc_ch_attr_device) {
    scc_channel_t *c = ch_from(self);
    if (!c)
        return val_err("scc not available");
    // Asked of the peer, not stored
    scc_t *scc = c->scc;
    if (!scc->peer || !scc->port[c->index].peer_present || !scc->peer->name)
        return val_none();
    return val_str(scc->peer->name(scc->peer_ctx, (unsigned)c->index));
}

// Send bytes to a channel's receiver from the far end of the cable, the way
// a terminal sends typed text: queued host-side and delivered one character
// time apart at the channel's programmed rate (line_in_callback).  Each byte
// arrives through the same path a device on the cable uses -- receive FIFO,
// RR0's Rx Character Available, the receive interrupt when enabled.  Returns
// at once with the count queued; `rx_pending` reaches zero once the guest has
// read them all.
//
// Without this the emulated serial ports could only ever TRANSMIT, so a guest
// that waits for serial input could never be answered — and some do.  Copland's
// "(Debug)" build is the case that prompted it: its loader prints over the
// modem port and then polls RR0 bit 0 for a reply from the Power Macintosh
// Debugger, forever, because nothing on this side can ever set that bit.
static DEF_METHOD(scc_ch_method_receive) {
    scc_channel_t *c = ch_from(self);
    if (!c)
        return val_err("scc not available");
    if (argc != 1)
        return val_err("receive: expected one argument");

    scc_t *scc = c->scc;

    const uint8_t *bytes;
    size_t len;
    uint8_t one;
    if (argv[0].kind == VK_STRING) {
        bytes = (const uint8_t *)argv[0].s;
        len = argv[0].s ? strlen(argv[0].s) : 0;
    } else if (argv[0].kind == VK_INT || argv[0].kind == VK_UINT) {
        one = (uint8_t)(argv[0].kind == VK_INT ? (uint64_t)argv[0].i : argv[0].u);
        bytes = &one;
        len = 1;
    } else {
        return val_err("receive: expected a string or a byte value");
    }

    // A full host-side queue takes what fits; the count says how much
    size_t accepted = scc_line_send(scc, (unsigned)c->index, bytes, len);
    if (accepted)
        LOG_OBJ(scc->object, 3, "receive: ch=%d queued %zu byte(s)", c->index, accepted);
    return val_uint(4, accepted);
}

// Drain this channel's transmit capture and return it as text — the mirror of
// `receive`, and the reason it exists: a guest serial console (MkLinux's
// `console=ttya`, Copland's loader) is otherwise readable only by turning on
// the `z8530` class's log and reassembling hex bytes by eye.  A drain hands the
// same text to the script, so serial output becomes an assertion.
//
// Printable ASCII, tab, CR and LF pass through; a literal backslash is doubled
// and every other byte is escaped `\xNN`, so the result is greppable text that
// still says exactly which bytes came off the wire.
static DEF_METHOD(scc_ch_method_sent) {
    scc_channel_t *c = ch_from(self);
    if (!c)
        return val_err("scc not available");
    scc_t *scc = c->scc;
    unsigned idx = (unsigned)c->index;
    size_t pending = scc_channel_sent_pending(scc, idx);
    if (pending == 0)
        return val_str("");

    uint8_t *raw = (uint8_t *)malloc(pending);
    char *text = (char *)malloc(pending * 4 + 1); // worst case: every byte \xNN
    if (!raw || !text) {
        free(raw);
        free(text);
        return val_err("sent: out of memory");
    }
    size_t len = scc_channel_take_sent(scc, idx, raw, pending);

    size_t o = 0;
    for (size_t i = 0; i < len; i++) {
        uint8_t b = raw[i];
        if (b == '\\') {
            text[o++] = '\\';
            text[o++] = '\\';
        } else if (b == '\t' || b == '\n' || b == '\r' || (b >= 0x20 && b < 0x7F)) {
            text[o++] = (char)b;
        } else {
            o += (size_t)snprintf(text + o, 5, "\\x%02X", b);
        }
    }
    text[o] = '\0';

    value_t v = val_str(text);
    free(text);
    free(raw);
    LOG_OBJ(scc->object, 3, "sent: ch=%u drained %zu byte(s)", idx, len);
    return v;
}

static const arg_decl_t scc_ch_receive_args[] = {
    {.name = "data",
     .kind = VK_ANY,
     .validation_flags = OBJ_ARG_POLY,
     .doc = "String to deliver, or a single byte value"},
};

static const member_t scc_ch_members[] = {
    {.kind = MK_ATTR,
     .name = "index",
     .doc = "Channel number: 0 = channel A (modem port), 1 = channel B (printer port)",
     .attr = {.type = VK_INT, OBJ_INT_GET(scc_channel_t, index)}},
    {.kind = MK_ATTR,
     .name = "dcd",
     .doc = "State of this channel's DCD input — on a Mac it is wired to the mouse/disk interrupt, not a modem",
     .attr = {.type = VK_BOOL, .get = scc_ch_attr_dcd}},
    {.kind = MK_ATTR,
     .name = "tx_empty",
     .doc = "True when the transmit buffer has drained and the guest may write the next byte",
     .attr = {.type = VK_BOOL, .get = scc_ch_attr_tx_empty}},
    {.kind = MK_ATTR,
     .name = "rx_pending",
     .doc = "Bytes `receive` sent that the guest has not read yet: still on the line, or in the receive FIFO",
     .attr = {.type = VK_UINT, .get = scc_ch_attr_rx_pending}},
    {.kind = MK_ATTR,
     .name = "sent_pending",
     .flags = M_CAT_ADVANCED,
     .doc = "Bytes the guest has transmitted that are waiting in the host-side capture buffer",
     .attr = {.type = VK_UINT, .get = scc_ch_attr_sent_pending}},
    {.kind = MK_ATTR,
     .name = "sent_dropped",
     .flags = M_CAT_ADVANCED,
     .doc = "Transmitted bytes lost because the capture buffer overflowed; nonzero means a script drained too "
            "late, so an assertion on the text is reading an incomplete stream", .attr = {.type = VK_UINT, .get = scc_ch_attr_sent_dropped}},
    {.kind = MK_ATTR,
     .name = "output",
     .doc = "Host file the channel's transmitted bytes stream into (asynchronous mode), or none; setting it "
            "stands for a ready device on the cable", .attr = {.type = VK_STRING,
              .validation_flags = OBJ_ARG_NONE_OK,
              .get = scc_ch_attr_output,
              .set = scc_ch_attr_output_set}},
    {.kind = MK_ATTR,
     .name = "device",
     .doc = "The device plugged into this port (a printer), or none",
     .attr = {.type = VK_STRING, .validation_flags = OBJ_ARG_NONE_OK, .get = scc_ch_attr_device}},
    {.kind = MK_METHOD,
     .name = "receive",
     .doc = "Send bytes to this channel's receiver as a terminal on the cable would: one character time apart "
            "at the programmed rate.  Returns the count queued; `rx_pending` is zero once the guest read them", .method = {.args = scc_ch_receive_args, .nargs = 1, .result = VK_UINT, .fn = scc_ch_method_receive}},
    {.kind = MK_METHOD,
     .name = "sent",
     .doc = "Drain and return the text this channel has transmitted since the last call",
     .method = {.args = NULL, .nargs = 0, .result = VK_STRING, .fn = scc_ch_method_sent}},
};

static const class_desc_t scc_channel_class = {
    .name = "scc_channel",
    .doc = "One SCC serial channel: queued output, injected input",
    .members = scc_ch_members,
    .n_members = sizeof(scc_ch_members) / sizeof(scc_ch_members[0]),
};

static const member_t scc_members[] = {
    {.kind = MK_ATTR,
     .name = "loopback",
     .doc = "External loopback (port A TX → port B RX, port B TX → port A RX)",
     .flags = 0,
     .attr = {.type = VK_BOOL, .get = scc_attr_loopback_get, .set = scc_attr_loopback_set}},
    {.kind = MK_ATTR,
     .name = "pclk_hz",
     .doc = "PCLK source frequency (Hz)",
     .attr = {.type = VK_UINT, .get = scc_attr_pclk_hz, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "rtxc_hz",
     .doc = "RTxC source frequency (Hz)",
     .attr = {.type = VK_UINT, .get = scc_attr_rtxc_hz, .set = NULL}},
    {.kind = MK_METHOD,
     .name = "reset",
     .doc = "Reset the SCC (both channels)",
     .flags = M_CAT_ADVANCED,
     .method = {.args = NULL, .nargs = 0, .result = VK_NONE, .fn = scc_method_reset}},
};

// The SCC's lifecycle: its block, saved and loaded over it as built; the
// board's /RESET net reaches it (object_life_t.reset)
OBJECT_LIFE(scc_class_life, scc_t, scc_checkpoint, scc_load, scc_reset);

// Built by the engine (machine_build.h): its interrupt is connected by the
// board (scc_irq).
static void *scc_build_construct(struct object *self, const void *params, struct config *cfg) {
    const scc_params_t *p = params;
    return scc_init(self, cfg->scheduler, p->pclk_hz, p->rtxc_hz);
}
// Freed with the machine
OBJECT_DESTROY_WITH(scc_build_destroy, scc_t, scc_delete)
// The SCC's entry: its clocks
static const param_field_t scc_fields[] = {
    PARAM_FIELD(scc_params_t, pclk_hz, PARAM_UINT, "pclk_hz"),
    PARAM_FIELD(scc_params_t, rtxc_hz, PARAM_UINT, "rtxc_hz"),
};
static const object_build_ops_t scc_build = {PARAM_FIELDS(scc_fields), .construct = scc_build_construct,
                                             .destroy = scc_build_destroy};

// The baud generators, paced transmit, the line input and the end of a
// message (each saved)
static const event_decl_t scc_events[] = {
    {"brg",      true },
    {"tx",       true },
    {"line_in",  true },
    {"tx_eom",   true },
    {"rx_abort", true },
    {NULL,       false}
};

const class_desc_t scc_class = {
    .events = scc_events,
    .build = &scc_build,
    .params_size = sizeof(scc_params_t),
    .life = &scc_class_life,
    .name = "z8530",
    .role = "serial",
    .doc = "The Z8530 SCC serial controller: channels a and b",
    .members = scc_members,
    .n_members = sizeof(scc_members) / sizeof(scc_members[0]),
};

// The node in the machine's tree (see the header).
struct object *scc_object(scc_t *self) {
    return self ? self->object : NULL;
}

line_t *scc_irq(scc_t *scc) {
    return &scc->irq;
}

pulse_t *scc_rx_arrived(scc_t *scc) {
    return &scc->rx_arrived;
}
