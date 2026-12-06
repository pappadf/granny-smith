// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// line.h
// Connections between devices.  There are four kinds:
//
//   line   one bit, one driver (an interrupt output, a handshake pin);
//   port8  eight pins with direction (a VIA port);
//   pulse  an event with a word and no held level (a DMA interrupt, a
//          shifted-out byte, a VBL tick);
//   interface  a small ops table and its peer (declared by the device that
//          offers it, with a no-op table as its unconnected default).
//
// The rules, for all four:
//   - A device exposes its ends (an accessor returning its line_t, port8_t,
//     pulse_t or interface slot); the lowest common ancestor of the two ends
//     connects them, in its connect step.  No constructor parameter carries
//     a connection and no device has a setter for one.
//   - An unconnected end is a no-op: the device drives it unguarded.
//   - A level is the DRIVER's state: it is saved with the driver and put
//     back without calling the receiver.  A receiver keeps a copy only when
//     it needs edge memory or a hot-path copy, and that copy is then its own
//     state (and is named at connect, for the consistency pass).
//   - Nothing is called through a connection while a device is constructed,
//     loaded, powered on or destroyed: a load restores the level
//     (line_restore, port8_restore), and only a run-time change (line_set,
//     port8_publish, pulse_fire) reaches the receiver.
//   - A change costs one indirect call, as the callback it replaces did.

#ifndef GS_CORE_PERIPHERALS_LINE_H
#define GS_CORE_PERIPHERALS_LINE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// One bit, one driver.  An unconnected line has a no-op receiver.
typedef struct line {
    bool level; // the driver's saved state (unused for a computed line)
    bool idle; // the level when nothing drives it (a construction parameter)
    bool (*compute)(void *drv); // optional: a computed line stores nothing
    void *drv;
    void (*on_change)(void *rx, bool level); // NULL: the receiver only pulls
    void *rx;
    const bool *rx_copy; // optional: where the receiver keeps its copy (a load's check)
} line_t;

// The line's level now.
static inline bool line_get(const line_t *l) {
    return l->compute ? l->compute(l->drv) : l->level;
}

// Run time only: drive the line; the receiver is told of a change.
static inline void line_set(line_t *l, bool level) {
    if (l->level == level)
        return;
    l->level = level;
    if (l->on_change)
        l->on_change(l->rx, level);
}

// Run time only: drive the line and tell the receiver even when the level
// is unchanged -- for a driver that re-asserts its level on every cycle of
// a protocol, whose receiver is idempotent (a VIA input pin).
static inline void line_drive(line_t *l, bool level) {
    l->level = level;
    if (l->on_change)
        l->on_change(l->rx, level);
}

// Run time only: a computed line's inputs changed and so did its level --
// the receiver is told.  The driver decides that the level changed.
static inline void line_notify(line_t *l) {
    if (l->on_change)
        l->on_change(l->rx, line_get(l));
}

// Load and power-on: restore the level, never calling the receiver.
static inline void line_restore(line_t *l, bool level) {
    l->level = level;
}

// Connect the receiver (the lowest common ancestor's connect step).
static inline void line_connect(line_t *l, void (*on_change)(void *, bool), void *rx, const bool *rx_copy) {
    l->on_change = on_change;
    l->rx = rx;
    l->rx_copy = rx_copy;
}

// Whether a receiver is connected (a driver whose behaviour depends on there
// being anything on the far end asks this, never a NULL pointer).
static inline bool line_connected(const line_t *l) {
    return l->on_change != NULL;
}

// A pull-only input: a receiver that reads a driver's line when it needs the
// level (a DMA engine sampling a controller's DREQ) holds a pointer to it.
// Unconnected, it reads this idle-low line.
static inline const line_t *line_input_none(void) {
    static const line_t low = {0};
    return &low;
}

// An event with a word and no held level.  Nothing is saved: a pulse is gone
// once fired.  An unconnected pulse does nothing.
typedef struct pulse {
    void (*fn)(void *rx, uint32_t word);
    void *rx;
} pulse_t;

// Run time only: fire the pulse.
static inline void pulse_fire(const pulse_t *p, uint32_t word) {
    if (p->fn)
        p->fn(p->rx, word);
}

// Connect the receiver.
static inline void pulse_connect(pulse_t *p, void (*fn)(void *, uint32_t), void *rx) {
    p->fn = fn;
    p->rx = rx;
}

// Whether anything is on the far end (the VIA's shift register asks: with no
// device on its shift-out side, an externally clocked shift completes only
// when the device clocks it).
static inline bool pulse_connected(const pulse_t *p) {
    return p->fn != NULL;
}

// Eight pins with direction (a VIA port).  The level the pins show is
// (out & ddr) | (pull & ~ddr): what the chip drives, and the board's pulls
// where it does not.  `seen` is the level last published, the driver's
// saved state; a publication reaches the receiver only when the level
// changes.  `written` is an optional pulse on every write of the port's
// output or direction register, for a receiver that acts on the write
// itself (the Lisa's COPS latches a command even when the same byte is sent
// twice).
typedef struct port8 {
    void (*fn)(void *ctx, uint8_t level, uint8_t changed);
    void *ctx;
    void (*written)(void *ctx, uint8_t out, uint8_t ddr);
    void *written_ctx;
    uint8_t pull; // the board's pull-ups (1) and pull-downs (0), given at connect
    uint8_t seen; // the level last published
    bool known; // a level has been published (the first one always is)
} port8_t;

// The level a port's pins show.
static inline uint8_t port8_level(const port8_t *p, uint8_t out, uint8_t ddr) {
    return (uint8_t)((out & ddr) | (p->pull & ~ddr));
}

// Run time only: a write of the port's output or direction register.  The
// written pulse fires; the receiver hears the new level if it changed.
static inline void port8_publish(port8_t *p, uint8_t out, uint8_t ddr) {
    if (p->written)
        p->written(p->written_ctx, out, ddr);
    uint8_t level = port8_level(p, out, ddr);
    uint8_t changed = (uint8_t)(level ^ p->seen);
    if (p->known && !changed)
        return;
    p->seen = level;
    p->known = true;
    if (p->fn)
        p->fn(p->ctx, level, changed);
}

// Load: the level last published, without calling the receiver.
static inline void port8_restore(port8_t *p, uint8_t seen, bool known) {
    p->seen = seen;
    p->known = known;
}

// Connect the port's receiver.  `pull`: the board's pull-ups (1) and
// pull-downs (0) on the pins the chip does not drive.
static inline void port8_connect(port8_t *p, void (*fn)(void *, uint8_t, uint8_t), void *ctx, uint8_t pull) {
    p->fn = fn;
    p->ctx = ctx;
    p->pull = pull;
}

// Connect the written pulse (a receiver that acts on every register write).
static inline void port8_connect_written(port8_t *p, void (*fn)(void *, uint8_t, uint8_t), void *ctx) {
    p->written = fn;
    p->written_ctx = ctx;
}

#endif // GS_CORE_PERIPHERALS_LINE_H
