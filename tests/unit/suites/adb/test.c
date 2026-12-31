// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// ADB: the ST-transition filter.
//
// PB5:PB4 on VIA1 are the ADB transaction-state lines ST1:ST0 (Guide 2e
// :4155-4161; the state table at :7545-7552 reads 0 = command, 1 = even,
// 2 = odd, 3 = idle).  PB0-PB2 on the same port are the RTC's bit-banged
// serial lines, and the ROM drives them constantly without meaning to touch
// ST.  Real hardware ignores a port-B write whose ST lines do not change
// electrically, so the model has to as well -- otherwise every RTC clock
// edge looks like a fresh ADB state transition.
//
// The filter and the port-B shadow it needs are one field of the
// transceiver (adb_transceiver.c), inside its checkpointed block, so a
// restore gets back the VIA's actual port-B output.
//
// The observable for the filter: a CMD transition reads the VIA shift
// register exactly once (adb.c reads SR directly there rather than waiting
// for the VIA's shift-complete callback).  A filtered write reads nothing.
//
// The suite also covers adb_autopoll_next (adb_mcu_link.c), the one
// auto-poll engine that Egret, Cuda and the SWIM IOP share.  It polls
// address 0 too: the DevMap is bit-per-address over 0..15.  The IOP ADB Driver ERS defines the
// mask over 0..15 and the order as most-recently-used, with a fallback that
// polls every address ignoring the mask while SRQ persists.

#include "adb.h"
#include "adb_mcu_link.h"
#include "adb_transceiver.h"

#include "checkpoint.h"
#include "scheduler.h"
#include "via.h"

#include "test_assert.h"

#include "stub_event_type.h"
#include <stdint.h>
#include <stdio.h>
#include <string.h>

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
int system_input_key(int adb_code, bool down) {
    (void)adb_code, (void)down;
    return 0;
}
int system_input_key_raw(uint8_t byte) {
    (void)byte;
    return -1;
}

event_t *scheduler_new_cpu_event_ex(struct scheduler *restrict s, sched_event_t ev_, uint64_t data, uint64_t cycles,
                                    uint64_t ns, bool periodic) {
    event_callback_t cb = stub_ev_callback(ev_);
    (void)cb;
    void *src = stub_ev_source(ev_);
    (void)src;
    (void)periodic;
    (void)s, (void)cb, (void)src, (void)data, (void)cycles, (void)ns;
    return NULL;
}
void remove_event(struct scheduler *restrict s, sched_event_t ev_) {
    event_callback_t cb = stub_ev_callback(ev_);
    (void)cb;
    void *src = stub_ev_source(ev_);
    (void)src;
    (void)s, (void)cb, (void)src;
}
sched_event_t scheduler_new_event_type(struct scheduler *s, void *src, const char *en, event_callback_t cb) {
    (void)s, (void)src, (void)en, (void)cb;
    return stub_event_type(src, en, cb);
}
void scheduler_forget_source(struct scheduler *s, void *source) {
    (void)s, (void)source;
}
bool has_event(struct scheduler *restrict s, sched_event_t ev) {
    (void)s, (void)ev;
    return false;
}
void scheduler_set_source_object(struct scheduler *s, const void *source, struct object *object) {
    (void)s, (void)source, (void)object;
}
// adb_mcu_link.c's engine starts with the RTC's unconnected store
const rtc_store_ops_t rtc_store_none = {0};

double scheduler_time_ns(struct scheduler *restrict s) {
    (void)s;
    return 0.0;
}

// The VIA side.  sr_reads is the whole instrument: adb.c reads the shift
// register exactly once per state transition that it acts on.
static int s_sr_reads;
static uint8_t s_sr_value;

uint8_t via_read_sr(via_t *via) {
    (void)via;
    s_sr_reads++;
    return s_sr_value;
}
void via_cancel_pending_shift(via_t *via) {
    (void)via;
}
void via_input(via_t *via, int port, int pin, bool value) {
    (void)via, (void)port, (void)pin, (void)value;
}
void via_input_sr(via_t *via, uint8_t byte) {
    (void)via, (void)byte;
}

// ============================================================
// Helpers
// ============================================================

// ST1:ST0 in PB5:PB4 (Guide 2e :7545-7552).
#define ST_CMD  0x00
#define ST_EVEN 0x10
#define ST_ODD  0x20
#define ST_IDLE 0x30

// The RTC's three lines, which the ROM drives independently of ST.
#define RTC_BITS 0x07

// The VIA side of the transceiver's link: the mocks above
static void link_shift_in(void *peer, uint8_t byte) {
    via_input_sr(peer, byte);
}
static uint8_t link_read_sr(void *peer) {
    return via_read_sr(peer);
}
static void link_cancel_shift(void *peer) {
    via_cancel_pending_shift(peer);
}
static const via_sr_link_ops_t test_link = {
    .shift_in = link_shift_in, .read_sr = link_read_sr, .cancel_shift = link_cancel_shift};

// The VIA-side transceiver on the bus under test, and the auto-poll's MRU
// address (the microcontroller transports keep it)
static adb_xcvr_t *s_x;
static uint8_t s_mru;

static adb_t *setup(void) {
    s_sr_reads = 0;
    s_sr_value = 0x2C; // Talk R0 to address 2 (the keyboard)
    s_mru = 0;
    adb_t *adb = adb_init((struct scheduler *)1);
    ASSERT_TRUE(adb != NULL);
    s_x = adb_xcvr_init(adb, (struct scheduler *)1);
    ASSERT_TRUE(s_x != NULL);
    *adb_xcvr_host_link(s_x) = (via_sr_link_t){.ops = &test_link, .peer = (void *)1};
    pulse_connect(adb_data(adb), adb_xcvr_data_in, s_x); // as the board wires it
    return adb;
}

// Free the transceiver and its bus
static void teardown(adb_t *adb) {
    adb_xcvr_delete(s_x);
    s_x = NULL;
    adb_delete(adb);
}

// ============================================================
// Tests
// ============================================================

// A port-B write that changes only the RTC lines is not an ADB event, no
// matter how many of them the ROM makes.
TEST(test_rtc_bit_banging_is_not_an_adb_transition) {
    adb_t *adb = setup();

    // Get into CMD once, legitimately.
    adb_xcvr_port_b_output(s_x, ST_CMD);
    ASSERT_EQ_INT(1, s_sr_reads);

    // Now bit-bang the RTC underneath it: eight clock edges with data, the
    // shape of one byte to the RTC.  ST never moves.
    for (int i = 0; i < 8; i++) {
        adb_xcvr_port_b_output(s_x, ST_CMD | 0x01); // data
        adb_xcvr_port_b_output(s_x, ST_CMD | 0x03); // clock high
        adb_xcvr_port_b_output(s_x, ST_CMD | 0x01); // clock low
    }
    ASSERT_EQ_INT(1, s_sr_reads); // still one: none of that was ADB

    teardown(adb);
}

// ...and a write that DOES move ST is an event, even when the RTC lines
// move in the same write, which is what the ROM actually does.
TEST(test_an_st_change_still_lands_under_rtc_traffic) {
    adb_t *adb = setup();

    adb_xcvr_port_b_output(s_x, ST_CMD | RTC_BITS);
    ASSERT_EQ_INT(1, s_sr_reads);

    // CMD -> IDLE -> CMD, with the RTC lines flapping throughout.
    adb_xcvr_port_b_output(s_x, ST_IDLE);
    adb_xcvr_port_b_output(s_x, ST_IDLE | 0x05);
    adb_xcvr_port_b_output(s_x, ST_CMD | 0x02);
    ASSERT_EQ_INT(2, s_sr_reads);

    teardown(adb);
}

// The shadow starts at idle, so the ROM's first write -- which on every one
// of these machines is an idle-state port-B init -- is correctly filtered
// rather than being read as a spurious IDLE transition.
TEST(test_the_shadow_starts_idle) {
    adb_t *adb = setup();

    // Two idle writes, differing only below ST: nothing should happen, and
    // in particular the first one must not be treated as a transition.
    adb_xcvr_port_b_output(s_x, ST_IDLE);
    adb_xcvr_port_b_output(s_x, ST_IDLE | RTC_BITS);
    ASSERT_EQ_INT(0, s_sr_reads);

    // The first real transition is the one after it.
    adb_xcvr_port_b_output(s_x, ST_CMD);
    ASSERT_EQ_INT(1, s_sr_reads);

    teardown(adb);
}

// === Auto-poll ==============================================================

// Talk register 0 to `addr`, the command every auto-poll issues.
#define TALK_R0(addr) ((uint8_t)(((addr) << 4) | 0x0C))

// Move a device with a Listen R3.  Handler $FE means "change address,
// preserve the handler" -- the form an OS's enumeration uses.
static void move_device(adb_t *adb, uint8_t from, uint8_t to) {
    uint8_t data[2] = {to, 0xFE};
    uint8_t out[8];
    int n = 0;
    adb_transact(adb, (uint8_t)((from << 4) | 0x0B), data, 2, out, &n);
}

static bool poll(adb_t *adb, uint16_t mask, uint8_t *cmd) {
    uint8_t out[8];
    int n = 0;
    return adb_autopoll_next(adb, mask, &s_mru, cmd, out, &n);
}

// Address 0 is a legal ADB address and the IIfx's walk could never reach it.
TEST(test_address_zero_is_polled) {
    adb_t *adb = setup();

    move_device(adb, 2, 0); // keyboard from its power-on address to 0
    ASSERT_EQ_INT(0, adb_keyboard_address(adb));
    ASSERT_EQ_INT((1 << 0) | (1 << 3), adb_device_mask(adb));

    adb_keyboard_event(adb, key_down, 0x00);

    uint8_t cmd = 0;
    ASSERT_TRUE(poll(adb, 0, &cmd));
    ASSERT_EQ_INT(TALK_R0(0), cmd);

    teardown(adb);
}

// keyboard.type holds its next transition while the keyboard has one the
// host has not read: adb_keyboard_report_waiting.  Two queued transitions
// share a Talk R0 (the register holds two); after that report, nothing waits.
TEST(test_a_report_carries_two_transitions_and_then_nothing_waits) {
    adb_t *adb = setup();
    ASSERT_TRUE(!adb_keyboard_report_waiting(adb));
    uint8_t out[8];
    int n = 0;
    adb_keyboard_event(adb, key_down, 0x38); // Shift down, read on its own
    ASSERT_TRUE(adb_keyboard_report_waiting(adb));
    ASSERT_TRUE(adb_transact(adb, TALK_R0(2), NULL, 0, out, &n));
    ASSERT_EQ_INT(0x38, out[0]);
    adb_keyboard_event(adb, key_up, 0x38); // Shift up
    ASSERT_TRUE(adb_keyboard_report_waiting(adb));
    adb_keyboard_event(adb, key_down, 0x0E); // e down
    ASSERT_TRUE(adb_transact(adb, TALK_R0(2), NULL, 0, out, &n));
    ASSERT_EQ_INT(2, n);
    ASSERT_EQ_INT(0xB8, out[0]); // bit 7 set: up
    ASSERT_EQ_INT(0x0E, out[1]);
    ASSERT_TRUE(!adb_keyboard_report_waiting(adb));
    // One transition: the second byte is the $FF pad
    adb_keyboard_event(adb, key_down, 0x00);
    ASSERT_TRUE(adb_keyboard_report_waiting(adb));
    ASSERT_TRUE(adb_transact(adb, TALK_R0(2), NULL, 0, out, &n));
    ASSERT_EQ_INT(0x00, out[0]);
    ASSERT_EQ_INT(0xFF, out[1]);
    ASSERT_TRUE(!adb_keyboard_report_waiting(adb));
    teardown(adb);
}

// ERS clause 1: "poll the most recently used device ... until it receives
// data".  A mouse in continuous motion is re-polled, not round-robined
// past.
TEST(test_the_most_recently_used_device_is_polled_again) {
    adb_t *adb = setup();
    uint8_t cmd = 0;

    adb_mouse_event(adb, false, 4, 0);
    ASSERT_TRUE(poll(adb, 0, &cmd));
    ASSERT_EQ_INT(TALK_R0(3), cmd);

    adb_mouse_event(adb, false, 4, 0);
    ASSERT_TRUE(poll(adb, 0, &cmd));
    ASSERT_EQ_INT(TALK_R0(3), cmd);

    teardown(adb);
}

// ERS clause 2: "or until another device asserts Service Request".  There
// is no SRQ line in this model, so a device with data stands in for one
// pulling SRQ low -- and honouring the clause is what keeps a mouse in
// continuous motion from starving the keyboard, which is exactly what
// "re-poll the MRU device" alone would do.
TEST(test_another_device_with_data_interrupts_the_re_poll) {
    adb_t *adb = setup();
    uint8_t cmd = 0;

    adb_mouse_event(adb, false, 4, 0);
    ASSERT_TRUE(poll(adb, 0, &cmd));
    ASSERT_EQ_INT(TALK_R0(3), cmd);

    // Still dragging, and now typing.
    adb_mouse_event(adb, false, 4, 0);
    adb_keyboard_event(adb, key_down, 0x00);

    ASSERT_TRUE(poll(adb, 0, &cmd));
    ASSERT_EQ_INT(TALK_R0(2), cmd); // the keyboard, not the mouse again

    teardown(adb);
}

// The enable mask excludes an address, so the first scan skips it...
TEST(test_the_enable_mask_is_honoured) {
    adb_t *adb = setup();
    uint8_t cmd = 0;

    // Both have data.  The scan reaches the keyboard at 2 before the mouse
    // at 3, so with the mask ignored the keyboard would win -- which is
    // what makes the MOUSE the discriminating choice here.
    adb_mouse_event(adb, false, 4, 0);
    adb_keyboard_event(adb, key_down, 0x00);

    ASSERT_TRUE(poll(adb, 1 << 3, &cmd));
    ASSERT_EQ_INT(TALK_R0(3), cmd);

    teardown(adb);
}

// ...and ERS clause 3: "If after polling all of the enabled devices, SRQ is
// active, and no data was received from any of the devices, SRQ polling
// will continue, polling ALL device addresses, ignoring the enable mask."
TEST(test_the_fallback_ignores_the_mask) {
    adb_t *adb = setup();
    uint8_t cmd = 0;

    // Only the mouse is moving, and only the keyboard is enabled.  No
    // enabled device answers, but the bus is not quiet -- so the mask is
    // dropped and the mouse is polled.
    adb_mouse_event(adb, false, 4, 0);

    ASSERT_TRUE(poll(adb, 1 << 2, &cmd));
    ASSERT_EQ_INT(TALK_R0(3), cmd);

    teardown(adb);
}

// A quiet bus answers nothing, and says so, on both passes.
TEST(test_a_quiet_bus_returns_false) {
    adb_t *adb = setup();
    uint8_t cmd = 0;

    ASSERT_TRUE(!poll(adb, 0, &cmd));
    ASSERT_TRUE(!poll(adb, 1 << 2, &cmd));

    teardown(adb);
}

// === Register 3 ============================================================
//
// Guide 2e Table 8-15: bit 15 reserved 0, bit 14
// "exceptional event, device specific; always 1 if not used", bit 13
// "Service Request enable; 1 = enabled", bit 12 reserved 0, bits 11-8 the
// address, bits 7-0 the handler ID.  The model answered $0X -- bits 14 and
// 13 both clear, which reads as "an exceptional event is in progress and I
// cannot service-request".  The $6X it answers now is DERIVED from that
// table, not quoted: the Guide has no register-3 content table.

// Talk R3 through the same path a transport uses.  Talk is $C | register,
// so Talk R3 is $F -- and Guide 2e :7603 is why every device answers it:
// "A device times out if it has no data to send; however, a device must
// respond to a Talk Register 3 command."
static void talk_r3(adb_t *adb, uint8_t addr, uint8_t *out) {
    int n = 0;
    ASSERT_TRUE(adb_transact(adb, (uint8_t)((addr << 4) | 0x0F), NULL, 0, out, &n));
    ASSERT_EQ_INT(2, n);
}

TEST(test_register_three_reports_its_upper_bits) {
    adb_t *adb = setup();
    uint8_t r3[8];

    talk_r3(adb, 2, r3);
    ASSERT_EQ_INT(0x62, r3[0]); // no exceptional event, SRQ enabled, address 2

    talk_r3(adb, 3, r3);
    ASSERT_EQ_INT(0x63, r3[0]);

    // A $FE move takes the address with it and leaves the upper bits alone
    // -- including bit 13, even though the value written here has it clear.
    // Nothing ties bit 13 to the $FE form, and reading it from there would
    // turn a device's Service Request off during an ordinary enumeration.
    move_device(adb, 2, 9);
    talk_r3(adb, 9, r3);
    ASSERT_EQ_INT(0x69, r3[0]);

    teardown(adb);
}

// :7810-7812: "To disable a device's ability to send a Service Request
// signal, set bit 13 in register 3 to 0 by using a Listen Register 3 command
// with a Device Handler ID of $00... To enable the Service Request ability,
// set this bit to 1."
TEST(test_listen_r3_carries_the_srq_bit) {
    adb_t *adb = setup();
    uint8_t r3[8];
    uint8_t out[8];
    int n = 0;

    // Listen R3, handler $00, bit 13 clear: same address, SRQ off.  This is
    // the form the Guide names, and the only one that touches the bit.
    uint8_t off[2] = {0x02, 0x00}; // bits 13/14 clear, address 2
    adb_transact(adb, (uint8_t)((2 << 4) | 0x0B), off, 2, out, &n);
    talk_r3(adb, 2, r3);
    ASSERT_EQ_INT(0x42, r3[0]); // bit 13 gone, bit 14 still set

    // ...and back on.
    uint8_t on[2] = {0x22, 0x00};
    adb_transact(adb, (uint8_t)((2 << 4) | 0x0B), on, 2, out, &n);
    talk_r3(adb, 2, r3);
    ASSERT_EQ_INT(0x62, r3[0]);

    // ...and the $FE move does not touch it, in either direction.
    uint8_t off2[2] = {0x02, 0x00};
    adb_transact(adb, (uint8_t)((2 << 4) | 0x0B), off2, 2, out, &n);
    move_device(adb, 2, 2); // $FE, bit 13 clear in the written value
    talk_r3(adb, 2, r3);
    ASSERT_EQ_INT(0x42, r3[0]); // still off, not re-enabled by the move

    teardown(adb);
}

// The bit is real state, so it changes behaviour: a device told not to
// service-request cannot interrupt the auto-poll to announce itself.  It is
// still polled and still answers -- it just waits its turn.
TEST(test_a_device_with_srq_off_does_not_interrupt_the_poll) {
    adb_t *adb = setup();
    uint8_t cmd = 0;
    uint8_t out[8];
    int n = 0;

    // Keyboard: SRQ off, address unchanged.
    uint8_t off[2] = {0x02, 0x00};
    adb_transact(adb, (uint8_t)((2 << 4) | 0x0B), off, 2, out, &n);

    adb_mouse_event(adb, false, 4, 0);
    ASSERT_TRUE(poll(adb, 0, &cmd));
    ASSERT_EQ_INT(TALK_R0(3), cmd); // mouse is the MRU device now

    // Still dragging, and now typing.  With SRQ enabled the keyboard would
    // take this poll (see test_another_device_with_data_interrupts_the_
    // re_poll); with it off, the mouse keeps the bus.
    adb_mouse_event(adb, false, 4, 0);
    adb_keyboard_event(adb, key_down, 0x00);
    ASSERT_TRUE(poll(adb, 0, &cmd));
    ASSERT_EQ_INT(TALK_R0(3), cmd);

    // The keystroke is not lost: once the mouse goes quiet the scan reaches
    // the keyboard on its own.
    ASSERT_TRUE(poll(adb, 0, &cmd));
    ASSERT_EQ_INT(TALK_R0(2), cmd);

    teardown(adb);
}

// A device adopts only the handler IDs it implements: $01, $02 and the
// extended mouse's $04.  Anything else leaves it where it was.
TEST(test_the_mouse_refuses_a_handler_it_does_not_implement) {
    adb_t *adb = setup();
    uint8_t r3[8];
    uint8_t out[8];
    int n = 0;

    uint8_t unknown[2] = {0x63, 0x05};
    adb_transact(adb, (uint8_t)((3 << 4) | 0x0B), unknown, 2, out, &n);
    talk_r3(adb, 3, r3);
    ASSERT_EQ_INT(0x01, r3[1]); // still the classic mouse

    // The 200 cpi variant of the same report format is implemented.
    uint8_t cpi200[2] = {0x63, 0x02};
    adb_transact(adb, (uint8_t)((3 << 4) | 0x0B), cpi200, 2, out, &n);
    talk_r3(adb, 3, r3);
    ASSERT_EQ_INT(0x02, r3[1]);

    teardown(adb);
}

// === Mouse Register 0 ======================================================
//
// A real ADB mouse answers Talk R0 only when it has something new: motion, or
// a change of button state.  Otherwise it does not drive the bus and the
// host's poll times out.  The button's level rides in every report it does
// send, but a button held still is not new data.

// Talk R0 to `addr` through the IOP transport; true if the device answered.
static bool talk_r0(adb_t *adb, uint8_t addr, uint8_t *out) {
    int n = 0;
    bool replied = adb_transact(adb, TALK_R0(addr), NULL, 0, out, &n);
    ASSERT_EQ_INT(replied ? 2 : 0, n);
    return replied;
}

// The press is reported once; holding the button still is silence, on both
// the direct Talk and the auto-poll engine.
TEST(test_a_held_button_is_reported_once) {
    adb_t *adb = setup();
    uint8_t r0[8];
    uint8_t cmd = 0;

    adb_mouse_event(adb, true, 0, 0); // press, no motion
    ASSERT_TRUE(talk_r0(adb, 3, r0));
    ASSERT_EQ_INT(0x00, r0[0]); // bit 7 clear: button down, dy 0
    ASSERT_EQ_INT(0x80, r0[1]); // dx 0

    // Still held, not moving: the mouse has nothing to say.
    ASSERT_TRUE(!talk_r0(adb, 3, r0));
    ASSERT_TRUE(!poll(adb, 0, &cmd));

    // Motion while held is reported, with the button still down.
    adb_mouse_event(adb, true, 2, 0);
    ASSERT_TRUE(talk_r0(adb, 3, r0));
    ASSERT_EQ_INT(0x00, r0[0]);
    ASSERT_EQ_INT(0x82, r0[1]);
    ASSERT_TRUE(!talk_r0(adb, 3, r0));

    // The release is one report, then silence again.
    adb_mouse_event(adb, false, 0, 0);
    ASSERT_TRUE(poll(adb, 0, &cmd));
    ASSERT_EQ_INT(TALK_R0(3), cmd);
    ASSERT_TRUE(!talk_r0(adb, 3, r0));
    ASSERT_TRUE(!poll(adb, 0, &cmd));

    teardown(adb);
}

// A click quicker than the poll: press and release before any Talk.  The
// release waits behind the unreported press, so the host reads a press
// report and then a release report -- not one "up" report that loses the
// click.
TEST(test_a_click_between_polls_is_two_reports) {
    adb_t *adb = setup();
    uint8_t r0[8];

    adb_mouse_event(adb, true, 0, 0);
    adb_mouse_event(adb, false, 0, 0);
    ASSERT_TRUE(adb_mouse_input_pending(adb));
    ASSERT_TRUE(talk_r0(adb, 3, r0));
    ASSERT_EQ_INT(0x00, r0[0]); // button down
    ASSERT_TRUE(adb_mouse_input_pending(adb));
    ASSERT_TRUE(talk_r0(adb, 3, r0));
    ASSERT_EQ_INT(0x80, r0[0]); // button up
    ASSERT_TRUE(!adb_mouse_input_pending(adb));
    ASSERT_TRUE(!talk_r0(adb, 3, r0));

    teardown(adb);
}

// Motion that follows a queued release is told after it, and a double click
// between polls is four button reports in order.
TEST(test_queued_events_keep_their_order_and_motion) {
    adb_t *adb = setup();
    uint8_t r0[8];

    adb_mouse_event(adb, true, 0, 0);
    adb_mouse_event(adb, false, 0, 0);
    adb_mouse_event(adb, false, 2, 0);
    adb_mouse_event(adb, true, 0, 0);
    adb_mouse_event(adb, false, 0, 0);
    ASSERT_TRUE(talk_r0(adb, 3, r0));
    ASSERT_EQ_INT(0x00, r0[0]);
    ASSERT_EQ_INT(0x80, r0[1]);
    ASSERT_TRUE(talk_r0(adb, 3, r0));
    ASSERT_EQ_INT(0x80, r0[0]);
    ASSERT_EQ_INT(0x80, r0[1]); // the button went up before the pointer moved
    ASSERT_TRUE(talk_r0(adb, 3, r0));
    ASSERT_EQ_INT(0x00, r0[0]);
    ASSERT_EQ_INT(0x82, r0[1]); // dx +2, then the second press: both fit one report
    ASSERT_TRUE(talk_r0(adb, 3, r0));
    ASSERT_EQ_INT(0x80, r0[0]);
    ASSERT_TRUE(!talk_r0(adb, 3, r0));

    teardown(adb);
}

// The pointer moved further than one report carries, then clicked, all before
// a Talk: the press waits until the pointer has arrived, and the release says
// nothing of the motion that follows it.
TEST(test_a_click_lands_where_the_pointer_went) {
    adb_t *adb = setup();
    uint8_t r0[8];

    adb_mouse_event(adb, false, 100, 0);
    adb_mouse_event(adb, false, 50, -5);
    adb_mouse_event(adb, true, 0, 0);
    adb_mouse_event(adb, false, 0, 0);
    adb_mouse_event(adb, false, 40, 0); // and away again
    int x = 0, press_x = -1, release_x = -1;
    bool down = false;
    while (talk_r0(adb, 3, r0)) {
        x += (r0[1] & 0x40) ? (r0[1] & 0x7F) - 0x80 : (r0[1] & 0x7F);
        bool now = !(r0[0] & 0x80);
        if (now && !down)
            press_x = x;
        if (!now && down)
            release_x = x;
        down = now;
    }
    ASSERT_EQ_INT(150, press_x);
    ASSERT_EQ_INT(150, release_x);
    ASSERT_EQ_INT(190, x);

    teardown(adb);
}

// Run auto-polls until the bus is quiet, writing each key code and button
// change to `out` in the order the host reads them ('v' button down, '^' up).
static void poll_all(adb_t *adb, char *out, size_t cap) {
    uint8_t cmd, r[8];
    int n = 0;
    bool down = false;
    size_t len = 0;
    out[0] = 0;
    while (adb_autopoll_next(adb, 0, &s_mru, &cmd, r, &n)) {
        if (cmd == TALK_R0(2)) {
            for (int i = 0; i < 2; i++)
                if (r[i] != 0xFF)
                    len += (size_t)snprintf(out + len, cap - len, "%02X ", r[i]);
        } else if (down != !(r[0] & 0x80)) {
            down = !down;
            len += (size_t)snprintf(out + len, cap - len, down ? "v " : "^ ");
        }
    }
}

// Command down, click, Command up, all before a poll: the guest must read
// them in that order whichever device it polled last.
TEST(test_keys_and_clicks_keep_the_users_order) {
    char got[128];
    for (int last = 2; last <= 3; last++) {
        adb_t *adb = setup();
        s_mru = (uint8_t)last;
        adb_keyboard_event(adb, key_down, 0x37);
        adb_mouse_event(adb, true, 0, 0);
        adb_mouse_event(adb, false, 0, 0);
        adb_keyboard_event(adb, key_up, 0x37);
        poll_all(adb, got, sizeof got);
        ASSERT_TRUE(strcmp(got, "37 v ^ B7 ") == 0);

        // The click first, then two chords, then a click a long way off
        s_mru = (uint8_t)last;
        adb_mouse_event(adb, true, 0, 0);
        adb_mouse_event(adb, false, 0, 0);
        adb_keyboard_event(adb, key_down, 0x37);
        adb_keyboard_event(adb, key_down, 0x02);
        adb_keyboard_event(adb, key_up, 0x02);
        adb_keyboard_event(adb, key_up, 0x37);
        adb_mouse_event(adb, false, 300, 0);
        adb_mouse_event(adb, true, 0, 0);
        adb_mouse_event(adb, false, 0, 0);
        poll_all(adb, got, sizeof got);
        ASSERT_TRUE(strcmp(got, "v ^ 37 02 82 B7 v ^ ") == 0);
        teardown(adb);
    }
}

// A Flush drops the queued input but the switch ends where the last queued
// event left it: the next report (on motion) says "up".
TEST(test_a_flush_keeps_the_last_queued_level) {
    adb_t *adb = setup();
    uint8_t r0[8];
    uint8_t out[8];
    int n = 0;

    adb_mouse_event(adb, true, 0, 0);
    adb_mouse_event(adb, false, 0, 0);
    adb_transact(adb, (uint8_t)((3 << 4) | 0x01), NULL, 0, out, &n); // Flush, mouse
    ASSERT_TRUE(!adb_mouse_input_pending(adb));
    ASSERT_TRUE(!talk_r0(adb, 3, r0));
    adb_mouse_event(adb, false, 1, 0);
    ASSERT_TRUE(talk_r0(adb, 3, r0));
    ASSERT_EQ_INT(0x80, r0[0]);
    ASSERT_EQ_INT(0x81, r0[1]);

    teardown(adb);
}

// A button held through a bus reset or a Flush is reported again: how a ROM
// learns at startup that it is down.
TEST(test_a_held_button_is_reported_after_a_reset) {
    adb_t *adb = setup();
    uint8_t r0[8];
    uint8_t out[8];
    int n = 0;
    adb_mouse_event(adb, true, 0, 0);
    ASSERT_TRUE(talk_r0(adb, 3, r0));
    static const uint8_t cmds[] = {0x00, (3 << 4) | 0x01}; // SendReset; Flush, mouse
    for (int i = 0; i < 2; i++) {
        adb_transact(adb, cmds[i], NULL, 0, out, &n);
        ASSERT_TRUE(talk_r0(adb, 3, r0));
        ASSERT_EQ_INT(0x00, r0[0]);
        ASSERT_EQ_INT(0x80, r0[1]);
        ASSERT_TRUE(!talk_r0(adb, 3, r0));
    }
    teardown(adb);
}

// Run one Talk on the VIA shift-register path and abort it the way the ROM's
// SRQ scan does: CMD, then straight back to IDLE without fetching a byte.
static void aborted_via_talk(adb_t *adb, uint8_t cmd) {
    (void)adb; // the transceiver on it is s_x
    s_sr_value = cmd;
    adb_xcvr_port_b_output(s_x, ST_CMD);
    adb_xcvr_port_b_output(s_x, ST_IDLE);
}

// An aborted Talk R3 consumed nothing, so nothing is restored -- in
// particular it does not leave the mouse with a report to make up.
TEST(test_an_aborted_register_talk_does_not_make_the_mouse_answer) {
    adb_t *adb = setup();
    uint8_t r0[8];

    aborted_via_talk(adb, (uint8_t)((3 << 4) | 0x0F)); // Talk R3, mouse
    ASSERT_TRUE(!talk_r0(adb, 3, r0));
    aborted_via_talk(adb, (uint8_t)((2 << 4) | 0x0F)); // Talk R3, keyboard
    ASSERT_TRUE(!talk_r0(adb, 3, r0));

    teardown(adb);
}

// An aborted Talk of a queued click's press puts the press back in front
// of the release: the host still reads press, then release.
TEST(test_an_aborted_talk_keeps_a_queued_click_in_order) {
    adb_t *adb = setup();
    uint8_t r0[8];

    adb_mouse_event(adb, true, 0, 0);
    adb_mouse_event(adb, false, 0, 0);
    aborted_via_talk(adb, TALK_R0(3));
    ASSERT_TRUE(talk_r0(adb, 3, r0));
    ASSERT_EQ_INT(0x00, r0[0]);
    ASSERT_TRUE(talk_r0(adb, 3, r0));
    ASSERT_EQ_INT(0x80, r0[0]);
    ASSERT_TRUE(!talk_r0(adb, 3, r0));

    teardown(adb);
}

// An aborted Talk R0 to the mouse is the one whose data IS put back: the
// press it carried is presented again, once.
TEST(test_an_aborted_mouse_talk_re_presents_its_report) {
    adb_t *adb = setup();
    uint8_t r0[8];

    adb_mouse_event(adb, true, 0, -3);
    aborted_via_talk(adb, TALK_R0(3));
    ASSERT_TRUE(talk_r0(adb, 3, r0));
    ASSERT_EQ_INT(0x7D, r0[0]); // button down, dy -3
    ASSERT_TRUE(!talk_r0(adb, 3, r0));

    teardown(adb);
}

// === Extended mouse (handler $04) ==========================================
//
// The Cursor Device Manager asks for handler $04, reads Register 1, and then
// decodes 4-byte reports with 13-bit deltas, so one report carries a frame's
// motion.  MkLinux DR3 also asks for $04 but never reads Register 1 and
// takes only bits 6-0 of each delta: until Register 1 is read, deltas stay
// within the classic +-63.

static void select_extended(adb_t *adb) {
    uint8_t data[2] = {0x63, 0x04};
    uint8_t out[8];
    int n = 0;
    adb_transact(adb, (uint8_t)((3 << 4) | 0x0B), data, 2, out, &n);
}

// Talk R0 to the mouse; returns the reply length.
static int talk_mouse(adb_t *adb, uint8_t *out) {
    int n = 0;
    adb_transact(adb, TALK_R0(3), NULL, 0, out, &n);
    return n;
}

// The X and Y deltas of an extended report, sign-extended from 13 bits.
static void decode_extended(const uint8_t *r, int *dx, int *dy) {
    int x = (r[1] & 0x7F) | ((r[2] & 0x07) << 7) | ((r[3] & 0x07) << 10);
    int y = (r[0] & 0x7F) | (((r[2] >> 4) & 0x07) << 7) | (((r[3] >> 4) & 0x07) << 10);
    *dx = (x & 0x1000) ? x - 0x2000 : x;
    *dy = (y & 0x1000) ? y - 0x2000 : y;
}

TEST(test_the_extended_mouse_sends_four_bytes) {
    adb_t *adb = setup();
    uint8_t r3[8];
    uint8_t out[8];

    select_extended(adb);
    talk_r3(adb, 3, r3);
    ASSERT_EQ_INT(0x04, r3[1]);

    adb_mouse_move(adb, 20, -10);
    ASSERT_EQ_INT(4, talk_mouse(adb, out));
    ASSERT_EQ_INT(0x80, out[0] & 0x80); // button 0 up
    ASSERT_EQ_INT(0x80, out[1] & 0x80); // button 1 up
    ASSERT_EQ_INT(0x88, out[2] & 0x88); // buttons 2 and 3 up
    ASSERT_EQ_INT(0x88, out[3] & 0x88); // buttons 4 and 5 up
    int dx, dy;
    decode_extended(out, &dx, &dy);
    ASSERT_EQ_INT(20, dx);
    ASSERT_EQ_INT(-10, dy);

    teardown(adb);
}

TEST(test_wide_deltas_wait_for_register_one) {
    adb_t *adb = setup();
    uint8_t out[8];
    int n = 0, dx, dy;

    select_extended(adb);

    // Not identified yet: a +-63 report, the rest kept for the next poll.
    adb_mouse_move(adb, 300, -200);
    ASSERT_EQ_INT(4, talk_mouse(adb, out));
    decode_extended(out, &dx, &dy);
    ASSERT_EQ_INT(63, dx);
    ASSERT_EQ_INT(-64, dy);
    int pdx, pdy;
    adb_mouse_pending(adb, &pdx, &pdy);
    ASSERT_EQ_INT(300 - 63, pdx);
    ASSERT_EQ_INT(-200 + 64, pdy);

    // Register 1: the 8-byte device record, class mouse, one button.
    ASSERT_TRUE(adb_transact(adb, (uint8_t)((3 << 4) | 0x0D), NULL, 0, out, &n));
    ASSERT_EQ_INT(8, n);
    ASSERT_EQ_INT(72, (out[4] << 8) | out[5]); // counts per inch
    ASSERT_EQ_INT(1, out[6]); // classMouse
    ASSERT_EQ_INT(1, out[7]); // buttons

    // Identified: everything left goes in one report.
    ASSERT_EQ_INT(4, talk_mouse(adb, out));
    decode_extended(out, &dx, &dy);
    ASSERT_EQ_INT(300 - 63, dx);
    ASSERT_EQ_INT(-200 + 64, dy);
    adb_mouse_pending(adb, &pdx, &pdy);
    ASSERT_EQ_INT(0, pdx);
    ASSERT_EQ_INT(0, pdy);

    // A new handler is a new driver: identified again by Register 1.
    select_extended(adb);
    adb_mouse_move(adb, 100, 0);
    talk_mouse(adb, out);
    decode_extended(out, &dx, &dy);
    ASSERT_EQ_INT(63, dx);

    teardown(adb);
}

// The classic mouse has no Register 1.
TEST(test_register_one_needs_the_extended_handler) {
    adb_t *adb = setup();
    uint8_t out[8];
    int n = 0;
    ASSERT_TRUE(!adb_transact(adb, (uint8_t)((3 << 4) | 0x0D), NULL, 0, out, &n));
    teardown(adb);
}

// New data is announced to the transceiver (Cuda, Egret poll on data).
static int s_hook_calls;
static void count_hook(void *ctx, uint32_t word) {
    (void)ctx;
    (void)word;
    s_hook_calls++;
}

TEST(test_new_mouse_data_calls_the_data_hook) {
    adb_t *adb = setup();
    s_hook_calls = 0;
    pulse_connect(adb_data(adb), count_hook, NULL);
    adb_mouse_move(adb, 0, 0);
    ASSERT_EQ_INT(0, s_hook_calls); // nothing new
    adb_mouse_move(adb, 3, 0);
    ASSERT_EQ_INT(1, s_hook_calls);
    ASSERT_TRUE(adb_has_data(adb));
    pulse_connect(adb_data(adb), NULL, NULL);
    adb_mouse_move(adb, 3, 0);
    ASSERT_EQ_INT(1, s_hook_calls);
    teardown(adb);
}

int main(void) {
    RUN(test_rtc_bit_banging_is_not_an_adb_transition);
    RUN(test_an_st_change_still_lands_under_rtc_traffic);
    RUN(test_the_shadow_starts_idle);
    RUN(test_address_zero_is_polled);
    RUN(test_a_report_carries_two_transitions_and_then_nothing_waits);
    RUN(test_the_most_recently_used_device_is_polled_again);
    RUN(test_another_device_with_data_interrupts_the_re_poll);
    RUN(test_the_enable_mask_is_honoured);
    RUN(test_the_fallback_ignores_the_mask);
    RUN(test_a_quiet_bus_returns_false);
    RUN(test_register_three_reports_its_upper_bits);
    RUN(test_listen_r3_carries_the_srq_bit);
    RUN(test_a_device_with_srq_off_does_not_interrupt_the_poll);
    RUN(test_the_mouse_refuses_a_handler_it_does_not_implement);
    RUN(test_a_held_button_is_reported_once);
    RUN(test_a_click_between_polls_is_two_reports);
    RUN(test_queued_events_keep_their_order_and_motion);
    RUN(test_a_click_lands_where_the_pointer_went);
    RUN(test_keys_and_clicks_keep_the_users_order);
    RUN(test_a_flush_keeps_the_last_queued_level);
    RUN(test_a_held_button_is_reported_after_a_reset);
    RUN(test_an_aborted_register_talk_does_not_make_the_mouse_answer);
    RUN(test_an_aborted_mouse_talk_re_presents_its_report);
    RUN(test_an_aborted_talk_keeps_a_queued_click_in_order);
    RUN(test_the_extended_mouse_sends_four_bytes);
    RUN(test_wide_deltas_wait_for_register_one);
    RUN(test_register_one_needs_the_extended_handler);
    RUN(test_new_mouse_data_calls_the_data_hook);
    printf("[PASS] All ADB tests passed\n");
    return 0;
}
