// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// log.h
// Public logging API: structured log records gated by the class of the
// object that emits them (docs/internals/core/debug/log.md).
//
// A log site belongs to a *gate*: a small mutable struct defined once beside
// the class it logs for, and named directly by every site, so a disabled site
// is one load and one compare and evaluates none of its arguments.  A gate
// carries its class name (or, for code serving several classes, their names),
// the class's role tag, its level and its sink settings.  Gates register
// themselves at start-up (a constructor), so the logger knows every gate
// before any machine exists.
//
// Every record carries guest time (ns and instruction count), the pc, its
// gate, its site (file, line, format), its source object when the site names
// one, and -- for a declared event -- the event type and typed fields.  Text
// is a rendering of the record.  Plain LOG() sites ride in the same envelope
// with only text.
//
//   LOG_CLASS(via6522, .role = "via");     // via.c: defines the gate, the file's default
//   LOG_USE_CLASS(scsi_bus);               // scsi.c: logs as a class another file defines
//   LOG_SHARED(floppy, .role = "floppy_controller", .classes = {"iwm", "swim"});
//   LOG(2, "reset");                       // no instance: the gate's class
//   LOG_OBJ(via->object, 2, "reset");      // with the emitting instance
//   LOG_CLASS_OBJ(adb_transceiver, obj, 3, "...");   // another gate of the file

#ifndef LOG_H
#define LOG_H

#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

struct object;
typedef struct log_fval log_fval_t;

// === Gates ====================================================================

// Most class names one gate can carry (the shared gates carry up to four)
#define LOG_GATE_MAX_CLASSES 6

// Where a gate's level came from (log.levels reports it)
typedef enum log_origin {
    LOG_ORIGIN_DEFAULT = 0, // no setting: level 0
    LOG_ORIGIN_ROLE, // a role setting
    LOG_ORIGIN_CLASS, // a class setting
} log_origin_t;

// One gate: the level every site of its classes compares against.  `level`
// is first so a site's compare is one load at a fixed offset.
typedef struct log_gate {
    int level; // the gate: a site emits when its level <= this
    uint8_t filtered; // an instance filter limits this gate's records (log.filter)
    uint8_t to_stdout; // render text to the console
    uint8_t timestamp; // decorate text with the instruction count
    uint8_t show_pc; // decorate text with the pc
    uint8_t jsonl; // the file sink takes JSON lines, not text
    uint8_t origin; // log_origin_t of `level`
    uint8_t registered; // linked into the gate list
    int default_level; // the level with no setting (0 for all but the logpoint gate)
    const char *name; // the gate's identifier (its class, or the shared code's name)
    const char *classes[LOG_GATE_MAX_CLASSES]; // the class names it gates (NULL-terminated)
    const char *role; // the classes' role tag, or NULL
    FILE *file_fp; // the file sink, or NULL (owned by the file table in log.c)
    const char *file_path; // its path (owned by the file table)
    struct log_gate *next; // registry link
} log_gate_t;

// Adds a gate to the registry (the LOG_GATE constructors call it).
void log_gate_register(log_gate_t *gate);

// Visit every registered gate, in name order.
void log_foreach_gate(void (*fn)(log_gate_t *gate, void *ud), void *ud);

// The gate that carries class `name`, or NULL.
log_gate_t *log_gate_for_class(const char *name);

// The gate's class for a record with no instance: its first class name.
static inline const char *log_gate_class(const log_gate_t *g) {
    return g->classes[0] ? g->classes[0] : g->name;
}

// Defines gate `id` as a global, registered at start-up.  The class name is
// the identifier; further designated initializers (.role = ...) follow.
#define LOG_GATE(id, ...)                                                                                              \
    log_gate_t log_gate_##id = {.name = #id, .classes = {#id}, .to_stdout = 1, ##__VA_ARGS__};                         \
    __attribute__((constructor)) static void log_gate_register_##id(void) {                                            \
        log_gate_register(&log_gate_##id);                                                                             \
    }

// Defines a gate shared by several classes over one body of code: the
// initializers must give `.classes = {"a", "b", ...}`.
#define LOG_SHARED_GATE(id, ...)                                                                                       \
    log_gate_t log_gate_##id = {.name = #id, .to_stdout = 1, ##__VA_ARGS__};                                           \
    __attribute__((constructor)) static void log_gate_register_##id(void) {                                            \
        log_gate_register(&log_gate_##id);                                                                             \
    }

// Declares a gate another file defines (for LOG_CLASS_OBJ and friends).
#define LOG_DECLARE_GATE(id) extern log_gate_t log_gate_##id

// The file's default gate, for LOG_OBJ, and for plain LOG when the gate has
// one class.
#define LOG_USE_CLASS(id)                                                                                              \
    LOG_DECLARE_GATE(id);                                                                                              \
    static inline __attribute__((unused)) log_gate_t *log_local_gate(void) {                                           \
        return &log_gate_##id;                                                                                         \
    }                                                                                                                  \
    static inline __attribute__((unused)) log_gate_t *log_local_plain_gate(void) {                                     \
        return &log_gate_##id;                                                                                         \
    }

// The file's default gate is a shared one: every site names its object
// (LOG_OBJ), so every record has one class.  A plain LOG does not compile.
#define LOG_USE_SHARED(id)                                                                                             \
    LOG_DECLARE_GATE(id);                                                                                              \
    static inline __attribute__((unused)) log_gate_t *log_local_gate(void) {                                           \
        return &log_gate_##id;                                                                                         \
    }

// Defines a class's gate and makes it the file's default.
#define LOG_CLASS(id, ...)                                                                                             \
    LOG_GATE(id, ##__VA_ARGS__)                                                                                        \
    LOG_USE_CLASS(id)

// Defines a shared gate and makes it the file's default.
#define LOG_SHARED(id, ...)                                                                                            \
    LOG_SHARED_GATE(id, ##__VA_ARGS__)                                                                                 \
    LOG_USE_SHARED(id)

// === Sites ===================================================================

// One log site: where it is and what it prints.  Its id is numbered per
// epoch, the first time the site emits in that epoch (the frontend is sent a
// one-off definition then).
typedef struct log_site {
    const char *file; // __FILE__
    int line; // __LINE__
    const char *fmt; // the format string, or the event's template
    uint32_t id; // id in `epoch`, 0 when not yet defined
    uint32_t epoch; // the epoch `id` belongs to
} log_site_t;

// === Declared events =========================================================

// Field types of a declared event
typedef enum log_ftype {
    LOG_FT_U32 = 0, // unsigned up to 32 bits (u8, u16, u32)
    LOG_FT_I32, // signed int
    LOG_FT_U64, // unsigned 64-bit
    LOG_FT_I64, // signed 64-bit
    LOG_FT_F64, // double
    LOG_FT_BOOL, // bool (passed as int)
    LOG_FT_ENUM, // unsigned index into a NULL-terminated name table
    LOG_FT_STR, // const char * (NULL is "")
    LOG_FT_BYTES, // const void *, then size_t length
} log_ftype_t;

// Field flags
#define LOG_FF_HEX 1u // render as 0x hex

// One declared field
typedef struct log_field {
    const char *name; // snake_case key
    uint8_t type; // log_ftype_t
    uint8_t flags; // LOG_FF_*
    uint8_t width; // bytes of an integer (hex rendering pads to it)
    const char *const *names; // LOG_FT_ENUM: the names, NULL-terminated
} log_field_t;

// What an event is, so views draw it without knowing its meaning
typedef enum log_kind {
    LOG_INSTANT = 0, // something happened: a mark
    LOG_BEGIN, // an activity started: a bar until its end (same span id)
    LOG_END, // an activity finished
    LOG_STATE, // a value changed and holds until the next change
    LOG_COUNTER, // a number to graph
} log_kind_t;

#define LOG_EVENT_MAX_FIELDS 16

// A declared event type.  Registered at start-up, listed by log.events.
typedef struct log_event {
    log_gate_t *gate; // the class it belongs to
    const char *name; // event name ("cmd")
    int level; // the level it is emitted at
    uint8_t kind; // log_kind_t
    uint8_t nfields;
    const char *tmpl; // text template: "{op} target={target}"
    const char *value; // STATE / COUNTER: the field holding the value
    const char *duration; // INSTANT: a field holding a duration in guest ns
    const char *from; // message end: the field naming the sender
    const char *to; // message end: the field naming the receiver
    const char *doc; // one line
    log_site_t site; // where it is declared (its site id)
    log_field_t fields[LOG_EVENT_MAX_FIELDS];
    struct log_event *next; // registry link
} log_event_t;

// Field declaration helpers
#define F_U8(n)                                                                                                        \
    { .name = #n, .type = LOG_FT_U32, .width = 1 }
#define F_U16(n)                                                                                                       \
    { .name = #n, .type = LOG_FT_U32, .width = 2 }
#define F_U32(n)                                                                                                       \
    { .name = #n, .type = LOG_FT_U32, .width = 4 }
#define F_X8(n)                                                                                                        \
    { .name = #n, .type = LOG_FT_U32, .width = 1, .flags = LOG_FF_HEX }
#define F_X16(n)                                                                                                       \
    { .name = #n, .type = LOG_FT_U32, .width = 2, .flags = LOG_FF_HEX }
#define F_X32(n)                                                                                                       \
    { .name = #n, .type = LOG_FT_U32, .width = 4, .flags = LOG_FF_HEX }
#define F_I32(n)                                                                                                       \
    { .name = #n, .type = LOG_FT_I32, .width = 4 }
#define F_U64(n)                                                                                                       \
    { .name = #n, .type = LOG_FT_U64, .width = 8 }
#define F_I64(n)                                                                                                       \
    { .name = #n, .type = LOG_FT_I64, .width = 8 }
#define F_F64(n)                                                                                                       \
    { .name = #n, .type = LOG_FT_F64, .width = 8 }
#define F_BOOL(n)                                                                                                      \
    { .name = #n, .type = LOG_FT_BOOL, .width = 1 }
#define F_ENUM(n, tbl)                                                                                                 \
    { .name = #n, .type = LOG_FT_ENUM, .width = 4, .names = (tbl) }
#define F_STR(n)                                                                                                       \
    { .name = #n, .type = LOG_FT_STR }
#define F_BYTES(n)                                                                                                     \
    { .name = #n, .type = LOG_FT_BYTES }

void log_event_register(log_event_t *ev);
// Removes an event made at run time (a logpoint's) from the registry.
void log_event_unregister(log_event_t *ev);

// Visit every declared event, in registration order.
void log_foreach_event(void (*fn)(const log_event_t *ev, void *ud), void *ud);

// Declares event `var` of gate `gate_id`: level, name, kind, text template,
// then fields; further options go in LOG_EVENT_EX.
//   LOG_EVENT(scsi_cmd, scsi_bus, 3, "cmd", LOG_BEGIN, "{op} target={target}",
//             F_ENUM(op, scsi_op_names), F_U8(target));
#define LOG_EVENT_EX(var, gate_id, lvl, evname, evkind, opts, tmpl_, ...)                                              \
    LOG_DECLARE_GATE(gate_id);                                                                                         \
    log_event_t var = {                                                                                                \
        .gate = &log_gate_##gate_id,                                                                                   \
        .name = (evname),                                                                                              \
        .level = (lvl),                                                                                                \
        .kind = (evkind),                                                                                              \
        .tmpl = (tmpl_),                                                                                               \
        .site = {__FILE__, __LINE__, (tmpl_), 0, 0},                                                                   \
        .nfields = sizeof((log_field_t[]){__VA_ARGS__} \
          ) / sizeof(log_field_t),                                         \
        .fields = {__VA_ARGS__},                                                                                       \
        LOG_EVENT_OPTS_ opts \
    };                                                                                         \
    __attribute__((constructor)) static void log_event_register_##var(void) {                                          \
        log_event_register(&var);                                                                                      \
    }
#define LOG_EVENT_OPTS_(...) __VA_ARGS__
#define LOG_EVENT(var, gate_id, lvl, evname, evkind, tmpl_, ...)                                                       \
    LOG_EVENT_EX(var, gate_id, lvl, evname, evkind, (.doc = NULL), tmpl_, __VA_ARGS__)

// Emits an event (not gated: the macros below gate).  `span` is the span an
// END closes, or the one a BEGIN repeats (a retransmission keeps its id; 0
// takes a new one); `parent` the span this one runs inside.  The field values
// follow in declaration order (a BYTES field takes a pointer and a size_t).
// Returns the new span id of a BEGIN, else `span`.
uint32_t log_event_emit(log_event_t *ev, struct object *src, uint32_t span, uint32_t parent, ...);

// The same with the values already collected (ev->nfields of them), for an
// event whose fields are known only at run time (a logpoint's).  `level`
// overrides the declared level when >= 0.
uint32_t log_event_emitv(log_event_t *ev, struct object *src, uint32_t span, uint32_t parent, int level,
                         const struct log_fval *vals);

// Gated forms: a disabled event costs one load and one compare and returns 0.
#define log_event_on(ev)        (__builtin_expect((ev)->level <= (ev)->gate->level, 0))
#define log_event(ev, src, ...) (log_event_on(ev) ? log_event_emit((ev), (src), 0, 0, ##__VA_ARGS__) : 0u)
#define log_event_in(ev, src, parent, ...)                                                                             \
    (log_event_on(ev) ? log_event_emit((ev), (src), 0, (parent), ##__VA_ARGS__) : 0u)
#define log_event_end(ev, src, span, ...)                                                                              \
    (log_event_on(ev) ? log_event_emit((ev), (src), (span), 0, ##__VA_ARGS__) : 0u)
// Both: a BEGIN that repeats `span` (when not 0) inside `parent`, an END
// with a parent, an INSTANT inside a span.  Returns `span` when disabled.
#define log_event_span(ev, src, span, parent, ...)                                                                     \
    (log_event_on(ev) ? log_event_emit((ev), (src), (span), (parent), ##__VA_ARGS__) : (span))

// A fresh span id (never 0), for code that opens a span itself.
uint32_t log_span_new(void);

// === Records ===================================================================

// One field value of a record
struct log_fval {
    union {
        uint64_t u;
        int64_t i;
        double f;
        const char *s;
        const void *p;
    };
    size_t len; // BYTES: the length; STR: strlen
};

// The record every site produces.  Sinks see it for the duration of the call.
typedef struct log_record {
    uint64_t instr; // instruction count
    double time_ns; // guest time (scheduler_time_ns)
    uint32_t pc; // 0 when unknown
    log_gate_t *gate; // the gate that let it through
    struct object *src; // emitting instance, or NULL
    log_site_t *site; // file, line, format
    const log_event_t *event; // declared type, or NULL for free text
    uint32_t span; // span id of a begin/end (or the record's own span), else 0
    uint32_t parent; // parent span id, 0 for none
    int level;
    const log_fval_t *fields; // event->nfields values
    const char *text; // the rendered text (free text: always; events: when a text sink wanted it)
    size_t text_len;
} log_record_t;

// Emits a free-text record (the LOG macros call it after the gate passed).
void log_site_emit(log_gate_t *gate, log_site_t *site, struct object *src, int level, const char *fmt, ...)
#ifdef __GNUC__
    __attribute__((format(printf, 5, 6)))
#endif
    ;
void log_site_vemit(log_gate_t *gate, log_site_t *site, struct object *src, int level, const char *fmt, va_list ap);
// The site's file relative to src/ ("core/peripherals/scsi_bus.c")
const char *log_site_file(const log_site_t *site);

// === Site macros ================================================================

#ifndef LOG_COMPILE_MIN_LEVEL
#define LOG_COMPILE_MIN_LEVEL 0
#endif

// The one compare: `level` against the gate
#define LOG_GATE_ON(g_, l_) (__builtin_expect((l_) <= (g_)->level, 0))

// `, ##__VA_ARGS__` is the GNU comma swallow; the project is GCC/Clang-only
// (docs/guide/STYLE_GUIDE.md, "Compiler Extensions").
#define LOG_SITE_(gate, obj, level, fmt, ...)                                                                          \
    do {                                                                                                               \
        log_gate_t *const lg_g_ = (gate);                                                                              \
        const int lg_l_ = (level);                                                                                     \
        if (LOG_GATE_ON(lg_g_, lg_l_)) {                                                                               \
            static log_site_t lg_site_ = {__FILE__, __LINE__, fmt, 0, 0};                                              \
            log_site_emit(lg_g_, &lg_site_, (obj), lg_l_, fmt, ##__VA_ARGS__);                                         \
        }                                                                                                              \
    } while (0)

// A plain site: the file's (single-class) gate, no instance
#define LOG(level, fmt, ...) LOG_SITE_(log_local_plain_gate(), NULL, (level), fmt, ##__VA_ARGS__)
// A site naming its emitting object (NULL is allowed: the gate's class)
#define LOG_OBJ(obj, level, fmt, ...) LOG_SITE_(log_local_gate(), (obj), (level), fmt, ##__VA_ARGS__)
// A site of another gate the file names (LOG_GATE / LOG_DECLARE_GATE)
#define LOG_CLASS_OBJ(id, obj, level, fmt, ...) LOG_SITE_(&log_gate_##id, (obj), (level), fmt, ##__VA_ARGS__)
// A site whose gate is a pointer (a mechanism logging for its caller)
#define LOG_WITH(gate, level, fmt, ...)          LOG_SITE_((gate), NULL, (level), fmt, ##__VA_ARGS__)
#define LOG_WITH_OBJ(gate, obj, level, fmt, ...) LOG_SITE_((gate), (obj), (level), fmt, ##__VA_ARGS__)

// Would a site of the file's default gate at `level` emit?
#define LOG_ENABLED(level)            LOG_GATE_ON(log_local_gate(), (level))
#define LOG_GATE_ENABLED(gate, level) LOG_GATE_ON((gate), (level))

// A hex dump of `len` bytes of `data` under `tag`, at `level` of `gate`, and
// formatted only when that level would print.  `max` == 0 dumps everything,
// one record per 16-byte row with an offset and an ASCII gutter; `max` > 0 is
// one line of the first `max` bytes ("tag (len bytes): XX XX ... ...").
void log_hex(log_gate_t *gate, struct object *src, int level, const char *tag, const void *data, size_t len,
             size_t max);
#define LOG_HEX(level, tag, data, len, max) log_hex(log_local_gate(), NULL, (level), (tag), (data), (len), (max))

// === Settings ====================================================================
//
// Levels and sinks are set by class name or by role tag (log.set class= /
// role=), resolved into the gates when set; a site never looks anything up.
// Settings belong to the process and survive machine replacement.

// What one log.set changes: a field < 0 (or NULL path) is "not given"
typedef struct log_setting {
    int level; // -1: not given; LOG_LEVEL_INHERIT: remove the setting's level
    int to_stdout; // -1 / 0 / 1
    int timestamp;
    int show_pc;
    const char *file; // NULL: not given; "off" closes
    int jsonl; // -1 / 0 / 1: the file takes JSON lines
} log_setting_t;

#define LOG_LEVEL_INHERIT (-2)
// A level every site passes: the logpoint gate's default, since a logpoint is
// itself the request to record (a logpoint's own level is at most this)
#define LOG_LEVEL_ALL 99
#define LOG_SETTING_NONE                                                                                               \
    { .level = -1, .to_stdout = -1, .timestamp = -1, .show_pc = -1, .file = NULL, .jsonl = -1 }

// Applies `s` to class `name` (every gate carrying it).  0, or -1 with errno
// (EINVAL: no gate carries that class; or as fopen set it).
int log_set_class(const char *name, const log_setting_t *s);
// Applies `s` to role `role` (every gate whose role it is).  0 or -1 as above.
int log_set_role(const char *role, const log_setting_t *s);
// True when some gate carries the role
bool log_role_known(const char *role);

// The stored settings, for listing: visits each, class settings first
typedef struct log_setting_view {
    const char *key; // class name or role tag
    bool is_role;
    int level; // -1: none
    int to_stdout, timestamp, show_pc, jsonl; // -1: none
    const char *file; // NULL: none
} log_setting_view_t;
void log_foreach_setting(void (*fn)(const log_setting_view_t *s, void *ud), void *ud);

// The instance filter (log.filter): records of the gates in `gates` (those
// with an object under the filter's paths) pass only when their source is
// marked.  Marking is the object's (log_context hooks); the logger keeps the
// gate bits and the list of paths for log.levels.
void log_filter_add_gate(log_gate_t *gate);
void log_filter_add_path(const char *path);
void log_filter_clear(void);
int log_filter_count(void);
const char *log_filter_path(int i);

// Restores every gate and setting to the default (unit tests)
void log_reset_settings(void);

// === Epochs ======================================================================
//
// Paths are meaningful within one machine's life, so the record stream is cut
// into epochs: one at start, then one at each machine replacement
// (system_replace_begin).  Site and source ids are numbered per epoch.

// Begins a new epoch: clears the instance filter, tells the record sink and
// every JSON-lines file.
void log_epoch_begin(void);
uint32_t log_epoch(void);

// === Sinks ======================================================================

// Text lines: every rendered line (the console's to_stdout copy, unless the
// stdout sink is replaced).  NULL: plain stdout.
typedef void (*log_sink_fn)(const char *line, void *user);
void log_set_stdout_sink(log_sink_fn fn, void *user);

// The record sink: the frontend's flat binary records (em_main.c).  It gets
// every record that passed a gate, with its site and source defined once per
// epoch before first use.
typedef struct log_record_sink {
    void (*epoch)(uint32_t epoch, void *user);
    // `gate` is the site's: a record's class is its source's class when
    // that is one of the gate's classes, else the gate's first
    void (*define_site)(uint32_t id, const log_site_t *site, const log_gate_t *gate, const log_event_t *ev, int level,
                        void *user);
    // `cls` is the source object's own class (a SCSI target's scsi_device),
    // which may differ from the class of the records emitted on it
    void (*define_source)(uint32_t id, const char *path, const char *cls, void *user);
    void (*record)(const log_record_t *r, uint32_t site_id, uint32_t source_id, void *user);
    bool wants_text; // render declared events' text for it
} log_record_sink_t;
void log_set_record_sink(const log_record_sink_t *sink, void *user); // NULL removes it

// Context hooks ------------------------------------------------------------------
// The logger is a leaf: what it knows about the running machine and the
// object tree comes in through these, installed by log_context.c.  Any
// member may be NULL.
typedef struct log_context_hooks {
    unsigned long long (*instr_count)(void); // the instruction count
    double (*time_ns)(void); // guest time
    uint32_t (*pc)(void); // the guest pc (0 when none)
    void (*format_pc)(char *buf, size_t size); // the PC decoration ("PC=...")
    bool (*observing)(void); // true while observe_line wants lines
    void (*observe_line)(const char *line); // sees every emitted line (debug trace)
    bool (*on_owner_thread)(void); // the sinks may be called from here (log_alert; NULL: always)
    // The source: its canonical path, its class name, its id slot, and the
    // instance filter's mark
    void (*source_path)(struct object *o, char *buf, size_t size);
    const char *(*source_class)(struct object *o);
    uint32_t *(*source_slot)(struct object *o); // two words: id, epoch
    bool (*source_marked)(const struct object *o);
} log_context_hooks_t;
void log_set_context_hooks(const log_context_hooks_t *hooks); // NULL removes them

// Indentation control ------------------------------------------------------
// Adjusts the leading spaces inserted before each message body.
void log_indent_set(int spaces);
int log_indent_get(void);
void log_indent_adjust(int delta);
#define LOG_INDENT(delta) log_indent_adjust((delta))

// Alerts ----------------------------------------------------------------------
// A potentially fatal condition (an image that cannot be read, a write that
// was lost, a checkpoint that failed): shown as a banner on the console
// (the Terminal in the browser, stderr natively) and as a level-0 record of
// the `log` class in the Logs view, whatever any gate's level.  Not gated,
// not configurable: these are the lines that say why a machine got stuck.
//
// `site` is "file:line" (LOG_ALERT fills it in) and `count` how many times
// that site has fired so far (1 on the first).
void log_alert(const char *site, unsigned count, const char *fmt, ...)
#ifdef __GNUC__
    __attribute__((format(printf, 3, 4)))
#endif
    ;

// Number of alerts raised since start (the status line reports it)
unsigned long log_alert_total(void);

// A status line (the periodic report, watch.h): one plain line on the
// console and a level-0 record of the `log` class in the Logs view, ungated
// like an alert but without the banner.
void log_status(const char *fmt, ...)
#ifdef __GNUC__
    __attribute__((format(printf, 1, 2)))
#endif
    ;

// The alert site's text: "file:line"
#define LOG_ALERT_STR2(x) #x
#define LOG_ALERT_STR(x)  LOG_ALERT_STR2(x)

// Raises an alert, at most the first LOG_ALERT_BURST times per call site and
// then every LOG_ALERT_EVERY-th time, so a failing disk read in a retry loop
// cannot flood the console (the count says how many were folded).
#define LOG_ALERT_BURST 8
#define LOG_ALERT_EVERY 1000
#define LOG_ALERT(fmt, ...)                                                                                            \
    do {                                                                                                               \
        static unsigned lg_alert_n_;                                                                                   \
        unsigned lg_n_ = ++lg_alert_n_;                                                                                \
        if (lg_n_ <= LOG_ALERT_BURST || lg_n_ % LOG_ALERT_EVERY == 0)                                                  \
            log_alert(__FILE__ ":" LOG_ALERT_STR(__LINE__), lg_n_, (fmt), ##__VA_ARGS__);                              \
    } while (0)

// JSON-escapes `s` (of `n` bytes) into `out`; returns bytes written (out may
// be NULL to measure).  Used by the JSON-lines sink and the platform.
size_t log_json_escape(char *out, const char *s, size_t n);

// Writes the record as one JSON line (no newline) into a malloc'd string the
// caller frees; NULL on OOM.  The headless file sink's format.
char *log_record_jsonl(const log_record_t *r);

#ifdef __cplusplus
}
#endif

#endif // LOG_H
