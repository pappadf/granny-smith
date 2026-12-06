// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// consistency.h
// The debug-build consistency pass (one-machine-model §6.3).  A load reads
// its own block and nothing else, and there is no pass afterwards that
// re-drives or recomputes anything; so a receiver that keeps its own copy of
// a line's level must have that copy in its own block.  This pass turns a
// missed input into a failure at the moment of the mistake: after a load and
// after a power-on it asserts that every watched line's driver level equals
// the receiver's copy, and runs the invariants other objects registered
// (a controller against the scheduler's queue, say).  It changes nothing.
//
// Registration is made where the connection is made (a family's connect);
// the registry is the machine's and goes with it.  Under GS_FAST everything
// here compiles to nothing.

#ifndef CONSISTENCY_H
#define CONSISTENCY_H

#include "line.h"

#include <stdbool.h>
#include <stddef.h>

struct config;

// An invariant: true when it holds; else false with a reason in `why`.
typedef bool (*consistency_fn)(void *ctx, char *why, size_t why_size);

// Connect a line's receiver (line_connect) and watch the pair: the line's
// level must equal *rx_copy whenever the pass runs.
void line_connect_watched(struct config *cfg, line_t *l, void (*on_change)(void *, bool), void *rx, const bool *rx_copy,
                          const char *name);

// Register an invariant under `name`.
void consistency_add_check(struct config *cfg, consistency_fn fn, void *ctx, const char *name);

// Run the pass (`when`: "load", "power_on"): assert every watched line and
// every invariant.  Returns the number that failed.
int consistency_check(struct config *cfg, const char *when);

// Forget everything registered (the machine is being destroyed).
void consistency_free(struct config *cfg);

#endif // CONSISTENCY_H
