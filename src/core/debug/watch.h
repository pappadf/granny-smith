// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// watch.h
// The machine watch: a periodic status line on the console that says what
// the machine is doing right now, and the perf lines.  It raises no alerts
// of its own: a guest crash (a Mac OS system error, a hung guest) shows on
// the screen, and scripted runs check for it themselves (the integration
// tests' lib/mac.lua: mac.no_system_error).
// The platform calls watch_poll from its loop; everything else is here.

#ifndef WATCH_H
#define WATCH_H

#include <stddef.h>
#include <stdint.h>

// Polls at host wall-clock time `now_ms` (any rate; the work is done at
// most once a second, the status line every watch_get_interval seconds).
void watch_poll(double now_ms);

// The platform's loop reports how long each part of a tick took (`what`
// a static string: "run", "video", "requests"); the longest since the last
// poll is named when a poll comes late (the "blocked" note).
void watch_note_phase(const char *what, double ms);

// Prints the status line now (the `log.status` method).
void watch_report_now(void);

// A device's own status line: writes it to buf (size bytes, NUL-terminated);
// an empty string adds nothing.  Printed after the machine's line.
typedef void (*watch_reporter_fn)(void *ctx, char *buf, size_t size);

// Adds a reporter (at most WATCH_MAX_REPORTERS); removes every one for ctx.
#define WATCH_MAX_REPORTERS 8
void watch_add_reporter(watch_reporter_fn fn, void *ctx);
void watch_remove_reporter(void *ctx);

// Seconds between two status lines; 0 (the default) turns the line off.  The `log.status_every` attribute.
uint32_t watch_get_interval(void);
void watch_set_interval(uint32_t seconds);

// Seconds between two perf lines (0: off, the default): the run loop's,
// the scheduler's, the translation tier's and the devices' figures over
// the interval, for performance debugging.  The `log.perf_every` attribute.
uint32_t watch_get_perf_interval(void);
void watch_set_perf_interval(uint32_t seconds);

#endif // WATCH_H
