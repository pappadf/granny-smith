// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// Egret's send-abandon watchdog, and the engine it shares with Cuda
// (adb_mcu_link.c).
//
// Egret's link is free for unsolicited traffic only while its transport is
// idle (egret_link_free), and it left SENDING only on a host port-B edge.
// So a response whose attention byte the host never takes wedged the
// transport for the rest of the run, and with it the 1-second tick AND the
// ADB autopoll: no clock, no keyboard, no mouse, on the IIsi, the LC and the
// Quadra 900.  The watchdog that prevents it is the shared engine's now, the
// same one Cuda has always had; the host driver is shared too -- the Egret
// Manager serves both.

// These tests drive the wire protocol the way VIA1 does: port-B edges in,
// shift-register bytes out.

#include "egret.h"

#include "adb.h"
#include "adb_mcu_link.h"
#include "checkpoint.h"
#include "object.h"
#include "rtc.h"
#include "via.h"

#include "test_assert.h"

#include "stub_event_type.h"
#include <stdint.h>
#include <stdio.h>
#include <string.h>

// ============================================================
// Recording scheduler
// ============================================================
//
// egret.c names each event type as it registers it, so the tests address
// callbacks by name ("tick", "adb_talk", "sendto", "resend") rather than by
// guessing at scheduling order.

#define MAX_EVENTS 16

static struct {
    event_callback_t cb;
    void *src;
    uint64_t data;
    bool live;
} s_events[MAX_EVENTS];

static struct {
    const char *name;
    event_callback_t cb;
} s_types[8];
static int s_type_count;

static event_callback_t cb_named(const char *name) {
    for (int i = 0; i < s_type_count; i++)
        if (strcmp(s_types[i].name, name) == 0)
            return s_types[i].cb;
    return NULL;
}

sched_event_t scheduler_new_event_type(struct scheduler *s, void *src, const char *en, event_callback_t cb) {
    (void)s, (void)src;
    ASSERT_TRUE(s_type_count < (int)(sizeof s_types / sizeof s_types[0]));
    s_types[s_type_count].name = en;
    s_types[s_type_count].cb = cb;
    s_type_count++;
    return stub_event_type(src, en, cb);
}

event_t *scheduler_new_cpu_event_ex(struct scheduler *restrict s, sched_event_t ev_, uint64_t data, uint64_t cycles,
                                    uint64_t ns, bool periodic) {
    event_callback_t cb = stub_ev_callback(ev_);
    (void)cb;
    void *src = stub_ev_source(ev_);
    (void)src;
    (void)periodic;
    (void)s, (void)cycles, (void)ns;
    for (int i = 0; i < MAX_EVENTS; i++)
        if (!s_events[i].live) {
            s_events[i].cb = cb;
            s_events[i].src = src;
            s_events[i].data = data;
            s_events[i].live = true;
            return NULL;
        }
    ASSERT_TRUE(0 && "event table full");
    return NULL;
}

void remove_event(struct scheduler *restrict s, sched_event_t ev_) {
    event_callback_t cb = stub_ev_callback(ev_);
    (void)cb;
    void *src = stub_ev_source(ev_);
    (void)src;
    (void)s;
    for (int i = 0; i < MAX_EVENTS; i++)
        if (s_events[i].live && s_events[i].cb == cb && s_events[i].src == src)
            s_events[i].live = false;
}

bool has_event(struct scheduler *restrict s, sched_event_t ev_) {
    event_callback_t cb = stub_ev_callback(ev_);
    (void)cb;
    (void)s;
    for (int i = 0; i < MAX_EVENTS; i++)
        if (s_events[i].live && s_events[i].cb == cb)
            return true;
    return false;
}

void scheduler_forget_source(struct scheduler *s, void *source) {
    (void)s;
    for (int i = 0; i < MAX_EVENTS; i++)
        if (s_events[i].src == source)
            s_events[i].live = false;
}

static bool armed(const char *name) {
    event_callback_t cb = cb_named(name);
    ASSERT_TRUE(cb != NULL);
    for (int i = 0; i < MAX_EVENTS; i++)
        if (s_events[i].live && s_events[i].cb == cb)
            return true;
    return false;
}

// Run the pending event of this type, the way the scheduler does: dequeue
// first, then call.  egret.c's periodic handlers re-arm themselves.
static void fire(const char *name) {
    event_callback_t cb = cb_named(name);
    ASSERT_TRUE(cb != NULL);
    for (int i = 0; i < MAX_EVENTS; i++)
        if (s_events[i].live && s_events[i].cb == cb) {
            void *src = s_events[i].src;
            uint64_t d = s_events[i].data;
            s_events[i].live = false;
            cb(src, d);
            return;
        }
    ASSERT_TRUE(0 && "no such event pending");
}

// ============================================================
// Link stubs
// ============================================================

void system_write_checkpoint_data_loc(checkpoint_t *cp, const void *data, size_t size, const char *tag,
                                      const char *file, int line) {
    (void)tag;
    (void)cp, (void)data, (void)size, (void)file, (void)line;
}
void system_read_checkpoint_data_loc(checkpoint_t *cp, void *data, size_t size, const char *tag, const char *file,
                                     int line) {
    (void)tag;
    (void)cp, (void)data, (void)size, (void)file, (void)line;
}

uint32_t rtc_get_seconds(const rtc_t *rtc) {
    (void)rtc;
    return 0;
}
void rtc_set_seconds(rtc_t *restrict rtc, uint32_t mac_seconds) {
    (void)rtc, (void)mac_seconds;
}
uint8_t rtc_pram_read(const rtc_t *rtc, uint8_t addr) {
    (void)rtc, (void)addr;
    return 0;
}
bool rtc_pram_write(rtc_t *rtc, uint8_t addr, uint8_t value) {
    (void)rtc, (void)addr, (void)value;
    return true;
}

// One ADB device with something to say, so autopoll produces a packet.
static bool s_adb_has_data;
uint8_t adb_keyboard_address(adb_t *adb) {
    (void)adb;
    return 2;
}
uint8_t adb_mouse_address(adb_t *adb) {
    (void)adb;
    return 3;
}
bool adb_transact(adb_t *adb, uint8_t cmd, const uint8_t *in_data, int in_data_len, uint8_t *out_data, int *out_len) {
    (void)adb, (void)cmd, (void)in_data, (void)in_data_len;
    if (!s_adb_has_data) {
        *out_len = 0;
        return false;
    }
    out_data[0] = 0x11;
    out_data[1] = 0x22;
    *out_len = 2;
    return true;
}
// Emulated time stands still here: the auto-poll period is never waited out.
double scheduler_time_ns(struct scheduler *restrict s) {
    (void)s;
    return 0.0;
}
bool adb_has_data(const adb_t *adb) {
    (void)adb;
    return s_adb_has_data;
}
// The device with data is the keyboard at address 2.  Device selection is
// adb_mcu_link.c's and has its own suite (adb); here it only has to answer,
// so that the autopoll path produces a packet.
bool adb_device_has_data(const adb_t *adb, uint8_t addr) {
    (void)adb;
    return s_adb_has_data && addr == 2;
}
int adb_next_input(const adb_t *adb) {
    (void)adb;
    return ADB_NO_INPUT_ORDER;
}
bool adb_srq(const adb_t *adb, uint16_t mask, uint8_t except) {
    (void)adb, (void)mask, (void)except;
    return false;
}
int adb_report_bytes(const adb_t *adb, uint8_t addr) {
    (void)adb, (void)addr;
    return 2;
}
// The bus's data pulse's receiver: the test fires it to announce new data,
// as adb.c does when a device gets some.
static egret_t *s_data_rx;
// The engine's events are named by the chip's node; the suite has no tree
void scheduler_set_source_object(struct scheduler *s, const void *source, struct object *object) {
    (void)s, (void)source, (void)object;
}
// The RTC's unconnected store (rtc.c): the clock reads zero
static uint32_t none_get_seconds(void *peer) {
    (void)peer;
    return 0;
}
static void none_set_seconds(void *peer, uint32_t secs) {
    (void)peer, (void)secs;
}
static uint8_t none_pram_read(void *peer, uint8_t addr) {
    (void)peer, (void)addr;
    return 0;
}
static void none_pram_write(void *peer, uint8_t addr, uint8_t value) {
    (void)peer, (void)addr, (void)value;
}
const rtc_store_ops_t rtc_store_none = {.get_seconds = none_get_seconds,
                                        .set_seconds = none_set_seconds,
                                        .pram_read = none_pram_read,
                                        .pram_write = none_pram_write};

// The VIA side: the shift register and the PB3 (xcvrSes) level Egret drives.
static uint8_t s_sr[64];
static int s_sr_len;
static bool s_xcvr_high;

// egret.c builds its object nodes; the suite runs without an object tree.
struct object *object_new(const class_desc_t *cls, void *instance_data, const char *name) {
    (void)cls, (void)instance_data, (void)name;
    return NULL;
}
void object_attach(struct object *parent, struct object *child) {
    (void)parent, (void)child;
}
void object_destroy(struct object **slot) {
    if (slot)
        *slot = NULL;
}
void adb_detach_bus(adb_t *adb) {
    (void)adb;
}

// Egret's outputs, connected to the mock VIA's SR and PB3
static void sr_in(void *rx, uint32_t byte) {
    (void)rx;
    if (s_sr_len < (int)sizeof s_sr)
        s_sr[s_sr_len++] = (uint8_t)byte;
}
static void xcvr_in(void *rx, bool level) {
    (void)rx;
    s_xcvr_high = level;
}

// ============================================================
// Driving the wire
// ============================================================

#define PB_XCVRSES (1u << 3)
#define PB_VIAFULL (1u << 4)
#define PB_SYSSES  (1u << 5)

#define PKT_PSEUDO     0x01
#define PKT_TICK       0x03
#define CMD_NOP        0x00
#define CMD_APOLL      0x01
#define CMD_WR1SECMODE 0x1B

#define EG_TX_GUARD 16 // more byte-pulses than any packet in these tests needs

static uint8_t s_pb; // the port-B level the host is driving

static void pb(egret_t *eg, uint8_t level) {
    s_pb = level;
    egret_via1_pb_input(eg, level);
}

static egret_t *setup(void) {
    memset(s_events, 0, sizeof s_events);
    s_type_count = 0;
    s_sr_len = 0;
    s_pb = 0;
    s_adb_has_data = false;

    // Non-NULL adb: egret_adb_service gates on the pointer, and the
    // stubs above never dereference it.
    egret_t *eg = egret_init((struct adb *)1, (struct scheduler *)1);
    ASSERT_TRUE(eg != NULL);
    egret_object_class.life->power_on(eg); // the tick runs from power-on
    line_connect(egret_xcvr(eg), xcvr_in, NULL, NULL);
    pulse_connect(egret_sr_out(eg), sr_in, NULL);
    s_data_rx = eg;
    return eg;
}

// The host's side of a command packet, stopping at the attention byte:
// raise sysSes, shift the bytes out, drop sysSes.  Egret answers by pushing
// the attention byte into the SR and asserting xcvrSes.
static void host_sends(egret_t *eg, const uint8_t *cmd, int len) {
    pb(eg, PB_SYSSES);
    for (int i = 0; i < len; i++)
        egret_via1_shift_input(eg, cmd[i]);
    pb(eg, 0);
}

static void host_sends_nop(egret_t *eg) {
    const uint8_t nop[] = {PKT_PSEUDO, CMD_NOP};
    host_sends(eg, nop, 2);
}

// ...and the rest of the exchange: assert sysSes to take the attention
// byte, then pulse viaFull for each byte after it until Egret raises
// xcvrSes on the last one, then drop sysSes to close the session.
static void host_takes_response(egret_t *eg) {
    pb(eg, PB_SYSSES);
    for (int i = 0; i < EG_TX_GUARD && !s_xcvr_high; i++) {
        pb(eg, PB_SYSSES | PB_VIAFULL);
        pb(eg, PB_SYSSES);
    }
    pb(eg, 0);
}

// A command the host does see through, leaving the bus idle.
static void host_exchange(egret_t *eg, const uint8_t *cmd, int len) {
    host_sends(eg, cmd, len);
    host_takes_response(eg);
}

// ============================================================
// Tests
// ============================================================

// A host that walks away mid-response must not wedge the transport, and with
// it every unsolicited packet Egret ever sends.
TEST(test_an_unclaimed_response_does_not_wedge_the_transport) {
    egret_t *eg = setup();

    // Unsolicited traffic is off until the host asks for it, so ask.
    const uint8_t apoll_on[] = {PKT_PSEUDO, CMD_APOLL, 0x01};
    host_exchange(eg, apoll_on, 3);

    host_sends_nop(eg);
    ASSERT_TRUE(!s_xcvr_high); // xcvrSes asserted: packet in flight
    ASSERT_TRUE(armed("sendto")); // ...and the watchdog is running

    // The host never comes back.  The watchdog reaps.
    fire("sendto");
    ASSERT_TRUE(s_xcvr_high); // transport released

    // The proof that it is unwedged (not in SENDING forever): an
    // unsolicited packet gets out.  A
    // device has data, so Egret runs its Talk; the auto-poll packet then
    // waits behind the reaped reply, which is re-presented first and would
    // otherwise be overwritten in tx_buf.
    s_adb_has_data = true;
    egret_adb_data_in(s_data_rx, 0);
    int before = s_sr_len;
    fire("adb_talk");
    ASSERT_EQ_INT(before, s_sr_len); // waits for the reaped reply
    fire("resend");
    ASSERT_TRUE(s_sr_len > before); // the reply, re-presented
    before = s_sr_len;
    host_takes_response(eg);
    // Taken, the link is free, and the waiting auto-poll packet goes out at
    // once: its attention byte is in the SR with xcvrSes asserted again.
    ASSERT_TRUE(s_sr_len > before + 1);
    ASSERT_TRUE(!s_xcvr_high);
    egret_delete(eg);
}

// The auto-poll queue (adb_mcu_link.c, Egret's and Cuda's): a packet the
// host left unclaimed goes back AHEAD of one the next Talk built meanwhile,
// and that one is kept, not overwritten.  Overwriting it lost a
// [Shift-up, e-down] report under Quake III on Mac OS 9 (Cuda): Shift stuck,
// the e gone.
TEST(test_an_unclaimed_auto_poll_packet_goes_back_ahead_of_a_newer_one) {
    adb_mcu_autopoll_t ap = {0};
    const uint8_t older[6] = {0x00, 0x00, 0x40, 0x2C, 0x27, 0xA7}; // ' down, ' up
    const uint8_t newer[6] = {0x00, 0x00, 0x40, 0x2C, 0xB8, 0x0E}; // Shift up, e down
    uint8_t tx[ADB_MCU_AP_MAX];

    // The newer one waits for the link, the older one comes back unclaimed
    adb_mcu_autopoll_requeue(&ap, newer, 6);
    adb_mcu_autopoll_requeue(&ap, older, 6);

    ASSERT_EQ_INT(6, adb_mcu_autopoll_take(&ap, tx));
    ASSERT_EQ_INT(0x27, tx[4]); // the older first
    ASSERT_EQ_INT(6, adb_mcu_autopoll_take(&ap, tx));
    ASSERT_EQ_INT(0xB8, tx[4]); // then the newer, whole
    ASSERT_EQ_INT(0x0E, tx[5]);
    ASSERT_EQ_INT(0, adb_mcu_autopoll_take(&ap, tx));

    // A sync drops both
    adb_mcu_autopoll_requeue(&ap, newer, 6);
    adb_mcu_autopoll_requeue(&ap, older, 6);
    adb_mcu_autopoll_drop(&ap);
    ASSERT_EQ_INT(0, adb_mcu_autopoll_take(&ap, tx));
}

// Auto-poll runs on data, not on a clock: nothing is scheduled while no
// device has data, and a Talk runs as soon as one does.
TEST(test_auto_poll_runs_on_data_not_on_a_clock) {
    egret_t *eg = setup();
    const uint8_t apoll_on[] = {PKT_PSEUDO, CMD_APOLL, 0x01};
    host_exchange(eg, apoll_on, 3);
    ASSERT_TRUE(!armed("adb_talk")); // quiet bus: nothing runs

    s_adb_has_data = true;
    egret_adb_data_in(s_data_rx, 0);
    ASSERT_TRUE(armed("adb_talk"));
    int before = s_sr_len;
    fire("adb_talk");
    ASSERT_TRUE(s_sr_len > before); // the link was free: the packet went out

    egret_delete(eg);
}

// The LC III ROM ends a reply in two writes: viaFull low, then sysSes low.  An
// auto-poll packet that waited for the link goes out after the second one:
// sent after the first, the sysSes edge would cut it off at its attention byte.
TEST(test_a_waiting_auto_poll_packet_goes_out_after_the_session_closes) {
    egret_t *eg = setup();
    const uint8_t apoll_on[] = {PKT_PSEUDO, CMD_APOLL, 0x01};
    host_exchange(eg, apoll_on, 3);

    host_sends_nop(eg);
    s_adb_has_data = true;
    egret_adb_data_in(s_data_rx, 0);
    fire("adb_talk"); // the packet waits: a reply is on its way
    pb(eg, PB_SYSSES);
    for (int i = 0; i < EG_TX_GUARD && !s_xcvr_high; i++) {
        pb(eg, PB_SYSSES | PB_VIAFULL);
        pb(eg, PB_SYSSES);
    }
    int before = s_sr_len;
    pb(eg, PB_SYSSES | PB_VIAFULL);
    pb(eg, PB_SYSSES);
    ASSERT_EQ_INT(before, s_sr_len);
    pb(eg, 0);
    ASSERT_EQ_INT(before + 1, s_sr_len); // the attention byte...
    ASSERT_TRUE(!s_xcvr_high); // ...of a packet with more to come

    egret_delete(eg);
}

// The reaped response is not thrown away.  An autopoll reply's ADB data
// left the device queue when the packet was built, so dropping it loses a
// keystroke outright; the packet is parked and offered again.
TEST(test_a_reaped_response_is_re_presented) {
    egret_t *eg = setup();

    host_sends_nop(eg);
    fire("sendto");
    ASSERT_TRUE(armed("resend"));

    int before = s_sr_len;
    fire("resend");
    ASSERT_EQ_INT(before + 1, s_sr_len); // the attention byte, again
    ASSERT_TRUE(!s_xcvr_high);

    // And the re-presented reply carries NO watchdog: the host is
    // mid-driver-install with interrupts masked, which is why it missed
    // the first presentation.
    ASSERT_TRUE(!armed("sendto"));

    egret_delete(eg);
}

// A tick is the one packet worth dropping: it is a clock edge, it will
// come again in a second, and re-presenting stale ones would bunch them.
TEST(test_a_reaped_tick_is_dropped_not_re_presented) {
    egret_t *eg = setup();

    const uint8_t onesec_on[] = {PKT_PSEUDO, CMD_WR1SECMODE, 0x03};
    host_exchange(eg, onesec_on, 3);

    fire("tick");
    ASSERT_TRUE(!s_xcvr_high); // a tick is on the wire
    ASSERT_TRUE(armed("sendto"));

    fire("sendto");
    ASSERT_TRUE(s_xcvr_high); // transport released
    ASSERT_TRUE(!armed("resend")); // ...and the tick is gone for good

    egret_delete(eg);
}

// The ordinary path must be untouched: a host that engages cancels the
// watchdog, so a slow-but-live exchange is never reaped underneath it.
TEST(test_host_engagement_cancels_the_watchdog) {
    egret_t *eg = setup();

    host_sends_nop(eg);
    ASSERT_TRUE(armed("sendto"));

    pb(eg, PB_SYSSES); // host asserts sysSes to take the byte
    ASSERT_TRUE(!armed("sendto"));

    egret_delete(eg);
}

// A command the host starts while a reply is parked supersedes it -- the
// host has moved on, and re-presenting on top of a fresh exchange would
// put two attention bytes on the wire.
TEST(test_a_new_command_supersedes_a_parked_reply) {
    egret_t *eg = setup();

    host_sends_nop(eg);
    fire("sendto");
    ASSERT_TRUE(armed("resend"));

    host_sends_nop(eg); // a fresh command
    fire("resend"); // the parked one must decline

    // Only the new exchange's attention byte, not a second one on top.
    ASSERT_TRUE(!s_xcvr_high);
    ASSERT_TRUE(armed("sendto")); // the fresh reply has its own watchdog

    egret_delete(eg);
}

// Neither the construction nor a load arms anything: the self-re-arming tick
// is power_on's, and a restore's event queue is the saved one
// (scheduler_restore_events), so a load adding its own would run two chains.
TEST(test_restore_arms_no_events) {
    memset(s_events, 0, sizeof s_events);
    s_type_count = 0;
    egret_t *eg = egret_init((struct adb *)1, (struct scheduler *)1);
    ASSERT_TRUE(eg != NULL);
    int built = 0;
    for (int i = 0; i < MAX_EVENTS; i++)
        built += s_events[i].live;
    ASSERT_EQ_INT(0, built); // a construct arms nothing: the tick is power_on's
    egret_load(eg, (checkpoint_t *)1);
    int loaded = 0;
    for (int i = 0; i < MAX_EVENTS; i++)
        loaded += s_events[i].live;
    ASSERT_EQ_INT(built, loaded);
    egret_delete(eg);
}

int main(void) {
    RUN(test_an_unclaimed_response_does_not_wedge_the_transport);
    RUN(test_auto_poll_runs_on_data_not_on_a_clock);
    RUN(test_a_waiting_auto_poll_packet_goes_out_after_the_session_closes);
    RUN(test_an_unclaimed_auto_poll_packet_goes_back_ahead_of_a_newer_one);
    RUN(test_a_reaped_response_is_re_presented);
    RUN(test_a_reaped_tick_is_dropped_not_re_presented);
    RUN(test_host_engagement_cancels_the_watchdog);
    RUN(test_a_new_command_supersedes_a_parked_reply);
    RUN(test_restore_arms_no_events);
    printf("[PASS] All egret tests passed\n");
    return 0;
}
