// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// event.c -- see event.h.  The weak defaults: no delivery, no client.

#include "event.h"

#include "json_escape.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

__attribute__((weak)) void event_emit(event_kind_t kind, const char *json) {
    (void)kind;
    (void)json;
}

__attribute__((weak)) uint32_t platform_current_client(void) {
    return 0;
}

// Formatted into a stack buffer; one longer than GS_EVENT_MAX is formatted
// again into a heap buffer of its own size rather than dropped (the UI's
// state events -- checkpoint_failed with an escaped error, mode_ended --
// must arrive whole).
void event_emitf(event_kind_t kind, const char *fmt, ...) {
    char buf[GS_EVENT_MAX];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (n < 0)
        return;
    if ((size_t)n < sizeof buf) {
        event_emit(kind, buf);
        return;
    }
    char *big = malloc((size_t)n + 1);
    if (!big)
        return;
    va_start(ap, fmt);
    vsnprintf(big, (size_t)n + 1, fmt, ap);
    va_end(ap);
    event_emit(kind, big);
    free(big);
}

char *event_json_text(const char *event, const char *field, const char *text) {
    if (!text)
        text = "";
    size_t n = strlen(text);
    // Worst case every byte escapes to \uXXXX
    size_t cap = strlen(event) + strlen(field) + JSON_ESCAPE_MAX * n + 32;
    char *buf = (char *)malloc(cap);
    if (!buf)
        return NULL;
    size_t o = (size_t)snprintf(buf, cap, "{\"event\":\"%s\",\"%s\":\"", event, field);
    const unsigned char *c = (const unsigned char *)text;
    for (size_t left = n, used; left; c += used, left -= used) {
        size_t k = json_escape_next(c, left, &used, buf + o);
        if (!k) {
            memcpy(buf + o, c, used);
            k = used;
        }
        o += k;
    }
    buf[o++] = '"';
    buf[o++] = '}';
    buf[o] = '\0';
    return buf;
}

void event_emit_text(event_kind_t kind, const char *event, const char *field, const char *text) {
    char *buf = event_json_text(event, field, text);
    if (!buf)
        return;
    event_emit(kind, buf);
    free(buf);
}
