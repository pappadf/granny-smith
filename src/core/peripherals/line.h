// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// line.h
// Connections between devices (one-machine-model §5.1): a line is one bit
// with one driver, a port8 is eight pins with direction.  The level is the
// DRIVER's state: it is saved with the driver and restored without calling
// the receiver.  A receiver keeps a copy only when it needs edge memory or a
// hot-path copy, and that copy is then its own state.  Nothing is called
// through a connection while a device is constructed, loaded, powered on or
// destroyed: a load restores the level (line_restore, port8_restore), and
// only a run-time change (line_set, port8_publish) reaches the receiver.

#ifndef GS_CORE_PERIPHERALS_LINE_H
#define GS_CORE_PERIPHERALS_LINE_H

#include <stdbool.h>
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

#endif // GS_CORE_PERIPHERALS_LINE_H
