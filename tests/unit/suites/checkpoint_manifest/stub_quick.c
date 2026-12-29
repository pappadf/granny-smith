// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// stub_quick.c -- what checkpoint_machine.c's quick-save policy and directory
// clearing reach (the checkpoint writer, the scheduler, the media, the event
// ring).  This suite exercises only the manifest, so none is reached.

#include "checkpoint.h"
#include "status.h"
#include "event/event.h"

#include <stdbool.h>
#include <stddef.h>

struct scheduler;

bool checkpoint_quick_in_flight(void) {
    return false;
}
void checkpoint_quick_wait(void) {}
bool checkpoint_validate_build_id(const char *path) {
    (void)path;
    return false;
}
void cpu_reschedule(struct scheduler *s) {
    (void)s;
}
void event_emitf(event_kind_t kind, const char *fmt, ...) {
    (void)kind;
    (void)fmt;
}
bool media_file_in_use(const char *path) {
    (void)path;
    return false;
}
bool scheduler_is_running(struct scheduler *s) {
    (void)s;
    return false;
}
status_t system_checkpoint_publish(const char *filename, const char *publish_to, checkpoint_published_fn done) {
    (void)filename;
    (void)publish_to;
    (void)done;
    return STATUS_E_IO;
}
void media_save_published(void) {}
