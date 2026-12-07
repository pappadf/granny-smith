// SPDX-License-Identifier: MIT
// Copyright (c) pappadf
// log_wire.c
// Encodes log records into the flat binary messages of log_wire.h.  The
// buffer is reused: the core keeps no log data beyond the message being
// written, so its log memory does not grow with the number of records.

#include "log_wire.h"
#include "log.h"

#include <stdlib.h>
#include <string.h>

// The writer and its user pointer
static log_wire_write_fn s_write = NULL;
static void *s_user = NULL;
static unsigned long s_lost = 0;

// The message being built
typedef struct wire_buf {
    uint8_t *p;
    size_t len;
    size_t cap;
    bool failed; // out of memory: the message is dropped
} wire_buf_t;

static wire_buf_t s_buf = {0};

// Makes room for `n` more bytes
static bool wb_reserve(wire_buf_t *b, size_t n) {
    if (b->failed)
        return false;
    if (b->len + n <= b->cap)
        return true;
    size_t cap = b->cap ? b->cap : 1024;
    while (cap < b->len + n)
        cap *= 2;
    uint8_t *p = realloc(b->p, cap);
    if (!p) {
        b->failed = true;
        return false;
    }
    b->p = p;
    b->cap = cap;
    return true;
}

// Appends a little-endian 32-bit word
static void wb_u32(wire_buf_t *b, uint32_t v) {
    if (!wb_reserve(b, 4))
        return;
    uint8_t *d = b->p + b->len;
    d[0] = (uint8_t)v;
    d[1] = (uint8_t)(v >> 8);
    d[2] = (uint8_t)(v >> 16);
    d[3] = (uint8_t)(v >> 24);
    b->len += 4;
}

// Appends a little-endian 64-bit word
static void wb_u64(wire_buf_t *b, uint64_t v) {
    wb_u32(b, (uint32_t)v);
    wb_u32(b, (uint32_t)(v >> 32));
}

// Appends a double as its 64-bit pattern
static void wb_f64(wire_buf_t *b, double v) {
    uint64_t u;
    memcpy(&u, &v, sizeof u);
    wb_u64(b, u);
}

// Appends a string: its length, the bytes, padding to 4
static void wb_bytes(wire_buf_t *b, const void *data, size_t n) {
    if (!data)
        n = 0;
    if (n > LOG_WIRE_VALUE_MAX)
        n = LOG_WIRE_VALUE_MAX;
    wb_u32(b, (uint32_t)n);
    size_t padded = (n + 3u) & ~(size_t)3u;
    if (!wb_reserve(b, padded))
        return;
    if (n)
        memcpy(b->p + b->len, data, n);
    memset(b->p + b->len + n, 0, padded - n);
    b->len += padded;
}

// Appends a NUL-terminated string (NULL is "")
static void wb_str(wire_buf_t *b, const char *s) {
    wb_bytes(b, s ? s : "", s ? strlen(s) : 0);
}

// Starts a message of `type`
static wire_buf_t *wb_begin(uint32_t type) {
    s_buf.len = 0;
    s_buf.failed = false;
    wb_u32(&s_buf, type);
    return &s_buf;
}

// Hands the finished message to the writer
static void wb_send(wire_buf_t *b) {
    if (!s_write || b->failed || !s_write(b->p, b->len, s_user))
        s_lost++;
}

// The record sink's epoch call: the epoch marker
static void wire_epoch(uint32_t epoch, void *user) {
    (void)user;
    wire_buf_t *b = wb_begin(LOG_WIRE_EPOCH);
    wb_u32(b, epoch);
    wb_send(b);
}

// The record sink's site definition
static void wire_define_site(uint32_t id, const log_site_t *site, const log_gate_t *gate, const log_event_t *ev,
                             int level, void *user) {
    (void)user;
    wire_buf_t *b = wb_begin(LOG_WIRE_SITE);
    wb_u32(b, id);
    wb_u32(b, (uint32_t)(ev ? ev->level : level));
    wb_u32(b, ev ? ev->kind : LOG_WIRE_KIND_TEXT);
    wb_u32(b, ev ? ev->nfields : 0);
    wb_u32(b, (uint32_t)site->line);
    wb_str(b, log_site_file(site));
    wb_str(b, log_gate_class(gate));
    wb_str(b, ev ? ev->name : "");
    wb_str(b, ev ? ev->tmpl : site->fmt);
    wb_str(b, ev ? ev->value : NULL);
    wb_str(b, ev ? ev->duration : NULL);
    wb_str(b, ev ? ev->from : NULL);
    wb_str(b, ev ? ev->to : NULL);
    for (int i = 0; ev && i < ev->nfields; i++) {
        const log_field_t *f = &ev->fields[i];
        uint32_t nnames = 0;
        if (f->type == LOG_FT_ENUM && f->names)
            while (f->names[nnames])
                nnames++;
        wb_u32(b, f->type);
        wb_u32(b, (uint32_t)f->flags | (uint32_t)f->width << 8);
        wb_u32(b, nnames);
        wb_str(b, f->name);
        for (uint32_t k = 0; k < nnames; k++)
            wb_str(b, f->names[k]);
    }
    // Every class of the gate, for the record-class rule (log_wire.h)
    uint32_t nclasses = 0;
    while (nclasses < LOG_GATE_MAX_CLASSES && gate->classes[nclasses])
        nclasses++;
    wb_u32(b, nclasses);
    for (uint32_t k = 0; k < nclasses; k++)
        wb_str(b, gate->classes[k]);
    wb_send(b);
}

// The record sink's source definition
static void wire_define_source(uint32_t id, const char *path, const char *cls, void *user) {
    (void)user;
    wire_buf_t *b = wb_begin(LOG_WIRE_SOURCE);
    wb_u32(b, id);
    wb_str(b, path);
    wb_str(b, cls);
    wb_send(b);
}

// The record sink's record
static void wire_record(const log_record_t *r, uint32_t site_id, uint32_t source_id, void *user) {
    (void)user;
    wire_buf_t *b = wb_begin(LOG_WIRE_RECORD);
    wb_u32(b, site_id);
    wb_u32(b, source_id);
    wb_u32(b, r->span);
    wb_u32(b, r->parent);
    wb_u32(b, (uint32_t)r->level);
    wb_u32(b, r->pc);
    wb_u64(b, r->instr);
    wb_f64(b, r->time_ns);
    const log_event_t *ev = r->event;
    if (!ev) {
        wb_bytes(b, r->text, r->text ? r->text_len : 0);
    } else {
        for (int i = 0; i < ev->nfields; i++) {
            const log_fval_t *v = &r->fields[i];
            switch (ev->fields[i].type) {
            case LOG_FT_F64:
                wb_f64(b, v->f);
                break;
            case LOG_FT_STR:
                wb_bytes(b, v->s ? v->s : "", v->s ? v->len : 0);
                break;
            case LOG_FT_BYTES:
                wb_bytes(b, v->p, v->len);
                break;
            default: // integers, bools and enum indices
                wb_u64(b, v->u);
                break;
            }
        }
    }
    wb_send(b);
}

static const log_record_sink_t s_sink = {
    .epoch = wire_epoch,
    .define_site = wire_define_site,
    .define_source = wire_define_source,
    .record = wire_record,
    .wants_text = false,
};

void log_wire_install(log_wire_write_fn fn, void *user) {
    s_write = fn;
    s_user = user;
    log_set_record_sink(fn ? &s_sink : NULL, NULL);
}

unsigned long log_wire_lost(void) {
    return s_lost;
}
