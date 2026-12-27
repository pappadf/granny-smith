// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// via.c
// Implements the VIA (Versatile Interface Adapter) module for Granny Smith.

// ============================================================================
// Includes
// ============================================================================

#include "via.h"
#include "checkpoint.h"
#include "common.h"
#include "cpu.h"
#include "description.h"
#include "gs_assert.h"
#include "log.h"
#include "object.h"
#include "object_order.h"
#include "system.h"
#include "system_internal.h"
#include "value.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>

// Forward declarations — class descriptors are at the bottom of the file but
// via_init / via_delete reference them.
extern const class_desc_t via_class;
static const class_desc_t via_port_class;

// ============================================================================
// Constants and Macros
// ============================================================================

LOG_CLASS(via6522, .role = "via");

#define PORT_A 0
#define PORT_B 1

#define TIMER_1 0
#define TIMER_2 1

#define ORB_IRB 0
#define ORA_IRA 1
#define DDRB    2
#define DDRA    3
#define T1C_L   4
#define T1C_H   5
#define T1L_L   6
#define T1L_H   7
#define T2C_L   8
#define T2C_H   9
#define SR      10
#define ACR     11
#define PCR     12
#define IFR     13
#define IER     14
#define ORA     15

// Human-readable register names for logging
static const char *via_reg_names[] = {"ORB/IRB", "ORA/IRA", "DDRB", "DDRA", "T1C_L", "T1C_H", "T1L_L", "T1L_H",
                                      "T2C_L",   "T2C_H",   "SR",   "ACR",  "PCR",   "IFR",   "IER",   "ORA"};

#define IFR_CA2 0x01
#define IFR_CA1 0x02
#define IFR_SR  0x04
#define IFR_CB2 0x08
#define IFR_CB1 0x10
#define IFR_T2  0x20
#define IFR_T1  0x40
#define IFR_SET 0x80

#define MAC_CPU_CLOCK 7833600

// Default timer frequency divisor: CPU clock / freq_factor = VIA φ2 clock (~783 kHz)
#define DEFAULT_FREQ_FACTOR 10

// ============================================================================
// Type Definitions (Private)
// ============================================================================

// Represents a VIA (Versatile Interface Adapter) instance with timers, ports, and shift register
struct via {
    /* Plain-data first */
    uint8_t sr;
    uint8_t acr;
    uint8_t pcr;
    uint8_t ifr;
    uint8_t ier;

    // Shift register state for pending shift-out operation
    bool sr_shift_pending; // true if shift-out in progress
    uint8_t sr_shift_data; // data being shifted out

    // Timer 1's PB7 output level (ACR modes 2/3).  A latch of its own: ORB
    // bit 7 is a separate register that drives the pin again when ACR bit 7
    // is cleared (R6522: "If one is 1 and other is 0, then PB7 functions as a
    // normal output pin, controlled by ORB bit 7").
    bool t1_pb7;

    struct {
        uint64_t start_timestamp;
        uint16_t start_value;
        uint16_t latch;
        uint16_t counter;
        // True once the timer has been armed, i.e. start_timestamp holds a
        // real arm time.  read_timer used to infer this from
        // `start_timestamp == 0`, which is also a legal arm time: a timer
        // armed on CPU cycle 0 read as "never armed" for good.  This replaces
        // a dead `expired` flag that was written in three places and read
        // nowhere -- what actually stops a one-shot re-firing is that its
        // callback schedules no follow-up event.
        // Layout note: this struct is checkpointed as raw bytes (everything
        // before `scheduler`, see via_checkpoint), so the bool's position and
        // the padding after it are part of the checkpoint format -- add
        // fields at the end, and expect a format change if you do.
        bool started;
        // What the counter reads before start_timestamp: the loaded value
        // during the half cycle after a T1C-H/T2C-H write, and $FFFF during
        // the cycle a free-running T1 spends between 0 and its reload.
        uint16_t pre_value;
    } timers[2];

    struct {
        uint8_t output;
        uint8_t input;
        uint8_t direction;
        // Input latch (ACR bits 0/1).  With latching enabled the input
        // register holds the pin levels sampled at the CA1/CB1 active edge
        // rather than tracking them live -- R6522 "Port A and Port B
        // Operation": "With input latching disabled, IRA will always reflect
        // the levels on the PA pins.  With input latching enabled, IRA will
        // reflect the levels on the PA pins at the time the latching occurred
        // (via CA1)."
        uint8_t latched;
        bool ctrl[2];
    } ports[2];

    /* Pointers and interfaces last */
    struct scheduler *scheduler;
    sched_event_t ev_t1, ev_t2, ev_sr; // its event types (scheduler handles)
    sched_event_t ev_sr_bit; // SR mode 4's bit clock

    // The two ports' pins (line.h): the board's pulls, the level last
    // published (saved after the prefix, via_checkpoint) and the receivers.
    port8_t out[2];
    // The IRQ output: a computed line (IFR bit 7), its receiver the board.
    line_t irq;

    // The shift register's output: each byte shifted out, to the device on
    // the far end of CB2 (the keyboard, Egret, Cuda).
    pulse_t sr_out;

    // CB2 in SR mode 4: each bit as it is shifted out (0 or 1), to the
    // device clocked by CB1 (the Lisa's CVSD).
    pulse_t sr_cb2;

    // Port A as a strobed parallel port (the Lisa's ProFile): the device on
    // it supplies the input byte and latches the output on each access.
    via_strobed_port_t strobed;

    // The input pins and control lines as line receivers (via_pin_rx)
    via_pin_rx_t pin_rx[2][8];
    via_pin_rx_t ctl_rx[2][2];

    // CPU-to-VIA clock divisor: CPU_clock / freq_factor ≈ 783 kHz VIA φ2 clock
    uint8_t freq_factor;

    // Exact-rational φ2 derivation: φ2 ticks = cycles * ff_num / ff_den.
    // The legacy integer-divisor machines run as (1, freq_factor) — bit-for-
    // bit the historical arithmetic — while machines whose CPU clock is not
    // an integer multiple of 783,360 Hz (PDM: 60/66/80 MHz) install the
    // reduced 783360/cpu_hz rational via via_set_exact_clock() so the
    // guest-visible timer rate is exactly φ2-equivalent over any interval.
    // Config-derived, not part of the checkpointed plain-data prefix;
    // re-derived on every init.
    uint32_t ff_num, ff_den;

    // Modes the model only stubs, each logged once (log_stub_mode): bit n
    // for SR mode n, then CA2 output, CB2 output and T2 pulse counting.
    // Host-side diagnostics, not checkpointed.
    uint16_t stub_logged;

    // Object-tree binding — lifetime tied to via_init / via_delete.
    struct object *object;
    struct object *port_a_object;
    struct object *port_b_object;
};

// ============================================================================
// Static Helpers
// ============================================================================

// Convert CPU cycles to VIA timer cycles using the per-instance rational.
// Split division keeps the intermediate product inside 64 bits for any
// cycle count (the ppc_ticks_now precedent).
static uint64_t cpu_to_via_cycles(const via_t *via, uint64_t scheduler_cpu_cycles) {
    uint64_t c = scheduler_cpu_cycles;
    return (c / via->ff_den) * via->ff_num + (c % via->ff_den) * via->ff_num / via->ff_den;
}

// CPU-cycle delay after which `phi2_ticks` VIA clocks have elapsed: the
// smallest d with (d * ff_num) / ff_den >= phi2_ticks, keeping event expiry
// consistent with cpu_to_via_cycles' floor division.
static uint64_t via_cycles_to_cpu(via_t *via, uint64_t phi2_ticks) {
    return (phi2_ticks * via->ff_den + via->ff_num - 1) / via->ff_num;
}

// A port's register write: its pins' new level reaches the board if it
// changed (port8_publish), and a written pulse fires if the board asked
// for one.
// The output register as the pins see it: on port B with ACR bit 7 and DDRB
// bit 7 both set, PB7 is Timer 1's output instead of ORB bit 7.
static uint8_t port_output(const via_t *restrict via, int port) {
    uint8_t out = via->ports[port].output;
    if (port == PORT_B && (via->acr & 0x80) && (via->ports[PORT_B].direction & 0x80))
        out = (uint8_t)((out & 0x7F) | (via->t1_pb7 ? 0x80 : 0));
    return out;
}

static void publish(via_t *restrict via, int port) {
    port8_publish(&via->out[port], port_output(via, port), via->ports[port].direction);
}

// A mode the model does not implement (SR modes 1, 2, 4, 5, 6; CA2/CB2
// output modes; T2 pulse counting): one line at level 2 the first time this
// VIA selects it, so a guest that depends on one shows up in the log.
enum { STUB_CA2_OUT = 8, STUB_CB2_OUT = 9, STUB_T2_PULSE = 10 };

static void log_stub_mode(via_t *restrict via, int which, const char *what) {
    if (via->stub_logged & (1u << which))
        return;
    via->stub_logged |= (uint16_t)(1u << which);
    LOG_OBJ(via->object, 2, "%s is not modelled", what);
}

// The IRQ line's level: IFR bit 7.
static bool irq_level(void *drv) {
    return (((via_t *)drv)->ifr >> 7) & 1;
}

// Update the interrupt flag register and invoke IRQ callback if aggregate changes
static void update_ifr(via_t *restrict via, uint8_t new_ifr) {
    // Bit 7 of IFR is the aggregate "any-enabled-flag-set" bit: set if any of
    // the source-flag bits (bits 6:0) that are enabled in IER are also set in
    // the candidate IFR value. The `& 0x7F` strips any incoming bit 7 so the
    // aggregate is recomputed from the source flags alone.
    uint8_t flags = new_ifr & 0x7F;
    new_ifr = (flags & via->ier) ? (flags | 0x80) : flags;

    bool changed = ((via->ifr ^ new_ifr) & 0x80) != 0;
    via->ifr = new_ifr;
    if (changed)
        line_notify(&via->irq);
}

// Read the current value of a VIA timer counter (accounting for elapsed time)
static uint16_t read_timer(const via_t *restrict via, int timer) {
    // Never armed: the stored counter is all there is to report.
    if (!via->timers[timer].started)
        return via->timers[timer].counter;

    // Timer is running - calculate current counter value with proper wraparound.
    // The 16-bit counter continuously decrements at VIA clock rate, wrapping from
    // 0x0000 to 0xFFFF. Per R6522 spec: "the counter will continue to decrement"
    // after timeout.
    uint64_t now = scheduler_cpu_cycles(via->scheduler);
    if (now < via->timers[timer].start_timestamp)
        return via->timers[timer].pre_value;
    uint64_t delta = cpu_to_via_cycles(via, now - via->timers[timer].start_timestamp);

    // Both operands are unsigned, so the subtraction wraps mod 2^N and the
    // (uint16_t) cast keeps the low 16 bits — i.e. the correct mod-2^16 counter
    // value even for arbitrarily large `delta`. (e.g., 0 - 100 = 0xFF9C.)
    return (uint16_t)(via->timers[timer].start_value - delta);
}

// Timer 1 drives its PB7 output (ACR modes 2/3) to `level`: publish the new
// port B pin levels to the board, as an ORB/DDRB write does, so the timer
// output is visible.  Only a real change is published -- the pin is a level
// with no write strobe, so re-asserting the level it already has (a one-shot
// restarted while PB7 is still low) is not an event the board can see.
// publish() applies the DDRB bit 7 gate.
static void t1_set_pb7(via_t *restrict via, bool level) {
    if (via->t1_pb7 == level)
        return;
    via->t1_pb7 = level;
    publish(via, PORT_B);
}

// Timer arithmetic (W65C22 data sheet, Figures 2-3 and 2-4, the CMOS second
// source of the R6522): after a T1C-H/T2C-H write the counter reads N from
// half a cycle later, counts down to 0 and sets the interrupt flag as it
// passes to $FFFF, N + 1.5 cycles after the write.  A free-running T1 reads
// $FFFF for one cycle and then the reloaded N, so every following period is
// N + 2 cycles.
enum { ARM_LOAD, ARM_RELOAD };

// Arm a VIA timer with the specified counter value and callback.  `how` is
// ARM_LOAD for a counter write (start half a cycle from now) and ARM_RELOAD
// for a free-run reload at the time-out (start one cycle from now, $FFFF
// until then).  `dequeued` is true when called from the timer's own
// callback: the scheduler unlinks a one-shot event before running it, so
// there is nothing to cancel and the O(n) remove_event() queue scan can be
// skipped on the free-run re-arm path.  Every other caller must pass false.
static void arm_timer(via_t *restrict via, int timer, uint16_t counter, sched_event_t ev, bool dequeued, int how,
                      uint64_t due) {
    // Cancel any existing event
    if (!dequeued)
        remove_event(via->scheduler, ev);

    LOG_OBJ(via->object, 5, "arm_timer: timer=%d counter=0x%04x", timer, counter);

    uint64_t lead = how == ARM_RELOAD ? via_cycles_to_cpu(via, 1) : via_cycles_to_cpu(via, 1) / 2;
    // A free-run reload counts from the time-out itself, `due` (the cycle the
    // timer's event was due at), not from when the sprint that reached it
    // ended: a real 6522's free-run period is exactly N + 2 cycles, and
    // dating each reload from the dispatch added the overshoot to every
    // period (CORE-005).
    uint64_t base = how == ARM_RELOAD ? due : scheduler_cpu_cycles(via->scheduler);
    via->timers[timer].start_value = counter;
    via->timers[timer].counter = counter;
    via->timers[timer].pre_value = how == ARM_RELOAD ? 0xFFFF : counter;
    via->timers[timer].start_timestamp = base + lead;
    via->timers[timer].started = true;

    // The flag is set when the counter passes from 0 to $FFFF: counter + 1
    // cycles after the start.  Promote to uint64_t before the multiply so an
    // exotic int-width host can't sign-overflow the intermediate.
    uint64_t to_flag = lead + via_cycles_to_cpu(via, (uint64_t)counter + 1);
    if (how == ARM_RELOAD)
        scheduler_new_cpu_event_at(via->scheduler, ev, 0, base + to_flag);
    else
        scheduler_new_cpu_event(via->scheduler, ev, 0, to_flag, 0);
}

// Shift register completion callback - fires after 8 clock cycles
// SR mode 4 (shift out free-running at the T2 rate): CB1 changes level
// every N + 2 phi2 cycles for T2's low-order latch N, so one bit goes out
// on CB2 every 2 (N + 2) cycles.
static uint64_t sr_free_run_bit_cycles(via_t *via) {
    return via_cycles_to_cpu(via, 2u * ((via->timers[TIMER_2].latch & 0xFFu) + 2u));
}

// One SR mode 4 bit: SR7 goes out on CB2 and back into bit 0, so the byte
// recirculates; the counter is disabled, so no interrupt flag is set.
static void sr_free_run_bit(void *source, uint64_t data) {
    (void)data;
    via_t *via = (via_t *)source;
    if (((via->acr >> 2) & 7) != 4)
        return;
    uint8_t bit = (uint8_t)(via->sr >> 7);
    via->sr = (uint8_t)((via->sr << 1) | bit);
    LOG_OBJ(via->object, 6, "SR mode 4: bit %u out on CB2 (T2L %u)", bit, via->timers[TIMER_2].latch & 0xFFu);
    pulse_fire(&via->sr_cb2, bit);
    scheduler_new_cpu_event(via->scheduler, via->ev_sr_bit, 0, sr_free_run_bit_cycles(via), 0);
}

static void sr_shift_complete_callback(void *source, uint64_t data) {
    (void)data;
    via_t *via = (via_t *)source;

    // Only complete the shift if still pending (not cancelled by ACR change)
    if (!via->sr_shift_pending) {
        LOG_OBJ(via->object, 5, "sr_shift_complete_callback: shift was cancelled, ignoring");
        return;
    }

    via->sr_shift_pending = false;

    // Deliver the byte to the device on the shift-out side (none: a no-op)
    pulse_fire(&via->sr_out, via->sr_shift_data);

    // Signal shift completion to the ROM.  On the Mac Plus the ROM relies
    // on IFR_SR from this callback (the 80-cycle timer IS the shift
    // completion source) to know the command byte has been sent before
    // switching to mode 3 for the keyboard response.  On the SE/30 the
    // ADB module cancels this callback via via_cancel_pending_shift()
    // before it fires, so IFR_SR is only set by the ADB transceiver's own
    // timing (via_input_sr) and no spurious interrupt occurs.
    update_ifr(via, via->ifr | IFR_SR);
}

// Timer 1's time-out, due at cycle `due`: one-shot and free-running modes.
static void t1_expire(via_t *via, uint64_t due) {
    GS_ASSERT(via->timers[TIMER_1].started);

    LOG_OBJ(via->object, 4, "t1_callback: acr=0x%02x mode=%u latch=0x%04x start_value=0x%04x", via->acr,
            (unsigned)(via->acr >> 6), via->timers[TIMER_1].latch, via->timers[TIMER_1].start_value);
    LOG_OBJ(via->object, 5, "t1_callback: IFR will be set to 0x%02x", (unsigned)(via->ifr | IFR_T1));

    switch (via->acr >> 6) {
    case 0: // One-shot
        // Per R6522 "Timer 1 One-Shot Mode": "When the counter reaches zero,
        // the T1 interrupt flag will be set... At this time the counter will
        // continue to decrement at system clock rate.  This allows the system
        // processor to read the contents of the counter to determine the time
        // since interrupt."  So leave start_timestamp standing and let
        // read_timer keep deriving the wrapped value -- exactly what T2 does
        // below.  Scheduling no follow-up event is what stops the flag being
        // set a second time, as the same passage requires.  This used to zero
        // start_timestamp and freeze counter at 0xFFFF, which short-circuited
        // read_timer and returned that constant forever, defeating the one use
        // the datasheet names for the running counter.
        break;
    case 1: // Free‑run
        arm_timer(via, TIMER_1, via->timers[TIMER_1].latch, via->ev_t1, true, ARM_RELOAD, due);
        break;
    case 2: // One-shot w/ PB7 output
        t1_set_pb7(via, true); // PB7 is set high when the timer expires
        break;
    case 3: // Free‑run w/ PB7 output
        arm_timer(via, TIMER_1, via->timers[TIMER_1].latch, via->ev_t1, true, ARM_RELOAD, due);
        t1_set_pb7(via, !via->t1_pb7); // PB7 toggles on each timeout
        break;
    default:
        GS_ASSERT(0);
    }

    update_ifr(via, via->ifr | IFR_T1);
}

// Timer 1 timeout callback: the time-out at the cycle its event was due at.
static void t1_callback(void *source, uint64_t data) {
    (void)data;
    via_t *via = (via_t *)source;
    t1_expire(via, scheduler_event_deadline(via->scheduler));
}

// Timer 2's time-out: one-shot interval timing.
static void t2_expire(via_t *via) {
    GS_ASSERT(via->timers[TIMER_2].started);

    LOG_OBJ(via->object, 5, "t2_callback: IFR will be set to 0x%02x", (unsigned)(via->ifr | IFR_T2));
    LOG_OBJ(via->object, 4, "t2_callback: timer2 expired latch=0x%04x", via->timers[TIMER_2].latch);

    // Per R6522 spec: "After timing out, the counter will continue to decrement.
    // However, setting of the interrupt flag is disabled after initial time-out
    // so that it will not be set by the counter decrementing again through zero."
    //
    // The timer is NOT stopped -- it keeps running.  What prevents the flag
    // being set again is that this callback schedules no follow-up event, so
    // nothing fires when the counter wraps through zero a second time.

    update_ifr(via, via->ifr | IFR_T2);
}

// Timer 2 timeout callback.
static void t2_callback(void *source, uint64_t data) {
    (void)data;
    t2_expire((via_t *)source);
}

// A guest access lands between a timer's due cycle and the end of the sprint
// that reaches it (an event fires when that sprint ends): the time-out has
// happened, and the access must see it -- a flag the guest clears must have
// been set first.  The LOS ProFile driver kills Timer 2 by loading 0 and then
// clearing its IFR bit, counting on the zeroed one-shot to have expired
// before the (E-synchronized, two E later) clearing write; delivered after
// the write, the expiry left a flag nothing cleared.  So each access first
// runs every time-out already due, dated from its own due cycle (CORE-005).
static void catch_up_timers(via_t *via) {
    uint64_t now = scheduler_cpu_cycles(via->scheduler);
    uint64_t due;
    // Timer 1 free-running may come due again: each reload is one period on
    while (scheduler_event_due(via->scheduler, via->ev_t1, &due) && due <= now) {
        remove_event(via->scheduler, via->ev_t1);
        t1_expire(via, due);
    }
    if (scheduler_event_due(via->scheduler, via->ev_t2, &due) && due <= now) {
        remove_event(via->scheduler, via->ev_t2);
        t2_expire(via);
    }
}

// Write to Timer 1 counter high byte - starts the timer
// (the T1 interrupt flag is cleared by the caller, the T1C-H write case)
static void set_t1c_high(via_t *restrict via, uint8_t value) {
    // Update the latch value for T1C-H
    via->timers[TIMER_1].latch = (via->timers[TIMER_1].latch & 0x00FF) | (value << 8);

    // In both PB7 modes the output goes low when the counter is loaded
    if (via->acr & 0x80)
        t1_set_pb7(via, false);
    arm_timer(via, TIMER_1, via->timers[TIMER_1].latch, via->ev_t1, false, ARM_LOAD, 0);
}

// Write to Timer 2 counter high byte - starts the timer
static void set_t2c_high(via_t *restrict via, uint8_t value) {
    // Timer 2: write to T2C-H loads high byte into counter and transfers latch low to counter low
    via->timers[TIMER_2].latch = (via->timers[TIMER_2].latch & 0x00FF) | (value << 8);
    uint16_t counter_value = via->timers[TIMER_2].latch;

    update_ifr(via, via->ifr & ~IFR_T2);

    if ((via->acr & 0x20) == 0) { // one-shot interval timer
        arm_timer(via, TIMER_2, counter_value, via->ev_t2, false, ARM_LOAD, 0);
    } else { // pulse counting timer
        log_stub_mode(via, STUB_T2_PULSE, "T2 pulse counting");
        // Pulse counting is not modelled: hold the loaded count.  Drop any arm
        // left over from interval mode, or read_timer keeps decrementing from
        // that stale start point (and t2_callback would still fire).
        remove_event(via->scheduler, via->ev_t2);
        via->timers[TIMER_2].started = false;
        via->timers[TIMER_2].counter = counter_value;
    }
}

// True when ACR enables input latching for `port` -- bit 0 is PA, bit 1 is PB
// (R6522 Figure 14).  With it set, the input register holds the levels sampled
// at the CA1/CB1 active edge instead of tracking the pins live.
static bool port_latch_enabled(const via_t *restrict via, int port) {
    return (via->acr & (port ? 0x02u : 0x01u)) != 0;
}

// IFR control-line flags an ORA/ORB access clears for `port`.
// CA1/CB1 always clear.  CA2/CB2 clear too, EXCEPT when the PCR selects one of
// the two "independent interrupt input" modes (field 001 / 011): R6522 Figure
// 29 note -- "if the CA2/CB2 control in the PCR is selected as 'independent'
// interrupt input, then reading or writing the output register ORA/ORB will NOT
// clear the flag bit.  Instead, the bit must be cleared by writing into the
// IFR."  The output modes (field >= 100) clear normally; nothing drives an edge
// onto a pin the VIA itself is driving.
static uint8_t port_access_ifr_clear_mask(const via_t *restrict via, int port) {
    uint8_t mask = port ? IFR_CB1 : IFR_CA1;
    uint8_t mode = (via->pcr >> (port ? 5 : 1)) & 0x07;
    bool independent = mode < 4 && (mode & 0x01); // fields 001 and 011
    if (!independent)
        mask |= port ? IFR_CB2 : IFR_CA2;
    return mask;
}

// Read from a VIA port combining output and input based on data direction.
// Output pins read back the output register on both ports -- the IRA/IRB
// distinction the datasheet draws is about pin loading, which we do not model,
// so the programmed level is what both report.  Input pins read the live pin
// levels, or the latched sample when ACR enables latching for this port.
static uint8_t read_port(via_t *restrict via, int port, bool peek) {
    if (!peek)
        update_ifr(via, via->ifr & (uint8_t)~port_access_ifr_clear_mask(via, port));

    uint8_t inputs = port_latch_enabled(via, port) ? via->ports[port].latched : via->ports[port].input;
    return (port_output(via, port) & via->ports[port].direction) | (inputs & ~via->ports[port].direction);
}

// ============================================================================
// Memory Interface
// ============================================================================

// True when a register access gets the generic "Read/Write register" log
// line.  The timer counters are excluded on both paths: their cases log a
// richer line of their own (latch and running state).
static inline bool generic_reg_log(unsigned rs) {
    return rs != T1C_L && rs != T1C_H && rs != T2C_L && rs != T2C_H;
}

// A register read by RS3..RS0: the guest's, or an inspection's (`peek`),
// which reports the same value but clears no IFR flag and pulses no
// handshake.
uint8_t via_reg_read(via_t *via, unsigned rs, bool peek) {
    uint8_t ret = 0;
    rs &= 15; // four select pins
    if (!peek)
        catch_up_timers(via); // the time-outs already due, first

    switch (rs) {
    case ORB_IRB:
        ret = read_port(via, PORT_B, peek);
        break;

    case ORA_IRA:
        // Register 1: Read Port A WITH handshake — clears the CA1 flag, and CA2
        // unless the PCR selects an independent input (port_access_ifr_clear_mask).
        // The handshaked access pulses CA2/PSTRB, so a hooked device advances to
        // the next byte and drives it onto the input pins.
        // An inspection shows the pins as they stand, without the pulse.
        if (!peek)
            via->ports[PORT_A].input = via->strobed.ops->read(via->strobed.peer, true, via->ports[PORT_A].input);
        ret = read_port(via, PORT_A, peek);
        break;

    case DDRB:
        ret = via->ports[PORT_B].direction;
        break;

    case DDRA:
        ret = via->ports[PORT_A].direction;
        break;

    case T1C_L:
        if (!peek)
            update_ifr(via, via->ifr & ~IFR_T1); // interrupt flag cleared by reading T1C-L
        ret = (uint8_t)read_timer(via, TIMER_1);
        LOG_OBJ(via->object, 5, "Read register T1C_L=0x%02x (%s)", ret,
                via->timers[TIMER_1].started ? "counting" : "stopped");
        break;

    case T1C_H:
        ret = (uint8_t)(read_timer(via, TIMER_1) >> 8);
        LOG_OBJ(via->object, 5, "Read register T1C_H=0x%02x (%s)", ret,
                via->timers[TIMER_1].started ? "counting" : "stopped");
        break;

    case T1L_L:
        // Read low byte of Timer 1 latch
        ret = (uint8_t)(via->timers[TIMER_1].latch);
        break;

    case T1L_H:
        // Read high byte of Timer 1 latch
        ret = (uint8_t)(via->timers[TIMER_1].latch >> 8);
        break;

    case T2C_L:
        if (!peek)
            update_ifr(via, via->ifr & ~IFR_T2);
        ret = (uint8_t)read_timer(via, TIMER_2);
        LOG_OBJ(via->object, 5, "Read register T2C_L=0x%02x (%s)", ret,
                via->timers[TIMER_2].started ? "counting" : "stopped");
        break;

    case T2C_H:
        ret = (uint8_t)(read_timer(via, TIMER_2) >> 8);
        LOG_OBJ(via->object, 5, "Read register T2C_H=0x%02x (%s)", ret,
                via->timers[TIMER_2].started ? "counting" : "stopped");
        break;

    case SR:
        if (!peek)
            update_ifr(via, via->ifr & ~IFR_SR);
        ret = via->sr;
        break;

    case ACR:
        ret = via->acr;
        break;

    case PCR:
        ret = via->pcr;
        break;

    case IFR:
        ret = via->ifr;
        break;

    case IER:
        // R6522: IER bit 7 always reads as 1.  On a write, bit 7 instead
        // selects set (1) or clear (0) for the other bits -- so a guest that
        // read-modify-writes IER sets bits, it cannot clear them that way.
        ret = via->ier | 0x80;
        break;

    case ORA:
        // Register 15: Read Port A WITHOUT handshake — no flag clearing.  No
        // CA2/PSTRB pulse, so a hooked device presents a level byte (e.g. the
        // ProFile state byte) without advancing.
        if (!peek)
            via->ports[PORT_A].input = via->strobed.ops->read(via->strobed.peer, false, via->ports[PORT_A].input);
        // Like register 1, minus the handshake: input latching (ACR bit 0)
        // applies to both
        ret = read_port(via, PORT_A, true);
        break;
    default:
        GS_ASSERT(0);
        ret = 0;
        break;
    }

    if (generic_reg_log(rs))
        LOG_OBJ(via->object, 5, "Read register %s=0x%02x", via_reg_names[rs], ret);

    return ret;
}

// A register write by RS3..RS0.
void via_reg_write(via_t *via, unsigned rs, uint8_t value) {
    rs &= 15; // four select pins
    catch_up_timers(via); // the time-outs already due, first

    switch (rs) {
    case ORB_IRB:
        via->ports[PORT_B].output = value;
        publish(via, PORT_B);
        update_ifr(via, via->ifr & (uint8_t)~port_access_ifr_clear_mask(via, PORT_B));
        break;

    case DDRB:
        via->ports[PORT_B].direction = value;
        publish(via, PORT_B);
        break;

    case DDRA:
        via->ports[PORT_A].direction = value;
        publish(via, PORT_A);
        break;

    case T1C_L: {
        uint16_t old_latch = via->timers[TIMER_1].latch;
        via->timers[TIMER_1].latch = (old_latch & 0xFF00) | value;
        LOG_OBJ(via->object, 5, "Write register T1C_L=0x%02x (latch 0x%04x->0x%04x, %s)", value, old_latch,
                via->timers[TIMER_1].latch, via->timers[TIMER_1].started ? "counting" : "stopped");
        break;
    }

    case T1C_H: {
        uint16_t old_latch = via->timers[TIMER_1].latch;
        bool was_counting = via->timers[TIMER_1].started;
        update_ifr(via, via->ifr & ~IFR_T1); // interrupt flag cleared by writing T1C-H
        set_t1c_high(via, value);
        LOG_OBJ(via->object, 5, "Write register T1C_H=0x%02x (latch 0x%04x->0x%04x, %s->counting)", value, old_latch,
                via->timers[TIMER_1].latch, was_counting ? "counting" : "stopped");
        break;
    }

    case T1L_L:
        via->timers[TIMER_1].latch = (via->timers[TIMER_1].latch & 0xFF00) | (value & 0xFF);
        break;

    case T1L_H:
        via->timers[TIMER_1].latch = (via->timers[TIMER_1].latch & 0xFF) | (value << 8);
        // R6522 "Timer 1 Free-Run Mode": "The interrupt flag can be cleared by
        // writing T1C-H or T1L-H, by reading T1C-L, or by writing directly
        // into the flag" -- the acknowledge of the free-run reload idiom
        update_ifr(via, via->ifr & ~IFR_T1);
        break;

    case T2C_L: {
        uint16_t old_latch = via->timers[TIMER_2].latch;
        via->timers[TIMER_2].latch = (old_latch & 0xFF00) | (value & 0xFF);
        LOG_OBJ(via->object, 5, "Write register T2C_L=0x%02x (latch 0x%04x->0x%04x, %s)", value, old_latch,
                via->timers[TIMER_2].latch, via->timers[TIMER_2].started ? "counting" : "stopped");
        break;
    }

    case T2C_H: {
        uint16_t old_latch = via->timers[TIMER_2].latch;
        bool was_counting = via->timers[TIMER_2].started;
        set_t2c_high(via, value);
        LOG_OBJ(via->object, 5, "Write register T2C_H=0x%02x (latch 0x%04x->0x%04x, %s->counting)", value, old_latch,
                via->timers[TIMER_2].latch, was_counting ? "counting" : "stopped");
        break;
    }

    case SR:
        via->sr = value;
        update_ifr(via, via->ifr & ~IFR_SR);
        if (((via->acr >> 2) & 7) == 4) {
            // Mode 4 recirculates whatever the register holds: the free-running
            // bit clock takes the new byte at its next shift
            LOG_OBJ(via->object, 5, "via SR write: value=0x%02x (free-running shift out)", value);
        } else if (via->acr & 0x10) { // shift out (bit 4 set means output mode)
            LOG_OBJ(via->object, 5, "via SR write: value=0x%02x (shift out, mode=%u)", value, (via->acr >> 2) & 7);
            // Store data and mark shift as pending - don't deliver until complete
            via->sr_shift_data = value;
            via->sr_shift_pending = true;
            // Cancel any existing shift event and schedule new one
            remove_event(via->scheduler, via->ev_sr);
            // 8 VIA clock cycles (= 80 CPU cycles) for internal clock modes;
            // external-clock modes complete when the device drives CB1.
            //
            // Mode 7 with no shift-out device registered: nothing here models
            // the CB1 clock, so the byte stays pending until the peripheral
            // that owns CB1 completes it through via_input_sr() -- on the
            // VIA-transceiver ADB machines (SE/30, IIcx, IIci, Q700) that is
            // adb.c's shift_complete event, timed from the port-B CMD write.
            // The fallback timer used to be scheduled here as well and relied
            // on adb.c cancelling it at that CMD write; but the ROM writes SR
            // ~120 CPU cycles before port B, and 8 VIA cycles is ~160, so on
            // the wrong E-clock phase the timer fired first, IFR_SR was set
            // before the command was even started, and the ROM took the
            // command byte's echo as the reply's first data byte (issue #122:
            // a $3C "Talk R0" byte read as button-down).  A machine with a
            // device on the shift-out side (the Plus keyboard, Egret, Cuda)
            // keeps the timer: for those the timer IS the external clock.
            if (((via->acr >> 2) & 7) == 7 && !pulse_connected(&via->sr_out))
                LOG_OBJ(via->object, 6,
                        "via SR write: mode 7 with no shift-out device; completion waits for via_input_sr");
            else
                scheduler_new_cpu_event(via->scheduler, via->ev_sr, 0, via_cycles_to_cpu(via, 8), 0);
        } else {
            LOG_OBJ(via->object, 6, "via SR write: value=0x%02x (shift in mode, not sent)", value);
        }
        break;

    case ACR: {
        uint8_t old_sr_mode = (via->acr >> 2) & 7;
        uint8_t new_sr_mode = (value >> 2) & 7;
        bool pb7_mode_changed = ((via->acr ^ value) & 0x80) != 0;

        via->acr = value;
        static const char *const sr_stub[8] = {[1] = "SR mode 1 (shift in under T2)",
                                               [2] = "SR mode 2 (shift in under phi2)",
                                               [5] = "SR mode 5 (shift out under T2)",
                                               [6] = "SR mode 6 (shift out under phi2)"};
        if (sr_stub[new_sr_mode])
            log_stub_mode(via, new_sr_mode, sr_stub[new_sr_mode]);
        // ACR bit 7 hands PB7 between ORB bit 7 and Timer 1's output
        if (pb7_mode_changed)
            publish(via, PORT_B);

        // Mode 4's bit clock runs while the ACR selects it
        if (new_sr_mode == 4 && old_sr_mode != 4)
            scheduler_new_cpu_event(via->scheduler, via->ev_sr_bit, 0, sr_free_run_bit_cycles(via), 0);
        else if (new_sr_mode != 4 && old_sr_mode == 4) {
            remove_event(via->scheduler, via->ev_sr_bit);
            pulse_fire(&via->sr_cb2, VIA_SR_CB2_STOP); // the bit clock stops
        }

        // If shift register mode changed and we had a pending shift, cancel it
        if (old_sr_mode != new_sr_mode && via->sr_shift_pending) {
            LOG_OBJ(via->object, 2, "via ACR write: SR mode changed %u->%u, cancelling pending shift", old_sr_mode,
                    new_sr_mode);
            via->sr_shift_pending = false;
            remove_event(via->scheduler, via->ev_sr);
        }
        break;
    }

    case PCR:
        via->pcr = value;
        if ((value >> 1 & 7) >= 4)
            log_stub_mode(via, STUB_CA2_OUT, "CA2 output mode");
        if ((value >> 5 & 7) >= 4)
            log_stub_mode(via, STUB_CB2_OUT, "CB2 output mode");
        break;

    case IFR:
        update_ifr(via, via->ifr & ~value & 0x7f);
        break;

    case IER: {
        // if bit 7 is 0 - 1s will clear bits
        // if bit 7 is 1 - 1s will set bits
        // Bit 7 of the written value is the set/clear selector, not data:
        // R6522 Figure 30 -- "if bit 7 of the data placed on the system data
        // bus during this write operation is a 0, each 1 in bits 6 through 0
        // clears the corresponding bit... Selected bits in the IER can be set
        // by writing to the IER with bit 7 in the data word set to a 1."  It
        // is not storage; the register always reads back with bit 7 as 1 (see
        // the IER read case above), so mask it out of what is stored.  Leaving
        // it in did not change interrupt behaviour -- update_ifr masks flags to
        // 0x7F -- but via_get_ier() exposed the polluted value, which is what
        // machine.via1.ier prints.
        via->ier = via_setclr(via->ier, value, 0x7F);
        update_ifr(via, via->ifr);
        break;
    }

    case ORA_IRA:
        // Register 1: Write Port A WITH handshake — clears the CA1 flag, and CA2
        // unless the PCR selects an independent input (port_access_ifr_clear_mask).
        // Handshaked access pulses CA2/PSTRB → a hooked device latches the byte.
        via->ports[PORT_A].output = value;
        publish(via, PORT_A);
        via->strobed.ops->write(via->strobed.peer, value, true);
        update_ifr(via, via->ifr & (uint8_t)~port_access_ifr_clear_mask(via, PORT_A));
        break;

    case ORA:
        // Register 15: Write Port A WITHOUT handshake — no flag clearing, no PSTRB.
        via->ports[PORT_A].output = value;
        publish(via, PORT_A);
        via->strobed.ops->write(via->strobed.peer, value, false);
        break;

    default:
        GS_ASSERT(0);
    }

    if (generic_reg_log(rs))
        LOG_OBJ(via->object, 5, "Write register %s=0x%02x", via_reg_names[rs], value);
}

// The register port's entries (reg_port.h): one-jump adapters, since the
// typed functions take a via_t.
static uint8_t via_port_read(void *chip, unsigned reg, bool peek) {
    return via_reg_read((via_t *)chip, reg, peek);
}
static void via_port_write(void *chip, unsigned reg, uint8_t value) {
    via_reg_write((via_t *)chip, reg, value);
}
const reg_port8_t via_reg_port = {.read = via_port_read, .write = via_port_write};

// ============================================================================
// Lifecycle: Constructor
// ============================================================================

// Bus /RESET: the VIA is on every Macintosh board's reset net.
//
// R6522 datasheet, "RESET (!RES)": "Reset (!RES) clears all internal registers
// (except T1 and T2 counters and latches, and the Shift Register (SR)).  In
// the !RES condition, all peripheral interface lines (PA and PB) are placed in
// the input state.  Also, the Timers (T1 and T2), SR and interrupt logic are
// disabled from operation."
//
// So: the direction, output, control and interrupt registers clear; the timer
// counters, timer latches and SR keep their values but stop running; and the
// armed scheduler events go with "disabled from operation".
//
// What is NOT cleared, and why: ports[].input and ports[].ctrl hold what the
// BOARD is driving onto the pins.  A reset of this chip does not change what
// a peripheral outside it is asserting, and modelling it as if it did would
// invent edges on the next via_input_c.
//
// Before this existed there was no via_reset at all -- the IER, IFR, ACR, PCR,
// timers and armed events survived every reset path, so a warm restart could
// take an interrupt for a source the new OS had not installed a handler for.
void via_reset(via_t *restrict via) {
    if (!via)
        return;

    // "Timers and SR disabled from operation": stop them, keeping the counter
    // values the datasheet says survive.  Freeze the live value first, since
    // read_timer derives it from the arm timestamp while the timer runs.
    for (int t = 0; t < 2; t++) {
        via->timers[t].counter = read_timer(via, t);
        via->timers[t].started = false;
    }
    // remove_event, NOT scheduler_forget_source: this is a LIVE device that
    // arms its timers again afterwards, and the primitive also drops the
    // event-TYPE registrations, so the next arm trips
    // scheduler_new_cpu_event's "event type not registered" assert.  Exactly
    // the trap that function's own header warns about -- and walking into it
    // is what broke suite-iicx, suite-iici and suite-iifx on the first run of
    // this change.
    remove_event(via->scheduler, via->ev_t1);
    remove_event(via->scheduler, via->ev_t2);
    remove_event(via->scheduler, via->ev_sr);
    remove_event(via->scheduler, via->ev_sr_bit);
    via->sr_shift_pending = false;

    // "Clears all internal registers", except the three named above.
    via->ports[PORT_A].direction = 0; // PA to the input state
    via->ports[PORT_B].direction = 0; // PB likewise
    via->ports[PORT_A].output = 0;
    via->ports[PORT_B].output = 0;
    via->t1_pb7 = false;
    via->ports[PORT_A].latched = 0;
    via->ports[PORT_B].latched = 0;
    via->acr = 0;
    via->pcr = 0;
    via->ier = 0;

    // The IFR last, through update_ifr, so the aggregate bit is recomputed and
    // the IRQ line is dropped if it was asserted.
    update_ifr(via, 0);

    // DELIBERATELY NOT re-publishing the ports here.  With every direction bit
    // clear the VIA drives nothing, but the callback's contract is
    // `output & direction` -- a value, with no way to say "not driving".
    // Publishing 0 would tell the board every line went LOW, and most of
    // these are active-low: VIA2 port A carries the NuBus slot /NMRQ lines on
    // the II family, so a reset would assert every slot interrupt at once.
    // (Measured: doing it breaks suite-iicx.  It is the mirror of the bug
    // via_init's comment describes, where the control lines came up at 0 and
    // an active-low input read that as ASSERTED.)
    //
    // Leaving the board's picture alone until the guest programs the VIA
    // again is the least-wrong model available, and matches the pull-ups:
    // nothing is driving, so the lines sit high, which is what the board
    // already believes.

    LOG_OBJ(via->object, 2, "via_reset: registers cleared, timers stopped (counters kept)");
}

// The checkpointed plain-data prefix, up to the first host pointer
CHECKPOINT_PREFIX(via_t, scheduler);

// Initialize a new VIA instance with callbacks and optional checkpoint restoration
// The strobed port's unconnected default: the pins read as they stand and a
// write goes nowhere.
static uint8_t strobed_none_read(void *peer, bool handshake, uint8_t pins) {
    (void)peer;
    (void)handshake;
    return pins;
}
static void strobed_none_write(void *peer, uint8_t value, bool handshake) {
    (void)peer;
    (void)value;
    (void)handshake;
}
static const via_strobed_port_ops_t strobed_none = {.read = strobed_none_read, .write = strobed_none_write};

via_t *via_init(struct object *node, struct scheduler *scheduler, uint8_t freq_factor, const char *name) {
    via_t *via = (via_t *)malloc(sizeof(via_t));
    if (via == NULL)
        return NULL;

    memset(via, 0, sizeof(via_t));

    via->scheduler = scheduler;
    via->freq_factor = freq_factor ? freq_factor : DEFAULT_FREQ_FACTOR;
    via->ff_num = 1; // legacy integer-divisor arithmetic unless
    via->ff_den = via->freq_factor; // via_set_exact_clock() installs a rational

    // Every connection starts unconnected (a no-op); the board connects them
    via->irq = (line_t){.compute = irq_level, .drv = via};
    via->strobed = (via_strobed_port_t){.ops = &strobed_none};
    for (int p = 0; p < 2; p++) {
        for (int b = 0; b < 8; b++)
            via->pin_rx[p][b] = (via_pin_rx_t){.via = via, .port = (uint8_t)p, .pin = (uint8_t)b};
        for (int c = 0; c < 2; c++)
            via->ctl_rx[p][c] = (via_pin_rx_t){.via = via, .port = (uint8_t)p, .pin = (uint8_t)c};
    }

    // Both ports idle high, and so do all four control lines.  This is the
    // 6522 at power-on with the pull-ups every Macintosh board fits: nothing
    // is asserting.  It used to be 0xF7 on port A -- the Plus's SCC W/REQ line
    // held low before the SCC leaves reset -- which made one machine's boot
    // condition the family default, and every II-family machine then had to
    // raise VIA2 PA3 back up because there the same pin is a NuBus slot
    // /NMRQ: leaving it low meant slot $C asserted an interrupt forever.
    // compact.c now drives its own W/REQ line.
    //
    // The four CONTROL lines had the mirror-image bug: they came up at 0,
    // which for an active-low input reads as ASSERTED, so the SE/30, IIcx, IIx
    // and AV each parked CA1/CA2/CB2 high by hand at init.  They idle high on
    // the pull-ups and the first assertion is a falling edge, so starting them
    // high is the faithful model and deletes all four workarounds.
    //
    // It is a behaviour change: the first falling edge now lands where it
    // should instead of one transition late, which moves two capture windows
    // -- suite-iicx/iicx-gc-beep 5427 -> 5423 frames and suite-plus/plus-beep
    // 15432 -> 15116.  Both goldens were re-cut, having been listened to
    // against the originals first: the waveform is the same beep, earlier in
    // the window.
    via->ports[0].input = 0xFF;
    via->ports[1].input = 0xFF;
    via->ports[0].ctrl[0] = 1; // CA1
    via->ports[0].ctrl[1] = 1; // CA2
    via->ports[1].ctrl[0] = 1; // CB1
    via->ports[1].ctrl[1] = 1; // CB2

    // Its events: a checkpoint names them by the VIA's object (via1, via2)
    via->ev_t1 = scheduler_new_event_type(scheduler, via, "t1", &t1_callback);
    via->ev_t2 = scheduler_new_event_type(scheduler, via, "t2", &t2_callback);
    via->ev_sr = scheduler_new_event_type(scheduler, via, "sr", &sr_shift_complete_callback);
    via->ev_sr_bit = scheduler_new_event_type(scheduler, via, "sr_bit", &sr_free_run_bit);

    // Object-tree binding — instance_data is the via_t itself; ports are
    // attached as named children of one class (via_port_class) -- the VIA
    // identity comes from the object's instance_data, the port from its name.
    via->object = object_claim(node, &via_class, via, name ? name : "via", machine_object());
    if (via->object) {
        object_set_order(via->object, OBJ_ORDER_VIA); // via1/via2 tiebreak on attach order
        via->port_a_object = object_new(&via_port_class, via, "port_a");
        if (via->port_a_object)
            object_attach(via->object, via->port_a_object);
        via->port_b_object = object_new(&via_port_class, via, "port_b");
        if (via->port_b_object)
            object_attach(via->object, via->port_b_object);
    }

    return via;
}

// Load the VIA's saved state over it as built: its registers and the level
// each port last published.  Nothing is driven.
void via_load(via_t *via, checkpoint_t *checkpoint) {
    checkpoint_load_prefix(checkpoint, via, via_t);
    // The level each port last published: the driver's state, restored
    // without calling the receiver (port8_restore).
    for (int p = 0; p < 2; p++) {
        uint8_t seen = 0, known = 0;
        system_read_checkpoint_data(checkpoint, &seen, sizeof seen);
        system_read_checkpoint_data(checkpoint, &known, sizeof known);
        port8_restore(&via->out[p], seen, known != 0);
    }

    // IFR bit 7 (the IRQ line, computed from it) is as saved: nothing is
    // recomputed and the interrupt's receiver is not called.

    // The outputs are not re-driven: each receiver of the ports latches the
    // levels it acts on in its own block.
    LOG_OBJ(via->object, 2, "via_load: restored from checkpoint IFR=0x%02x", (unsigned)via->ifr);
}

// ============================================================================
// Accessors
// ============================================================================

// === Read-only views for the object model ===================================

uint8_t via_get_ifr(const via_t *via) {
    return via ? via->ifr : 0;
}
uint8_t via_get_ier(const via_t *via) {
    return via ? via->ier : 0;
}
uint8_t via_get_acr(const via_t *via) {
    return via ? via->acr : 0;
}
uint8_t via_get_pcr(const via_t *via) {
    return via ? via->pcr : 0;
}
uint8_t via_get_sr(const via_t *via) {
    return via ? via->sr : 0;
}
uint8_t via_port_output(const via_t *via, unsigned which) {
    return (via && which < 2) ? via->ports[which].output : 0;
}
uint8_t via_port_input(const via_t *via, unsigned which) {
    return (via && which < 2) ? via->ports[which].input : 0;
}
uint8_t via_port_direction(const via_t *via, unsigned which) {
    return (via && which < 2) ? via->ports[which].direction : 0;
}
// Live timer counter, for the object model.  These used to return
// timers[].counter, which arm_timer sets to the START value and never updates
// while the timer runs -- so a caller saw the reload value, not the count.
uint16_t via_timer_counter(const via_t *via, unsigned which) {
    return (via && which < 2) ? read_timer(via, (int)which) : 0;
}
uint16_t via_timer_latch(const via_t *via, unsigned which) {
    return (via && which < 2) ? via->timers[which].latch : 0;
}
uint8_t via_get_freq_factor(const via_t *via) {
    return via ? via->freq_factor : 0;
}

// Install the exact-rational φ2 derivation for a CPU clock that is not an
// integer multiple of 783,360 Hz.  Reduces 783360/cpu_hz by gcd so the
// split-division conversion keeps every intermediate inside 64 bits.
void via_set_exact_clock(via_t *via, uint32_t cpu_hz) {
    if (!via || !cpu_hz)
        return;
    uint32_t a = VIA_PHI2_HZ, b = cpu_hz;
    while (b) {
        uint32_t t = a % b;
        a = b;
        b = t;
    }
    via->ff_num = VIA_PHI2_HZ / a;
    via->ff_den = cpu_hz / a;
}

// ============================================================================
// Lifecycle: Destructor
// ============================================================================

// Free resources associated with a VIA instance
void via_delete(via_t *via) {
    if (!via)
        return;
    LOG_OBJ(via->object, 2, "via_delete: freeing via");
    // Drop everything the scheduler still holds for this object before any
    // of it is torn down.
    scheduler_forget_source(via->scheduler, via);

    object_destroy(&via->port_b_object);
    object_destroy(&via->port_a_object);
    object_destroy(&via->object);
    free(via);
}

// ============================================================================
// Lifecycle: Checkpointing
// ============================================================================

// Save VIA state to a checkpoint
void via_checkpoint(via_t *restrict via, checkpoint_t *checkpoint) {
    if (!via || !checkpoint)
        return;
    checkpoint_save_prefix(checkpoint, via, via_t);
    for (int p = 0; p < 2; p++) {
        uint8_t known = via->out[p].known ? 1 : 0;
        system_write_checkpoint_data(checkpoint, &via->out[p].seen, sizeof via->out[p].seen);
        system_write_checkpoint_data(checkpoint, &known, sizeof known);
    }
}

// ============================================================================
// Operations (Public API)
// ============================================================================

// === Connections (line.h) ===================================================

port8_t *via_port(via_t *via, unsigned port) {
    GS_ASSERT(port < 2);
    return &via->out[port];
}

line_t *via_irq(via_t *via) {
    return &via->irq;
}

pulse_t *via_sr_out(via_t *via) {
    return &via->sr_out;
}

pulse_t *via_sr_cb2(via_t *via) {
    return &via->sr_cb2;
}

via_strobed_port_t *via_strobed_port(via_t *via) {
    return &via->strobed;
}

void *via_pin(via_t *via, int port, int pin) {
    GS_ASSERT(port >= 0 && port < 2 && pin >= 0 && pin < 8);
    return &via->pin_rx[port][pin];
}

void *via_ctl(via_t *via, int port, int c) {
    GS_ASSERT(port >= 0 && port < 2 && (c == 0 || c == 1));
    return &via->ctl_rx[port][c];
}

void via_pin_in(void *rx, bool level) {
    via_pin_rx_t *r = rx;
    via_input(r->via, r->port, r->pin, level);
}

void via_ctl_in(void *rx, bool level) {
    via_pin_rx_t *r = rx;
    via_input_c(r->via, r->port, r->pin, level);
}

void via_ctl_in_low(void *rx, bool level) {
    via_pin_rx_t *r = rx;
    via_input_c(r->via, r->port, r->pin, !level);
}

void via_ctl_pulse_in(void *rx, uint32_t word) {
    via_pin_rx_t *r = rx;
    (void)word;
    via_pulse_c(r->via, r->port, r->pin);
}

void via_sr_in(void *rx, uint32_t byte) {
    via_input_sr((via_t *)rx, (uint8_t)byte);
}

// The shift-register link (via.h): the VIA's side
static void link_shift_in(void *peer, uint8_t byte) {
    via_input_sr(peer, byte);
}
static uint8_t link_read_sr(void *peer) {
    return via_read_sr(peer);
}
static void link_cancel_shift(void *peer) {
    via_cancel_pending_shift(peer);
}
const via_sr_link_ops_t via_sr_link_ops = {
    .shift_in = link_shift_in, .read_sr = link_read_sr, .cancel_shift = link_cancel_shift};

// Read the current shift register value
uint8_t via_read_sr(via_t *via) {
    return via->sr;
}

// Cancel any pending shift-out completion callback and clear the pending flag.
// Called by the ADB module when it reads VIA SR directly at CMD/Listen
// transitions, so the generic 80-cycle timer does not fire a spurious IFR_SR.
void via_cancel_pending_shift(via_t *via) {
    if (via->sr_shift_pending) {
        via->sr_shift_pending = false;
        remove_event(via->scheduler, via->ev_sr);
    }
}

// Set an input pin value on a VIA port
void via_input(via_t *restrict via, int port, int pin, bool value) {
    GS_ASSERT(port >= 0 && port < 2);
    GS_ASSERT(pin >= 0 && pin < 8);

    if (value)
        via->ports[port].input |= 1 << pin;
    else
        via->ports[port].input &= ~(1 << pin);
}

// Shift a byte into the VIA shift register, or signal shift-out completion.
// Called by external devices (keyboard, ADB transceiver) to deliver a byte
// (mode 3: shift-in under external clock) or to signal that the external
// device has finished clocking all 8 bits of a shift-out (mode 7: shift-out
// under external clock; `byte` is then ignored).  On real 6522 hardware,
// CB1 edges from the external device set IFR_SR after 8 clocks regardless of
// shift direction.
void via_input_sr(via_t *restrict via, uint8_t byte) {
    uint8_t sr_mode = (via->acr >> 2) & 7;

    if (sr_mode == 7) {
        // Mode 7: shift out under external clock.  The ADB transceiver (or
        // other external device) has finished clocking all 8 bits via CB1.
        // On real hardware this sets IFR_SR.
        //
        // If a shift-out is still pending, this external clock burst IS its
        // completion — deliver the byte now and drop the fallback timer.
        // Setting IFR_SR without delivering would tell the guest its byte
        // went out while the device never saw it, and the guest's next SR
        // write would overwrite the undelivered byte.  The Cuda's idle
        // acknowledge racing the host's first command byte did exactly that
        // on the Centris 660AV, silently eating the packet-type byte and
        // desynchronising the transport for the rest of the boot.
        if (via->sr_shift_pending) {
            via->sr_shift_pending = false;
            remove_event(via->scheduler, via->ev_sr);
            LOG_OBJ(via->object, 6, "via_input_sr: mode 7 completes pending shift-out 0x%02x", via->sr_shift_data);
            pulse_fire(&via->sr_out, via->sr_shift_data);
        }
        LOG_OBJ(via->object, 6, "via_input_sr: mode 7 -> setting IFR_SR (byte=0x%02x, sr=0x%02x)", byte, via->sr);
        update_ifr(via, via->ifr | IFR_SR);
        return;
    }

    if (via->acr & 0x10)
        return; // modes 4-6: shift-out under internal clock — no external input

    if (sr_mode != 3) {
        // VIA not configured for external-clock shift-in — silently drop the byte.
        // This can happen during early boot or after reset before OS configures VIA.
        LOG_OBJ(via->object, 1,
                "via_input_sr: dropping byte 0x%02x - VIA SR not configured (mode=%u, ACR=0x%02x, expected mode 3)",
                byte, sr_mode, via->acr);
        return;
    }

    // Mode 3: shift-in under external clock — store byte and flag interrupt
    via->sr = byte;
    update_ifr(via, via->ifr | IFR_SR);
}

// Set control line input value (CA1, CA2, CB1, CB2)
void via_input_c(via_t *restrict via, int port, int c, bool value) {
    GS_ASSERT(port == 0 || port == 1);
    GS_ASSERT(c == 0 || c == 1);

    if (port == 0 && c == 0) {
        // CA1 interrupt on active edge (PCR bit 0: 0=negative, 1=positive)
        unsigned int old = via->ports[0].ctrl[0];
        via->ports[0].ctrl[0] = value;
        bool pos_edge = via->pcr & 0x01;
        bool active = pos_edge ? (!old && value) : (old && !value);
        if (active) {
            via->ports[0].latched = via->ports[0].input; // ACR bit 0 sample point
            update_ifr(via, via->ifr | IFR_CA1);
        }

    } else if (port == 0 && c == 1) {
        // CA2 control mode (PCR bits 1-3)
        unsigned int old = via->ports[0].ctrl[1];
        via->ports[0].ctrl[1] = value;
        uint8_t mode = (via->pcr >> 1) & 0x07;
        // Modes 0-3 are input; field bit 1 selects the positive edge (R6522
        // Figure 11: 000 neg, 001 independent-neg, 010 pos, 011 independent-pos)
        if (mode < 4) {
            bool pos_edge = mode & 0x02;
            bool active = pos_edge ? (!old && value) : (old && !value);
            if (active)
                update_ifr(via, via->ifr | IFR_CA2);
        }

    } else if (port == 1 && c == 0) {
        // CB1 interrupt on active edge (PCR bit 4: 0=negative, 1=positive)
        unsigned int old = via->ports[1].ctrl[0];
        via->ports[1].ctrl[0] = value;
        bool pos_edge = via->pcr & 0x10;
        bool active = pos_edge ? (!old && value) : (old && !value);
        if (active) {
            via->ports[1].latched = via->ports[1].input; // ACR bit 1 sample point
            update_ifr(via, via->ifr | IFR_CB1);
        }

    } else {
        // CB2 control mode (PCR bits 5-7)
        unsigned int old = via->ports[1].ctrl[1];
        via->ports[1].ctrl[1] = value;
        uint8_t mode = (via->pcr >> 5) & 0x07;
        // Modes 0-3 are input; field bit 1 selects the positive edge (R6522
        // Figure 11: 000 neg, 001 independent-neg, 010 pos, 011 independent-pos)
        if (mode < 4) {
            bool pos_edge = mode & 0x02;
            bool active = pos_edge ? (!old && value) : (old && !value);
            if (active)
                update_ifr(via, via->ifr | IFR_CB2);
        }
    }
}

// === Object-model class descriptors =========================================
//
// Plus has a single `via1`; SE/30 and IIcx add `via2`. Both VIAs share
// the same `via_class` descriptor — instance_data is the via_t* itself,
// and the object's name (set at attach time) distinguishes them.
//
// Port children: instance_data is the parent's via_t*; the port index
// (0 = A, 1 = B) is encoded in each member's user_data slot.

static via_t *via_instance_from(struct object *self) {
    return (via_t *)object_data(self);
}
#define VIA_BYTE_GETTER(NAME, ACC)                                                                                     \
    static value_t via_attr_##NAME(struct object *self, const member_t *m) {                                           \
        (void)m;                                                                                                       \
        via_t *via = via_instance_from(self);                                                                          \
        value_t v = val_uint(1, ACC(via));                                                                             \
        v.flags |= VFLAG_HEX;                                                                                          \
        return v;                                                                                                      \
    }

VIA_BYTE_GETTER(ifr, via_get_ifr)
VIA_BYTE_GETTER(ier, via_get_ier)
VIA_BYTE_GETTER(acr, via_get_acr)
VIA_BYTE_GETTER(pcr, via_get_pcr)
VIA_BYTE_GETTER(sr, via_get_sr)

static DEF_GETTER(via_attr_freq_factor) {
    via_t *via = via_instance_from(self);
    return val_uint(1, via_get_freq_factor(via));
}

// Port child: instance_data is the parent VIA's via_t*; the port index
// (0 = A, 1 = B) is its name (port_a, port_b).

static unsigned port_index_of(struct object *self) {
    return strcmp(object_name(self), "port_b") == 0 ? PORT_B : PORT_A;
}

static DEF_GETTER(via_port_attr_output) {
    via_t *via = via_instance_from(self);
    value_t v = val_uint(1, via_port_output(via, port_index_of(self)));
    v.flags |= VFLAG_HEX;
    return v;
}
static DEF_GETTER(via_port_attr_input) {
    via_t *via = via_instance_from(self);
    value_t v = val_uint(1, via_port_input(via, port_index_of(self)));
    v.flags |= VFLAG_HEX;
    return v;
}
static DEF_GETTER(via_port_attr_direction) {
    via_t *via = via_instance_from(self);
    value_t v = val_uint(1, via_port_direction(via, port_index_of(self)));
    v.flags |= VFLAG_HEX;
    return v;
}

// One member table for both ports: the port is the object's name.
static const member_t via_port_members[] = {
    {.kind = MK_ATTR,
     .name = "output",
     .flags = M_CAT_ADVANCED,
     .doc = "ORA/ORB — the byte the VIA drives onto the pins that `direction` marks as outputs",
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, .get = via_port_attr_output, .set = NULL}   },
    {.kind = MK_ATTR,
     .name = "input",
     .flags = M_CAT_ADVANCED,
     .doc = "IRA/IRB — the level attached hardware presents on the pins that `direction` marks as inputs",
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, .get = via_port_attr_input, .set = NULL}    },
    {.kind = MK_ATTR,
     .name = "direction",
     .flags = M_CAT_ADVANCED,
     .doc = "DDRA/DDRB — per-pin data direction; a 1 bit is an output, a 0 bit an input",
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, .get = via_port_attr_direction, .set = NULL}},
};

static const class_desc_t via_port_class = {.name = "via_port",
                                            .doc = "A VIA port (port_a, port_b): output, input and direction registers",
                                            .members = via_port_members,
                                            .n_members = sizeof(via_port_members) / sizeof(via_port_members[0])};

// Status-register member table (shared by via1 / via2 via instance_data).
// The 6522's own registers. Advanced: a Mac-level reader wants `via1.port_a`,
// not the interrupt-flag byte behind it.
static const member_t via_members[] = {
    {.kind = MK_ATTR,
     .name = "ifr",
     .flags = M_CAT_ADVANCED,
     .doc = "Interrupt flag register; bit 7 is the OR of the enabled sources below it",
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, .get = via_attr_ifr, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "ier",
     .flags = M_CAT_ADVANCED,
     .doc = "Interrupt enable register; a 1 bit lets the matching IFR bit raise the VIA's IRQ line",
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, .get = via_attr_ier, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "acr",
     .flags = M_CAT_ADVANCED,
     .doc = "Auxiliary control register: timer 1/2 modes, shift-register mode, and port input latching",
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, .get = via_attr_acr, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "pcr",
     .flags = M_CAT_ADVANCED,
     .doc = "Peripheral control register: the edge and handshake behaviour of CA1/CA2 and CB1/CB2",
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, .get = via_attr_pcr, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "sr",
     .flags = M_CAT_ADVANCED,
     .doc = "Shift register — the byte in flight on CB2, which is how the Mac talks to the keyboard and RTC",
     .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, .get = via_attr_sr, .set = NULL} },
    {.kind = MK_ATTR,
     .name = "freq_factor",
     .flags = M_CAT_ADVANCED,
     .doc = "CPU cycles per VIA cycle on this machine; the timers count in VIA cycles",
     .attr = {.type = VK_UINT, .get = via_attr_freq_factor, .set = NULL}                         },
};

// The VIA's lifecycle: its block, saved and loaded over it as built; the
// board's /RESET net reaches it (object_life_t.reset)
OBJECT_LIFE(via_class_life, via_t, via_checkpoint, via_load, via_reset);

// Built by the engine (machine_build.h): named by its node (via1, via2),
// which names its events; the board connects its ports, shift register and
// interrupt (via_port, via_sr_out, via_irq).
static void *via_build_construct(struct object *self, const void *params, struct config *cfg) {
    const via_params_t *p = params;
    via_t *via = via_init(self, cfg->scheduler, p->freq_factor, object_name(self));
    if (!via)
        return NULL;
    // The board's straps: what its tied pins read from power-on
    for (int port = 0; port < 2; port++)
        via->ports[port].input &= (uint8_t)~p->strap_low[port];
    if (p->exact_clock_hz)
        via_set_exact_clock(via, p->exact_clock_hz);
    return via;
}
// Freed with the machine
OBJECT_DESTROY_WITH(via_build_destroy, via_t, via_delete)
// A VIA's entry
static const param_field_t via_fields[] = {
    PARAM_FIELD(via_params_t, freq_factor, PARAM_UINT, "freq_factor"),
    PARAM_FIELD(via_params_t, strap_low, PARAM_BYTES, "strap_low"),
    PARAM_FIELD(via_params_t, exact_clock_hz, PARAM_UINT, "exact_clock_hz"),
};
static const object_build_ops_t via_build = {PARAM_FIELDS(via_fields), .construct = via_build_construct,
                                             .destroy = via_build_destroy};

// The timers and the shift register (each saved)
static const event_decl_t via_events[] = {
    {"t1",     true },
    {"t2",     true },
    {"sr",     true },
    {"sr_bit", true },
    {NULL,     false}
};

const class_desc_t via_class = {
    .events = via_events,
    .build = &via_build,
    .params_size = sizeof(via_params_t),
    .life = &via_class_life,
    .name = "via6522",
    .role = "via",
    .doc = "A 6522 VIA: timers, shift register, interrupt flags, ports a and b",
    .members = via_members,
    .n_members = sizeof(via_members) / sizeof(via_members[0]),
};

// The node in the machine's tree (see the header).
struct object *via_object(via_t *self) {
    return self ? self->object : NULL;
}
