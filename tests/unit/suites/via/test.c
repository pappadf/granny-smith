// SPDX-License-Identifier: MIT
// Copyright (c) pappadf
//
// VIA unit test.  Links the real via.c against recording stubs and pins its
// register model against the Rockwell R6522 datasheet.
//
//   Figure 11 (PCR), CA2 field = PCR bits 3,2,1 / CB2 field = bits 7,6,5:
//     000 input, negative active edge        010 input, positive active edge
//     001 INDEPENDENT interrupt input, neg   011 INDEPENDENT interrupt input, pos
//     1xx output modes
//
//   Figure 29 (IFR) note: "if the CA2/CB2 control in the PCR is selected as
//   'independent' interrupt input, then reading or writing the output register
//   ORA/ORB will NOT clear the flag bit.  Instead, the bit must be cleared by
//   writing into the IFR."
//
//   Figure 30 (IER): bit 7 of a written value is the set/clear selector, not
//   storage, and the register always reads back with bit 7 as 1.
//
//   "Timer 1 One-Shot Mode": after timeout "the counter will continue to
//   decrement at system clock rate.  This allows the system processor to read
//   the contents of the counter to determine the time since interrupt."
//
// Defects pinned here, each verified to fail when reintroduced alone: a dead
// positive-edge selector, independent modes losing their flag on a port
// access, wide accesses aborting the emulator, a T1 one-shot that froze its
// counter, and IER bit 7 reaching storage.  Also the power-on idle-high
// control lines, fixed in via_init before this suite existed and pinned so
// they cannot be silently undone.

#include "gs_assert.h"
#include "object.h"
#include "test_assert.h"
#include "value.h"
#include "via.h"

#include "stub_event_type.h"
#include <stdint.h>
#include <stdio.h>
#include <string.h>

// VIA register selects, as via.c decodes them from address lines 9-12.
#define REG_ORB    0
#define REG_ORA    1
#define REG_DDRB   2
#define REG_DDRA   3
#define REG_IFR    13
#define REG_PCR    12
#define REG_ORA_NH 15
#define REG_T1C_L  4
#define REG_T1C_H  5
#define REG_T1L_H  7
#define REG_T2C_L  8
#define REG_T2C_H  9
#define REG_ACR    11
#define REG_IER    14

// IFR bits (via.c's private numbering, mirrored here so the test reads as the
// datasheet does).
#define IFR_CA2 0x01
#define IFR_CA1 0x02
#define IFR_CB2 0x08
#define IFR_CB1 0x10
#define IFR_T1  0x40

// PCR CA2/CB2 field values (Figure 11).
#define CA2_INPUT_NEG 0u
#define CA2_INDEP_NEG 1u
#define CA2_INPUT_POS 2u
#define CA2_INDEP_POS 3u

// ============================================================================
// Stubs — via.c reaches the scheduler, the memory map and the object tree.
// ============================================================================

// A settable cycle counter and the most recently armed event, so a test can
// run a timer out and then keep the clock moving past the timeout.
static uint64_t s_cycles;
static event_callback_t s_armed_cb;
static void *s_armed_src;
static uint64_t s_armed_cycles; // the delay of the most recent arm
static uint64_t s_armed_at; // the cycle the most recent arm is due at
static uint64_t s_deadline; // the cycle the event being fired was due at

sched_event_t scheduler_new_event_type(scheduler_t *sch, void *source, const char *event_name,
                                       event_callback_t callback) {
    (void)sch;
    (void)source;
    (void)event_name;
    (void)callback;
    return stub_event_type(source, event_name, callback);
}
event_t *scheduler_new_cpu_event_ex(scheduler_t *sch, sched_event_t ev_, uint64_t data, uint64_t cycles, uint64_t ns,
                                    bool periodic) {
    event_callback_t callback = stub_ev_callback(ev_);
    (void)callback;
    void *source = stub_ev_source(ev_);
    (void)source;
    (void)periodic;
    (void)sch;
    (void)data;
    (void)ns;
    (void)cycles;
    s_armed_cb = callback;
    s_armed_src = source;
    s_armed_cycles = cycles;
    s_armed_at = s_cycles + cycles;
    return NULL;
}
// A re-arm from the deadline: the delay is reported from that deadline.
event_t *scheduler_new_cpu_event_at(scheduler_t *sch, sched_event_t ev_, uint64_t data, uint64_t when) {
    (void)sch;
    (void)data;
    s_armed_cb = stub_ev_callback(ev_);
    s_armed_src = stub_ev_source(ev_);
    s_armed_cycles = when - s_deadline;
    s_armed_at = when;
    return NULL;
}
uint64_t scheduler_event_deadline(scheduler_t *sch) {
    (void)sch;
    return s_deadline;
}
// The armed event, when it is of type `ev`, is due at s_armed_at.
bool scheduler_event_due(const scheduler_t *sch, sched_event_t ev, uint64_t *when) {
    (void)sch;
    if (!s_armed_cb || stub_ev_callback(ev) != s_armed_cb)
        return false;
    *when = s_armed_at;
    return true;
}
void remove_event(scheduler_t *sch, sched_event_t ev_) {
    event_callback_t callback = stub_ev_callback(ev_);
    (void)callback;
    void *source = stub_ev_source(ev_);
    (void)source;
    (void)sch;
    (void)callback;
    (void)source;
    s_armed_cb = NULL;
}
void scheduler_forget_source(scheduler_t *sch, void *source) {
    (void)sch;
    (void)source;
}
uint64_t scheduler_cpu_cycles(scheduler_t *sch) {
    (void)sch;
    return s_cycles;
}
struct object *object_new(const class_desc_t *cls, void *instance_data, const char *name) {
    (void)cls;
    (void)instance_data;
    (void)name;
    return NULL;
}
void object_delete(struct object *o) {
    (void)o;
}
void object_destroy(struct object **slot) {
    if (slot)
        *slot = NULL;
}
void object_attach(struct object *parent, struct object *child) {
    (void)parent;
    (void)child;
}
// A device's constructor claims its node (object_claim): no engine here, so
// it makes one as object_new does.
struct object *object_claim(struct object *node, const class_desc_t *cls, void *instance_data, const char *name,
                            struct object *parent) {
    (void)node; // no engine here: always a new node
    struct object *o = object_new(cls, instance_data, name);
    if (o && parent)
        object_attach(parent, o);
    return o;
}
// The engine's construct names a device by its node (via.c's build ops)
const char *object_name(const struct object *o) {
    (void)o;
    return "via";
}
void object_detach(struct object *child) {
    (void)child;
}
void *object_data(struct object *o) {
    (void)o;
    return NULL;
}
void object_set_order(struct object *o, int order) {
    (void)o;
    (void)order;
}
struct object *machine_object(void) {
    return NULL;
}
value_t val_uint(uint8_t width, uint64_t u) {
    (void)width;
    (void)u;
    value_t v;
    memset(&v, 0, sizeof(v));
    return v;
}

value_t val_hex(uint8_t width, uint64_t u) {
    return val_uint(width, u);
}

// ============================================================================
// Harness
// ============================================================================

// Records the IRQ line so a test can tell a flag set from a flag delivered.
static bool s_irq_level;
static void irq_sink(void *ctx, bool active) {
    (void)ctx;
    s_irq_level = active;
}
// Counts port-B publications and keeps the last one, for the PB7 tests.
static int s_pb_calls;
static uint8_t s_pb_last;
static int s_pa_calls;
static uint8_t s_pa_last;
static void output_sink(void *ctx, uint8_t port, uint8_t value) {
    (void)ctx;
    if (port == 1) {
        s_pb_calls++;
        s_pb_last = value;
    } else {
        s_pa_calls++;
        s_pa_last = value;
    }
}
// The written pulse: every write of ORA or DDRA.
static int s_written;
static uint8_t s_written_out, s_written_ddr;
static void written_sink(void *ctx, uint8_t out, uint8_t ddr) {
    (void)ctx;
    s_written++;
    s_written_out = out;
    s_written_ddr = ddr;
}
static void shift_sink(void *ctx, uint32_t value) {
    (void)ctx;
    (void)value;
}
static void pa_sink(void *ctx, uint8_t level, uint8_t changed) {
    (void)changed;
    output_sink(ctx, 0, level);
}
static void pb_sink(void *ctx, uint8_t level, uint8_t changed) {
    (void)changed;
    output_sink(ctx, 1, level);
}

// A VIA with its ports, shift register and interrupt connected to the sinks
static via_t *new_via(const char *name) {
    via_t *via = via_init(NULL, NULL, 1, name);
    if (!via)
        return NULL;
    port8_connect(via_port(via, 0), pa_sink, NULL, 0);
    port8_connect(via_port(via, 1), pb_sink, NULL, 0);
    pulse_connect(via_sr_out(via), shift_sink, NULL);
    line_connect(via_irq(via), irq_sink, NULL, NULL);
    return via;
}

// The chip is driven by register number (RS3..RS0); the bus decode is the
// board's, and board_io's suite tests it.
static uint8_t rd(via_t *via, int rs) {
    return via_reg_read(via, (unsigned)rs, false);
}
static void wr(via_t *via, int rs, uint8_t value) {
    via_reg_write(via, (unsigned)rs, value);
}

// Drive all eight input pins of a port to `bits`.
static void set_port_input(via_t *via, int port, uint8_t bits) {
    for (int pin = 0; pin < 8; pin++)
        via_input(via, port, pin, (bits >> pin) & 1);
}

// One CA1/CB1 active edge.  PCR bits 0 and 4 default to 0 = negative edge, and
// the lines idle high, so high-then-low is the active transition.
static void pulse_c1(via_t *via, int port) {
    via_input_c(via, port, 0, true);
    via_input_c(via, port, 0, false);
}

// Fire the armed timer event the way the scheduler does: the event is consumed
// on delivery, so anything still armed afterwards was rearmed by the callback.
static void fire_armed(void) {
    event_callback_t cb = s_armed_cb;
    void *src = s_armed_src;
    ASSERT_TRUE(cb != NULL);
    s_armed_cb = NULL;
    s_deadline = s_armed_at; // the cycle the event was due at
    cb(src, 0);
}

// A fresh VIA with the CA2 field (PCR bits 3-1) set to `ca2_mode`.
static via_t *make_via(unsigned ca2_mode) {
    s_irq_level = false;
    // Non-zero: arm_timer stores scheduler_cpu_cycles() as start_timestamp and
    // read_timer reads a zero timestamp as "never armed", so a timer armed at
    // cycle 0 would read as stopped.  Latent in the emulator too.
    s_cycles = 1000;
    s_armed_cb = NULL;
    via_t *via = new_via("via1");
    ASSERT_TRUE(via != NULL);
    wr(via, REG_PCR, (uint8_t)(ca2_mode << 1));
    return via;
}

// Drive CA2 through one full low-high-low cycle from its idle-high rest state,
// clearing the IFR before each transition so the caller sees one edge at a time.
static bool edge_sets_ca2(via_t *via, bool going_high) {
    via_input_c(via, 0, 1, !going_high); // park at the opposite level
    wr(via, REG_IFR, 0x7F); // clear every flag
    via_input_c(via, 0, 1, going_high);
    return (rd(via, REG_IFR) & IFR_CA2) != 0;
}

// ============================================================================
// Which edge is active in each of the four CA2/CB2 input modes
// ============================================================================

// R6522 Figure 11: field bit 1 selects the positive edge, in both the plain
// and the independent input modes.
TEST(test_ca2_input_modes_latch_the_programmed_edge) {
    const struct {
        unsigned mode;
        bool pos;
        const char *name;
    } cases[] = {
        {CA2_INPUT_NEG, false, "000 input negative"      },
        {CA2_INDEP_NEG, false, "001 independent negative"},
        {CA2_INPUT_POS, true,  "010 input positive"      },
        {CA2_INDEP_POS, true,  "011 independent positive"},
    };

    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        via_t *via = make_via(cases[i].mode);

        // The programmed edge sets the flag; the opposite edge does not.
        ASSERT_EQ_INT(edge_sets_ca2(via, cases[i].pos), true);
        ASSERT_EQ_INT(edge_sets_ca2(via, !cases[i].pos), false);

        via_delete(via);
    }
}

// The four output modes (field 1xx) drive CA2, so an input transition must not
// forge an interrupt on a pin the VIA owns.
TEST(test_ca2_output_modes_ignore_input_edges) {
    for (unsigned mode = 4; mode < 8; mode++) {
        via_t *via = make_via(mode);
        ASSERT_EQ_INT(edge_sets_ca2(via, false), false);
        ASSERT_EQ_INT(edge_sets_ca2(via, true), false);
        via_delete(via);
    }
}

// CB2's field is PCR bits 7-5 and behaves identically — the two halves of the
// chip drifted apart once (the dead positive-edge selector was in both), so pin
// them together.
TEST(test_cb2_mirrors_ca2_edge_selection) {
    via_t *via = new_via("via1");
    ASSERT_TRUE(via != NULL);

    wr(via, REG_PCR, (uint8_t)(CA2_INPUT_POS << 5)); // CB2 = 010, positive edge
    via_input_c(via, 1, 1, false);
    wr(via, REG_IFR, 0x7F);
    via_input_c(via, 1, 1, true);
    ASSERT_TRUE((rd(via, REG_IFR) & IFR_CB2) != 0);

    wr(via, REG_PCR, (uint8_t)(CA2_INPUT_NEG << 5)); // CB2 = 000, negative edge
    via_input_c(via, 1, 1, true);
    wr(via, REG_IFR, 0x7F);
    via_input_c(via, 1, 1, false);
    ASSERT_TRUE((rd(via, REG_IFR) & IFR_CB2) != 0);

    via_delete(via);
}

// ============================================================================
// Which modes survive a port access
// ============================================================================

// Figure 29 note: the plain input modes clear CA2 on an ORA access; the two
// independent modes hold it until the IFR is written.
TEST(test_port_access_clears_ca2_only_in_dependent_modes) {
    const struct {
        unsigned mode;
        bool pos;
        bool cleared_by_port_access;
    } cases[] = {
        {CA2_INPUT_NEG, false, true },
        {CA2_INPUT_POS, true,  true },
        {CA2_INDEP_NEG, false, false},
        {CA2_INDEP_POS, true,  false},
    };

    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        via_t *via = make_via(cases[i].mode);

        // Reading ORA (register 1, the handshaked access).
        ASSERT_EQ_INT(edge_sets_ca2(via, cases[i].pos), true);
        (void)rd(via, REG_ORA);
        ASSERT_EQ_INT((rd(via, REG_IFR) & IFR_CA2) == 0, cases[i].cleared_by_port_access);

        // Writing ORA must behave the same way.
        ASSERT_EQ_INT(edge_sets_ca2(via, cases[i].pos), true);
        wr(via, REG_ORA, 0x00);
        ASSERT_EQ_INT((rd(via, REG_IFR) & IFR_CA2) == 0, cases[i].cleared_by_port_access);

        // Writing the IFR clears it in every mode — the escape the note names.
        ASSERT_EQ_INT(edge_sets_ca2(via, cases[i].pos), true);
        wr(via, REG_IFR, IFR_CA2);
        ASSERT_TRUE((rd(via, REG_IFR) & IFR_CA2) == 0);

        via_delete(via);
    }
}

// CA1 has no independent mode — PCR bit 0 selects its edge and nothing else —
// so a port access always clears it, whatever CA2 is doing.
TEST(test_port_access_always_clears_ca1) {
    via_t *via = make_via(CA2_INDEP_NEG); // the mode that holds CA2
    via_input_c(via, 0, 0, true);
    wr(via, REG_IFR, 0x7F);
    via_input_c(via, 0, 0, false); // PCR bit 0 = 0: negative edge
    ASSERT_TRUE((rd(via, REG_IFR) & IFR_CA1) != 0);

    (void)rd(via, REG_ORA);
    ASSERT_TRUE((rd(via, REG_IFR) & IFR_CA1) == 0);
    via_delete(via);
}

// Register 15 is port A without handshake and clears nothing — the existing
// behaviour the independent-mode fix must not disturb.
TEST(test_ora_no_handshake_clears_nothing) {
    via_t *via = make_via(CA2_INPUT_NEG);
    ASSERT_EQ_INT(edge_sets_ca2(via, false), true);
    (void)rd(via, REG_ORA_NH);
    ASSERT_TRUE((rd(via, REG_IFR) & IFR_CA2) != 0);
    wr(via, REG_ORA_NH, 0x00);
    ASSERT_TRUE((rd(via, REG_IFR) & IFR_CA2) != 0);
    via_delete(via);
}

// Port B's ORB access clears CB1/CB2 under the same rule.
TEST(test_orb_access_respects_cb2_independent_mode) {
    via_t *via = new_via("via1");
    ASSERT_TRUE(via != NULL);

    wr(via, REG_PCR, (uint8_t)(CA2_INPUT_NEG << 5)); // CB2 = 000, clears normally
    via_input_c(via, 1, 1, true);
    wr(via, REG_IFR, 0x7F);
    via_input_c(via, 1, 1, false);
    ASSERT_TRUE((rd(via, REG_IFR) & IFR_CB2) != 0);
    (void)rd(via, REG_ORB);
    ASSERT_TRUE((rd(via, REG_IFR) & IFR_CB2) == 0);

    wr(via, REG_PCR, (uint8_t)(CA2_INDEP_NEG << 5)); // CB2 = 001, holds
    via_input_c(via, 1, 1, true);
    wr(via, REG_IFR, 0x7F);
    via_input_c(via, 1, 1, false);
    ASSERT_TRUE((rd(via, REG_IFR) & IFR_CB2) != 0);
    (void)rd(via, REG_ORB);
    ASSERT_TRUE((rd(via, REG_IFR) & IFR_CB2) != 0);

    via_delete(via);
}

// ============================================================================
// ACR input latching (bits 0 and 1)
// ============================================================================

// R6522 "Port A and Port B Operation": "With input latching disabled, IRA will
// always reflect the levels on the PA pins.  With input latching enabled, IRA
// will reflect the levels on the PA pins at the time the latching occurred
// (via CA1)."  ACR bits 0/1 used to be stored and ignored.
TEST(test_acr_input_latching_holds_the_sampled_level) {
    via_t *via = make_via(CA2_INPUT_NEG);
    wr(via, REG_DDRA, 0x00); // all of port A is input

    // Latching off: reads track the pins live.
    wr(via, REG_ACR, 0x00);
    set_port_input(via, 0, 0x55);
    ASSERT_EQ_INT(rd(via, REG_ORA), 0x55);
    set_port_input(via, 0, 0xAA);
    ASSERT_EQ_INT(rd(via, REG_ORA), 0xAA);

    // Latching on: the read returns the level sampled at the last CA1 edge,
    // not whatever the pins are doing now.
    wr(via, REG_ACR, 0x01);
    set_port_input(via, 0, 0x55);
    pulse_c1(via, 0);
    set_port_input(via, 0, 0xAA); // pins move after the sample
    ASSERT_EQ_INT(rd(via, REG_ORA), 0x55);

    // The next edge takes a fresh sample.
    pulse_c1(via, 0);
    ASSERT_EQ_INT(rd(via, REG_ORA), 0xAA);

    // Turning latching off goes back to live pins immediately.
    wr(via, REG_ACR, 0x00);
    set_port_input(via, 0, 0x33);
    ASSERT_EQ_INT(rd(via, REG_ORA), 0x33);

    via_delete(via);
}

// Output pins read back the output register whether or not latching is on —
// the latch covers the input half only.
TEST(test_latching_does_not_cover_output_pins) {
    via_t *via = make_via(CA2_INPUT_NEG);
    wr(via, REG_ACR, 0x02); // latch port B
    wr(via, REG_DDRB, 0xF0); // high nibble output, low nibble input

    set_port_input(via, 1, 0x0F);
    pulse_c1(via, 1);
    wr(via, REG_ORB, 0xA5); // only the high nibble reaches pins

    set_port_input(via, 1, 0x00); // input pins move after the sample
    ASSERT_EQ_INT(rd(via, REG_ORB), 0xAF); // A0 from output, F from the latch

    via_delete(via);
}

// ============================================================================
// Timer accessors report live values; arming at cycle 0 works
// ============================================================================

// via_timer_counter() is declared as an object-model view.  It used to return
// timers[].counter, which arm_timer sets to the START value and never updates,
// so it reported the reload value rather than the count.
TEST(test_via_timer_counter_is_live) {
    via_t *via = make_via(CA2_INPUT_NEG);

    wr(via, REG_ACR, 0x00);
    wr(via, REG_T1C_L, 0x00);
    wr(via, REG_T1C_H, 0x10); // start at 0x1000

    ASSERT_EQ_INT(via_timer_latch(via, 0), 0x1000);
    uint16_t a = via_timer_counter(via, 0);
    s_cycles += 0x100;
    uint16_t b = via_timer_counter(via, 0);
    ASSERT_EQ_INT((uint16_t)(a - b), 0x100);

    via_delete(via);
}

// A timer armed on CPU cycle 0 must read as running.  read_timer used to infer
// "never armed" from `start_timestamp == 0`, which is also a legal arm time.
TEST(test_timer_armed_at_cycle_zero_still_counts) {
    via_t *via = make_via(CA2_INPUT_NEG);
    s_cycles = 0; // arm on the very first cycle

    wr(via, REG_ACR, 0x00);
    wr(via, REG_T1C_L, 0x00);
    wr(via, REG_T1C_H, 0x10);

    s_cycles = 0x40;
    ASSERT_EQ_INT(via_timer_counter(via, 0), 0x1000 - 0x40);

    via_delete(via);
}

// W65C22 Figures 2-3/2-4: a one-shot flag N + 1.5 cycles after the T1C-H
// write, a free-run period of N + 2, the counter reading $FFFF for one cycle
// between 0 and the reload.  VIA clock = CPU / 10 here.
TEST(test_t1_timing_n_plus_1_5_and_n_plus_2) {
    via_t *via = via_init(NULL, NULL, 10, "via_timing");
    ASSERT_TRUE(via != NULL);
    s_cycles = 1000;
    wr(via, REG_ACR, 0x40); // free-run
    wr(via, REG_T1C_L, 0x10);
    wr(via, REG_T1C_H, 0x00); // N = 16
    ASSERT_EQ_INT((int)s_armed_cycles, (16 * 10) + 15); // N + 1.5 cycles
    // Half a cycle after the write the counter reads N, one cycle later N-1
    s_cycles = 1005;
    ASSERT_EQ_INT(via_timer_counter(via, 0), 16);
    s_cycles = 1015;
    ASSERT_EQ_INT(via_timer_counter(via, 0), 15);
    s_cycles = 1000 + 175; // the time-out
    fire_armed();
    ASSERT_EQ_INT((int)s_armed_cycles, (16 * 10) + 20); // N + 2 cycles
    ASSERT_EQ_INT(via_timer_counter(via, 0), 0xFFFF);
    s_cycles += 10;
    ASSERT_EQ_INT(via_timer_counter(via, 0), 16);
    via_delete(via);
}

// A free-run reload is dated from the time-out the event was due at, not
// from when the dispatch ran (CORE-005): an event fired some cycles late (a
// sprint's overshoot) leaves the period at exactly N + 2, and the counter
// reads as if the reload had happened on time.
TEST(test_t1_free_run_reloads_from_deadline) {
    via_t *via = via_init(NULL, NULL, 10, "via_deadline");
    ASSERT_TRUE(via != NULL);
    s_cycles = 1000;
    wr(via, REG_ACR, 0x40); // free-run
    wr(via, REG_T1C_L, 0x10);
    wr(via, REG_T1C_H, 0x00); // N = 16: the time-out at 1000 + 175
    ASSERT_EQ_INT((int)s_armed_at, 1175);
    s_cycles = 1175 + 7; // dispatched 7 cycles late
    fire_armed();
    ASSERT_EQ_INT((int)s_armed_at, 1175 + (16 * 10) + 20); // N + 2 after the time-out
    s_cycles = 1175 + 10 + 3 * 10; // three cycles after the reload
    ASSERT_EQ_INT(via_timer_counter(via, 0), 13);
    // Each further period is N + 2 from the last deadline, however late
    s_cycles = s_armed_at + 9;
    fire_armed();
    ASSERT_EQ_INT((int)s_armed_at, 1175 + 2 * ((16 * 10) + 20));
    via_delete(via);
}

// A guest access between a timer's due cycle and its dispatch sees the
// time-out first: a write that clears T2's flag clears the flag the expiry
// set, and the expiry does not land after it (the LOS ProFile driver's
// "load 0, then clear the flag" kill of Timer 2).
TEST(test_access_catches_up_a_due_timeout) {
    via_t *via = via_init(NULL, NULL, 10, "via_catch_up");
    ASSERT_TRUE(via != NULL);
    s_cycles = 1000;
    wr(via, REG_ACR, 0x00); // T2 one-shot
    wr(via, REG_T2C_L, 0x00);
    wr(via, REG_T2C_H, 0x00); // N = 0: due 1.5 phi2 cycles later
    ASSERT_TRUE(s_armed_cb != NULL);
    s_cycles = s_armed_at + 3; // the clearing write lands after the due cycle
    wr(via, REG_IFR, 0x20); // clear T2's flag
    ASSERT_TRUE((rd(via, REG_IFR) & 0x20) == 0); // cleared, not set again afterwards
    ASSERT_TRUE(s_armed_cb == NULL); // the expiry ran; nothing left to fire
    via_delete(via);
}

// Loading T2 in pulse-counting mode (ACR bit 5) holds the loaded count: pulse
// counting is not modelled, and an arm left over from interval mode must not
// keep the counter decrementing from its old start point.
TEST(test_t2_pulse_mode_drops_stale_interval_arm) {
    via_t *via = make_via(CA2_INPUT_NEG);

    wr(via, REG_ACR, 0x00);
    wr(via, REG_T2C_L, 0x00);
    wr(via, REG_T2C_H, 0x10); // interval mode: armed at 0x1000
    s_cycles += 0x80;

    wr(via, REG_ACR, 0x20);
    wr(via, REG_T2C_L, 0x00);
    wr(via, REG_T2C_H, 0x20); // pulse mode: load 0x2000
    ASSERT_TRUE(s_armed_cb == NULL);
    s_cycles += 0x100;
    ASSERT_EQ_INT(via_timer_counter(via, 1), 0x2000);

    via_delete(via);
}

// ============================================================================
// IER bit 7 is the set/clear selector, not storage
// ============================================================================

// R6522 Figure 30: bit 7 of the written value selects set-vs-clear, and the
// register always reads back with bit 7 as 1.  It never lands in storage, so
// via_get_ier() -- which is what machine.via1.ier prints -- must not show it.
TEST(test_ier_bit7_is_a_selector_not_storage) {
    via_t *via = make_via(CA2_INPUT_NEG);

    wr(via, REG_IER, 0x82); // set CA1
    ASSERT_EQ_INT(via_get_ier(via), 0x02);
    ASSERT_EQ_INT(rd(via, REG_IER), 0x82); // read-back always shows bit 7

    wr(via, REG_IER, 0x90); // set CB1 as well
    ASSERT_EQ_INT(via_get_ier(via), 0x12);

    wr(via, REG_IER, 0x02); // bit 7 clear -> clear CA1
    ASSERT_EQ_INT(via_get_ier(via), 0x10);
    ASSERT_EQ_INT(rd(via, REG_IER), 0x90);

    wr(via, REG_IER, 0x7F); // clear everything
    ASSERT_EQ_INT(via_get_ier(via), 0x00);
    ASSERT_EQ_INT(rd(via, REG_IER), 0x80);

    via_delete(via);
}

// ============================================================================
// T1 one-shot keeps counting after timeout, as T2 already did
// ============================================================================

// R6522 "Timer 1 One-Shot Mode": "When the counter reaches zero, the T1
// interrupt flag will be set... At this time the counter will continue to
// decrement at system clock rate.  This allows the system processor to read
// the contents of the counter to determine the time since interrupt."
// T1 used to freeze at 0xFFFF, which returned that constant forever and so
// defeated the one use the datasheet names.
TEST(test_t1_one_shot_counter_runs_on_after_timeout) {
    via_t *via = make_via(CA2_INPUT_NEG);

    wr(via, REG_ACR, 0x00); // ACR 7:6 = 00 -> one-shot, no PB7 output
    wr(via, REG_T1C_L, 0x10); // latch low
    wr(via, REG_T1C_H, 0x00); // writing the high byte starts the count
    ASSERT_TRUE(s_armed_cb != NULL);

    // Run the counter out and fire the timeout the scheduler would have.
    s_cycles += 0x11;
    fire_armed();
    ASSERT_TRUE((rd(via, REG_IFR) & IFR_T1) != 0);

    // The counter must keep moving, and by the elapsed amount.
    uint16_t a = (uint16_t)((rd(via, REG_T1C_H) << 8) | rd(via, REG_T1C_L));
    s_cycles += 0x20;
    uint16_t b = (uint16_t)((rd(via, REG_T1C_H) << 8) | rd(via, REG_T1C_L));
    ASSERT_TRUE(a != b);
    ASSERT_EQ_INT((uint16_t)(a - b), 0x20);

    via_delete(via);
}

// ============================================================================
// T1 drives PB7 (ACR modes 2/3); the board sees only real pin changes
// ============================================================================

// R6522 "Timer 1 One-Shot Mode" with PB7 enabled: PB7 goes low when T1C-H is
// written and high at timeout.  Re-asserting a level the pin already has is
// not an event (there is no write strobe on PB7), so the board callback runs
// only when the driven level actually changes.
TEST(test_t1_pb7_one_shot_publishes_changes_only) {
    via_t *via = make_via(CA2_INPUT_NEG);
    wr(via, REG_DDRB, 0x80);
    wr(via, REG_ORB, 0x00);
    wr(via, REG_ACR, 0x80); // one-shot, PB7 output
    wr(via, REG_T1C_L, 0x10);

    s_pb_calls = 0;
    wr(via, REG_T1C_H, 0x00); // PB7 already low: nothing to publish
    ASSERT_EQ_INT(0, s_pb_calls);

    s_cycles += 0x11;
    fire_armed(); // timeout: PB7 high
    ASSERT_EQ_INT(1, s_pb_calls);
    ASSERT_EQ_INT(0x80, s_pb_last);

    wr(via, REG_T1C_H, 0x00); // restart: PB7 low again
    ASSERT_EQ_INT(2, s_pb_calls);
    ASSERT_EQ_INT(0x00, s_pb_last);
    via_delete(via);
}

// Free-run with PB7: the pin toggles at every timeout, each one a change.
TEST(test_t1_pb7_free_run_toggles) {
    via_t *via = make_via(CA2_INPUT_NEG);
    wr(via, REG_DDRB, 0x80);
    wr(via, REG_ORB, 0x00);
    wr(via, REG_ACR, 0xC0); // free-run, PB7 output
    wr(via, REG_T1C_L, 0x10);
    wr(via, REG_T1C_H, 0x00);

    s_pb_calls = 0;
    for (int i = 1; i <= 4; i++) {
        s_cycles += 0x12;
        fire_armed();
        ASSERT_EQ_INT(i, s_pb_calls);
        ASSERT_EQ_INT((i & 1) ? 0x80 : 0x00, s_pb_last);
    }
    via_delete(via);
}

// ORB bit 7 is its own latch: with the timer on PB7 an ORB write does not
// move the pin, and clearing ACR bit 7 hands the pin back to ORB bit 7.
TEST(test_t1_pb7_keeps_orb7_separate) {
    via_t *via = make_via(CA2_INPUT_NEG);
    wr(via, REG_DDRB, 0x80);
    wr(via, REG_ORB, 0x80); // ORB7 high
    wr(via, REG_ACR, 0x80); // one-shot, PB7 output (timer level low)
    ASSERT_EQ_INT(0x00, s_pb_last);
    wr(via, REG_T1C_L, 0x10);
    wr(via, REG_T1C_H, 0x00);
    wr(via, REG_ORB, 0x00); // does not reach the pin while the timer owns it
    s_cycles += 0x11;
    fire_armed(); // timeout: PB7 high
    ASSERT_EQ_INT(0x80, s_pb_last);
    ASSERT_EQ_INT(0x80, rd(via, REG_ORB) & 0x80);
    wr(via, REG_ORB, 0x80);
    wr(via, REG_ACR, 0x00); // pin back to ORB7
    ASSERT_EQ_INT(0x80, s_pb_last);
    wr(via, REG_ORB, 0x00);
    ASSERT_EQ_INT(0x00, s_pb_last);
    via_delete(via);
}

// R6522 "Timer 1 Free-Run Mode": writing T1L-H clears the T1 flag.
TEST(test_t1l_h_write_clears_t1_flag) {
    via_t *via = make_via(CA2_INPUT_NEG);
    wr(via, REG_ACR, 0x40);
    wr(via, REG_T1C_L, 0x10);
    wr(via, REG_T1C_H, 0x00);
    s_cycles += 0x11;
    fire_armed();
    ASSERT_TRUE((rd(via, REG_IFR) & IFR_T1) != 0);
    wr(via, REG_T1L_H, 0x00);
    ASSERT_TRUE((rd(via, REG_IFR) & IFR_T1) == 0);
    via_delete(via);
}

// The flag must not be set a second time by the counter wrapping again: the
// datasheet requires a rewrite of T1C-H first, and scheduling no follow-up
// event is what enforces it.
TEST(test_t1_one_shot_does_not_refire) {
    via_t *via = make_via(CA2_INPUT_NEG);

    wr(via, REG_ACR, 0x00);
    wr(via, REG_T1C_L, 0x10);
    wr(via, REG_T1C_H, 0x00);
    s_cycles += 0x11;
    fire_armed();

    // Acknowledge, then run well past a full 16-bit wrap.
    (void)rd(via, REG_T1C_L); // reading T1C-L clears the T1 flag
    ASSERT_TRUE((rd(via, REG_IFR) & IFR_T1) == 0);
    ASSERT_TRUE(s_armed_cb == NULL); // nothing rearmed
    s_cycles += 0x20000;
    ASSERT_TRUE((rd(via, REG_IFR) & IFR_T1) == 0);

    via_delete(via);
}

// Free-run (ACR 7:6 = 01) must still rearm — the fix must not flatten the two
// modes into one.
TEST(test_t1_free_run_rearms) {
    via_t *via = make_via(CA2_INPUT_NEG);

    wr(via, REG_ACR, 0x40); // ACR 7:6 = 01 -> continuous interrupts
    wr(via, REG_T1C_L, 0x10);
    wr(via, REG_T1C_H, 0x00);
    ASSERT_TRUE(s_armed_cb != NULL);

    s_cycles += 0x11;
    fire_armed();
    ASSERT_TRUE((rd(via, REG_IFR) & IFR_T1) != 0);
    ASSERT_TRUE(s_armed_cb != NULL); // rearmed for the next period

    via_delete(via);
}

// ============================================================================
// A wider access degrades, it does not abort
// ============================================================================

// An inspection reports the register without its read side effects: a peek
// of port A (with handshake) leaves the CA1 flag set, a read clears it.
TEST(test_peek_reports_without_clearing) {
    via_t *via = make_via(CA2_INPUT_NEG);
    wr(via, REG_IER, 0x7F);
    wr(via, REG_IFR, 0x7F);
    via_input_c(via, 0, 0, false); // CA1 falling edge
    ASSERT_TRUE((rd(via, REG_IFR) & IFR_CA1) != 0);
    (void)via_reg_read(via, REG_ORA, true);
    ASSERT_TRUE((rd(via, REG_IFR) & IFR_CA1) != 0);
    (void)rd(via, REG_ORA);
    ASSERT_TRUE((rd(via, REG_IFR) & IFR_CA1) == 0);
    via_delete(via);
}

// A port's level reaches the board when it changes, and its first write
// always: rewriting the same bits publishes nothing; with the board's pulls,
// an undriven pin reads its pull and a direction change that leaves every
// pin's level alone is no change.
TEST(test_port_publishes_level_changes) {
    via_t *via = make_via(CA2_INPUT_NEG);
    s_pa_calls = 0;
    wr(via, REG_ORA, 0x00); // first write: published, whatever the level
    ASSERT_EQ_INT(s_pa_calls, 1);
    ASSERT_EQ_INT(s_pa_last, 0x00);
    wr(via, REG_ORA, 0x00);
    wr(via, REG_DDRA, 0x00);
    ASSERT_EQ_INT(s_pa_calls, 1); // nothing changed
    wr(via, REG_ORA, 0x5A); // inputs: no pin moves
    ASSERT_EQ_INT(s_pa_calls, 1);
    wr(via, REG_DDRA, 0x0F);
    ASSERT_EQ_INT(s_pa_calls, 2);
    ASSERT_EQ_INT(s_pa_last, 0x0A);

    // Pulled up: an undriven pin reads 1; turning a pin driven high into an
    // input leaves the level alone
    via_port(via, 0)->pull = 0xF0;
    wr(via, REG_DDRA, 0x0F); // the pulls now show: F0 | 0A
    ASSERT_EQ_INT(s_pa_calls, 3);
    ASSERT_EQ_INT(s_pa_last, 0xFA);
    wr(via, REG_ORA, 0xFA);
    wr(via, REG_DDRA, 0xFF); // drives what the pulls showed
    ASSERT_EQ_INT(s_pa_calls, 3);
    via_delete(via);
}

// The written pulse fires on every write of the output or direction
// register, the same byte twice included.
TEST(test_port_written_pulse) {
    via_t *via = make_via(CA2_INPUT_NEG);
    s_written = 0;
    port8_connect_written(via_port(via, 0), written_sink, NULL);
    wr(via, REG_ORA, 0x00);
    wr(via, REG_DDRA, 0xFF);
    wr(via, REG_DDRA, 0xFF);
    ASSERT_EQ_INT(s_written, 3);
    ASSERT_EQ_INT(s_written_out, 0x00);
    ASSERT_EQ_INT(s_written_ddr, 0xFF);
    wr(via, REG_ORB, 0x12); // the other port's writes are not this port's
    ASSERT_EQ_INT(s_written, 3);
    via_delete(via);
}

// The register select is four pins: RS 16 + n selects register n.
TEST(test_register_select_is_four_bits) {
    via_t *via = make_via(CA2_INPUT_NEG);
    wr(via, REG_DDRA, 0xAB);
    ASSERT_EQ_INT(via_reg_read(via, 16 + REG_DDRA, false), 0xAB);
    via_reg_write(via, 16 + REG_DDRA, 0x5A);
    ASSERT_EQ_INT(rd(via, REG_DDRA), 0x5A);
    via_delete(via);
}

// ============================================================================
// Power-on state (fixed in via_init before this suite existed — pinned here
// so it is not silently undone)
// ============================================================================

// All four control lines idle high on the board pull-ups, so the first
// assertion is a falling edge rather than a no-op 0 -> 0 write.
TEST(test_control_lines_idle_high_at_power_on) {
    via_t *via = make_via(CA2_INPUT_NEG);
    wr(via, REG_IFR, 0x7F);

    // One falling edge, with no preparatory high write, must be seen.
    via_input_c(via, 0, 0, false);
    ASSERT_TRUE((rd(via, REG_IFR) & IFR_CA1) != 0);

    via_delete(via);
}

// SR mode 4 (shift out free-running at the T2 rate): one bit every
// 2 (N + 2) phi2 cycles for T2's low latch N, SR7 out on CB2 and back into
// bit 0 so the byte recirculates, no interrupt flag; leaving the mode stops it.
static uint32_t s_cb2_bits[32];
static int s_cb2_n;
static void on_cb2(void *ctx, uint32_t bit) {
    (void)ctx;
    if (s_cb2_n < 32)
        s_cb2_bits[s_cb2_n++] = bit;
}

TEST(test_sr_mode4_free_runs_at_the_t2_rate) {
    via_t *via = make_via(0);
    pulse_connect(via_sr_cb2(via), on_cb2, NULL);
    s_cb2_n = 0;
    wr(via, REG_T2C_L, 10); // N = 10: a bit every 24 phi2 cycles
    wr(via, 10, 0xC5); // SR = 1100 0101
    wr(via, REG_ACR, 0x10); // SR mode 4
    ASSERT_TRUE(s_armed_cb != NULL);
    uint64_t per_bit = s_armed_cycles;
    for (int i = 0; i < 16; i++) {
        ASSERT_EQ_INT((int)s_armed_cycles, (int)per_bit);
        fire_armed();
    }
    ASSERT_EQ_INT(s_cb2_n, 16);
    static const uint32_t want[8] = {1, 1, 0, 0, 0, 1, 0, 1};
    for (int i = 0; i < 16; i++)
        ASSERT_EQ_INT((int)s_cb2_bits[i], (int)want[i % 8]); // recirculated twice
    ASSERT_EQ_INT(rd(via, 10), 0xC5); // back where it started
    ASSERT_EQ_INT(rd(via, REG_IFR) & 0x04, 0); // the counter is disabled: no SR flag
    // The bit time follows T2's low latch, 2 (N + 2) phi2 cycles
    wr(via, REG_T2C_L, 22); // N = 22: twice as slow
    fire_armed();
    ASSERT_EQ_INT((int)s_armed_cycles, (int)(per_bit * 2));
    // Leaving the mode stops the clock, and says so on CB2
    int n = s_cb2_n;
    wr(via, REG_ACR, 0x00);
    ASSERT_TRUE(s_armed_cb == NULL);
    ASSERT_EQ_INT(s_cb2_n, n + 1);
    ASSERT_EQ_INT((int)s_cb2_bits[n], (int)VIA_SR_CB2_STOP);
    via_delete(via);
}

int main(void) {
    RUN(test_ca2_input_modes_latch_the_programmed_edge);
    RUN(test_ca2_output_modes_ignore_input_edges);
    RUN(test_cb2_mirrors_ca2_edge_selection);
    RUN(test_port_access_clears_ca2_only_in_dependent_modes);
    RUN(test_port_access_always_clears_ca1);
    RUN(test_ora_no_handshake_clears_nothing);
    RUN(test_orb_access_respects_cb2_independent_mode);
    RUN(test_acr_input_latching_holds_the_sampled_level);
    RUN(test_latching_does_not_cover_output_pins);
    RUN(test_via_timer_counter_is_live);
    RUN(test_timer_armed_at_cycle_zero_still_counts);
    RUN(test_t2_pulse_mode_drops_stale_interval_arm);
    RUN(test_ier_bit7_is_a_selector_not_storage);
    RUN(test_t1_one_shot_counter_runs_on_after_timeout);
    RUN(test_t1_one_shot_does_not_refire);
    RUN(test_t1_pb7_one_shot_publishes_changes_only);
    RUN(test_t1_pb7_free_run_toggles);
    RUN(test_t1_timing_n_plus_1_5_and_n_plus_2);
    RUN(test_t1_pb7_keeps_orb7_separate);
    RUN(test_t1l_h_write_clears_t1_flag);
    RUN(test_t1_free_run_rearms);
    RUN(test_t1_free_run_reloads_from_deadline);
    RUN(test_access_catches_up_a_due_timeout);
    RUN(test_peek_reports_without_clearing);
    RUN(test_register_select_is_four_bits);
    RUN(test_port_publishes_level_changes);
    RUN(test_port_written_pulse);
    RUN(test_control_lines_idle_high_at_power_on);
    RUN(test_sr_mode4_free_runs_at_the_t2_rate);
    fprintf(stderr, "All VIA control-line tests passed\n");
    return 0;
}
