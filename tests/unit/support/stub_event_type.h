// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// stub_event_type.h
// The event-type handle for unit suites that stub the scheduler: a
// registration stub returns stub_event_type(source, name, callback), and the
// posting, cancelling and pending stubs read the callback and source back
// from the handle (stub_ev_callback / stub_ev_source).  A suite that links
// the real scheduler does not include this: the real one defines the type.

#ifndef STUB_EVENT_TYPE_H
#define STUB_EVENT_TYPE_H

#include "scheduler.h"

#include <stddef.h>
#include <string.h>

struct event_type {
    void *source;
    event_callback_t callback;
    char name[64];
};

#define STUB_EVENT_TYPES_MAX 256

// One handle per (source, callback): registering it again returns the same one
static inline sched_event_t stub_event_type(void *source, const char *name, event_callback_t callback) {
    static struct event_type pool[STUB_EVENT_TYPES_MAX];
    static int used;
    for (int i = 0; i < used; i++)
        if (pool[i].source == source && pool[i].callback == callback)
            return &pool[i];
    if (used >= STUB_EVENT_TYPES_MAX)
        return NULL;
    struct event_type *t = &pool[used++];
    t->source = source;
    t->callback = callback;
    strncpy(t->name, name ? name : "", sizeof t->name - 1);
    return t;
}

static inline event_callback_t stub_ev_callback(sched_event_t ev) {
    return ev ? ev->callback : NULL;
}

static inline void *stub_ev_source(sched_event_t ev) {
    return ev ? ev->source : NULL;
}

#endif // STUB_EVENT_TYPE_H
