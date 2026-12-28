// SPDX-License-Identifier: MIT
// Copyright (c) pappadf
//
// /SLOTIRQ aggregate unit test.  Links the real via.c and the shared
// aggregate (src/machines/runtime/slot_irq.c) against recording stubs, and
// pins the OR on VIA2 CA1: a level, held low while ANY source requests.
//
// The defect pinned here: the GLUE family (SE/30, IIcx, IIx) never saved or
// re-derived its mask, so after a restore it was 0 while VIA2 came back with
// a source's port-A line still low.  The next other source to assert and
// deassert then drove CA1 high with the first source still requesting, and
// the next assert after that forged a fresh CA1 edge.  The MCU saved its mask
// all along.  The restore case below fails with the mask left at 0.

#include "gs_assert.h"
#include "object.h"
#include "slot_irq.h"
#include "test_assert.h"
#include "value.h"
#include "via.h"

#include "stub_event_type.h"
#include <stdint.h>
#include <stdio.h>
#include <string.h>

// VIA register selects, as via.c decodes them from address lines 9-12.
#define REG_IFR 13

// IFR bit for CA1 (via.c's private numbering, mirrored here).
#define IFR_CA1 0x02

// ============================================================================
// Stubs — via.c reaches the scheduler, the memory map and the object tree.
// ============================================================================

// A settable cycle counter and the most recently armed event, so a test can
// run a timer out and then keep the clock moving past the timeout.
static uint64_t s_cycles;
static event_callback_t s_armed_cb;
static void *s_armed_src;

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
    return NULL;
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
event_t *scheduler_new_cpu_event_at(scheduler_t *sch, sched_event_t ev_, uint64_t data, uint64_t when) {
    (void)sch;
    (void)data;
    (void)when;
    s_armed_cb = stub_ev_callback(ev_);
    s_armed_src = stub_ev_source(ev_);
    return NULL;
}
uint64_t scheduler_event_deadline(scheduler_t *sch) {
    (void)sch;
    return s_cycles;
}
bool scheduler_event_due(const scheduler_t *sch, sched_event_t ev, uint64_t *when) {
    (void)sch;
    (void)ev;
    (void)when;
    return false;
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

// The VIA under test, driven by register number.
static via_t *s_via;

// The VIA's IRQ, output and shift callbacks: nothing to record here.
static void irq_sink(void *ctx, bool active) {
    (void)ctx;
    (void)active;
}
static void output_sink(void *ctx, uint8_t port, uint8_t value) {
    (void)ctx;
    (void)port;
    (void)value;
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

// A register by its number (RS3..RS0).
static uint8_t rd(int rs) {
    return via_reg_read(s_via, (unsigned)rs, false);
}
static void wr(int rs, uint8_t value) {
    via_reg_write(s_via, (unsigned)rs, value);
}

// A fresh VIA2 at power-on: every port-A line and CA1 idle high, PCR 0
// (CA1 negative edge, as the ROMs program it).
static via_t *make_via2(void) {
    s_cycles = 1000;
    via_t *via = new_via("via2");
    ASSERT_TRUE(via != NULL);
    s_via = via;
    return via;
}

// True when a CA1 active (falling) edge has been latched since the last clear
static bool ca1_flagged(void) {
    return (rd(REG_IFR) & IFR_CA1) != 0;
}

// Clear every IFR flag, so the next check sees only new edges
static void clear_ifr(void) {
    wr(REG_IFR, 0x7F);
}

// ============================================================================
// Tests
// ============================================================================

// The first source to assert pulls CA1 low (one edge); a second source adds no
// edge; CA1 rises only when the last one withdraws.
TEST(test_aggregate_is_the_or_of_every_source) {
    via_t *via = make_via2();
    slot_irq_t s;
    slot_irq_init(&s);
    slot_irq_connect(&s, via);
    slot_irq_source(&s, 0, true);
    ASSERT_EQ_INT(s.mask, 0x01);
    ASSERT_EQ_INT(via_port_input(via, 0) & 0x01, 0); // active-low line
    ASSERT_TRUE(ca1_flagged());
    clear_ifr();
    slot_irq_source(&s, 5, true);
    ASSERT_TRUE(!ca1_flagged()); // already low: no second edge
    slot_irq_source(&s, 5, false);
    slot_irq_source(&s, 5, true);
    ASSERT_TRUE(!ca1_flagged()); // PA0 still holds /SLOTIRQ low throughout
    slot_irq_source(&s, 5, false);
    slot_irq_source(&s, 0, false);
    ASSERT_EQ_INT(s.mask, 0);
    ASSERT_EQ_INT(via_port_input(via, 0) & 0x7F, 0x7F);
    slot_irq_source(&s, 0, true);
    ASSERT_TRUE(ca1_flagged()); // a fresh assert from idle is an edge again
    via_delete(via);
}

// A source outside PA0-PA6 changes nothing.
TEST(test_out_of_range_source_is_ignored) {
    via_t *via = make_via2();
    slot_irq_t s;
    slot_irq_init(&s);
    slot_irq_connect(&s, via);
    slot_irq_source(&s, 7, true);
    slot_irq_source(&s, -1, true);
    ASSERT_EQ_INT(s.mask, 0);
    ASSERT_TRUE(!ca1_flagged());
    via_delete(via);
}

// The family's saved mask and VIA2's pins agree after every change, which is
// what the consistency pass asserts after a load: a load re-drives nothing.
TEST(test_mask_matches_the_via2_pins) {
    via_t *via = make_via2();
    slot_irq_t s;
    slot_irq_init(&s);
    slot_irq_connect(&s, via);
    slot_irq_check_t check = {.via2 = &via, .mask = &s.mask};
    char why[128];
    ASSERT_TRUE(slot_irq_consistent(&check, why, sizeof why));
    slot_irq_source(&s, 0, true); // SONIC (PA0)
    slot_irq_source(&s, 6, true); // DAFB (PA6)
    ASSERT_EQ_INT(slot_irq_mask_from_via(via), 0x41);
    ASSERT_TRUE(slot_irq_consistent(&check, why, sizeof why));
    uint8_t stale = 0; // a mask that missed a source
    check.mask = &stale;
    ASSERT_TRUE(!slot_irq_consistent(&check, why, sizeof why));
    slot_irq_source(&s, 0, false);
    slot_irq_source(&s, 6, false);
    check.mask = &s.mask;
    ASSERT_EQ_INT(slot_irq_mask_from_via(via), 0);
    ASSERT_TRUE(slot_irq_consistent(&check, why, sizeof why));
    via_delete(via);
}

int main(void) {
    RUN(test_aggregate_is_the_or_of_every_source);
    RUN(test_out_of_range_source_is_ignored);
    RUN(test_mask_matches_the_via2_pins);
    fprintf(stderr, "All /SLOTIRQ aggregate tests passed\n");
    return 0;
}
