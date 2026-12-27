// SPDX-License-Identifier: MIT
// Copyright (c) pappadf
#ifndef LOG_H
#define LOG_H
/* Minimal no-op logging API for unit tests.
   Included via -include to avoid depending on the full logging runtime: the
   sites compile and type-check their arguments, and never emit. */
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

struct object;

/* A gate: only its level is read (always 0 here) */
typedef struct log_gate {
    int level;
} log_gate_t;

/* Gates are file-local dummies; a site naming one by id compiles */
#define LOG_GATE(id, ...)        static log_gate_t log_gate_##id __attribute__((unused))
#define LOG_SHARED_GATE(id, ...) static log_gate_t log_gate_##id __attribute__((unused))
#define LOG_DECLARE_GATE(id)     static log_gate_t log_gate_##id __attribute__((unused))
#define LOG_DECLARE_EVENT(var)   static log_event_t var __attribute__((unused))
#define LOG_USE_CLASS(id)                                                                                              \
    LOG_DECLARE_GATE(id);                                                                                              \
    static inline __attribute__((unused)) log_gate_t *log_local_gate(void) {                                           \
        return &log_gate_##id;                                                                                         \
    }
#define LOG_USE_SHARED(id)  LOG_USE_CLASS(id)
#define LOG_CLASS(id, ...)  LOG_USE_CLASS(id)
#define LOG_SHARED(id, ...) LOG_USE_CLASS(id)

/* Declared events: the declaration is a dummy; emission is never evaluated */
typedef struct log_fval {
    union {
        uint64_t u;
        int64_t i;
        double f;
        const char *s;
        const void *p;
    };
    size_t len;
} log_fval_t;
#define LOG_EVENT_MAX_FIELDS 16
#define LOG_FT_STR           7
#define LOG_FT_BYTES         8
typedef struct log_field {
    uint8_t type;
} log_field_t;
typedef struct log_event {
    log_gate_t *gate;
    int level;
    uint8_t nfields;
    log_field_t fields[LOG_EVENT_MAX_FIELDS];
} log_event_t;
#define LOG_INSTANT 0
#define LOG_BEGIN   1
#define LOG_END     2
#define LOG_STATE   3
#define LOG_COUNTER 4
/* A declaration ends in a function body, as the real one does, so
   declarations need no semicolon between them */
#define LOG_EVENT_EX(var, gate_id, lvl, evname, evkind, opts, tmpl_, ...)                                              \
    static log_event_t var __attribute__((unused));                                                                    \
    static inline __attribute__((unused)) void log_event_decl_##var(void) {                                            \
        (void)(const void *const[]){NULL, ##__VA_ARGS__};                                                              \
    }
/* A field is a null pointer, but an enum's name table counts as used, as it
   does in the real declaration */
#define F_U8(n)        NULL
#define F_U16(n)       NULL
#define F_U32(n)       NULL
#define F_X8(n)        NULL
#define F_X16(n)       NULL
#define F_X32(n)       NULL
#define F_I32(n)       NULL
#define F_U64(n)       NULL
#define F_I64(n)       NULL
#define F_F64(n)       NULL
#define F_BOOL(n)      NULL
#define F_ENUM(n, tbl) ((const void *)(tbl))
#define F_STR(n)       NULL
#define F_BYTES(n)     NULL
#define LOG_EVENT(var, gate_id, lvl, evname, evkind, tmpl_, ...)                                                       \
    LOG_EVENT_EX(var, gate_id, lvl, evname, evkind, (), tmpl_, ##__VA_ARGS__)
/* Emission type-checks the values and evaluates none of them (a dead
   branch: a helper named only in a log call need not link) */
static inline uint32_t log_event_stub_(const void *ev, const void *src, ...) {
    (void)ev;
    (void)src;
    return 0;
}
static inline int log_event_on_stub_(const void *ev) {
    (void)ev;
    return 0;
}
#define log_event_on(ev) log_event_on_stub_((ev))
#define LOG_EVENT_STUB_(...)                                                                                           \
    __extension__({                                                                                                    \
        uint32_t log_r_ = 0;                                                                                           \
        if (0)                                                                                                         \
            log_r_ = log_event_stub_(__VA_ARGS__);                                                                     \
        log_r_;                                                                                                        \
    })
#define log_event(ev, src, ...)                    LOG_EVENT_STUB_((ev), (src), ##__VA_ARGS__)
#define log_event_in(ev, src, parent, ...)         LOG_EVENT_STUB_((ev), (src), (parent), ##__VA_ARGS__)
#define log_event_end(ev, src, span, ...)          LOG_EVENT_STUB_((ev), (src), (span), ##__VA_ARGS__)
#define log_event_span(ev, src, span, parent, ...) LOG_EVENT_STUB_((ev), (src), (span), (parent), ##__VA_ARGS__)
static inline uint32_t log_span_new(void) {
    return 0;
}
/* Kept records (a layer holding its end for later): nothing is collected,
   and nothing emitted */
static inline void log_event_vcollect(const log_event_t *ev, log_fval_t *vals, va_list ap) {
    (void)ev;
    (void)vals;
    (void)ap;
}
static inline uint32_t log_event_emitv(log_event_t *ev, struct object *src, uint32_t span, uint32_t parent, int level,
                                       const log_fval_t *vals) {
    (void)ev;
    (void)src;
    (void)parent;
    (void)level;
    (void)vals;
    return span;
}

/* Sink type placeholder */
typedef void (*log_sink_fn)(const char *line, void *user);

static inline void log_hex(log_gate_t *gate, struct object *src, int level, const char *tag, const void *data,
                           size_t len, size_t max) {
    (void)gate;
    (void)src;
    (void)level;
    (void)tag;
    (void)data;
    (void)len;
    (void)max;
}
#define LOG_HEX(level, tag, data, len, max) log_hex(NULL, NULL, (level), (tag), (data), (len), (max))

/* Indentation control, as in the real log.h */
static inline void log_indent_set(int spaces) {
    (void)spaces;
}
static inline int log_indent_get(void) {
    return 0;
}
static inline void log_indent_adjust(int delta) {
    (void)delta;
}
#define LOG_INDENT(delta) log_indent_adjust((delta))

#define LOG_ENABLED(level)            ((void)(level), 0)
#define LOG_GATE_ENABLED(gate, level) ((void)(gate), (void)(level), 0)

/* Never-called sink for the LOG macros: taking the arguments type-checks them
   (format attribute included) and counts them as used, as the real macros do */
static inline void log_noop_(int level, const char *fmt, ...)
#ifdef __GNUC__
    __attribute__((format(printf, 2, 3)))
#endif
    ;
static inline void log_noop_(int level, const char *fmt, ...) {
    (void)level;
    (void)fmt;
}

/* The arguments are compiled but never evaluated (if (0)) */
#define LOG_SITE_NOOP_(gate, obj, level, fmt, ...)                                                                     \
    do {                                                                                                               \
        if (0) {                                                                                                       \
            (void)(gate);                                                                                              \
            (void)(obj);                                                                                               \
            log_noop_((level), fmt, ##__VA_ARGS__);                                                                    \
        }                                                                                                              \
    } while (0)
#define LOG(level, fmt, ...)                     LOG_SITE_NOOP_(NULL, NULL, level, fmt, ##__VA_ARGS__)
#define LOG_OBJ(obj, level, fmt, ...)            LOG_SITE_NOOP_(NULL, obj, level, fmt, ##__VA_ARGS__)
#define LOG_CLASS_OBJ(id, obj, level, fmt, ...)  LOG_SITE_NOOP_(&log_gate_##id, obj, level, fmt, ##__VA_ARGS__)
#define LOG_WITH(gate, level, fmt, ...)          LOG_SITE_NOOP_(gate, NULL, level, fmt, ##__VA_ARGS__)
#define LOG_WITH_OBJ(gate, obj, level, fmt, ...) LOG_SITE_NOOP_(gate, obj, level, fmt, ##__VA_ARGS__)

/* Alerts and status lines: compiled, never emitted (the suites drive the
   failure paths on purpose) */
#define LOG_ALERT(fmt, ...)                                                                                            \
    do {                                                                                                               \
        if (0)                                                                                                         \
            log_noop_(0, fmt, ##__VA_ARGS__);                                                                          \
    } while (0)
static inline unsigned long log_alert_total(void) {
    return 0;
}
#define log_status(fmt, ...)                                                                                           \
    do {                                                                                                               \
        if (0)                                                                                                         \
            log_noop_(0, fmt, ##__VA_ARGS__);                                                                          \
    } while (0)

#ifdef __cplusplus
}
#endif
#endif /* LOG_H */
